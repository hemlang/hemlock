/*
 * Hemlock Code Generator - Program Generation
 *
 * Handles top-level program generation, function declarations,
 * closure implementation/wrappers, and module initialization.
 */

#include "codegen_internal.h"
#include "hemlock_alloc.h"

// ========== PROGRAM CODE GENERATION ==========

// Helper: Emit GCC/Clang function attributes based on Hemlock annotations
// This translates @inline, @noinline, @hot, @cold, @pure, @const, @flatten, @optimize into __attribute__((...))
static void codegen_emit_function_attributes(CodegenContext *ctx, Annotation **annotations, int annotation_count) {
    if (!annotations || annotation_count == 0) {
        return;
    }

    // Generate GCC/Clang attributes
    if (has_inline_annotation(annotations, annotation_count)) {
        codegen_write(ctx, "__attribute__((always_inline)) ");
    }
    if (has_noinline_annotation(annotations, annotation_count)) {
        codegen_write(ctx, "__attribute__((noinline)) ");
    }
    if (annotation_has(annotations, annotation_count, "cold")) {
        codegen_write(ctx, "__attribute__((cold)) ");
    }
    if (annotation_has(annotations, annotation_count, "hot")) {
        codegen_write(ctx, "__attribute__((hot)) ");
    }
    if (annotation_has(annotations, annotation_count, "pure")) {
        codegen_write(ctx, "__attribute__((pure)) ");
    }
    if (annotation_has(annotations, annotation_count, "const")) {
        codegen_write(ctx, "__attribute__((const)) ");
    }
    if (annotation_has(annotations, annotation_count, "flatten")) {
        codegen_write(ctx, "__attribute__((flatten)) ");
    }
    if (annotation_has(annotations, annotation_count, "warn_unused")) {
        codegen_write(ctx, "__attribute__((warn_unused_result)) ");
    }

    // Handle @optimize(level) - extract string argument
    Annotation *opt = annotation_get(annotations, annotation_count, "optimize");
    if (opt) {
        const char *level = annotation_get_string_arg(opt, NULL, NULL);
        if (level) {
            // Validate optimization level (0, 1, 2, 3, s, fast)
            if (strcmp(level, "0") == 0 || strcmp(level, "1") == 0 ||
                strcmp(level, "2") == 0 || strcmp(level, "3") == 0 ||
                strcmp(level, "s") == 0 || strcmp(level, "fast") == 0) {
                codegen_write(ctx, "__attribute__((optimize(\"-O%s\"))) ", level);
            }
        }
    }

    // Handle @section(name) - place function in a custom linker section.
    //
    // ELF (Linux) and COFF (Windows) accept the raw section name. Mach-O
    // (macOS) instead requires a "segment,section" pair whose section name is
    // limited to 16 chars of [A-Za-z0-9_]; functions live in the __TEXT
    // segment. Emit a preprocessor-guarded attribute so each toolchain gets a
    // form it accepts (the #if resolves at preprocessing time, leaving one
    // attribute on the function). Section placement never changes behavior, so
    // both backends still produce identical output.
    Annotation *sec = annotation_get(annotations, annotation_count, "section");
    if (sec) {
        const char *section_name = annotation_get_string_arg(sec, NULL, NULL);
        if (section_name) {
            // Sanitize into a Mach-O-legal section name (16 chars max).
            char macho[17];
            size_t j = 0;
            for (const char *p = section_name; *p && j < sizeof(macho) - 1; p++) {
                char c = *p;
                int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                         (c >= '0' && c <= '9') || c == '_';
                macho[j++] = ok ? c : '_';
            }
            macho[j] = '\0';
            codegen_write(ctx, "\n#if defined(__APPLE__)\n");
            codegen_write(ctx, "__attribute__((section(\"__TEXT,%s\")))\n", macho);
            codegen_write(ctx, "#else\n");
            codegen_write(ctx, "__attribute__((section(\"%s\")))\n", section_name);
            codegen_write(ctx, "#endif\n");
        }
    }
}

// Helper: Emit GCC loop pragmas based on Hemlock loop annotations.
// Must be called immediately before the C loop header so the pragma binds to
// it. Translates @unroll(n)/@nounroll/@simd into the matching #pragma GCC.
// The interpreter ignores these annotations, so behavior (and thus parity) is
// unchanged; only the optimizer's view of the generated loop differs.
void codegen_emit_loop_pragmas(CodegenContext *ctx, Annotation **annotations, int annotation_count) {
    if (!annotations || annotation_count == 0) {
        return;
    }

    Annotation *unroll = annotation_get(annotations, annotation_count, "unroll");
    if (unroll) {
        // @unroll(n) - unroll factor. Clamp to a sane positive range; a factor
        // of 0 or below is meaningless and is treated as "no explicit factor".
        int factor = (int)annotation_get_number_arg(unroll, NULL, 0);
        if (factor > 0 && factor <= HML_MAX_UNROLL_FACTOR) {
            codegen_writeln(ctx, "#pragma GCC unroll %d", factor);
        }
    }

    // @nounroll - disable unrolling (unroll factor of 1).
    if (annotation_has(annotations, annotation_count, "nounroll")) {
        codegen_writeln(ctx, "#pragma GCC unroll 1");
    }

    // @simd - assert the loop has no vector dependencies so the C compiler may
    // vectorize. GCC and Clang spell this hint differently; emit the right
    // pragma for whichever compiles the generated C (the #if/#elif resolve at
    // preprocessing time, leaving exactly one pragma adjacent to the loop).
    if (annotation_has(annotations, annotation_count, "simd")) {
        codegen_writeln(ctx, "#if defined(__clang__)");
        codegen_writeln(ctx, "#pragma clang loop vectorize(enable)");
        codegen_writeln(ctx, "#elif defined(__GNUC__)");
        codegen_writeln(ctx, "#pragma GCC ivdep");
        codegen_writeln(ctx, "#endif");
    }
}

// Check if a statement is a function definition (let name = fn() {} or export fn name())
int is_function_def(Stmt *stmt, char **name_out, Expr **func_out) {
    // Direct let statement with function
    if (stmt->type == STMT_LET && stmt->as.let.value &&
        stmt->as.let.value->type == EXPR_FUNCTION) {
        *name_out = stmt->as.let.name;
        *func_out = stmt->as.let.value;
        return 1;
    }
    // Export statement with function declaration (export fn name())
    if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_declaration &&
        stmt->as.export_stmt.declaration) {
        Stmt *decl = stmt->as.export_stmt.declaration;
        if (decl->type == STMT_LET && decl->as.let.value &&
            decl->as.let.value->type == EXPR_FUNCTION) {
            *name_out = decl->as.let.name;
            *func_out = decl->as.let.value;
            return 1;
        }
    }
    return 0;
}

// Generate a top-level function declaration
// is_export: whether this function has an `export` keyword (used for WASM EMSCRIPTEN_KEEPALIVE)
void codegen_function_decl(CodegenContext *ctx, Expr *func, const char *name, Annotation **annotations, int annotation_count, int is_export) {
    // For WASM target, mark exported functions with EMSCRIPTEN_KEEPALIVE
    // so they're accessible from JavaScript via Module.cwrap/ccall
    if (ctx->target_wasm && is_export) {
        codegen_write(ctx, "EMSCRIPTEN_KEEPALIVE\n");
    }

    // Emit GCC/Clang attributes based on annotations (@inline, @hot, etc.)
    codegen_emit_function_attributes(ctx, annotations, annotation_count);

    // Generate function signature with closure env for uniform calling convention
    // Even named functions take HmlClosureEnv* as first param (unused, passed as NULL)
    codegen_write(ctx, "%sHmlValue hml_fn_%s(HmlClosureEnv *_closure_env",
                  ctx->target_wasm && is_export ? "" : "static ", name);
    for (int i = 0; i < func->as.function.num_params; i++) {
        char *safe_param = codegen_sanitize_ident(func->as.function.param_names[i]);
        int is_ref = func->as.function.param_is_ref && func->as.function.param_is_ref[i];
        if (is_ref) {
            codegen_write(ctx, ", HmlValue *%s", safe_param);
        } else {
            codegen_write(ctx, ", HmlValue %s", safe_param);
        }
        free(safe_param);
    }
    if (func->as.function.rest_param) {
        char *safe_rest = codegen_sanitize_ident(func->as.function.rest_param);
        codegen_write(ctx, ", HmlValue %s", safe_rest);
        free(safe_rest);
    }
    codegen_write(ctx, ") {\n");
    codegen_indent_inc(ctx);
    codegen_writeln(ctx, "(void)_closure_env;");

    // Save state and initialize for function body
    FuncGenState saved_state;
    funcgen_save_state(ctx, &saved_state);
    ctx->function_has_try = codegen_body_has_try(func->as.function.body);
    ctx->budget_max_allocs = get_budget_max_allocs(annotations, annotation_count);
    ctx->overflow_wrap = get_overflow_mode(annotations, annotation_count);

    // Note: Type inference scope management is disabled.
    // Type checking is done in a separate pass before codegen.
    (void)name;  // Suppress unused warning when optimization disabled

    // Add parameters as locals, take ownership of them, and apply defaults
    funcgen_add_params(ctx, func);
    funcgen_retain_params(ctx, func);
    funcgen_apply_defaults(ctx, func);
    funcgen_convert_params(ctx, func);

    // Body-locals start after params (for cleanup at function exit)
    ctx->locals_body_start = ctx->num_locals;

    // Track call depth for stack overflow detection (can be disabled for performance)
    if (ctx->stack_check) {
        codegen_writeln(ctx, "HML_CALL_ENTER();");
    }

    // Snapshot allocation counter for @budget(max_allocs = N)
    if (ctx->budget_max_allocs >= 0) {
        codegen_writeln(ctx, "uint64_t _hml_budget_start = hml_alloc_count_raw();");
    }

    // Set up the defer frame + unwind context if the body contains defers
    codegen_emit_defer_prologue(ctx, func->as.function.body);

    // OPTIMIZATION: Tail call elimination
    // Check if function is tail recursive and set up for tail call optimization
    // Tail call optimization converts: return func(args) -> reassign params; goto start
    // This is only safe when there are no defers and no rest params
    if (ctx->optimize && !func->as.function.rest_param && !ctx->has_defers &&
        is_tail_recursive_function(func->as.function.body, name)) {
        ctx->tail_call_func_name = name;  // Borrowed reference
        ctx->tail_call_label = codegen_label(ctx);
        ctx->tail_call_func_expr = func;
        // Emit local iteration counter for tail-call depth checking
        if (ctx->stack_check) {
            codegen_writeln(ctx, "int _tail_depth = 0;");
        }
        codegen_writeln(ctx, "%s:;  // tail call target", ctx->tail_call_label);
    }

    // Set up shared environment for closures
    funcgen_setup_shared_env(ctx, func, NULL);

    // Generate body
    funcgen_generate_body(ctx, func);

    // Execute defers before implicit return
    codegen_defer_execute_all(ctx);
    codegen_emit_defer_exit(ctx);

    // Release body-local variables and shared env before returning
    codegen_emit_local_cleanup(ctx, NULL);
    codegen_emit_param_cleanup(ctx);

    // Decrement call depth and return
    if (ctx->stack_check) {
        codegen_writeln(ctx, "HML_CALL_EXIT();");
    }
    codegen_emit_budget_check(ctx, NULL);
    codegen_writeln(ctx, "return hml_val_null();");

    codegen_indent_dec(ctx);
    codegen_write(ctx, "}\n\n");

    // Note: Type inference scope pop is disabled (see above)

    // Restore state
    funcgen_restore_state(ctx, &saved_state);
}

