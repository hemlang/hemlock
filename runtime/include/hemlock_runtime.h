/*
 * Hemlock Runtime Library
 *
 * Main header file for the Hemlock runtime library.
 * Include this header in compiled Hemlock programs.
 */

#ifndef HEMLOCK_RUNTIME_H
#define HEMLOCK_RUNTIME_H

#include "hemlock_value.h"
#include <setjmp.h>

// ---- Non-unwinding setjmp on Windows/x64 ----
// mingw-w64 defines setjmp(BUF) as _setjmp(BUF, __builtin_frame_address(0)),
// which records a target frame; the CRT's longjmp then drives a full SEH
// unwind (RtlUnwindEx) back to it. Hemlock's throw deliberately does not
// unwind — hml_throw() runs no destructors and no defers, exactly like
// longjmp on POSIX — and unwinding through the generated closure frames
// crashed inside RtlVirtualUnwind on roughly one run in ten (a throw from
// inside an array.sort() comparator segfaulted before the catch block ran,
// with the throw depth deciding whether it survived).
//
// The CRT's longjmp skips the unwind when the jmp_buf's Frame field is 0, so
// zero it after setjmp has saved the registers. Passing a NULL frame instead
// only works on the msvcrt spelling: against the UCRT, _setjmp is #defined to
// GCC's __intrinsic_setjmpex builtin, which fills the buffer itself and stores
// the real frame regardless of the argument. Writing the field afterwards is
// independent of which spelling the toolchain picked.
//
// What this does and does not fix, measured (table in
// docs/advanced/windows.md):
//   - msvcrt (cross builds, Wine, MinGW GCC 8.3): 5/40 crashes -> 0/60.
//   - UCRT64 + GCC 16: no effect; the unwind still happens, ~1/25. That
//     residual crash predates this change and is a documented known issue.
//
// Do NOT "fix" the UCRT case with __builtin_setjmp/__builtin_longjmp. It looks
// ideal — no CRT, no unwinder, and it does give 0/60 on GCC 8.3 — but GCC's
// nonlocal-goto builtins do not work cross-function on x86_64 SEH targets with
// a modern GCC: on UCRT64/GCC 16 the jump lands on a garbage address and the
// same test crashes 25/25, with rip in no known function and every frame `??`.
// That trades an intermittent failure for a deterministic one. Define
// HEMLOCK_WIN32_CRT_SETJMP to leave setjmp completely alone, which is how that
// A/B was run (`--cc "gcc -DHEMLOCK_WIN32_CRT_SETJMP"`, and the same define on
// the runtime — applying it to only one side makes hml_throw jump on a buffer
// the other mechanism filled, which crashes every time and looks like a result).
//
// Normalizing the longjmp return to 1 is safe here: hml_throw is the only
// caller and always passes 1. Deliberately no temporary — a local modified
// between setjmp and longjmp would need to be volatile.
//
// <setjmp.h> is include-guarded and already included above, so nothing can
// redefine setjmp back afterwards.
#if defined(_WIN32) && defined(__x86_64__) && !defined(__EMSCRIPTEN__) && \
    !defined(HEMLOCK_WIN32_CRT_SETJMP)
#include <stddef.h>
_Static_assert(offsetof(_JUMP_BUFFER, Frame) == 0,
               "jmp_buf layout changed: Frame must be the first field");
#undef setjmp
#define setjmp(BUF) \
    (_setjmp((BUF), __builtin_frame_address(0)) \
        ? 1 \
        : (((_JUMP_BUFFER *)(void *)(BUF))->Frame = 0, 0))
#endif

// Forward declarations
typedef struct HmlClosureEnv HmlClosureEnv;

// ========== RUNTIME INITIALIZATION ==========

// Initialize the Hemlock runtime (call at start of main)
void hml_runtime_init(int argc, char **argv);

// Re-pin /dev/null onto any of fds 0/1/2 that have been closed. Called
// internally before lws_create_context to keep libwebsockets' Homebrew
// builtin plugins (which close stdin on macOS) from causing later
// open()/socket()/pipe() calls to land on the standard fd slots.
void hml_runtime_pin_stdio(void);

// Cleanup the Hemlock runtime (call at end of main)
void hml_runtime_cleanup(void);

// Get command-line arguments as Hemlock array
HmlValue hml_get_args(void);

// ========== WASM SUPPORT ==========

#ifdef __EMSCRIPTEN__
// Sync IDBFS persistent filesystem to IndexedDB
void hml_wasm_fs_sync(void);
#endif

// ========== SANDBOX CONFIGURATION ==========

// Sandbox restriction flags (must match hemlock_limits.h)
#define HML_SANDBOX_RESTRICT_FFI         0x0001
#define HML_SANDBOX_RESTRICT_NETWORK     0x0002
#define HML_SANDBOX_RESTRICT_PROCESS     0x0004
#define HML_SANDBOX_RESTRICT_FILE_WRITE  0x0008
#define HML_SANDBOX_RESTRICT_FILE_READ   0x0010
#define HML_SANDBOX_RESTRICT_SIGNALS     0x0020
#define HML_SANDBOX_RESTRICT_UNSAFE_MEM  0x0040
#define HML_SANDBOX_RESTRICT_ALL         0x007F

// Initialize sandbox mode (call after hml_runtime_init)
void hml_sandbox_init(int flags, const char *root_path);

// Check if sandbox restriction is active
int hml_sandbox_check(int restriction_flag);

// Check if file path is allowed (returns 1 if allowed, 0 if blocked)
int hml_sandbox_path_allowed(const char *path, int is_write);

// Throw sandbox violation error
__attribute__((noreturn, cold)) void hml_sandbox_error(const char *operation);

// Throw a catchable violation if HML_SANDBOX_RESTRICT_UNSAFE_MEM is active;
// otherwise return normally
void hml_sandbox_deny_unsafe_mem(const char *operation);

// ========== BINARY OPERATIONS ==========

typedef enum {
    HML_OP_ADD,
    HML_OP_SUB,
    HML_OP_MUL,
    HML_OP_DIV,
    HML_OP_MOD,
    HML_OP_EQUAL,
    HML_OP_NOT_EQUAL,
    HML_OP_LESS,
    HML_OP_LESS_EQUAL,
    HML_OP_GREATER,
    HML_OP_GREATER_EQUAL,
    HML_OP_AND,
    HML_OP_OR,
    HML_OP_BIT_AND,
    HML_OP_BIT_OR,
    HML_OP_BIT_XOR,
    HML_OP_LSHIFT,
    HML_OP_RSHIFT,
} HmlBinaryOp;

// Perform binary operation with automatic type promotion
HmlValue hml_binary_op(HmlBinaryOp op, HmlValue left, HmlValue right);
// Same as hml_binary_op, but wraps on i32/i64 overflow (@overflow(wrap))
HmlValue hml_binary_op_wrap(HmlBinaryOp op, HmlValue left, HmlValue right);

// The interpreter's switch uses values_equal_loose: compare numeric
// operands as doubles, with runes in a separate equality domain. Outside
// the exact-integer range two distinct keys may round to the same double,
// so use the ordered comparisons there, too.
static inline int hml_is_int_switchable(HmlValue v) {
    if (v.type == HML_VAL_I64) return v.as.as_i64 > -(1LL << 53) && v.as.as_i64 < (1LL << 53);
    if (v.type == HML_VAL_U64) return v.as.as_u64 < (1ULL << 53);
    return v.type >= HML_VAL_I8 && v.type <= HML_VAL_U32;
}

static inline int hml_switch_equal(HmlValue a, HmlValue b) {
    if (a.type <= HML_VAL_F64 && b.type <= HML_VAL_F64) return hml_to_f64(a) == hml_to_f64(b);
    return hml_to_bool(hml_binary_op(HML_OP_EQUAL, a, b));
}

HmlValue hml_value_inc(HmlValue val);  // ++: preserves type, wraps on overflow
HmlValue hml_value_dec(HmlValue val);  // --: preserves type, wraps on overflow

// ========== UNARY OPERATIONS ==========

typedef enum {
    HML_UNARY_NOT,
    HML_UNARY_NEGATE,
    HML_UNARY_BIT_NOT,
} HmlUnaryOp;

HmlValue hml_unary_op(HmlUnaryOp op, HmlValue operand);
// Same as hml_unary_op, but wraps on i32/i64 INT_MIN negation (@overflow(wrap))
HmlValue hml_unary_op_wrap(HmlUnaryOp op, HmlValue operand);

// Type-preserving ++/-- (u16 wraps at 65536, i64 stays i64, floats keep width)
HmlValue hml_value_inc(HmlValue val);
HmlValue hml_value_dec(HmlValue val);

// ========== BUILTIN FUNCTIONS ==========

// I/O
void hml_print(HmlValue val);
void hml_eprint(HmlValue val);
void hml_print_value(HmlValue val);    // Print without newline
void hml_eprint_value(HmlValue val);   // Print to stderr without newline
void hml_print_newline(void);          // Print newline only
void hml_write_flush(void);            // Flush stdout (for write() builtin)
void hml_eprint_newline(void);         // Print newline to stderr only
HmlValue hml_read_line(void);

