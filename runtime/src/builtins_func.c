/*
 * Hemlock Runtime Library - Function Call Builtins
 *
 * This file implements:
 * - Exception handling (throw, try/catch)
 * - Defer support
 * - Function calls (hml_call_function, hml_call_method)
 * - Call stack tracking
 */

#include "hemlock_alloc.h"
#include "builtins_internal.h"

// ========== EXCEPTION HANDLING ==========

HmlExceptionContext* hml_exception_push(void) {
    HmlExceptionContext *ctx = hml_xmalloc(sizeof(HmlExceptionContext));
    hml_exception_push_stack(ctx);
    ctx->heap_allocated = 1;
    return ctx;
}

void hml_exception_push_stack(HmlExceptionContext *ctx) {
    ctx->heap_allocated = 0;
    ctx->is_active = 1;
    ctx->exception_value = hml_val_null();
    ctx->call_depth = hml_g_call_depth;
    ctx->prev = g_exception_stack;
    g_exception_stack = ctx;
}

void hml_exception_pop(void) {
    if (g_exception_stack) {
        HmlExceptionContext *ctx = g_exception_stack;
        g_exception_stack = ctx->prev;
        HmlValue value = ctx->exception_value;
        hml_release(&value);
        if (ctx->heap_allocated) free(ctx);
    }
}

// CONSUMES exception_value: the caller's owned reference transfers into the
// exception context (released later by hml_exception_pop). hml_throw never
// returns, so a caller-side release after it is unreachable - retaining here
// instead (as this used to) leaked one reference per throw, which bled
// continuously in servers that signal errors with catchable exceptions.
// Callers that throw a value they do NOT own must retain it first (see
// hml_assert).
void hml_throw(HmlValue exception_value) {
    if (!g_exception_stack || !g_exception_stack->is_active) {
        // Uncaught exception
        fprintf(stderr, "Uncaught exception: ");
        print_value_to(stderr, exception_value);
        fprintf(stderr, "\n");
        exit(1);
    }

    // The context owns the value it holds. It is null unless the context
    // already holds a pending exception (a finally block's guard context
    // keeps the exception being unwound): the new throw replaces it.
    HmlValue previous = g_exception_stack->exception_value;
    hml_release(&previous);
    g_exception_stack->exception_value = exception_value;
    // longjmp skips the HML_CALL_EXIT of every frame it unwinds: put the
    // call depth back to the handler's, or each caught exception thrown from
    // a nested call leaked depth until an unrelated call failed with
    // "Maximum call stack depth exceeded".
    hml_g_call_depth = g_exception_stack->call_depth;
    longjmp(g_exception_stack->exception_buf, 1);
}

HmlValue hml_exception_get_value(void) {
    if (g_exception_stack) {
        HmlValue v = g_exception_stack->exception_value;
        hml_retain(&v);
        return v;
    }
    return hml_val_null();
}

// ========== SOURCE LOCATION FOR RUNTIME ERRORS ==========
// The interpreter prefixes runtime errors with "[file:line]" plus the offending
// source line and a caret. Compiled binaries reproduce this: codegen embeds the
// source via hml_set_source() and updates hml_error_line per statement.

static const char *g_source_file = NULL;  // Set once at startup; read-only after.
static const char *g_source_code = NULL;
_Thread_local int hml_error_line = 0;      // Updated per statement by generated code.

void hml_set_source(const char *file, const char *code) {
    g_source_file = file;
    g_source_code = code;
}

const char *hml_get_source_file(void) {
    return g_source_file;
}

// Return a pointer to the start of `line_num` in `source`, with its length.
static const char *hml_get_source_line(const char *source, int line_num, int *line_length) {
    if (!source || line_num <= 0) { *line_length = 0; return NULL; }
    const char *p = source;
    int current_line = 1;
    while (*p && current_line < line_num) {
        if (*p == '\n') current_line++;
        p++;
    }
    if (!*p && current_line < line_num) { *line_length = 0; return NULL; }
    const char *line_start = p;
    while (*p && *p != '\n') p++;
    *line_length = (int)(p - line_start);
    return line_start;
}

// Build "[file:line] message" plus a source snippet + caret, mirroring the
// interpreter's format_error_with_context() (column is always 0 here, so the
// caret sits at the start of the line). Caller frees the result.
static char *hml_format_error_with_context(const char *file, int line, const char *message) {
    if (!message) message = "Unknown error";
    size_t base_size = 1024;
    char *buffer = malloc(base_size);
    if (!buffer) return NULL;
    int offset = 0;

    if (file && line > 0) {
        offset += snprintf(buffer + offset, base_size - offset, "[%s:%d] ", file, line);
    } else if (line > 0) {
        offset += snprintf(buffer + offset, base_size - offset, "[line %d] ", line);
    }
    offset += snprintf(buffer + offset, base_size - offset, "%s", message);

    if (g_source_code && line > 0) {
        int line_length;
        const char *line_text = hml_get_source_line(g_source_code, line, &line_length);
        if (line_text && line_length > 0) {
            int max_display = 80;
            int display_len = line_length < max_display ? line_length : max_display;
            size_t needed = (size_t)offset + (size_t)display_len + 100;
            if (needed > base_size) {
                char *new_buf = realloc(buffer, needed);
                if (!new_buf) return buffer;  // best-effort: return what we have
                buffer = new_buf;
                base_size = needed;
            }
            offset += snprintf(buffer + offset, base_size - offset, "\n  %4d | %.*s",
                               line, display_len, line_text);
            if (line_length > max_display) {
                offset += snprintf(buffer + offset, base_size - offset, "...");
            }
            offset += snprintf(buffer + offset, base_size - offset, "\n       | ");
            if ((size_t)offset + 2 < base_size) {
                buffer[offset++] = '^';
                buffer[offset] = '\0';
            }
        }
    }
    return buffer;
}

// Runtime error helper - throws catchable exception with a bare message (no
// source location). This is the default for most builtins, matching the
// interpreter's throw_runtime_error(). Sites that the interpreter locates use
// hml_runtime_error_loc()/hml_runtime_error_line() instead.
void hml_runtime_error(const char *format, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    hml_throw(hml_val_string(buffer));
}

// Runtime error with full location: "[file:line] message" plus the offending
// source line and a caret. Mirrors the interpreter's runtime_error() path
// (used for index/bounds/field/alloc/join/raise faults).
void hml_runtime_error_loc(const char *format, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    if (hml_error_line > 0) {
        char *formatted = hml_format_error_with_context(g_source_file, hml_error_line, buffer);
        if (formatted) {
            HmlValue error_msg = hml_val_string(formatted);
            free(formatted);
            hml_throw(error_msg);
        }
    }
    hml_throw(hml_val_string(buffer));
}

