/*
 * Hemlock Compiler (hemlockc)
 *
 * Compiles Hemlock source code to C, then optionally invokes
 * the C compiler to produce an executable.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif
#include <limits.h>

// system() on Windows returns the child's exit code directly.
// (windows.h is deliberately not included here: winnt.h declares a
// TokenType enumerator that collides with the lexer's TokenType.)
#if defined(_WIN32) && !defined(WEXITSTATUS)
#define WEXITSTATUS(status) (status)
#endif
#include "hemlock_compat.h"
#include "frontend.h"
#include "shared/file_io.h"
#include "../../include/version.h"
#include "../../include/hemlock_limits.h"
#include "codegen.h"
#include "compiler/type_check.h"
#include "compiler/borrow_check.h"
#include "compiler/lint.h"

#define HEMLOCK_BUILD_DATE __DATE__
#define HEMLOCK_BUILD_TIME __TIME__

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/sysctl.h>

// Well-known Homebrew paths by architecture
// Apple Silicon (arm64): /opt/homebrew/opt/<package>
// Intel (x86_64): /usr/local/opt/<package>
static const char* get_homebrew_prefix(void) {
#if defined(__arm64__) || defined(__aarch64__)
    return "/opt/homebrew/opt";
#else
    return "/usr/local/opt";
#endif
}

// Get library path using: 1) env var, 2) well-known path, 3) brew --prefix (slow fallback)
// Returns path in static buffer, or empty string if not found
static const char* get_macos_lib_path(const char *env_var, const char *package_name) {
    static char path_buf[PATH_MAX];

    // 1. Check environment variable override (fastest)
    const char *env_path = getenv(env_var);
    if (env_path && env_path[0]) {
        snprintf(path_buf, sizeof(path_buf), "%s", env_path);
        // Verify path exists
        if (access(path_buf, R_OK) == 0) {
            return path_buf;
        }
    }

    // 2. Try well-known Homebrew path (fast - just stat)
    snprintf(path_buf, sizeof(path_buf), "%s/%s", get_homebrew_prefix(), package_name);
    if (access(path_buf, R_OK) == 0) {
        return path_buf;
    }

    // 3. Fallback to brew --prefix (slow - spawns Ruby)
    char brew_cmd[256];
    snprintf(brew_cmd, sizeof(brew_cmd), "brew --prefix %s 2>/dev/null", package_name);
    FILE *fp = popen(brew_cmd, "r");
    if (fp) {
        if (fgets(path_buf, sizeof(path_buf), fp)) {
            path_buf[strcspn(path_buf, "\n")] = 0;
            pclose(fp);
            if (access(path_buf, R_OK) == 0) {
                return path_buf;
            }
        } else {
            pclose(fp);
        }
    }

    path_buf[0] = '\0';
    return path_buf;
}
#endif

// Get directory containing the hemlockc executable (cross-platform)
static char* get_self_dir(void) {
    static char path[PATH_MAX];

#ifdef __APPLE__
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) != 0) {
        return NULL;
    }
    // Resolve symlinks
    char *real = realpath(path, NULL);
    if (real) {
        strncpy(path, real, sizeof(path) - 1);
        path[sizeof(path) - 1] = '\0';
        free(real);
    }
#elif defined(__linux__)
    ssize_t len = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (len == -1) {
        return NULL;
    }
    path[len] = '\0';
#elif defined(_WIN32)
    if (!hml_get_executable_path(path, sizeof(path))) {
        return NULL;
    }
#else
    // Fallback: try /proc/self/exe anyway
    ssize_t len = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (len == -1) {
        return NULL;
    }
    path[len] = '\0';
#endif

    // Find last slash and truncate to get directory
    char *last_slash = strrchr(path, '/');
    if (last_slash) {
        *last_slash = '\0';
    }
    return path;
}

static const char* get_temp_dir(void) {
    const char *env_dir = NULL;
    const char *env_vars[] = {"TMPDIR", "TEMP", "TMP"};

    for (size_t i = 0; i < sizeof(env_vars) / sizeof(env_vars[0]); i++) {
        env_dir = getenv(env_vars[i]);
        if (env_dir && env_dir[0] && access(env_dir, W_OK) == 0) {
            return env_dir;
        }
    }

#ifdef P_tmpdir
    if (access(P_tmpdir, W_OK) == 0) {
        return P_tmpdir;
    }
#endif

    return "/tmp";
}

static char* make_temp_c_filename(void) {
    const char *temp_dir = get_temp_dir();
    char template_path[PATH_MAX];
    size_t dir_len = strlen(temp_dir);
    const char *slash = (dir_len > 0 && temp_dir[dir_len - 1] == '/') ? "" : "/";

    if (snprintf(template_path, sizeof(template_path),
                 "%s%shemlock_XXXXXX.c", temp_dir, slash) >= (int)sizeof(template_path)) {
        return NULL;
    }

    int fd = mkstemps(template_path, 2);
    if (fd < 0) {
        return NULL;
    }
    close(fd);

    return strdup(template_path);
}

// Standard install locations for runtime library
#ifndef HEMLOCK_LIBDIR
#define HEMLOCK_LIBDIR "/usr/local/lib/hemlock"
#endif

// Find the runtime library, checking multiple locations
// Returns a static buffer with the path, or NULL if not found
static const char* find_runtime_path(void) {
    static char found_path[PATH_MAX];
    char check_path[PATH_MAX];

    // List of directories to check (in order of priority)
    const char *search_dirs[5];
    int num_dirs = 0;

    // 1. Directory containing hemlockc (for development builds)
    const char *self_dir = get_self_dir();
    char sibling_libdir[PATH_MAX] = {0};
    if (self_dir) {
        search_dirs[num_dirs++] = self_dir;

        // 2. install.sh layout: <prefix>/bin/hemlockc + <prefix>/lib/hemlock/
        int written = snprintf(sibling_libdir, sizeof(sibling_libdir),
                               "%s/../lib/hemlock", self_dir);
        if (written >= 0 && (size_t)written < sizeof(sibling_libdir)) {
            search_dirs[num_dirs++] = sibling_libdir;
        }
    }

    // 3. Standard install location
    search_dirs[num_dirs++] = HEMLOCK_LIBDIR;

    // 4. Current directory (fallback)
    search_dirs[num_dirs++] = ".";

    // Check each directory for libhemlock_runtime.a
    for (int i = 0; i < num_dirs; i++) {
        snprintf(check_path, sizeof(check_path), "%s/libhemlock_runtime.a", search_dirs[i]);
        if (access(check_path, R_OK) == 0) {
            char *resolved = realpath(search_dirs[i], NULL);
            if (resolved) {
                strncpy(found_path, resolved, sizeof(found_path) - 1);
                found_path[sizeof(found_path) - 1] = '\0';
                free(resolved);
            } else {
                strncpy(found_path, search_dirs[i], sizeof(found_path) - 1);
                found_path[sizeof(found_path) - 1] = '\0';
            }
            return found_path;
        }
    }

    // Not found - return self_dir anyway (will fail at link time with clear error)
    if (self_dir) {
        return self_dir;
    }
    return ".";
}

// Command-line options
typedef struct {
    const char *input_file;
    const char *output_file;
    const char *c_output;        // C source output (for -c option)
    int emit_c_only;             // Only emit C, don't compile
    int verbose;                 // Verbose output
    int keep_c;                  // Keep generated C file
    int optimize;                // Optimization level (0, 1, 2, 3)
    const char *cc;              // C compiler to use
    const char *runtime_path;    // Path to runtime library
    int type_check;              // Enable compile-time type checking (default: on)
    int strict_types;            // Enable strict type checking (warn on implicit any)
    int borrow_check;            // Enable Rust-like ownership/borrow checking (default: on)
    int borrow_strict;           // Strict borrow checking (move tracking + leak detection)
    int borrow_error;            // Treat borrow-check findings as errors (fail the build)
    int lint;                    // Enable static lint / diagnostics pass (default: on)
    int lint_strict;             // Strict lint (also flag unused variables)
    int lint_error;              // Treat lint findings as errors (fail the build)
    int check_only;              // Only type check, don't compile
    int static_link;             // Static link all libraries for standalone binary
    int stack_check;             // Enable stack overflow checking (default: on)
    int sandbox;                 // Enable sandbox mode (restrict FFI, network, process, file writes)
    const char *sandbox_root;    // Optional sandbox root directory for file access
    int target_wasm;             // Target WebAssembly via Emscripten (--target wasm)
    int wasm_threads;            // Enable pthreads in WASM (Web Workers + SharedArrayBuffer)
    int wasm_asyncify;           // -1 = auto (strip when sleep() unused), 0 = off, 1 = on
    int lto;                     // Enable link-time optimization (-flto)
    const char *cpu;             // Target CPU architecture (-march=<cpu> / -mcpu=<cpu>)
} Options;

static void print_usage(const char *progname) {
    fprintf(stderr, "Hemlock Compiler v%s\n\n", HEMLOCK_VERSION);
    fprintf(stderr, "Usage: %s [options] <input.hml>\n\n", progname);
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  -o <file>       Output executable name (default: a.out)\n");
    fprintf(stderr, "  -c              Emit C code only (don't compile)\n");
    fprintf(stderr, "  --emit-c <f>    Write generated C to file\n");
    fprintf(stderr, "  -k, --keep-c    Keep generated C file after compilation\n");
    fprintf(stderr, "  -O<level>       Optimization level (0-3, default: 3)\n");
    fprintf(stderr, "  --lto           Enable link-time optimization (-flto)\n");
    fprintf(stderr, "  --cpu <arch>    Tune/target CPU architecture (e.g. native, x86-64-v3)\n");
#ifdef __APPLE__
    fprintf(stderr, "  --cc <path>     C compiler to use (default: clang)\n");
#else
    fprintf(stderr, "  --cc <path>     C compiler to use (default: gcc)\n");
#endif
    fprintf(stderr, "  --runtime <p>   Path to runtime library\n");
    fprintf(stderr, "  --check         Static analysis only (type + borrow check), don't compile\n");
    fprintf(stderr, "  --no-type-check Disable type checking (less safe, fewer optimizations)\n");
    fprintf(stderr, "  --strict-types  Strict type checking (warn on implicit any)\n");
    fprintf(stderr, "  --no-borrow-check  Disable Rust-like ownership/borrow checking\n");
    fprintf(stderr, "  --borrow-strict   Strict borrow checking (move tracking + leak detection)\n");
    fprintf(stderr, "  --borrow-error    Treat borrow-check findings as errors (fail the build)\n");
    fprintf(stderr, "  --no-lint         Disable static lint pass (unreachable code, dead branches, ...)\n");
    fprintf(stderr, "  --lint-strict     Strict lint (also flag unused variables)\n");
    fprintf(stderr, "  --lint-error      Treat lint findings as errors (fail the build)\n");
    fprintf(stderr, "  --no-stack-check  Disable stack overflow checking (faster, but no protection)\n");
    fprintf(stderr, "  --static        Static-link the volatile native libs (default on Linux)\n");
    fprintf(stderr, "  --dynamic       Dynamic-link instead (default on macOS; needed for runtime FFI)\n");
    fprintf(stderr, "  --sandbox [DIR] Enable sandbox mode (restrict FFI, network, process, file writes, raw pointers)\n");
    fprintf(stderr, "                  If DIR provided, restricts file reads to that directory\n");
    fprintf(stderr, "  --target wasm   Compile for WebAssembly via Emscripten (emcc)\n");
    fprintf(stderr, "  --threads       Enable threading in WASM (Web Workers + SharedArrayBuffer)\n");
    fprintf(stderr, "                  Requires: --target wasm, browser COOP/COEP headers\n");
    fprintf(stderr, "  --asyncify      Force -sASYNCIFY in WASM builds (default: auto-detected\n");
    fprintf(stderr, "                  from sleep() usage; stripped when unused)\n");
    fprintf(stderr, "  --no-asyncify   Force WASM without -sASYNCIFY (smaller/faster, but sleep()\n");
    fprintf(stderr, "                  stops working: drive frames with main_loop() instead)\n");
    fprintf(stderr, "  -v, --verbose   Verbose output\n");
    fprintf(stderr, "  -h, --help      Show this help message\n");
    fprintf(stderr, "  --version       Show version\n");
}

static Options parse_args(int argc, char **argv) {
    Options opts = {
        .input_file = NULL,
        .output_file = "a.out",
        .c_output = NULL,
        .emit_c_only = 0,
        .verbose = 0,
        .keep_c = 0,
        .optimize = 3,           // Default to -O3 for best performance
#ifdef __APPLE__
        .cc = "clang",           // Use clang on macOS (better ARM64 optimization)
#else
        .cc = "gcc",
#endif
        .runtime_path = NULL,
        .type_check = 1,         // Type checking ON by default
        .strict_types = 0,
        .borrow_check = 1,       // Borrow checking ON by default (advisory warnings)
        .borrow_strict = 0,
        .borrow_error = 0,
        .lint = 1,               // Lint pass ON by default (advisory warnings)
        .lint_strict = 0,
        .lint_error = 0,
        .check_only = 0,
        .static_link = 0,
        .stack_check = 1,        // Stack overflow checking ON by default
        .sandbox = 0,
        .sandbox_root = NULL,
        .target_wasm = 0,
        .wasm_threads = 0,
        .wasm_asyncify = -1,     // Auto-detect: only link -sASYNCIFY when sleep() is referenced
        .lto = 0,
        .cpu = NULL
    };

    // Static-by-default on Linux (since 2.6.0): the host's shared libraries —
    // libwebsockets above all — are not ABI-stable across distro versions
    // (its lws_context_creation_info struct reordered fields between 4.0 and
    // 4.3), so a dynamically-linked binary built on one distro crashes on
    // another. Static-linking the volatile native libs makes binaries
    // self-contained and portable. macOS stays dynamic: its system libraries
    // are versioned consistently, brew static archives are awkward, and the
    // user explicitly accepts dynamic there. `--dynamic` opts out (required
    // for runtime FFI: ffi_open/ffi_bind).
#ifndef __APPLE__
    opts.static_link = 1;
#endif

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            exit(0);
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("hemlockc %s (built %s %s)\n", HEMLOCK_VERSION, HEMLOCK_BUILD_DATE, HEMLOCK_BUILD_TIME);
            exit(0);
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            opts.output_file = argv[++i];
        } else if (strcmp(argv[i], "-c") == 0) {
            opts.emit_c_only = 1;
        } else if (strcmp(argv[i], "--emit-c") == 0 && i + 1 < argc) {
            opts.c_output = argv[++i];
        } else if (strcmp(argv[i], "-k") == 0 || strcmp(argv[i], "--keep-c") == 0) {
            opts.keep_c = 1;
        } else if (strncmp(argv[i], "-O", 2) == 0) {
            opts.optimize = (int)strtol(argv[i] + 2, NULL, 10);
            if (opts.optimize < 0) opts.optimize = 0;
            if (opts.optimize > 3) opts.optimize = 3;
        } else if (strcmp(argv[i], "--cc") == 0 && i + 1 < argc) {
            opts.cc = argv[++i];
        } else if (strcmp(argv[i], "--runtime") == 0 && i + 1 < argc) {
            opts.runtime_path = argv[++i];
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            opts.verbose = 1;
        } else if (strcmp(argv[i], "--check") == 0) {
            opts.check_only = 1;
            opts.type_check = 1;  // --check implies type checking
        } else if (strcmp(argv[i], "--no-type-check") == 0) {
            opts.type_check = 0;
        } else if (strcmp(argv[i], "--strict-types") == 0) {
            opts.type_check = 1;  // Implies type checking
            opts.strict_types = 1;
        } else if (strcmp(argv[i], "--no-borrow-check") == 0) {
            opts.borrow_check = 0;
        } else if (strcmp(argv[i], "--borrow-strict") == 0) {
            opts.borrow_check = 1;
            opts.borrow_strict = 1;
        } else if (strcmp(argv[i], "--borrow-error") == 0) {
            opts.borrow_check = 1;
            opts.borrow_error = 1;
        } else if (strcmp(argv[i], "--no-lint") == 0) {
            opts.lint = 0;
        } else if (strcmp(argv[i], "--lint-strict") == 0) {
            opts.lint = 1;
            opts.lint_strict = 1;
        } else if (strcmp(argv[i], "--lint-error") == 0) {
            opts.lint = 1;
            opts.lint_error = 1;
        } else if (strcmp(argv[i], "--static") == 0) {
            opts.static_link = 1;   // default since 2.6.0; kept as an explicit no-op
        } else if (strcmp(argv[i], "--dynamic") == 0) {
            // Opt out of the 2.6.0 static-by-default linking (e.g. when a
            // program needs runtime FFI, ffi_open/ffi_bind, which static
            // linking can't support). On Linux this restores dynamic linking
            // of libwebsockets/openssl/etc.
            opts.static_link = 0;
        } else if (strcmp(argv[i], "--no-stack-check") == 0) {
            opts.stack_check = 0;
        } else if (strcmp(argv[i], "--sandbox") == 0) {
            opts.sandbox = 1;
            // Check if next argument is an optional directory (not a flag and not a .hml file)
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                const char *next = argv[i + 1];
                size_t len = strlen(next);
                // If it doesn't end with .hml, treat it as sandbox root
                if (len < 4 || strcmp(next + len - 4, ".hml") != 0) {
                    opts.sandbox_root = next;
                    i++;  // Skip the directory argument
                }
            }
        } else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "wasm") == 0) {
                opts.target_wasm = 1;
                opts.cc = "emcc";  // Use Emscripten compiler
            } else {
                fprintf(stderr, "Unknown target: %s (supported: wasm)\n", argv[i]);
                exit(1);
            }
        } else if (strcmp(argv[i], "--lto") == 0) {
            opts.lto = 1;
        } else if (strcmp(argv[i], "--cpu") == 0 && i + 1 < argc) {
            opts.cpu = argv[++i];
        } else if (strcmp(argv[i], "--cpu") == 0) {
            fprintf(stderr, "Error: --cpu requires an architecture argument (e.g. --cpu native)\n");
            exit(1);
        } else if (strcmp(argv[i], "--threads") == 0) {
            opts.wasm_threads = 1;
        } else if (strcmp(argv[i], "--asyncify") == 0) {
            opts.wasm_asyncify = 1;
        } else if (strcmp(argv[i], "--no-asyncify") == 0) {
            opts.wasm_asyncify = 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            exit(1);
        } else {
            if (opts.input_file != NULL) {
                fprintf(stderr, "Multiple input files not supported\n");
                exit(1);
            }
            opts.input_file = argv[i];
        }
    }

    if (opts.input_file == NULL) {
        fprintf(stderr, "No input file specified\n");
        print_usage(argv[0]);
        exit(1);
    }

    // Validate --threads requires --target wasm
    if (opts.wasm_threads && !opts.target_wasm) {
        fprintf(stderr, "Error: --threads requires --target wasm\n");
        exit(1);
    }

    // Validate --asyncify / --no-asyncify require --target wasm
    if (opts.wasm_asyncify != -1 && !opts.target_wasm) {
        fprintf(stderr, "Error: %s requires --target wasm\n",
                opts.wasm_asyncify ? "--asyncify" : "--no-asyncify");
        exit(1);
    }

    // Validate --cpu: disallow with WASM and restrict to safe arch characters
    if (opts.cpu) {
        if (opts.target_wasm) {
            fprintf(stderr, "Error: --cpu is not supported with --target wasm\n");
            exit(1);
        }
        size_t cpu_len = strlen(opts.cpu);
        if (cpu_len == 0 || cpu_len > 64 ||
            strspn(opts.cpu, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-") != cpu_len) {
            fprintf(stderr, "Error: invalid --cpu architecture '%s'\n", opts.cpu);
            exit(1);
        }
    }

    return opts;
}

// Read entire file into a string
// read_file() provided by shared/file_io.h

// Generate C output filename from input filename
static char* make_c_filename(const char *input) {
    // Find the last '/' or use start of string
    const char *base = strrchr(input, '/');
    base = base ? base + 1 : input;

    // Find .hml extension
    const char *ext = strstr(base, ".hml");

    char *result;
    if (ext) {
        size_t base_len = (size_t)(ext - base);
        size_t alloc_size = base_len + 3;  // base + ".c" + null
        result = malloc(alloc_size);
        if (!result) {
            fprintf(stderr, "error: Failed to allocate output filename\n");
            return NULL;
        }
        // Safe: use memcpy + explicit null termination instead of strncpy/strcat
        memcpy(result, base, base_len);
        memcpy(result + base_len, ".c", 3);  // includes null terminator
    } else {
        size_t len = strlen(base) + 3;
        result = malloc(len);
        if (!result) {
            fprintf(stderr, "error: Failed to allocate output filename\n");
            return NULL;
        }
        snprintf(result, len, "%s.c", base);
    }

    return result;
}

// Quote a string for safe inclusion in a shell command line: wrap in single
// quotes and escape embedded single quotes as '\''. Prevents filenames or
// paths containing shell metacharacters from being interpreted by system().
// Returns a malloc'd string, or NULL on allocation failure.
static char* shell_quote(const char *s) {
#ifdef _WIN32
    // system() on Windows runs the command through cmd.exe, which does not
    // understand single quotes — use double quotes with CRT-style escaping.
    // cmd expands %VAR% (and ! under delayed expansion) even inside double
    // quotes and offers no reliable escape, so refuse such paths outright
    // rather than risk injection or silent corruption.
    size_t len = strlen(s);
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '%' || s[i] == '!' || s[i] == '"' || s[i] == '\n' || s[i] == '\r') {
            fprintf(stderr, "error: path contains characters unsafe for cmd.exe: %s\n", s);
            return NULL;
        }
    }
    char *out = malloc(len * 2 + 3);
    if (!out) {
        return NULL;
    }
    char *p = out;
    *p++ = '"';
    size_t trailing_backslashes = 0;
    for (size_t i = 0; i < len; i++) {
        *p++ = s[i];
        trailing_backslashes = (s[i] == '\\') ? trailing_backslashes + 1 : 0;
    }
    // CRT argv parsing treats backslashes before a quote as escapes; double
    // any trailing run so the closing quote stays a quote
    for (size_t i = 0; i < trailing_backslashes; i++) {
        *p++ = '\\';
    }
    *p++ = '"';
    *p = '\0';
    return out;
#else
    size_t len = strlen(s);
    char *out = malloc(len * 4 + 3);  // worst case: every char is a quote
    if (!out) {
        return NULL;
    }
    char *p = out;
    *p++ = '\'';
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\'') {
            memcpy(p, "'\\''", 4);
            p += 4;
        } else {
            *p++ = s[i];
        }
    }
    *p++ = '\'';
    *p = '\0';
    return out;
#endif
}

#if !defined(_WIN32) && !defined(__APPLE__)
/*
 * libcrypto's own link dependencies for a static link, from
 * `pkg-config --static --libs-only-l libcrypto` minus -lcrypto/-lssl, as a
 * " -lfoo -l:libbar.a" suffix (empty when pkg-config or the .pc file is
 * missing). A static libcrypto.a does not carry them: Ubuntu 26.04's needs
 * jitterentropy, zstd and zlib after it on the line, and older releases
 * just -ldl. Only plain -l tokens are kept, since the result is embedded in
 * a shell command.
 */