// Generate a closure function (takes environment as first hidden parameter)
void codegen_closure_impl(CodegenContext *ctx, ClosureInfo *closure) {
    Expr *func = closure->func_expr;

    // Generate function signature with environment parameter
    codegen_write(ctx, "static HmlValue %s(HmlClosureEnv *_closure_env", closure->func_name);
    for (int i = 0; i < func->as.function.num_params; i++) {
        char *safe_param = codegen_sanitize_ident(func->as.function.param_names[i]);
        int is_ref = func->as.function.param_is_ref && func->as.function.param_is_ref[i];
        if (is_ref) {
            codegen_write(ctx, ", HmlValue *%s", safe_param);
        } else {
            codegen_write(ctx, ", HmlValue %s", safe_param);
        }
        free(safe_param);
    }
    if (func->as.function.rest_param) {
        char *safe_rest = codegen_sanitize_ident(func->as.function.rest_param);
        codegen_write(ctx, ", HmlValue %s", safe_rest);
        free(safe_rest);
    }
    codegen_write(ctx, ") {\n");
    codegen_indent_inc(ctx);

    // Save state and initialize for closure body
    FuncGenState saved_state;
    funcgen_save_state(ctx, &saved_state);
    ctx->function_has_try = codegen_body_has_try(func->as.function.body);
    ctx->overflow_wrap = closure->overflow_wrap;
    ctx->current_module = closure->source_module;
    ctx->current_closure = closure;
    ctx->budget_max_allocs = closure->budget_max_allocs;

    // For closures from modules, reset num_locals to 0 so they don't see main file locals.
    // Main file closures keep outer scope locals visible.
    if (closure->source_module) {
        ctx->num_locals = 0;
    }

    // Add parameters as locals and take ownership of them
    funcgen_add_params(ctx, func);
    funcgen_retain_params(ctx, func);

    // Extract captured variables from environment
    for (int i = 0; i < closure->num_captured; i++) {
        const char *var_name = closure->captured_vars[i];

        // Skip if this captured variable name conflicts with a function parameter
        int is_param = 0;
        for (int j = 0; j < func->as.function.num_params; j++) {
            if (strcmp(var_name, func->as.function.param_names[j]) == 0) {
                is_param = 1;
                break;
            }
        }
        if (!is_param && func->as.function.rest_param &&
            strcmp(var_name, func->as.function.rest_param) == 0) {
            is_param = 1;
        }
        if (is_param) continue;

        char *safe_var = codegen_sanitize_ident(var_name);

        int is_local_cap = closure->captured_is_local && closure->captured_is_local[i];

        // Check if this is a module-level export (unless shadowed by an enclosing local)
        int is_module_export = 0;
        if (!is_local_cap && closure->source_module) {
            ExportedSymbol *exp = module_find_export(closure->source_module, var_name);
            if (exp) {
                is_module_export = 1;
                codegen_writeln(ctx, "HmlValue %s = %s;", safe_var, exp->mangled_name);
                // Retain since we'll release at function end
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", safe_var);
            }
        }

        if (!is_module_export) {
            // Check if this is an unshadowed import from main file or source module
            ImportBinding *import = NULL;
            if (!is_local_cap) {
                import = closure->source_module
                    ? module_find_import(closure->source_module, var_name)
                    : codegen_find_main_import(ctx, var_name);
            }
            if (import) {
                // Use the module-prefixed imported symbol directly
                codegen_writeln(ctx, "HmlValue %s = %s%s;", safe_var,
                              import->module_prefix, import->original_name);
                // Retain since we'll release at function end
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", safe_var);
            } else {
                int env_index = closure->shared_env_indices ? closure->shared_env_indices[i] : i;

                if (env_index == -1) {
                    if (codegen_is_main_var(ctx, var_name)) {
                        codegen_writeln(ctx, "HmlValue %s = _main_%s;", safe_var, var_name);
                        // Retain since we'll release at function end
                        codegen_writeln(ctx, "hml_retain_if_needed(&%s);", safe_var);
                    } else {
                        codegen_writeln(ctx, "HmlValue %s = %s;", safe_var, safe_var);
                    }
                } else {
                    codegen_writeln(ctx, "HmlValue %s = hml_closure_env_get(_closure_env, %d);",
                                  safe_var, env_index);
                }
            }
        }
        codegen_add_local(ctx, var_name);
        // Mark as no-cleanup — captures are released by the explicit loop
        // in codegen_closure_impl (lines below), not by codegen_emit_local_cleanup
        codegen_mark_local_no_cleanup(ctx, var_name);
        free(safe_var);
    }

    // Apply defaults, convert typed parameters, and track call depth
    funcgen_apply_defaults(ctx, func);
    funcgen_convert_params(ctx, func);

    // Body-locals start after params + captures (for cleanup at function exit)
    ctx->locals_body_start = ctx->num_locals;

    if (ctx->stack_check) {
        codegen_writeln(ctx, "HML_CALL_ENTER();");
    }

    if (ctx->budget_max_allocs >= 0) {
        codegen_writeln(ctx, "uint64_t _hml_budget_start = hml_alloc_count_raw();");
    }

    // Set up the defer frame + unwind context if the body contains defers
    codegen_emit_defer_prologue(ctx, func->as.function.body);

    // Set up shared environment for nested closures
    funcgen_setup_shared_env(ctx, func, closure);

    // Generate body
    funcgen_generate_body(ctx, func);

    // Execute defers before implicit return
    codegen_defer_execute_all(ctx);
    codegen_emit_defer_exit(ctx);

    // Release body-local variables, owned params, and captures before returning
    codegen_emit_local_cleanup(ctx, NULL);
    codegen_emit_param_cleanup(ctx);
    codegen_emit_capture_cleanup(ctx);

    // Decrement call depth and return
    if (ctx->stack_check) {
        codegen_writeln(ctx, "HML_CALL_EXIT();");
    }
    codegen_emit_budget_check(ctx, NULL);
    codegen_writeln(ctx, "return hml_val_null();");

    codegen_indent_dec(ctx);
    codegen_write(ctx, "}\n\n");

    // Restore state
    funcgen_restore_state(ctx, &saved_state);
}

// Generate wrapper function for closure (to match function pointer signature)
void codegen_closure_wrapper(CodegenContext *ctx, ClosureInfo *closure) {
    Expr *func = closure->func_expr;

    // Generate wrapper that extracts env from function value and calls real implementation
    codegen_write(ctx, "static HmlValue %s_wrapper(HmlValue *_args, int _nargs, void *_env) {\n", closure->func_name);
    codegen_indent_inc(ctx);
    codegen_writeln(ctx, "HmlClosureEnv *_closure_env = (HmlClosureEnv*)_env;");

    // If function has rest param, collect extra args into an array
    if (func->as.function.rest_param) {
        codegen_writeln(ctx, "HmlValue _rest_array = hml_val_array();");
        codegen_writeln(ctx, "for (int _i = %d; _i < _nargs; _i++) {", func->as.function.num_params);
        codegen_indent_inc(ctx);
        codegen_writeln(ctx, "hml_array_push(_rest_array, _args[_i]);");
        codegen_indent_dec(ctx);
        codegen_writeln(ctx, "}");
    }

    // Call the actual closure function
    codegen_indent(ctx);
    if (func->as.function.rest_param) {
        // Need to capture result, release rest array, then return
        fprintf(ctx->output, "HmlValue _result = %s(_closure_env", closure->func_name);
    } else {
        fprintf(ctx->output, "return %s(_closure_env", closure->func_name);
    }
    for (int i = 0; i < func->as.function.num_params; i++) {
        fprintf(ctx->output, ", _args[%d]", i);
    }
    // Pass rest array as last param if present
    if (func->as.function.rest_param) {
        fprintf(ctx->output, ", _rest_array");
    }
    fprintf(ctx->output, ");\n");

    // Cleanup and return for rest param case
    if (func->as.function.rest_param) {
        codegen_writeln(ctx, "hml_release(&_rest_array);");
        codegen_writeln(ctx, "return _result;");
    }

    codegen_indent_dec(ctx);
    codegen_write(ctx, "}\n\n");
}

// The names belong to the definition and outlive every instance of it.
void codegen_param_names(CodegenContext *ctx, const char *target, Expr *func) {
    int count = func->as.function.num_params;
    if (count == 0) return;
    int id = ctx->temp_counter++;
    codegen_indent(ctx);
    codegen_write(ctx, "static const char *const _param_names%d[] = {", id);
    for (int i = 0; i < count; i++) {
        codegen_write(ctx, "%s\"%s\"", i ? ", " : "", func->as.function.param_names[i]);
    }
    codegen_write(ctx, "};\n");
    codegen_writeln(ctx, "hml_function_set_param_names_static(%s, _param_names%d, %d);", target, id, count);
}

void codegen_module_function_value(CodegenContext *ctx, const char *target, const char *name, Expr *func) {
    int count = func->as.function.num_params;
    int required = count_required_params(func->as.function.param_defaults, count);
    codegen_writeln(ctx, "%s = hml_val_function_rest_named((void*)%sfn_%s, %d, %d, %d, %d, \"%s\");",
                    target, ctx->current_module->module_prefix, name, count, required,
                    func->as.function.is_async, func->as.function.rest_param != NULL, name);
    codegen_param_names(ctx, target, func);
}

// Helper to generate init function for a module.
// The suffix `_hml_init` is intentionally in the compiler's internal namespace:
// the user namespace is `_mod<N>_<exported_name>`, so naming the module init
// `_mod<N>_init` collides with any module that exports a function named `init`.
// Users who export an identifier literally named `_hml_init` will still collide,
// but that's a reserved convention and unusual.
void codegen_module_init(CodegenContext *ctx, CompiledModule *module) {
    codegen_write(ctx, "// Module init: %s\n", module->absolute_path);
    codegen_write(ctx, "static int %s_hml_init_done = 0;\n", module->module_prefix);
    codegen_write(ctx, "static void %s_hml_init(void) {\n", module->module_prefix);
    codegen_indent_inc(ctx);
    codegen_writeln(ctx, "if (%s_hml_init_done) return;", module->module_prefix);
    codegen_writeln(ctx, "%s_hml_init_done = 1;", module->module_prefix);
    codegen_blank_line(ctx);

    // Save current module context
    CompiledModule *saved_module = ctx->current_module;
    ctx->current_module = module;

    // First call init functions of imported modules and re-export source modules
    for (int i = 0; i < module->num_statements; i++) {
        Stmt *stmt = module->statements[i];
        if (stmt->type == STMT_IMPORT) {
            char *import_path = stmt->as.import_stmt.module_path;
            char *resolved = resolve_module_path(ctx->module_cache->resolver, module->absolute_path, import_path);
            if (resolved) {
                CompiledModule *imported = module_get_cached(ctx->module_cache, resolved);
                if (imported) {
                    codegen_writeln(ctx, "%s_hml_init();", imported->module_prefix);
                }
                free(resolved);
            }
        } else if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_reexport) {
            char *reexport_path = stmt->as.export_stmt.module_path;
            char *resolved = resolve_module_path(ctx->module_cache->resolver, module->absolute_path, reexport_path);
            if (resolved) {
                CompiledModule *reexported = module_get_cached(ctx->module_cache, resolved);
                if (reexported) {
                    codegen_writeln(ctx, "%s_hml_init();", reexported->module_prefix);
                }
                free(resolved);
            }
        }
    }
    codegen_blank_line(ctx);

    // Generate code for each statement in the module
    for (int i = 0; i < module->num_statements; i++) {
        Stmt *stmt = module->statements[i];

        // Top-level let/const are emitted inline here (not via codegen_stmt),
        // so record their source line for runtime error messages. Other
        // statement kinds fall through to codegen_stmt, which does this itself.
        if (stmt->line > 0 && (stmt->type == STMT_LET || stmt->type == STMT_CONST) &&
            !(stmt->type == STMT_LET && stmt->as.let.value &&
              stmt->as.let.value->type == EXPR_FUNCTION)) {
            codegen_writeln(ctx, "hml_error_line = %d;", stmt->line);
        }

        // Skip imports (already handled above)
        if (stmt->type == STMT_IMPORT) {
            // Generate import bindings
            codegen_stmt(ctx, stmt);
            continue;
        }

        // Handle exports
        if (stmt->type == STMT_EXPORT) {
            codegen_stmt(ctx, stmt);
            continue;
        }

        // Check if it's a function definition
        char *name = NULL;
        Expr *func = NULL;
        if (stmt->type == STMT_LET && stmt->as.let.value &&
            stmt->as.let.value->type == EXPR_FUNCTION) {
            name = stmt->as.let.name;
            func = stmt->as.let.value;
        }

        if (name && func) {
            // Function definition - already declared as global, just initialize
            char mangled[CODEGEN_MANGLED_NAME_SIZE];
            snprintf(mangled, sizeof(mangled), "%s%s", module->module_prefix, name);
            codegen_module_function_value(ctx, mangled, name, func);
        } else if (stmt->type == STMT_LET && stmt->as.let.value) {
            // Non-function let statement - assign to module global
            char mangled[CODEGEN_MANGLED_NAME_SIZE];
            snprintf(mangled, sizeof(mangled), "%s%s", module->module_prefix, stmt->as.let.name);
            char *value = codegen_expr(ctx, stmt->as.let.value);

            // Handle type annotations (same as codegen_stmt for local variables)
            if (stmt->as.let.type_annotation) {
                if (stmt->as.let.type_annotation->kind == TYPE_ARRAY) {
                    // Typed array: let arr: array<type> = [...]
                    Type *elem_type = stmt->as.let.type_annotation->element_type;
                    if (elem_type && elem_type->kind == TYPE_CUSTOM_OBJECT && elem_type->type_name) {
                        const char *elem_builtin =
                            is_user_defined_type_name(ctx->type_ctx, elem_type->type_name)
                            ? NULL : builtin_type_name_to_hml_val(elem_type->type_name);
                        if (elem_builtin) {
                            codegen_writeln(ctx, "%s = hml_validate_typed_array(%s, %s);",
                                          mangled, value, elem_builtin);
                        } else {
                            // Validate each element against the registered object type so
                            // optional fields get auto-filled (parity with interpreter).
                            codegen_writeln(ctx, "%s = hml_validate_typed_array_object(%s, \"%s\");",
                                          mangled, value, elem_type->type_name);
                        }
                    } else {
                        const char *arr_type = elem_type ? type_kind_to_hml_val(elem_type->kind) : NULL;
                        if (!arr_type) arr_type = "HML_VAL_NULL";
                        codegen_writeln(ctx, "%s = hml_validate_typed_array(%s, %s);",
                                      mangled, value, arr_type);
                    }
                } else if (stmt->as.let.type_annotation->kind == TYPE_CUSTOM_OBJECT &&
                           stmt->as.let.type_annotation->type_name) {
                    const char *custom_name = stmt->as.let.type_annotation->type_name;
                    // Builtin identifier-lexed types (task/file/channel) validate
                    // as value types; user-defined types shadow them.
                    const char *builtin_val =
                        is_user_defined_type_name(ctx->type_ctx, custom_name)
                        ? NULL : builtin_type_name_to_hml_val(custom_name);
                    if (builtin_val) {
                        if (stmt->as.let.type_annotation->nullable) {
                            // Nullable annotation: skip conversion if value is null
                            codegen_writeln(ctx, "if (%s.type == HML_VAL_NULL) {", value);
                            codegen_writeln(ctx, "    %s = %s;", mangled, value);
                            codegen_writeln(ctx, "} else {");
                            codegen_writeln(ctx, "    %s = hml_convert_to_type(%s, %s);",
                                          mangled, value, builtin_val);
                            codegen_writeln(ctx, "}");
                        } else {
                            codegen_writeln(ctx, "%s = hml_convert_to_type(%s, %s);",
                                          mangled, value, builtin_val);
                        }
                    } else {
                        // Custom object type for duck typing
                        codegen_writeln(ctx, "%s = hml_validate_object_type(%s, \"%s\");",
                                      mangled, value, custom_name);
                    }
                } else {
                    // Primitive type annotation: let x: rune = 27;
                    // Convert value to the annotated type
                    const char *hml_type = type_kind_to_hml_val(stmt->as.let.type_annotation->kind);
                    if (hml_type) {
                        codegen_writeln(ctx, "%s = hml_convert_to_type(%s, %s);",
                                      mangled, value, hml_type);
                    } else {
                        codegen_writeln(ctx, "%s = %s;", mangled, value);
                    }
                }
            } else {
                codegen_writeln(ctx, "%s = %s;", mangled, value);
            }
            free(value);
        } else if (stmt->type == STMT_CONST && stmt->as.const_stmt.value) {
            // Const statement - assign to module global
            char mangled[CODEGEN_MANGLED_NAME_SIZE];
            snprintf(mangled, sizeof(mangled), "%s%s", module->module_prefix, stmt->as.const_stmt.name);
            char *value = codegen_expr(ctx, stmt->as.const_stmt.value);

            // Handle type annotations for const statements too
            if (stmt->as.const_stmt.type_annotation) {
                if (stmt->as.const_stmt.type_annotation->kind == TYPE_ARRAY) {
                    Type *elem_type = stmt->as.const_stmt.type_annotation->element_type;
                    if (elem_type && elem_type->kind == TYPE_CUSTOM_OBJECT && elem_type->type_name) {
                        const char *elem_builtin =
                            is_user_defined_type_name(ctx->type_ctx, elem_type->type_name)
                            ? NULL : builtin_type_name_to_hml_val(elem_type->type_name);
                        if (elem_builtin) {
                            codegen_writeln(ctx, "%s = hml_validate_typed_array(%s, %s);",
                                          mangled, value, elem_builtin);
                        } else {
                            codegen_writeln(ctx, "%s = hml_validate_typed_array_object(%s, \"%s\");",
                                          mangled, value, elem_type->type_name);
                        }
                    } else {
                        const char *arr_type = elem_type ? type_kind_to_hml_val(elem_type->kind) : NULL;
                        if (!arr_type) arr_type = "HML_VAL_NULL";
                        codegen_writeln(ctx, "%s = hml_validate_typed_array(%s, %s);",
                                      mangled, value, arr_type);
                    }
                } else if (stmt->as.const_stmt.type_annotation->kind == TYPE_CUSTOM_OBJECT &&
                           stmt->as.const_stmt.type_annotation->type_name) {
                    const char *custom_name = stmt->as.const_stmt.type_annotation->type_name;
                    // Builtin identifier-lexed types (task/file/channel) validate
                    // as value types; user-defined types shadow them.
                    const char *builtin_val =
                        is_user_defined_type_name(ctx->type_ctx, custom_name)
                        ? NULL : builtin_type_name_to_hml_val(custom_name);
                    if (builtin_val) {
                        if (stmt->as.const_stmt.type_annotation->nullable) {
                            // Nullable annotation: skip conversion if value is null
                            codegen_writeln(ctx, "if (%s.type == HML_VAL_NULL) {", value);
                            codegen_writeln(ctx, "    %s = %s;", mangled, value);
                            codegen_writeln(ctx, "} else {");
                            codegen_writeln(ctx, "    %s = hml_convert_to_type(%s, %s);",
                                          mangled, value, builtin_val);
                            codegen_writeln(ctx, "}");
                        } else {
                            codegen_writeln(ctx, "%s = hml_convert_to_type(%s, %s);",
                                          mangled, value, builtin_val);
                        }
                    } else {
                        codegen_writeln(ctx, "%s = hml_validate_object_type(%s, \"%s\");",
                                      mangled, value, custom_name);
                    }
                } else {
                    const char *hml_type = type_kind_to_hml_val(stmt->as.const_stmt.type_annotation->kind);
                    if (hml_type) {
                        codegen_writeln(ctx, "%s = hml_convert_to_type(%s, %s);",
                                      mangled, value, hml_type);
                    } else {
                        codegen_writeln(ctx, "%s = %s;", mangled, value);
                    }
                }
            } else {
                codegen_writeln(ctx, "%s = %s;", mangled, value);
            }
            free(value);
        } else {
            // Regular statement (import bindings, etc.)
            codegen_stmt(ctx, stmt);
        }
    }

    // Restore module context
    ctx->current_module = saved_module;

    codegen_indent_dec(ctx);
    codegen_write(ctx, "}\n\n");
}