// Fatal, non-catchable runtime error: prints "Runtime error: <msg>" and exits.
// Mirrors the interpreter's ctx-less runtime_error() path (used where the
// interpreter raises a fatal error rather than a catchable exception).
void hml_fatal_error(const char *message) {
    fprintf(stderr, "Runtime error: %s\n", message);
    exit(1);
}

// Runtime error with line-only prefix "[line N] message" (no file, no snippet).
// Matches the interpreter's runtime_error_at() — used for operator-level faults
// such as division by zero and negative shift amounts.
void hml_runtime_error_line(const char *format, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    if (hml_error_line > 0) {
        char full[1100];
        snprintf(full, sizeof(full), "[line %d] %s", hml_error_line, buffer);
        hml_throw(hml_val_string(full));
    } else {
        hml_throw(hml_val_string(buffer));
    }
}

// ========== ENV-FIRST BUILTIN WRAPPERS ==========
// When a builtin is used as a first-class value (e.g. the stdlib re-export
// `export let poll = __poll;` then called through the `poll` binding), the
// compiler wraps it as an HML_VAL_FUNCTION and hml_call_function dispatches it
// as f(env, args...). User functions have that env-first C signature, but these
// raw builtins do not — so the old wraps pointed straight at e.g. hml_poll and
// every argument shifted by one (env was passed as the first HmlValue, the real
// first arg as the second, ...). That mis-typed the first arg, producing errors
// like "poll() expects array as first argument". On Linux the resulting uncaught
// exception exited 0 (silently masked); on macOS it aborts (SIGABRT) — surfacing
// the bug. These thin shims give each builtin the env-first signature the
// function-value path expects. See codegen_expr_ident.c.
HmlValue hml_builtin_poll(HmlClosureEnv *env, HmlValue fds, HmlValue timeout) {
    (void)env; return hml_poll(fds, timeout);
}
HmlValue hml_builtin_open(HmlClosureEnv *env, HmlValue path, HmlValue mode) {
    (void)env; return hml_open(path, mode);
}
HmlValue hml_builtin_raise(HmlClosureEnv *env, HmlValue signum) {
    (void)env; return hml_raise(signum);
}
HmlValue hml_builtin_signal(HmlClosureEnv *env, HmlValue signum, HmlValue handler) {
    (void)env; return hml_signal(signum, handler);
}
HmlValue hml_builtin_string_concat_many(HmlClosureEnv *env, HmlValue arr) {
    (void)env; return hml_string_concat_many(arr);
}
HmlValue hml_builtin_task_debug_info(HmlClosureEnv *env, HmlValue task) {
    (void)env; hml_task_debug_info(task); return hml_val_null();
}

// ========== DEFER SUPPORT ==========

static void defer_push_entry(HmlDeferFn fn, void *arg, HmlDeferFn cleanup) {
    DeferEntry *entry = hml_xmalloc(sizeof(DeferEntry));
    entry->fn = fn;
    entry->arg = arg;
    entry->cleanup = cleanup;
    entry->next = g_defer_stack;
    g_defer_stack = entry;
}

void hml_defer_push(HmlDeferFn fn, void *arg) {
    defer_push_entry(fn, arg, NULL);
}

// Unlink the top entry, run it, then release it. If fn throws, the entry is
// already off the stack (so it can't run again later from another frame)
// but its arg and the entry itself are not released: the frame runners
// below guard each call and release them; outside a frame runner (program
// exit) a throwing defer ends the program anyway.
void hml_defer_pop_and_execute(void) {
    if (g_defer_stack) {
        DeferEntry *entry = g_defer_stack;
        g_defer_stack = entry->next;
        entry->fn(entry->arg);
        if (entry->cleanup) entry->cleanup(entry->arg);
        free(entry);
    }
}

void hml_defer_execute_all(void) {
    while (g_defer_stack) {
        hml_defer_pop_and_execute();
    }
}

// Per-function defer frames: record the stack mark at function entry, drain
// only entries pushed after the mark on exit. This keeps a callee's return
// from running its caller's pending defers.
void* hml_defer_frame_begin(void) {
    return g_defer_stack;
}

// Run every defer above `mark` under a guard exception context that owns
// the pending exception (null if none). A defer that throws replaces the
// pending exception (hml_throw releases the old one), its entry is
// released, and the remaining defers still run. Returns 1 and stores the
// pending exception in *out if one is left, else returns 0.
static int defer_run_frame(void *mark, HmlValue pending, int has_pending, HmlValue *out) {
    HmlExceptionContext *guard = hml_exception_push();
    guard->exception_value = pending;
    volatile int threw = has_pending;
    DeferEntry *volatile running = NULL;

    if (setjmp(guard->exception_buf) != 0) {
        // A deferred call threw; its exception is now guard's pending value.
        threw = 1;
        DeferEntry *e = running;
        running = NULL;
        if (e) {
            if (e->cleanup) e->cleanup(e->arg);
            free(e);
        }
    }

    while (g_defer_stack && g_defer_stack != (DeferEntry *)mark) {
        DeferEntry *e = g_defer_stack;
        g_defer_stack = e->next;
        running = e;
        e->fn(e->arg);
        running = NULL;
        if (e->cleanup) e->cleanup(e->arg);
        free(e);
    }

    *out = guard->exception_value;
    guard->exception_value = hml_val_null();
    hml_exception_pop();
    return threw;
}

void hml_defer_execute_frame(void *mark) {
    if (g_defer_stack == (DeferEntry *)mark) return;  // nothing deferred
    HmlValue ex;
    if (defer_run_frame(mark, hml_val_null(), 0, &ex)) {
        hml_throw(ex);
    }
}

void hml_defer_unwind_frame(void *mark, HmlValue exception) {
    HmlValue ex;
    defer_run_frame(mark, exception, 1, &ex);
    hml_throw(ex);
}

// Helper for deferring HmlValue function calls
static void hml_defer_call_wrapper(void *arg) {
    HmlValue *fn_ptr = (HmlValue *)arg;
    HmlValue result = hml_call_function(*fn_ptr, NULL, 0);
    hml_release(&result);
}

static void hml_defer_call_cleanup(void *arg) {
    HmlValue *fn_ptr = (HmlValue *)arg;
    hml_release(fn_ptr);
    free(fn_ptr);
}

void hml_defer_push_call(HmlValue fn) {
    HmlValue *fn_copy = hml_xmalloc(sizeof(HmlValue));
    *fn_copy = fn;
    hml_retain(fn_copy);
    defer_push_entry(hml_defer_call_wrapper, fn_copy, hml_defer_call_cleanup);
}

// Structure to hold a deferred call with arguments
typedef struct {
    HmlValue fn;
    HmlValue *args;
    int num_args;
} HmlDeferCallWithArgs;

// Helper for deferring HmlValue function calls with arguments
static void hml_defer_call_with_args_wrapper(void *arg) {
    HmlDeferCallWithArgs *call = (HmlDeferCallWithArgs *)arg;
    HmlValue result = hml_call_function(call->fn, call->args, call->num_args);
    hml_release(&result);
}