static void crypto_static_deps(char *out, size_t out_size) {
    out[0] = '\0';
    FILE *fp = popen("pkg-config --static --libs-only-l libcrypto 2>/dev/null", "r");
    if (!fp) return;
    char line[HML_CRYPTO_STATIC_DEPS_SIZE];
    if (fgets(line, sizeof(line), fp)) {
        size_t used = 0;
        for (char *tok = strtok(line, " \t\n"); tok; tok = strtok(NULL, " \t\n")) {
            if (strncmp(tok, "-l", 2) != 0 || tok[2] == '\0') continue;
            if (strcmp(tok, "-lcrypto") == 0 || strcmp(tok, "-lssl") == 0) continue;
            if (strspn(tok + 2, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                "0123456789_.:+-") != strlen(tok + 2)) continue;
            size_t len = strlen(tok);
            if (used + len + 2 > out_size) break;
            out[used++] = ' ';
            memcpy(out + used, tok, len + 1);
            used += len;
        }
    }
    pclose(fp);
}
#endif

// Only called for optional archive members referenced by this translation
// unit. Probe with the same compiler (and macOS search paths) as the link.
static int can_link_library(const char *cc, const char *paths, const char *lib) {
    char *quoted = shell_quote(cc);
    if (!quoted) return 0;
    char cmd[4096];
#ifdef _WIN32
    // MinGW returns a path when the archive exists, the bare name otherwise.
    // cmd.exe has neither a POSIX null device nor single-quoted echo.
    (void)paths;
    int n = snprintf(cmd, sizeof(cmd), "\"%s --print-file-name=%s\"", quoted, lib);
#else
    int n = snprintf(cmd, sizeof(cmd),
        "echo 'int main(){return 0;}' | %s -x c - %s -l%s -o /dev/null 2>/dev/null",
        quoted, paths, lib);
#endif
    free(quoted);
    if (n < 0 || (size_t)n >= sizeof(cmd)) return 0;
#ifdef _WIN32
    FILE *fp = popen(cmd, "r");
    if (!fp) return 0;
    char path[PATH_MAX];
    int found = fgets(path, sizeof(path), fp) && strpbrk(path, "/\\");
    pclose(fp);
    return found;
#else
    return system(cmd) == 0;
#endif
}

