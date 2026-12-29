/*
 * Hemlock C Code Generator - Core
 *
 * Core functionality: context management, output helpers, variable tracking,
 * scope management, and defer support.
 *
 * Expression generation:  codegen_expr.c
 * Statement generation:   codegen_stmt.c
 * Closure analysis:       codegen_closure.c
 * Program generation:     codegen_program.c
 * Module compilation:     codegen_module.c
 */

#include "codegen_internal.h"
#include "hemlock_compat.h"
#include "hemlock_alloc.h"
#include "utf8.h"

// ========== SAFE CAPACITY GROWTH ==========

// Helper to safely compute new capacity (returns -1 on overflow)
static int safe_double_capacity(int current, int min_default) {
    if (current == 0) return min_default;
    if (current > INT_MAX / 2) return -1;  // Would overflow
    return current * 2;
}

// ========== CONTEXT MANAGEMENT ==========

CodegenContext* codegen_new(FILE *output) {
    // calloc (not malloc): zero-initialise every field so any member not
    // explicitly set below defaults to 0/NULL. The fields are otherwise
    // assigned by hand, and a missed one is read as heap garbage, making
    // codegen non-deterministic.
    CodegenContext *ctx = calloc(1, sizeof(CodegenContext));
    if (!ctx) {
        fprintf(stderr, "error: Memory allocation failed for codegen context\n");
        return NULL;
    }
    ctx->output = output;
    module_cache_map_init(&ctx->string_literals);
    ctx->indent = 0;
    ctx->temp_counter = 0;
    ctx->label_counter = 0;
    ctx->func_counter = 0;
    ctx->in_function = 0;
    ctx->inline_depth = 0;
    ctx->local_vars = NULL;
    ctx->local_needs_cleanup = NULL;
    ctx->local_annots = NULL;
    ctx->local_array_elem_types = NULL;
    ctx->local_param_scalar_types = NULL;
    ctx->local_is_raw = NULL;
    ctx->main_annot_names = NULL;
    ctx->main_annot_types = NULL;
    ctx->num_main_annots = 0;
    ctx->main_annot_capacity = 0;
    ctx->main_array_elem_names = NULL;
    ctx->main_array_elem_types = NULL;
    ctx->num_main_array_elems = 0;
    ctx->main_array_elem_capacity = 0;
    ctx->num_locals = 0;
    ctx->local_capacity = 0;
    ctx->locals_body_start = 0;
    ctx->consumed_temps = NULL;
    ctx->num_consumed_temps = 0;
    ctx->consumed_temps_capacity = 0;
    ctx->current_scope = NULL;
    ctx->closures = NULL;
    ctx->func_params = NULL;
    ctx->num_func_params = 0;
    ctx->func_param_is_ref = NULL;
    ctx->func_rest_param = NULL;
    ctx->defer_stack = NULL;
    ctx->defer_scope_depth = 0;
    ctx->current_closure = NULL;
    ctx->shared_env_name = NULL;
    ctx->shared_env_vars = NULL;
    ctx->shared_env_num_vars = 0;
    ctx->shared_env_capacity = 0;
    ctx->shared_env_indices = NULL;
    ctx->shared_env_borrowed = 0;
    ctx->module_cache = NULL;
    ctx->current_module = NULL;
    ctx->main_vars = NULL;
    ctx->num_main_vars = 0;
    ctx->main_vars_capacity = 0;
    ctx->main_funcs = NULL;
    ctx->main_func_params = NULL;
    ctx->main_func_has_rest = NULL;
    ctx->main_func_param_is_ref = NULL;
    ctx->main_func_ast = NULL;
    ctx->main_func_inlinable = NULL;
    ctx->main_func_overflow_wrap = NULL;
    ctx->num_main_funcs = 0;
    ctx->main_funcs_capacity = 0;
    ctx->main_imports = NULL;
    ctx->num_main_imports = 0;
    ctx->main_imports_capacity = 0;
    ctx->extern_fns = NULL;
    ctx->num_extern_fns = 0;
    ctx->extern_fns_capacity = 0;
    ctx->shadow_vars = NULL;
    ctx->num_shadow_vars = 0;
    ctx->shadow_vars_capacity = 0;
    ctx->const_vars = NULL;
    ctx->num_const_vars = 0;
    ctx->const_vars_capacity = 0;
    ctx->try_finally_depth = 0;
    ctx->finally_labels = NULL;
    ctx->return_value_vars = NULL;
    ctx->has_return_vars = NULL;
    ctx->tf_try_depth = NULL;
    ctx->tf_loop_body = NULL;
    ctx->tf_switch_depth = NULL;
    ctx->tf_num_locals = NULL;
    ctx->tf_pending = NULL;
    ctx->tf_num_pending = NULL;
    ctx->tf_pending_cap = NULL;
    ctx->try_finally_capacity = 0;
    ctx->try_body_depth = 0;
    ctx->loop_depth = 0;
    ctx->loop_body_locals = NULL;
    ctx->loop_body_try_depth = NULL;
    ctx->loop_body_depth = 0;
    ctx->loop_body_capacity = 0;
    ctx->switch_depth = 0;
    ctx->switch_end_labels = NULL;
    ctx->switch_loop_depths = NULL;
    ctx->switch_end_capacity = 0;
    ctx->for_continue_labels = NULL;
    ctx->for_continue_depth = 0;
    ctx->for_continue_capacity = 0;
    ctx->loop_labels = NULL;
    ctx->loop_break_labels = NULL;
    ctx->loop_continue_labels = NULL;
    ctx->loop_label_body_locals = NULL;
    ctx->loop_label_continue_locals = NULL;
    ctx->loop_label_try_depth = NULL;
    ctx->loop_label_loop_body = NULL;
    ctx->loop_label_depth = 0;
    ctx->loop_label_capacity = 0;
    ctx->unboxed_shadow_names = NULL;
    ctx->unboxed_shadow_types = NULL;
    ctx->unboxed_shadow_body_depth = NULL;
    ctx->num_unboxed_shadows = 0;
    ctx->unboxed_shadow_capacity = 0;
    ctx->type_ctx = NULL;  // Set by caller (main.c) if type checking enabled
    ctx->optimize = 1;  // Enable optimization by default
    ctx->stack_check = 1;  // Enable stack checking by default (can be overridden by caller)
    ctx->budget_max_allocs = -1;  // No active @budget annotation
    ctx->range_elim = NULL;
    ctx->function_has_try = 0;
    ctx->overflow_wrap = 0;
    ctx->has_defers = 0;  // Track if any defers exist in current function
    ctx->defer_unwind_active = 0;
    ctx->tail_call_func_name = NULL;  // Tail call optimization tracking
    ctx->tail_call_label = NULL;
    ctx->tail_call_func_expr = NULL;
    ctx->error_count = 0;
    ctx->warning_count = 0;
    ctx->sandbox_flags = 0;  // No sandbox restrictions by default
    ctx->sandbox_root = NULL;  // No sandbox root directory by default
    ctx->target_wasm = 0;
    return ctx;
}

void codegen_free(CodegenContext *ctx) {
    if (ctx) {
        for (int i = 0; i < ctx->string_literals.size; i++)
            free(ctx->string_literals.entries[i].module);
        module_cache_map_free(&ctx->string_literals);
        for (int i = 0; i < ctx->num_locals; i++) {
            if (ctx->local_vars[i]) {
                free(ctx->local_vars[i]);
            }
        }
        free(ctx->local_vars);
        free(ctx->local_needs_cleanup);
        free(ctx->local_is_raw);
        free(ctx->local_annots);
        free(ctx->local_array_elem_types);
        free(ctx->local_param_scalar_types);
        for (int i = 0; i < ctx->num_main_annots; i++) free(ctx->main_annot_names[i]);
        free(ctx->main_annot_names);
        free(ctx->main_annot_types);
        for (int i = 0; i < ctx->num_main_array_elems; i++) free(ctx->main_array_elem_names[i]);
        free(ctx->main_array_elem_names);
        free(ctx->main_array_elem_types);

        // Free closures
        ClosureInfo *c = ctx->closures;
        while (c) {
            ClosureInfo *next = c->next;
            free(c->func_name);
            for (int i = 0; i < c->num_captured; i++) {
                free(c->captured_vars[i]);
            }
            free(c->captured_vars);
            free(c->shared_env_indices);
            free(c->captured_is_local);
            free(c);
            c = next;
        }

        // Free scopes
        while (ctx->current_scope) {
            codegen_pop_scope(ctx);
        }

        // Free defers
        codegen_defer_clear(ctx);

        // Free main file variables tracking
        if (ctx->main_vars) {
            for (int i = 0; i < ctx->num_main_vars; i++) {
                free(ctx->main_vars[i]);
            }
            free(ctx->main_vars);
        }

        // Free main file functions tracking
        if (ctx->main_funcs) {
            for (int i = 0; i < ctx->num_main_funcs; i++) {
                free(ctx->main_funcs[i]);
            }
            free(ctx->main_funcs);
        }
        if (ctx->main_func_params) {
            free(ctx->main_func_params);
        }
        if (ctx->main_func_has_rest) {
            free(ctx->main_func_has_rest);
        }
        if (ctx->main_func_param_is_ref) {
            for (int i = 0; i < ctx->num_main_funcs; i++) {
                if (ctx->main_func_param_is_ref[i]) {
                    free(ctx->main_func_param_is_ref[i]);
                }
            }
            free(ctx->main_func_param_is_ref);
        }
        if (ctx->main_func_ast) {
            free(ctx->main_func_ast);  // Don't free the AST nodes themselves - owned by parser
        }
        if (ctx->main_func_inlinable) {
            free(ctx->main_func_inlinable);
        }
        if (ctx->main_func_overflow_wrap) {
            free(ctx->main_func_overflow_wrap);
        }

        // Free extern fn tracking
        if (ctx->extern_fns) {
            for (int i = 0; i < ctx->num_extern_fns; i++) {
                free(ctx->extern_fns[i]);
            }
            free(ctx->extern_fns);
        }

        // Free main file imports tracking
        if (ctx->main_imports) {
            for (int i = 0; i < ctx->num_main_imports; i++) {
                free(ctx->main_imports[i].local_name);
                free(ctx->main_imports[i].original_name);
                free(ctx->main_imports[i].module_prefix);
            }
            free(ctx->main_imports);
        }

        // Free any shared closure environment metadata left by an interrupted
        // function-generation path. Normal function generation clears this when
        // restoring state, but codegen_free must also own the final cleanup.
        shared_env_clear(ctx);

        // Free tail-call label tracking if codegen is torn down mid-function.
        free(ctx->tail_call_label);

        // Free shadow variables tracking
        if (ctx->shadow_vars) {
            for (int i = 0; i < ctx->num_shadow_vars; i++) {
                free(ctx->shadow_vars[i]);
            }
            free(ctx->shadow_vars);
        }

        // Free const variables tracking
        if (ctx->const_vars) {
            for (int i = 0; i < ctx->num_const_vars; i++) {
                free(ctx->const_vars[i]);
            }
            free(ctx->const_vars);
        }

        // Free consumed temp tracking
        if (ctx->consumed_temps) {
            for (int i = 0; i < ctx->num_consumed_temps; i++) {
                free(ctx->consumed_temps[i]);
            }
            free(ctx->consumed_temps);
        }

        // Free try-finally tracking arrays
        if (ctx->finally_labels) {
            for (int i = 0; i < ctx->try_finally_depth; i++) {
                free(ctx->finally_labels[i]);
                free(ctx->return_value_vars[i]);
                free(ctx->has_return_vars[i]);
                codegen_try_finally_free_pending(ctx->tf_pending[i], ctx->tf_num_pending[i]);
            }
            free(ctx->finally_labels);
            free(ctx->return_value_vars);
            free(ctx->has_return_vars);
        }
        free(ctx->tf_try_depth);
        free(ctx->tf_loop_body);
        free(ctx->tf_switch_depth);
        free(ctx->tf_num_locals);
        free(ctx->tf_pending);
        free(ctx->tf_num_pending);
        free(ctx->tf_pending_cap);

        // Free switch end labels stack
        if (ctx->switch_end_labels) {
            for (int i = 0; i < ctx->switch_depth; i++) {
                free(ctx->switch_end_labels[i]);
            }
            free(ctx->switch_end_labels);
        }
        free(ctx->switch_loop_depths);

        // Free for-continue labels stack
        if (ctx->for_continue_labels) {
            for (int i = 0; i < ctx->for_continue_depth; i++) {
                free(ctx->for_continue_labels[i]);
            }
            free(ctx->for_continue_labels);
        }

        // Free loop body locals stack
        free(ctx->loop_body_locals);
        free(ctx->loop_body_try_depth);

        // Free loop label tracking stacks. Active entries may remain if codegen
        // aborts before the matching pop; entries below loop_label_depth still
        // own their strdup'd strings. Popped entries have already been freed.
        if (ctx->loop_labels) {
            for (int i = 0; i < ctx->loop_label_depth; i++) {
                free(ctx->loop_labels[i]);
                free(ctx->loop_break_labels[i]);
                free(ctx->loop_continue_labels[i]);
            }
            free(ctx->loop_labels);
            free(ctx->loop_break_labels);
            free(ctx->loop_continue_labels);
        }
        free(ctx->loop_label_body_locals);
        free(ctx->loop_label_continue_locals);
        free(ctx->loop_label_try_depth);
        free(ctx->loop_label_loop_body);

        // Free unboxed shadow tracking
        for (int i = 0; i < ctx->num_unboxed_shadows; i++) {
            free(ctx->unboxed_shadow_names[i]);
        }
        free(ctx->unboxed_shadow_names);
        free(ctx->unboxed_shadow_types);
        free(ctx->unboxed_shadow_body_depth);

        // Note: type_ctx is NOT freed here - it's owned by the caller (main.c)

        free(ctx);
    }
}

// ========== OUTPUT HELPERS ==========

void codegen_indent(CodegenContext *ctx) {
    for (int i = 0; i < ctx->indent; i++) {
        fprintf(ctx->output, "    ");
    }
}

void codegen_indent_inc(CodegenContext *ctx) {
    ctx->indent++;
}

void codegen_indent_dec(CodegenContext *ctx) {
    if (ctx->indent > 0) ctx->indent--;
}

void codegen_write(CodegenContext *ctx, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vfprintf(ctx->output, fmt, args);
    va_end(args);
}

void codegen_writeln(CodegenContext *ctx, const char *fmt, ...) {
    codegen_indent(ctx);
    va_list args;
    va_start(args, fmt);
    vfprintf(ctx->output, fmt, args);
    va_end(args);
    fprintf(ctx->output, "\n");
}

void codegen_blank_line(CodegenContext *ctx) {
    fprintf(ctx->output, "\n");
}

void codegen_error(CodegenContext *ctx, int line, const char *fmt, ...) {
    ctx->error_count++;
    fprintf(stderr, "error");
    if (line > 0) {
        fprintf(stderr, " (line %d)", line);
    }
    fprintf(stderr, ": ");
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fprintf(stderr, "\n");
}

void codegen_warning(CodegenContext *ctx, int line, const char *fmt, ...) {
    ctx->warning_count++;
    fprintf(stderr, "warning");
    if (line > 0) {
        fprintf(stderr, " (line %d)", line);
    }
    fprintf(stderr, ": ");
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fprintf(stderr, "\n");
}

char* codegen_temp(CodegenContext *ctx) {
    char *name = malloc(32);
    if (!name) {
        codegen_error(ctx, 0, "Memory allocation failed for temp variable name");
        return strdup("_tmp_error");
    }
    snprintf(name, 32, "_tmp%d", ctx->temp_counter++);
    return name;
}

char* codegen_label(CodegenContext *ctx) {
    char *name = malloc(32);
    if (!name) {
        codegen_error(ctx, 0, "Memory allocation failed for label name");
        return strdup("_L_error");
    }
    snprintf(name, 32, "_L%d", ctx->label_counter++);
    return name;
}

char* codegen_anon_func(CodegenContext *ctx) {
    char *name = malloc(32);
    if (!name) {
        codegen_error(ctx, 0, "Memory allocation failed for anonymous function name");
        return strdup("hml_fn_anon_error");
    }
    snprintf(name, 32, "hml_fn_anon_%d", ctx->func_counter++);
    return name;
}