static void hml_defer_call_with_args_cleanup(void *arg) {
    HmlDeferCallWithArgs *call = (HmlDeferCallWithArgs *)arg;
    // Release all args
    for (int i = 0; i < call->num_args; i++) {
        hml_release(&call->args[i]);
    }
    hml_release(&call->fn);
    free(call->args);
    free(call);
}

void hml_defer_push_call_with_args(HmlValue fn, HmlValue *args, int num_args) {
    HmlDeferCallWithArgs *call = hml_xmalloc(sizeof(HmlDeferCallWithArgs));
    call->fn = fn;
    hml_retain(&call->fn);
    call->num_args = num_args;
    call->args = hml_xmalloc(sizeof(HmlValue) * num_args);
    for (int i = 0; i < num_args; i++) {
        call->args[i] = args[i];
        hml_retain(&call->args[i]);
    }
    defer_push_entry(hml_defer_call_with_args_wrapper, call,
                     hml_defer_call_with_args_cleanup);
}

// ========== FUNCTION CALLS ==========

// Pre-created null value for fast padding (avoids repeated function calls)
static const HmlValue HML_NULL_VAL = { .type = HML_VAL_NULL };

// Function pointer typedefs for dispatch (declared once for reuse)
typedef HmlValue (*HmlFn0)(HmlClosureEnv*);
typedef HmlValue (*HmlFn1)(HmlClosureEnv*, HmlValue);
typedef HmlValue (*HmlFn2)(HmlClosureEnv*, HmlValue, HmlValue);
typedef HmlValue (*HmlFn3)(HmlClosureEnv*, HmlValue, HmlValue, HmlValue);
typedef HmlValue (*HmlFn4)(HmlClosureEnv*, HmlValue, HmlValue, HmlValue, HmlValue);
typedef HmlValue (*HmlFn5)(HmlClosureEnv*, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue);
typedef HmlValue (*HmlFn6)(HmlClosureEnv*, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue);
typedef HmlValue (*HmlFn7)(HmlClosureEnv*, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue);
typedef HmlValue (*HmlFn8)(HmlClosureEnv*, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue);

// Maximum arguments supported by indirect closure/method dispatch
// (matches HML_MAX_FUNCTION_PARAMS = 64 plus optional rest parameter).
#define HML_MAX_INDIRECT_ARGS 65

#define HML_P1  HmlValue
#define HML_P2  HmlValue, HmlValue
#define HML_P3  HmlValue, HmlValue, HmlValue
#define HML_P4  HmlValue, HmlValue, HmlValue, HmlValue
#define HML_P5  HmlValue, HmlValue, HmlValue, HmlValue, HmlValue
#define HML_P6  HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue
#define HML_P7  HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue
#define HML_P8  HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue, HmlValue
#define HML_P16 HML_P8, HML_P8
#define HML_P24 HML_P16, HML_P8
#define HML_P32 HML_P16, HML_P16
#define HML_P40 HML_P32, HML_P8
#define HML_P48 HML_P32, HML_P16
#define HML_P56 HML_P48, HML_P8
#define HML_P64 HML_P32, HML_P32

#define HML_A1(a, o)  a[(o)+0]
#define HML_A2(a, o)  a[(o)+0], a[(o)+1]
#define HML_A3(a, o)  a[(o)+0], a[(o)+1], a[(o)+2]
#define HML_A4(a, o)  a[(o)+0], a[(o)+1], a[(o)+2], a[(o)+3]
#define HML_A5(a, o)  a[(o)+0], a[(o)+1], a[(o)+2], a[(o)+3], a[(o)+4]
#define HML_A6(a, o)  a[(o)+0], a[(o)+1], a[(o)+2], a[(o)+3], a[(o)+4], a[(o)+5]
#define HML_A7(a, o)  a[(o)+0], a[(o)+1], a[(o)+2], a[(o)+3], a[(o)+4], a[(o)+5], a[(o)+6]
#define HML_A8(a, o)  a[(o)+0], a[(o)+1], a[(o)+2], a[(o)+3], a[(o)+4], a[(o)+5], a[(o)+6], a[(o)+7]
#define HML_A16(a, o) HML_A8(a, o), HML_A8(a, (o)+8)
#define HML_A24(a, o) HML_A16(a, o), HML_A8(a, (o)+16)
#define HML_A32(a, o) HML_A16(a, o), HML_A16(a, (o)+16)
#define HML_A40(a, o) HML_A32(a, o), HML_A8(a, (o)+32)
#define HML_A48(a, o) HML_A32(a, o), HML_A16(a, (o)+32)
#define HML_A56(a, o) HML_A48(a, o), HML_A8(a, (o)+48)
#define HML_A64(a, o) HML_A32(a, o), HML_A32(a, (o)+32)