// Invoke the C compiler
static int compile_c(const Options *opts, const char *c_file, RuntimeDeps deps) {
    // Build command
    char cmd[4096];
    // -fwrapv: generated C relies on two's-complement wrap for narrow-int,
    // ++/--, and @overflow(wrap) semantics; make signed overflow defined.
    char opt_flag[160];
    int opt_pos = snprintf(opt_flag, sizeof(opt_flag), "-O%d -fwrapv", opts->optimize);
    if (opts->lto && opt_pos > 0 && (size_t)opt_pos < sizeof(opt_flag)) {
        opt_pos += snprintf(opt_flag + opt_pos, sizeof(opt_flag) - (size_t)opt_pos, " -flto");
    }
    if (opts->cpu && !opts->target_wasm && opt_pos > 0 && (size_t)opt_pos < sizeof(opt_flag)) {
#if defined(__APPLE__) && (defined(__arm64__) || defined(__aarch64__))
        snprintf(opt_flag + opt_pos, sizeof(opt_flag) - (size_t)opt_pos, " -mcpu=%s", opts->cpu);
#else
        snprintf(opt_flag + opt_pos, sizeof(opt_flag) - (size_t)opt_pos, " -march=%s", opts->cpu);
#endif
    }

    // Determine runtime path
    // Priority: --runtime flag > auto-detect (self dir, install dir, cwd)
    const char *runtime_path = opts->runtime_path;
    if (!runtime_path) {
        runtime_path = find_runtime_path();
    }

    // The compiler and runtime Makefiles use the same libffi detection.
#ifdef HEMLOCK_NO_FFI
    const char *ffi_flag = "";
#else
    const char *ffi_flag = " -lffi";
#endif
    int need_http = !opts->target_wasm && deps.http;
    int need_zlib = !opts->target_wasm && deps.crypto;
#ifndef _WIN32
#ifdef HEMLOCK_NO_OPENSSL
    int need_crypto = 0;
#else
    int need_crypto = !opts->target_wasm && deps.crypto;
#endif
#endif

    // Platform-specific library paths
    // On macOS, use well-known Homebrew paths (fast) instead of `brew --prefix` (slow)
    // Override with env vars: HEMLOCK_LIBFFI_PATH, HEMLOCK_LWS_PATH, HEMLOCK_OPENSSL_PATH
    char extra_lib_paths[512] = "";
#ifdef __APPLE__
    size_t extra_lib_len = 0;  // SECURITY: Track length to prevent overflow

    // Get libffi path (fast: uses well-known paths, falls back to brew only if needed)
    // Paths are shell-quoted: they come from env vars / brew output and are
    // later embedded in system() command lines.
    const char *libffi_path = !opts->target_wasm && *ffi_flag ? get_macos_lib_path("HEMLOCK_LIBFFI_PATH", "libffi") : "";
    if (libffi_path[0]) {
        char tmp[640];
        char *q = shell_quote(libffi_path);
        int n = q ? snprintf(tmp, sizeof(tmp), " -L%s/lib", q) : -1;
        free(q);
        if (n > 0 && (size_t)n < sizeof(tmp) &&
            extra_lib_len + (size_t)n < sizeof(extra_lib_paths) - 1) {
            strcat(extra_lib_paths + extra_lib_len, tmp);
            extra_lib_len += (size_t)n;
        }
    }

    // Get libwebsockets path
    const char *lws_path = need_http ? get_macos_lib_path("HEMLOCK_LWS_PATH", "libwebsockets") : "";
    if (lws_path[0]) {
        char tmp[640];
        char *q = shell_quote(lws_path);
        int n = q ? snprintf(tmp, sizeof(tmp), " -L%s/lib", q) : -1;
        free(q);
        if (n > 0 && (size_t)n < sizeof(tmp) &&
            extra_lib_len + (size_t)n < sizeof(extra_lib_paths) - 1) {
            strcat(extra_lib_paths + extra_lib_len, tmp);
            extra_lib_len += (size_t)n;
        }
    }

    // Get OpenSSL path
    const char *ssl_path = need_crypto ? get_macos_lib_path("HEMLOCK_OPENSSL_PATH", "openssl@3") : "";
    if (ssl_path[0]) {
        char tmp[640];
        char *q = shell_quote(ssl_path);
        int n = q ? snprintf(tmp, sizeof(tmp), " -L%s/lib", q) : -1;
        free(q);
        if (n > 0 && (size_t)n < sizeof(tmp) &&
            extra_lib_len + (size_t)n < sizeof(extra_lib_paths) - 1) {
            strcat(extra_lib_paths + extra_lib_len, tmp);
        }
    }
#endif

    // libwebsockets is linked dynamically on MinGW even with -static.
    // MSYS2 ships an import library and a differently named static archive.
#ifdef _WIN32
    const char *websockets_flag = need_http && can_link_library(opts->cc, "", "libwebsockets.dll.a")
                                ? " -Wl,-Bdynamic -lwebsockets" : "";
    const char *zlib_flag = need_zlib && can_link_library(opts->cc, "", "libz.a") ? " -lz" : "";
#else
    const char *websockets_flag = need_http && can_link_library(opts->cc, extra_lib_paths, "websockets")
                                ? " -lwebsockets" : "";
#ifndef __APPLE__
    if (opts->static_link && *websockets_flag) {
        // libwebsockets.a needs TLS and compression dependencies after it.
        need_crypto = 1;
        need_zlib = 1;
    }
#endif
    const char *zlib_flag = need_zlib && can_link_library(opts->cc, extra_lib_paths, "z") ? " -lz" : "";
#ifdef __APPLE__
    const char *crypto_flag = need_crypto ? " -lcrypto" : "";
#else
    const char *crypto_flag = need_crypto ? " -Wl,--no-as-needed -lcrypto" : "";
#endif
#endif

    // Determine include path - check for both development and installed layouts
    // Development: runtime_path/runtime/include
    // Installed: runtime_path/include
    char include_path[PATH_MAX];
    char dev_include[PATH_MAX];
    char install_include[PATH_MAX];
    int n1 = snprintf(dev_include, sizeof(dev_include), "%s/runtime/include", runtime_path);
    int n2 = snprintf(install_include, sizeof(install_include), "%s/include", runtime_path);
    if (n1 >= (int)sizeof(dev_include) || n2 >= (int)sizeof(install_include)) {
        fprintf(stderr, "Warning: runtime path too long, may be truncated\n");
    }

    if (access(dev_include, R_OK) == 0) {
        strncpy(include_path, dev_include, sizeof(include_path) - 1);
    } else {
        strncpy(include_path, install_include, sizeof(include_path) - 1);
    }
    include_path[sizeof(include_path) - 1] = '\0';

    // Shell-quote user-controlled paths before embedding them in the
    // system() command line: a filename like `foo$(cmd).hml` or an -o
    // argument containing shell metacharacters must not execute commands.
    char runtime_lib[PATH_MAX + 32];
    snprintf(runtime_lib, sizeof(runtime_lib), "%s/libhemlock_runtime.a", runtime_path);
    char *q_c = shell_quote(c_file);
    char *q_inc = shell_quote(include_path);
    char *q_runtime_lib = shell_quote(runtime_lib);
    char *q_out = NULL;  // set per-branch (WASM may rewrite the output name)
    char *q_wasm_runtime = NULL;
    if (!q_c || !q_inc || !q_runtime_lib) {
        free(q_c);
        free(q_inc);
        free(q_runtime_lib);
        fprintf(stderr, "error: Out of memory building compiler command\n");
        return 1;
    }

    // Keep -rdynamic on POSIX for the fatal-signal backtrace_symbols_fd
    // handler. Generated helpers have internal linkage.
    // Build the linker command
    int n;
    if (opts->target_wasm) {
        // WASM build via Emscripten
        // Determine WASM runtime library path
        char wasm_runtime[PATH_MAX + 64];
        if (opts->wasm_threads) {
            // Threaded build uses separate runtime with pthread support
            snprintf(wasm_runtime, sizeof(wasm_runtime),
                     "%s/libhemlock_runtime_wasm_threaded.a", runtime_path);
            if (access(wasm_runtime, R_OK) != 0) {
                snprintf(wasm_runtime, sizeof(wasm_runtime),
                         "%s/runtime/build/libhemlock_runtime_wasm_threaded.a", runtime_path);
            }
        } else {
            snprintf(wasm_runtime, sizeof(wasm_runtime),
                     "%s/libhemlock_runtime_wasm.a", runtime_path);
            // Fall back to native runtime if WASM runtime not built yet
            if (access(wasm_runtime, R_OK) != 0) {
                snprintf(wasm_runtime, sizeof(wasm_runtime),
                         "%s/runtime/build/libhemlock_runtime_wasm.a", runtime_path);
            }
        }

        // Determine output file extension
        const char *out_file = opts->output_file;
        char js_output[PATH_MAX];
        // If output doesn't end in .js or .html, append .js
        size_t out_len = strlen(out_file);
        if (out_len < 3 ||
            (strcmp(out_file + out_len - 3, ".js") != 0 &&
             (out_len < 5 || strcmp(out_file + out_len - 5, ".html") != 0))) {
            snprintf(js_output, sizeof(js_output), "%s.js", out_file);
            out_file = js_output;
        }

        q_out = shell_quote(out_file);
        q_wasm_runtime = shell_quote(wasm_runtime);
        if (!q_out || !q_wasm_runtime) {
            free(q_out);
            free(q_wasm_runtime);
            free(q_c);
            free(q_inc);
            free(q_runtime_lib);
            fprintf(stderr, "error: Out of memory building compiler command\n");
            return 1;
        }

        // -sASYNCIFY: hml_sleep() calls emscripten_sleep(), which only exists
        // when Asyncify is on. Asyncify instruments the entire module (~20-35%
        // code size and call overhead), so auto-strip it unless the program
        // actually references sleep() (override with --asyncify / --no-asyncify).
        int use_asyncify = (opts->wasm_asyncify == -1) ? deps.asyncify : opts->wasm_asyncify;
        if (opts->verbose) {
            if (opts->wasm_asyncify == -1) {
                printf("WASM Asyncify: %s (auto-detected: sleep() %s)\n",
                       use_asyncify ? "enabled" : "stripped",
                       deps.asyncify ? "referenced" : "not referenced");
            } else {
                printf("WASM Asyncify: %s (explicit flag)\n",
                       use_asyncify ? "enabled" : "disabled");
            }
        }
        const char *asyncify_flag = use_asyncify ? "-sASYNCIFY " : "";
        if (opts->wasm_threads) {
            // Threaded WASM: pthreads mapped to Web Workers via SharedArrayBuffer
            // -pthread: enable pthreads support (Web Workers)
            // -sPROXY_TO_PTHREAD: run main() in a worker so it can block
            // -sPTHREAD_POOL_SIZE=4: pre-create worker pool for faster spawn
            n = snprintf(cmd, sizeof(cmd),
                "emcc %s -o %s %s -I%s %s "
                "-pthread "
                "-sWASM=1 -sEXPORTED_FUNCTIONS=\"['_main']\" "
                "-sEXPORTED_RUNTIME_METHODS=\"['ccall','cwrap']\" "
                "-sALLOW_MEMORY_GROWTH=1 "
                "-sSTACK_SIZE=1048576 "
                "-sPTHREAD_POOL_SIZE=4 "
                "-sPROXY_TO_PTHREAD "
                "%s"
                "-D__HEMLOCK_WASM__=1",
                opt_flag, q_out, q_c,
                q_inc, q_wasm_runtime, asyncify_flag);
        } else {
            n = snprintf(cmd, sizeof(cmd),
                "emcc %s -o %s %s -I%s %s "
                "-sWASM=1 -sEXPORTED_FUNCTIONS=\"['_main']\" "
                "-sEXPORTED_RUNTIME_METHODS=\"['ccall','cwrap']\" "
                "-sALLOW_MEMORY_GROWTH=1 "
                "-sSTACK_SIZE=1048576 "
                "%s"
                "-D__HEMLOCK_WASM__=1",
                opt_flag, q_out, q_c,
                q_inc, q_wasm_runtime, asyncify_flag);
        }
    } else {
        char *q_cc = shell_quote(opts->cc);
        if (!q_cc) {
            free(q_wasm_runtime);
            free(q_c);
            free(q_inc);
            free(q_runtime_lib);
            fprintf(stderr, "Error: Invalid C compiler path\n");
            return -1;
        }
        if (opts->static_link) {
            // Hybrid static/dynamic linking:
            // - Static: libffi, libz, libssl, libcrypto, libwebsockets
            // - Dynamic: glibc, libcap, libuv, libev (no static libs available on Ubuntu)
            //
            // This matches how hemlock/hemlockc themselves are built for release.
            // We use -Wl,-Bstatic and -Wl,-Bdynamic to selectively link libraries.
            //
            // Note: -ldl is omitted because runtime FFI (ffi_open/ffi_bind) is not
            // expected to work reliably with static linking. Compile-time FFI
            // (extern fn) still works via libffi.
            if (opts->verbose) {
                printf("Static linking enabled - hybrid static/dynamic binary\n");
                printf("Note: Runtime FFI (ffi_open/ffi_bind) disabled in static builds\n");
            }
#if defined(_WIN32)
            // Windows: the default link is already fully static (see below).
            // Wrap the entire command in outer quotes so cmd.exe /c strips the
            // outer pair instead of stripping the leading quote on q_cc.
            q_out = shell_quote(opts->output_file);
            char *q_runtime_path_s = shell_quote(runtime_path);
            n = (q_out && q_runtime_path_s) ? snprintf(cmd, sizeof(cmd),
                "\"%s %s -o %s %s -I%s -I%s/include %s%s -static -lm%s -lws2_32 -lbcrypt%s%s\"",
                q_cc, opt_flag, q_out, q_c,
                q_inc, q_runtime_path_s, q_runtime_lib, extra_lib_paths, ffi_flag, zlib_flag,
                websockets_flag)
                : (int)sizeof(cmd);
            free(q_runtime_path_s);
#elif defined(__APPLE__)
            // macOS: Can't use -static, use .a files directly or fall back to dynamic
            // System frameworks are always dynamic on macOS
            q_out = shell_quote(opts->output_file);
            n = q_out ? snprintf(cmd, sizeof(cmd),
                "%s %s -rdynamic -o %s %s -I%s %s%s -lm -lpthread%s%s%s%s",
                q_cc, opt_flag, q_out, q_c,
                q_inc, q_runtime_lib, extra_lib_paths, ffi_flag, zlib_flag, websockets_flag, crypto_flag)
                : (int)sizeof(cmd);
#else
            // Linux: Hybrid static/dynamic linking
            // Static: libffi, libz; Dynamic: glibc libs (lm, lpthread)
            // If websockets available, add it statically with its dynamic dependencies
            q_out = shell_quote(opts->output_file);
            // libcrypto.a's own dependencies go after it (static archives
            // resolve left to right), in the dynamic section: they are system
            // libraries, and any that must be static are named -l:libfoo.a.
            char crypto_deps[HML_CRYPTO_STATIC_DEPS_SIZE] = "";
            if (need_crypto) crypto_static_deps(crypto_deps, sizeof(crypto_deps));
            n = q_out ? snprintf(cmd, sizeof(cmd),
                "%s %s -rdynamic -o %s %s -I%s %s%s "
                "-Wl,-Bstatic%s%s%s%s%s "
                "-Wl,-Bdynamic%s%s -lm -lpthread",
                q_cc, opt_flag, q_out, q_c,
                q_inc, q_runtime_lib, extra_lib_paths, ffi_flag, websockets_flag,
                *websockets_flag ? " -lssl" : "", need_crypto ? " -lcrypto" : "", zlib_flag,
                crypto_deps, websockets_flag[0] ? " -lcap -luv -lev" : "")
                : (int)sizeof(cmd);
#endif
        } else {
            // Dynamic linking (default): link against shared libraries
            q_out = shell_quote(opts->output_file);
#ifdef _WIN32
            // Windows host: no -rdynamic/-ldl; hash builtins use CNG (-lbcrypt),
            // ECDSA is stubbed in the Windows runtime; -static keeps
            // winpthreads/libgcc out of the DLL dependencies. The second -I
            // covers the development layout where hemlock_platform.h lives in
            // <repo>/include. Wrap in outer quotes for cmd.exe /c.
            char *q_runtime_path = shell_quote(runtime_path);
            n = (q_out && q_runtime_path) ? snprintf(cmd, sizeof(cmd),
                "\"%s %s -o %s %s -I%s -I%s/include %s%s -static -lm%s -lws2_32 -lbcrypt%s%s\"",
                q_cc, opt_flag, q_out, q_c,
                q_inc, q_runtime_path, q_runtime_lib, extra_lib_paths, ffi_flag, zlib_flag,
                websockets_flag)
                : (int)sizeof(cmd);
            free(q_runtime_path);
#else
            n = q_out ? snprintf(cmd, sizeof(cmd),
                "%s %s -rdynamic -o %s %s -I%s %s%s -lm -lpthread%s -ldl%s%s%s",
                q_cc, opt_flag, q_out, q_c,
                q_inc, q_runtime_lib, extra_lib_paths, ffi_flag, zlib_flag, websockets_flag, crypto_flag)
                : (int)sizeof(cmd);
#endif
        }
        free(q_cc);
    }

    free(q_out);
    free(q_wasm_runtime);
    free(q_c);
    free(q_inc);
    free(q_runtime_lib);

    if (n >= (int)sizeof(cmd)) {
        fprintf(stderr, "error: Compiler command too long (truncated)\n");
        return 1;
    }

    if (opts->verbose) {
        printf("Running: %s\n", cmd);
    }

    int status = system(cmd);
    return WEXITSTATUS(status);
}