// Helper to generate function declarations for a module
void codegen_module_funcs(CodegenContext *ctx, CompiledModule *module, MemBuffer *decl_buffer, MemBuffer *impl_buffer) {
    FILE *saved_output = ctx->output;
    CompiledModule *saved_module = ctx->current_module;
    ctx->current_module = module;

    for (int i = 0; i < module->num_statements; i++) {
        Stmt *stmt = module->statements[i];

        // Find function definitions (both exported and regular)
        const char *name = NULL;
        Expr *func = NULL;

        if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_declaration) {
            Stmt *decl = stmt->as.export_stmt.declaration;
            if (decl->type == STMT_LET && decl->as.let.value &&
                decl->as.let.value->type == EXPR_FUNCTION) {
                name = decl->as.let.name;
                func = decl->as.let.value;
            }
        } else if (stmt->type == STMT_LET && stmt->as.let.value &&
                   stmt->as.let.value->type == EXPR_FUNCTION) {
            name = stmt->as.let.name;
            func = stmt->as.let.value;
        }

        if (name && func) {
            // Extract annotations from the statement
            Annotation **annotations = NULL;
            int annotation_count = 0;
            if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_declaration) {
                Stmt *decl = stmt->as.export_stmt.declaration;
                if (decl->type == STMT_LET) {
                    annotations = decl->as.let.annotations;
                    annotation_count = decl->as.let.annotation_count;
                }
            } else if (stmt->type == STMT_LET) {
                annotations = stmt->as.let.annotations;
                annotation_count = stmt->as.let.annotation_count;
            }

            char mangled_fn[CODEGEN_MANGLED_NAME_SIZE];
            snprintf(mangled_fn, sizeof(mangled_fn), "%sfn_%s", module->module_prefix, name);

            // Generate forward declaration (no attributes in forward decl)
            ctx->output = decl_buffer->stream;
            codegen_write(ctx, "static HmlValue %s(HmlClosureEnv *_closure_env", mangled_fn);
            for (int j = 0; j < func->as.function.num_params; j++) {
                char *safe_param = codegen_sanitize_ident(func->as.function.param_names[j]);
                int is_ref = func->as.function.param_is_ref && func->as.function.param_is_ref[j];
                if (is_ref) {
                    codegen_write(ctx, ", HmlValue *%s", safe_param);
                } else {
                    codegen_write(ctx, ", HmlValue %s", safe_param);
                }
                free(safe_param);
            }
            if (func->as.function.rest_param) {
                char *safe_rest = codegen_sanitize_ident(func->as.function.rest_param);
                codegen_write(ctx, ", HmlValue %s", safe_rest);
                free(safe_rest);
            }
            codegen_write(ctx, ");\n");

            // Generate implementation with attributes
            ctx->output = impl_buffer->stream;
            codegen_emit_function_attributes(ctx, annotations, annotation_count);
            codegen_write(ctx, "static HmlValue %s(HmlClosureEnv *_closure_env", mangled_fn);
            for (int j = 0; j < func->as.function.num_params; j++) {
                char *safe_param = codegen_sanitize_ident(func->as.function.param_names[j]);
                int is_ref = func->as.function.param_is_ref && func->as.function.param_is_ref[j];
                if (is_ref) {
                    codegen_write(ctx, ", HmlValue *%s", safe_param);
                } else {
                    codegen_write(ctx, ", HmlValue %s", safe_param);
                }
                free(safe_param);
            }
            if (func->as.function.rest_param) {
                char *safe_rest = codegen_sanitize_ident(func->as.function.rest_param);
                codegen_write(ctx, ", HmlValue %s", safe_rest);
                free(safe_rest);
            }
            codegen_write(ctx, ") {\n");
            codegen_indent_inc(ctx);
            codegen_writeln(ctx, "(void)_closure_env;");

            // Save state and initialize for function body
            FuncGenState saved_state;
            funcgen_save_state(ctx, &saved_state);
            ctx->function_has_try = codegen_body_has_try(func->as.function.body);
            ctx->budget_max_allocs = get_budget_max_allocs(annotations, annotation_count);
            ctx->overflow_wrap = get_overflow_mode(annotations, annotation_count);

            // Add parameters (taking ownership), apply defaults, set up
            // shared env, and generate body
            funcgen_add_params(ctx, func);
            funcgen_retain_params(ctx, func);
            funcgen_apply_defaults(ctx, func);
            funcgen_convert_params(ctx, func);
            ctx->locals_body_start = ctx->num_locals;
            if (ctx->budget_max_allocs >= 0) {
                codegen_writeln(ctx, "uint64_t _hml_budget_start = hml_alloc_count_raw();");
            }
            codegen_emit_defer_prologue(ctx, func->as.function.body);
            funcgen_setup_shared_env(ctx, func, NULL);
            funcgen_generate_body(ctx, func);

            // Execute defers, release locals and owned params, and return
            codegen_defer_execute_all(ctx);
            codegen_emit_defer_exit(ctx);
            codegen_emit_local_cleanup(ctx, NULL);
            codegen_emit_param_cleanup(ctx);
            codegen_emit_budget_check(ctx, NULL);
            codegen_writeln(ctx, "return hml_val_null();");

            // Restore state
            funcgen_restore_state(ctx, &saved_state);

            codegen_indent_dec(ctx);
            codegen_write(ctx, "}\n\n");
        }
    }

    ctx->output = saved_output;
    ctx->current_module = saved_module;
}

// Helper to collect all extern fn statements recursively (including from block scopes).
// Each extern_fn is also stamped with the most-recent `import "lib.so"` library path
// in the same lexical module — this lets the wrapper bind against a per-library
// `_ffi_lib_<sanitized>` handle instead of one shared global (which used to clobber
// across libraries: load libsqlite3 then libcrypto, then sqlite3_open lookup goes
// to libcrypto, fails).
typedef struct ExternFnList {
    Stmt **stmts;
    char **lib_paths;       // Parallel to stmts. NULL if no preceding import_ffi.
    int count;
    int capacity;
} ExternFnList;

// All `import "lib"` paths in the program, including ones nested inside
// if/else platform gates (e.g. @stdlib/termios picks its libc per
// platform). Statement codegen emits `_ffi_lib_<sanitized> = hml_ffi_load`
// at every import site, so every imported library needs its global —
// even when no extern fn ends up associated with it.
typedef struct FfiImportList {
    char **paths;
    int count;
    int capacity;
} FfiImportList;

static void ffi_import_list_add(FfiImportList *list, const char *path) {
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->paths[i], path) == 0) {
            return;
        }
    }
    if (list->count >= list->capacity) {
        int new_cap = list->capacity == 0 ? 8 : list->capacity * 2;
        char **grown = realloc(list->paths, new_cap * sizeof(char *));
        if (!grown) {
            fprintf(stderr, "error: Failed to expand FFI import list\n");
            exit(1);
        }
        list->paths = grown;
        list->capacity = new_cap;
    }
    list->paths[list->count++] = strdup(path);
}

static void collect_ffi_imports_from_stmt(Stmt *stmt, FfiImportList *list) {
    if (!stmt) return;

    if (stmt->type == STMT_IMPORT_FFI) {
        ffi_import_list_add(list, stmt->as.import_ffi.library_path);
        return;
    }

    if (stmt->type == STMT_BLOCK) {
        for (int i = 0; i < stmt->as.block.count; i++) {
            collect_ffi_imports_from_stmt(stmt->as.block.statements[i], list);
        }
    } else if (stmt->type == STMT_IF) {
        collect_ffi_imports_from_stmt(stmt->as.if_stmt.then_branch, list);
        collect_ffi_imports_from_stmt(stmt->as.if_stmt.else_branch, list);
    } else if (stmt->type == STMT_WHILE) {
        collect_ffi_imports_from_stmt(stmt->as.while_stmt.body, list);
    } else if (stmt->type == STMT_FOR) {
        collect_ffi_imports_from_stmt(stmt->as.for_loop.body, list);
    } else if (stmt->type == STMT_FOR_IN) {
        collect_ffi_imports_from_stmt(stmt->as.for_in.body, list);
    } else if (stmt->type == STMT_TRY) {
        collect_ffi_imports_from_stmt(stmt->as.try_stmt.try_block, list);
        collect_ffi_imports_from_stmt(stmt->as.try_stmt.catch_block, list);
        collect_ffi_imports_from_stmt(stmt->as.try_stmt.finally_block, list);
    } else if (stmt->type == STMT_SWITCH) {
        for (int i = 0; i < stmt->as.switch_stmt.num_cases; i++) {
            collect_ffi_imports_from_stmt(stmt->as.switch_stmt.case_bodies[i], list);
        }
    } else if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_declaration) {
        collect_ffi_imports_from_stmt(stmt->as.export_stmt.declaration, list);
    }
}

static void collect_extern_fn_from_stmt(Stmt *stmt, const char **current_lib, ExternFnList *list);

static void collect_extern_fn_from_stmts(Stmt **stmts, int count, ExternFnList *list) {
    // Per-module scope: each module file resets its own current_lib so an
    // `import "x.so"` in module A doesn't influence extern_fn bindings in module B.
    const char *current_lib = NULL;
    for (int i = 0; i < count; i++) {
        collect_extern_fn_from_stmt(stmts[i], &current_lib, list);
    }
}

static void collect_extern_fn_from_stmt(Stmt *stmt, const char **current_lib, ExternFnList *list) {
    if (!stmt) return;

    if (stmt->type == STMT_IMPORT_FFI) {
        *current_lib = stmt->as.import_ffi.library_path;
        return;
    }

    if (stmt->type == STMT_EXTERN_FN) {
        // Check if already in list (avoid duplicates). Keep the first lib_path seen
        // — same name re-declared in another module shouldn't change which lib it binds.
        for (int i = 0; i < list->count; i++) {
            if (strcmp(list->stmts[i]->as.extern_fn.function_name,
                      stmt->as.extern_fn.function_name) == 0) {
                return;
            }
        }
        // Add to list
        if (list->count >= list->capacity) {
            int new_cap = list->capacity == 0 ? 16 : list->capacity * 2;
            Stmt **new_stmts = realloc(list->stmts, new_cap * sizeof(Stmt*));
            char **new_libs = realloc(list->lib_paths, new_cap * sizeof(char*));
            if (!new_stmts || !new_libs) {
                fprintf(stderr, "error: Failed to expand extern fn list\n");
                exit(1);
            }
            list->stmts = new_stmts;
            list->lib_paths = new_libs;
            list->capacity = new_cap;
        }
        list->stmts[list->count] = stmt;
        list->lib_paths[list->count] = (*current_lib) ? strdup(*current_lib) : NULL;
        list->count++;
        return;
    }

    // Recursively check block statements
    if (stmt->type == STMT_BLOCK) {
        for (int i = 0; i < stmt->as.block.count; i++) {
            collect_extern_fn_from_stmt(stmt->as.block.statements[i], current_lib, list);
        }
    } else if (stmt->type == STMT_IF) {
        collect_extern_fn_from_stmt(stmt->as.if_stmt.then_branch, current_lib, list);
        collect_extern_fn_from_stmt(stmt->as.if_stmt.else_branch, current_lib, list);
    } else if (stmt->type == STMT_WHILE) {
        collect_extern_fn_from_stmt(stmt->as.while_stmt.body, current_lib, list);
    } else if (stmt->type == STMT_FOR) {
        collect_extern_fn_from_stmt(stmt->as.for_loop.body, current_lib, list);
    } else if (stmt->type == STMT_FOR_IN) {
        collect_extern_fn_from_stmt(stmt->as.for_in.body, current_lib, list);
    } else if (stmt->type == STMT_TRY) {
        collect_extern_fn_from_stmt(stmt->as.try_stmt.try_block, current_lib, list);
        collect_extern_fn_from_stmt(stmt->as.try_stmt.catch_block, current_lib, list);
        collect_extern_fn_from_stmt(stmt->as.try_stmt.finally_block, current_lib, list);
    } else if (stmt->type == STMT_SWITCH) {
        for (int i = 0; i < stmt->as.switch_stmt.num_cases; i++) {
            collect_extern_fn_from_stmt(stmt->as.switch_stmt.case_bodies[i], current_lib, list);
        }
    } else if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_declaration) {
        // Handle export extern fn
        collect_extern_fn_from_stmt(stmt->as.export_stmt.declaration, current_lib, list);
    }
}