// I/O builtins as first-class functions (for defer, higher-order functions, etc.)
HmlValue hml_builtin_print(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_println(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_write(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_eprint(HmlClosureEnv *env, HmlValue val);

// Type checking
const char* hml_typeof(HmlValue val);
int32_t hml_typeid(HmlValue val);
void hml_check_type(HmlValue val, HmlValueType expected, const char *var_name);
int hml_values_equal(HmlValue left, HmlValue right);

// Type conversion with range checking (used for typed variable declarations)
// Inline fast path lets GCC fold away no-op conversions (e.g. assigning an
// unboxed i32 expression back to an i32 local) and lossless widening casts
// instead of blocking constant propagation behind an out-of-line runtime call.
HmlValue hml_convert_to_type_slow(HmlValue val, HmlValueType target_type);
static inline HmlValue hml_convert_to_type(HmlValue val, HmlValueType target_type) {
    if (HML_LIKELY(val.type == target_type)) return val;
    if (val.type == HML_VAL_I32 && target_type == HML_VAL_I64) return hml_val_i64((int64_t)val.as.as_i32);
    if (val.type == HML_VAL_I32 && target_type == HML_VAL_F64) return hml_val_f64((double)val.as.as_i32);
    if (val.type == HML_VAL_I64 && target_type == HML_VAL_F64) return hml_val_f64((double)val.as.as_i64);
    return hml_convert_to_type_slow(val, target_type);
}

// Type conversion that allows string parsing (for type constructors like i32("42"))
HmlValue hml_parse_string_to_type_slow(HmlValue val, HmlValueType target_type);
static inline HmlValue hml_parse_string_to_type(HmlValue val, HmlValueType target_type) {
    if (HML_LIKELY(val.type == target_type)) return val;
    if (val.type == HML_VAL_I32 && target_type == HML_VAL_I64) return hml_val_i64((int64_t)val.as.as_i32);
    if (val.type == HML_VAL_I32 && target_type == HML_VAL_F64) return hml_val_f64((double)val.as.as_i32);
    if (val.type == HML_VAL_I64 && target_type == HML_VAL_F64) return hml_val_f64((double)val.as.as_i64);
    return hml_parse_string_to_type_slow(val, target_type);
}

// Assertions
void hml_assert(HmlValue condition, HmlValue message);
__attribute__((noreturn, cold)) void hml_panic(HmlValue message);

// Command execution
HmlValue hml_exec(HmlValue command);
HmlValue hml_exec_with_args(HmlValue command, HmlValue args_array);  // Safe version with separate args
HmlValue hml_exec_argv(HmlValue args_array, HmlValue opts);  // Safe version without shell

// ========== MATH OPERATIONS ==========

HmlValue hml_sqrt(HmlValue x);
HmlValue hml_sin(HmlValue x);
HmlValue hml_cos(HmlValue x);
HmlValue hml_tan(HmlValue x);
HmlValue hml_asin(HmlValue x);
HmlValue hml_acos(HmlValue x);
HmlValue hml_atan(HmlValue x);
HmlValue hml_floor(HmlValue x);
HmlValue hml_ceil(HmlValue x);
HmlValue hml_round(HmlValue x);
HmlValue hml_trunc(HmlValue x);
HmlValue hml_floori(HmlValue x);
HmlValue hml_ceili(HmlValue x);
HmlValue hml_roundi(HmlValue x);
HmlValue hml_trunci(HmlValue x);
HmlValue hml_div(HmlValue a, HmlValue b);
HmlValue hml_divi(HmlValue a, HmlValue b);
HmlValue hml_abs(HmlValue x);
HmlValue hml_pow(HmlValue base, HmlValue exp);
HmlValue hml_exp(HmlValue x);
HmlValue hml_log(HmlValue x);
HmlValue hml_min(HmlValue a, HmlValue b);
HmlValue hml_max(HmlValue a, HmlValue b);
HmlValue hml_clamp(HmlValue x, HmlValue min_val, HmlValue max_val);
HmlValue hml_log10(HmlValue x);
HmlValue hml_log2(HmlValue x);
HmlValue hml_atan2(HmlValue y, HmlValue x);
HmlValue hml_rand(void);
HmlValue hml_rand_range(HmlValue min_val, HmlValue max_val);
HmlValue hml_seed_val(HmlValue seed);
void hml_seed(HmlValue seed);

// Builtin wrappers for compiler (match calling convention: HmlClosureEnv*, args...)
HmlValue hml_builtin_sin(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_cos(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_tan(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_asin(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_acos(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_atan(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_atan2(HmlClosureEnv *env, HmlValue y, HmlValue x);
HmlValue hml_builtin_sqrt(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_pow(HmlClosureEnv *env, HmlValue base, HmlValue exp);
HmlValue hml_builtin_exp(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_log(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_log10(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_log2(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_floor(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_ceil(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_round(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_trunc(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_floori(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_ceili(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_roundi(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_trunci(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_div(HmlClosureEnv *env, HmlValue a, HmlValue b);
HmlValue hml_builtin_divi(HmlClosureEnv *env, HmlValue a, HmlValue b);
HmlValue hml_builtin_abs(HmlClosureEnv *env, HmlValue x);
HmlValue hml_builtin_min(HmlClosureEnv *env, HmlValue a, HmlValue b);
HmlValue hml_builtin_max(HmlClosureEnv *env, HmlValue a, HmlValue b);
HmlValue hml_builtin_clamp(HmlClosureEnv *env, HmlValue x, HmlValue lo, HmlValue hi);
HmlValue hml_builtin_rand(HmlClosureEnv *env);
HmlValue hml_builtin_rand_range(HmlClosureEnv *env, HmlValue min_val, HmlValue max_val);
HmlValue hml_builtin_seed(HmlClosureEnv *env, HmlValue seed);

// ========== TIME OPERATIONS ==========

HmlValue hml_now(void);
HmlValue hml_time_ms(void);
HmlValue hml_clock(void);
void hml_sleep(HmlValue seconds);

// Time builtin wrappers
HmlValue hml_builtin_now(HmlClosureEnv *env);
HmlValue hml_builtin_time_ms(HmlClosureEnv *env);
HmlValue hml_builtin_clock(HmlClosureEnv *env);
HmlValue hml_builtin_sleep(HmlClosureEnv *env, HmlValue seconds);

// ========== FRAME LOOP ==========
// Drives per-frame work without sleep(). Under WASM this hands the callback
// to the host's frame scheduler, which is what lets a browser build link
// without Asyncify (see runtime/src/builtins_mainloop.c).

void hml_main_loop(HmlValue callback, HmlValue fps);
void hml_main_loop_stop(void);

HmlValue hml_builtin_main_loop(HmlClosureEnv *env, HmlValue callback, HmlValue fps);
HmlValue hml_builtin_main_loop_stop(HmlClosureEnv *env);

// ========== DATETIME OPERATIONS ==========

HmlValue hml_localtime(HmlValue timestamp);
HmlValue hml_gmtime(HmlValue timestamp);
HmlValue hml_mktime(HmlValue time_obj);
HmlValue hml_strftime(HmlValue format, HmlValue time_obj);

// Datetime builtin wrappers
HmlValue hml_builtin_localtime(HmlClosureEnv *env, HmlValue timestamp);
HmlValue hml_builtin_gmtime(HmlClosureEnv *env, HmlValue timestamp);
HmlValue hml_builtin_mktime(HmlClosureEnv *env, HmlValue time_obj);
HmlValue hml_builtin_strftime(HmlClosureEnv *env, HmlValue format, HmlValue time_obj);

// ========== ENVIRONMENT OPERATIONS ==========

HmlValue hml_getenv(HmlValue name);
void hml_setenv(HmlValue name, HmlValue value);
__attribute__((noreturn)) void hml_exit(HmlValue code);
HmlValue hml_get_pid(void);
HmlValue hml_exec(HmlValue command);
HmlValue hml_exec_with_args(HmlValue command, HmlValue args_array);
HmlValue hml_exec_argv(HmlValue args_array, HmlValue opts);

// Environment builtin wrappers
HmlValue hml_builtin_getenv(HmlClosureEnv *env, HmlValue name);
HmlValue hml_builtin_setenv(HmlClosureEnv *env, HmlValue name, HmlValue value);
HmlValue hml_builtin_unsetenv(HmlClosureEnv *env, HmlValue name);
HmlValue hml_builtin_exit(HmlClosureEnv *env, HmlValue code);
HmlValue hml_builtin_get_pid(HmlClosureEnv *env);
HmlValue hml_builtin_exec(HmlClosureEnv *env, HmlValue command, HmlValue args_array);
HmlValue hml_builtin_exec_with_args(HmlClosureEnv *env, HmlValue command, HmlValue args_array);
HmlValue hml_builtin_exec_argv(HmlClosureEnv *env, HmlValue args_array, HmlValue opts);

// ========== PROCESS OPERATIONS ==========

HmlValue hml_getppid(void);
HmlValue hml_getuid(void);
HmlValue hml_geteuid(void);
HmlValue hml_getgid(void);
HmlValue hml_getegid(void);
HmlValue hml_unsetenv(HmlValue name);
HmlValue hml_kill(HmlValue pid, HmlValue sig);
HmlValue hml_fork(void);
HmlValue hml_wait(void);
HmlValue hml_waitpid(HmlValue pid, HmlValue options);
HmlValue hml_posix_spawn(HmlValue argv, HmlValue opts);
__attribute__((noreturn)) void hml_abort(void);

// Pipe operations
HmlValue hml_pipe(void);
HmlValue hml_close_fd(HmlValue fd);
HmlValue hml_read_fd(HmlValue fd, HmlValue size);
HmlValue hml_write_fd(HmlValue fd, HmlValue data);
HmlValue hml_dup2(HmlValue oldfd, HmlValue newfd);

// Process builtin wrappers
HmlValue hml_builtin_getppid(HmlClosureEnv *env);
HmlValue hml_builtin_getuid(HmlClosureEnv *env);
HmlValue hml_builtin_geteuid(HmlClosureEnv *env);
HmlValue hml_builtin_getgid(HmlClosureEnv *env);
HmlValue hml_builtin_getegid(HmlClosureEnv *env);
HmlValue hml_builtin_kill(HmlClosureEnv *env, HmlValue pid, HmlValue sig);
HmlValue hml_builtin_fork(HmlClosureEnv *env);
HmlValue hml_builtin_wait(HmlClosureEnv *env);
HmlValue hml_builtin_waitpid(HmlClosureEnv *env, HmlValue pid, HmlValue options);
HmlValue hml_builtin_posix_spawn(HmlClosureEnv *env, HmlValue argv, HmlValue opts);
HmlValue hml_builtin_abort(HmlClosureEnv *env);

// Pipe builtin wrappers
HmlValue hml_builtin_pipe(HmlClosureEnv *env);
HmlValue hml_builtin_close_fd(HmlClosureEnv *env, HmlValue fd);
HmlValue hml_builtin_read_fd(HmlClosureEnv *env, HmlValue fd, HmlValue size);
HmlValue hml_builtin_write_fd(HmlClosureEnv *env, HmlValue fd, HmlValue data);
HmlValue hml_builtin_dup2(HmlClosureEnv *env, HmlValue oldfd, HmlValue newfd);

// ========== I/O OPERATIONS ==========

HmlValue hml_read_line(void);

// ========== TYPE OPERATIONS ==========

HmlValue hml_sizeof(HmlValue type_name);

// ========== STRING OPERATIONS ==========

HmlValue hml_string_concat(HmlValue a, HmlValue b);
HmlValue hml_string_concat_display(HmlValue a, HmlValue b);  // Template strings: display formatting
HmlValue hml_string_append_inplace(HmlValue *dest, HmlValue src);  // For x = x + y pattern
HmlValue hml_to_string_concat(HmlValue val);  // `+` concat: arrays/objects JSON-serialized
HmlValue hml_string_concat3(HmlValue a, HmlValue b, HmlValue c);
HmlValue hml_string_concat4(HmlValue a, HmlValue b, HmlValue c, HmlValue d);
HmlValue hml_string_concat5(HmlValue a, HmlValue b, HmlValue c, HmlValue d, HmlValue e);
HmlValue hml_string_length(HmlValue str);
HmlValue hml_string_byte_length(HmlValue str);
HmlValue hml_string_char_count(HmlValue str);  // UTF-8 codepoint count
HmlValue hml_string_char_at(HmlValue str, HmlValue index);
HmlValue hml_string_byte_at(HmlValue str, HmlValue index);
HmlValue hml_string_rune_at(HmlValue str, HmlValue index);
HmlValue hml_string_next_rune(HmlString *s, int32_t *byte_pos);  // UTF-8 aware rune at char index
HmlValue hml_string_substr(HmlValue str, HmlValue start, HmlValue length);
HmlValue hml_string_substr_from(HmlValue str, HmlValue start);  // substr(start) to end of string
HmlValue hml_string_slice(HmlValue str, HmlValue start, HmlValue end);
HmlValue hml_string_find(HmlValue str, HmlValue needle);
HmlValue hml_string_rfind(HmlValue str, HmlValue needle);  // last occurrence (byte index)
HmlValue hml_string_contains(HmlValue str, HmlValue needle);
HmlValue hml_string_split(HmlValue str, HmlValue delimiter);
HmlValue hml_string_trim(HmlValue str);
HmlValue hml_string_trim_start(HmlValue str);
HmlValue hml_string_trim_end(HmlValue str);
HmlValue hml_string_to_upper(HmlValue str);
HmlValue hml_string_to_lower(HmlValue str);
HmlValue hml_string_starts_with(HmlValue str, HmlValue prefix);
HmlValue hml_string_ends_with(HmlValue str, HmlValue suffix);
HmlValue hml_string_replace(HmlValue str, HmlValue old, HmlValue new_str);
HmlValue hml_string_replace_all(HmlValue str, HmlValue old, HmlValue new_str);
HmlValue hml_string_repeat(HmlValue str, HmlValue count);
HmlValue hml_string_concat_many(HmlValue arr);  // Concatenate array of strings

// String index access (returns rune)
HmlValue hml_string_index(HmlValue str, HmlValue index);
void hml_string_index_assign(HmlValue str, HmlValue index, HmlValue rune);
// Variable-slot variant: copy-on-writes immortal (pooled) strings into the
// slot before mutating, so `s[i] = c` on a 1-char literal cannot corrupt the
// shared ASCII pool. Codegen uses this whenever the target is a plain variable.
void hml_string_index_assign_var(HmlValue *slot, HmlValue index, HmlValue rune);

// String to array conversion
HmlValue hml_string_chars(HmlValue str);   // Returns array of runes
HmlValue hml_string_bytes(HmlValue str);   // Returns array of u8 bytes
HmlValue hml_string_byte_ptr(HmlValue str); // Returns raw pointer to string bytes
HmlValue hml_string_to_bytes(HmlValue str); // Converts string to buffer

// ========== ARRAY OPERATIONS ==========

void hml_array_push(HmlValue arr, HmlValue val);
HmlValue hml_array_pop(HmlValue arr);
HmlValue hml_array_shift(HmlValue arr);
void hml_array_unshift(HmlValue arr, HmlValue val);
void hml_array_insert(HmlValue arr, HmlValue index, HmlValue val);
HmlValue hml_array_remove(HmlValue arr, HmlValue index);
HmlValue hml_array_find(HmlValue arr, HmlValue val);
HmlValue hml_array_contains(HmlValue arr, HmlValue val);
HmlValue hml_array_slice(HmlValue arr, HmlValue start, HmlValue end);
HmlValue hml_array_join(HmlValue arr, HmlValue delimiter);
HmlValue hml_array_concat(HmlValue arr1, HmlValue arr2);
void hml_array_reverse(HmlValue arr);
HmlValue hml_array_first(HmlValue arr);
HmlValue hml_array_last(HmlValue arr);
void hml_array_clear(HmlValue arr);
void hml_array_reserve(HmlValue arr, HmlValue capacity);
HmlValue hml_array_length(HmlValue arr);

// Array index access
HmlValue hml_array_get(HmlValue arr, HmlValue index);
void hml_array_set(HmlValue arr, HmlValue index, HmlValue val);

// Typed array support
void hml_array_set_element_type(HmlValue arr, HmlValueType element_type);
HmlValue hml_validate_typed_array(HmlValue arr, HmlValueType element_type);
HmlValue hml_validate_typed_array_object(HmlValue arr, const char *type_name);

// Higher-order array operations
HmlValue hml_array_map(HmlValue arr, HmlValue callback);
HmlValue hml_array_filter(HmlValue arr, HmlValue predicate);
HmlValue hml_array_reduce(HmlValue arr, HmlValue reducer, HmlValue initial);
HmlValue hml_array_reduce_n(HmlValue arr, HmlValue reducer, HmlValue initial, int has_initial);
HmlValue hml_array_every(HmlValue arr, HmlValue predicate);
HmlValue hml_array_some(HmlValue arr, HmlValue predicate);
HmlValue hml_array_index_of(HmlValue arr, HmlValue value);
HmlValue hml_array_last_index_of(HmlValue arr, HmlValue value);
HmlValue hml_array_find_index(HmlValue arr, HmlValue predicate);
HmlValue hml_array_flat(HmlValue arr);
void hml_array_sort(HmlValue arr, HmlValue comparator);
void hml_array_fill(HmlValue arr, HmlValue value, HmlValue start, HmlValue end);

// ========== OBJECT OPERATIONS ==========

HmlValue hml_object_get_field(HmlValue obj, const char *field);
HmlValue hml_object_get_field_required(HmlValue obj, const char *field);  // Throws if field not found
// Property access variant: like hml_object_get_field_required, but if the
// field holds a function it returns a copy with 'self' bound to the object
// (method extraction semantics, matching the interpreter).
HmlValue hml_object_get_field_bound(HmlValue obj, const char *field);
void hml_object_set_field(HmlValue obj, const char *field, HmlValue val);
int hml_value_coerce_to_key(HmlValue val, char *buf, size_t buf_size);  // Convert value to string key
HmlValue hml_object_get_field_coerce(HmlValue obj, HmlValue key);  // Non-string key auto-coerced to string
void hml_object_set_field_coerce(HmlValue obj, HmlValue key, HmlValue val);  // Non-string key auto-coerced to string
int hml_object_has_field(HmlValue obj, const char *field);
int hml_object_delete_field(HmlValue obj, const char *field);  // Returns 1 if deleted, 0 if not found
int hml_object_num_fields(HmlValue obj);

// Current element count of a for-in iterable (array/object/string).
// Re-evaluated every iteration so mutation during iteration is observed,
// matching the interpreter's live length check.
int32_t hml_iter_length(HmlValue v);
HmlValue hml_object_key_at(HmlValue obj, int index);
HmlValue hml_object_value_at(HmlValue obj, int index);
HmlValue hml_object_keys(HmlValue obj);
HmlValue hml_object_values(HmlValue obj);
HmlValue hml_object_entries(HmlValue obj);

// ========== SERIALIZATION (JSON) ==========

// Serialize a value to JSON string
HmlValue hml_serialize(HmlValue val);

// Deserialize JSON string to value
HmlValue hml_deserialize(HmlValue json_str);

// ========== MEMORY OPERATIONS ==========

HmlValue hml_alloc(int32_t size);
HmlValue hml_buffer_new(int32_t size);
void hml_free(HmlValue ptr_or_buffer);
void hml_free_owned(HmlValue *ptr_or_buffer);
HmlValue hml_realloc(HmlValue ptr, int32_t new_size);
void hml_memset(HmlValue ptr, uint8_t byte_val, int32_t size);
void hml_memcpy(HmlValue dest, HmlValue src, int32_t size);
int32_t hml_sizeof_type(HmlValueType type);
HmlValue hml_talloc(HmlValue type_name, HmlValue count);
HmlValue hml_builtin_talloc(HmlClosureEnv *env, HmlValue type_name, HmlValue count);

// Buffer operations
HmlValue hml_buffer_get(HmlValue buf, HmlValue index);
void hml_buffer_set(HmlValue buf, HmlValue index, HmlValue val);
HmlValue hml_buffer_length(HmlValue buf);
HmlValue hml_buffer_capacity(HmlValue buf);
HmlValue hml_buffer_slice(HmlValue buf, HmlValue start, HmlValue end);
HmlValue hml_buffer_to_string(HmlValue buf);

// Buffer typed write methods (bounds-checked, explicit endianness)
void hml_buffer_write_u8(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_i8(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_u16_le(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_u16_be(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_i16_le(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_i16_be(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_u32_le(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_u32_be(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_i32_le(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_i32_be(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_i64_le(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_i64_be(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_u64_le(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_u64_be(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_f32_le(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_f32_be(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_f64_le(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_f64_be(HmlValue buf, HmlValue offset, HmlValue value);
void hml_buffer_write_bytes(HmlValue buf, HmlValue offset, HmlValue src, HmlValue len);

// Buffer typed read methods (bounds-checked, explicit endianness)
HmlValue hml_buffer_read_u8(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_i8(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_u16_le(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_u16_be(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_i16_le(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_i16_be(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_u32_le(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_u32_be(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_i32_le(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_i32_be(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_i64_le(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_i64_be(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_u64_le(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_u64_be(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_f32_le(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_f32_be(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_f64_le(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_f64_be(HmlValue buf, HmlValue offset);
HmlValue hml_buffer_read_bytes(HmlValue buf, HmlValue offset, HmlValue len);

// Pointer index operations (unsafe, no bounds checking)
HmlValue hml_ptr_get(HmlValue ptr, HmlValue index);
void hml_ptr_set(HmlValue ptr, HmlValue index, HmlValue val);

// FFI callback operations
HmlValue hml_callback_create(HmlValue fn, HmlValue arg_types, HmlValue ret_type);
void hml_callback_free(HmlValue callback);

// ========== FUNCTION CALLS ==========

// Global self reference for method calls (thread-local for safety)
extern __thread HmlValue hml_self;

// Call a function value with arguments (honors bound 'self' on extracted methods)
HmlValue hml_call_function(HmlValue fn, HmlValue *args, int num_args);

// Raw dispatch that ignores any bound 'self' on the callee (used by
// hml_call_method, which sets hml_self from the explicit receiver)
HmlValue hml_call_function_no_bind(HmlValue fn, HmlValue *args, int num_args);

// Copy a function value with 'self' bound to the given object (method extraction)
HmlValue hml_function_bind_self(HmlValue fn, HmlValue self_obj);

// Call a function with named arguments (reorders args to match parameter names)
HmlValue hml_call_function_named(HmlValue fn, HmlValue *args, const char **arg_names, int num_args);

// Call a method on an object (sets hml_self before calling)
HmlValue hml_call_method(HmlValue obj, const char *method, HmlValue *args, int num_args);

// ========== EXCEPTION HANDLING ==========

// Exception context using setjmp/longjmp
typedef struct HmlExceptionContext {
    jmp_buf exception_buf;
    volatile HmlValue exception_value; // Changed between setjmp and longjmp
    int heap_allocated;
    int is_active;
    int call_depth;     // hml_g_call_depth when pushed; restored by hml_throw
    struct HmlExceptionContext *prev;
} HmlExceptionContext;

// Exception stack management
HmlExceptionContext* hml_exception_push(void);
void hml_exception_push_stack(HmlExceptionContext *ctx);
void hml_exception_pop(void);
__attribute__((noreturn, cold)) void hml_throw(HmlValue exception_value);
HmlValue hml_exception_get_value(void);

// Runtime error helper - throws catchable exception with formatted message
// Note: This function may return (via longjmp) to an exception handler,
// but the code after the call site will not execute.
__attribute__((noreturn, cold)) void hml_runtime_error(const char *format, ...);

// Fatal, non-catchable error: prints "Runtime error: <msg>" and exits.
__attribute__((noreturn, cold)) void hml_fatal_error(const char *message);

// Located variant: "[file:line] message" plus source line + caret.
__attribute__((noreturn, cold)) void hml_runtime_error_loc(const char *format, ...);

// Line-only variant: "[line N] message" with no file path or source snippet.
__attribute__((noreturn, cold)) void hml_runtime_error_line(const char *format, ...);

// Source context for runtime error messages. Set once at program start by
// generated main(); hml_error_line is updated per statement by generated code.
void hml_set_source(const char *file, const char *code);
const char *hml_get_source_file(void);
extern _Thread_local int hml_error_line;

// ========== DEFER SUPPORT ==========

typedef void (*HmlDeferFn)(void *arg);

void hml_defer_push(HmlDeferFn fn, void *arg);
void hml_defer_push_call(HmlValue fn);
void hml_defer_push_call_with_args(HmlValue fn, HmlValue *args, int num_args);
void hml_defer_pop_and_execute(void);
void hml_defer_execute_all(void);

// Per-function defer frames: a function with defers records the stack mark at
// entry and drains only its own entries on exit, so a callee's return doesn't
// run the caller's defers.
void* hml_defer_frame_begin(void);
void hml_defer_execute_frame(void *mark);
// Exception unwinding past a function with defers: run the frame's defers
// with `exception` (consumed) pending, then rethrow it. A defer that throws
// replaces the pending exception (the replaced one is released) and the
// remaining defers still run, as in the interpreter.
__attribute__((noreturn)) void hml_defer_unwind_frame(void *mark, HmlValue exception);

// ========== ASYNC/CONCURRENCY ==========

// Task management
HmlValue hml_spawn(HmlValue fn, HmlValue *args, int num_args);
HmlValue hml_spawn_with(HmlValue options, HmlValue fn, HmlValue *args, int num_args);
HmlValue hml_join(HmlValue task);
void hml_detach(HmlValue task);
void hml_task_debug_info(HmlValue task);
HmlValue hml_get_default_stack_size(void);
void hml_set_default_stack_size(HmlValue size);

// Function application
HmlValue hml_apply(HmlValue fn, HmlValue args_array);

// Channels
HmlValue hml_channel(int32_t capacity);
void hml_channel_send(HmlValue channel, HmlValue value);
HmlValue hml_channel_recv(HmlValue channel);
HmlValue hml_channel_recv_timeout(HmlValue channel, HmlValue timeout_ms);
HmlValue hml_channel_send_timeout(HmlValue channel, HmlValue value, HmlValue timeout_ms);
void hml_channel_close(HmlValue channel);
HmlValue hml_select(HmlValue channels, HmlValue timeout);
HmlValue hml_poll(HmlValue fds, HmlValue timeout);

// Env-first wrappers for builtins used as first-class function values.
// (Defined in builtins_func.c — see the comment there.) The function-value
// dispatch path calls f(env, args...); these give the raw builtins that
// signature so arguments don't shift by one.
HmlValue hml_builtin_poll(HmlClosureEnv *env, HmlValue fds, HmlValue timeout);
HmlValue hml_builtin_open(HmlClosureEnv *env, HmlValue path, HmlValue mode);
HmlValue hml_builtin_raise(HmlClosureEnv *env, HmlValue signum);
HmlValue hml_builtin_signal(HmlClosureEnv *env, HmlValue signum, HmlValue handler);
HmlValue hml_builtin_string_concat_many(HmlClosureEnv *env, HmlValue arr);
HmlValue hml_builtin_task_debug_info(HmlClosureEnv *env, HmlValue task);

// ========== FILE I/O ==========

HmlValue hml_open(HmlValue path, HmlValue mode);
HmlValue hml_open_fd(HmlValue path, HmlValue mode);
HmlValue hml_fileno(HmlValue file);
HmlValue hml_file_read(HmlValue file, HmlValue size);
HmlValue hml_file_read_all(HmlValue file);
HmlValue hml_file_write(HmlValue file, HmlValue data);
HmlValue hml_file_seek(HmlValue file, HmlValue position);
HmlValue hml_file_tell(HmlValue file);
void hml_file_close(HmlValue file);
HmlValue hml_file_read_bytes(HmlValue file, HmlValue size);
HmlValue hml_file_read_binary(HmlValue file, HmlValue size);
HmlValue hml_file_read_binary_all(HmlValue file);
HmlValue hml_file_write_bytes(HmlValue file, HmlValue data);

// File I/O builtin wrappers
HmlValue hml_builtin_open_fd(HmlClosureEnv *env, HmlValue path, HmlValue mode);
HmlValue hml_builtin_fileno(HmlClosureEnv *env, HmlValue file);

// ========== FILESYSTEM OPERATIONS ==========

HmlValue hml_exists(HmlValue path);
HmlValue hml_read_file(HmlValue path);
HmlValue hml_write_file(HmlValue path, HmlValue content);
HmlValue hml_append_file(HmlValue path, HmlValue content);
HmlValue hml_remove_file(HmlValue path);
HmlValue hml_rename_file(HmlValue old_path, HmlValue new_path);
HmlValue hml_copy_file(HmlValue src_path, HmlValue dest_path);
HmlValue hml_is_file(HmlValue path);
HmlValue hml_is_dir(HmlValue path);
HmlValue hml_file_stat(HmlValue path);

// ========== DIRECTORY OPERATIONS ==========

HmlValue hml_make_dir(HmlValue path, HmlValue mode);
HmlValue hml_remove_dir(HmlValue path);
HmlValue hml_list_dir(HmlValue path);
HmlValue hml_cwd(void);
HmlValue hml_chdir(HmlValue path);
HmlValue hml_absolute_path(HmlValue path);

// ========== FILESYSTEM BUILTIN WRAPPERS ==========

HmlValue hml_builtin_exists(HmlClosureEnv *env, HmlValue path);
HmlValue hml_builtin_read_file(HmlClosureEnv *env, HmlValue path);
HmlValue hml_builtin_write_file(HmlClosureEnv *env, HmlValue path, HmlValue content);
HmlValue hml_builtin_append_file(HmlClosureEnv *env, HmlValue path, HmlValue content);
HmlValue hml_builtin_remove_file(HmlClosureEnv *env, HmlValue path);
HmlValue hml_builtin_rename(HmlClosureEnv *env, HmlValue old_path, HmlValue new_path);
HmlValue hml_builtin_copy_file(HmlClosureEnv *env, HmlValue src, HmlValue dest);
HmlValue hml_builtin_is_file(HmlClosureEnv *env, HmlValue path);
HmlValue hml_builtin_is_dir(HmlClosureEnv *env, HmlValue path);
HmlValue hml_builtin_file_stat(HmlClosureEnv *env, HmlValue path);
HmlValue hml_builtin_make_dir(HmlClosureEnv *env, HmlValue path, HmlValue mode);
HmlValue hml_builtin_remove_dir(HmlClosureEnv *env, HmlValue path);
HmlValue hml_builtin_list_dir(HmlClosureEnv *env, HmlValue path);
HmlValue hml_builtin_cwd(HmlClosureEnv *env);
HmlValue hml_builtin_chdir(HmlClosureEnv *env, HmlValue path);
HmlValue hml_builtin_absolute_path(HmlClosureEnv *env, HmlValue path);

// ========== SYSTEM INFO OPERATIONS ==========

HmlValue hml_platform(void);
HmlValue hml_arch(void);
HmlValue hml_hostname(void);
HmlValue hml_username(void);
HmlValue hml_homedir(void);
HmlValue hml_cpu_count(void);
HmlValue hml_total_memory(void);
HmlValue hml_free_memory(void);
HmlValue hml_os_version(void);
HmlValue hml_os_name(void);
HmlValue hml_tmpdir(void);
HmlValue hml_uptime(void);

// System info builtin wrappers
HmlValue hml_builtin_platform(HmlClosureEnv *env);
HmlValue hml_builtin_arch(HmlClosureEnv *env);
HmlValue hml_builtin_hostname(HmlClosureEnv *env);
HmlValue hml_builtin_username(HmlClosureEnv *env);
HmlValue hml_builtin_homedir(HmlClosureEnv *env);
HmlValue hml_builtin_cpu_count(HmlClosureEnv *env);
HmlValue hml_builtin_total_memory(HmlClosureEnv *env);
HmlValue hml_builtin_free_memory(HmlClosureEnv *env);
HmlValue hml_builtin_os_version(HmlClosureEnv *env);
HmlValue hml_builtin_os_name(HmlClosureEnv *env);
HmlValue hml_builtin_tmpdir(HmlClosureEnv *env);
HmlValue hml_builtin_uptime(HmlClosureEnv *env);

// ========== COMPRESSION OPERATIONS ==========

HmlValue hml_zlib_compress(HmlValue data, HmlValue level);
HmlValue hml_zlib_decompress(HmlValue data, HmlValue max_size);
HmlValue hml_gzip_compress(HmlValue data, HmlValue level);
HmlValue hml_gzip_decompress(HmlValue data, HmlValue max_size);
HmlValue hml_zlib_compress_bound(HmlValue source_len);
HmlValue hml_crc32_val(HmlValue data);
HmlValue hml_adler32_val(HmlValue data);

// Compression builtin wrappers
HmlValue hml_builtin_zlib_compress(HmlClosureEnv *env, HmlValue data, HmlValue level);
HmlValue hml_builtin_zlib_decompress(HmlClosureEnv *env, HmlValue data, HmlValue max_size);
HmlValue hml_builtin_gzip_compress(HmlClosureEnv *env, HmlValue data, HmlValue level);
HmlValue hml_builtin_gzip_decompress(HmlClosureEnv *env, HmlValue data, HmlValue max_size);
HmlValue hml_builtin_zlib_compress_bound(HmlClosureEnv *env, HmlValue source_len);
HmlValue hml_builtin_crc32(HmlClosureEnv *env, HmlValue data);
HmlValue hml_builtin_adler32(HmlClosureEnv *env, HmlValue data);

// ========== INTERNAL HELPER OPERATIONS ==========

HmlValue hml_read_u32(HmlValue ptr);
HmlValue hml_read_u64(HmlValue ptr);
HmlValue hml_read_ptr(HmlValue ptr);
HmlValue hml_strerror(void);
HmlValue hml_dirent_name(HmlValue ptr);
HmlValue hml_string_to_cstr(HmlValue str);
HmlValue hml_cstr_to_string(HmlValue ptr);
HmlValue hml_string_from_bytes(HmlValue arg);

// Internal helper builtin wrappers
HmlValue hml_builtin_read_u32(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_read_u64(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_read_ptr(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_strerror(HmlClosureEnv *env);
HmlValue hml_builtin_dirent_name(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_string_to_cstr(HmlClosureEnv *env, HmlValue str);
HmlValue hml_builtin_cstr_to_string(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_string_from_bytes(HmlClosureEnv *env, HmlValue arg);
// Env-first wrappers so to_string / string_byte_length can be used as
// first-class function values (the codegen value-wrap path calls f(env,...)).
HmlValue hml_builtin_to_string(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_string_byte_length(HmlClosureEnv *env, HmlValue str);

// ========== DNS/NETWORKING OPERATIONS ==========

HmlValue hml_dns_resolve(HmlValue hostname);

// DNS builtin wrapper
HmlValue hml_builtin_dns_resolve(HmlClosureEnv *env, HmlValue hostname);

// ========== SOCKET OPERATIONS ==========

// Socket creation and lifecycle
HmlValue hml_socket_create(HmlValue domain, HmlValue sock_type, HmlValue protocol);
void hml_socket_bind(HmlValue socket_val, HmlValue address, HmlValue port);
void hml_socket_listen(HmlValue socket_val, HmlValue backlog);
HmlValue hml_socket_accept(HmlValue socket_val);
void hml_socket_connect(HmlValue socket_val, HmlValue address, HmlValue port);
void hml_socket_close(HmlValue socket_val);
// Refcount-zero teardown (closes fd if open, frees the handle struct).
// Called by hml_release; not for direct use from generated code.
void hml_socket_destroy(HmlSocket *sock);

// Socket I/O
HmlValue hml_socket_send(HmlValue socket_val, HmlValue data);
HmlValue hml_socket_recv(HmlValue socket_val, HmlValue size);
HmlValue hml_socket_sendto(HmlValue socket_val, HmlValue address, HmlValue port, HmlValue data);
HmlValue hml_socket_recvfrom(HmlValue socket_val, HmlValue size);

// Socket options
void hml_socket_setsockopt(HmlValue socket_val, HmlValue level, HmlValue option, HmlValue value);
void hml_socket_set_timeout(HmlValue socket_val, HmlValue seconds);
void hml_socket_set_nonblocking(HmlValue socket_val, HmlValue enable);

// Socket property getters
HmlValue hml_socket_get_fd(HmlValue socket_val);
HmlValue hml_socket_get_address(HmlValue socket_val);
HmlValue hml_socket_get_port(HmlValue socket_val);
HmlValue hml_socket_get_closed(HmlValue socket_val);
HmlValue hml_socket_get_nonblocking(HmlValue socket_val);

// Socket builtin wrappers
HmlValue hml_builtin_socket_create(HmlClosureEnv *env, HmlValue domain, HmlValue sock_type, HmlValue protocol);
HmlValue hml_builtin_socket_bind(HmlClosureEnv *env, HmlValue socket_val, HmlValue address, HmlValue port);
HmlValue hml_builtin_socket_listen(HmlClosureEnv *env, HmlValue socket_val, HmlValue backlog);
HmlValue hml_builtin_socket_accept(HmlClosureEnv *env, HmlValue socket_val);
HmlValue hml_builtin_socket_connect(HmlClosureEnv *env, HmlValue socket_val, HmlValue address, HmlValue port);
HmlValue hml_builtin_socket_close(HmlClosureEnv *env, HmlValue socket_val);
HmlValue hml_builtin_socket_send(HmlClosureEnv *env, HmlValue socket_val, HmlValue data);
HmlValue hml_builtin_socket_recv(HmlClosureEnv *env, HmlValue socket_val, HmlValue size);
HmlValue hml_builtin_socket_sendto(HmlClosureEnv *env, HmlValue socket_val, HmlValue address, HmlValue port, HmlValue data);
HmlValue hml_builtin_socket_recvfrom(HmlClosureEnv *env, HmlValue socket_val, HmlValue size);
HmlValue hml_builtin_socket_setsockopt(HmlClosureEnv *env, HmlValue socket_val, HmlValue level, HmlValue option, HmlValue value);
HmlValue hml_builtin_socket_get_fd(HmlClosureEnv *env, HmlValue socket_val);
HmlValue hml_builtin_socket_get_address(HmlClosureEnv *env, HmlValue socket_val);
HmlValue hml_builtin_socket_get_port(HmlClosureEnv *env, HmlValue socket_val);
HmlValue hml_builtin_socket_get_closed(HmlClosureEnv *env, HmlValue socket_val);

// ========== SIGNAL HANDLING ==========

// Maximum signal number supported
#define HML_MAX_SIGNAL 64

// Register a signal handler (handler can be function or null to reset)
// Returns previous handler
HmlValue hml_signal(HmlValue signum, HmlValue handler);

// Raise a signal to the current process
HmlValue hml_raise(HmlValue signum);

// ========== TYPE DEFINITIONS (DUCK TYPING) ==========

// Register a type definition
void hml_register_type(const char *name, HmlTypeField *fields, int num_fields);

// Lookup a type definition by name
HmlTypeDef* hml_lookup_type(const char *name);

// Validate an object against a type definition (duck typing)
// Returns the object with optional fields filled in, or exits on type error
HmlValue hml_validate_object_type(HmlValue obj, const char *type_name);

// ========== ENUM TYPE DEFINITIONS ==========

// Register an enum type with its valid variant values
void hml_register_enum(const char *name, const int32_t *variant_values, int num_variants);

// Lookup an enum type definition by name
// Returns pointer to variant values array and sets *num_variants, or NULL if not found
const int32_t* hml_lookup_enum(const char *name, int *num_variants);

// Validate an i32 value against an enum type definition
// Returns the value if valid, or exits on error
HmlValue hml_validate_enum_value(HmlValue val, const char *enum_name);

// ========== CLOSURE SUPPORT ==========

// Closure environment structure
typedef struct HmlClosureEnv {
    HmlValue *captured;     // Array of captured values
    int num_captured;       // Number of captured values
    struct HmlClosureEnv *parent;  // Enclosing environment (NULL if none); enables
                                   // shared (by-reference) capture across nested closures
    _Atomic int ref_count;  // Reference count (atomic for thread safety)
    pthread_mutex_t mutex;  // Protects concurrent access from spawned tasks
} HmlClosureEnv;

// Parent-slot index encoding for closure environments:
//   index = depth * HML_CLOSURE_ENV_PARENT_STRIDE + slot
// where depth is how many parent links to follow and slot is the index in
// that environment. Must match HML_CLOSURE_ENV_PARENT_STRIDE in
// include/hemlock_limits.h (compiler side).
#ifndef HML_CLOSURE_ENV_PARENT_STRIDE
#define HML_CLOSURE_ENV_PARENT_STRIDE 65536
#endif

// Create a new closure environment with given capacity
HmlClosureEnv* hml_closure_env_new(int num_vars);

// Create a new closure environment chained to a parent environment.
// Retains the parent; slots indexed with the parent-slot encoding above
// resolve through the parent chain.
HmlClosureEnv* hml_closure_env_new_with_parent(int num_vars, HmlClosureEnv *parent);

// Free a closure environment
void hml_closure_env_free(HmlClosureEnv *env);

// Retain/release closure environment
void hml_closure_env_retain(HmlClosureEnv *env);
void hml_closure_env_release(HmlClosureEnv *env);

// Get captured value from environment
HmlValue hml_closure_env_get(HmlClosureEnv *env, int index);

// Set captured value in environment
void hml_closure_env_set(HmlClosureEnv *env, int index, HmlValue val);

// ========== FFI (Foreign Function Interface) ==========

// FFI type identifiers for argument/return types
typedef enum {
    HML_FFI_VOID,
    HML_FFI_I8, HML_FFI_I16, HML_FFI_I32, HML_FFI_I64,
    HML_FFI_U8, HML_FFI_U16, HML_FFI_U32, HML_FFI_U64,
    HML_FFI_F32, HML_FFI_F64,
    HML_FFI_PTR,
    HML_FFI_STRING,
    HML_FFI_BOOL,
    HML_FFI_STRUCT,  // Struct type (requires struct metadata)
} HmlFFIType;

// FFI struct field descriptor
typedef struct {
    const char *name;       // Field name
    HmlFFIType type;        // Field type
    size_t offset;          // Byte offset within struct (computed)
    size_t size;            // Field size in bytes
} HmlFFIStructField;

// FFI struct type descriptor
typedef struct HmlFFIStructType {
    const char *name;           // Struct type name (e.g., "Point")
    HmlFFIStructField *fields;  // Array of field descriptors
    int num_fields;             // Number of fields
    size_t size;                // Total struct size (with padding)
    size_t alignment;           // Struct alignment requirement
    void *ffi_type;             // Cached libffi ffi_type_struct (opaque)
    struct HmlFFIStructType *next;  // Next in registry linked list
} HmlFFIStructType;

// Register a struct type for FFI use (computes layout automatically)
HmlFFIStructType* hml_ffi_register_struct(const char *name, const char **field_names,
                                           HmlFFIType *field_types, int num_fields);

// Look up a registered struct type by name
HmlFFIStructType* hml_ffi_lookup_struct(const char *name);

// Marshal a Hemlock object to C struct memory
// Returns pointer to allocated struct (caller must free)
void* hml_ffi_object_to_struct(HmlValue obj, HmlFFIStructType *struct_type);

// Marshal C struct memory to a Hemlock object
HmlValue hml_ffi_struct_to_object(void *struct_ptr, HmlFFIStructType *struct_type);

// Free FFI struct registry on cleanup
void hml_ffi_struct_cleanup(void);

// Load a shared library, returns opaque handle
HmlValue hml_ffi_load(const char *path);
// import-statement variant: identical when FFI is available, warns
// instead of throwing in no-FFI builds (platform-gated module imports)
HmlValue hml_ffi_load_import(const char *path);

// Close a library handle
void hml_ffi_close(HmlValue lib);

// Get a function pointer from a library
void* hml_ffi_sym(HmlValue lib, const char *name);

// Call an FFI function with given arguments and types
// types array contains: [return_type, arg1_type, arg2_type, ...]
HmlValue hml_ffi_call(void *func_ptr, HmlValue *args, int num_args, HmlFFIType *types);

// Call an FFI function with struct support
// struct_names: array of struct type names (NULL for non-struct types), indexed same as types
HmlValue hml_ffi_call_with_structs(void *func_ptr, HmlValue *args, int num_args,
                                    HmlFFIType *types, const char **struct_names);

// ========== FFI CALLBACKS ==========

// Opaque handle for FFI callback
typedef struct HmlFFICallback HmlFFICallback;

// Create a C-callable function pointer from a Hemlock function
// param_types: array of HmlFFIType for each parameter
// return_type: HmlFFIType for the return value
// Returns a callback handle (must be freed with hml_ffi_callback_free)
HmlFFICallback* hml_ffi_callback_create(HmlValue fn, HmlFFIType *param_types, int num_params, HmlFFIType return_type);

// Get the C-callable function pointer from a callback handle
void* hml_ffi_callback_ptr(HmlFFICallback *cb);

// Free a callback handle
void hml_ffi_callback_free(HmlFFICallback *cb);

// Free a callback by its code pointer (for cleanup)
int hml_ffi_callback_free_by_ptr(void *ptr);

// Builtin wrappers for callback functions
HmlValue hml_builtin_callback(HmlClosureEnv *env, HmlValue fn, HmlValue param_types, HmlValue return_type);
HmlValue hml_builtin_callback_free(HmlClosureEnv *env, HmlValue ptr);

// Pointer helper functions for FFI
HmlValue hml_builtin_ptr_deref_i32(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_write_i32(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_ptr_offset(HmlClosureEnv *env, HmlValue ptr, HmlValue offset, HmlValue element_size);
HmlValue hml_builtin_ptr_read_i32(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_read_i8(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_read_i16(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_read_ptr(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_read_i64(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_read_u8(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_read_u16(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_read_u32(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_read_u64(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_read_f32(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_read_f64(HmlClosureEnv *env, HmlValue ptr);

// Additional pointer deref helpers for all types
HmlValue hml_builtin_ptr_deref_i8(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_deref_i16(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_deref_i64(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_deref_u8(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_deref_u16(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_deref_u32(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_deref_u64(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_deref_f32(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_deref_f64(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_ptr_deref_ptr(HmlClosureEnv *env, HmlValue ptr);

// Additional pointer write helpers for all types
HmlValue hml_builtin_ptr_write_i8(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_ptr_write_i16(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_ptr_write_i64(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_ptr_write_u8(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_ptr_write_u16(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_ptr_write_u32(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_ptr_write_u64(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_ptr_write_f32(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_ptr_write_f64(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_ptr_write_ptr(HmlClosureEnv *env, HmlValue ptr, HmlValue value);

// FFI utility functions
HmlValue hml_builtin_ffi_sizeof(HmlClosureEnv *env, HmlValue type_name);
HmlValue hml_builtin_ptr_to_buffer(HmlClosureEnv *env, HmlValue ptr, HmlValue size);
HmlValue hml_builtin_buffer_ptr(HmlClosureEnv *env, HmlValue buf);
HmlValue hml_builtin_ptr_null(HmlClosureEnv *env);
HmlValue hml_builtin_free_fn(HmlClosureEnv *env, HmlValue val);

// ========== HTTP/WEBSOCKET FUNCTIONS ==========
// These require libwebsockets at runtime

// HTTP GET request
HmlValue hml_lws_http_get(HmlValue url);
HmlValue hml_lws_http_get_with_headers(HmlValue url, HmlValue headers);

// HTTP POST request
HmlValue hml_lws_http_post(HmlValue url, HmlValue body, HmlValue content_type);
HmlValue hml_lws_http_post_with_headers(HmlValue url, HmlValue body, HmlValue content_type, HmlValue headers);

// Generic HTTP request (any method: PUT, DELETE, PATCH, etc.)
HmlValue hml_lws_http_request(HmlValue method, HmlValue url, HmlValue body, HmlValue content_type);
HmlValue hml_lws_http_request_with_headers(HmlValue method, HmlValue url, HmlValue body, HmlValue content_type, HmlValue headers);

// HTTP requests with configurable timeout (timeout_ms in milliseconds)
HmlValue hml_lws_http_get_timeout(HmlValue url, HmlValue timeout_ms);
HmlValue hml_lws_http_get_timeout_with_headers(HmlValue url, HmlValue timeout_ms, HmlValue headers);
HmlValue hml_lws_http_post_timeout(HmlValue url, HmlValue body, HmlValue content_type, HmlValue timeout_ms);
HmlValue hml_lws_http_post_timeout_with_headers(HmlValue url, HmlValue body, HmlValue content_type, HmlValue timeout_ms, HmlValue headers);
HmlValue hml_lws_http_request_timeout(HmlValue method, HmlValue url, HmlValue body, HmlValue content_type, HmlValue timeout_ms);
HmlValue hml_lws_http_request_timeout_with_headers(HmlValue method, HmlValue url, HmlValue body, HmlValue content_type, HmlValue timeout_ms, HmlValue headers);

// Get HTTP response status code
HmlValue hml_lws_response_status(HmlValue resp);

// Get HTTP response body
HmlValue hml_lws_response_body(HmlValue resp);

// Get HTTP response headers
HmlValue hml_lws_response_headers(HmlValue resp);

// Free HTTP response
HmlValue hml_lws_response_free(HmlValue resp);

// Get redirect URL from response (if any)
HmlValue hml_lws_response_redirect(HmlValue resp);

// Get response body as binary buffer (preserves null bytes)
HmlValue hml_lws_response_body_binary(HmlValue resp);

// Builtin wrappers for function-as-value
HmlValue hml_builtin_lws_http_get(HmlClosureEnv *env, HmlValue url);
HmlValue hml_builtin_lws_http_get_with_headers(HmlClosureEnv *env, HmlValue url, HmlValue headers);
HmlValue hml_builtin_lws_http_post(HmlClosureEnv *env, HmlValue url, HmlValue body, HmlValue content_type);
HmlValue hml_builtin_lws_http_post_with_headers(HmlClosureEnv *env, HmlValue url, HmlValue body, HmlValue content_type, HmlValue headers);
HmlValue hml_builtin_lws_http_request(HmlClosureEnv *env, HmlValue method, HmlValue url, HmlValue body, HmlValue content_type);
HmlValue hml_builtin_lws_http_request_with_headers(HmlClosureEnv *env, HmlValue method, HmlValue url, HmlValue body, HmlValue content_type, HmlValue headers);
HmlValue hml_builtin_lws_response_status(HmlClosureEnv *env, HmlValue resp);
HmlValue hml_builtin_lws_response_body(HmlClosureEnv *env, HmlValue resp);
HmlValue hml_builtin_lws_response_headers(HmlClosureEnv *env, HmlValue resp);
HmlValue hml_builtin_lws_response_free(HmlClosureEnv *env, HmlValue resp);
HmlValue hml_builtin_lws_response_redirect(HmlClosureEnv *env, HmlValue resp);
HmlValue hml_builtin_lws_response_body_binary(HmlClosureEnv *env, HmlValue resp);

// Streaming HTTP functions (chunked/SSE responses)
HmlValue hml_lws_http_stream_start(HmlValue method, HmlValue url, HmlValue body, HmlValue content_type, HmlValue timeout_ms);
HmlValue hml_lws_http_stream_read(HmlValue stream, HmlValue timeout_ms);
HmlValue hml_lws_http_stream_read_binary(HmlValue stream, HmlValue timeout_ms);
HmlValue hml_lws_http_stream_status(HmlValue stream);
HmlValue hml_lws_http_stream_headers(HmlValue stream);
HmlValue hml_lws_http_stream_close(HmlValue stream);

// Streaming HTTP builtin wrappers
HmlValue hml_builtin_lws_http_stream_start(HmlClosureEnv *env, HmlValue method, HmlValue url, HmlValue body, HmlValue content_type, HmlValue timeout);
HmlValue hml_builtin_lws_http_stream_read(HmlClosureEnv *env, HmlValue stream, HmlValue timeout);
HmlValue hml_builtin_lws_http_stream_read_binary(HmlClosureEnv *env, HmlValue stream, HmlValue timeout);
HmlValue hml_builtin_lws_http_stream_status(HmlClosureEnv *env, HmlValue stream);
HmlValue hml_builtin_lws_http_stream_headers(HmlClosureEnv *env, HmlValue stream);
HmlValue hml_builtin_lws_http_stream_close(HmlClosureEnv *env, HmlValue stream);

// WebSocket client functions
HmlValue hml_lws_ws_connect(HmlValue url);
HmlValue hml_lws_ws_send_text(HmlValue conn, HmlValue text);
HmlValue hml_lws_ws_send_binary(HmlValue conn, HmlValue buffer);
HmlValue hml_lws_ws_recv(HmlValue conn, HmlValue timeout_ms);
HmlValue hml_lws_ws_close(HmlValue conn);
HmlValue hml_lws_ws_is_closed(HmlValue conn);

// WebSocket message functions
HmlValue hml_lws_msg_type(HmlValue msg);
HmlValue hml_lws_msg_text(HmlValue msg);
HmlValue hml_lws_msg_len(HmlValue msg);
HmlValue hml_lws_msg_binary(HmlValue msg);
HmlValue hml_lws_msg_free(HmlValue msg);

// WebSocket server functions
HmlValue hml_lws_ws_server_create(HmlValue host, HmlValue port);
HmlValue hml_lws_ws_server_accept(HmlValue server, HmlValue timeout_ms);
HmlValue hml_lws_ws_server_close(HmlValue server);

// WebSocket builtin wrappers
HmlValue hml_builtin_lws_ws_connect(HmlClosureEnv *env, HmlValue url);
HmlValue hml_builtin_lws_ws_send_text(HmlClosureEnv *env, HmlValue conn, HmlValue text);
HmlValue hml_builtin_lws_ws_send_binary(HmlClosureEnv *env, HmlValue conn, HmlValue buffer);
HmlValue hml_builtin_lws_ws_recv(HmlClosureEnv *env, HmlValue conn, HmlValue timeout_ms);
HmlValue hml_builtin_lws_ws_close(HmlClosureEnv *env, HmlValue conn);
HmlValue hml_builtin_lws_ws_is_closed(HmlClosureEnv *env, HmlValue conn);
HmlValue hml_builtin_lws_msg_type(HmlClosureEnv *env, HmlValue msg);
HmlValue hml_builtin_lws_msg_text(HmlClosureEnv *env, HmlValue msg);
HmlValue hml_builtin_lws_msg_len(HmlClosureEnv *env, HmlValue msg);
HmlValue hml_builtin_lws_msg_binary(HmlClosureEnv *env, HmlValue msg);
HmlValue hml_builtin_lws_msg_free(HmlClosureEnv *env, HmlValue msg);
HmlValue hml_builtin_lws_ws_server_create(HmlClosureEnv *env, HmlValue host, HmlValue port);
HmlValue hml_builtin_lws_ws_server_accept(HmlClosureEnv *env, HmlValue server, HmlValue timeout_ms);
HmlValue hml_builtin_lws_ws_server_close(HmlClosureEnv *env, HmlValue server);

// ========== TERMINAL CONTROL ==========

// Raw mode, single-byte reads with timeout, terminal size, tty check
// (POSIX termios / Windows console API)
HmlValue hml_term_is_tty(void);
HmlValue hml_term_raw(HmlValue enable);
HmlValue hml_term_read_byte(HmlValue timeout_val);
HmlValue hml_term_size(void);

// Builtin wrappers for function-as-value usage
HmlValue hml_builtin_term_is_tty(HmlClosureEnv *env);
HmlValue hml_builtin_term_raw(HmlClosureEnv *env, HmlValue enable);
HmlValue hml_builtin_term_read_byte(HmlClosureEnv *env, HmlValue timeout_val);
HmlValue hml_builtin_term_size(HmlClosureEnv *env);

// ========== CSPRNG ==========

// Cryptographically secure random bytes (CNG on Windows, /dev/urandom
// elsewhere) - returns buffer
HmlValue hml_random_bytes(HmlValue size_val);
HmlValue hml_builtin_random_bytes(HmlClosureEnv *env, HmlValue size_val);

// ========== CRYPTOGRAPHIC HASH FUNCTIONS ==========

// Hash functions - return hex string
HmlValue hml_hash_sha1(HmlValue input);
HmlValue hml_hash_sha256(HmlValue input);
HmlValue hml_hash_sha512(HmlValue input);
HmlValue hml_hash_md5(HmlValue input);

// Builtin wrappers for function-as-value usage
HmlValue hml_builtin_hash_sha1(HmlClosureEnv *env, HmlValue input);
HmlValue hml_builtin_hash_sha256(HmlClosureEnv *env, HmlValue input);
HmlValue hml_builtin_hash_sha512(HmlClosureEnv *env, HmlValue input);
HmlValue hml_builtin_hash_md5(HmlClosureEnv *env, HmlValue input);

// ========== ECDSA SIGNATURE FUNCTIONS ==========

// ECDSA functions
HmlValue hml_ecdsa_generate_key(HmlValue curve);
HmlValue hml_ecdsa_free_key(HmlValue keypair);
HmlValue hml_ecdsa_sign(HmlValue data, HmlValue keypair);
HmlValue hml_ecdsa_verify(HmlValue data, HmlValue sig, HmlValue keypair);

// Builtin wrappers for function-as-value usage
HmlValue hml_builtin_ecdsa_generate_key(HmlClosureEnv *env, HmlValue curve);
HmlValue hml_builtin_ecdsa_free_key(HmlClosureEnv *env, HmlValue keypair);
HmlValue hml_builtin_ecdsa_sign(HmlClosureEnv *env, HmlValue data, HmlValue keypair);
HmlValue hml_builtin_ecdsa_verify(HmlClosureEnv *env, HmlValue data, HmlValue sig, HmlValue keypair);

// ========== REGEX OPERATIONS ==========

// Core regex functions
HmlValue hml_regex_compile(HmlValue pattern, HmlValue flags);
HmlValue hml_regex_test(HmlValue preg, HmlValue text, HmlValue eflags);
HmlValue hml_regex_match(HmlValue preg, HmlValue text, HmlValue max_matches);
HmlValue hml_regex_free(HmlValue preg);
HmlValue hml_regex_error(HmlValue errcode, HmlValue preg);
HmlValue hml_regex_replace(HmlValue preg, HmlValue text, HmlValue replacement);
HmlValue hml_regex_replace_all(HmlValue preg, HmlValue text, HmlValue replacement);

// Regex builtin wrappers
HmlValue hml_builtin_regex_compile(HmlClosureEnv *env, HmlValue pattern, HmlValue flags);
HmlValue hml_builtin_regex_test(HmlClosureEnv *env, HmlValue preg, HmlValue text, HmlValue eflags);
HmlValue hml_builtin_regex_match(HmlClosureEnv *env, HmlValue preg, HmlValue text, HmlValue max_matches);
HmlValue hml_builtin_regex_free(HmlClosureEnv *env, HmlValue preg);
HmlValue hml_builtin_regex_error(HmlClosureEnv *env, HmlValue errcode, HmlValue preg);
HmlValue hml_builtin_regex_replace(HmlClosureEnv *env, HmlValue preg, HmlValue text, HmlValue replacement);
HmlValue hml_builtin_regex_replace_all(HmlClosureEnv *env, HmlValue preg, HmlValue text, HmlValue replacement);

// ========== CALL STACK TRACKING ==========

// Default maximum call stack depth (matches interpreter's limit)
// Can be overridden by defining HML_MAX_CALL_DEPTH before including this header
#ifndef HML_MAX_CALL_DEPTH
#define HML_MAX_CALL_DEPTH 10000
#endif

// Maximum nesting depth when parsing JSON via string.deserialize().
// Must match HML_MAX_JSON_DEPTH in include/hemlock_limits.h so the interpreter
// and compiled runtime reject deeply nested JSON identically.
#ifndef HML_MAX_JSON_DEPTH
#define HML_MAX_JSON_DEPTH 1000
#endif

// Call depth tracking - called at function entry/exit to detect stack overflow
void hml_call_enter(void);
void hml_call_exit(void);

// Thread-local call depth counter (exposed for inline macros)
extern __thread int hml_g_call_depth;

// Thread-local maximum call depth (can be modified at runtime)
extern __thread int hml_g_max_call_depth;

// Get/set stack limit functions
HmlValue hml_get_stack_limit(void);
HmlValue hml_set_stack_limit(HmlValue limit);
HmlValue hml_builtin_get_stack_limit(HmlClosureEnv *env);
HmlValue hml_builtin_set_stack_limit(HmlClosureEnv *env, HmlValue limit);

// Per-thread heap allocation counters (for @stdlib/debug and @budget)
extern __thread uint64_t hml_tls_alloc_count;
extern __thread uint64_t hml_tls_alloc_bytes;

static inline void hml_record_alloc(size_t bytes) {
    hml_tls_alloc_count++;
    hml_tls_alloc_bytes += (uint64_t)bytes;
}

static inline uint64_t hml_alloc_count_raw(void) {
    return hml_tls_alloc_count;
}

HmlValue hml_alloc_count(void);
HmlValue hml_alloc_bytes(void);
HmlValue hml_builtin_alloc_count(HmlClosureEnv *env);
HmlValue hml_builtin_alloc_bytes(HmlClosureEnv *env);

// Inline call depth tracking macros (faster than function calls)
// Use branch prediction hint - stack overflow is rare
#define HML_CALL_ENTER() do { \
    if (__builtin_expect(++hml_g_call_depth > hml_g_max_call_depth, 0)) { \
        hml_g_call_depth = 0; \
        hml_runtime_error("Maximum call stack depth exceeded (infinite recursion?)"); \
    } \
} while(0)

#define HML_CALL_EXIT() do { \
    hml_g_call_depth--; \
} while(0)

// Tail-call depth check: track iterations without growing depth permanently.
// Increments a local counter instead of the global call depth, and throws
// if the function has iterated more than the max call depth.
#define HML_TAIL_CALL_CHECK(counter) do { \
    if (__builtin_expect(++(counter) > hml_g_max_call_depth, 0)) { \
        hml_g_call_depth = 0; \
        hml_runtime_error("Maximum call stack depth exceeded (infinite recursion?)"); \
    } \
} while(0)

// ========== ATOMIC OPERATIONS ==========

// i32 atomic operations
HmlValue hml_atomic_load_i32(HmlValue ptr);
HmlValue hml_atomic_store_i32(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_add_i32(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_sub_i32(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_and_i32(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_or_i32(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_xor_i32(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_cas_i32(HmlValue ptr, HmlValue expected, HmlValue desired);
HmlValue hml_atomic_exchange_i32(HmlValue ptr, HmlValue value);

// i64 atomic operations
HmlValue hml_atomic_load_i64(HmlValue ptr);
HmlValue hml_atomic_store_i64(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_add_i64(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_sub_i64(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_and_i64(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_or_i64(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_xor_i64(HmlValue ptr, HmlValue value);
HmlValue hml_atomic_cas_i64(HmlValue ptr, HmlValue expected, HmlValue desired);
HmlValue hml_atomic_exchange_i64(HmlValue ptr, HmlValue value);

// Memory fence
void hml_atomic_fence(void);

// Atomic builtin wrappers (for first-class function references)
HmlValue hml_builtin_atomic_load_i32(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_atomic_store_i32(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_add_i32(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_sub_i32(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_and_i32(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_or_i32(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_xor_i32(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_cas_i32(HmlClosureEnv *env, HmlValue ptr, HmlValue expected, HmlValue desired);
HmlValue hml_builtin_atomic_exchange_i32(HmlClosureEnv *env, HmlValue ptr, HmlValue value);

HmlValue hml_builtin_atomic_load_i64(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_atomic_store_i64(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_add_i64(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_sub_i64(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_and_i64(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_or_i64(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_xor_i64(HmlClosureEnv *env, HmlValue ptr, HmlValue value);
HmlValue hml_builtin_atomic_cas_i64(HmlClosureEnv *env, HmlValue ptr, HmlValue expected, HmlValue desired);
HmlValue hml_builtin_atomic_exchange_i64(HmlClosureEnv *env, HmlValue ptr, HmlValue value);

HmlValue hml_builtin_atomic_fence(HmlClosureEnv *env);

// ========== MEMORY-MAPPED FILE I/O ==========

HmlValue hml_builtin_mmap_open(HmlClosureEnv *env, HmlValue path, HmlValue mode);
HmlValue hml_builtin_mmap_open_anon(HmlClosureEnv *env, HmlValue size);
HmlValue hml_builtin_mmap_sync(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_mmap_close(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_mmap_size(HmlClosureEnv *env, HmlValue ptr);
HmlValue hml_builtin_mmap_advise(HmlClosureEnv *env, HmlValue ptr, HmlValue advice);
HmlValue hml_builtin_mmap_protect(HmlClosureEnv *env, HmlValue ptr, HmlValue prot);

// ========== BYTE ORDER OPERATIONS ==========

// Byte swap functions
HmlValue hml_bswap16(HmlValue val);
HmlValue hml_bswap32(HmlValue val);
HmlValue hml_bswap64(HmlValue val);

// Host to network byte order
HmlValue hml_htons_val(HmlValue val);
HmlValue hml_htonl_val(HmlValue val);
HmlValue hml_htonll_val(HmlValue val);

// Network to host byte order
HmlValue hml_ntohs_val(HmlValue val);
HmlValue hml_ntohl_val(HmlValue val);
HmlValue hml_ntohll_val(HmlValue val);

// Endianness query
HmlValue hml_is_little_endian(void);

// Endian-aware buffer read
HmlValue hml_read_u16_be(HmlValue ptr, HmlValue offset);
HmlValue hml_read_u16_le(HmlValue ptr, HmlValue offset);
HmlValue hml_read_u32_be(HmlValue ptr, HmlValue offset);
HmlValue hml_read_u32_le(HmlValue ptr, HmlValue offset);
HmlValue hml_read_u64_be(HmlValue ptr, HmlValue offset);
HmlValue hml_read_u64_le(HmlValue ptr, HmlValue offset);

// Endian-aware buffer write
HmlValue hml_write_u16_be(HmlValue ptr, HmlValue offset, HmlValue value);
HmlValue hml_write_u16_le(HmlValue ptr, HmlValue offset, HmlValue value);
HmlValue hml_write_u32_be(HmlValue ptr, HmlValue offset, HmlValue value);
HmlValue hml_write_u32_le(HmlValue ptr, HmlValue offset, HmlValue value);
HmlValue hml_write_u64_be(HmlValue ptr, HmlValue offset, HmlValue value);
HmlValue hml_write_u64_le(HmlValue ptr, HmlValue offset, HmlValue value);

// Byte order builtin wrappers (for first-class function references)
HmlValue hml_builtin_bswap16(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_bswap32(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_bswap64(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_htons(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_htonl(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_htonll(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_ntohs(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_ntohl(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_ntohll(HmlClosureEnv *env, HmlValue val);
HmlValue hml_builtin_is_little_endian(HmlClosureEnv *env);
HmlValue hml_builtin_read_u16_be(HmlClosureEnv *env, HmlValue ptr, HmlValue offset);
HmlValue hml_builtin_read_u16_le(HmlClosureEnv *env, HmlValue ptr, HmlValue offset);
HmlValue hml_builtin_read_u32_be(HmlClosureEnv *env, HmlValue ptr, HmlValue offset);
HmlValue hml_builtin_read_u32_le(HmlClosureEnv *env, HmlValue ptr, HmlValue offset);
HmlValue hml_builtin_read_u64_be(HmlClosureEnv *env, HmlValue ptr, HmlValue offset);
HmlValue hml_builtin_read_u64_le(HmlClosureEnv *env, HmlValue ptr, HmlValue offset);
HmlValue hml_builtin_write_u16_be(HmlClosureEnv *env, HmlValue ptr, HmlValue offset, HmlValue value);
HmlValue hml_builtin_write_u16_le(HmlClosureEnv *env, HmlValue ptr, HmlValue offset, HmlValue value);
HmlValue hml_builtin_write_u32_be(HmlClosureEnv *env, HmlValue ptr, HmlValue offset, HmlValue value);
HmlValue hml_builtin_write_u32_le(HmlClosureEnv *env, HmlValue ptr, HmlValue offset, HmlValue value);
HmlValue hml_builtin_write_u64_be(HmlClosureEnv *env, HmlValue ptr, HmlValue offset, HmlValue value);
HmlValue hml_builtin_write_u64_le(HmlClosureEnv *env, HmlValue ptr, HmlValue offset, HmlValue value);

// ========== SIMD SWISSTABLE OPERATIONS ==========

HmlValue hml_swiss_new(void);
HmlValue hml_swiss_get(HmlValue tbl, HmlValue keys, HmlValue vals, HmlValue key);
HmlValue hml_swiss_has(HmlValue tbl, HmlValue keys, HmlValue key);
HmlValue hml_swiss_set(HmlValue tbl, HmlValue keys, HmlValue vals, HmlValue key, HmlValue val);
HmlValue hml_swiss_delete(HmlValue tbl, HmlValue keys, HmlValue vals, HmlValue key);
HmlValue hml_swiss_clear(HmlValue tbl, HmlValue keys, HmlValue vals);

HmlValue hml_builtin_swiss_new(HmlClosureEnv *env);
HmlValue hml_builtin_swiss_get(HmlClosureEnv *env, HmlValue tbl, HmlValue keys, HmlValue vals, HmlValue key);
HmlValue hml_builtin_swiss_has(HmlClosureEnv *env, HmlValue tbl, HmlValue keys, HmlValue key);
HmlValue hml_builtin_swiss_set(HmlClosureEnv *env, HmlValue tbl, HmlValue keys, HmlValue vals, HmlValue key, HmlValue val);
HmlValue hml_builtin_swiss_delete(HmlClosureEnv *env, HmlValue tbl, HmlValue keys, HmlValue vals, HmlValue key);
HmlValue hml_builtin_swiss_clear(HmlClosureEnv *env, HmlValue tbl, HmlValue keys, HmlValue vals);

// ========== UTILITY MACROS ==========

// Create a string literal value (compile-time optimization)
#define HML_STRING(s) hml_val_string(s)

// Create an integer literal value
#define HML_I32(n) hml_val_i32(n)

// Create a float literal value
#define HML_F64(n) hml_val_f64(n)

// Create a boolean literal value
#define HML_BOOL(b) hml_val_bool(b)

// Create a null value
#define HML_NULL hml_val_null()

#endif // HEMLOCK_RUNTIME_H