void codegen_add_local(CodegenContext *ctx, const char *name) {
    if (ctx->num_locals >= ctx->local_capacity) {
        int new_cap = safe_double_capacity(ctx->local_capacity, 16);
        if (new_cap < 0) {
            fprintf(stderr, "error: Local variable capacity overflow\n");
            exit(1);
        }
        char **new_vars = realloc(ctx->local_vars, (size_t)new_cap * sizeof(char*));
        int *new_cleanup = realloc(ctx->local_needs_cleanup, (size_t)new_cap * sizeof(int));
        const char **new_annots = realloc(ctx->local_annots, (size_t)new_cap * sizeof(const char*));
        int *new_arr_elems = realloc(ctx->local_array_elem_types, (size_t)new_cap * sizeof(int));
        int *new_param_scalars = realloc(ctx->local_param_scalar_types, (size_t)new_cap * sizeof(int));
        int *new_raw = realloc(ctx->local_is_raw, (size_t)new_cap * sizeof(int));
        if (!new_vars || !new_cleanup || !new_annots || !new_arr_elems || !new_param_scalars || !new_raw) {
            fprintf(stderr, "error: Failed to expand local variable storage\n");
            exit(1);
        }
        ctx->local_vars = new_vars;
        ctx->local_needs_cleanup = new_cleanup;
        ctx->local_annots = new_annots;
        ctx->local_array_elem_types = new_arr_elems;
        ctx->local_param_scalar_types = new_param_scalars;
        ctx->local_is_raw = new_raw;
        ctx->local_capacity = new_cap;
    }
    // 1 = boxed HmlValue (needs hml_release), 0 = unboxed primitive (int32_t etc.)
    // Scope management is handled by restoring num_locals at block exit.
    ctx->local_needs_cleanup[ctx->num_locals] = 1;
    ctx->local_annots[ctx->num_locals] = NULL;
    ctx->local_array_elem_types[ctx->num_locals] = CHECKED_UNKNOWN;
    ctx->local_param_scalar_types[ctx->num_locals] = CHECKED_UNKNOWN;
    ctx->local_is_raw[ctx->num_locals] = 0;
    ctx->local_vars[ctx->num_locals++] = strdup(name);
}

// Register a raw C temp name (e.g. "_tmp7") as a cleanup-tracked local so
// return/break/continue cleanup releases it. Emitted verbatim - the sanitizer
// would otherwise mangle the leading "_tmp" prefix (reserved for temps).
void codegen_add_local_raw(CodegenContext *ctx, const char *c_name) {
    codegen_add_local(ctx, c_name);
    ctx->local_is_raw[ctx->num_locals - 1] = 1;
}

// Environment references follow the same return/break/continue paths as locals.
enum { CLEANUP_CLOSURE_ENV = 2 };

static void track_env_cleanup(CodegenContext *ctx) {
    codegen_add_local_raw(ctx, ctx->shared_env_name);
    ctx->local_needs_cleanup[ctx->num_locals - 1] = CLEANUP_CLOSURE_ENV;
}