// Sanitize a library path into a C identifier suffix.
// "libsqlite3.so.0" -> "libsqlite3_so_0" ; "lib/foo-bar.so" -> "lib_foo_bar_so".
// Shared with codegen_stmt.c so the IMPORT_FFI emission and the wrapper agree.
void codegen_ffi_sanitize_libname(const char *path, char *out, size_t out_size) {
    if (out_size == 0) return;
    size_t j = 0;
    for (size_t i = 0; path[i] && j + 1 < out_size; i++) {
        char c = path[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_') {
            out[j++] = c;
        } else {
            // Collapse runs of non-identifier chars into a single underscore
            if (j > 0 && out[j-1] != '_') {
                out[j++] = '_';
            }
        }
    }
    // Trim trailing underscore for cleaner output (purely cosmetic)
    while (j > 0 && out[j-1] == '_') j--;
    out[j] = '\0';
}

// Helper to collect struct definitions used in FFI
typedef struct FFIStructInfo {
    char *name;
    Stmt *define_stmt;  // The STMT_DEFINE_OBJECT
} FFIStructInfo;

typedef struct FFIStructList {
    FFIStructInfo *structs;
    int count;
    int capacity;
} FFIStructList;

// Check if a struct name is already in the list
static int ffi_struct_list_contains(FFIStructList *list, const char *name) {
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->structs[i].name, name) == 0) return 1;
    }
    return 0;
}

// Add struct to list if not already present
static void ffi_struct_list_add(FFIStructList *list, const char *name, Stmt *define_stmt) {
    if (ffi_struct_list_contains(list, name)) return;
    if (list->count >= list->capacity) {
        int new_cap = list->capacity == 0 ? 8 : list->capacity * 2;
        FFIStructInfo *new_structs = realloc(list->structs, new_cap * sizeof(FFIStructInfo));
        if (!new_structs) {
            fprintf(stderr, "error: Failed to expand FFI struct list\n");
            exit(1);
        }
        list->structs = new_structs;
        list->capacity = new_cap;
    }
    char *dup_name = strdup(name);
    if (!dup_name) {
        fprintf(stderr, "error: Failed to allocate FFI struct name\n");
        exit(1);
    }
    list->structs[list->count].name = dup_name;
    list->structs[list->count].define_stmt = define_stmt;
    list->count++;
}

// Find a define statement by name in the statements array
static Stmt* find_define_stmt(Stmt **stmts, int count, const char *name) {
    for (int i = 0; i < count; i++) {
        if (stmts[i]->type == STMT_DEFINE_OBJECT) {
            if (strcmp(stmts[i]->as.define_object.name, name) == 0) {
                return stmts[i];
            }
        }
    }
    return NULL;
}

// Collect structs used in extern functions
static void collect_ffi_structs(Stmt **stmts, int stmt_count, ExternFnList *extern_fns, FFIStructList *struct_list) {
    for (int i = 0; i < extern_fns->count; i++) {
        Stmt *fn = extern_fns->stmts[i];
        // Check return type
        Type *ret_type = fn->as.extern_fn.return_type;
        if (ret_type && ret_type->kind == TYPE_CUSTOM_OBJECT && ret_type->type_name) {
            Stmt *def = find_define_stmt(stmts, stmt_count, ret_type->type_name);
            if (def) {
                ffi_struct_list_add(struct_list, ret_type->type_name, def);
            }
        }
        // Check param types
        for (int j = 0; j < fn->as.extern_fn.num_params; j++) {
            Type *param_type = fn->as.extern_fn.param_types[j];
            if (param_type && param_type->kind == TYPE_CUSTOM_OBJECT && param_type->type_name) {
                Stmt *def = find_define_stmt(stmts, stmt_count, param_type->type_name);
                if (def) {
                    ffi_struct_list_add(struct_list, param_type->type_name, def);
                }
            }
        }
    }
}

// Check if an extern function uses any struct types
static int extern_fn_uses_structs(Stmt *fn) {
    Type *ret_type = fn->as.extern_fn.return_type;
    if (ret_type && ret_type->kind == TYPE_CUSTOM_OBJECT) return 1;
    for (int j = 0; j < fn->as.extern_fn.num_params; j++) {
        Type *param_type = fn->as.extern_fn.param_types[j];
        if (param_type && param_type->kind == TYPE_CUSTOM_OBJECT) return 1;
    }
    return 0;
}

// String literals are distinct mutable values in Hemlock. Most can share
// immutable storage until an index write, but a value escaping into another
// binding or a container needs its own identity before that happens. The
// same analysis rules out folding enum namespaces that escape or are written.
// Names are conservative across scopes: shadowing can only disable a fast path.
typedef struct LiteralUse {
    Expr *expr;
    const char *binding;
    struct LiteralUse *next;
} LiteralUse;

#define USE_BUCKETS 256
struct LiteralAnalysis {
    ModuleCacheMap exposed;
    ModuleCacheMap enums;
    LiteralUse *uses[USE_BUCKETS];
    int may_write_strings;
};

static size_t use_bucket(Expr *expr) {
    return ((uintptr_t)expr >> 4) % USE_BUCKETS;
}

static void analyze_stmt(struct LiteralAnalysis *a, Stmt *s);

static void expose_name(struct LiteralAnalysis *a, const char *name) {
    if (name && module_cache_map_set(&a->exposed, name, a) < 0) {
        fprintf(stderr, "error: Out of memory recording name use\n");
        exit(1);
    }
}

// A binding can keep its literal until mutation if it never escapes.
// Other expression results either escape directly or are consumed here.
static void analyze_expr(struct LiteralAnalysis *a, Expr *e, int escapes, const char *binding) {
    if (!e) return;
    switch (e->type) {
        case EXPR_STRING:
            if (escapes) {
                size_t bucket = use_bucket(e);
                LiteralUse *use = hml_xmalloc(sizeof(*use));
                *use = (LiteralUse){e, binding, a->uses[bucket]};
                a->uses[bucket] = use;
            }
            break;
        case EXPR_IDENT:
            if (escapes) expose_name(a, e->as.ident.name);
            break;
        case EXPR_ASSIGN:
            expose_name(a, e->as.assign.name);
            analyze_expr(a, e->as.assign.value, 1, NULL);
            break;
        case EXPR_CALL: {
            Expr *fn = e->as.call.func;
            const char *name = fn->type == EXPR_IDENT ? fn->as.ident.name : NULL;
            int output = name && (!strcmp(name, "print") || !strcmp(name, "write") || !strcmp(name, "eprint"));
            if (fn->type == EXPR_GET_PROPERTY) {
                // byte_ptr() hands out a writable raw pointer. Also consider
                // method receivers exposed: an object method can mutate self.
                if (!strcmp(fn->as.get_property.property, "byte_ptr")) a->may_write_strings = 1;
                analyze_expr(a, fn->as.get_property.object, 1, NULL);
            } else {
                analyze_expr(a, fn, 1, NULL);
            }
            for (int i = 0; i < e->as.call.num_args; i++)
                analyze_expr(a, e->as.call.args[i], !output, NULL);
            break;
        }
        case EXPR_FUNCTION:
            if (e->as.function.param_defaults) {
                for (int i = 0; i < e->as.function.num_params; i++)
                    analyze_expr(a, e->as.function.param_defaults[i], 1, NULL);
            }
            analyze_stmt(a, e->as.function.body);
            break;
        case EXPR_INDEX_ASSIGN: {
            a->may_write_strings = 1;
            // A simple string variable can detach through its own slot.
            // A nested receiver or enum namespace cannot.
            Expr *obj = e->as.index_assign.object;
            int expose = obj->type != EXPR_IDENT || module_cache_map_get(&a->enums, obj->as.ident.name);
            analyze_expr(a, obj, expose, NULL);
            analyze_expr(a, e->as.index_assign.index, 0, NULL);
            analyze_expr(a, e->as.index_assign.value, 1, NULL);
            break;
        }
        case EXPR_SET_PROPERTY:
            analyze_expr(a, e->as.set_property.object, 1, NULL);
            analyze_expr(a, e->as.set_property.value, 1, NULL);
            break;
        case EXPR_GET_PROPERTY: analyze_expr(a, e->as.get_property.object, 0, NULL); break;
        case EXPR_INDEX:
            analyze_expr(a, e->as.index.object, 0, NULL);
            analyze_expr(a, e->as.index.index, 0, NULL);
            break;
        case EXPR_ARRAY_LITERAL:
            for (int i = 0; i < e->as.array_literal.num_elements; i++)
                analyze_expr(a, e->as.array_literal.elements[i], 1, NULL);
            break;
        case EXPR_OBJECT_LITERAL:
            for (int i = 0; i < e->as.object_literal.num_fields; i++)
                analyze_expr(a, e->as.object_literal.field_values[i], 1, NULL);
            break;
        case EXPR_BINARY:
            analyze_expr(a, e->as.binary.left, 0, NULL);
            analyze_expr(a, e->as.binary.right, 0, NULL);
            break;
        case EXPR_UNARY: analyze_expr(a, e->as.unary.operand, 0, NULL); break;
        case EXPR_TERNARY:
            analyze_expr(a, e->as.ternary.condition, 0, NULL);
            analyze_expr(a, e->as.ternary.true_expr, escapes, binding);
            analyze_expr(a, e->as.ternary.false_expr, escapes, binding);
            break;
        case EXPR_NULL_COALESCE:
            analyze_expr(a, e->as.null_coalesce.left, escapes, binding);
            analyze_expr(a, e->as.null_coalesce.right, escapes, binding);
            break;
        case EXPR_OPTIONAL_CHAIN:
            if (e->as.optional_chain.property && !strcmp(e->as.optional_chain.property, "byte_ptr"))
                a->may_write_strings = 1;
            analyze_expr(a, e->as.optional_chain.object, 1, NULL);
            analyze_expr(a, e->as.optional_chain.index, 0, NULL);
            for (int i = 0; i < e->as.optional_chain.num_args; i++)
                analyze_expr(a, e->as.optional_chain.args[i], 1, NULL);
            break;
        case EXPR_MATCH:
            analyze_expr(a, e->as.match_expr.scrutinee, 1, NULL);
            for (int i = 0; i < e->as.match_expr.num_arms; i++) {
                analyze_expr(a, e->as.match_expr.arms[i].guard, 0, NULL);
                analyze_expr(a, e->as.match_expr.arms[i].body, escapes, binding);
            }
            break;
        case EXPR_AWAIT: analyze_expr(a, e->as.await_expr.awaited_expr, 1, NULL); break;
        case EXPR_STRING_INTERPOLATION:
            for (int i = 0; i < e->as.string_interpolation.num_parts; i++)
                analyze_expr(a, e->as.string_interpolation.expr_parts[i], 0, NULL);
            break;
        case EXPR_PREFIX_INC: case EXPR_PREFIX_DEC: case EXPR_POSTFIX_INC: case EXPR_POSTFIX_DEC: {
            Expr *operand = e->type == EXPR_PREFIX_INC ? e->as.prefix_inc.operand :
                            e->type == EXPR_PREFIX_DEC ? e->as.prefix_dec.operand :
                            e->type == EXPR_POSTFIX_INC ? e->as.postfix_inc.operand : e->as.postfix_dec.operand;
            if (operand->type == EXPR_GET_PROPERTY) operand = operand->as.get_property.object;
            analyze_expr(a, operand, 1, NULL);
            break;
        }
        default: break;
    }
}

static void analyze_stmt(struct LiteralAnalysis *a, Stmt *s) {
    if (!s) return;
    switch (s->type) {
        case STMT_LET: analyze_expr(a, s->as.let.value, 1, s->as.let.name); break;
        case STMT_CONST: analyze_expr(a, s->as.const_stmt.value, 1, s->as.const_stmt.name); break;
        case STMT_EXPR: analyze_expr(a, s->as.expr, 0, NULL); break;
        case STMT_RETURN: analyze_expr(a, s->as.return_stmt.value, 1, NULL); break;
        case STMT_THROW: analyze_expr(a, s->as.throw_stmt.value, 1, NULL); break;
        case STMT_DEFER: analyze_expr(a, s->as.defer_stmt.call, 0, NULL); break;
        case STMT_IF:
            analyze_expr(a, s->as.if_stmt.condition, 0, NULL);
            analyze_stmt(a, s->as.if_stmt.then_branch);
            analyze_stmt(a, s->as.if_stmt.else_branch);
            break;
        case STMT_WHILE:
            analyze_expr(a, s->as.while_stmt.condition, 0, NULL);
            analyze_stmt(a, s->as.while_stmt.body);
            break;
        case STMT_LOOP: analyze_stmt(a, s->as.loop_stmt.body); break;
        case STMT_FOR:
            analyze_stmt(a, s->as.for_loop.initializer);
            analyze_expr(a, s->as.for_loop.condition, 0, NULL);
            analyze_expr(a, s->as.for_loop.increment, 0, NULL);
            analyze_stmt(a, s->as.for_loop.body);
            break;
        case STMT_FOR_IN:
            analyze_expr(a, s->as.for_in.iterable, 1, NULL);
            analyze_stmt(a, s->as.for_in.body);
            break;
        case STMT_BLOCK:
            for (int i = 0; i < s->as.block.count; i++) analyze_stmt(a, s->as.block.statements[i]);
            break;
        case STMT_TRY:
            analyze_stmt(a, s->as.try_stmt.try_block);
            analyze_stmt(a, s->as.try_stmt.catch_block);
            analyze_stmt(a, s->as.try_stmt.finally_block);
            break;
        case STMT_SWITCH:
            analyze_expr(a, s->as.switch_stmt.expr, 0, NULL);
            for (int i = 0; i < s->as.switch_stmt.num_cases; i++) {
                analyze_expr(a, s->as.switch_stmt.case_values[i], 0, NULL);
                analyze_stmt(a, s->as.switch_stmt.case_bodies[i]);
            }
            break;
        case STMT_ENUM:
            for (int i = 0; i < s->as.enum_decl.num_variants; i++)
                analyze_expr(a, s->as.enum_decl.variant_values[i], 0, NULL);
            break;
        case STMT_DEFINE_OBJECT:
            if (s->as.define_object.field_defaults)
                for (int i = 0; i < s->as.define_object.num_fields; i++)
                    analyze_expr(a, s->as.define_object.field_defaults[i], 1, NULL);
            if (s->as.define_object.method_defaults)
                for (int i = 0; i < s->as.define_object.num_methods; i++)
                    analyze_expr(a, s->as.define_object.method_defaults[i], 1, NULL);
            break;
        case STMT_EXPORT: {
            Stmt *decl = s->as.export_stmt.declaration;
            analyze_stmt(a, decl);
            if (decl && decl->type == STMT_LET) expose_name(a, decl->as.let.name);
            if (decl && decl->type == STMT_CONST) expose_name(a, decl->as.const_stmt.name);
            for (int i = 0; i < s->as.export_stmt.num_exports; i++) expose_name(a, s->as.export_stmt.export_names[i]);
            break;
        }
        // FFI string parameters expose a char * to the callee.
        case STMT_EXTERN_FN: case STMT_IMPORT_FFI: a->may_write_strings = 1; break;
        default: break;
    }
}