// Cold path: dispatch indirect calls with 9..65 parameters (up to HML_MAX_FUNCTION_PARAMS + rest)
static __attribute__((noinline))
HmlValue hml_invoke_wide(void *fn_ptr, HmlClosureEnv *env, const HmlValue *a, int n) {
    switch (n) {
        case  9: return ((HmlValue (*)(HmlClosureEnv*, HML_P8,  HML_P1))fn_ptr)(env, HML_A8(a,0),  HML_A1(a,8));
        case 10: return ((HmlValue (*)(HmlClosureEnv*, HML_P8,  HML_P2))fn_ptr)(env, HML_A8(a,0),  HML_A2(a,8));
        case 11: return ((HmlValue (*)(HmlClosureEnv*, HML_P8,  HML_P3))fn_ptr)(env, HML_A8(a,0),  HML_A3(a,8));
        case 12: return ((HmlValue (*)(HmlClosureEnv*, HML_P8,  HML_P4))fn_ptr)(env, HML_A8(a,0),  HML_A4(a,8));
        case 13: return ((HmlValue (*)(HmlClosureEnv*, HML_P8,  HML_P5))fn_ptr)(env, HML_A8(a,0),  HML_A5(a,8));
        case 14: return ((HmlValue (*)(HmlClosureEnv*, HML_P8,  HML_P6))fn_ptr)(env, HML_A8(a,0),  HML_A6(a,8));
        case 15: return ((HmlValue (*)(HmlClosureEnv*, HML_P8,  HML_P7))fn_ptr)(env, HML_A8(a,0),  HML_A7(a,8));
        case 16: return ((HmlValue (*)(HmlClosureEnv*, HML_P16))fn_ptr)(env, HML_A16(a,0));
        case 17: return ((HmlValue (*)(HmlClosureEnv*, HML_P16, HML_P1))fn_ptr)(env, HML_A16(a,0), HML_A1(a,16));
        case 18: return ((HmlValue (*)(HmlClosureEnv*, HML_P16, HML_P2))fn_ptr)(env, HML_A16(a,0), HML_A2(a,16));
        case 19: return ((HmlValue (*)(HmlClosureEnv*, HML_P16, HML_P3))fn_ptr)(env, HML_A16(a,0), HML_A3(a,16));
        case 20: return ((HmlValue (*)(HmlClosureEnv*, HML_P16, HML_P4))fn_ptr)(env, HML_A16(a,0), HML_A4(a,16));
        case 21: return ((HmlValue (*)(HmlClosureEnv*, HML_P16, HML_P5))fn_ptr)(env, HML_A16(a,0), HML_A5(a,16));
        case 22: return ((HmlValue (*)(HmlClosureEnv*, HML_P16, HML_P6))fn_ptr)(env, HML_A16(a,0), HML_A6(a,16));
        case 23: return ((HmlValue (*)(HmlClosureEnv*, HML_P16, HML_P7))fn_ptr)(env, HML_A16(a,0), HML_A7(a,16));
        case 24: return ((HmlValue (*)(HmlClosureEnv*, HML_P24))fn_ptr)(env, HML_A24(a,0));
        case 25: return ((HmlValue (*)(HmlClosureEnv*, HML_P24, HML_P1))fn_ptr)(env, HML_A24(a,0), HML_A1(a,24));
        case 26: return ((HmlValue (*)(HmlClosureEnv*, HML_P24, HML_P2))fn_ptr)(env, HML_A24(a,0), HML_A2(a,24));
        case 27: return ((HmlValue (*)(HmlClosureEnv*, HML_P24, HML_P3))fn_ptr)(env, HML_A24(a,0), HML_A3(a,24));
        case 28: return ((HmlValue (*)(HmlClosureEnv*, HML_P24, HML_P4))fn_ptr)(env, HML_A24(a,0), HML_A4(a,24));
        case 29: return ((HmlValue (*)(HmlClosureEnv*, HML_P24, HML_P5))fn_ptr)(env, HML_A24(a,0), HML_A5(a,24));
        case 30: return ((HmlValue (*)(HmlClosureEnv*, HML_P24, HML_P6))fn_ptr)(env, HML_A24(a,0), HML_A6(a,24));
        case 31: return ((HmlValue (*)(HmlClosureEnv*, HML_P24, HML_P7))fn_ptr)(env, HML_A24(a,0), HML_A7(a,24));
        case 32: return ((HmlValue (*)(HmlClosureEnv*, HML_P32))fn_ptr)(env, HML_A32(a,0));
        case 33: return ((HmlValue (*)(HmlClosureEnv*, HML_P32, HML_P1))fn_ptr)(env, HML_A32(a,0), HML_A1(a,32));
        case 34: return ((HmlValue (*)(HmlClosureEnv*, HML_P32, HML_P2))fn_ptr)(env, HML_A32(a,0), HML_A2(a,32));
        case 35: return ((HmlValue (*)(HmlClosureEnv*, HML_P32, HML_P3))fn_ptr)(env, HML_A32(a,0), HML_A3(a,32));
        case 36: return ((HmlValue (*)(HmlClosureEnv*, HML_P32, HML_P4))fn_ptr)(env, HML_A32(a,0), HML_A4(a,32));
        case 37: return ((HmlValue (*)(HmlClosureEnv*, HML_P32, HML_P5))fn_ptr)(env, HML_A32(a,0), HML_A5(a,32));
        case 38: return ((HmlValue (*)(HmlClosureEnv*, HML_P32, HML_P6))fn_ptr)(env, HML_A32(a,0), HML_A6(a,32));
        case 39: return ((HmlValue (*)(HmlClosureEnv*, HML_P32, HML_P7))fn_ptr)(env, HML_A32(a,0), HML_A7(a,32));
        case 40: return ((HmlValue (*)(HmlClosureEnv*, HML_P40))fn_ptr)(env, HML_A40(a,0));
        case 41: return ((HmlValue (*)(HmlClosureEnv*, HML_P40, HML_P1))fn_ptr)(env, HML_A40(a,0), HML_A1(a,40));
        case 42: return ((HmlValue (*)(HmlClosureEnv*, HML_P40, HML_P2))fn_ptr)(env, HML_A40(a,0), HML_A2(a,40));
        case 43: return ((HmlValue (*)(HmlClosureEnv*, HML_P40, HML_P3))fn_ptr)(env, HML_A40(a,0), HML_A3(a,40));
        case 44: return ((HmlValue (*)(HmlClosureEnv*, HML_P40, HML_P4))fn_ptr)(env, HML_A40(a,0), HML_A4(a,40));
        case 45: return ((HmlValue (*)(HmlClosureEnv*, HML_P40, HML_P5))fn_ptr)(env, HML_A40(a,0), HML_A5(a,40));
        case 46: return ((HmlValue (*)(HmlClosureEnv*, HML_P40, HML_P6))fn_ptr)(env, HML_A40(a,0), HML_A6(a,40));
        case 47: return ((HmlValue (*)(HmlClosureEnv*, HML_P40, HML_P7))fn_ptr)(env, HML_A40(a,0), HML_A7(a,40));
        case 48: return ((HmlValue (*)(HmlClosureEnv*, HML_P48))fn_ptr)(env, HML_A48(a,0));
        case 49: return ((HmlValue (*)(HmlClosureEnv*, HML_P48, HML_P1))fn_ptr)(env, HML_A48(a,0), HML_A1(a,48));
        case 50: return ((HmlValue (*)(HmlClosureEnv*, HML_P48, HML_P2))fn_ptr)(env, HML_A48(a,0), HML_A2(a,48));
        case 51: return ((HmlValue (*)(HmlClosureEnv*, HML_P48, HML_P3))fn_ptr)(env, HML_A48(a,0), HML_A3(a,48));
        case 52: return ((HmlValue (*)(HmlClosureEnv*, HML_P48, HML_P4))fn_ptr)(env, HML_A48(a,0), HML_A4(a,48));
        case 53: return ((HmlValue (*)(HmlClosureEnv*, HML_P48, HML_P5))fn_ptr)(env, HML_A48(a,0), HML_A5(a,48));
        case 54: return ((HmlValue (*)(HmlClosureEnv*, HML_P48, HML_P6))fn_ptr)(env, HML_A48(a,0), HML_A6(a,48));
        case 55: return ((HmlValue (*)(HmlClosureEnv*, HML_P48, HML_P7))fn_ptr)(env, HML_A48(a,0), HML_A7(a,48));
        case 56: return ((HmlValue (*)(HmlClosureEnv*, HML_P56))fn_ptr)(env, HML_A56(a,0));
        case 57: return ((HmlValue (*)(HmlClosureEnv*, HML_P56, HML_P1))fn_ptr)(env, HML_A56(a,0), HML_A1(a,56));
        case 58: return ((HmlValue (*)(HmlClosureEnv*, HML_P56, HML_P2))fn_ptr)(env, HML_A56(a,0), HML_A2(a,56));
        case 59: return ((HmlValue (*)(HmlClosureEnv*, HML_P56, HML_P3))fn_ptr)(env, HML_A56(a,0), HML_A3(a,56));
        case 60: return ((HmlValue (*)(HmlClosureEnv*, HML_P56, HML_P4))fn_ptr)(env, HML_A56(a,0), HML_A4(a,56));
        case 61: return ((HmlValue (*)(HmlClosureEnv*, HML_P56, HML_P5))fn_ptr)(env, HML_A56(a,0), HML_A5(a,56));
        case 62: return ((HmlValue (*)(HmlClosureEnv*, HML_P56, HML_P6))fn_ptr)(env, HML_A56(a,0), HML_A6(a,56));
        case 63: return ((HmlValue (*)(HmlClosureEnv*, HML_P56, HML_P7))fn_ptr)(env, HML_A56(a,0), HML_A7(a,56));
        case 64: return ((HmlValue (*)(HmlClosureEnv*, HML_P64))fn_ptr)(env, HML_A64(a,0));
        case 65: return ((HmlValue (*)(HmlClosureEnv*, HML_P64, HML_P1))fn_ptr)(env, HML_A64(a,0), HML_A1(a,64));
        default:
            hml_runtime_error("Functions with more than %d arguments not supported", HML_MAX_INDIRECT_ARGS);
    }
}