int codegen_is_local(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_locals; i++) {
        if (ctx->local_vars[i] && strcmp(ctx->local_vars[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

// Remove a local variable from scope (used for catch params and switch temps
// that go out of scope, and inlined function params).
// Search from the end so that the most recently added duplicate is removed
// first, preserving earlier entries (e.g., function parameters) when inlined
// functions add and then remove parameters with the same name.
//
// Removal punches a NULL hole in place instead of shifting and decrementing
// num_locals. The old shift-and-decrement was unsafe: contexts that reset
// num_locals to 0 (module function/closure bodies) and later have it restored
// by funcgen_restore_state would "resurrect" the array region above the
// shrunk count - including the slot the shift had NULLed - leaving a NULL
// entry inside the live range that crashed codegen_is_local's strcmp.
// All iterators over local_vars skip NULL entries.
void codegen_remove_local(CodegenContext *ctx, const char *name) {
    for (int i = ctx->num_locals - 1; i >= 0; i--) {
        if (ctx->local_vars[i] && strcmp(ctx->local_vars[i], name) == 0) {
            free(ctx->local_vars[i]);
            ctx->local_vars[i] = NULL;
            ctx->local_needs_cleanup[i] = 0;
            ctx->local_annots[i] = NULL;
            ctx->local_array_elem_types[i] = CHECKED_UNKNOWN;
            ctx->local_param_scalar_types[i] = CHECKED_UNKNOWN;
            ctx->local_is_raw[i] = 0;
            return;
        }
    }
}

// Record/query the declared primitive annotation of a local (HML_VAL_* enum
// name, or NULL for untyped bindings). Entries live in the same stack as
// local_vars, so block-exit truncation of num_locals restores shadowing
// correctly. Used to enforce type annotations on reassignment.
void codegen_set_local_annot(CodegenContext *ctx, const char *name, const char *hml_type) {
    for (int i = ctx->num_locals - 1; i >= 0; i--) {
        if (ctx->local_vars[i] && strcmp(ctx->local_vars[i], name) == 0) {
            ctx->local_annots[i] = hml_type;
            return;
        }
    }
}

// Main-level (top-of-program) annotated variables live in their own
// registry: they are generated by codegen_program, not codegen_add_local.
// Top-level names are unique, so a flat list is sufficient.
void codegen_set_main_annot(CodegenContext *ctx, const char *name, const char *hml_type) {
    for (int i = 0; i < ctx->num_main_annots; i++) {
        if (strcmp(ctx->main_annot_names[i], name) == 0) {
            ctx->main_annot_types[i] = hml_type;
            return;
        }
    }
    if (ctx->num_main_annots >= ctx->main_annot_capacity) {
        int new_cap = ctx->main_annot_capacity ? ctx->main_annot_capacity * 2 : 16;
        char **new_names = realloc(ctx->main_annot_names, (size_t)new_cap * sizeof(char*));
        const char **new_types = realloc(ctx->main_annot_types, (size_t)new_cap * sizeof(const char*));
        if (!new_names || !new_types) return;  // fail open: annotation just not enforced
        ctx->main_annot_names = new_names;
        ctx->main_annot_types = new_types;
        ctx->main_annot_capacity = new_cap;
    }
    ctx->main_annot_names[ctx->num_main_annots] = strdup(name);
    ctx->main_annot_types[ctx->num_main_annots] = hml_type;
    ctx->num_main_annots++;
}

const char *codegen_get_main_annot(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_main_annots; i++) {
        if (strcmp(ctx->main_annot_names[i], name) == 0) {
            return ctx->main_annot_types[i];
        }
    }
    return NULL;
}

// Map a primitive type annotation to its HML_VAL_* enum name (NULL for
// non-primitive annotations, which get static checks only).
const char *codegen_annot_primitive_name(Type *annotation) {
    if (!annotation) return NULL;
    switch (annotation->kind) {
        case TYPE_I8:  return "HML_VAL_I8";
        case TYPE_I16: return "HML_VAL_I16";
        case TYPE_I32: return "HML_VAL_I32";
        case TYPE_I64: return "HML_VAL_I64";
        case TYPE_U8:  return "HML_VAL_U8";
        case TYPE_U16: return "HML_VAL_U16";
        case TYPE_U32: return "HML_VAL_U32";
        case TYPE_U64: return "HML_VAL_U64";
        case TYPE_F32: return "HML_VAL_F32";
        case TYPE_F64: return "HML_VAL_F64";
        case TYPE_BOOL: return "HML_VAL_BOOL";
        case TYPE_STRING: return "HML_VAL_STRING";
        case TYPE_RUNE: return "HML_VAL_RUNE";
        default: return NULL;
    }
}

const char *codegen_get_local_annot(CodegenContext *ctx, const char *name) {
    for (int i = ctx->num_locals - 1; i >= 0; i--) {
        if (ctx->local_vars[i] && strcmp(ctx->local_vars[i], name) == 0) {
            return ctx->local_annots[i];
        }
    }
    return NULL;
}

int codegen_type_to_unboxed_prim(Type *t) {
    if (!t) return CHECKED_UNKNOWN;
    switch (t->kind) {
        case TYPE_I32: return CHECKED_I32;
        case TYPE_I64: return CHECKED_I64;
        case TYPE_F32: return CHECKED_F32;
        case TYPE_F64: return CHECKED_F64;
        default:       return CHECKED_UNKNOWN;
    }
}

void codegen_set_local_array_elem_type(CodegenContext *ctx, const char *name, int elem_type) {
    for (int i = ctx->num_locals - 1; i >= 0; i--) {
        if (ctx->local_vars[i] && strcmp(ctx->local_vars[i], name) == 0) {
            ctx->local_array_elem_types[i] = elem_type;
            return;
        }
    }
}

int codegen_get_local_array_elem_type(CodegenContext *ctx, const char *name) {
    for (int i = ctx->num_locals - 1; i >= 0; i--) {
        if (ctx->local_vars[i] && strcmp(ctx->local_vars[i], name) == 0) {
            return ctx->local_array_elem_types[i];
        }
    }
    return CHECKED_UNKNOWN;
}

void codegen_set_local_param_scalar_type(CodegenContext *ctx, const char *name, int scalar_type) {
    for (int i = ctx->num_locals - 1; i >= 0; i--) {
        if (ctx->local_vars[i] && strcmp(ctx->local_vars[i], name) == 0) {
            ctx->local_param_scalar_types[i] = scalar_type;
            return;
        }
    }
}

int codegen_get_local_param_scalar_type(CodegenContext *ctx, const char *name) {
    for (int i = ctx->num_locals - 1; i >= 0; i--) {
        if (ctx->local_vars[i] && strcmp(ctx->local_vars[i], name) == 0) {
            return ctx->local_param_scalar_types[i];
        }
    }
    return CHECKED_UNKNOWN;
}

void codegen_set_main_array_elem_type(CodegenContext *ctx, const char *name, int elem_type) {
    for (int i = 0; i < ctx->num_main_array_elems; i++) {
        if (strcmp(ctx->main_array_elem_names[i], name) == 0) {
            ctx->main_array_elem_types[i] = elem_type;
            return;
        }
    }
    if (ctx->num_main_array_elems >= ctx->main_array_elem_capacity) {
        int new_cap = ctx->main_array_elem_capacity ? ctx->main_array_elem_capacity * 2 : 16;
        char **new_names = realloc(ctx->main_array_elem_names, (size_t)new_cap * sizeof(char*));
        int *new_types = realloc(ctx->main_array_elem_types, (size_t)new_cap * sizeof(int));
        if (!new_names || !new_types) return;
        ctx->main_array_elem_names = new_names;
        ctx->main_array_elem_types = new_types;
        ctx->main_array_elem_capacity = new_cap;
    }
    ctx->main_array_elem_names[ctx->num_main_array_elems] = strdup(name);
    ctx->main_array_elem_types[ctx->num_main_array_elems] = elem_type;
    ctx->num_main_array_elems++;
}

int codegen_get_main_array_elem_type(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_main_array_elems; i++) {
        if (strcmp(ctx->main_array_elem_names[i], name) == 0) {
            return ctx->main_array_elem_types[i];
        }
    }
    return CHECKED_UNKNOWN;
}

const RangeElimArray *codegen_find_range_elim_array(CodegenContext *ctx, Expr *obj_expr, Expr *idx_expr, const char **out_c_counter) {
    if (!ctx || !ctx->range_elim || !obj_expr || !idx_expr) return NULL;
    if (obj_expr->type != EXPR_IDENT || idx_expr->type != EXPR_IDENT) return NULL;
    const char *arr_name = obj_expr->as.ident.name;
    const char *idx_name = idx_expr->as.ident.name;
    for (RangeElimScope *s = ctx->range_elim; s; s = s->parent) {
        if (strcmp(idx_name, s->counter_name) == 0) {
            for (int k = 0; k < s->num_arrays; k++) {
                if (strcmp(arr_name, s->arrays[k].arr_name) == 0) {
                    if (out_c_counter) *out_c_counter = s->c_counter_var;
                    return &s->arrays[k];
                }
            }
            // Counter name matched this scope; don't match an outer scope with same counter name
            return NULL;
        }
    }
    return NULL;
}

const RangeElimScalar *codegen_find_range_elim_scalar(CodegenContext *ctx, const char *name) {
    if (!ctx || !ctx->range_elim || !name) return NULL;
    for (RangeElimScope *s = ctx->range_elim; s; s = s->parent) {
        for (int k = 0; k < s->num_scalars; k++) {
            if (strcmp(name, s->scalars[k].var_name) == 0) {
                return &s->scalars[k];
            }
        }
    }
    return NULL;
}

const char *codegen_find_range_elim_counter(CodegenContext *ctx, const char *name) {
    if (!ctx || !ctx->range_elim || !name) return NULL;
    for (RangeElimScope *s = ctx->range_elim; s; s = s->parent) {
        if (strcmp(name, s->counter_name) == 0) {
            return s->c_counter_var;
        }
    }
    return NULL;
}

// Mark a local variable as not needing cleanup (e.g., unboxed to C primitive)
void codegen_mark_local_no_cleanup(CodegenContext *ctx, const char *name) {
    for (int i = ctx->num_locals - 1; i >= 0; i--) {
        if (ctx->local_vars[i] && strcmp(ctx->local_vars[i], name) == 0) {
            ctx->local_needs_cleanup[i] = 0;
            return;
        }
    }
}

static void emit_local_release(CodegenContext *ctx, int i) {
    if (!ctx->local_needs_cleanup[i] || !ctx->local_vars[i]) return;
    if (ctx->local_needs_cleanup[i] == CLEANUP_CLOSURE_ENV) {
        codegen_writeln(ctx, "hml_closure_env_release(%s);", ctx->local_vars[i]);
        return;
    }
    char *safe = ctx->local_is_raw[i] ? strdup(ctx->local_vars[i])
                                      : codegen_sanitize_ident(ctx->local_vars[i]);
    codegen_writeln(ctx, "hml_release(&%s);", safe);
    free(safe);
}

// Emit releases for body-local variables and closure environments.
void codegen_emit_local_cleanup(CodegenContext *ctx, const char *skip_var) {
    for (int i = ctx->locals_body_start; i < ctx->num_locals; i++) {
        if (skip_var && ctx->local_vars[i] && strcmp(ctx->local_vars[i], skip_var) == 0) continue;
        emit_local_release(ctx, i);
    }
}

// Shadow variable tracking (locals that shadow main vars, like catch params)
void codegen_add_shadow(CodegenContext *ctx, const char *name) {
    if (ctx->num_shadow_vars >= ctx->shadow_vars_capacity) {
        int new_cap = (ctx->shadow_vars_capacity == 0) ? 8 : ctx->shadow_vars_capacity * 2;
        char **new_vars = realloc(ctx->shadow_vars, new_cap * sizeof(char*));
        if (!new_vars) {
            fprintf(stderr, "error: Failed to expand shadow variable storage\n");
            exit(1);
        }
        ctx->shadow_vars = new_vars;
        ctx->shadow_vars_capacity = new_cap;
    }
    ctx->shadow_vars[ctx->num_shadow_vars++] = strdup(name);
}

int codegen_is_shadow(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_shadow_vars; i++) {
        if (strcmp(ctx->shadow_vars[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

void codegen_remove_shadow(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_shadow_vars; i++) {
        if (strcmp(ctx->shadow_vars[i], name) == 0) {
            free(ctx->shadow_vars[i]);
            for (int j = i; j < ctx->num_shadow_vars - 1; j++) {
                ctx->shadow_vars[j] = ctx->shadow_vars[j + 1];
            }
            ctx->num_shadow_vars--;
            return;
        }
    }
}

// Const variable tracking (for preventing reassignment)
void codegen_add_const(CodegenContext *ctx, const char *name) {
    if (ctx->num_const_vars >= ctx->const_vars_capacity) {
        int new_cap = (ctx->const_vars_capacity == 0) ? 8 : ctx->const_vars_capacity * 2;
        char **new_vars = realloc(ctx->const_vars, new_cap * sizeof(char*));
        if (!new_vars) {
            fprintf(stderr, "error: Failed to expand const variable storage\n");
            exit(1);
        }
        ctx->const_vars = new_vars;
        ctx->const_vars_capacity = new_cap;
    }
    ctx->const_vars[ctx->num_const_vars++] = strdup(name);
}

int codegen_is_const(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_const_vars; i++) {
        if (strcmp(ctx->const_vars[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

// Consumed temp tracking (avoid double-release when values are moved)
void codegen_mark_temp_consumed(CodegenContext *ctx, const char *name) {
    if (!name) {
        return;
    }
    for (int i = 0; i < ctx->num_consumed_temps; i++) {
        if (strcmp(ctx->consumed_temps[i], name) == 0) {
            return;
        }
    }
    if (ctx->num_consumed_temps >= ctx->consumed_temps_capacity) {
        int new_cap = safe_double_capacity(ctx->consumed_temps_capacity, 8);
        if (new_cap < 0) {
            fprintf(stderr, "error: Consumed temp capacity overflow\n");
            exit(1);
        }
        char **new_temps = realloc(ctx->consumed_temps, (size_t)new_cap * sizeof(char*));
        if (!new_temps) {
            fprintf(stderr, "error: Failed to expand consumed temp storage\n");
            exit(1);
        }
        ctx->consumed_temps = new_temps;
        ctx->consumed_temps_capacity = new_cap;
    }
    ctx->consumed_temps[ctx->num_consumed_temps++] = strdup(name);
}

int codegen_is_temp_consumed(CodegenContext *ctx, const char *name) {
    if (!name) {
        return 0;
    }
    for (int i = 0; i < ctx->num_consumed_temps; i++) {
        if (strcmp(ctx->consumed_temps[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

int codegen_consumed_checkpoint(CodegenContext *ctx) {
    return ctx->num_consumed_temps;
}

void codegen_restore_consumed(CodegenContext *ctx, int checkpoint) {
    if (checkpoint < 0 || checkpoint > ctx->num_consumed_temps) {
        return;
    }
    for (int i = checkpoint; i < ctx->num_consumed_temps; i++) {
        free(ctx->consumed_temps[i]);
    }
    ctx->num_consumed_temps = checkpoint;
}

// Try-finally context tracking (for return/break/continue to jump to finally first)
void codegen_push_try_finally(CodegenContext *ctx, const char *finally_label,
                              const char *return_value_var, const char *has_return_var) {
    if (ctx->try_finally_depth >= ctx->try_finally_capacity) {
        int new_cap = (ctx->try_finally_capacity == 0) ? 4 : ctx->try_finally_capacity * 2;
        char **new_labels = realloc(ctx->finally_labels, new_cap * sizeof(char*));
        char **new_return_vars = realloc(ctx->return_value_vars, new_cap * sizeof(char*));
        char **new_has_vars = realloc(ctx->has_return_vars, new_cap * sizeof(char*));
        int *new_try_depth = realloc(ctx->tf_try_depth, new_cap * sizeof(int));
        int *new_loop_body = realloc(ctx->tf_loop_body, new_cap * sizeof(int));
        int *new_switch_depth = realloc(ctx->tf_switch_depth, new_cap * sizeof(int));
        int *new_num_locals = realloc(ctx->tf_num_locals, new_cap * sizeof(int));
        TfPendingJump **new_pending = realloc(ctx->tf_pending, new_cap * sizeof(TfPendingJump*));
        int *new_num_pending = realloc(ctx->tf_num_pending, new_cap * sizeof(int));
        int *new_pending_cap = realloc(ctx->tf_pending_cap, new_cap * sizeof(int));
        if (!new_labels || !new_return_vars || !new_has_vars || !new_try_depth ||
            !new_loop_body || !new_switch_depth || !new_num_locals ||
            !new_pending || !new_num_pending || !new_pending_cap) {
            // Update pointers for any successful allocations to avoid losing memory
            if (new_labels) ctx->finally_labels = new_labels;
            if (new_return_vars) ctx->return_value_vars = new_return_vars;
            if (new_has_vars) ctx->has_return_vars = new_has_vars;
            if (new_try_depth) ctx->tf_try_depth = new_try_depth;
            if (new_loop_body) ctx->tf_loop_body = new_loop_body;
            if (new_switch_depth) ctx->tf_switch_depth = new_switch_depth;
            if (new_num_locals) ctx->tf_num_locals = new_num_locals;
            if (new_pending) ctx->tf_pending = new_pending;
            if (new_num_pending) ctx->tf_num_pending = new_num_pending;
            if (new_pending_cap) ctx->tf_pending_cap = new_pending_cap;
            fprintf(stderr, "error: Failed to expand try-finally storage\n");
            exit(1);
        }
        ctx->finally_labels = new_labels;
        ctx->return_value_vars = new_return_vars;
        ctx->has_return_vars = new_has_vars;
        ctx->tf_try_depth = new_try_depth;
        ctx->tf_loop_body = new_loop_body;
        ctx->tf_switch_depth = new_switch_depth;
        ctx->tf_num_locals = new_num_locals;
        ctx->tf_pending = new_pending;
        ctx->tf_num_pending = new_num_pending;
        ctx->tf_pending_cap = new_pending_cap;
        ctx->try_finally_capacity = new_cap;
    }
    char *dup_finally = strdup(finally_label);
    char *dup_return = strdup(return_value_var);
    char *dup_has = strdup(has_return_var);

    if (!dup_finally || !dup_return || !dup_has) {
        free(dup_finally);
        free(dup_return);
        free(dup_has);
        fprintf(stderr, "error: Failed to allocate try-finally strings\n");
        exit(1);
    }

    int d = ctx->try_finally_depth;
    ctx->finally_labels[d] = dup_finally;
    ctx->return_value_vars[d] = dup_return;
    ctx->has_return_vars[d] = dup_has;
    ctx->tf_try_depth[d] = ctx->try_body_depth;
    ctx->tf_loop_body[d] = ctx->loop_body_depth;
    ctx->tf_switch_depth[d] = ctx->switch_depth;
    ctx->tf_num_locals[d] = ctx->num_locals;
    ctx->tf_pending[d] = NULL;
    ctx->tf_num_pending[d] = 0;
    ctx->tf_pending_cap[d] = 0;
    ctx->try_finally_depth++;
}

// Pop the innermost try-finally context. The pending-jump list is NOT freed:
// STMT_TRY reads it (from slot [try_finally_depth] right after the pop) to
// emit the post-finally dispatch, then frees it with
// codegen_try_finally_free_pending().
void codegen_pop_try_finally(CodegenContext *ctx) {
    if (ctx->try_finally_depth > 0) {
        ctx->try_finally_depth--;
        free(ctx->finally_labels[ctx->try_finally_depth]);
        free(ctx->return_value_vars[ctx->try_finally_depth]);
        free(ctx->has_return_vars[ctx->try_finally_depth]);
        ctx->finally_labels[ctx->try_finally_depth] = NULL;
        ctx->return_value_vars[ctx->try_finally_depth] = NULL;
        ctx->has_return_vars[ctx->try_finally_depth] = NULL;
    }
}

void codegen_try_finally_free_pending(TfPendingJump *pending, int num_pending) {
    for (int i = 0; i < num_pending; i++) {
        free(pending[i].label);
    }
    free(pending);
}

// Register (or find) a labeled jump on the innermost try-finally context and
// return its action code (4 + index).
int codegen_try_finally_pending_code(CodegenContext *ctx, int is_continue, const char *label) {
    int d = ctx->try_finally_depth - 1;
    if (d < 0) return -1;
    for (int i = 0; i < ctx->tf_num_pending[d]; i++) {
        if (ctx->tf_pending[d][i].is_continue == is_continue &&
            strcmp(ctx->tf_pending[d][i].label, label) == 0) {
            return 4 + i;
        }
    }
    if (ctx->tf_num_pending[d] >= ctx->tf_pending_cap[d]) {
        int new_cap = ctx->tf_pending_cap[d] ? ctx->tf_pending_cap[d] * 2 : 4;
        TfPendingJump *grown = realloc(ctx->tf_pending[d], new_cap * sizeof(TfPendingJump));
        if (!grown) {
            fprintf(stderr, "error: Failed to expand pending jump storage\n");
            exit(1);
        }
        ctx->tf_pending[d] = grown;
        ctx->tf_pending_cap[d] = new_cap;
    }
    int idx = ctx->tf_num_pending[d]++;
    ctx->tf_pending[d][idx].is_continue = is_continue;
    ctx->tf_pending[d][idx].label = strdup(label);
    return 4 + idx;
}

// Get the current (innermost) try-finally context
const char* codegen_get_finally_label(CodegenContext *ctx) {
    if (ctx->try_finally_depth > 0) {
        return ctx->finally_labels[ctx->try_finally_depth - 1];
    }
    return NULL;
}

const char* codegen_get_return_value_var(CodegenContext *ctx) {
    if (ctx->try_finally_depth > 0) {
        return ctx->return_value_vars[ctx->try_finally_depth - 1];
    }
    return NULL;
}

const char* codegen_get_has_return_var(CodegenContext *ctx) {
    if (ctx->try_finally_depth > 0) {
        return ctx->has_return_vars[ctx->try_finally_depth - 1];
    }
    return NULL;
}

// ========== SWITCH CONTEXT TRACKING ==========

void codegen_push_switch(CodegenContext *ctx, const char *end_label) {
    if (ctx->switch_depth >= ctx->switch_end_capacity) {
        int new_cap = (ctx->switch_end_capacity == 0) ? 4 : ctx->switch_end_capacity * 2;
        char **new_labels = realloc(ctx->switch_end_labels, new_cap * sizeof(char*));
        int *new_depths = realloc(ctx->switch_loop_depths, new_cap * sizeof(int));
        if (!new_labels || !new_depths) {
            if (new_labels) ctx->switch_end_labels = new_labels;
            if (new_depths) ctx->switch_loop_depths = new_depths;
            fprintf(stderr, "error: Failed to expand switch label storage\n");
            exit(1);
        }
        ctx->switch_end_labels = new_labels;
        ctx->switch_loop_depths = new_depths;
        ctx->switch_end_capacity = new_cap;
    }
    ctx->switch_end_labels[ctx->switch_depth] = strdup(end_label);
    ctx->switch_loop_depths[ctx->switch_depth] = ctx->loop_body_depth;
    ctx->switch_depth++;
}

void codegen_pop_switch(CodegenContext *ctx) {
    if (ctx->switch_depth > 0) {
        ctx->switch_depth--;
        free(ctx->switch_end_labels[ctx->switch_depth]);
    }
}

const char* codegen_get_switch_end_label(CodegenContext *ctx) {
    if (ctx->switch_depth > 0) {
        // An unlabeled break targets the switch only when the switch is the
        // innermost breakable construct. If a loop body was entered after
        // this switch was pushed (loop_body_depth grew), the break belongs
        // to that loop, not the switch - the old behavior made a `break`
        // inside `switch { case: while (...) { break; } }` exit the whole
        // switch, silently skipping the rest of the case body.
        if (ctx->loop_body_depth > ctx->switch_loop_depths[ctx->switch_depth - 1]) {
            return NULL;
        }
        return ctx->switch_end_labels[ctx->switch_depth - 1];
    }
    return NULL;
}

// ========== FOR-LOOP CONTINUE TRACKING ==========

void codegen_push_for_continue(CodegenContext *ctx, const char *continue_label) {
    if (ctx->for_continue_depth >= ctx->for_continue_capacity) {
        int new_cap = (ctx->for_continue_capacity == 0) ? 4 : ctx->for_continue_capacity * 2;
        char **new_labels = realloc(ctx->for_continue_labels, new_cap * sizeof(char*));
        if (!new_labels) {
            fprintf(stderr, "error: Failed to expand for-continue storage\n");
            exit(1);
        }
        ctx->for_continue_labels = new_labels;
        ctx->for_continue_capacity = new_cap;
    }
    ctx->for_continue_labels[ctx->for_continue_depth] = strdup(continue_label);
    ctx->for_continue_depth++;
}

void codegen_pop_for_continue(CodegenContext *ctx) {
    if (ctx->for_continue_depth > 0) {
        ctx->for_continue_depth--;
        free(ctx->for_continue_labels[ctx->for_continue_depth]);
    }
}

const char* codegen_get_for_continue_label(CodegenContext *ctx) {
    if (ctx->for_continue_depth > 0) {
        return ctx->for_continue_labels[ctx->for_continue_depth - 1];
    }
    return NULL;
}

// ========== LOOP LABEL TRACKING ==========

void codegen_push_loop_label(CodegenContext *ctx, const char *label, const char *break_label, const char *continue_label) {
    if (ctx->loop_label_depth >= ctx->loop_label_capacity) {
        int new_cap = (ctx->loop_label_capacity == 0) ? 4 : ctx->loop_label_capacity * 2;
        char **new_labels = realloc(ctx->loop_labels, new_cap * sizeof(char*));
        char **new_break = realloc(ctx->loop_break_labels, new_cap * sizeof(char*));
        char **new_continue = realloc(ctx->loop_continue_labels, new_cap * sizeof(char*));
        int *new_body_locals = realloc(ctx->loop_label_body_locals, new_cap * sizeof(int));
        int *new_continue_locals = realloc(ctx->loop_label_continue_locals, new_cap * sizeof(int));
        int *new_try_depth = realloc(ctx->loop_label_try_depth, new_cap * sizeof(int));
        int *new_loop_body = realloc(ctx->loop_label_loop_body, new_cap * sizeof(int));
        if (!new_labels || !new_break || !new_continue || !new_body_locals || !new_continue_locals || !new_try_depth || !new_loop_body) {
            if (new_labels) ctx->loop_labels = new_labels;
            if (new_break) ctx->loop_break_labels = new_break;
            if (new_continue) ctx->loop_continue_labels = new_continue;
            if (new_body_locals) ctx->loop_label_body_locals = new_body_locals;
            if (new_continue_locals) ctx->loop_label_continue_locals = new_continue_locals;
            if (new_try_depth) ctx->loop_label_try_depth = new_try_depth;
            if (new_loop_body) ctx->loop_label_loop_body = new_loop_body;
            fprintf(stderr, "error: Failed to expand loop label storage\n");
            exit(1);
        }
        ctx->loop_labels = new_labels;
        ctx->loop_break_labels = new_break;
        ctx->loop_continue_labels = new_continue;
        ctx->loop_label_body_locals = new_body_locals;
        ctx->loop_label_continue_locals = new_continue_locals;
        ctx->loop_label_try_depth = new_try_depth;
        ctx->loop_label_loop_body = new_loop_body;
        ctx->loop_label_capacity = new_cap;
    }
    ctx->loop_labels[ctx->loop_label_depth] = strdup(label);
    ctx->loop_break_labels[ctx->loop_label_depth] = strdup(break_label);
    ctx->loop_continue_labels[ctx->loop_label_depth] = strdup(continue_label);
    ctx->loop_label_body_locals[ctx->loop_label_depth] = ctx->num_locals;
    ctx->loop_label_continue_locals[ctx->loop_label_depth] = ctx->num_locals;
    ctx->loop_label_try_depth[ctx->loop_label_depth] = ctx->try_body_depth;
    ctx->loop_label_loop_body[ctx->loop_label_depth] = ctx->loop_body_depth;
    ctx->loop_label_depth++;
}

void codegen_loop_label_set_continue_base(CodegenContext *ctx) {
    if (ctx->loop_label_depth > 0) {
        ctx->loop_label_continue_locals[ctx->loop_label_depth - 1] = ctx->num_locals;
    }
}

// Check whether a function expression's body references `name` as a free
// variable (i.e. not shadowed by a parameter or local of that function).
static int func_body_references_var(Expr *func, const char *name) {
    if (!func || func->type != EXPR_FUNCTION || !func->as.function.body) return 0;
    Scope *scope = scope_new(NULL);
    for (int i = 0; i < func->as.function.num_params; i++) {
        scope_add_var(scope, func->as.function.param_names[i]);
    }
    if (func->as.function.rest_param) {
        scope_add_var(scope, func->as.function.rest_param);
    }
    FreeVarSet *fv = free_var_set_new();
    find_free_vars_stmt(func->as.function.body, scope, fv);
    int found = 0;
    for (int i = 0; i < fv->num_vars; i++) {
        if (strcmp(fv->vars[i], name) == 0) { found = 1; break; }
    }
    free_var_set_free(fv);
    scope_free(scope);
    return found;
}

// Check whether any function generated (or known) so far can observe `name`
// while a loop runs: a closure that captured it, a closure body that reads
// the _main_ global directly (main-level vars are never in captured_vars -
// closures address the global), or a named top-level function referencing
// it. Used to veto while-loop unboxing of main variables: such functions
// read and write the boxed variable while the loop would be using a native
// shadow, desynchronizing the two.
int codegen_var_captured_by_any_closure(CodegenContext *ctx, const char *name) {
    for (ClosureInfo *c = ctx->closures; c; c = c->next) {
        for (int i = 0; i < c->num_captured; i++) {
            if (c->captured_vars[i] && strcmp(c->captured_vars[i], name) == 0) {
                return 1;
            }
        }
        if (func_body_references_var(c->func_expr, name)) {
            return 1;
        }
    }
    // Named top-level functions are all known up front (pre-pass), covering
    // definitions both before and after the loop.
    for (int i = 0; i < ctx->num_main_funcs; i++) {
        if (func_body_references_var(ctx->main_func_ast[i], name)) {
            return 1;
        }
    }
    return 0;
}

// ========== UNBOXED MAIN-VAR SHADOW TRACKING ==========

void codegen_push_unboxed_shadow(CodegenContext *ctx, const char *name, int checked_type) {
    if (ctx->num_unboxed_shadows >= ctx->unboxed_shadow_capacity) {
        int new_cap = ctx->unboxed_shadow_capacity ? ctx->unboxed_shadow_capacity * 2 : 4;
        char **new_names = realloc(ctx->unboxed_shadow_names, new_cap * sizeof(char*));
        int *new_types = realloc(ctx->unboxed_shadow_types, new_cap * sizeof(int));
        int *new_depths = realloc(ctx->unboxed_shadow_body_depth, new_cap * sizeof(int));
        if (!new_names || !new_types || !new_depths) {
            if (new_names) ctx->unboxed_shadow_names = new_names;
            if (new_types) ctx->unboxed_shadow_types = new_types;
            if (new_depths) ctx->unboxed_shadow_body_depth = new_depths;
            fprintf(stderr, "error: Failed to expand unboxed shadow storage\n");
            exit(1);
        }
        ctx->unboxed_shadow_names = new_names;
        ctx->unboxed_shadow_types = new_types;
        ctx->unboxed_shadow_body_depth = new_depths;
        ctx->unboxed_shadow_capacity = new_cap;
    }
    ctx->unboxed_shadow_names[ctx->num_unboxed_shadows] = strdup(name);
    ctx->unboxed_shadow_types[ctx->num_unboxed_shadows] = checked_type;
    ctx->unboxed_shadow_body_depth[ctx->num_unboxed_shadows] = ctx->loop_body_depth;
    ctx->num_unboxed_shadows++;
}

void codegen_pop_unboxed_shadows(CodegenContext *ctx, int count) {
    for (int i = 0; i < count && ctx->num_unboxed_shadows > 0; i++) {
        ctx->num_unboxed_shadows--;
        free(ctx->unboxed_shadow_names[ctx->num_unboxed_shadows]);
    }
}

void codegen_emit_labeled_jump_shadow_writeback(CodegenContext *ctx, const char *label) {
    // Find the target label's loop_body_depth
    int target_depth = -1;
    for (int i = ctx->loop_label_depth - 1; i >= 0; i--) {
        if (strcmp(ctx->loop_labels[i], label) == 0) {
            target_depth = ctx->loop_label_loop_body[i];
            break;
        }
    }
    if (target_depth < 0) return;  // Unknown label - error reported by caller

    // Write back every shadow whose while loop lives at or inside the target
    // loop's body depth: the goto exits those shadows' regions (or, for the
    // target loop's own shadows, jumps to the break label placed just before
    // the loop's natural write-back - re-running it there is harmless since
    // the shadow variable stays in scope and holds the same value).
    for (int i = 0; i < ctx->num_unboxed_shadows; i++) {
        if (ctx->unboxed_shadow_body_depth[i] < target_depth) continue;
        const char *box_func = checked_type_to_box_func(ctx->unboxed_shadow_types[i]);
        if (!box_func) continue;
        char *safe_name = codegen_sanitize_ident(ctx->unboxed_shadow_names[i]);
        codegen_writeln(ctx, "hml_release(&_main_%s);", ctx->unboxed_shadow_names[i]);
        codegen_writeln(ctx, "_main_%s = %s(%s);",
                        ctx->unboxed_shadow_names[i], box_func, safe_name);
        free(safe_name);
    }
}

void codegen_pop_loop_label(CodegenContext *ctx) {
    if (ctx->loop_label_depth > 0) {
        ctx->loop_label_depth--;
        free(ctx->loop_labels[ctx->loop_label_depth]);
        free(ctx->loop_break_labels[ctx->loop_label_depth]);
        free(ctx->loop_continue_labels[ctx->loop_label_depth]);
    }
}

const char* codegen_get_labeled_break(CodegenContext *ctx, const char *label) {
    for (int i = ctx->loop_label_depth - 1; i >= 0; i--) {
        if (strcmp(ctx->loop_labels[i], label) == 0) {
            return ctx->loop_break_labels[i];
        }
    }
    return NULL;
}

const char* codegen_get_labeled_continue(CodegenContext *ctx, const char *label) {
    for (int i = ctx->loop_label_depth - 1; i >= 0; i--) {
        if (strcmp(ctx->loop_labels[i], label) == 0) {
            return ctx->loop_continue_labels[i];
        }
    }
    return NULL;
}

// ========== LOOP BODY LOCALS TRACKING ==========

void codegen_push_loop_body(CodegenContext *ctx) {
    if (ctx->loop_body_depth >= ctx->loop_body_capacity) {
        int new_cap = (ctx->loop_body_capacity == 0) ? 4 : ctx->loop_body_capacity * 2;
        int *new_stack = realloc(ctx->loop_body_locals, new_cap * sizeof(int));
        int *new_try_stack = realloc(ctx->loop_body_try_depth, new_cap * sizeof(int));
        if (!new_stack || !new_try_stack) {
            if (new_stack) ctx->loop_body_locals = new_stack;
            if (new_try_stack) ctx->loop_body_try_depth = new_try_stack;
            fprintf(stderr, "error: Failed to expand loop body locals storage\n");
            exit(1);
        }
        ctx->loop_body_locals = new_stack;
        ctx->loop_body_try_depth = new_try_stack;
        ctx->loop_body_capacity = new_cap;
    }
    ctx->loop_body_locals[ctx->loop_body_depth] = ctx->num_locals;
    ctx->loop_body_try_depth[ctx->loop_body_depth] = ctx->try_body_depth;
    ctx->loop_body_depth++;
}

void codegen_pop_loop_body(CodegenContext *ctx) {
    if (ctx->loop_body_depth > 0) {
        ctx->loop_body_depth--;
    }
}

// Emit hml_release for locals in the half-open index range [start, end).
void codegen_release_locals_range(CodegenContext *ctx, int start, int end) {
    if (end > ctx->num_locals) end = ctx->num_locals;
    for (int i = start; i < end; i++) {
        emit_local_release(ctx, i);
    }
}

// Emit hml_release for locals from current num_locals down to 'start'
static void codegen_emit_cleanup_range(CodegenContext *ctx, int start) {
    codegen_release_locals_range(ctx, start, ctx->num_locals);
}

void codegen_emit_break_cleanup(CodegenContext *ctx) {
    if (ctx->loop_body_depth <= 0) return;
    int start = ctx->loop_body_locals[ctx->loop_body_depth - 1];
    codegen_emit_cleanup_range(ctx, start);
}

void codegen_emit_labeled_break_cleanup(CodegenContext *ctx, const char *label) {
    for (int i = ctx->loop_label_depth - 1; i >= 0; i--) {
        if (strcmp(ctx->loop_labels[i], label) == 0) {
            codegen_emit_cleanup_range(ctx, ctx->loop_label_body_locals[i]);
            return;
        }
    }
}

void codegen_emit_labeled_continue_cleanup(CodegenContext *ctx, const char *label) {
    for (int i = ctx->loop_label_depth - 1; i >= 0; i--) {
        if (strcmp(ctx->loop_labels[i], label) == 0) {
            codegen_emit_cleanup_range(ctx, ctx->loop_label_continue_locals[i]);
            return;
        }
    }
}

// ========== TRY-BODY EXCEPTION CONTEXT POPS ==========

void codegen_emit_exception_pops(CodegenContext *ctx, int pops) {
    for (int i = 0; i < pops; i++) {
        codegen_writeln(ctx, "hml_exception_pop();");
    }
}

void codegen_emit_return_try_pops(CodegenContext *ctx) {
    codegen_emit_exception_pops(ctx, ctx->try_body_depth);
}

void codegen_emit_break_try_pops(CodegenContext *ctx) {
    if (ctx->loop_body_depth <= 0) return;
    int entry_depth = ctx->loop_body_try_depth[ctx->loop_body_depth - 1];
    int pops = ctx->try_body_depth - entry_depth;
    if (pops > 0) codegen_emit_exception_pops(ctx, pops);
}

void codegen_emit_labeled_break_try_pops(CodegenContext *ctx, const char *label) {
    for (int i = ctx->loop_label_depth - 1; i >= 0; i--) {
        if (strcmp(ctx->loop_labels[i], label) == 0) {
            int pops = ctx->try_body_depth - ctx->loop_label_try_depth[i];
            if (pops > 0) codegen_emit_exception_pops(ctx, pops);
            return;
        }
    }
}

// Forward declaration
int codegen_is_main_var(CodegenContext *ctx, const char *name);

// Main file variable tracking (to add prefix and avoid C name conflicts)
void codegen_add_main_var(CodegenContext *ctx, const char *name) {
    // Check for duplicates first to avoid GCC redefinition errors
    if (codegen_is_main_var(ctx, name)) {
        return;  // Already added, skip
    }
    if (ctx->num_main_vars >= ctx->main_vars_capacity) {
        int new_cap = (ctx->main_vars_capacity == 0) ? 16 : ctx->main_vars_capacity * 2;
        char **new_vars = realloc(ctx->main_vars, new_cap * sizeof(char*));
        if (!new_vars) {
            fprintf(stderr, "error: Failed to expand main variable storage\n");
            exit(1);
        }
        ctx->main_vars = new_vars;
        ctx->main_vars_capacity = new_cap;
    }
    ctx->main_vars[ctx->num_main_vars++] = strdup(name);
}

int codegen_is_main_var(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_main_vars; i++) {
        if (strcmp(ctx->main_vars[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

// Helper to count AST nodes for inlining decision
static int count_stmt_nodes(Stmt *stmt);
static int count_expr_nodes(Expr *expr) {
    if (!expr) return 0;
    int count = 1;  // This node
    switch (expr->type) {
        case EXPR_BINARY:
            count += count_expr_nodes(expr->as.binary.left);
            count += count_expr_nodes(expr->as.binary.right);
            break;
        case EXPR_UNARY:
            count += count_expr_nodes(expr->as.unary.operand);
            break;
        case EXPR_CALL:
            count += count_expr_nodes(expr->as.call.func);
            for (int i = 0; i < expr->as.call.num_args; i++) {
                count += count_expr_nodes(expr->as.call.args[i]);
            }
            break;
        case EXPR_TERNARY:
            count += count_expr_nodes(expr->as.ternary.condition);
            count += count_expr_nodes(expr->as.ternary.true_expr);
            count += count_expr_nodes(expr->as.ternary.false_expr);
            break;
        case EXPR_FUNCTION:
            count += count_stmt_nodes(expr->as.function.body);
            break;
        default:
            break;
    }
    return count;
}

static int count_stmt_nodes(Stmt *stmt) {
    if (!stmt) return 0;
    int count = 1;
    switch (stmt->type) {
        case STMT_EXPR:
            count += count_expr_nodes(stmt->as.expr);
            break;
        case STMT_LET:
        case STMT_CONST:
            count += count_expr_nodes(stmt->as.let.value);
            break;
        case STMT_IF:
            count += count_expr_nodes(stmt->as.if_stmt.condition);
            count += count_stmt_nodes(stmt->as.if_stmt.then_branch);
            count += count_stmt_nodes(stmt->as.if_stmt.else_branch);
            break;
        case STMT_WHILE:
            count += count_expr_nodes(stmt->as.while_stmt.condition);
            count += count_stmt_nodes(stmt->as.while_stmt.body);
            break;
        case STMT_LOOP:
            count += count_stmt_nodes(stmt->as.loop_stmt.body);
            break;
        case STMT_FOR:
            count += count_stmt_nodes(stmt->as.for_loop.initializer);
            count += count_expr_nodes(stmt->as.for_loop.condition);
            count += count_expr_nodes(stmt->as.for_loop.increment);
            count += count_stmt_nodes(stmt->as.for_loop.body);
            break;
        case STMT_RETURN:
            count += count_expr_nodes(stmt->as.return_stmt.value);
            break;
        case STMT_BLOCK:
            for (int i = 0; i < stmt->as.block.count; i++) {
                count += count_stmt_nodes(stmt->as.block.statements[i]);
            }
            break;
        default:
            break;
    }
    return count;
}

// Check if a function is suitable for inlining
// Criteria: simple body (just a return statement), small expression, no recursion
static int is_function_inlinable(Expr *func) {
    if (!func || func->type != EXPR_FUNCTION) return 0;
    // No async functions
    if (func->as.function.is_async) return 0;
    // No rest params (complex to inline)
    if (func->as.function.rest_param) return 0;
    // No ref params (complex to inline)
    if (func->as.function.param_is_ref) {
        for (int i = 0; i < func->as.function.num_params; i++) {
            if (func->as.function.param_is_ref[i]) return 0;
        }
    }

    Stmt *body = func->as.function.body;
    if (!body) return 0;

    // Must be a block with exactly one return statement
    if (body->type != STMT_BLOCK) return 0;
    if (body->as.block.count != 1) return 0;

    Stmt *only_stmt = body->as.block.statements[0];
    if (!only_stmt || only_stmt->type != STMT_RETURN) return 0;

    // Check expression size (max 30 nodes for inlining)
    int node_count = count_expr_nodes(only_stmt->as.return_stmt.value);
    if (node_count > 30) return 0;

    return 1;
}

// Main file function definitions (subset of main_vars that are actual function defs)
void codegen_add_main_func(CodegenContext *ctx, const char *name, int num_params, int has_rest, int *param_is_ref, Expr *func_ast, int overflow_wrap) {
    if (ctx->num_main_funcs >= ctx->main_funcs_capacity) {
        int new_cap = (ctx->main_funcs_capacity == 0) ? 16 : ctx->main_funcs_capacity * 2;
        char **new_funcs = realloc(ctx->main_funcs, new_cap * sizeof(char*));
        int *new_params = realloc(ctx->main_func_params, new_cap * sizeof(int));
        int *new_has_rest = realloc(ctx->main_func_has_rest, new_cap * sizeof(int));
        int **new_param_is_ref = realloc(ctx->main_func_param_is_ref, new_cap * sizeof(int*));
        Expr **new_ast = realloc(ctx->main_func_ast, new_cap * sizeof(Expr*));
        int *new_inlinable = realloc(ctx->main_func_inlinable, new_cap * sizeof(int));
        int *new_overflow_wrap = realloc(ctx->main_func_overflow_wrap, new_cap * sizeof(int));
        if (!new_funcs || !new_params || !new_has_rest || !new_param_is_ref || !new_ast || !new_inlinable || !new_overflow_wrap) {
            // Update any successful allocations to avoid losing pointers
            if (new_funcs) ctx->main_funcs = new_funcs;
            if (new_params) ctx->main_func_params = new_params;
            if (new_has_rest) ctx->main_func_has_rest = new_has_rest;
            if (new_param_is_ref) ctx->main_func_param_is_ref = new_param_is_ref;
            if (new_ast) ctx->main_func_ast = new_ast;
            if (new_inlinable) ctx->main_func_inlinable = new_inlinable;
            if (new_overflow_wrap) ctx->main_func_overflow_wrap = new_overflow_wrap;
            fprintf(stderr, "error: Failed to expand main function storage\n");
            exit(1);
        }
        ctx->main_funcs = new_funcs;
        ctx->main_func_params = new_params;
        ctx->main_func_has_rest = new_has_rest;
        ctx->main_func_param_is_ref = new_param_is_ref;
        ctx->main_func_ast = new_ast;
        ctx->main_func_inlinable = new_inlinable;
        ctx->main_func_overflow_wrap = new_overflow_wrap;
        ctx->main_funcs_capacity = new_cap;
    }
    ctx->main_funcs[ctx->num_main_funcs] = strdup(name);
    ctx->main_func_params[ctx->num_main_funcs] = num_params;
    ctx->main_func_has_rest[ctx->num_main_funcs] = has_rest;
    // Copy param_is_ref array
    if (param_is_ref && num_params > 0) {
        ctx->main_func_param_is_ref[ctx->num_main_funcs] = malloc(num_params * sizeof(int));
        if (ctx->main_func_param_is_ref[ctx->num_main_funcs]) {
            for (int i = 0; i < num_params; i++) {
                ctx->main_func_param_is_ref[ctx->num_main_funcs][i] = param_is_ref[i];
            }
        }
    } else {
        ctx->main_func_param_is_ref[ctx->num_main_funcs] = NULL;
    }
    // Store AST and compute inlinability
    ctx->main_func_ast[ctx->num_main_funcs] = func_ast;
    ctx->main_func_inlinable[ctx->num_main_funcs] = is_function_inlinable(func_ast);
    ctx->main_func_overflow_wrap[ctx->num_main_funcs] = overflow_wrap;
    ctx->num_main_funcs++;
}

int codegen_get_main_func_overflow_wrap(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_main_funcs; i++) {
        if (strcmp(ctx->main_funcs[i], name) == 0) {
            return ctx->main_func_overflow_wrap[i];
        }
    }
    return 0;
}

int codegen_is_main_func(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_main_funcs; i++) {
        if (strcmp(ctx->main_funcs[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

// Format an f64 constant as a valid C expression. %.17g alone produces
// "inf"/"nan" (not valid C) for non-finite values, and "-0" (an int constant
// that loses the sign when converted to double) for negative zero.
void codegen_format_f64(char *buf, size_t size, double value) {
    if (isnan(value)) {
        snprintf(buf, size, signbit(value) ? "(-NAN)" : "NAN");
    } else if (isinf(value)) {
        snprintf(buf, size, signbit(value) ? "(-INFINITY)" : "INFINITY");
    } else if (value == 0.0 && signbit(value)) {
        snprintf(buf, size, "-0.0");
    } else {
        snprintf(buf, size, "%.17g", value);
    }
}

// Format an int64 value as a valid C integer-constant token. Uses the `LL`
// suffix (not `L`, which is only 32-bit on LLP64/Windows) and emits INT64_MIN
// as the macro, since `-9223372036854775808LL` is parsed as negation of a value
// one past LLONG_MAX and is ill-formed.
void codegen_format_i64(char *buf, size_t size, int64_t value) {
    if (value == INT64_MIN) {
        snprintf(buf, size, "INT64_MIN");
    } else {
        snprintf(buf, size, "%" PRId64 "LL", value);
    }
}

void codegen_add_extern_fn(CodegenContext *ctx, const char *name) {
    if (codegen_is_extern_fn(ctx, name)) {
        return;
    }
    if (ctx->num_extern_fns >= ctx->extern_fns_capacity) {
        int new_cap = (ctx->extern_fns_capacity == 0) ? 16 : ctx->extern_fns_capacity * 2;
        char **new_fns = realloc(ctx->extern_fns, new_cap * sizeof(char*));
        if (!new_fns) {
            fprintf(stderr, "error: Failed to expand extern function storage\n");
            exit(1);
        }
        ctx->extern_fns = new_fns;
        ctx->extern_fns_capacity = new_cap;
    }
    ctx->extern_fns[ctx->num_extern_fns++] = strdup(name);
}

int codegen_is_extern_fn(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_extern_fns; i++) {
        if (strcmp(ctx->extern_fns[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

int codegen_get_main_func_params(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_main_funcs; i++) {
        if (strcmp(ctx->main_funcs[i], name) == 0) {
            return ctx->main_func_params[i];
        }
    }
    return -1;  // Not found
}

int codegen_get_main_func_has_rest(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_main_funcs; i++) {
        if (strcmp(ctx->main_funcs[i], name) == 0) {
            return ctx->main_func_has_rest[i];
        }
    }
    return 0;  // Not found, assume no rest param
}

int* codegen_get_main_func_param_is_ref(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_main_funcs; i++) {
        if (strcmp(ctx->main_funcs[i], name) == 0) {
            return ctx->main_func_param_is_ref[i];
        }
    }
    return NULL;  // Not found
}

Expr* codegen_get_main_func_ast(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_main_funcs; i++) {
        if (strcmp(ctx->main_funcs[i], name) == 0) {
            return ctx->main_func_ast[i];
        }
    }
    return NULL;  // Not found
}

int codegen_is_main_func_inlinable(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_main_funcs; i++) {
        if (strcmp(ctx->main_funcs[i], name) == 0) {
            return ctx->main_func_inlinable[i];
        }
    }
    return 0;  // Not found, not inlinable
}

// Main file import tracking (for function call resolution)
void codegen_add_main_import(CodegenContext *ctx, const char *local_name, const char *original_name, const char *module_prefix, int is_function, int num_params, int is_extern, int has_rest) {
    if (ctx->num_main_imports >= ctx->main_imports_capacity) {
        int new_cap = (ctx->main_imports_capacity == 0) ? 16 : ctx->main_imports_capacity * 2;
        ImportBinding *new_imports = realloc(ctx->main_imports, new_cap * sizeof(ImportBinding));
        if (!new_imports) {
            fprintf(stderr, "error: Failed to expand main import storage\n");
            exit(1);
        }
        ctx->main_imports = new_imports;
        ctx->main_imports_capacity = new_cap;
    }
    ImportBinding *binding = &ctx->main_imports[ctx->num_main_imports++];
    binding->local_name = strdup(local_name);
    binding->original_name = strdup(original_name);
    binding->module_prefix = strdup(module_prefix);
    binding->is_function = is_function;
    binding->num_params = num_params;
    binding->is_extern = is_extern;
    binding->has_rest = has_rest;
}

ImportBinding* codegen_find_main_import(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_main_imports; i++) {
        if (strcmp(ctx->main_imports[i].local_name, name) == 0) {
            return &ctx->main_imports[i];
        }
    }
    return NULL;
}

// ========== C KEYWORD HANDLING ==========

// List of C reserved keywords that need to be escaped if used as identifiers
static const char *c_keywords[] = {
    // C89/90 keywords
    "auto", "break", "case", "char", "const", "continue", "default", "do",
    "double", "else", "enum", "extern", "float", "for", "goto", "if",
    "int", "long", "register", "return", "short", "signed", "sizeof",
    "static", "struct", "switch", "typedef", "union", "unsigned", "void",
    "volatile", "while",
    // C99 keywords
    "inline", "restrict", "_Bool", "_Complex", "_Imaginary",
    // C11 keywords
    "_Alignas", "_Alignof", "_Atomic", "_Generic", "_Noreturn",
    "_Static_assert", "_Thread_local",
    // C23 keywords
    "true", "false", "nullptr", "constexpr", "static_assert", "thread_local",
    "alignas", "alignof", "bool",
    // Common identifiers that could conflict with C stdlib/runtime
    "main", "NULL",
    // C library macros and identifiers (lowercase/mixed-case, not caught by ALL_CAPS heuristic)
    "stdin", "stdout", "stderr", "errno",
    NULL  // Sentinel
};

// Check if a name is a C keyword
static int is_c_keyword(const char *name) {
    if (!name) return 0;
    for (int i = 0; c_keywords[i] != NULL; i++) {
        if (strcmp(name, c_keywords[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

// Check if a name matches the ALL_CAPS pattern typical of C preprocessor macros.
// Pattern: starts with uppercase letter, contains only [A-Z0-9_].
// This catches POSIX constants (SIGINT, AF_INET, SOCK_STREAM, POLLIN, O_RDONLY,
// CLOCK_MONOTONIC, PROT_READ, MAP_SHARED, MSG_DONTWAIT, TCP_NODELAY, etc.)
// without needing a hand-maintained list of specific prefixes.
// False positives (e.g., user variable "MAX") are harmless — the _v_ prefix
// is transparent and doesn't affect behavior.
static int is_potential_c_macro(const char *name) {
    if (!name || !name[0]) return 0;
    if (name[0] < 'A' || name[0] > 'Z') return 0;
    for (int i = 1; name[i]; i++) {
        char c = name[i];
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') continue;
        return 0;  // Contains lowercase or special char — not a macro pattern
    }
    return 1;
}

// Check if a name conflicts with Hemlock runtime or codegen internal prefixes
static int conflicts_with_runtime(const char *name) {
    if (!name || strlen(name) == 0) return 0;
    // Check for Hemlock runtime function prefix
    if (strncmp(name, "hml_", 4) == 0) return 1;
    // Check for Hemlock runtime type prefixes
    if (strncmp(name, "Hml", 3) == 0) return 1;
    if (strncmp(name, "HML_", 4) == 0) return 1;
    // Check for codegen internal prefixes
    if (strncmp(name, "_tmp", 4) == 0) return 1;
    if (strncmp(name, "_main_", 6) == 0) return 1;
    if (strncmp(name, "_mod", 4) == 0) return 1;
    if (strncmp(name, "_L", 2) == 0 && strlen(name) > 2 && name[2] >= '0' && name[2] <= '9') return 1;
    if (strncmp(name, "_env_", 5) == 0) return 1;
    if (strncmp(name, "_shared_env_", 12) == 0) return 1;
    if (strncmp(name, "_v_", 3) == 0) return 1;  // Our own sanitization prefix
    if (strncmp(name, "_ex_", 4) == 0) return 1;  // Exception context
    if (strncmp(name, "_closure_env", 12) == 0) return 1;  // Closure env param
    // Check for C preprocessor macro conflicts using ALL_CAPS heuristic.
    // This replaces the previous hand-maintained prefix list (SIG*, AF_*, SOCK_*, etc.)
    // and automatically covers any POSIX/system macro without manual updates.
    if (is_potential_c_macro(name)) return 1;
    return 0;
}

// Sanitize an identifier to avoid C keyword and runtime conflicts
// Returns a newly allocated string (caller must free)
// If the name conflicts, returns "_v_<name>", otherwise returns a copy of the name
char* codegen_sanitize_ident(const char *name) {
    if (!name) return strdup("");

    if (is_c_keyword(name) || conflicts_with_runtime(name)) {
        // Add "_v_" prefix to escape the conflict
        size_t len = strlen(name) + 4;  // "_v_" + name + null
        char *escaped = malloc(len);
        if (!escaped) {
            fprintf(stderr, "error: Memory allocation failed for sanitized identifier\n");
            return strdup(name);  // Fallback to unsanitized
        }
        snprintf(escaped, len, "_v_%s", name);
        return escaped;
    }

    return strdup(name);
}

// ========== STRING HELPERS ==========

// Reuse the compiler's string-keyed hash map. It owns a copy of the key,
// so even literals from transient ASTs survive until all buffers are ready.
int codegen_intern_literal(CodegenContext *ctx, const char *str) {
    int *id = module_cache_map_get(&ctx->string_literals, str);
    if (id) return *id;
    id = hml_xmalloc(sizeof(*id));
    *id = ctx->string_literals.count;
    if (module_cache_map_set(&ctx->string_literals, str, id) < 0) {
        free(id);
        codegen_error(ctx, 0, "Could not intern string literal");
        return 0;
    }
    return *id;
}

void codegen_emit_string_literals(CodegenContext *ctx) {
    for (int i = 0; i < ctx->string_literals.size; i++) {
        ModuleCacheEntry *entry = &ctx->string_literals.entries[i];
        if (!entry->path) continue;
        int id = *(int *)entry->module;
        // EXPR_STRING is a NUL-terminated AST string, just like hml_val_string.
        int bytes = strlen(entry->path);
        int chars = hml_utf8_count_codepoints(entry->path, bytes);
        codegen_write(ctx, "static const HmlString _str_lit_%d = { .data = \"", id);
        // Fixed-width octal avoids C hex escape bleed, trigraphs and changes
        // to UTF-8 bytes under a different compiler execution character set.
        for (const unsigned char *p = (const unsigned char *)entry->path; *p; p++) {
            if (*p < 32 || *p >= 127 || *p == '"' || *p == '\\' || *p == '?')
                codegen_write(ctx, "\\%03o", *p);
            else
                fputc(*p, ctx->output);
        }
        codegen_write(ctx, "\", .length = %d, .char_length = %d, .capacity = %d, "
                      ".is_literal = 1, .ref_count = HML_REFCOUNT_IMMORTAL };\n",
                      bytes, chars, bytes + 1);
    }
}

char* codegen_escape_string(const char *str) {
    if (!str) return strdup("");

    int len = strlen(str);
    // Worst case: every char needs escaping (2x) + quotes + null
    char *escaped = malloc(len * 2 + 3);
    if (!escaped) {
        fprintf(stderr, "error: Memory allocation failed for escaped string\n");
        return strdup("");
    }
    char *p = escaped;

    while (*str) {
        switch (*str) {
            case '\n': *p++ = '\\'; *p++ = 'n'; break;
            case '\r': *p++ = '\\'; *p++ = 'r'; break;
            case '\t': *p++ = '\\'; *p++ = 't'; break;
            case '\\': *p++ = '\\'; *p++ = '\\'; break;
            case '"':  *p++ = '\\'; *p++ = '"'; break;
            default:   *p++ = *str; break;
        }
        str++;
    }
    *p = '\0';
    return escaped;
}

const char* codegen_binary_op_str(BinaryOp op) {
    switch (op) {
        case OP_ADD:           return "+";
        case OP_SUB:           return "-";
        case OP_MUL:           return "*";
        case OP_DIV:           return "/";
        case OP_MOD:           return "%";
        case OP_EQUAL:         return "==";
        case OP_NOT_EQUAL:     return "!=";
        case OP_LESS:          return "<";
        case OP_LESS_EQUAL:    return "<=";
        case OP_GREATER:       return ">";
        case OP_GREATER_EQUAL: return ">=";
        case OP_AND:           return "&&";
        case OP_OR:            return "||";
        case OP_BIT_AND:       return "&";
        case OP_BIT_OR:        return "|";
        case OP_BIT_XOR:       return "^";
        case OP_BIT_LSHIFT:    return "<<";
        case OP_BIT_RSHIFT:    return ">>";
        default:               return "?";
    }
}

const char* codegen_hml_binary_op(BinaryOp op) {
    switch (op) {
        case OP_ADD:           return "HML_OP_ADD";
        case OP_SUB:           return "HML_OP_SUB";
        case OP_MUL:           return "HML_OP_MUL";
        case OP_DIV:           return "HML_OP_DIV";
        case OP_MOD:           return "HML_OP_MOD";
        case OP_EQUAL:         return "HML_OP_EQUAL";
        case OP_NOT_EQUAL:     return "HML_OP_NOT_EQUAL";
        case OP_LESS:          return "HML_OP_LESS";
        case OP_LESS_EQUAL:    return "HML_OP_LESS_EQUAL";
        case OP_GREATER:       return "HML_OP_GREATER";
        case OP_GREATER_EQUAL: return "HML_OP_GREATER_EQUAL";
        case OP_AND:           return "HML_OP_AND";
        case OP_OR:            return "HML_OP_OR";
        case OP_BIT_AND:       return "HML_OP_BIT_AND";
        case OP_BIT_OR:        return "HML_OP_BIT_OR";
        case OP_BIT_XOR:       return "HML_OP_BIT_XOR";
        case OP_BIT_LSHIFT:    return "HML_OP_LSHIFT";
        case OP_BIT_RSHIFT:    return "HML_OP_RSHIFT";
        default:               return "HML_OP_ADD";
    }
}

const char* codegen_hml_unary_op(UnaryOp op) {
    switch (op) {
        case UNARY_NOT:     return "HML_UNARY_NOT";
        case UNARY_NEGATE:  return "HML_UNARY_NEGATE";
        case UNARY_BIT_NOT: return "HML_UNARY_BIT_NOT";
        default:            return "HML_UNARY_NOT";
    }
}

// ========== SCOPE MANAGEMENT ==========

Scope* scope_new(Scope *parent) {
    Scope *s = calloc(1, sizeof(Scope));
    if (!s) {
        fprintf(stderr, "error: Memory allocation failed for scope\n");
        return NULL;
    }
    s->parent = parent;
    return s;
}

void scope_free(Scope *scope) {
    if (scope) {
        for (int i = 0; i < scope->num_vars; i++) {
            free(scope->vars[i]);
        }
        free(scope->vars);
        free(scope);
    }
}

void scope_add_var(Scope *scope, const char *name) {
    if (!scope || !name) return;

    // Check if already exists
    for (int i = 0; i < scope->num_vars; i++) {
        if (strcmp(scope->vars[i], name) == 0) return;
    }

    // Expand if needed
    if (scope->num_vars >= scope->capacity) {
        int new_cap = (scope->capacity == 0) ? 8 : scope->capacity * 2;
        char **new_vars = realloc(scope->vars, new_cap * sizeof(char*));
        if (!new_vars) {
            fprintf(stderr, "error: Failed to expand scope variable storage\n");
            exit(1);
        }
        scope->vars = new_vars;
        scope->capacity = new_cap;
    }

    scope->vars[scope->num_vars++] = strdup(name);
}

int scope_has_var(Scope *scope, const char *name) {
    if (!scope || !name) return 0;
    for (int i = 0; i < scope->num_vars; i++) {
        if (strcmp(scope->vars[i], name) == 0) return 1;
    }
    return 0;
}

int scope_is_defined(Scope *scope, const char *name) {
    while (scope) {
        if (scope_has_var(scope, name)) return 1;
        scope = scope->parent;
    }
    return 0;
}

int codegen_is_block_local(CodegenContext *ctx, const char *name) {
    return ctx->current_scope && scope_is_defined(ctx->current_scope, name);
}

void codegen_push_scope(CodegenContext *ctx) {
    ctx->current_scope = scope_new(ctx->current_scope);
}

void codegen_pop_scope(CodegenContext *ctx) {
    if (ctx->current_scope) {
        Scope *old = ctx->current_scope;
        if (old->env_slots) {
            free(ctx->shared_env_name);
            free(ctx->shared_env_indices);
            ctx->shared_env_name = old->parent_env_name;
            ctx->shared_env_indices = old->parent_env_indices;
        }
        ctx->current_scope = old->parent;
        scope_free(old);
    }
}

// Allocate once per execution of a block, not once per closure. Each new
// binding shadows its parent's slot only from the declaration onwards.
void codegen_bind_block_capture(CodegenContext *ctx, const char *name) {
    Scope *scope = ctx->current_scope;
    if (!scope) return;
    int n = ctx->shared_env_num_vars;
    int idx = 0;
    while (idx < n && strcmp(ctx->shared_env_vars[idx], name) != 0) idx++;
    if (idx == n) return;

    if (!scope->env_slots) {
        int *indices = malloc(n * sizeof(int));
        if (!indices) {
            codegen_error(ctx, 0, "Memory allocation failed for block environment");
            return;
        }
        scope->parent_env_name = ctx->shared_env_name;
        scope->parent_env_indices = ctx->shared_env_indices;
        char env[CODEGEN_ENV_NAME_SIZE];
        snprintf(env, sizeof(env), "_shared_env_%d", ctx->temp_counter++);
        if (scope->parent_env_name) {
            codegen_writeln(ctx, "HmlClosureEnv *%s = hml_closure_env_new_with_parent(%d, %s);",
                            env, n, scope->parent_env_name);
            for (int i = 0; i < n; i++) {
                indices[i] = scope->parent_env_indices[i] + HML_CLOSURE_ENV_PARENT_STRIDE;
            }
        } else {
            codegen_writeln(ctx, "HmlClosureEnv *%s = hml_closure_env_new(%d);", env, n);
            for (int i = 0; i < n; i++) indices[i] = i;
        }
        ctx->shared_env_name = strdup(env);
        ctx->shared_env_indices = indices;
        track_env_cleanup(ctx);
    }
    ctx->shared_env_indices[idx] = idx;
    scope->env_slots++;
}

// ========== DEFER SUPPORT ==========

void codegen_defer_push(CodegenContext *ctx, Expr *expr) {
    DeferEntry *entry = malloc(sizeof(DeferEntry));
    if (!entry) {
        codegen_error(ctx, 0, "Memory allocation failed for defer entry");
        return;
    }
    entry->expr = expr;
    entry->next = ctx->defer_stack;
    entry->scope_depth = 0;  // Not currently used
    ctx->defer_stack = entry;
}

void codegen_defer_execute_all(CodegenContext *ctx) {
    // Generate code for all current defers in LIFO order
    // Note: We iterate without consuming so multiple returns can use the same defers
    DeferEntry *entry = ctx->defer_stack;
    while (entry) {
        // Generate code to execute the deferred expression
        codegen_writeln(ctx, "// Deferred call");
        char *value = codegen_expr(ctx, entry->expr);
        codegen_writeln(ctx, "hml_release(&%s);", value);
        free(value);

        entry = entry->next;
    }
}

void codegen_defer_clear(CodegenContext *ctx) {
    while (ctx->defer_stack) {
        DeferEntry *entry = ctx->defer_stack;
        ctx->defer_stack = entry->next;
        free(entry);
    }
}

// ========== CAPTURED VARIABLE SYNC ==========

/*
 * Variables captured by closures (or defers) live in the function's shared
 * environment; closures read and write that environment. The enclosing
 * function keeps a C local as well, so every write to a captured local must
 * be mirrored into the shared environment (and reads must come from it - see
 * codegen_expr_ident) or the two copies diverge:
 *   let y = 1; let f = fn() { return y; }; y = 99; f()  must return 99.
 */
// A captured variable participates in shared-env reads/writes only when its
// C storage is a bare function-local (not a _main_ global, module symbol,
// shadow var like catch(e) / inlined param, or ref param pointer).
static int captured_var_is_bare_local(CodegenContext *ctx, const char *hml_name) {
    if (codegen_is_ref_param(ctx, hml_name)) return 0;
    if (codegen_is_shadow(ctx, hml_name)) return 0;
    if (ctx->current_scope && scope_is_defined(ctx->current_scope, hml_name)) return 1;
    // At top level (!ctx->in_function), only variables declared inside a lexical
    // block or loop live in a block's _shared_env. Top-level variables and
    // imports (which STMT_IMPORT registers in ctx->local_vars) are never seeded
    // into a block's _shared_env and must stay on their global/import path.
    if (!ctx->in_function) return 0;
    if (ctx->current_closure && !codegen_is_local_shadowing_global(ctx, hml_name)) return 0;
    return codegen_is_local(ctx, hml_name) && !codegen_is_main_var(ctx, hml_name);
}

void codegen_sync_captured_var(CodegenContext *ctx, const char *hml_name, const char *c_name) {
    if (!ctx->shared_env_name) return;
    if (!captured_var_is_bare_local(ctx, hml_name)) return;
    int idx = shared_env_get_index(ctx, hml_name);
    if (idx < 0) return;
    codegen_writeln(ctx, "hml_closure_env_set(%s, %d, %s);", ctx->shared_env_name, idx, c_name);
}

// Returns the shared-env index if reads of this variable should go through
// the shared environment (captured local in the enclosing function), else -1.
int codegen_captured_var_env_index(CodegenContext *ctx, const char *hml_name) {
    if (!ctx->shared_env_name) return -1;
    if (!captured_var_is_bare_local(ctx, hml_name)) return -1;
    return shared_env_get_index(ctx, hml_name);
}

// Returns the `_closure_env` index if reads/writes of `hml_name` inside the
// current closure refer to one of its captured variables (and are not shadowed
// by a parameter, catch/inline shadow, block-scoped local, body local, or an
// unshadowed import).
int codegen_current_closure_env_index(CodegenContext *ctx, const char *hml_name) {
    if (!ctx->current_closure || ctx->current_closure->num_captured == 0) return -1;
    if (codegen_is_func_param(ctx, hml_name)) return -1;
    if (codegen_is_shadow(ctx, hml_name)) return -1;
    if (ctx->current_scope && scope_is_defined(ctx->current_scope, hml_name)) return -1;
    // Check if shadowed by a body-level local declared inside this closure
    int last_local = -1;
    for (int i = 0; i < ctx->num_locals; i++) {
        if (ctx->local_vars[i] && strcmp(ctx->local_vars[i], hml_name) == 0) {
            last_local = i;
        }
    }
    if (last_local >= ctx->locals_body_start) return -1;
    for (int i = 0; i < ctx->current_closure->num_captured; i++) {
        if (strcmp(ctx->current_closure->captured_vars[i], hml_name) == 0) {
            int is_local_cap = ctx->current_closure->captured_is_local &&
                               ctx->current_closure->captured_is_local[i];
            // Unshadowed imports are read directly from their module-prefixed
            // globals; captured locals/params that shadowed an import must come
            // from `_closure_env`.
            if (!is_local_cap) {
                if (ctx->current_module) {
                    if (module_find_import(ctx->current_module, hml_name)) return -1;
                } else {
                    if (codegen_find_main_import(ctx, hml_name)) return -1;
                }
            }
            return ctx->current_closure->shared_env_indices
                ? ctx->current_closure->shared_env_indices[i]
                : i;
        }
    }
    return -1;
}

int codegen_is_local_shadowing_global(CodegenContext *ctx, const char *name) {
    if (ctx->current_scope && scope_is_defined(ctx->current_scope, name)) return 1;
    if (codegen_is_shadow(ctx, name)) return 1;
    if (codegen_is_func_param(ctx, name)) return 1;
    if (ctx->in_function) {
        int last = -1;
        for (int i = 0; i < ctx->num_locals; i++) {
            if (ctx->local_vars[i] && strcmp(ctx->local_vars[i], name) == 0) {
                last = i;
            }
        }
        if (last >= ctx->locals_body_start) return 1;
    }
    if (codegen_current_closure_env_index(ctx, name) >= 0) return 1;
    return 0;
}

// ========== DEFER FRAME SUPPORT ==========

// Pre-scan a statement tree for defer statements. Does NOT descend into
// nested function expressions - their defers belong to that function's frame.
// (defer can only appear as a statement, so scanning statements suffices.)
// Recursively check whether a statement tree contains a try statement
// (nested function bodies excluded - EXPR_FUNCTION bodies get their own
// scan when their code is generated). Used to decide whether unboxed
// native locals must be declared volatile (setjmp clobbering).
int codegen_body_has_try(Stmt *stmt) {
    if (!stmt) return 0;
    switch (stmt->type) {
        case STMT_TRY:
            return 1;
        case STMT_BLOCK:
            for (int i = 0; i < stmt->as.block.count; i++) {
                if (codegen_body_has_try(stmt->as.block.statements[i])) return 1;
            }
            return 0;
        case STMT_IF:
            return codegen_body_has_try(stmt->as.if_stmt.then_branch) ||
                   codegen_body_has_try(stmt->as.if_stmt.else_branch);
        case STMT_WHILE:
            return codegen_body_has_try(stmt->as.while_stmt.body);
        case STMT_LOOP:
            return codegen_body_has_try(stmt->as.loop_stmt.body);
        case STMT_FOR:
            return codegen_body_has_try(stmt->as.for_loop.initializer) ||
                   codegen_body_has_try(stmt->as.for_loop.body);
        case STMT_FOR_IN:
            return codegen_body_has_try(stmt->as.for_in.body);
        case STMT_SWITCH:
            for (int i = 0; i < stmt->as.switch_stmt.num_cases; i++) {
                if (codegen_body_has_try(stmt->as.switch_stmt.case_bodies[i])) return 1;
            }
            return 0;
        case STMT_EXPORT:
            if (stmt->as.export_stmt.is_declaration) {
                return codegen_body_has_try(stmt->as.export_stmt.declaration);
            }
            return 0;
        default:
            return 0;
    }
}

int codegen_body_has_defer(Stmt *stmt) {
    if (!stmt) return 0;
    switch (stmt->type) {
        case STMT_DEFER:
            return 1;
        case STMT_BLOCK:
            for (int i = 0; i < stmt->as.block.count; i++) {
                if (codegen_body_has_defer(stmt->as.block.statements[i])) return 1;
            }
            return 0;
        case STMT_IF:
            return codegen_body_has_defer(stmt->as.if_stmt.then_branch) ||
                   codegen_body_has_defer(stmt->as.if_stmt.else_branch);
        case STMT_WHILE:
            return codegen_body_has_defer(stmt->as.while_stmt.body);
        case STMT_LOOP:
            return codegen_body_has_defer(stmt->as.loop_stmt.body);
        case STMT_FOR:
            return codegen_body_has_defer(stmt->as.for_loop.initializer) ||
                   codegen_body_has_defer(stmt->as.for_loop.body);
        case STMT_FOR_IN:
            return codegen_body_has_defer(stmt->as.for_in.body);
        case STMT_TRY:
            return codegen_body_has_defer(stmt->as.try_stmt.try_block) ||
                   codegen_body_has_defer(stmt->as.try_stmt.catch_block) ||
                   codegen_body_has_defer(stmt->as.try_stmt.finally_block);
        case STMT_SWITCH:
            for (int i = 0; i < stmt->as.switch_stmt.num_cases; i++) {
                if (codegen_body_has_defer(stmt->as.switch_stmt.case_bodies[i])) return 1;
            }
            return 0;
        case STMT_EXPORT:
            if (stmt->as.export_stmt.is_declaration) {
                return codegen_body_has_defer(stmt->as.export_stmt.declaration);
            }
            return 0;
        default:
            return 0;
    }
}

/*
 * Emit the per-function defer frame prologue. The frame mark scopes defer
 * execution to this function (a callee's return must not run our defers).
 * The exception context makes this function's defers run when an exception
 * unwinds past it - before the catch handler - matching the interpreter.
 * Defers registered before a try/catch in the same function are NOT run by
 * the catch (they stay pending until function exit), which falls out
 * naturally: inner try contexts are pushed above this one.
 */
void codegen_emit_defer_prologue(CodegenContext *ctx, Stmt *body) {
    if (!codegen_body_has_defer(body)) return;
    ctx->has_defers = 1;
    ctx->defer_unwind_active = 1;
    // The defer prologue emits a setjmp(); mark function_has_try so unboxed
    // locals modified after setjmp are volatile-qualified (C11 7.13.2.1p3).
    ctx->function_has_try = 1;
    codegen_writeln(ctx, "void *_defer_frame = hml_defer_frame_begin();");
    codegen_writeln(ctx, "{");
    codegen_indent_inc(ctx);
    codegen_writeln(ctx, "HmlExceptionContext *_defer_unwind = hml_exception_push();");
    codegen_writeln(ctx, "if (setjmp(_defer_unwind->exception_buf) != 0) {");
    codegen_indent_inc(ctx);
    codegen_writeln(ctx, "HmlValue _defer_ex = hml_exception_get_value();");
    codegen_writeln(ctx, "hml_exception_pop();");
    // Runs the defers with _defer_ex pending (a throwing defer replaces and
    // releases it) and rethrows; it used to leak on that path (#660).
    codegen_writeln(ctx, "hml_defer_unwind_frame(_defer_frame, _defer_ex);");
    codegen_indent_dec(ctx);
    codegen_writeln(ctx, "}");
    codegen_indent_dec(ctx);
    codegen_writeln(ctx, "}");
}

// Emit the defer cleanup for an actual function exit (return or implicit
// end-of-function): pop the unwind context pushed by the prologue, then run
// this frame's pending defers.
void codegen_emit_defer_exit(CodegenContext *ctx) {
    if (!ctx->defer_unwind_active) return;
    codegen_writeln(ctx, "hml_exception_pop();  // defer unwind context");
    codegen_writeln(ctx, "hml_defer_execute_frame(_defer_frame);");
}

// ========== FUNCTION GENERATION STATE ==========

void funcgen_save_state(CodegenContext *ctx, FuncGenState *state) {
    state->num_locals = ctx->num_locals;
    state->locals_body_start = ctx->locals_body_start;
    state->defer_stack = ctx->defer_stack;
    state->in_function = ctx->in_function;
    state->has_defers = ctx->has_defers;
    state->defer_unwind_active = ctx->defer_unwind_active;
    state->module = ctx->current_module;
    state->closure = ctx->current_closure;
    state->scope = ctx->current_scope;
    state->tail_call_func_name = ctx->tail_call_func_name;
    state->tail_call_label = ctx->tail_call_label;
    state->tail_call_func_expr = ctx->tail_call_func_expr;
    state->loop_body_depth = ctx->loop_body_depth;
    state->loop_depth = ctx->loop_depth;
    state->try_body_depth = ctx->try_body_depth;
    state->func_params = ctx->func_params;
    state->num_func_params = ctx->num_func_params;
    state->func_param_is_ref = ctx->func_param_is_ref;
    state->func_rest_param = ctx->func_rest_param;
    state->function_has_try = ctx->function_has_try;
    state->budget_max_allocs = ctx->budget_max_allocs;
    state->range_elim = ctx->range_elim;
    state->overflow_wrap = ctx->overflow_wrap;

    // Initialize for new function
    ctx->defer_stack = NULL;
    ctx->in_function = 1;
    ctx->has_defers = 0;
    ctx->defer_unwind_active = 0;
    ctx->current_scope = NULL;  // Fresh scope for new function
    ctx->tail_call_func_name = NULL;
    ctx->tail_call_label = NULL;
    ctx->tail_call_func_expr = NULL;
    ctx->loop_body_depth = 0;
    ctx->loop_depth = 0;
    ctx->try_body_depth = 0;
    // funcgen_add_params() sets these for the new function; clear
    // here so an early return / a param-less function can't observe
    // the previous function's params.
    ctx->func_params = NULL;
    ctx->num_func_params = 0;
    ctx->func_param_is_ref = NULL;
    ctx->func_rest_param = NULL;
    ctx->function_has_try = 0;  // Caller sets via codegen_body_has_try(body)
    ctx->budget_max_allocs = -1;
    ctx->range_elim = NULL;
    ctx->overflow_wrap = 0;     // Caller sets from @overflow(wrap) annotation
}

void codegen_emit_budget_check(CodegenContext *ctx, const char *ret_var_to_release) {
    if (ctx->budget_max_allocs < 0) return;
    codegen_writeln(ctx, "{");
    codegen_indent_inc(ctx);
    codegen_writeln(ctx, "uint64_t _hml_budget_used = hml_alloc_count_raw() - _hml_budget_start;");
    codegen_writeln(ctx, "if (HML_UNLIKELY(_hml_budget_used > %lluULL)) {",
                    (unsigned long long)ctx->budget_max_allocs);
    codegen_indent_inc(ctx);
    if (ret_var_to_release) {
        codegen_writeln(ctx, "hml_release(&%s);", ret_var_to_release);
    }
    codegen_writeln(ctx, "hml_runtime_error_line(\"Allocation budget exceeded: used %%llu allocations (max %lld)\", (unsigned long long)_hml_budget_used);",
                    (long long)ctx->budget_max_allocs);
    codegen_indent_dec(ctx);
    codegen_writeln(ctx, "}");
    codegen_indent_dec(ctx);
    codegen_writeln(ctx, "}");
}

void funcgen_restore_state(CodegenContext *ctx, FuncGenState *state) {
    codegen_defer_clear(ctx);
    ctx->defer_stack = state->defer_stack;

    // Free any locals added during the nested scope before restoring num_locals
    // This prevents memory leaks and ensures the outer scope's locals aren't corrupted
    for (int i = state->num_locals; i < ctx->num_locals; i++) {
        if (ctx->local_vars[i]) {
            free(ctx->local_vars[i]);
            ctx->local_vars[i] = NULL;
        }
    }
    ctx->num_locals = state->num_locals;
    ctx->locals_body_start = state->locals_body_start;
    ctx->in_function = state->in_function;
    ctx->has_defers = state->has_defers;
    ctx->defer_unwind_active = state->defer_unwind_active;
    ctx->current_module = state->module;
    ctx->current_closure = state->closure;
    // Free any scopes created during the function (they should already be freed by block statements)
    while (ctx->current_scope) {
        Scope *old = ctx->current_scope;
        ctx->current_scope = old->parent;
        scope_free(old);
    }
    ctx->current_scope = state->scope;
    // Free any allocated tail call labels
    free(ctx->tail_call_label);
    ctx->tail_call_func_name = state->tail_call_func_name;
    ctx->tail_call_label = state->tail_call_label;
    ctx->tail_call_func_expr = state->tail_call_func_expr;
    ctx->loop_body_depth = state->loop_body_depth;
    ctx->loop_depth = state->loop_depth;
    ctx->try_body_depth = state->try_body_depth;
    ctx->func_params = state->func_params;
    ctx->num_func_params = state->num_func_params;
    ctx->func_param_is_ref = state->func_param_is_ref;
    ctx->func_rest_param = state->func_rest_param;
    ctx->function_has_try = state->function_has_try;
    ctx->budget_max_allocs = state->budget_max_allocs;
    ctx->range_elim = state->range_elim;
    ctx->overflow_wrap = state->overflow_wrap;
    shared_env_clear(ctx);
}

int codegen_path_is_time_module(const char *path) {
    if (!path) return 0;
    size_t len = strlen(path);
    if (strcmp(path, "time.hml") == 0 || strcmp(path, "@stdlib/time") == 0) {
        return 1;
    }
    if (len >= 9 && (strcmp(path + len - 9, "/time.hml") == 0 || strcmp(path + len - 9, "\\time.hml") == 0)) {
        return 1;
    }
    return 0;
}

void funcgen_add_params(CodegenContext *ctx, Expr *func) {
    // Track function parameters for unboxing checks
    // These are always HmlValue and cannot be unboxed
    ctx->func_params = func->as.function.param_names;
    ctx->num_func_params = func->as.function.num_params;
    ctx->func_param_is_ref = func->as.function.param_is_ref;
    ctx->func_rest_param = func->as.function.rest_param;

    for (int i = 0; i < func->as.function.num_params; i++) {
        const char *pname = func->as.function.param_names[i];
        codegen_add_local(ctx, pname);
        int is_ref = func->as.function.param_is_ref && func->as.function.param_is_ref[i];
        if (!is_ref && func->as.function.param_types && func->as.function.param_types[i]) {
            Type *pt = func->as.function.param_types[i];
            if (pt->kind == TYPE_ARRAY && pt->element_type) {
                int et = codegen_type_to_unboxed_prim(pt->element_type);
                if (et != CHECKED_UNKNOWN) {
                    codegen_set_local_array_elem_type(ctx, pname, et);
                }
            } else {
                int st = codegen_type_to_unboxed_prim(pt);
                if (st != CHECKED_UNKNOWN) {
                    codegen_set_local_param_scalar_type(ctx, pname, st);
                }
            }
        }
    }
    if (func->as.function.rest_param) {
        codegen_add_local(ctx, func->as.function.rest_param);
    }
}

// Check if a variable name is a function parameter (and thus cannot be unboxed)
int codegen_is_func_param(CodegenContext *ctx, const char *name) {
    for (int i = 0; i < ctx->num_func_params; i++) {
        if (strcmp(ctx->func_params[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

// Check if a variable name is a ref parameter (pass-by-reference)
int codegen_is_ref_param(CodegenContext *ctx, const char *name) {
    if (!ctx->func_param_is_ref) return 0;
    for (int i = 0; i < ctx->num_func_params; i++) {
        if (strcmp(ctx->func_params[i], name) == 0) {
            return ctx->func_param_is_ref[i];
        }
    }
    return 0;
}

// Promote parameters to owned references (see codegen_internal.h).
// Emitted before funcgen_apply_defaults: an applied default overwrites an
// incoming null (nothing to release) and is already owned, so it must not
// be retained again.
void funcgen_retain_params(CodegenContext *ctx, Expr *func) {
    for (int i = 0; i < func->as.function.num_params; i++) {
        int is_ref = func->as.function.param_is_ref && func->as.function.param_is_ref[i];
        if (is_ref) continue;  // ref params alias the caller's variable
        char *safe_param = codegen_sanitize_ident(func->as.function.param_names[i]);
        codegen_writeln(ctx, "hml_retain_if_needed(&%s);", safe_param);
        free(safe_param);
    }
    if (func->as.function.rest_param) {
        char *safe_rest = codegen_sanitize_ident(func->as.function.rest_param);
        codegen_writeln(ctx, "hml_retain_if_needed(&%s);", safe_rest);
        free(safe_rest);
    }
}

// Release owned parameters on function exit - counterpart of
// funcgen_retain_params. Uses ctx->func_params so it works from any
// statement context (return sites) without the function Expr at hand.
void codegen_emit_param_cleanup(CodegenContext *ctx) {
    for (int i = 0; i < ctx->num_func_params; i++) {
        if (ctx->func_param_is_ref && ctx->func_param_is_ref[i]) continue;
        char *safe_param = codegen_sanitize_ident(ctx->func_params[i]);
        codegen_writeln(ctx, "hml_release_if_needed(&%s);", safe_param);
        free(safe_param);
    }
    if (ctx->func_rest_param) {
        char *safe_rest = codegen_sanitize_ident(ctx->func_rest_param);
        codegen_writeln(ctx, "hml_release_if_needed(&%s);", safe_rest);
        free(safe_rest);
    }
}

// Release the current closure's captured-variable C locals (each holds an
// owned reference: extraction either hml_retain_if_needed's a global/module
// value or hml_closure_env_get's a retained copy). Skips captures that share
// a name with a parameter - extraction skips those, so no C local exists
// beyond the parameter itself (released by codegen_emit_param_cleanup).
// No-op outside closure bodies.
void codegen_emit_capture_cleanup(CodegenContext *ctx) {
    if (!ctx->current_closure) return;
    for (int i = 0; i < ctx->current_closure->num_captured; i++) {
        const char *var_name = ctx->current_closure->captured_vars[i];
        int is_param = 0;
        for (int j = 0; j < ctx->num_func_params; j++) {
            if (strcmp(var_name, ctx->func_params[j]) == 0) { is_param = 1; break; }
        }
        if (!is_param && ctx->func_rest_param &&
            strcmp(var_name, ctx->func_rest_param) == 0) {
            is_param = 1;
        }
        if (is_param) continue;
        char *safe_cap = codegen_sanitize_ident(var_name);
        codegen_writeln(ctx, "hml_release(&%s);", safe_cap);
        free(safe_cap);
    }
}

void funcgen_apply_defaults(CodegenContext *ctx, Expr *func) {
    if (!func->as.function.param_defaults) return;

    for (int i = 0; i < func->as.function.num_params; i++) {
        if (func->as.function.param_defaults[i]) {
            char *safe_param = codegen_sanitize_ident(func->as.function.param_names[i]);
            codegen_writeln(ctx, "if (%s.type == HML_VAL_NULL) {", safe_param);
            codegen_indent_inc(ctx);
            char *default_val = codegen_expr(ctx, func->as.function.param_defaults[i]);
            codegen_writeln(ctx, "%s = %s;", safe_param, default_val);
            free(default_val);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");
            free(safe_param);
        }
    }
}

// Convert/validate parameter i against its type annotation, as the interpreter
// does when binding an argument: primitive annotations coerce/range-check,
// buffer/ptr/array annotations validate the runtime type (and element types
// for typed arrays), and nullable annotations let null through.
// `target` is the C variable holding the parameter's value.
void funcgen_convert_param(CodegenContext *ctx, Expr *func, int i, const char *target) {
    if (!func->as.function.param_types) return;
    if (func->as.function.param_is_ref && func->as.function.param_is_ref[i]) return;
    Type *annot = func->as.function.param_types[i];
    if (!annot) return;
    if (annot->kind == TYPE_ARRAY) {
        Type *elem_type = annot->element_type;
        if (elem_type && elem_type->kind == TYPE_CUSTOM_OBJECT && elem_type->type_name) {
            const char *elem_builtin =
                is_user_defined_type_name(ctx->type_ctx, elem_type->type_name)
                ? NULL : builtin_type_name_to_hml_val(elem_type->type_name);
            if (elem_builtin) {
                if (annot->nullable) {
                    codegen_writeln(ctx, "if (%s.type != HML_VAL_NULL) %s = hml_validate_typed_array(%s, %s);",
                                    target, target, target, elem_builtin);
                } else {
                    codegen_writeln(ctx, "%s = hml_validate_typed_array(%s, %s);",
                                    target, target, elem_builtin);
                }
            } else {
                if (annot->nullable) {
                    codegen_writeln(ctx, "if (%s.type != HML_VAL_NULL) %s = hml_validate_typed_array_object(%s, \"%s\");",
                                    target, target, target, elem_type->type_name);
                } else {
                    codegen_writeln(ctx, "%s = hml_validate_typed_array_object(%s, \"%s\");",
                                    target, target, elem_type->type_name);
                }
            }
        } else {
            const char *elem_hml = elem_type ? type_kind_to_hml_val(elem_type->kind) : NULL;
            if (!elem_hml) elem_hml = "HML_VAL_NULL";
            if (annot->nullable) {
                codegen_writeln(ctx, "if (%s.type != HML_VAL_NULL) %s = hml_validate_typed_array(%s, %s);",
                                target, target, target, elem_hml);
            } else {
                codegen_writeln(ctx, "%s = hml_validate_typed_array(%s, %s);",
                                target, target, elem_hml);
            }
        }
        return;
    }
    const char *hml_type = codegen_annot_primitive_name(annot);
    if (!hml_type) {
        if (annot->kind == TYPE_BUFFER) hml_type = "HML_VAL_BUFFER";
        else if (annot->kind == TYPE_PTR) hml_type = "HML_VAL_PTR";
        else return;
    }
    if (annot->nullable) {
        codegen_writeln(ctx, "if (%s.type != HML_VAL_NULL) %s = hml_convert_to_type(%s, %s);",
                        target, target, target, hml_type);
    } else {
        codegen_writeln(ctx, "%s = hml_convert_to_type(%s, %s);", target, target, hml_type);
    }
}

void funcgen_convert_params(CodegenContext *ctx, Expr *func) {
    for (int i = 0; i < func->as.function.num_params; i++) {
        char *safe_param = codegen_sanitize_ident(func->as.function.param_names[i]);
        funcgen_convert_param(ctx, func, i, safe_param);
        free(safe_param);
    }
}

// If `var` is a captured variable of the enclosing closure (and not shadowed
// by one of the closure function's own parameters), return its slot index in
// that closure's _closure_env (may itself use the parent-slot encoding).
// Returns -1 when the variable does not live in the enclosing environment.
static int closure_capture_env_index(ClosureInfo *closure, Expr *func, const char *var) {
    if (!closure) return -1;
    // A parameter with the same name shadows the captured variable inside
    // this function body (see codegen_closure_impl), so references resolve to
    // the parameter, not the enclosing environment slot.
    for (int i = 0; i < func->as.function.num_params; i++) {
        if (strcmp(func->as.function.param_names[i], var) == 0) return -1;
    }
    if (func->as.function.rest_param &&
        strcmp(func->as.function.rest_param, var) == 0) {
        return -1;
    }
    for (int j = 0; j < closure->num_captured; j++) {
        if (strcmp(closure->captured_vars[j], var) == 0) {
            return closure->shared_env_indices ? closure->shared_env_indices[j] : j;
        }
    }
    return -1;
}

void funcgen_setup_shared_env(CodegenContext *ctx, Expr *func, ClosureInfo *closure) {
    // Create an empty scope for scanning. We intentionally do NOT add the
    // enclosing function's params or captured vars here, because inner closures
    // need to detect ALL references to enclosing variables as free variables
    // so they get added to the shared environment. If params/captured were in
    // scope, they'd be invisible to free-var analysis and closures would fail
    // to capture them (generating self-referencing `HmlValue x = x;` instead
    // of loading from the closure environment).
    Scope *scan_scope = scope_new(NULL);

    // Clear any previous shared environment and scan for closures
    shared_env_clear(ctx);
    if (func->as.function.body->type == STMT_BLOCK) {
        for (int i = 0; i < func->as.function.body->as.block.count; i++) {
            scan_closures_stmt(ctx, func->as.function.body->as.block.statements[i], scan_scope);
        }
    } else {
        scan_closures_stmt(ctx, func->as.function.body, scan_scope);
    }
    scope_free(scan_scope);

    // Create shared environment if needed
    if (ctx->shared_env_num_vars > 0) {
        // When generating a closure body, variables captured from the
        // enclosing function already live in this closure's _closure_env.
        // Inner closures must SHARE those slots (capture by reference), not
        // copy them - otherwise mutations from an inner closure never reach
        // the original variable (and each inner closure gets its own copy).
        // Compute the slot index for each scanned variable:
        //   - vars stored in the enclosing env: reference the enclosing slot
        //     (through the parent link, see below)
        //   - everything else: a fresh local slot in a new environment
        int n = ctx->shared_env_num_vars;
        int *idx_map = malloc(n * sizeof(int));
        int *is_parent = malloc(n * sizeof(int));
        if (!idx_map || !is_parent) {
            fprintf(stderr, "error: Memory allocation failed for shared env mapping\n");
            exit(1);
        }
        int num_local = 0;
        int num_parent = 0;
        for (int i = 0; i < n; i++) {
            int parent_idx = closure_capture_env_index(closure, func, ctx->shared_env_vars[i]);
            if (parent_idx >= 0) {
                is_parent[i] = 1;
                idx_map[i] = parent_idx;
                num_parent++;
            } else {
                is_parent[i] = 0;
                idx_map[i] = num_local++;
            }
        }

        char env_name[CODEGEN_ENV_NAME_SIZE];
        if (num_parent > 0 && num_local == 0) {
            // Every variable inner closures capture already lives in this
            // closure's environment: reuse _closure_env directly as the
            // shared environment. Slot indices are the enclosing indices
            // unchanged. Take a reference so the release emitted by
            // codegen_emit_local_cleanup stays balanced.
            ctx->shared_env_name = strdup("_closure_env");
            ctx->shared_env_indices = idx_map;
            ctx->shared_env_borrowed = 1;
            free(is_parent);
            codegen_writeln(ctx, "hml_closure_env_retain(_closure_env);");
            track_env_cleanup(ctx);
            return;
        }

        snprintf(env_name, sizeof(env_name), "_shared_env_%d", ctx->temp_counter++);
        ctx->shared_env_name = strdup(env_name);
        track_env_cleanup(ctx);
        if (num_parent > 0) {
            // Mixed case: chain a fresh environment (holding this body's own
            // captured locals) to the enclosing environment. Enclosing slots
            // are addressed through the parent link: one extra hop adds one
            // stride to the encoded index (encoding is additive, so already
            // encoded indices from deeper nesting compose correctly).
            codegen_writeln(ctx, "HmlClosureEnv *%s = hml_closure_env_new_with_parent(%d, _closure_env);",
                          env_name, num_local);
            for (int i = 0; i < n; i++) {
                if (is_parent[i]) {
                    idx_map[i] += HML_CLOSURE_ENV_PARENT_STRIDE;
                }
            }
            ctx->shared_env_indices = idx_map;
        } else {
            codegen_writeln(ctx, "HmlClosureEnv *%s = hml_closure_env_new(%d);",
                          env_name, num_local);
            // Identity mapping - keep the array for uniformity
            ctx->shared_env_indices = idx_map;
        }

        // Seed the environment with variables that are already declared at
        // this point (parameters, and for closure bodies the extracted
        // captures). The shared env is the source of truth for captured
        // locals, so it must hold their values before any read.
        // Parent-resolved slots are NOT seeded: the enclosing environment
        // already holds the authoritative value.
        for (int i = 0; i < n; i++) {
            if (is_parent[i]) continue;
            const char *var = ctx->shared_env_vars[i];
            int slot = idx_map[i];
            // Parameters and locally-captured variables in scope take
            // precedence over top-level imports of the same name (#751).
            if (codegen_is_local_shadowing_global(ctx, var) &&
                !codegen_is_ref_param(ctx, var)) {
                char *safe_var = codegen_sanitize_ident(var);
                codegen_writeln(ctx, "hml_closure_env_set(%s, %d, %s);",
                              env_name, slot, safe_var);
                free(safe_var);
            } else {
                // Imported symbols have no in-scope C local to seed from in a nested
                // or inlined closure function: codegen_is_local can report true for
                // an enclosing scope's binding, but that binding is not a C variable
                // in this separately-emitted function. Seed from the module-prefixed
                // global instead, which is always a valid reference.
                ImportBinding *imp = ctx->current_module
                    ? module_find_import(ctx->current_module, var)
                    : codegen_find_main_import(ctx, var);
                if (imp) {
                    char prefixed[CODEGEN_MANGLED_NAME_SIZE];
                    snprintf(prefixed, sizeof(prefixed), "%s%s",
                             imp->module_prefix, imp->original_name);
                    codegen_writeln(ctx, "hml_closure_env_set(%s, %d, %s);",
                                  env_name, slot, prefixed);
                } else if (codegen_is_local(ctx, var) && !codegen_is_main_var(ctx, var) &&
                    !codegen_is_ref_param(ctx, var)) {
                    char *safe_var = codegen_sanitize_ident(var);
                    codegen_writeln(ctx, "hml_closure_env_set(%s, %d, %s);",
                                  env_name, slot, safe_var);
                    free(safe_var);
                }
            }
        }
        free(is_parent);
    }
}

void funcgen_generate_body(CodegenContext *ctx, Expr *func) {
    // OPTIMIZATION: Analyze function body for unboxable typed variables
    // This identifies variables like "let x: i32 = 0" that can use native C types
    if (ctx->optimize && ctx->type_ctx) {
        // Clears the previous function's unboxable variables first, to avoid
        // scope contamination
        type_check_analyze_function_for_unboxing(ctx->type_ctx, func);
    }

    if (func->as.function.body->type == STMT_BLOCK) {
        for (int i = 0; i < func->as.function.body->as.block.count; i++) {
            codegen_stmt(ctx, func->as.function.body->as.block.statements[i]);
        }
    } else {
        codegen_stmt(ctx, func->as.function.body);
    }
}

// ========== TYPE MAPPING HELPERS ==========

const char* type_kind_to_hml_val(TypeKind kind) {
    switch (kind) {
        case TYPE_I8:     return "HML_VAL_I8";
        case TYPE_I16:    return "HML_VAL_I16";
        case TYPE_I32:    return "HML_VAL_I32";
        case TYPE_I64:    return "HML_VAL_I64";
        case TYPE_U8:     return "HML_VAL_U8";
        case TYPE_U16:    return "HML_VAL_U16";
        case TYPE_U32:    return "HML_VAL_U32";
        case TYPE_U64:    return "HML_VAL_U64";
        case TYPE_F32:    return "HML_VAL_F32";
        case TYPE_F64:    return "HML_VAL_F64";
        case TYPE_BOOL:   return "HML_VAL_BOOL";
        case TYPE_STRING: return "HML_VAL_STRING";
        case TYPE_RUNE:   return "HML_VAL_RUNE";
        case TYPE_PTR:    return "HML_VAL_PTR";
        case TYPE_BUFFER: return "HML_VAL_BUFFER";
        case TYPE_ARRAY:  return "HML_VAL_ARRAY";
        case TYPE_NULL:   return "HML_VAL_NULL";
        default:          return NULL;
    }
}

// Map a TYPE_CUSTOM_OBJECT annotation's type name to a runtime value tag for
// the builtin types that lex as identifiers (task, file, channel are
// documented types). Returns NULL for anything else, including user-defined
// types - callers must check the type context for shadowing defines/aliases
// first so e.g. `define channel { ... }` keeps validating as an object type.
const char* builtin_type_name_to_hml_val(const char *type_name) {
    if (!type_name) return NULL;
    if (strcmp(type_name, "task") == 0)    return "HML_VAL_TASK";
    if (strcmp(type_name, "file") == 0)    return "HML_VAL_FILE";
    if (strcmp(type_name, "channel") == 0) return "HML_VAL_CHANNEL";
    return NULL;
}

// True if `type_name` names a user-defined type (enum, object, or alias) in
// the type-check context. Lets user definitions shadow the builtin
// identifier-lexed type names, mirroring the interpreter's lookup order.
int is_user_defined_type_name(TypeCheckContext *type_ctx, const char *type_name) {
    if (!type_ctx || !type_name) return 0;
    if (type_check_lookup_enum(type_ctx, type_name)) return 1;
    if (type_check_lookup_object(type_ctx, type_name)) return 1;
    if (type_check_lookup_type_alias(type_ctx, type_name)) return 1;
    return 0;
}

const char* type_kind_to_ffi_type(TypeKind kind) {
    switch (kind) {
        case TYPE_I8:     return "HML_FFI_I8";
        case TYPE_I16:    return "HML_FFI_I16";
        case TYPE_I32:    return "HML_FFI_I32";
        case TYPE_I64:    return "HML_FFI_I64";
        case TYPE_U8:     return "HML_FFI_U8";
        case TYPE_U16:    return "HML_FFI_U16";
        case TYPE_U32:    return "HML_FFI_U32";
        case TYPE_U64:    return "HML_FFI_U64";
        case TYPE_F32:    return "HML_FFI_F32";
        case TYPE_F64:    return "HML_FFI_F64";
        case TYPE_PTR:    return "HML_FFI_PTR";
        case TYPE_RUNE:   return "HML_FFI_U32";  // rune is a 32-bit Unicode codepoint
        case TYPE_BOOL:   return "HML_FFI_BOOL";
        case TYPE_STRING: return "HML_FFI_STRING";
        case TYPE_VOID:   return "HML_FFI_VOID";
        case TYPE_CUSTOM_OBJECT: return "HML_FFI_STRUCT";
        default:          return "HML_FFI_VOID";
    }
}

// ========== UNBOXED TYPE HELPERS ==========

const char* checked_type_to_c_type(CheckedTypeKind kind) {
    switch (kind) {
        case CHECKED_I8:   return "int8_t";
        case CHECKED_I16:  return "int16_t";
        case CHECKED_I32:  return "int32_t";
        case CHECKED_I64:  return "int64_t";
        case CHECKED_U8:   return "uint8_t";
        case CHECKED_U16:  return "uint16_t";
        case CHECKED_U32:  return "uint32_t";
        case CHECKED_U64:  return "uint64_t";
        case CHECKED_F32:  return "float";
        case CHECKED_F64:  return "double";
        case CHECKED_BOOL: return "int";  // C doesn't have native bool
        default:           return NULL;
    }
}

const char* checked_type_to_box_func(CheckedTypeKind kind) {
    switch (kind) {
        case CHECKED_I8:   return "hml_val_i8";
        case CHECKED_I16:  return "hml_val_i16";
        case CHECKED_I32:  return "hml_val_i32";
        case CHECKED_I64:  return "hml_val_i64";
        case CHECKED_U8:   return "hml_val_u8";
        case CHECKED_U16:  return "hml_val_u16";
        case CHECKED_U32:  return "hml_val_u32";
        case CHECKED_U64:  return "hml_val_u64";
        case CHECKED_F32:  return "hml_val_f32";
        case CHECKED_F64:  return "hml_val_f64";
        case CHECKED_BOOL: return "hml_val_bool";
        default:           return NULL;
    }
}

const char* checked_type_to_unbox_func(CheckedTypeKind kind) {
    // Note: runtime only has hml_to_i32, hml_to_i64, hml_to_f64, hml_to_bool
    // Other types need casts, which are handled by checked_type_to_unbox_cast
    switch (kind) {
        case CHECKED_I32:  return "hml_to_i32";
        case CHECKED_I64:  return "hml_to_i64";
        case CHECKED_F64:  return "hml_to_f64";
        case CHECKED_BOOL: return "hml_to_bool";
        // Types that need casts return NULL - caller should use checked_type_to_unbox_cast
        case CHECKED_I8:
        case CHECKED_I16:
        case CHECKED_U8:
        case CHECKED_U16:
        case CHECKED_U32:
        case CHECKED_U64:
        case CHECKED_F32:
            return NULL;
        default:
            return NULL;
    }
}

// Get the cast wrapper for unboxing (e.g., "(int8_t)hml_to_i32" for i8)
const char* checked_type_to_unbox_cast(CheckedTypeKind kind) {
    switch (kind) {
        case CHECKED_I8:   return "(int8_t)hml_to_i32";
        case CHECKED_I16:  return "(int16_t)hml_to_i32";
        case CHECKED_U8:   return "(uint8_t)hml_to_i32";
        case CHECKED_U16:  return "(uint16_t)hml_to_i32";
        case CHECKED_U32:  return "(uint32_t)hml_to_i64";
        case CHECKED_U64:  return "(uint64_t)hml_to_i64";
        case CHECKED_F32:  return "(float)hml_to_f64";
        // These have direct functions
        case CHECKED_I32:  return "hml_to_i32";
        case CHECKED_I64:  return "hml_to_i64";
        case CHECKED_F64:  return "hml_to_f64";
        case CHECKED_BOOL: return "hml_to_bool";
        default:           return NULL;
    }
}

int checked_kind_is_numeric(CheckedTypeKind kind) {
    return kind == CHECKED_I8 || kind == CHECKED_I16 || kind == CHECKED_I32 || kind == CHECKED_I64 ||
           kind == CHECKED_U8 || kind == CHECKED_U16 || kind == CHECKED_U32 || kind == CHECKED_U64 ||
           kind == CHECKED_F32 || kind == CHECKED_F64;
}

int checked_kind_is_integer(CheckedTypeKind kind) {
    return kind == CHECKED_I8 || kind == CHECKED_I16 || kind == CHECKED_I32 || kind == CHECKED_I64 ||
           kind == CHECKED_U8 || kind == CHECKED_U16 || kind == CHECKED_U32 || kind == CHECKED_U64;
}

int checked_kind_is_float(CheckedTypeKind kind) {
    return kind == CHECKED_F32 || kind == CHECKED_F64;
}

// ========== IN-MEMORY BUFFER SUPPORT ==========

MemBuffer* membuf_new(void) {
    MemBuffer *buf = malloc(sizeof(MemBuffer));
    if (!buf) return NULL;
    buf->data = NULL;
    buf->size = 0;
#ifdef _WIN32
    // No open_memstream on Windows: back the stream with a self-deleting
    // temp file; membuf_flush_to copies from it instead of buf->data.
    buf->stream = hml_win_tmpfile();
#else
    buf->stream = open_memstream(&buf->data, &buf->size);
#endif
    if (!buf->stream) {
        free(buf);
        return NULL;
    }
    return buf;
}

void membuf_flush_to(MemBuffer *buf, FILE *output) {
    if (!buf || !output) return;
    // Flush the stream to update data and size
    if (buf->stream) {
        fflush(buf->stream);
    }
#ifdef _WIN32
    // Temp-file-backed stream: copy its contents, then restore the write
    // position so further appends still land at the end
    if (buf->stream) {
        long end = ftell(buf->stream);
        rewind(buf->stream);
        char chunk[8192];
        long remaining = end;
        while (remaining > 0) {
            size_t want = remaining > (long)sizeof(chunk) ? sizeof(chunk) : (size_t)remaining;
            size_t got = fread(chunk, 1, want, buf->stream);
            if (got == 0) break;
            fwrite(chunk, 1, got, output);
            remaining -= (long)got;
        }
        fseek(buf->stream, 0, SEEK_END);
    }
#else
    // Write all buffered data to output
    if (buf->data && buf->size > 0) {
        fwrite(buf->data, 1, buf->size, output);
    }
#endif
}

void membuf_free(MemBuffer *buf) {
    if (!buf) return;
    if (buf->stream) {
        fclose(buf->stream);
        buf->stream = NULL;
    }
    // open_memstream allocates data, we must free it
    if (buf->data) {
        free(buf->data);
        buf->data = NULL;
    }
    free(buf);
}