int codegen_literal_needs_copy(CodegenContext *ctx, Expr *expr) {
    struct LiteralAnalysis *a = ctx->literal_analysis;
    if (!a || !a->may_write_strings) return 0;
    for (LiteralUse *u = a->uses[use_bucket(expr)]; u; u = u->next) {
        if (u->expr == expr) return !u->binding || module_cache_map_get(&a->exposed, u->binding) != NULL;
    }
    return 0;
}

Stmt *codegen_constant_enum(CodegenContext *ctx, const char *name) {
    struct LiteralAnalysis *a = ctx->literal_analysis;
    if (!a || ctx->current_module || codegen_is_shadow(ctx, name) ||
        codegen_is_func_param(ctx, name) || codegen_is_block_local(ctx, name) ||
        module_cache_map_get(&a->exposed, name)) return NULL;
    return module_cache_map_get(&a->enums, name);
}

void codegen_program(CodegenContext *ctx, Stmt **stmts, int stmt_count) {
    // Multi-pass approach:
    // 1. First pass through imports to compile all modules
    // 2. Generate named function bodies to a buffer to collect closures
    // 3. Output header + all forward declarations (functions + closures)
    // 4. Output module global variables and init functions
    // 5. Output closure implementations
    // 6. Output named function implementations
    // 7. Output main function

    // First pass: compile all imported modules
    if (ctx->module_cache) {
        for (int i = 0; i < stmt_count; i++) {
            if (stmts[i]->type == STMT_IMPORT) {
                char *import_path = stmts[i]->as.import_stmt.module_path;
                char *resolved = resolve_module_path(ctx->module_cache->resolver, NULL, import_path);
                if (resolved) {
                    module_compile(ctx, resolved);
                    free(resolved);
                }
            }
        }
    }

    struct LiteralAnalysis analysis = {0};
    ctx->literal_analysis = &analysis;
    module_cache_map_init(&analysis.exposed);
    module_cache_map_init(&analysis.enums);
    for (int i = 0; i < stmt_count; i++) {
        if (stmts[i]->type == STMT_ENUM)
            module_cache_map_set(&analysis.enums, stmts[i]->as.enum_decl.name, stmts[i]);
    }
    for (int i = 0; i < stmt_count; i++) analyze_stmt(&analysis, stmts[i]);
    if (ctx->module_cache) {
        for (CompiledModule *m = ctx->module_cache->modules; m; m = m->next)
            for (int i = 0; i < m->num_statements; i++) analyze_stmt(&analysis, m->statements[i]);
    }

    // In-memory buffers for code generation (faster than tmpfile)
    MemBuffer *func_buffer = membuf_new();
    MemBuffer *main_buffer = membuf_new();
    MemBuffer *module_decl_buffer = membuf_new();
    MemBuffer *module_impl_buffer = membuf_new();
    MemBuffer *module_init_buffer = membuf_new();
    FILE *saved_output = ctx->output;

    // Pre-pass: Collect all main file variable names BEFORE generating code
    // This ensures codegen_is_main_var() works during main() body generation
    // Always add 'args' as a main var (built-in global for command-line arguments)
    codegen_add_main_var(ctx, "args");
    for (int i = 0; i < stmt_count; i++) {
        Stmt *stmt = stmts[i];
        // Unwrap export statements
        if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_declaration && stmt->as.export_stmt.declaration) {
            stmt = stmt->as.export_stmt.declaration;
        }

        char *name;
        Expr *func;
        if (is_function_def(stmt, &name, &func)) {
            int fn_overflow_wrap = (stmt->type == STMT_LET)
                ? get_overflow_mode(stmt->as.let.annotations, stmt->as.let.annotation_count) : 0;
            codegen_add_main_var(ctx, name);
            codegen_add_main_func(ctx, name, func->as.function.num_params, func->as.function.rest_param != NULL, func->as.function.param_is_ref, func, fn_overflow_wrap);  // Also track as function definition with param count, rest param, ref params, and AST for inlining
            if (stmt->type == STMT_LET &&
                get_budget_max_allocs(stmt->as.let.annotations, stmt->as.let.annotation_count) >= 0 &&
                ctx->num_main_funcs > 0) {
                ctx->main_func_inlinable[ctx->num_main_funcs - 1] = 0;
            }
        } else if (stmt->type == STMT_CONST) {
            codegen_add_main_var(ctx, stmt->as.const_stmt.name);
            codegen_add_const(ctx, stmt->as.const_stmt.name);
        } else if (stmt->type == STMT_LET) {
            codegen_add_main_var(ctx, stmt->as.let.name);
        } else if (stmt->type == STMT_ENUM) {
            codegen_add_main_var(ctx, stmt->as.enum_decl.name);
        } else if (stmt->type == STMT_IMPORT && stmt->as.import_stmt.is_namespace &&
                   stmt->as.import_stmt.namespace_name != NULL) {
            // Track namespace imports as main vars so they get _main_ prefix
            // (star imports without namespace don't need this)
            codegen_add_main_var(ctx, stmt->as.import_stmt.namespace_name);
        }
    }

    // Pre-pass: Collect import bindings for main file function call resolution
    if (ctx->module_cache) {
        for (int i = 0; i < stmt_count; i++) {
            if (stmts[i]->type == STMT_IMPORT) {
                Stmt *import_stmt = stmts[i];
                char *import_path = import_stmt->as.import_stmt.module_path;
                char *resolved = resolve_module_path(ctx->module_cache->resolver, NULL, import_path);
                if (resolved) {
                    CompiledModule *mod = module_get_cached(ctx->module_cache, resolved);
                    if (mod) {
                        int is_time_mod = codegen_path_is_time_module(resolved);
                        if (import_stmt->as.import_stmt.is_namespace && is_time_mod) {
                            ctx->deps.asyncify = 1;
                        }
                        // Add import bindings for named imports
                        if (!import_stmt->as.import_stmt.is_namespace) {
                            for (int j = 0; j < import_stmt->as.import_stmt.num_imports; j++) {
                                const char *import_name = import_stmt->as.import_stmt.import_names[j];
                                if (is_time_mod && strcmp(import_name, "sleep") == 0) {
                                    ctx->deps.asyncify = 1;
                                }
                                const char *alias = import_stmt->as.import_stmt.import_aliases[j];
                                const char *local_name = alias ? alias : import_name;
                                // Look up export to get function info
                                ExportedSymbol *exp = module_find_export(mod, import_name);
                                int is_function = exp ? exp->is_function : 0;
                                int num_params = exp ? exp->num_params : 0;
                                int has_rest = exp ? exp->has_rest : 0;
                                int is_extern = module_is_extern_fn(mod, import_name);
                                // For re-exported symbols, the mangled name belongs to
                                // a different module; extract the real prefix from it.
                                const char *use_prefix = mod->module_prefix;
                                char re_prefix[CODEGEN_MANGLED_NAME_SIZE];
                                if (exp && strncmp(exp->mangled_name, mod->module_prefix,
                                            strlen(mod->module_prefix)) != 0) {
                                    size_t name_len = strlen(exp->name);
                                    size_t mangled_len = strlen(exp->mangled_name);
                                    if (mangled_len > name_len) {
                                        size_t prefix_len = mangled_len - name_len;
                                        if (prefix_len < sizeof(re_prefix)) {
                                            memcpy(re_prefix, exp->mangled_name, prefix_len);
                                            re_prefix[prefix_len] = '\0';
                                            use_prefix = re_prefix;
                                        }
                                    }
                                }
                                codegen_add_main_import(ctx, local_name, import_name, use_prefix, is_function, num_params, is_extern, has_rest);
                            }
                        }
                    }
                    free(resolved);
                }
            }
        }
    }

    // Pre-pass: Collect extern functions for FFI (need this before main() generation for struct registration)
    ExternFnList all_extern_fns = {NULL, NULL, 0, 0};
    collect_extern_fn_from_stmts(stmts, stmt_count, &all_extern_fns);
    if (ctx->module_cache) {
        CompiledModule *mod = ctx->module_cache->modules;
        while (mod) {
            collect_extern_fn_from_stmts(mod->statements, mod->num_statements, &all_extern_fns);
            mod = mod->next;
        }
    }

    // Pre-pass: Collect struct types used in extern functions for FFI struct support
    FFIStructList ffi_structs = {NULL, 0, 0};
    collect_ffi_structs(stmts, stmt_count, &all_extern_fns, &ffi_structs);

    // Register extern fn names so call sites can distinguish them from
    // undefined functions (extern calls go through generated hml_fn_ wrappers)
    for (int i = 0; i < all_extern_fns.count; i++) {
        codegen_add_extern_fn(ctx, all_extern_fns.stmts[i]->as.extern_fn.function_name);
    }

    // Generate module functions first (to collect closures)
    if (ctx->module_cache) {
        CompiledModule *mod = ctx->module_cache->modules;
        while (mod) {
            codegen_module_funcs(ctx, mod, module_decl_buffer, module_impl_buffer);
            mod = mod->next;
        }
    }

    // Module init bodies (a module's top-level statements) go to a buffer here
    // for the same reason: they run through codegen and so can register
    // closures, and every closure has to exist before the closure pass below
    // emits implementations and forward declarations.
    //
    // These used to be generated at the very end, writing straight to the
    // output. An anonymous function in a module's top-level initializer -
    // `export let handlers = { on_get: fn(p) { ... } };` - was therefore
    // registered after the closure pass had already run, so the reference to
    // hml_fn_anon_N was emitted with nothing declaring or defining it, and
    // the build failed with "'hml_fn_anon_N' undeclared" in generated C.
    if (ctx->module_cache && ctx->module_cache->modules) {
        FILE *saved_output = ctx->output;
        ctx->output = module_init_buffer->stream;
        CompiledModule *mod = ctx->module_cache->modules;
        while (mod) {
            codegen_module_init(ctx, mod);
            mod = mod->next;
        }
        ctx->output = saved_output;
    }

    // Pass 1: Generate named function bodies to buffer (this collects closures)
    ctx->output = func_buffer->stream;
    for (int i = 0; i < stmt_count; i++) {
        char *name;
        Expr *func;
        if (is_function_def(stmts[i], &name, &func)) {
            // Extract annotations from the statement
            Annotation **annotations = NULL;
            int annotation_count = 0;
            if (stmts[i]->type == STMT_LET) {
                annotations = stmts[i]->as.let.annotations;
                annotation_count = stmts[i]->as.let.annotation_count;
            } else if (stmts[i]->type == STMT_EXPORT && stmts[i]->as.export_stmt.is_declaration &&
                       stmts[i]->as.export_stmt.declaration->type == STMT_LET) {
                annotations = stmts[i]->as.export_stmt.declaration->as.let.annotations;
                annotation_count = stmts[i]->as.export_stmt.declaration->as.let.annotation_count;
            }
            int is_export = (stmts[i]->type == STMT_EXPORT);
            codegen_function_decl(ctx, func, name, annotations, annotation_count, is_export);
        }
    }

    // Pass 2: Generate main function body to buffer (this collects more closures)
    ctx->output = main_buffer->stream;
    codegen_write(ctx, "int main(int argc, char **argv) {\n");
    codegen_indent_inc(ctx);
    codegen_writeln(ctx, "hml_runtime_init(argc, argv);");

    // Register source context so runtime errors can print "[file:line] msg"
    // plus the offending source line + caret, matching the interpreter.
    if (ctx->source_code && ctx->source_file) {
        char *esc_file = codegen_escape_string(ctx->source_file);
        char *esc_src = codegen_escape_string(ctx->source_code);
        if (esc_file && esc_src) {
            codegen_writeln(ctx, "hml_set_source(\"%s\", \"%s\");", esc_file, esc_src);
        }
        free(esc_file);
        free(esc_src);
    }

    // Initialize sandbox if enabled
    if (ctx->sandbox_flags != 0) {
        if (ctx->sandbox_root) {
            char *esc_root = codegen_escape_string(ctx->sandbox_root);
            codegen_writeln(ctx, "hml_sandbox_init(%d, \"%s\");", ctx->sandbox_flags, esc_root ? esc_root : "");
            free(esc_root);
        } else {
            codegen_writeln(ctx, "hml_sandbox_init(%d, NULL);", ctx->sandbox_flags);
        }
    }
    codegen_blank_line(ctx);

    // Initialize global args array from command-line arguments
    // args is a static global (_main_args) so it's accessible from all functions
    codegen_writeln(ctx, "_main_args = hml_get_args();");
    codegen_add_local(ctx, "args");
    codegen_blank_line(ctx);

    // Initialize imported modules
    if (ctx->module_cache) {
        for (int i = 0; i < stmt_count; i++) {
            if (stmts[i]->type == STMT_IMPORT) {
                char *import_path = stmts[i]->as.import_stmt.module_path;
                char *resolved = resolve_module_path(ctx->module_cache->resolver, NULL, import_path);
                if (resolved) {
                    CompiledModule *mod = module_get_cached(ctx->module_cache, resolved);
                    if (mod) {
                        codegen_writeln(ctx, "%s_hml_init();", mod->module_prefix);
                    }
                    free(resolved);
                }
            }
        }
        codegen_blank_line(ctx);
    }

    // Register FFI struct types (for extern functions that use struct params/returns)
    if (ffi_structs.count > 0) {
        codegen_writeln(ctx, "// Register FFI struct types");
        for (int i = 0; i < ffi_structs.count; i++) {
            Stmt *def = ffi_structs.structs[i].define_stmt;
            const char *struct_name = ffi_structs.structs[i].name;
            int num_fields = def->as.define_object.num_fields;

            // Generate field names array
            codegen_writeln(ctx, "{");
            ctx->indent++;
            codegen_writeln(ctx, "static const char *_ffi_struct_%s_names[%d] = {", struct_name, num_fields > 0 ? num_fields : 1);
            for (int j = 0; j < num_fields; j++) {
                codegen_writeln(ctx, "    \"%s\"%s", def->as.define_object.field_names[j], j < num_fields - 1 ? "," : "");
            }
            codegen_writeln(ctx, "};");

            // Generate field types array
            codegen_writeln(ctx, "static HmlFFIType _ffi_struct_%s_types[%d] = {", struct_name, num_fields > 0 ? num_fields : 1);
            for (int j = 0; j < num_fields; j++) {
                Type *ftype = def->as.define_object.field_types[j];
                const char *type_str = ftype ? type_kind_to_ffi_type(ftype->kind) : "HML_FFI_I32";
                codegen_writeln(ctx, "    %s%s", type_str, j < num_fields - 1 ? "," : "");
            }
            codegen_writeln(ctx, "};");

            // Register the struct
            codegen_writeln(ctx, "hml_ffi_register_struct(\"%s\", _ffi_struct_%s_names, _ffi_struct_%s_types, %d);",
                          struct_name, struct_name, struct_name, num_fields);
            ctx->indent--;
            codegen_writeln(ctx, "}");
        }
        codegen_blank_line(ctx);
    }

    // Initialize top-level function variables (they're static globals now)
    // First pass: add all function names as "locals" for codegen tracking
    for (int i = 0; i < stmt_count; i++) {
        char *name;
        Expr *func;
        if (is_function_def(stmts[i], &name, &func)) {
            codegen_add_local(ctx, name);
        }
    }
    codegen_blank_line(ctx);

    // Generate all statements
    for (int i = 0; i < stmt_count; i++) {
        Stmt *stmt = stmts[i];
        // Unwrap export statements to handle their embedded declarations
        if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_declaration && stmt->as.export_stmt.declaration) {
            stmt = stmt->as.export_stmt.declaration;
        }

        char *name;
        Expr *func;
        if (is_function_def(stmt, &name, &func)) {
            // Function definitions: assign function value to static global
            // Use _main_ prefix to avoid C name conflicts (e.g., kill, exit, fork)
            char *value = codegen_expr_with_binding(ctx, func, name);
            if (stmt->type == STMT_LET && stmt->as.let.annotation_count > 0 &&
                ctx->closures && ctx->closures->func_expr == func) {
                ctx->closures->budget_max_allocs =
                    get_budget_max_allocs(stmt->as.let.annotations, stmt->as.let.annotation_count);
                ctx->closures->overflow_wrap = get_overflow_mode(stmt->as.let.annotations, stmt->as.let.annotation_count);
            }
            codegen_writeln(ctx, "_main_%s = %s;", name, value);
            free(value);
        } else if (stmt->type == STMT_CONST) {
            // Top-level const: assign to static global instead of declaring local
            // Use _main_ prefix to avoid C name conflicts
            if (stmt->as.const_stmt.value) {
                if (stmt->line > 0) codegen_writeln(ctx, "hml_error_line = %d;", stmt->line);
                char *value = codegen_expr(ctx, stmt->as.const_stmt.value);
                size_t mlen = strlen(stmt->as.const_stmt.name) + 8;
                char *main_target = malloc(mlen);
                snprintf(main_target, mlen, "_main_%s", stmt->as.const_stmt.name);
                codegen_emit_typed_init(ctx, main_target, value, stmt->as.const_stmt.type_annotation, 0);
                free(main_target);
                free(value);
            } else {
                codegen_writeln(ctx, "_main_%s = hml_val_null();", stmt->as.const_stmt.name);
            }
        } else if (stmt->type == STMT_LET) {
            // Top-level let (non-function): assign to static global instead of declaring local
            // Use _main_ prefix to avoid C name conflicts
            // Record primitive annotations so reassignments enforce them
            {
                const char *annot_hml_type = codegen_annot_primitive_name(stmt->as.let.type_annotation);
                if (annot_hml_type) {
                    codegen_set_main_annot(ctx, stmt->as.let.name, annot_hml_type);
                }
                if (stmt->as.let.type_annotation &&
                    stmt->as.let.type_annotation->kind == TYPE_ARRAY &&
                    stmt->as.let.type_annotation->element_type) {
                    int et = codegen_type_to_unboxed_prim(stmt->as.let.type_annotation->element_type);
                    if (et != CHECKED_UNKNOWN) {
                        codegen_set_main_array_elem_type(ctx, stmt->as.let.name, et);
                    }
                }
            }
            if (stmt->as.let.value) {
                if (stmt->line > 0) codegen_writeln(ctx, "hml_error_line = %d;", stmt->line);
                char *value = codegen_expr(ctx, stmt->as.let.value);
                // Check if there's a custom object type annotation (for duck typing)
                // But first check if it's a type alias - if so, use the resolved type
                int is_type_alias = 0;
                CheckedType *resolved_type = NULL;
                if (stmt->as.let.type_annotation &&
                    stmt->as.let.type_annotation->kind == TYPE_CUSTOM_OBJECT &&
                    stmt->as.let.type_annotation->type_name &&
                    ctx->type_ctx) {
                    TypeAliasDef *alias = type_check_lookup_type_alias(ctx->type_ctx, stmt->as.let.type_annotation->type_name);
                    if (alias && alias->aliased_type) {
                        is_type_alias = 1;
                        resolved_type = alias->aliased_type;
                    }
                }
                if (is_type_alias && resolved_type) {
                    // Type alias resolved - generate type check for the underlying type
                    const char *hml_type = NULL;
                    int handled = 0;
                    switch (resolved_type->kind) {
                        case CHECKED_I8: hml_type = "HML_VAL_I8"; break;
                        case CHECKED_I16: hml_type = "HML_VAL_I16"; break;
                        case CHECKED_I32: hml_type = "HML_VAL_I32"; break;
                        case CHECKED_I64: hml_type = "HML_VAL_I64"; break;
                        case CHECKED_U8: hml_type = "HML_VAL_U8"; break;
                        case CHECKED_U16: hml_type = "HML_VAL_U16"; break;
                        case CHECKED_U32: hml_type = "HML_VAL_U32"; break;
                        case CHECKED_U64: hml_type = "HML_VAL_U64"; break;
                        case CHECKED_F32: hml_type = "HML_VAL_F32"; break;
                        case CHECKED_F64: hml_type = "HML_VAL_F64"; break;
                        case CHECKED_BOOL: hml_type = "HML_VAL_BOOL"; break;
                        case CHECKED_STRING: hml_type = "HML_VAL_STRING"; break;
                        case CHECKED_RUNE: hml_type = "HML_VAL_RUNE"; break;
                        case CHECKED_PTR: hml_type = "HML_VAL_PTR"; break;
                        case CHECKED_BUFFER: hml_type = "HML_VAL_BUFFER"; break;
                        case CHECKED_NULL: hml_type = "HML_VAL_NULL"; break;
                        case CHECKED_FUNCTION: hml_type = "HML_VAL_FUNCTION"; break;
                        case CHECKED_ARRAY: hml_type = "HML_VAL_ARRAY"; break;
                        case CHECKED_OBJECT: hml_type = "HML_VAL_OBJECT"; break;
                        case CHECKED_TASK: hml_type = "HML_VAL_TASK"; break;
                        case CHECKED_FILE: hml_type = "HML_VAL_FILE"; break;
                        case CHECKED_CHANNEL: hml_type = "HML_VAL_CHANNEL"; break;
                        case CHECKED_CUSTOM:
                            // Custom type alias - validate as object type
                            if (resolved_type->type_name) {
                                codegen_writeln(ctx, "_main_%s = hml_validate_object_type(%s, \"%s\");",
                                              stmt->as.let.name, value, resolved_type->type_name);
                                handled = 1;
                            }
                            break;
                        default:
                            hml_type = NULL;
                            break;
                    }
                    if (hml_type) {
                        codegen_writeln(ctx, "_main_%s = hml_convert_to_type(%s, %s);",
                                      stmt->as.let.name, value, hml_type);
                    } else if (!handled) {
                        // No specific type check needed, just assign
                        codegen_writeln(ctx, "_main_%s = %s;", stmt->as.let.name, value);
                    }
                } else if (stmt->as.let.type_annotation &&
                    stmt->as.let.type_annotation->kind == TYPE_CUSTOM_OBJECT &&
                    stmt->as.let.type_annotation->type_name) {
                    const char *custom_name = stmt->as.let.type_annotation->type_name;
                    // Builtin identifier-lexed types (task/file/channel) validate
                    // as value types; user-defined types shadow them.
                    const char *builtin_val =
                        is_user_defined_type_name(ctx->type_ctx, custom_name)
                        ? NULL : builtin_type_name_to_hml_val(custom_name);
                    // Check if this is an enum type (use enum validation) or object type
                    int is_enum = 0;
                    if (!builtin_val && ctx->type_ctx) {
                        EnumDef *enum_def = type_check_lookup_enum(ctx->type_ctx,
                            custom_name);
                        is_enum = (enum_def != NULL);
                    }
                    if (builtin_val) {
                        if (stmt->as.let.type_annotation->nullable) {
                            // Nullable annotation: skip conversion if value is null
                            codegen_writeln(ctx, "if (%s.type == HML_VAL_NULL) {", value);
                            codegen_writeln(ctx, "    _main_%s = %s;", stmt->as.let.name, value);
                            codegen_writeln(ctx, "} else {");
                            codegen_writeln(ctx, "    _main_%s = hml_convert_to_type(%s, %s);",
                                          stmt->as.let.name, value, builtin_val);
                            codegen_writeln(ctx, "}");
                        } else {
                            codegen_writeln(ctx, "_main_%s = hml_convert_to_type(%s, %s);",
                                          stmt->as.let.name, value, builtin_val);
                        }
                    } else if (is_enum) {
                        codegen_writeln(ctx, "_main_%s = hml_validate_enum_value(%s, \"%s\");",
                                      stmt->as.let.name, value, custom_name);
                    } else {
                        codegen_writeln(ctx, "_main_%s = hml_validate_object_type(%s, \"%s\");",
                                      stmt->as.let.name, value, custom_name);
                    }
                } else if (stmt->as.let.type_annotation &&
                           stmt->as.let.type_annotation->kind == TYPE_COMPOUND) {
                    // Compound type: validate against each constituent type
                    Type *compound = stmt->as.let.type_annotation;
                    codegen_writeln(ctx, "_main_%s = %s;", stmt->as.let.name, value);
                    for (int k = 0; k < compound->num_compound_types; k++) {
                        Type *constituent = compound->compound_types[k];
                        if (constituent->kind == TYPE_CUSTOM_OBJECT && constituent->type_name) {
                            codegen_writeln(ctx, "_main_%s = hml_validate_object_type(_main_%s, \"%s\");",
                                          stmt->as.let.name, stmt->as.let.name, constituent->type_name);
                        }
                    }
                } else if (stmt->as.let.type_annotation) {
                    // Handle type annotations
                    if (stmt->as.let.type_annotation->kind == TYPE_ARRAY) {
                        // Typed array: let arr: array<type> = [...]
                        Type *elem_type = stmt->as.let.type_annotation->element_type;
                        if (elem_type && elem_type->kind == TYPE_CUSTOM_OBJECT && elem_type->type_name) {
                            const char *elem_builtin =
                                is_user_defined_type_name(ctx->type_ctx, elem_type->type_name)
                                ? NULL : builtin_type_name_to_hml_val(elem_type->type_name);
                            if (elem_builtin) {
                                codegen_writeln(ctx, "_main_%s = hml_validate_typed_array(%s, %s);",
                                              stmt->as.let.name, value, elem_builtin);
                            } else {
                                codegen_writeln(ctx, "_main_%s = hml_validate_typed_array_object(%s, \"%s\");",
                                              stmt->as.let.name, value, elem_type->type_name);
                            }
                        } else {
                            const char *arr_type = elem_type ? type_kind_to_hml_val(elem_type->kind) : NULL;
                            if (!arr_type) arr_type = "HML_VAL_NULL";
                            codegen_writeln(ctx, "_main_%s = hml_validate_typed_array(%s, %s);",
                                          stmt->as.let.name, value, arr_type);
                        }
                    } else {
                        // Primitive type annotation: let x: i64 = 0;
                        const char *hml_type = type_kind_to_hml_val(stmt->as.let.type_annotation->kind);
                        if (hml_type) {
                            if (stmt->as.let.type_annotation->nullable) {
                                // Nullable annotation: skip conversion if value is null
                                codegen_writeln(ctx, "if (%s.type == HML_VAL_NULL) {", value);
                                codegen_writeln(ctx, "    _main_%s = %s;", stmt->as.let.name, value);
                                codegen_writeln(ctx, "} else {");
                                codegen_writeln(ctx, "    _main_%s = hml_convert_to_type(%s, %s);",
                                              stmt->as.let.name, value, hml_type);
                                codegen_writeln(ctx, "}");
                            } else {
                                codegen_writeln(ctx, "_main_%s = hml_convert_to_type(%s, %s);",
                                              stmt->as.let.name, value, hml_type);
                            }
                        } else {
                            codegen_writeln(ctx, "_main_%s = %s;", stmt->as.let.name, value);
                        }
                    }
                } else {
                    codegen_writeln(ctx, "_main_%s = %s;", stmt->as.let.name, value);
                }
                free(value);
            } else {
                codegen_writeln(ctx, "_main_%s = hml_val_null();", stmt->as.let.name);
            }
        } else {
            codegen_stmt(ctx, stmts[i]);  // Use original statement for non-unwrapped cases
        }
    }

    // Execute top-level defers BEFORE releasing top-level static variables,
    // so deferred calls can still reference top-level bindings and imports.
    codegen_blank_line(ctx);
    codegen_writeln(ctx, "// Execute top-level defers before releasing statics");
    codegen_writeln(ctx, "hml_defer_execute_all();");

    // Clean up static global variables before runtime cleanup.
    // Build an array of pointers to all statics, then break circular
    // references (self-referential closures) before releasing them.
    codegen_blank_line(ctx);
    codegen_writeln(ctx, "// Release top-level and module static variables");
    codegen_writeln(ctx, "{");
    codegen_indent_inc(ctx);
    codegen_writeln(ctx, "HmlValue *_statics[] = {");
    int total_statics = 0;
    for (int i = 0; i < ctx->num_main_vars; i++) {
        codegen_writeln(ctx, "    &_main_%s,", ctx->main_vars[i]);
        total_statics++;
    }
    if (ctx->module_cache && ctx->module_cache->modules) {
        CompiledModule *mod = ctx->module_cache->modules;
        while (mod) {
            for (int i = 0; i < mod->num_exports; i++) {
                if (strncmp(mod->exports[i].mangled_name, mod->module_prefix,
                            strlen(mod->module_prefix)) != 0) {
                    continue;
                }
                codegen_writeln(ctx, "    &%s,", mod->exports[i].mangled_name);
                total_statics++;
            }
            for (int i = 0; i < mod->num_statements; i++) {
                Stmt *stmt = mod->statements[i];
                if (stmt->type == STMT_EXPORT) continue;
                if (stmt->type == STMT_IMPORT && stmt->as.import_stmt.is_namespace &&
                    stmt->as.import_stmt.namespace_name != NULL) {
                    codegen_writeln(ctx, "    &%s%s,",
                                    mod->module_prefix, stmt->as.import_stmt.namespace_name);
                    total_statics++;
                }
                if (stmt->type == STMT_CONST) {
                    if (module_find_export(mod, stmt->as.const_stmt.name)) continue;
                    codegen_writeln(ctx, "    &%s%s,",
                                    mod->module_prefix, stmt->as.const_stmt.name);
                    total_statics++;
                }
                if (stmt->type == STMT_LET) {
                    if (module_find_export(mod, stmt->as.let.name)) continue;
                    codegen_writeln(ctx, "    &%s%s,",
                                    mod->module_prefix, stmt->as.let.name);
                    total_statics++;
                }
            }
            mod = mod->next;
        }
    }
    codegen_writeln(ctx, "};");
    codegen_writeln(ctx, "hml_break_cycles(_statics, %d);", total_statics);
    codegen_writeln(ctx, "hml_release_statics(_statics, %d);", total_statics);
    codegen_indent_dec(ctx);
    codegen_writeln(ctx, "}");

    codegen_blank_line(ctx);
    codegen_writeln(ctx, "hml_runtime_cleanup();");
    codegen_writeln(ctx, "return 0;");
    codegen_indent_dec(ctx);
    codegen_write(ctx, "}\n");

    // Now output everything in the correct order
    ctx->output = saved_output;

    // Header
    codegen_write(ctx, "/*\n");
    codegen_write(ctx, " * Generated by Hemlock Compiler\n");
    codegen_write(ctx, " */\n\n");

    if (ctx->target_wasm) {
        codegen_write(ctx, "#define __HEMLOCK_WASM__ 1\n");
        codegen_write(ctx, "#include \"hemlock_runtime.h\"\n");
        codegen_write(ctx, "#include <setjmp.h>\n");
        codegen_write(ctx, "#include <string.h>\n");
        codegen_write(ctx, "#include <math.h>\n");
        codegen_write(ctx, "#include <emscripten.h>\n\n");
        // Signal constants still needed for enum values, but signals are stubbed
        codegen_write(ctx, "// Signal constants (stubbed in WASM)\n");
    } else {
        codegen_write(ctx, "#include \"hemlock_runtime.h\"\n");
        codegen_write(ctx, "#include <setjmp.h>\n");
        codegen_write(ctx, "#include <string.h>\n");
        codegen_write(ctx, "#include <math.h>\n");
        codegen_write(ctx, "#include <signal.h>\n");
        // Windows (MinGW): winsock/mmap/poll come from hemlock_platform.h
        codegen_write(ctx, "#ifdef _WIN32\n");
        codegen_write(ctx, "#include \"hemlock_platform.h\"\n");
        codegen_write(ctx, "#else\n");
        codegen_write(ctx, "#include <sys/socket.h>\n");
        codegen_write(ctx, "#include <sys/un.h>\n");
        codegen_write(ctx, "#include <netinet/in.h>\n");
        codegen_write(ctx, "#include <arpa/inet.h>\n");
        codegen_write(ctx, "#include <poll.h>\n");
        codegen_write(ctx, "#include <sys/mman.h>\n");
        codegen_write(ctx, "#endif\n\n");
        codegen_write(ctx, "// Signal constants\n");
    }

    codegen_write(ctx, "#define SIGINT_VAL 2\n");
    codegen_write(ctx, "#define SIGTERM_VAL 15\n");
    codegen_write(ctx, "#define SIGHUP_VAL 1\n");
    codegen_write(ctx, "#define SIGQUIT_VAL 3\n");
    codegen_write(ctx, "#define SIGABRT_VAL 6\n");
    codegen_write(ctx, "#define SIGUSR1_VAL 10\n");
    codegen_write(ctx, "#define SIGUSR2_VAL 12\n");
    codegen_write(ctx, "#define SIGALRM_VAL 14\n");
    codegen_write(ctx, "#define SIGCHLD_VAL 17\n");
    codegen_write(ctx, "#define SIGPIPE_VAL 13\n");
    codegen_write(ctx, "#define SIGCONT_VAL 18\n");
    codegen_write(ctx, "#define SIGSTOP_VAL 19\n");
    codegen_write(ctx, "#define SIGTSTP_VAL 20\n\n");

    // FFI: Global library handle and function pointer declarations
    // (all_extern_fns and ffi_structs already collected in pre-pass).
    // Imports are collected recursively — platform-gated imports inside
    // if/else (e.g. @stdlib/termios) still need their handle globals.
    FfiImportList all_ffi_imports = {NULL, 0, 0};
    for (int i = 0; i < stmt_count; i++) {
        collect_ffi_imports_from_stmt(stmts[i], &all_ffi_imports);
    }
    if (ctx->module_cache) {
        CompiledModule *mod = ctx->module_cache->modules;
        while (mod) {
            for (int i = 0; i < mod->num_statements; i++) {
                collect_ffi_imports_from_stmt(mod->statements[i], &all_ffi_imports);
            }
            mod = mod->next;
        }
    }
    int has_ffi = all_ffi_imports.count > 0 || all_extern_fns.count > 0;
    if (has_ffi) {
        if (ctx->target_wasm) {
            // FFI is not available in WASM - emit warning comment
            codegen_write(ctx, "// WARNING: FFI is not available in WASM target.\n");
            codegen_write(ctx, "// extern fn declarations will panic at runtime.\n\n");
        }
        codegen_write(ctx, "// FFI globals (one handle per imported library — never share)\n");

        // Emit one `_ffi_lib_<sanitized>` per unique library path (deduped),
        // covering every import site plus the extern-fn associations.
        // Also keep a fallback `_ffi_lib_default` for any extern_fn that
        // somehow has no preceding import_ffi (preserves prior behavior of
        // failing-at-call rather than failing-at-codegen).
        char sanitized[256];
        char **emitted = NULL;
        int num_emitted = 0;
        int has_default = 0;
        int total_libs = all_ffi_imports.count + all_extern_fns.count;
        for (int i = 0; i < total_libs; i++) {
            const char *lib = i < all_ffi_imports.count
                ? all_ffi_imports.paths[i]
                : all_extern_fns.lib_paths[i - all_ffi_imports.count];
            if (!lib) {
                if (!has_default) {
                    codegen_write(ctx, "static HmlValue _ffi_lib_default = {0};\n");
                    has_default = 1;
                }
                continue;
            }
            codegen_ffi_sanitize_libname(lib, sanitized, sizeof(sanitized));
            int dup = 0;
            for (int k = 0; k < num_emitted; k++) {
                if (strcmp(emitted[k], sanitized) == 0) { dup = 1; break; }
            }
            if (dup) continue;
            emitted = realloc(emitted, (num_emitted + 1) * sizeof(char*));
            emitted[num_emitted++] = strdup(sanitized);
            codegen_write(ctx, "static HmlValue _ffi_lib_%s = {0};\n", sanitized);
        }
        for (int k = 0; k < num_emitted; k++) free(emitted[k]);
        free(emitted);

        for (int i = 0; i < all_extern_fns.count; i++) {
            codegen_write(ctx, "static void *_ffi_ptr_%s = NULL;\n",
                        all_extern_fns.stmts[i]->as.extern_fn.function_name);
        }
        codegen_write(ctx, "\n");
    }

    // Track declared static globals to avoid C redefinition errors
    // (when Hemlock code redeclares a variable - that's a semantic error caught elsewhere)
    char **declared_statics = NULL;
    int num_declared_statics = 0;
    int declared_statics_capacity = 0;

    // Helper macro to check if variable was already declared
    #define IS_STATIC_DECLARED(name) ({ \
        int found = 0; \
        for (int j = 0; j < num_declared_statics; j++) { \
            if (strcmp(declared_statics[j], (name)) == 0) { found = 1; break; } \
        } \
        found; \
    })
    #define ADD_STATIC_DECLARED(name) do { \
        if (num_declared_statics >= declared_statics_capacity) { \
            int _new_cap = declared_statics_capacity == 0 ? 16 : declared_statics_capacity * 2; \
            char **_new_statics = realloc(declared_statics, _new_cap * sizeof(char*)); \
            if (!_new_statics) { fprintf(stderr, "error: Failed to expand statics list\n"); exit(1); } \
            declared_statics = _new_statics; \
            declared_statics_capacity = _new_cap; \
        } \
        declared_statics[num_declared_statics++] = strdup(name); \
    } while(0)

    // Static global for built-in 'args' array (command-line arguments)
    codegen_write(ctx, "// Built-in globals\n");
    codegen_write(ctx, "static HmlValue _main_args = {0};\n\n");
    ADD_STATIC_DECLARED("args");

    // Static globals for top-level function variables (so closures can access them)
    // Use _main_ prefix to avoid C name conflicts (e.g., kill, exit, fork)
    // Note: main_vars are already collected in the pre-pass above
    int has_toplevel_funcs = 0;
    for (int i = 0; i < stmt_count; i++) {
        char *name;
        Expr *func;
        if (is_function_def(stmts[i], &name, &func)) {
            if (!IS_STATIC_DECLARED(name)) {
                if (!has_toplevel_funcs) {
                    codegen_write(ctx, "// Top-level function variables (static for closure access)\n");
                    has_toplevel_funcs = 1;
                }
                codegen_write(ctx, "static HmlValue _main_%s = {0};\n", name);
                ADD_STATIC_DECLARED(name);
            }
        }
    }
    if (has_toplevel_funcs) {
        codegen_write(ctx, "\n");
    }

    // Static globals for top-level const and let declarations (so functions can access them)
    // Use _main_ prefix to avoid C name conflicts
    // Note: main_vars are already collected in the pre-pass above
    int has_toplevel_vars = 0;
    for (int i = 0; i < stmt_count; i++) {
        Stmt *stmt = stmts[i];
        // Unwrap export statements
        if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_declaration && stmt->as.export_stmt.declaration) {
            stmt = stmt->as.export_stmt.declaration;
        }

        if (stmt->type == STMT_CONST) {
            if (!IS_STATIC_DECLARED(stmt->as.const_stmt.name)) {
                if (!has_toplevel_vars) {
                    codegen_write(ctx, "// Top-level variables (static for function access)\n");
                    has_toplevel_vars = 1;
                }
                codegen_write(ctx, "static HmlValue _main_%s = {0};\n", stmt->as.const_stmt.name);
                ADD_STATIC_DECLARED(stmt->as.const_stmt.name);
            }
        } else if (stmt->type == STMT_LET) {
            // Check if this is NOT a function definition (those are handled above)
            char *name;
            Expr *func;
            if (!is_function_def(stmt, &name, &func)) {
                if (!IS_STATIC_DECLARED(stmt->as.let.name)) {
                    if (!has_toplevel_vars) {
                        codegen_write(ctx, "// Top-level variables (static for function access)\n");
                        has_toplevel_vars = 1;
                    }
                    codegen_write(ctx, "static HmlValue _main_%s = {0};\n", stmt->as.let.name);
                    ADD_STATIC_DECLARED(stmt->as.let.name);
                }
            }
        }
    }
    if (has_toplevel_vars) {
        codegen_write(ctx, "\n");
    }

    // Static globals for top-level enum declarations (so functions can access them)
    int has_toplevel_enums = 0;
    for (int i = 0; i < stmt_count; i++) {
        Stmt *stmt = stmts[i];
        // Unwrap export statements
        if (stmt->type == STMT_EXPORT && stmt->as.export_stmt.is_declaration && stmt->as.export_stmt.declaration) {
            stmt = stmt->as.export_stmt.declaration;
        }

        if (stmt->type == STMT_ENUM) {
            if (!IS_STATIC_DECLARED(stmt->as.enum_decl.name)) {
                if (!has_toplevel_enums) {
                    codegen_write(ctx, "// Top-level enum declarations (static for function access)\n");
                    has_toplevel_enums = 1;
                }
                codegen_write(ctx, "static HmlValue _main_%s = {0};\n", stmt->as.enum_decl.name);
                ADD_STATIC_DECLARED(stmt->as.enum_decl.name);
            }
        }
    }
    if (has_toplevel_enums) {
        codegen_write(ctx, "\n");
    }

    // Static globals for namespace imports in main file (import * as name)
    // Note: star imports (import * from) have namespace_name=NULL and don't need static vars
    int has_namespace_imports = 0;
    for (int i = 0; i < stmt_count; i++) {
        Stmt *stmt = stmts[i];
        if (stmt->type == STMT_IMPORT && stmt->as.import_stmt.is_namespace &&
            stmt->as.import_stmt.namespace_name != NULL) {
            if (!IS_STATIC_DECLARED(stmt->as.import_stmt.namespace_name)) {
                if (!has_namespace_imports) {
                    codegen_write(ctx, "// Namespace import variables (static for function access)\n");
                    has_namespace_imports = 1;
                }
                codegen_write(ctx, "static HmlValue _main_%s = {0};\n", stmt->as.import_stmt.namespace_name);
                ADD_STATIC_DECLARED(stmt->as.import_stmt.namespace_name);
            }
        }
    }
    if (has_namespace_imports) {
        codegen_write(ctx, "\n");
    }

    // Clean up helper macros and memory
    #undef IS_STATIC_DECLARED
    #undef ADD_STATIC_DECLARED
    for (int j = 0; j < num_declared_statics; j++) {
        free(declared_statics[j]);
    }
    free(declared_statics);

    // Generate closure implementations to a buffer first (this may create nested closures)
    MemBuffer *closure_buffer = membuf_new();
    FILE *saved_for_closures = ctx->output;
    ctx->output = closure_buffer->stream;

    // Iteratively generate closures until no new ones are created
    // This handles nested closures (functions inside functions)
    ClosureInfo *processed_tail = NULL;
    while (ctx->closures != processed_tail) {
        ClosureInfo *c = ctx->closures;
        while (c != processed_tail) {
            // Find the last one before processed_tail to process in order
            ClosureInfo *to_process = c;
            while (to_process->next != processed_tail) {
                to_process = to_process->next;
            }
            codegen_closure_impl(ctx, to_process);
            if (processed_tail == NULL) {
                processed_tail = to_process;
            } else {
                // Move processed_tail backward
                ClosureInfo *prev = ctx->closures;
                while (prev->next != processed_tail) {
                    prev = prev->next;
                }
                processed_tail = prev;
            }
            // Re-check from start in case new closures were prepended
            c = ctx->closures;
        }
    }
    ctx->output = saved_for_closures;

    // No more expressions will be generated after the last nested closure.
    codegen_emit_string_literals(ctx);
    for (int i = 0; i < USE_BUCKETS; i++) {
        LiteralUse *use = analysis.uses[i];
        while (use) {
            LiteralUse *next = use->next;
            free(use);
            use = next;
        }
    }
    module_cache_map_free(&analysis.exposed);
    module_cache_map_free(&analysis.enums);
    ctx->literal_analysis = NULL;

    // Now generate forward declarations for ALL closures (including nested ones)
    if (ctx->closures) {
        codegen_write(ctx, "// Closure forward declarations\n");
        ClosureInfo *c = ctx->closures;
        while (c) {
            Expr *func = c->func_expr;
            codegen_write(ctx, "static HmlValue %s(HmlClosureEnv *_closure_env", c->func_name);
            for (int i = 0; i < func->as.function.num_params; i++) {
                char *safe_param = codegen_sanitize_ident(func->as.function.param_names[i]);
                int is_ref = func->as.function.param_is_ref && func->as.function.param_is_ref[i];
                if (is_ref) {
                    codegen_write(ctx, ", HmlValue *%s", safe_param);
                } else {
                    codegen_write(ctx, ", HmlValue %s", safe_param);
                }
                free(safe_param);
            }
            // Add rest param to forward declaration
            if (func->as.function.rest_param) {
                char *safe_rest = codegen_sanitize_ident(func->as.function.rest_param);
                codegen_write(ctx, ", HmlValue %s", safe_rest);
                free(safe_rest);
            }
            codegen_write(ctx, ");\n");
            c = c->next;
        }
        codegen_write(ctx, "\n");
    }

    // Module global variables and forward declarations
    if (ctx->module_cache && ctx->module_cache->modules) {
        codegen_write(ctx, "// Module global variables\n");
        CompiledModule *mod = ctx->module_cache->modules;
        while (mod) {
            // Generate global variable for each export
            for (int i = 0; i < mod->num_exports; i++) {
                // Skip re-exports (mangled name belongs to another module,
                // already declared when that module was processed)
                if (strncmp(mod->exports[i].mangled_name, mod->module_prefix,
                            strlen(mod->module_prefix)) != 0) {
                    continue;
                }
                codegen_write(ctx, "static HmlValue %s = {0};\n", mod->exports[i].mangled_name);
            }
            // Also generate global variables for non-exported (private) variables
            for (int i = 0; i < mod->num_statements; i++) {
                Stmt *stmt = mod->statements[i];
                // Skip exports (already handled above)
                if (stmt->type == STMT_EXPORT) continue;
                // Check if it's a namespace import (import * as name)
                // Star imports (import * from) have namespace_name=NULL and don't need static vars
                if (stmt->type == STMT_IMPORT && stmt->as.import_stmt.is_namespace &&
                    stmt->as.import_stmt.namespace_name != NULL) {
                    codegen_write(ctx, "static HmlValue %s%s = {0};\n",
                                mod->module_prefix, stmt->as.import_stmt.namespace_name);
                }
                // Check if it's a private const
                if (stmt->type == STMT_CONST) {
                    // Skip if already in exports (to avoid duplicate declaration)
                    if (module_find_export(mod, stmt->as.const_stmt.name)) continue;
                    codegen_write(ctx, "static HmlValue %s%s = {0};\n",
                                mod->module_prefix, stmt->as.const_stmt.name);
                }
                // Check if it's a private let (function or not)
                if (stmt->type == STMT_LET) {
                    // Skip if already in exports (to avoid duplicate declaration)
                    if (module_find_export(mod, stmt->as.let.name)) continue;
                    codegen_write(ctx, "static HmlValue %s%s = {0};\n",
                                mod->module_prefix, stmt->as.let.name);
                }
            }
            mod = mod->next;
        }
        codegen_write(ctx, "\n");

        // Module function forward declarations (from buffer)
        codegen_write(ctx, "// Module function forward declarations\n");
        membuf_flush_to(module_decl_buffer, ctx->output);
        codegen_write(ctx, "\n");

        // Module init function forward declarations
        codegen_write(ctx, "// Module init function declarations\n");
        mod = ctx->module_cache->modules;
        while (mod) {
            codegen_write(ctx, "static void %s_hml_init(void);\n", mod->module_prefix);
            mod = mod->next;
        }
        codegen_write(ctx, "\n");
    }

    // Forward declarations for named functions
    codegen_write(ctx, "// Named function forward declarations\n");
    for (int i = 0; i < stmt_count; i++) {
        char *name;
        Expr *func;
        if (is_function_def(stmts[i], &name, &func)) {
            // For WASM, mark exported functions with EMSCRIPTEN_KEEPALIVE
            if (ctx->target_wasm && stmts[i]->type == STMT_EXPORT) {
                codegen_write(ctx, "EMSCRIPTEN_KEEPALIVE ");
            } else {
                codegen_write(ctx, "static ");
            }
            // All functions use closure env as first param for uniform calling convention
            codegen_write(ctx, "HmlValue hml_fn_%s(HmlClosureEnv *_closure_env", name);
            for (int j = 0; j < func->as.function.num_params; j++) {
                char *safe_param = codegen_sanitize_ident(func->as.function.param_names[j]);
                int is_ref = func->as.function.param_is_ref && func->as.function.param_is_ref[j];
                if (is_ref) {
                    codegen_write(ctx, ", HmlValue *%s", safe_param);
                } else {
                    codegen_write(ctx, ", HmlValue %s", safe_param);
                }
                free(safe_param);
            }
            // Add rest param to forward declaration
            if (func->as.function.rest_param) {
                char *safe_rest = codegen_sanitize_ident(func->as.function.rest_param);
                codegen_write(ctx, ", HmlValue %s", safe_rest);
                free(safe_rest);
            }
            codegen_write(ctx, ");\n");
        }
    }
    // Forward declarations for extern functions (including from block scopes)
    for (int i = 0; i < all_extern_fns.count; i++) {
        const char *fn_name = all_extern_fns.stmts[i]->as.extern_fn.function_name;
        int num_params = all_extern_fns.stmts[i]->as.extern_fn.num_params;
        codegen_write(ctx, "HmlValue hml_fn_%s(HmlClosureEnv *_closure_env", fn_name);
        for (int j = 0; j < num_params; j++) {
            codegen_write(ctx, ", HmlValue _arg%d", j);
        }
        codegen_write(ctx, ");\n");
    }
    codegen_write(ctx, "\n");

    // Output closure implementations from buffer
    if (ctx->closures) {
        codegen_write(ctx, "// Closure implementations\n");
        membuf_flush_to(closure_buffer, ctx->output);
    }
    membuf_free(closure_buffer);

    // FFI extern function wrapper implementations (including from block scopes)
    for (int i = 0; i < all_extern_fns.count; i++) {
        Stmt *stmt = all_extern_fns.stmts[i];
        const char *fn_name = stmt->as.extern_fn.function_name;
        int num_params = stmt->as.extern_fn.num_params;
        Type *return_type = stmt->as.extern_fn.return_type;
        int uses_structs = extern_fn_uses_structs(stmt);

        // Pick the per-library handle this fn was declared against. Falls
        // back to `_ffi_lib_default` for the (degenerate) extern_fn-with-no-import
        // case so we keep the legacy "fail at first call" diagnostic.
        const char *fn_lib = all_extern_fns.lib_paths[i];
        char fn_lib_sanitized[256];
        if (fn_lib) {
            codegen_ffi_sanitize_libname(fn_lib, fn_lib_sanitized, sizeof(fn_lib_sanitized));
        } else {
            snprintf(fn_lib_sanitized, sizeof(fn_lib_sanitized), "default");
        }

        codegen_write(ctx, "// FFI wrapper for %s (lib: %s)\n", fn_name,
                      fn_lib ? fn_lib : "<none>");
        codegen_write(ctx, "HmlValue hml_fn_%s(HmlClosureEnv *_env", fn_name);
        for (int j = 0; j < num_params; j++) {
            codegen_write(ctx, ", HmlValue _arg%d", j);
        }
        codegen_write(ctx, ") {\n");
        codegen_write(ctx, "    (void)_env;\n");
        codegen_write(ctx, "    if (!_ffi_ptr_%s) {\n", fn_name);
        codegen_write(ctx, "        _ffi_ptr_%s = hml_ffi_sym(_ffi_lib_%s, \"%s\");\n",
                      fn_name, fn_lib_sanitized, fn_name);
        codegen_write(ctx, "        if (!_ffi_ptr_%s) {\n", fn_name);
        codegen_write(ctx, "            hml_runtime_error(\"FFI function '%%s' not found in library\", \"%s\");\n", fn_name);
        codegen_write(ctx, "        }\n");
        codegen_write(ctx, "    }\n");
        codegen_write(ctx, "    HmlFFIType _types[%d];\n", num_params + 1);

        // Return type
        const char *ret_str = return_type ? type_kind_to_ffi_type(return_type->kind) : "HML_FFI_VOID";
        codegen_write(ctx, "    _types[0] = %s;\n", ret_str);

        // Parameter types
        for (int j = 0; j < num_params; j++) {
            Type *ptype = stmt->as.extern_fn.param_types[j];
            const char *type_str = ptype ? type_kind_to_ffi_type(ptype->kind) : "HML_FFI_I32";
            codegen_write(ctx, "    _types[%d] = %s;\n", j + 1, type_str);
        }

        // Generate struct names array if using structs
        if (uses_structs) {
            codegen_write(ctx, "    static const char *_struct_names[%d] = {\n", num_params + 1);
            // Return type struct name
            if (return_type && return_type->kind == TYPE_CUSTOM_OBJECT && return_type->type_name) {
                codegen_write(ctx, "        \"%s\"", return_type->type_name);
            } else {
                codegen_write(ctx, "        NULL");
            }
            // Param struct names
            for (int j = 0; j < num_params; j++) {
                Type *ptype = stmt->as.extern_fn.param_types[j];
                if (ptype && ptype->kind == TYPE_CUSTOM_OBJECT && ptype->type_name) {
                    codegen_write(ctx, ",\n        \"%s\"", ptype->type_name);
                } else {
                    codegen_write(ctx, ",\n        NULL");
                }
            }
            codegen_write(ctx, "\n    };\n");
        }

        if (num_params > 0) {
            codegen_write(ctx, "    HmlValue _args[%d];\n", num_params);
            for (int j = 0; j < num_params; j++) {
                codegen_write(ctx, "    _args[%d] = _arg%d;\n", j, j);
            }
            if (uses_structs) {
                codegen_write(ctx, "    return hml_ffi_call_with_structs(_ffi_ptr_%s, _args, %d, _types, _struct_names);\n", fn_name, num_params);
            } else {
                codegen_write(ctx, "    return hml_ffi_call(_ffi_ptr_%s, _args, %d, _types);\n", fn_name, num_params);
            }
        } else {
            if (uses_structs) {
                codegen_write(ctx, "    return hml_ffi_call_with_structs(_ffi_ptr_%s, NULL, 0, _types, _struct_names);\n", fn_name);
            } else {
                codegen_write(ctx, "    return hml_ffi_call(_ffi_ptr_%s, NULL, 0, _types);\n", fn_name);
            }
        }
        codegen_write(ctx, "}\n\n");
    }
    // Free the FFI import list, extern fn list, and struct list
    for (int i = 0; i < all_ffi_imports.count; i++) {
        free(all_ffi_imports.paths[i]);
    }
    free(all_ffi_imports.paths);
    free(all_extern_fns.stmts);
    for (int i = 0; i < ffi_structs.count; i++) {
        free(ffi_structs.structs[i].name);
    }
    free(ffi_structs.structs);

    // Module function implementations (from buffer)
    if (ctx->module_cache && ctx->module_cache->modules) {
        codegen_write(ctx, "// Module function implementations\n");
        membuf_flush_to(module_impl_buffer, ctx->output);

        // Module init function implementations (from buffer)
        codegen_write(ctx, "// Module init functions\n");
        membuf_flush_to(module_init_buffer, ctx->output);
    }
    membuf_free(module_decl_buffer);
    membuf_free(module_impl_buffer);
    membuf_free(module_init_buffer);

    // Named function implementations (from buffer)
    codegen_write(ctx, "// Named function implementations\n");
    membuf_flush_to(func_buffer, ctx->output);
    membuf_free(func_buffer);

    // Main function (from buffer)
    membuf_flush_to(main_buffer, ctx->output);
    membuf_free(main_buffer);
}