// Hot path: dispatch function call with optimized branching.
// This is the raw dispatch that ignores any bound 'self' on the callee;
// hml_call_method uses it directly after setting hml_self itself (an explicit
// receiver always wins over a stored binding, matching the interpreter).
__attribute__((hot))
HmlValue hml_call_function_no_bind(HmlValue fn, HmlValue *args, int num_args) {
    // Validate args pointer if we have arguments
    if (__builtin_expect(num_args > 0 && args == NULL, 0)) {
        hml_runtime_error("Function called with NULL args array");
    }

    // Fast path: builtin functions (common for stdlib)
    if (__builtin_expect(fn.type == HML_VAL_BUILTIN_FN, 0)) {
        return fn.as.as_builtin_fn(args, num_args);
    }

    // Main path: user-defined functions
    if (__builtin_expect(fn.type == HML_VAL_FUNCTION && fn.as.as_function != NULL, 1)) {
        HmlFunction *func = fn.as.as_function;
        void *fn_ptr = func->fn_ptr;

        // Null check (rare error case)
        if (__builtin_expect(fn_ptr == NULL, 0)) {
            hml_runtime_error("Function pointer is NULL");
        }

        int num_params = func->num_params;
        int num_required = func->num_required;
        int has_rest_param = func->has_rest_param;

        // Arity check (error cases are rare)
        const char *fn_name = func->name ? func->name : "<anonymous>";
        if (__builtin_expect(num_args < num_required, 0)) {
            if (has_rest_param) {
                hml_runtime_error("Function '%s' expects at least %d arguments, got %d", fn_name, num_required, num_args);
            } else {
                hml_runtime_error("Function '%s' expects %d arguments, got %d", fn_name, num_required, num_args);
            }
        }
        // Only check max args if no rest param
        if (__builtin_expect(!has_rest_param && num_args > num_params, 0)) {
            hml_runtime_error("Function '%s' expects %d arguments, got %d", fn_name, num_params, num_args);
        }

        HmlClosureEnv *env = (HmlClosureEnv*)func->closure_env;

        // Handle rest parameter: collect extra args into array
        // Function actually takes num_params + 1 params (last is rest array)
        if (has_rest_param) {
            int total_params = num_params + 1;  // Regular params + rest array
            if (__builtin_expect(total_params > HML_MAX_INDIRECT_ARGS, 0)) {
                hml_runtime_error("Functions with more than %d regular parameters + rest not supported",
                                  HML_MAX_INDIRECT_ARGS - 1);
            }

            HmlValue rest_array = hml_val_array();
            if (args != NULL) {
                for (int i = num_params; i < num_args; i++) {
                    hml_array_push(rest_array, args[i]);
                }
            }

            // Prepare padded args with rest array as last param
            HmlValue padded_args[HML_MAX_INDIRECT_ARGS];

            // Copy provided args up to num_params
            int copy_count = (num_args < num_params) ? num_args : num_params;
            if (args != NULL) {
                for (int i = 0; i < copy_count; i++) {
                    padded_args[i] = args[i];
                }
            }
            // Fill remaining regular params with null
            for (int i = num_args; i < num_params; i++) {
                padded_args[i] = HML_NULL_VAL;
            }
            // Add rest array as last param
            padded_args[num_params] = rest_array;

            HmlValue result;
            switch (total_params) {
                case 1: result = ((HmlFn1)fn_ptr)(env, padded_args[0]); break;
                case 2: result = ((HmlFn2)fn_ptr)(env, padded_args[0], padded_args[1]); break;
                case 3: result = ((HmlFn3)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2]); break;
                case 4: result = ((HmlFn4)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2], padded_args[3]); break;
                case 5: result = ((HmlFn5)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2], padded_args[3], padded_args[4]); break;
                case 6: result = ((HmlFn6)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2], padded_args[3], padded_args[4], padded_args[5]); break;
                case 7: result = ((HmlFn7)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2], padded_args[3], padded_args[4], padded_args[5], padded_args[6]); break;
                case 8: result = ((HmlFn8)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2], padded_args[3], padded_args[4], padded_args[5], padded_args[6], padded_args[7]); break;
                default:
                    result = hml_invoke_wide(fn_ptr, env, padded_args, total_params);
                    break;
            }
            hml_release(&rest_array);
            return result;
        }

        // Fast paths for common arities (0-3 params cover ~90% of functions)
        // Avoid padded_args array entirely when num_args == num_params
        if (__builtin_expect(num_args == num_params, 1)) {
            switch (num_params) {
                case 0: return ((HmlFn0)fn_ptr)(env);
                case 1: return ((HmlFn1)fn_ptr)(env, args[0]);
                case 2: return ((HmlFn2)fn_ptr)(env, args[0], args[1]);
                case 3: return ((HmlFn3)fn_ptr)(env, args[0], args[1], args[2]);
                case 4: return ((HmlFn4)fn_ptr)(env, args[0], args[1], args[2], args[3]);
                case 5: return ((HmlFn5)fn_ptr)(env, args[0], args[1], args[2], args[3], args[4]);
                case 6: return ((HmlFn6)fn_ptr)(env, args[0], args[1], args[2], args[3], args[4], args[5]);
                case 7: return ((HmlFn7)fn_ptr)(env, args[0], args[1], args[2], args[3], args[4], args[5], args[6]);
                case 8: return ((HmlFn8)fn_ptr)(env, args[0], args[1], args[2], args[3], args[4], args[5], args[6], args[7]);
                default: return hml_invoke_wide(fn_ptr, env, args, num_params);
            }
        }

        if (__builtin_expect(num_params > HML_MAX_INDIRECT_ARGS, 0)) {
            hml_runtime_error("Functions with more than %d arguments not supported", HML_MAX_INDIRECT_ARGS);
        }

        // Slow path: need to pad args with nulls for optional parameters
        HmlValue padded_args[HML_MAX_INDIRECT_ARGS];

        // Copy provided args (use memcpy for larger copies)
        if (num_args <= 4) {
            for (int i = 0; i < num_args; i++) {
                padded_args[i] = args[i];
            }
        } else {
            memcpy(padded_args, args, num_args * sizeof(HmlValue));
        }

        // Fill remaining with null (use static null value)
        for (int i = num_args; i < num_params; i++) {
            padded_args[i] = HML_NULL_VAL;
        }

        switch (num_params) {
            case 1: return ((HmlFn1)fn_ptr)(env, padded_args[0]);
            case 2: return ((HmlFn2)fn_ptr)(env, padded_args[0], padded_args[1]);
            case 3: return ((HmlFn3)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2]);
            case 4: return ((HmlFn4)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2], padded_args[3]);
            case 5: return ((HmlFn5)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2], padded_args[3], padded_args[4]);
            case 6: return ((HmlFn6)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2], padded_args[3], padded_args[4], padded_args[5]);
            case 7: return ((HmlFn7)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2], padded_args[3], padded_args[4], padded_args[5], padded_args[6]);
            case 8: return ((HmlFn8)fn_ptr)(env, padded_args[0], padded_args[1], padded_args[2], padded_args[3], padded_args[4], padded_args[5], padded_args[6], padded_args[7]);
            default:
                return hml_invoke_wide(fn_ptr, env, padded_args, num_params);
        }
    }

    hml_runtime_error("Cannot call non-function value (type: %s)", hml_typeof_str(fn));
}