int main(int argc, char **argv) {
    Options opts = parse_args(argc, argv);

    // Read input file
    char *source = read_file(opts.input_file);
    if (!source) {
        return 1;
    }

    // Parse
    if (opts.verbose) {
        printf("Parsing %s...\n", opts.input_file);
    }

    Lexer lexer;
    lexer_init(&lexer, source);

    Parser parser;
    parser_init(&parser, &lexer);

    int stmt_count;
    Stmt **statements = parse_program(&parser, &stmt_count);

    if (parser.had_error) {
        fprintf(stderr, "Parse failed!\n");
        free(source);
        return 1;
    }

    if (opts.verbose) {
        printf("Parsed %d statements\n", stmt_count);
    }

    // Resolve variables (compute depth/slot indices - shared with interpreter)
    if (opts.verbose) {
        printf("Resolving variables...\n");
    }
    resolve_program(statements, stmt_count);

    // Name resolution across the whole module graph. This is a hard gate, and
    // deliberately the first one: an identifier nothing in scope explains
    // cannot be code-generated into anything but a C symbol that was never
    // defined, which surfaces as a GCC error about generated code instead of
    // a Hemlock error about the user's source.
    if (opts.verbose) {
        printf("Resolving names...\n");
    }
    {
        NameResolveResult *names =
            name_resolve_entry(opts.input_file, statements, stmt_count);
        if (names) {
            for (NameDiag *d = names->diags; d; d = d->next) {
                char *line = name_diag_format(d);
                if (line) {
                    fprintf(stderr, "%s\n", line);
                    free(line);
                }
            }
            int name_errors = names->error_count;
            name_resolve_result_free(names);
            if (name_errors > 0) {
                fprintf(stderr, "%d error%s generated\n",
                        name_errors, name_errors > 1 ? "s" : "");
                for (int i = 0; i < stmt_count; i++) {
                    stmt_free(statements[i]);
                }
                free(statements);
                free(source);
                return 1;
            }
        }
    }

    // Static lint / diagnostics (advisory by default). Flags well-typed,
    // memory-safe code that is almost certainly a mistake: unreachable code,
    // dead branches, self-assignment, modulo-by-zero, and (strict) unused
    // variables. Runs on the source as written — before the optimizer can
    // fold away dead branches — and is non-fatal unless --lint-error is given.
    if (opts.lint) {
        if (opts.verbose) {
            printf("Linting...\n");
        }
        LintContext *lc = lint_new(opts.input_file);
        if (lc) {
            lc->strict = opts.lint_strict;
            lc->errors_are_fatal = opts.lint_error;
            int lint_errors = lint_program(lc, statements, stmt_count);
            if (opts.verbose && lc->warning_count == 0 && lc->error_count == 0) {
                printf("Lint passed\n");
            }
            lint_free(lc);

            if (lint_errors > 0) {
                fprintf(stderr, "%d lint error%s found\n",
                        lint_errors, lint_errors > 1 ? "s" : "");
                for (int i = 0; i < stmt_count; i++) {
                    stmt_free(statements[i]);
                }
                free(statements);
                free(source);
                return 1;
            }
        }
    }

    // Optimize AST (constant folding, boolean simplification, strength reduction)
    // This runs before type checking to simplify patterns for analysis
    if (opts.verbose) {
        printf("Optimizing AST...\n");
    }
    OptimizationStats opt_stats = optimize_program(statements, stmt_count);
    if (opts.verbose && (opt_stats.constants_folded > 0 || opt_stats.literals_folded > 0 ||
                         opt_stats.booleans_simplified > 0 || opt_stats.strength_reductions > 0 ||
                         opt_stats.dead_code_eliminated > 0)) {
        printf("  Folded %d constants (%d literals), simplified %d booleans, %d strength reductions, %d dead-code eliminations\n",
               opt_stats.constants_folded, opt_stats.literals_folded,
               opt_stats.booleans_simplified, opt_stats.strength_reductions,
               opt_stats.dead_code_eliminated);
    }

    // Type check (if enabled - on by default)
    // type_ctx is kept for codegen optimization hints
    TypeCheckContext *type_ctx = NULL;
    if (opts.type_check) {
        if (opts.verbose) {
            printf("Type checking...\n");
        }

        type_ctx = type_check_new(opts.input_file);
        type_ctx->warn_implicit_any = opts.strict_types;
        int type_errors = type_check_program(type_ctx, statements, stmt_count);

        if (type_errors > 0) {
            fprintf(stderr, "%d type error%s found\n",
                    type_errors, type_errors > 1 ? "s" : "");
            type_check_free(type_ctx);
            for (int i = 0; i < stmt_count; i++) {
                stmt_free(statements[i]);
            }
            free(statements);
            free(source);
            return 1;
        }

        if (opts.verbose) {
            printf("Type checking passed\n");
        }

        // Note: for --check we do NOT exit here — the borrow checker below
        // also runs so that `--check` is a complete static-analysis pass.
        // type_ctx is kept alive for codegen optimization hints / borrow check.
    }

    // Borrow / ownership checking (Rust-like, advisory by default).
    // Runs as a non-fatal warning pass unless --borrow-error is given.
    if (opts.borrow_check) {
        if (opts.verbose) {
            printf("Borrow checking...\n");
        }
        BorrowContext *bc = borrow_check_new(opts.input_file);
        if (bc) {
            bc->strict = opts.borrow_strict;
            bc->errors_are_fatal = opts.borrow_error;
            int bc_errors = borrow_check_program(bc, statements, stmt_count);
            int bc_warnings = bc->warning_count;
            if (opts.verbose && bc_warnings == 0 && bc->error_count == 0) {
                printf("Borrow checking passed\n");
            }
            borrow_check_free(bc);

            if (bc_errors > 0) {
                fprintf(stderr, "%d borrow error%s found\n",
                        bc_errors, bc_errors > 1 ? "s" : "");
                if (type_ctx) type_check_free(type_ctx);
                for (int i = 0; i < stmt_count; i++) {
                    stmt_free(statements[i]);
                }
                free(statements);
                free(source);
                return 1;
            }
        }
    }

    // If --check was used, this is a static-analysis-only run (type + borrow
    // checking). Stop before code generation — e.g. `hemlockc --check f.hml &&
    // hemlock f.hml` to lint then interpret.
    if (opts.check_only) {
        if (!opts.verbose) {
            printf("%s: no errors\n", opts.input_file);
        }
        if (type_ctx) type_check_free(type_ctx);
        for (int i = 0; i < stmt_count; i++) {
            stmt_free(statements[i]);
        }
        free(statements);
        free(source);
        return 0;
    }

    // Determine C output file
    char *c_file;
    int c_file_allocated = 0;
    if (opts.c_output) {
        c_file = strdup(opts.c_output);
        c_file_allocated = 1;
    } else if (opts.emit_c_only) {
        // When -c is used with -o, use the output file as C output
        if (strcmp(opts.output_file, "a.out") != 0) {
            c_file = strdup(opts.output_file);
            c_file_allocated = 1;
        } else {
            c_file = make_c_filename(opts.input_file);
            c_file_allocated = 1;
        }
    } else {
        // Generate temp file
        c_file = make_temp_c_filename();
        if (!c_file) {
            fprintf(stderr, "error: Could not create temporary file\n");
            free(source);
            return 1;
        }
        c_file_allocated = 1;
    }

    // Open output file
    FILE *output = fopen(c_file, "w");
    if (!output) {
        fprintf(stderr, "error: Could not open output file '%s'\n", c_file);
        free(source);
        if (c_file_allocated) free(c_file);
        return 1;
    }

    // Generate C code
    if (opts.verbose) {
        printf("Generating C code to %s...\n", c_file);
    }

    // Initialize module cache for import support
    CompilerModuleCache *module_cache = compiler_module_cache_new(opts.input_file);

    CodegenContext *ctx = codegen_new(output);
    codegen_set_module_cache(ctx, module_cache);
    ctx->type_ctx = type_ctx;  // Pass type context for unboxing hints
    ctx->stack_check = opts.stack_check;  // Pass stack check setting
    // Note: ctx->optimize is already set in codegen_new() based on optimization level
    // Don't override it here - the type context is just for unboxing hints

    // Configure WASM target
    ctx->target_wasm = opts.target_wasm;

    // Source context for runtime error messages ([file:line] + source snippet).
    ctx->source_code = source;
    ctx->source_file = opts.input_file;

    // Configure sandbox if enabled
    if (opts.sandbox) {
        // Default sandbox flags: FFI, network, process, file write, raw pointers
        ctx->sandbox_flags = HML_SANDBOX_RESTRICT_FFI |
                            HML_SANDBOX_RESTRICT_NETWORK |
                            HML_SANDBOX_RESTRICT_PROCESS |
                            HML_SANDBOX_RESTRICT_FILE_WRITE |
                            HML_SANDBOX_RESTRICT_SIGNALS |
                            HML_SANDBOX_RESTRICT_UNSAFE_MEM;
        if (opts.sandbox_root) {
            ctx->sandbox_flags |= HML_SANDBOX_RESTRICT_FILE_READ;
            ctx->sandbox_root = opts.sandbox_root;
        }
    }

    codegen_program(ctx, statements, stmt_count);
    RuntimeDeps deps = ctx->deps;

    // Check for compilation errors
    int had_errors = ctx->error_count > 0;
    if (had_errors) {
        fprintf(stderr, "%d error%s generated\n", ctx->error_count, ctx->error_count > 1 ? "s" : "");
    }

    codegen_free(ctx);
    if (type_ctx) type_check_free(type_ctx);
    compiler_module_cache_free(module_cache);
    fclose(output);

    // If there were errors, cleanup and exit
    if (had_errors) {
        for (int i = 0; i < stmt_count; i++) {
            stmt_free(statements[i]);
        }
        free(statements);
        free(source);
        if (!opts.keep_c && !opts.c_output) {
            unlink(c_file);
        }
        if (c_file_allocated) free(c_file);
        return 1;
    }

    // Cleanup AST
    for (int i = 0; i < stmt_count; i++) {
        stmt_free(statements[i]);
    }
    free(statements);
    free(source);

    if (opts.emit_c_only) {
        if (opts.verbose) {
            printf("C code written to %s\n", c_file);
        }
        if (c_file_allocated) free(c_file);
        return 0;
    }

    // Compile C code
    if (opts.verbose) {
        printf("Compiling C code...\n");
    }

    int result = compile_c(&opts, c_file, deps);

    // Cleanup temp file
    if (!opts.keep_c && !opts.c_output) {
        if (opts.verbose) {
            printf("Removing temporary file %s\n", c_file);
        }
        unlink(c_file);
    }

    if (c_file_allocated) free(c_file);

    if (result == 0) {
        if (opts.verbose) {
            printf("Successfully compiled to %s\n", opts.output_file);
        }
    } else {
        fprintf(stderr, "C compilation failed with status %d\n", result);
    }

    return result;
}