// Public entry point: honors a bound 'self' on extracted methods.
// When the callee was extracted from an object (let g = obj.method;), calling
// it through this path runs with 'self' bound to that object.
__attribute__((hot))
HmlValue hml_call_function(HmlValue fn, HmlValue *args, int num_args) {
    if (__builtin_expect(fn.type == HML_VAL_FUNCTION && fn.as.as_function != NULL &&
                         fn.as.as_function->has_bound_self, 0)) {
        HmlValue prev_self = hml_self;
        hml_self = fn.as.as_function->bound_self;
        hml_retain(&hml_self);

        HmlValue result = hml_call_function_no_bind(fn, args, num_args);

        hml_release(&hml_self);
        hml_self = prev_self;
        return result;
    }
    return hml_call_function_no_bind(fn, args, num_args);
}

// Call a function with named arguments - reorders args to match parameter names
HmlValue hml_call_function_named(HmlValue fn, HmlValue *args, const char **arg_names, int num_args) {
    // If no named arguments or not a function, fall back to regular call
    if (arg_names == NULL || fn.type != HML_VAL_FUNCTION) {
        return hml_call_function(fn, args, num_args);
    }

    HmlFunction *func = fn.as.as_function;

    // Check if function has parameter names
    if (func->param_names == NULL) {
        hml_runtime_error("Cannot use named arguments with function '%s' (no parameter info)",
                         func->name ? func->name : "<anonymous>");
    }

    // Allocate reordered args array
    HmlValue reordered[8];  // Stack allocation for up to 8 params
    HmlValue *reordered_args = (func->num_params <= 8) ? reordered : hml_xmalloc(sizeof(HmlValue) * func->num_params);

    // Initialize to null
    for (int i = 0; i < func->num_params; i++) {
        reordered_args[i] = HML_NULL_VAL;
    }

    // Track which args have been used
    int used[8] = {0};  // Assumes max 8 args for simplicity
    int *arg_used = (num_args <= 8) ? used : hml_xcalloc(num_args, sizeof(int));

    // First pass: place named arguments
    for (int i = 0; i < num_args; i++) {
        if (arg_names[i] != NULL) {
            // Find the parameter with this name
            int found = 0;
            for (int j = 0; j < func->num_params; j++) {
                if (func->param_names[j] && strcmp(func->param_names[j], arg_names[i]) == 0) {
                    if (reordered_args[j].type != HML_VAL_NULL) {
                        if (reordered_args != reordered) free(reordered_args);
                        if (arg_used != used) free(arg_used);
                        hml_runtime_error("Duplicate argument for parameter '%s'", func->param_names[j]);
                    }
                    reordered_args[j] = args[i];
                    arg_used[i] = 1;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                if (reordered_args != reordered) free(reordered_args);
                if (arg_used != used) free(arg_used);
                hml_runtime_error("Unknown parameter name '%s'", arg_names[i]);
            }
        }
    }

    // Second pass: place positional arguments in remaining slots
    int next_slot = 0;
    for (int i = 0; i < num_args; i++) {
        if (!arg_used[i]) {
            // Find next unfilled slot
            while (next_slot < func->num_params && reordered_args[next_slot].type != HML_VAL_NULL) {
                next_slot++;
            }
            if (next_slot < func->num_params) {
                reordered_args[next_slot] = args[i];
                next_slot++;
            }
        }
    }

    if (arg_used != used) free(arg_used);

    // Call with reordered args
    HmlValue result = hml_call_function(fn, reordered_args, func->num_params);

    if (reordered_args != reordered) free(reordered_args);

    return result;
}

// Thread-local self for method calls
__thread HmlValue hml_self = {0};

HmlValue hml_call_method(HmlValue obj, const char *method, HmlValue *args, int num_args) {
    // Handle string methods
    if (obj.type == HML_VAL_STRING) {
        if (strcmp(method, "chars") == 0 && num_args == 0) {
            return hml_string_chars(obj);
        }
        if (strcmp(method, "bytes") == 0 && num_args == 0) {
            return hml_string_bytes(obj);
        }
        if (strcmp(method, "to_bytes") == 0 && num_args == 0) {
            return hml_string_to_bytes(obj);
        }
        if (strcmp(method, "substr") == 0 && num_args == 2) {
            return hml_string_substr(obj, args[0], args[1]);
        }
        if (strcmp(method, "substr") == 0 && num_args == 1) {
            return hml_string_substr_from(obj, args[0]);
        }
        if (strcmp(method, "slice") == 0 && num_args == 2) {
            return hml_string_slice(obj, args[0], args[1]);
        }
        if (strcmp(method, "slice") == 0 && num_args == 1) {
            return hml_string_slice(obj, args[0], hml_string_length(obj));
        }
        if (strcmp(method, "find") == 0 && num_args == 1) {
            return hml_string_find(obj, args[0]);
        }
        if (strcmp(method, "rfind") == 0 && num_args == 1) {
            return hml_string_rfind(obj, args[0]);
        }
        if (strcmp(method, "contains") == 0 && num_args == 1) {
            return hml_string_contains(obj, args[0]);
        }
        if (strcmp(method, "split") == 0 && num_args == 1) {
            return hml_string_split(obj, args[0]);
        }
        if (strcmp(method, "trim") == 0 && num_args == 0) {
            return hml_string_trim(obj);
        }
        if ((strcmp(method, "to_upper") == 0 || strcmp(method, "upper") == 0) && num_args == 0) {
            return hml_string_to_upper(obj);
        }
        if ((strcmp(method, "to_lower") == 0 || strcmp(method, "lower") == 0) && num_args == 0) {
            return hml_string_to_lower(obj);
        }
        if (strcmp(method, "starts_with") == 0 && num_args == 1) {
            return hml_string_starts_with(obj, args[0]);
        }
        if (strcmp(method, "ends_with") == 0 && num_args == 1) {
            return hml_string_ends_with(obj, args[0]);
        }
        if (strcmp(method, "replace") == 0 && num_args == 2) {
            return hml_string_replace(obj, args[0], args[1]);
        }
        if (strcmp(method, "replace_all") == 0 && num_args == 2) {
            return hml_string_replace_all(obj, args[0], args[1]);
        }
        if (strcmp(method, "repeat") == 0 && num_args == 1) {
            return hml_string_repeat(obj, args[0]);
        }
        if (strcmp(method, "char_at") == 0 && num_args == 1) {
            return hml_string_char_at(obj, args[0]);
        }
        if (strcmp(method, "byte_at") == 0 && num_args == 1) {
            return hml_string_byte_at(obj, args[0]);
        }
        if (strcmp(method, "deserialize") == 0 && num_args == 0) {
            return hml_deserialize(obj);
        }
        hml_runtime_error("String has no method '%s'", method);
    }

    // Handle array methods
    if (obj.type == HML_VAL_ARRAY) {
        if (strcmp(method, "push") == 0 && num_args == 1) {
            hml_array_push(obj, args[0]);
            return hml_val_null();
        }
        if (strcmp(method, "pop") == 0 && num_args == 0) {
            return hml_array_pop(obj);
        }
        if (strcmp(method, "shift") == 0 && num_args == 0) {
            return hml_array_shift(obj);
        }
        if (strcmp(method, "unshift") == 0 && num_args == 1) {
            hml_array_unshift(obj, args[0]);
            return hml_val_null();
        }
        if (strcmp(method, "insert") == 0 && num_args == 2) {
            hml_array_insert(obj, args[0], args[1]);
            return hml_val_null();
        }
        if (strcmp(method, "remove") == 0 && num_args == 1) {
            return hml_array_remove(obj, args[0]);
        }
        if (strcmp(method, "find") == 0 && num_args == 1) {
            return hml_array_find(obj, args[0]);
        }
        if (strcmp(method, "contains") == 0 && num_args == 1) {
            return hml_array_contains(obj, args[0]);
        }
        if (strcmp(method, "slice") == 0 && num_args == 2) {
            return hml_array_slice(obj, args[0], args[1]);
        }
        if (strcmp(method, "join") == 0 && num_args == 1) {
            return hml_array_join(obj, args[0]);
        }
        if (strcmp(method, "concat") == 0 && num_args == 1) {
            return hml_array_concat(obj, args[0]);
        }
        // In-place mutators return the receiver itself for chaining (owned ref)
        if (strcmp(method, "reverse") == 0 && num_args == 0) {
            hml_array_reverse(obj);
            hml_retain(&obj);
            return obj;
        }
        if (strcmp(method, "sort") == 0 && (num_args == 0 || num_args == 1)) {
            hml_array_sort(obj, num_args == 1 ? args[0] : hml_val_null());
            hml_retain(&obj);
            return obj;
        }
        if (strcmp(method, "fill") == 0 && num_args >= 1 && num_args <= 3) {
            hml_array_fill(obj, args[0],
                           num_args >= 2 ? args[1] : hml_val_null(),
                           num_args >= 3 ? args[2] : hml_val_null());
            hml_retain(&obj);
            return obj;
        }
        if (strcmp(method, "first") == 0 && num_args == 0) {
            return hml_array_first(obj);
        }
        if (strcmp(method, "last") == 0 && num_args == 0) {
            return hml_array_last(obj);
        }
        if (strcmp(method, "clear") == 0 && num_args == 0) {
            hml_array_clear(obj);
            return hml_val_null();
        }
        if (strcmp(method, "map") == 0 && num_args == 1) {
            return hml_array_map(obj, args[0]);
        }
        if (strcmp(method, "filter") == 0 && num_args == 1) {
            return hml_array_filter(obj, args[0]);
        }
        if ((strcmp(method, "reduce") == 0) && (num_args == 1 || num_args == 2)) {
            HmlValue initial = (num_args == 2) ? args[1] : hml_val_null();
            return hml_array_reduce_n(obj, args[0], initial, num_args == 2);
        }
        hml_runtime_error("Array has no method '%s'", method);
    }

    // Handle file methods
    if (obj.type == HML_VAL_FILE) {
        if (strcmp(method, "read") == 0 && (num_args == 0 || num_args == 1)) {
            HmlValue size = (num_args == 1) ? args[0] : hml_val_i32(0);
            return hml_file_read(obj, size);
        }
        if (strcmp(method, "read_bytes") == 0 && num_args == 1) {
            return hml_file_read_bytes(obj, args[0]);
        }
        if (strcmp(method, "read_binary") == 0 && (num_args == 0 || num_args == 1)) {
            HmlValue size = (num_args == 1) ? args[0] : hml_val_i32(-1);
            return hml_file_read_binary(obj, size);
        }
        if (strcmp(method, "write") == 0 && num_args == 1) {
            return hml_file_write(obj, args[0]);
        }
        if (strcmp(method, "write_bytes") == 0 && num_args == 1) {
            return hml_file_write_bytes(obj, args[0]);
        }
        if (strcmp(method, "seek") == 0 && num_args == 1) {
            return hml_file_seek(obj, args[0]);
        }
        if (strcmp(method, "tell") == 0 && num_args == 0) {
            return hml_file_tell(obj);
        }
        if (strcmp(method, "close") == 0 && num_args == 0) {
            hml_file_close(obj);
            return hml_val_null();
        }
        hml_runtime_error("File has no method '%s'", method);
    }

    // Handle channel methods
    if (obj.type == HML_VAL_CHANNEL) {
        if (strcmp(method, "send") == 0 && num_args == 1) {
            hml_channel_send(obj, args[0]);
            return hml_val_null();
        }
        if (strcmp(method, "recv") == 0 && num_args == 0) {
            return hml_channel_recv(obj);
        }
        if (strcmp(method, "recv_timeout") == 0 && num_args == 1) {
            return hml_channel_recv_timeout(obj, args[0]);
        }
        if (strcmp(method, "send_timeout") == 0 && num_args == 2) {
            return hml_channel_send_timeout(obj, args[0], args[1]);
        }
        if (strcmp(method, "close") == 0 && num_args == 0) {
            hml_channel_close(obj);
            return hml_val_null();
        }
        hml_runtime_error("Channel has no method '%s'", method);
    }

    // Handle socket methods
    if (obj.type == HML_VAL_SOCKET) {
        if (strcmp(method, "bind") == 0 && num_args == 2) {
            hml_socket_bind(obj, args[0], args[1]);
            return hml_val_null();
        }
        if (strcmp(method, "listen") == 0 && num_args == 1) {
            hml_socket_listen(obj, args[0]);
            return hml_val_null();
        }
        if (strcmp(method, "accept") == 0 && num_args == 0) {
            return hml_socket_accept(obj);
        }
        if (strcmp(method, "connect") == 0 && num_args == 2) {
            hml_socket_connect(obj, args[0], args[1]);
            return hml_val_null();
        }
        if (strcmp(method, "send") == 0 && num_args == 1) {
            return hml_socket_send(obj, args[0]);
        }
        if (strcmp(method, "recv") == 0 && num_args == 1) {
            return hml_socket_recv(obj, args[0]);
        }
        if (strcmp(method, "sendto") == 0 && num_args == 3) {
            return hml_socket_sendto(obj, args[0], args[1], args[2]);
        }
        if (strcmp(method, "recvfrom") == 0 && num_args == 1) {
            return hml_socket_recvfrom(obj, args[0]);
        }
        if (strcmp(method, "setsockopt") == 0 && num_args == 3) {
            hml_socket_setsockopt(obj, args[0], args[1], args[2]);
            return hml_val_null();
        }
        if (strcmp(method, "set_timeout") == 0 && num_args == 1) {
            hml_socket_set_timeout(obj, args[0]);
            return hml_val_null();
        }
        if (strcmp(method, "set_nonblocking") == 0 && num_args == 1) {
            hml_socket_set_nonblocking(obj, args[0]);
            return hml_val_null();
        }
        if (strcmp(method, "close") == 0 && num_args == 0) {
            hml_socket_close(obj);
            return hml_val_null();
        }
        hml_runtime_error("Socket has no method '%s'", method);
    }

    // Handle object methods
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        hml_runtime_error("Cannot call method '%s' on non-object (type: %s)",
                method, hml_typeof_str(obj));
    }

    // Get the method function from the object
    HmlValue fn = hml_object_get_field(obj, method);
    if (fn.type == HML_VAL_NULL) {
        // Fallback to built-in object methods if no custom method exists
        if (strcmp(method, "keys") == 0 && num_args == 0) {
            return hml_object_keys(obj);
        }
        if (strcmp(method, "values") == 0 && num_args == 0) {
            return hml_object_values(obj);
        }
        if (strcmp(method, "entries") == 0 && num_args == 0) {
            return hml_object_entries(obj);
        }
        if (strcmp(method, "has") == 0 && num_args == 1) {
            if (args[0].type == HML_VAL_STRING) {
                return hml_val_bool(hml_object_has_field(obj, args[0].as.as_string->data));
            }
            char key_buf[64];
            if (hml_value_coerce_to_key(args[0], key_buf, sizeof(key_buf))) {
                return hml_val_bool(hml_object_has_field(obj, key_buf));
            }
            hml_runtime_error("Object.has() requires string, number, bool, or rune argument");
        }
        if (strcmp(method, "delete") == 0 && num_args == 1) {
            if (args[0].type == HML_VAL_STRING) {
                return hml_val_bool(hml_object_delete_field(obj, args[0].as.as_string->data));
            }
            char key_buf[64];
            if (hml_value_coerce_to_key(args[0], key_buf, sizeof(key_buf))) {
                return hml_val_bool(hml_object_delete_field(obj, key_buf));
            }
            hml_runtime_error("Object.delete() requires string, number, bool, or rune argument");
        }
        hml_runtime_error("Object has no method '%s'", method);
    }

    // Save previous self and set new one
    HmlValue prev_self = hml_self;
    hml_self = obj;
    hml_retain(&hml_self);

    // Call the method. Use the no-bind dispatch: the explicit receiver set
    // above must win even if the stored field is an extracted bound method.
    HmlValue result = hml_call_function_no_bind(fn, args, num_args);

    // Restore previous self
    hml_release(&hml_self);
    hml_self = prev_self;

    hml_release(&fn);
    return result;
}

// ========== CALL STACK TRACKING ==========

// Thread-local call depth counter for stack overflow detection
// Exposed globally for inline macro access (hml_g_call_depth)
__thread int hml_g_call_depth = 0;

// Thread-local maximum call depth (can be modified at runtime)
// Initialized to default value, can be changed via set_stack_limit()
__thread int hml_g_max_call_depth = HML_MAX_CALL_DEPTH;

// Get the current stack limit
HmlValue hml_get_stack_limit(void) {
    return hml_val_i32(hml_g_max_call_depth);
}

// Set the stack limit (returns the old limit)
HmlValue hml_set_stack_limit(HmlValue limit) {
    int old_limit = hml_g_max_call_depth;
    int new_limit = hml_to_i32(limit);
    if (new_limit <= 0) {
        hml_runtime_error("set_stack_limit() expects a positive integer");
    }
    hml_g_max_call_depth = new_limit;
    return hml_val_i32(old_limit);
}

// Builtin wrapper versions (for function references)
HmlValue hml_builtin_get_stack_limit(HmlClosureEnv *env) {
    (void)env;
    return hml_get_stack_limit();
}

HmlValue hml_builtin_set_stack_limit(HmlClosureEnv *env, HmlValue limit) {
    (void)env;
    return hml_set_stack_limit(limit);
}

// Per-thread allocation counters (zero cross-thread contention)
__thread uint64_t hml_tls_alloc_count = 0;
__thread uint64_t hml_tls_alloc_bytes = 0;

HmlValue hml_alloc_count(void) {
    return hml_val_i64((int64_t)hml_tls_alloc_count);
}

HmlValue hml_alloc_bytes(void) {
    return hml_val_i64((int64_t)hml_tls_alloc_bytes);
}

HmlValue hml_builtin_alloc_count(HmlClosureEnv *env) {
    (void)env;
    return hml_alloc_count();
}

HmlValue hml_builtin_alloc_bytes(HmlClosureEnv *env) {
    (void)env;
    return hml_alloc_bytes();
}

// Function versions for backwards compatibility (macros are faster)
void hml_call_enter(void) {
    HML_CALL_ENTER();
}

void hml_call_exit(void) {
    HML_CALL_EXIT();
}

