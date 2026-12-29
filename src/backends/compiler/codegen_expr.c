/*
 * Hemlock Code Generator - Expression Code Generation
 *
 * Handles code generation for all expression types.
 *
 * This file has been refactored to reduce size:
 * - EXPR_IDENT handling is in codegen_expr_ident.c
 */

#include "codegen_internal.h"
#include "codegen_expr_internal.h"

// Both direct calls and first-class builtin references pull in the
// corresponding archive member, including references inside imports.
static void note_builtin_deps(CodegenContext *ctx, Expr *expr) {
    if (!expr || expr->type != EXPR_IDENT) return;
    const char *name = expr->as.ident.name;
    if (name[0] != '_' || name[1] != '_') return;
    name += 2;
    if (!strncmp(name, "lws_", 4)) ctx->deps.http = 1;
    if (!strncmp(name, "zlib_", 5) || !strncmp(name, "gzip_", 5) ||
        !strncmp(name, "ecdsa_", 6) || !strcmp(name, "sha1") ||
        !strcmp(name, "sha256") || !strcmp(name, "sha512") ||
        !strcmp(name, "md5") || !strcmp(name, "random_bytes") ||
        !strcmp(name, "crc32") || !strcmp(name, "adler32")) ctx->deps.crypto = 1;
}

// Check if an expression is side-effect-free for the purpose of borrowing a
// receiver local variable (cannot reassign or free the borrowed variable).
static int expr_is_pure_for_borrow(Expr *e) {
    if (!e) return 1;
    switch (e->type) {
        case EXPR_NUMBER:
        case EXPR_BOOL:
        case EXPR_STRING:
        case EXPR_RUNE:
        case EXPR_NULL:
        case EXPR_IDENT:
            return 1;
        case EXPR_UNARY:
            return expr_is_pure_for_borrow(e->as.unary.operand);
        case EXPR_BINARY:
            return expr_is_pure_for_borrow(e->as.binary.left) &&
                   expr_is_pure_for_borrow(e->as.binary.right);
        case EXPR_TERNARY:
            return expr_is_pure_for_borrow(e->as.ternary.condition) &&
                   expr_is_pure_for_borrow(e->as.ternary.true_expr) &&
                   expr_is_pure_for_borrow(e->as.ternary.false_expr);
        case EXPR_GET_PROPERTY:
            return expr_is_pure_for_borrow(e->as.get_property.object);
        case EXPR_INDEX:
            return expr_is_pure_for_borrow(e->as.index.object) &&
                   expr_is_pure_for_borrow(e->as.index.index);
        default:
            return 0;
    }
}

// Emit an expression, borrowing without retain/release if it is a plain
// HmlValue identifier. Sets *out_borrowed = 1 if caller must NOT release.
static char* codegen_expr_maybe_borrowed(CodegenContext *ctx, Expr *expr, int allow_borrow, int *out_borrowed) {
    *out_borrowed = 0;
    if (allow_borrow && expr && expr->type == EXPR_IDENT) {
        char *tmp = codegen_temp(ctx);
        note_builtin_deps(ctx, expr);
        return codegen_expr_ident_borrowed(ctx, expr, tmp, out_borrowed);
    }
    return codegen_expr(ctx, expr);
}

/*
 * Emit hml_closure_env_set with automatic boxing for unboxed variables.
 * When capturing an unboxed variable (e.g., int32_t loop counter), it must be
 * wrapped in the appropriate hml_val_*() constructor since the closure env
 * stores HmlValue.
 */
static void emit_closure_env_set(CodegenContext *ctx, const char *env_name,
                                  int index, const char *var_c_name,
                                  const char *var_hml_name) {
    CheckedTypeKind cap_type = CHECKED_UNKNOWN;
    if (ctx->optimize && ctx->type_ctx) {
        cap_type = type_check_get_unboxable(ctx->type_ctx, var_hml_name);
    }
    const char *box_func = (cap_type != CHECKED_UNKNOWN) ?
                           checked_type_to_box_func(cap_type) : NULL;
    if (box_func) {
        codegen_writeln(ctx, "hml_closure_env_set(%s, %d, %s(%s));",
                      env_name, index, box_func, var_c_name);
    } else {
        codegen_writeln(ctx, "hml_closure_env_set(%s, %d, %s);",
                      env_name, index, var_c_name);
    }
}

/*
 * Resolve a captured variable to its C-side source and emit the env_set.
 *
 * Resolution mirrors identifier reads (see codegen_expr_ident):
 *   - module-locals / block-scoped / shadow names use the bare sanitized name
 *     so user shadowing works,
 *   - main-file top-level vars use the _main_ prefix,
 *   - imported symbols reference their module-prefixed global directly, and
 *   - everything else falls back to the bare sanitized name.
 *
 * The import case matters when the function that builds the closure was inlined
 * into its caller: the non-inlined function declares a local alias for the
 * import in its prologue (funcgen_emit_captures), but the inlined copy does not,
 * so referencing the bare name would be undeclared in the generated C.
 */
static void emit_capture(CodegenContext *ctx, const char *env_name,
                         int index, const char *var) {
    if (codegen_is_local_shadowing_global(ctx, var) ||
        (ctx->current_module && codegen_is_local(ctx, var))) {
        char *safe_cap = codegen_sanitize_ident(var);
        emit_closure_env_set(ctx, env_name, index, safe_cap, var);
        free(safe_cap);
        return;
    }
    if (codegen_is_main_var(ctx, var)) {
        char main_name[CODEGEN_MANGLED_NAME_SIZE];
        snprintf(main_name, sizeof(main_name), "_main_%s", var);
        emit_closure_env_set(ctx, env_name, index, main_name, var);
        return;
    }
    // Imported symbols resolve to their module-prefixed global (matching how
    // identifier reads resolve imports in codegen_expr_ident). This reference is
    // always valid, whereas the bare name is only declared as a local alias when
    // the enclosing function is emitted normally; an inlined copy of that
    // function (e.g. a helper returning a closure that captures the import) has
    // no such alias, so the bare name would be undeclared in the generated C.
    ImportBinding *imp = ctx->current_module
        ? module_find_import(ctx->current_module, var)
        : codegen_find_main_import(ctx, var);
    if (imp) {
        char prefixed[CODEGEN_MANGLED_NAME_SIZE];
        snprintf(prefixed, sizeof(prefixed), "%s%s",
                 imp->module_prefix, imp->original_name);
        emit_closure_env_set(ctx, env_name, index, prefixed, var);
        return;
    }
    char *safe_cap = codegen_sanitize_ident(var);
    emit_closure_env_set(ctx, env_name, index, safe_cap, var);
    free(safe_cap);
}

static void emit_literal(CodegenContext *ctx, const char *result, const char *str, int copy) {
    int id = codegen_intern_literal(ctx, str);
    codegen_writeln(ctx, "HmlValue %s = %s(HmlValue){ .type = HML_VAL_STRING, "
                    ".as.as_string = (HmlString *)&_str_lit_%d }%s;",
                    result, copy ? "hml_value_deep_copy(" : "", id, copy ? ")" : "");
}

char* codegen_expr(CodegenContext *ctx, Expr *expr) {
    return codegen_expr_with_binding(ctx, expr, NULL);
}

// Only a direct function initializer can bind itself. Recursive calls to
// codegen_expr for arguments or subexpressions never inherit this name.
char* codegen_expr_with_binding(CodegenContext *ctx, Expr *expr, const char *binding) {
    char *result = codegen_temp(ctx);

    switch (expr->type) {
        case EXPR_NUMBER:
            if (expr->as.number.is_float) {
                char fbuf[64];
                codegen_format_f64(fbuf, sizeof(fbuf), expr->as.number.float_value);
                codegen_writeln(ctx, "HmlValue %s = hml_val_f64(%s);", result, fbuf);
            } else if (expr->as.number.is_u64) {
                codegen_writeln(ctx, "HmlValue %s = hml_val_u64(%" PRIu64 "ULL);", result, expr->as.number.uint_value);
            } else {
                // Check if it fits in i32
                if (expr->as.number.int_value >= INT32_MIN && expr->as.number.int_value <= INT32_MAX) {
                    codegen_writeln(ctx, "HmlValue %s = hml_val_i32(%d);", result, (int32_t)expr->as.number.int_value);
                } else {
                    char ibuf[32];
                    codegen_format_i64(ibuf, sizeof(ibuf), expr->as.number.int_value);
                    codegen_writeln(ctx, "HmlValue %s = hml_val_i64(%s);", result, ibuf);
                }
            }
            break;

        case EXPR_BOOL:
            codegen_writeln(ctx, "HmlValue %s = hml_val_bool(%d);", result, expr->as.boolean);
            break;

        case EXPR_STRING:
            emit_literal(ctx, result, expr->as.string, codegen_literal_needs_copy(ctx, expr));
            break;

        case EXPR_RUNE:
            codegen_writeln(ctx, "HmlValue %s = hml_val_rune(%u);", result, expr->as.rune);
            break;

        case EXPR_NULL:
            codegen_writeln(ctx, "HmlValue %s = hml_val_null();", result);
            break;

        case EXPR_IDENT:
            note_builtin_deps(ctx, expr);
            codegen_expr_ident(ctx, expr, result);
            break;

        case EXPR_BINARY:
            return codegen_expr_binary(ctx, expr, result);

        case EXPR_UNARY: {
            // OPTIMIZATION: Double negation elimination
            // Proof: !!x = x (for boolean values), and !!x is equivalent to bool(x)
            // Proof: -(-x) = x (negation is self-inverse)
            if (ctx->optimize) {
                Expr *inner = get_double_negation_inner(expr);
                if (inner) {
                    if (expr->as.unary.op == UNARY_NOT) {
                        // !!x -> convert to bool (hml_to_bool returns int, wrap in bool)
                        char *inner_val = codegen_expr(ctx, inner);
                        codegen_writeln(ctx, "HmlValue %s = hml_val_bool(hml_to_bool(%s));",
                                      result, inner_val);
                        codegen_writeln(ctx, "hml_release_if_needed(&%s);", inner_val);
                        free(inner_val);
                        break;
                    }
                    // NOTE: -(-x) -> x is NOT applied: negation of i32/i64
                    // MIN throws an overflow error, so double negation is not
                    // the identity for every value.
                }
            }

            // No constant folding of - and ~ here: the frontend optimizer
            // folds every numeric unary whose result is exactly a literal
            // (frontend/const_fold.h, proved in verification/), and what it
            // left unfolded raises or keeps a type no literal has, e.g.
            // -(-2147483648) throws and -(2147483648) stays i64.

            // Constant folding for NOT on boolean literals
            if (expr->as.unary.op == UNARY_NOT && expr->as.unary.operand->type == EXPR_BOOL) {
                codegen_writeln(ctx, "HmlValue %s = hml_val_bool(%d);", result, !expr->as.unary.operand->as.boolean);
                break;
            }

            char *operand = codegen_expr(ctx, expr->as.unary.operand);

            // Note: Type inference for unary ops is disabled.
            // Use generic path with runtime dispatch.
            codegen_writeln(ctx, "HmlValue %s = %s(%s, %s);",
                          result, ctx->overflow_wrap ? "hml_unary_op_wrap" : "hml_unary_op",
                          codegen_hml_unary_op(expr->as.unary.op), operand);
            codegen_writeln(ctx, "hml_release_if_needed(&%s);", operand);
            free(operand);
            break;
        }

        case EXPR_TERNARY: {
            char *cond = codegen_expr(ctx, expr->as.ternary.condition);
            codegen_writeln(ctx, "HmlValue %s;", result);
            codegen_writeln(ctx, "if (hml_to_bool(%s)) {", cond);
            codegen_indent_inc(ctx);
            char *true_val = codegen_expr(ctx, expr->as.ternary.true_expr);
            codegen_writeln(ctx, "%s = %s;", result, true_val);
            free(true_val);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "} else {");
            codegen_indent_inc(ctx);
            char *false_val = codegen_expr(ctx, expr->as.ternary.false_expr);
            codegen_writeln(ctx, "%s = %s;", result, false_val);
            free(false_val);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");
            codegen_writeln(ctx, "hml_release(&%s);", cond);
            free(cond);
            break;
        }


        case EXPR_CALL:
            note_builtin_deps(ctx, expr->as.call.func);
            codegen_expr_call(ctx, expr, result);
            break;

        case EXPR_ASSIGN: {
            // Check for const reassignment at compile time
            if (codegen_is_const(ctx, expr->as.assign.name)) {
                codegen_error(ctx, expr->line, "cannot assign to const variable '%s'",
                             expr->as.assign.name);
                codegen_writeln(ctx, "HmlValue %s = hml_val_null();", result);
                break;
            }

            // OPTIMIZATION: Assigning to a hoisted mutable accumulator in a
            // range-eliminated loop (e.g. `s = s + x[i] * y[i]`).
            {
                const RangeElimScalar *rng_s = codegen_find_range_elim_scalar(ctx, expr->as.assign.name);
                if (rng_s && rng_s->is_mutable) {
                    CheckedTypeKind acc_type = (CheckedTypeKind)rng_s->scalar_type;
                    const char *box_func = checked_type_to_box_func(acc_type);
                    const char *unbox_cast = checked_type_to_unbox_cast(acc_type);
                    const char *c_type = checked_type_to_c_type(acc_type);
                    if (box_func && unbox_cast && c_type) {
                        CheckedTypeKind rhs_native_type = CHECKED_UNKNOWN;
                        char *native_rhs = codegen_native_expr(ctx, expr->as.assign.value, &rhs_native_type);
                        if (native_rhs) {
                            int exact_or_lossless = (rhs_native_type == acc_type) ||
                                (acc_type == CHECKED_I64 && rhs_native_type == CHECKED_I32) ||
                                (acc_type == CHECKED_F64 &&
                                 (rhs_native_type == CHECKED_I32 ||
                                  rhs_native_type == CHECKED_I64 ||
                                  rhs_native_type == CHECKED_F32));
                            if (exact_or_lossless) {
                                if (rhs_native_type == acc_type) {
                                    codegen_writeln(ctx, "%s = %s;", rng_s->c_var, native_rhs);
                                } else {
                                    codegen_writeln(ctx, "%s = (%s)(%s);", rng_s->c_var, c_type, native_rhs);
                                }
                                codegen_writeln(ctx, "HmlValue %s = %s(%s);", result, box_func, rng_s->c_var);
                                free(native_rhs);
                                break;
                            }
                            free(native_rhs);
                        }
                        char *value = codegen_expr(ctx, expr->as.assign.value);
                        const char *annot = codegen_get_local_annot(ctx, expr->as.assign.name);
                        if (annot) {
                            codegen_writeln(ctx, "%s = hml_convert_to_type(%s, %s);", value, value, annot);
                        }
                        codegen_writeln(ctx, "%s = %s(%s);", rng_s->c_var, unbox_cast, value);
                        codegen_writeln(ctx, "hml_release(&%s);", value);
                        codegen_writeln(ctx, "HmlValue %s = %s(%s);", result, box_func, rng_s->c_var);
                        free(value);
                        break;
                    }
                }
            }

            // OPTIMIZATION: Check if assigning to an unboxed variable
            // Allow main variables that have been shadowed by native locals (e.g., while-loop unboxing)
            if (ctx->optimize && ctx->type_ctx &&
                (!codegen_is_main_var(ctx, expr->as.assign.name) || codegen_is_local(ctx, expr->as.assign.name))) {
                CheckedTypeKind native_type = type_check_get_unboxable(ctx->type_ctx, expr->as.assign.name);
                if (native_type != CHECKED_UNKNOWN) {
                    const char *unbox_cast = checked_type_to_unbox_cast(native_type);
                    const char *box_func = checked_type_to_box_func(native_type);
                    if (unbox_cast && box_func) {
                        // Fast path: RHS is a native C expression of exact or
                        // lossless-widening type. Avoids boxing, hml_convert_to_type,
                        // and unboxing on tight numeric/array accumulation loops.
                        CheckedTypeKind rhs_native_type = CHECKED_UNKNOWN;
                        char *native_rhs = codegen_native_expr(ctx, expr->as.assign.value, &rhs_native_type);
                        if (native_rhs) {
                            int exact_or_lossless = (rhs_native_type == native_type) ||
                                (native_type == CHECKED_I64 && rhs_native_type == CHECKED_I32) ||
                                (native_type == CHECKED_F64 &&
                                 (rhs_native_type == CHECKED_I32 ||
                                  rhs_native_type == CHECKED_I64 ||
                                  rhs_native_type == CHECKED_F32));
                            if (exact_or_lossless) {
                                char *safe_var_name = codegen_sanitize_ident(expr->as.assign.name);
                                const char *c_type = checked_type_to_c_type(native_type);
                                if (rhs_native_type == native_type) {
                                    codegen_writeln(ctx, "%s = %s;", safe_var_name, native_rhs);
                                } else {
                                    codegen_writeln(ctx, "%s = (%s)(%s);", safe_var_name, c_type, native_rhs);
                                }
                                codegen_writeln(ctx, "HmlValue %s = %s(%s);", result, box_func, safe_var_name);
                                free(native_rhs);
                                free(safe_var_name);
                                break;
                            }
                            free(native_rhs);
                        }

                        char *value = codegen_expr(ctx, expr->as.assign.value);
                        char *safe_var_name = codegen_sanitize_ident(expr->as.assign.name);
                        // Annotated variables enforce their declared type on
                        // reassignment (hml_convert_to_type errors on invalid
                        // conversions like string -> i32, mirroring the
                        // interpreter). Inference-unboxed variables skip this:
                        // escape analysis already proved type-stable use.
                        const char *annot = codegen_get_local_annot(ctx, expr->as.assign.name);
                        if (annot && type_check_is_typed_var(ctx->type_ctx, expr->as.assign.name)) {
                            codegen_writeln(ctx, "%s = hml_convert_to_type(%s, %s);", value, value, annot);
                        }
                        // Unbox value and assign to native variable
                        codegen_writeln(ctx, "%s = %s(%s);", safe_var_name, unbox_cast, value);
                        codegen_writeln(ctx, "hml_release(&%s);", value);
                        // Return boxed value as result
                        codegen_writeln(ctx, "HmlValue %s = %s(%s);", result, box_func, safe_var_name);
                        free(value);
                        free(safe_var_name);
                        break;
                    }
                }
            }

            // OPTIMIZATION: Detect pattern "x = x + y" for in-place string append
            // This turns O(n²) repeated string concatenation into O(n) amortized.
            // Skip for ref params and closure-captured variables (which must stay
            // synchronized with _closure_env / shared_env).
            Expr *val_expr = expr->as.assign.value;
            if (val_expr->type == EXPR_BINARY && val_expr->as.binary.op == OP_ADD &&
                !codegen_is_ref_param(ctx, expr->as.assign.name) &&
                codegen_current_closure_env_index(ctx, expr->as.assign.name) < 0 &&
                codegen_captured_var_env_index(ctx, expr->as.assign.name) < 0) {
                Expr *left = val_expr->as.binary.left;
                Expr *right = val_expr->as.binary.right;

                // Check if left operand is the same variable being assigned
                if (left->type == EXPR_IDENT && strcmp(left->as.ident.name, expr->as.assign.name) == 0) {
                    // Check if right operand is definitely a string (literal only)
                    // We can't assume EXPR_IDENT is a string since it could be a number
                    // String indexing returns a rune but the variable type is unknown at compile time
                    int definitely_string = (right->type == EXPR_STRING);

                    if (definitely_string) {
                        // Generate in-place append
                        char *rhs = codegen_expr(ctx, right);

                        // Determine the correct variable name with prefix
                        char *safe_var_name = NULL;
                        const char *var_name = expr->as.assign.name;
                        char prefixed_var[256];
                        if (ctx->current_module && !codegen_is_local(ctx, var_name)) {
                            snprintf(prefixed_var, sizeof(prefixed_var), "%s%s",
                                    ctx->current_module->module_prefix, var_name);
                            var_name = prefixed_var;
                        } else if (codegen_is_block_local(ctx, var_name) ||
                                   (codegen_is_local(ctx, var_name) && (ctx->current_module || ctx->in_function))) {
                            // Local variable in module or function shadows main var - use sanitized bare name
                            safe_var_name = codegen_sanitize_ident(var_name);
                            var_name = safe_var_name;
                        } else if (codegen_is_main_var(ctx, expr->as.assign.name)) {
                            snprintf(prefixed_var, sizeof(prefixed_var), "_main_%s", expr->as.assign.name);
                            var_name = prefixed_var;
                        }

                        // Use in-place append - this modifies dest directly if refcount==1
                        codegen_writeln(ctx, "hml_string_append_inplace(&%s, %s);", var_name, rhs);
                        codegen_writeln(ctx, "hml_release_if_needed(&%s);", rhs);
                        free(rhs);

                        // Result is the variable itself
                        codegen_writeln(ctx, "HmlValue %s = %s;", result, var_name);
                        codegen_writeln(ctx, "hml_retain(&%s);", result);
                        if (safe_var_name) free(safe_var_name);
                        break;
                    }
                }
            }

            char *value = codegen_expr(ctx, expr->as.assign.value);
            // Enforce the variable's declared type annotation on reassignment
            // (same conversion as the declaration; mirrors the interpreter).
            {
                const char *annot = codegen_get_local_annot(ctx, expr->as.assign.name);
                if (!annot && codegen_is_main_var(ctx, expr->as.assign.name) &&
                    !codegen_is_local(ctx, expr->as.assign.name)) {
                    annot = codegen_get_main_annot(ctx, expr->as.assign.name);
                }
                if (annot) {
                    codegen_writeln(ctx, "%s = hml_convert_to_type(%s, %s);", value, value, annot);
                }
            }
            // Determine the correct variable name with prefix
            // Note: safe_var_name is allocated when needed and must be freed
            char *safe_var_name = NULL;
            const char *var_name = expr->as.assign.name;
            char prefixed_name[CODEGEN_MANGLED_NAME_SIZE];
            if (codegen_is_shadow(ctx, var_name) || codegen_is_block_local(ctx, var_name)) {
                // Shadow variable (like catch param) or a block's own `let`,
                // which hides a top-level/module variable of the same name -
                // use sanitized bare name, as reads do
                safe_var_name = codegen_sanitize_ident(var_name);
                var_name = safe_var_name;
            } else if (ctx->current_module && !codegen_is_local(ctx, var_name)) {
                // Module context - use module prefix
                snprintf(prefixed_name, sizeof(prefixed_name), "%s%s",
                        ctx->current_module->module_prefix, var_name);
                var_name = prefixed_name;
            } else if (codegen_is_local(ctx, var_name) && (ctx->current_module || ctx->in_function || !codegen_is_main_var(ctx, var_name))) {
                // Local variable - use sanitized bare name
                // In module/function context, locals always shadow main vars
                safe_var_name = codegen_sanitize_ident(var_name);
                var_name = safe_var_name;
            } else if (codegen_is_main_var(ctx, expr->as.assign.name)) {
                // Main file top-level variable - use _main_ prefix
                snprintf(prefixed_name, sizeof(prefixed_name), "_main_%s", expr->as.assign.name);
                var_name = prefixed_name;
            }
            // Check if this is a ref parameter - if so, dereference for assignment
            // Note: codegen_expr returns an "owned" value (already retained/created with refcount 1).
            // Assignment transfers ownership: release old, assign new. No additional retain needed.
            if (codegen_is_ref_param(ctx, expr->as.assign.name)) {
                codegen_writeln(ctx, "hml_release(%s);", var_name);  // Already a pointer
                codegen_writeln(ctx, "*%s = %s;", var_name, value);
            } else {
                codegen_writeln(ctx, "hml_release(&%s);", var_name);
                codegen_writeln(ctx, "%s = %s;", var_name, value);
            }

            // If we're inside a closure and this is a captured variable,
            // update the closure environment so the change is visible to other closures
            {
                int env_index = codegen_current_closure_env_index(ctx, expr->as.assign.name);
                if (env_index >= 0) {
                    codegen_writeln(ctx, "hml_closure_env_set(_closure_env, %d, %s);", env_index, var_name);
                }
            }
            // Mirror writes to captured locals into the shared environment
            // so closures/defers created earlier see the new value
            codegen_sync_captured_var(ctx, expr->as.assign.name, var_name);

            // Use dereferenced value for result if ref param
            if (codegen_is_ref_param(ctx, expr->as.assign.name)) {
                codegen_writeln(ctx, "HmlValue %s = *%s;", result, var_name);
            } else {
                codegen_writeln(ctx, "HmlValue %s = %s;", result, var_name);
            }
            codegen_writeln(ctx, "hml_retain(&%s);", result);
            free(value);
            if (safe_var_name) free(safe_var_name);
            break;
        }

        case EXPR_GET_PROPERTY: {
            int obj_borrowed = 0;
            char *obj = codegen_expr_maybe_borrowed(ctx, expr->as.get_property.object, 1, &obj_borrowed);

            // Check for built-in properties like .length
            if (strcmp(expr->as.get_property.property, "length") == 0) {
                codegen_writeln(ctx, "HmlValue %s;", result);
                codegen_writeln(ctx, "if (%s.type == HML_VAL_ARRAY) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_array_length(%s);", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_STRING) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_string_length(%s);", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_BUFFER) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_buffer_length(%s);", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_object_get_field_bound(%s, \"length\");", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            // Socket properties: fd, address, port, closed
            } else if (strcmp(expr->as.get_property.property, "fd") == 0) {
                codegen_writeln(ctx, "HmlValue %s;", result);
                codegen_writeln(ctx, "if (%s.type == HML_VAL_SOCKET) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_socket_get_fd(%s);", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_object_get_field_bound(%s, \"fd\");", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            } else if (strcmp(expr->as.get_property.property, "address") == 0) {
                codegen_writeln(ctx, "HmlValue %s;", result);
                codegen_writeln(ctx, "if (%s.type == HML_VAL_SOCKET) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_socket_get_address(%s);", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_object_get_field_bound(%s, \"address\");", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            } else if (strcmp(expr->as.get_property.property, "port") == 0) {
                codegen_writeln(ctx, "HmlValue %s;", result);
                codegen_writeln(ctx, "if (%s.type == HML_VAL_SOCKET) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_socket_get_port(%s);", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_object_get_field_bound(%s, \"port\");", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            } else if (strcmp(expr->as.get_property.property, "closed") == 0) {
                codegen_writeln(ctx, "HmlValue %s;", result);
                codegen_writeln(ctx, "if (%s.type == HML_VAL_SOCKET) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_socket_get_closed(%s);", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_object_get_field_bound(%s, \"closed\");", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            } else if (strcmp(expr->as.get_property.property, "nonblocking") == 0) {
                codegen_writeln(ctx, "HmlValue %s;", result);
                codegen_writeln(ctx, "if (%s.type == HML_VAL_SOCKET) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_socket_get_nonblocking(%s);", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_object_get_field_bound(%s, \"nonblocking\");", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            // String byte_length property
            } else if (strcmp(expr->as.get_property.property, "byte_length") == 0) {
                codegen_writeln(ctx, "HmlValue %s;", result);
                codegen_writeln(ctx, "if (%s.type == HML_VAL_STRING) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_string_byte_length(%s);", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_object_get_field_bound(%s, \"byte_length\");", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            // Buffer capacity property
            } else if (strcmp(expr->as.get_property.property, "capacity") == 0) {
                codegen_writeln(ctx, "HmlValue %s;", result);
                codegen_writeln(ctx, "if (%s.type == HML_VAL_BUFFER) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_buffer_capacity(%s);", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_object_get_field_bound(%s, \"capacity\");", result, obj);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            } else {
                // Regular property access - throws error if field not found (parity with interpreter)
                codegen_writeln(ctx, "HmlValue %s = hml_object_get_field_bound(%s, \"%s\");",
                              result, obj, expr->as.get_property.property);
            }
            if (!obj_borrowed) {
                codegen_writeln(ctx, "hml_release(&%s);", obj);
            }
            free(obj);
            break;
        }

        case EXPR_SET_PROPERTY: {
            int obj_borrowed = 0;
            int can_borrow = expr_is_pure_for_borrow(expr->as.set_property.value);
            char *obj = codegen_expr_maybe_borrowed(ctx, expr->as.set_property.object, can_borrow, &obj_borrowed);
            char *value = codegen_expr(ctx, expr->as.set_property.value);
            codegen_writeln(ctx, "hml_object_set_field(%s, \"%s\", %s);",
                          obj, expr->as.set_property.property, value);
            codegen_writeln(ctx, "HmlValue %s = %s;", result, value);
            codegen_writeln(ctx, "hml_retain(&%s);", result);
            if (!obj_borrowed) {
                codegen_writeln(ctx, "hml_release(&%s);", obj);
            }
            // Release the RHS temp: codegen_expr returned `value` owned
            // (+1); hml_object_set_field() takes its OWN reference and
            // `result` above took an independent one, so without this
            // the RHS's creation reference is orphaned and every
            // `obj.field = value` leaks `value`. Same bug/fix as the
            // indexed-assignment path (`obj[k] = v`) above — that one
            // was fixed in 2.4.11 but the property-assign path was
            // missed, so e.g. `bundle.ram = fetch_samples(...)` leaked
            // the returned array on every dashboard request.
            codegen_writeln(ctx, "hml_release_if_needed(&%s);", value);
            free(obj);
            free(value);
            break;
        }

        case EXPR_INDEX: {
            // OPTIMIZATION: Range-eliminated array indexing inside a verified loop.
            // Bounds (0 <= idx < arr->length), array type, and !freed are already
            // proven by the loop's pre-guard.
            {
                const char *c_ctr = NULL;
                const RangeElimArray *ra = codegen_find_range_elim_array(
                    ctx, expr->as.index.object, expr->as.index.index, &c_ctr);
                if (ra && c_ctr) {
                    codegen_writeln(ctx, "HmlValue %s = %s[%s];", result, ra->c_data_var, c_ctr);
                    if (ra->elem_type == CHECKED_UNKNOWN) {
                        codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                    }
                    break;
                }
            }

            // Note: Type inference for index expressions is disabled.
            // We use runtime type checking for now.
            int idx_is_i32 = 0;
            int obj_is_array = 0;

            int obj_borrowed = 0;
            int can_borrow = expr_is_pure_for_borrow(expr->as.index.index);
            char *obj = codegen_expr_maybe_borrowed(ctx, expr->as.index.object, can_borrow, &obj_borrowed);
            char *idx = codegen_expr(ctx, expr->as.index.index);
            codegen_writeln(ctx, "HmlValue %s;", result);

            if (obj_is_array && idx_is_i32) {
                // OPTIMIZATION: Both array and i32 index known at compile time
                // Skip runtime type checks entirely
                codegen_writeln(ctx, "%s = hml_array_get_i32_fast(%s.as.as_array, %s.as.as_i32);", result, obj, idx);
            } else if (idx_is_i32) {
                // OPTIMIZATION: Index is known i32 - skip index type check
                codegen_writeln(ctx, "if (%s.type == HML_VAL_ARRAY) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_array_get_i32_fast(%s.as.as_array, %s.as.as_i32);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_STRING) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_string_index(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_BUFFER) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_buffer_get(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_PTR) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_ptr_get(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                // Parity with interpreter: indexing any other type throws.
                codegen_writeln(ctx, "hml_runtime_error_loc(\"Only strings, buffers, arrays, pointers, and objects can be indexed\");");
                codegen_writeln(ctx, "%s = hml_val_null();", result);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            } else {
                // General case: full runtime type checking
                codegen_writeln(ctx, "if (%s.type == HML_VAL_ARRAY && %s.type == HML_VAL_I32) {", obj, idx);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_array_get_i32_fast(%s.as.as_array, %s.as.as_i32);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_ARRAY) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_array_get(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_STRING) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_string_index(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_BUFFER) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_buffer_get(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_PTR) {", obj);
                codegen_indent_inc(ctx);
                // Raw pointer indexing - no bounds checking (unsafe!)
                codegen_writeln(ctx, "%s = hml_ptr_get(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_OBJECT && %s.type == HML_VAL_STRING) {", obj, idx);
                codegen_indent_inc(ctx);
                // Dynamic object property access with string key
                codegen_writeln(ctx, "%s = hml_object_get_field(%s, %s.as.as_string->data);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_OBJECT) {", obj);
                codegen_indent_inc(ctx);
                // Dynamic object property access with non-string key (auto-coerce to string)
                codegen_writeln(ctx, "%s = hml_object_get_field_coerce(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                // Parity with interpreter: indexing any other type throws.
                codegen_writeln(ctx, "hml_runtime_error_loc(\"Only strings, buffers, arrays, pointers, and objects can be indexed\");");
                codegen_writeln(ctx, "%s = hml_val_null();", result);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            }
            // Use optimized release that skips primitives (index is often i32)
            if (!obj_borrowed) {
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", obj);
            }
            codegen_writeln(ctx, "hml_release_if_needed(&%s);", idx);
            free(obj);
            free(idx);
            break;
        }

        case EXPR_INDEX_ASSIGN: {
            // OPTIMIZATION: Range-eliminated array element write inside a verified loop.
            // Bounds (0 <= idx < arr->length), array type, and !freed are already
            // proven by the loop's pre-guard.
            {
                const char *c_ctr = NULL;
                const RangeElimArray *ra = codegen_find_range_elim_array(
                    ctx, expr->as.index_assign.object, expr->as.index_assign.index, &c_ctr);
                if (ra && c_ctr) {
                    if (ra->elem_type != CHECKED_UNKNOWN) {
                        CheckedTypeKind rhs_type = CHECKED_UNKNOWN;
                        char *native_rhs = codegen_native_expr(ctx, expr->as.index_assign.value, &rhs_type);
                        if (native_rhs) {
                            CheckedTypeKind et = (CheckedTypeKind)ra->elem_type;
                            int exact_or_lossless = (rhs_type == et) ||
                                (et == CHECKED_I64 && rhs_type == CHECKED_I32) ||
                                (et == CHECKED_F64 &&
                                 (rhs_type == CHECKED_I32 ||
                                  rhs_type == CHECKED_I64 ||
                                  rhs_type == CHECKED_F32));
                            if (exact_or_lossless) {
                                const char *c_type = checked_type_to_c_type(et);
                                const char *box_func = checked_type_to_box_func(et);
                                const char *field = NULL;
                                switch (et) {
                                    case CHECKED_I32: field = "as_i32"; break;
                                    case CHECKED_I64: field = "as_i64"; break;
                                    case CHECKED_F32: field = "as_f32"; break;
                                    case CHECKED_F64: field = "as_f64"; break;
                                    default: break;
                                }
                                if (c_type && box_func && field) {
                                    char *val_tmp = codegen_temp(ctx);
                                    if (rhs_type == et) {
                                        codegen_writeln(ctx, "%s %s = %s;", c_type, val_tmp, native_rhs);
                                    } else {
                                        codegen_writeln(ctx, "%s %s = (%s)(%s);", c_type, val_tmp, c_type, native_rhs);
                                    }
                                    codegen_writeln(ctx, "%s[%s].as.%s = %s;", ra->c_data_var, c_ctr, field, val_tmp);
                                    codegen_writeln(ctx, "HmlValue %s = %s(%s);", result, box_func, val_tmp);
                                    free(val_tmp);
                                    free(native_rhs);
                                    break;
                                }
                            }
                            free(native_rhs);
                        }
                    }
                    char *value = codegen_expr(ctx, expr->as.index_assign.value);
                    codegen_writeln(ctx, "hml_array_set_unchecked(%s, %s, %s, %s);",
                                    ra->c_arr_var, ra->c_data_var, c_ctr, value);
                    codegen_writeln(ctx, "HmlValue %s = %s;", result, value);
                    free(value);
                    break;
                }
            }

            // Note: Type inference for index assignment is disabled.
            // We use runtime type checking for now.
            int idx_is_i32 = 0;
            int obj_is_array = 0;

            int obj_borrowed = 0;
            int can_borrow = expr_is_pure_for_borrow(expr->as.index_assign.index) &&
                             expr_is_pure_for_borrow(expr->as.index_assign.value);
            char *obj = codegen_expr_maybe_borrowed(ctx, expr->as.index_assign.object, can_borrow, &obj_borrowed);
            char *idx = codegen_expr(ctx, expr->as.index_assign.index);
            char *value = codegen_expr(ctx, expr->as.index_assign.value);

            // For string index assignment on a plain variable, pass the
            // variable's slot so immortal literals detach before mutation.
            // string_lvalue is "&var" (or the pointer itself for ref params),
            // or NULL when the target is not a simple variable.
            char *string_lvalue = NULL;
            {
                Expr *target = expr->as.index_assign.object;
                if (target && target->type == EXPR_IDENT) {
                    const char *name = target->as.ident.name;
                    char buf[CODEGEN_MANGLED_NAME_SIZE + 8];
                    if (codegen_is_ref_param(ctx, name)) {
                        char *safe = codegen_sanitize_ident(name);
                        snprintf(buf, sizeof(buf), "%s", safe);  // already HmlValue*
                        free(safe);
                        string_lvalue = strdup(buf);
                    } else if (ctx->current_module && !codegen_is_local(ctx, name)) {
                        if (module_find_export(ctx->current_module, name) ||
                            !module_find_import(ctx->current_module, name)) {
                            snprintf(buf, sizeof(buf), "&%s%s",
                                     ctx->current_module->module_prefix, name);
                            string_lvalue = strdup(buf);
                        }
                    } else if (codegen_is_shadow(ctx, name) ||
                               (codegen_is_local(ctx, name) &&
                                (ctx->current_module || ctx->in_function ||
                                 !codegen_is_main_var(ctx, name)))) {
                        char *safe = codegen_sanitize_ident(name);
                        snprintf(buf, sizeof(buf), "&%s", safe);
                        free(safe);
                        string_lvalue = strdup(buf);
                    } else if (codegen_is_main_var(ctx, name) &&
                               !codegen_find_main_import(ctx, name)) {
                        snprintf(buf, sizeof(buf), "&_main_%s", name);
                        string_lvalue = strdup(buf);
                    }
                }
            }

            if (obj_is_array && idx_is_i32) {
                // OPTIMIZATION: Both array and i32 index known at compile time
                codegen_writeln(ctx, "hml_array_set_i32_fast(%s.as.as_array, %s.as.as_i32, %s);", obj, idx, value);
            } else if (idx_is_i32) {
                // OPTIMIZATION: Index is known i32 - skip index type check
                codegen_writeln(ctx, "if (%s.type == HML_VAL_ARRAY) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "hml_array_set_i32_fast(%s.as.as_array, %s.as.as_i32, %s);", obj, idx, value);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_STRING) {", obj);
                codegen_indent_inc(ctx);
                if (string_lvalue && string_lvalue[0] == '&') {
                    const char *target_name = expr->as.index_assign.object->as.ident.name;
                    const char *c_name = string_lvalue + 1;
                    int env_index = codegen_current_closure_env_index(ctx, target_name);
                    int shared_idx = (env_index < 0) ? codegen_captured_var_env_index(ctx, target_name) : -1;
                    if (env_index >= 0) {
                        codegen_writeln(ctx, "hml_string_index_assign_var(&%s, %s, %s);", obj, idx, value);
                        codegen_writeln(ctx, "hml_closure_env_set(_closure_env, %d, %s);", env_index, obj);
                    } else if (shared_idx >= 0) {
                        codegen_writeln(ctx, "hml_string_index_assign_var(&%s, %s, %s);", obj, idx, value);
                        codegen_writeln(ctx, "hml_release(&%s);", c_name);
                        codegen_writeln(ctx, "%s = %s;", c_name, obj);
                        codegen_writeln(ctx, "hml_retain_if_needed(&%s);", c_name);
                        codegen_sync_captured_var(ctx, target_name, c_name);
                    } else {
                        codegen_writeln(ctx, "hml_string_index_assign_var(%s, %s, %s);", string_lvalue, idx, value);
                    }
                } else if (string_lvalue) {
                    codegen_writeln(ctx, "hml_string_index_assign_var(%s, %s, %s);", string_lvalue, idx, value);
                } else {
                    codegen_writeln(ctx, "hml_string_index_assign(%s, %s, %s);", obj, idx, value);
                }
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_BUFFER) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "hml_buffer_set(%s, %s, %s);", obj, idx, value);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_PTR) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "hml_ptr_set(%s, %s, %s);", obj, idx, value);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            } else {
                // General case: full runtime type checking
                codegen_writeln(ctx, "if (%s.type == HML_VAL_ARRAY && %s.type == HML_VAL_I32) {", obj, idx);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "hml_array_set_i32_fast(%s.as.as_array, %s.as.as_i32, %s);", obj, idx, value);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_ARRAY) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "hml_array_set(%s, %s, %s);", obj, idx, value);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_STRING) {", obj);
                codegen_indent_inc(ctx);
                if (string_lvalue && string_lvalue[0] == '&') {
                    const char *target_name = expr->as.index_assign.object->as.ident.name;
                    const char *c_name = string_lvalue + 1;
                    int env_index = codegen_current_closure_env_index(ctx, target_name);
                    int shared_idx = (env_index < 0) ? codegen_captured_var_env_index(ctx, target_name) : -1;
                    if (env_index >= 0) {
                        codegen_writeln(ctx, "hml_string_index_assign_var(&%s, %s, %s);", obj, idx, value);
                        codegen_writeln(ctx, "hml_closure_env_set(_closure_env, %d, %s);", env_index, obj);
                    } else if (shared_idx >= 0) {
                        codegen_writeln(ctx, "hml_string_index_assign_var(&%s, %s, %s);", obj, idx, value);
                        codegen_writeln(ctx, "hml_release(&%s);", c_name);
                        codegen_writeln(ctx, "%s = %s;", c_name, obj);
                        codegen_writeln(ctx, "hml_retain_if_needed(&%s);", c_name);
                        codegen_sync_captured_var(ctx, target_name, c_name);
                    } else {
                        codegen_writeln(ctx, "hml_string_index_assign_var(%s, %s, %s);", string_lvalue, idx, value);
                    }
                } else if (string_lvalue) {
                    codegen_writeln(ctx, "hml_string_index_assign_var(%s, %s, %s);", string_lvalue, idx, value);
                } else {
                    codegen_writeln(ctx, "hml_string_index_assign(%s, %s, %s);", obj, idx, value);
                }
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_BUFFER) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "hml_buffer_set(%s, %s, %s);", obj, idx, value);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_PTR) {", obj);
                codegen_indent_inc(ctx);
                // Raw pointer indexing - no bounds checking (unsafe!)
                codegen_writeln(ctx, "hml_ptr_set(%s, %s, %s);", obj, idx, value);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_OBJECT && %s.type == HML_VAL_STRING) {", obj, idx);
                codegen_indent_inc(ctx);
                // Dynamic object property assignment with string key
                codegen_writeln(ctx, "hml_object_set_field(%s, %s.as.as_string->data, %s);", obj, idx, value);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_OBJECT) {", obj);
                codegen_indent_inc(ctx);
                // Dynamic object property assignment with non-string key (auto-coerce to string)
                codegen_writeln(ctx, "hml_object_set_field_coerce(%s, %s, %s);", obj, idx, value);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            }
            free(string_lvalue);

            // The expression value of `obj[idx] = v` is v; hand the
            // caller an independent owned reference.
            codegen_writeln(ctx, "HmlValue %s = %s;", result, value);
            codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
            if (!obj_borrowed) {
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", obj);
            }
            codegen_writeln(ctx, "hml_release_if_needed(&%s);", idx);
            // Release the RHS temp. codegen_expr returned it owned (+1);
            // every setter above (hml_object_set_field / array_set /
            // buffer_set / ...) takes its OWN reference, so without
            // this the RHS's creation reference is orphaned and every
            // `obj[key] = value` leaks `value`. This is pervasive —
            // e.g. @stdlib/sqlite's query() does `row[col] = val` per
            // column per row, so a server querying its DB per request
            // (a dashboard control-plane) bled GB. Mirrors the
            // array-literal `hml_array_push(...); hml_release(&elem)`
            // pattern just below. `result` already holds an
            // independent ref for the expression's value.
            codegen_writeln(ctx, "hml_release_if_needed(&%s);", value);
            free(obj);
            free(idx);
            free(value);
            break;
        }

        case EXPR_ARRAY_LITERAL: {
            codegen_writeln(ctx, "HmlValue %s = hml_val_array();", result);
            for (int i = 0; i < expr->as.array_literal.num_elements; i++) {
                char *elem = codegen_expr(ctx, expr->as.array_literal.elements[i]);
                codegen_writeln(ctx, "hml_array_push(%s, %s);", result, elem);
                codegen_writeln(ctx, "hml_release(&%s);", elem);
                free(elem);
            }
            break;
        }

        case EXPR_OBJECT_LITERAL: {
            codegen_writeln(ctx, "HmlValue %s = hml_val_object();", result);
            for (int i = 0; i < expr->as.object_literal.num_fields; i++) {
                if (expr->as.object_literal.field_names[i] == NULL) {
                    // Spread operator: ...expr
                    char *spread_val = codegen_expr(ctx, expr->as.object_literal.field_values[i]);
                    char *spread_idx = codegen_temp(ctx);
                    char *spread_key = codegen_temp(ctx);
                    char *spread_field = codegen_temp(ctx);
                    codegen_writeln(ctx, "for (int %s = 0; %s < hml_object_num_fields(%s); %s++) {",
                                  spread_idx, spread_idx, spread_val, spread_idx);
                    codegen_writeln(ctx, "  HmlValue %s = hml_object_key_at(%s, %s);",
                                  spread_key, spread_val, spread_idx);
                    codegen_writeln(ctx, "  HmlValue %s = hml_object_value_at(%s, %s);",
                                  spread_field, spread_val, spread_idx);
                    codegen_writeln(ctx, "  hml_object_set_field(%s, %s.as.as_string->data, %s);",
                                  result, spread_key, spread_field);
                    codegen_writeln(ctx, "  hml_release(&%s);", spread_key);
                    codegen_writeln(ctx, "  hml_release(&%s);", spread_field);
                    codegen_writeln(ctx, "}");
                    codegen_writeln(ctx, "hml_release(&%s);", spread_val);
                    free(spread_val);
                    free(spread_idx);
                    free(spread_key);
                    free(spread_field);
                } else {
                    // Normal field: name: value. Keys may come from quoted
                    // string literals ({"a\"b": 1}), so they must be escaped
                    // before being interpolated into a C string literal.
                    char *val = codegen_expr(ctx, expr->as.object_literal.field_values[i]);
                    char *escaped_key = codegen_escape_string(expr->as.object_literal.field_names[i]);
                    codegen_writeln(ctx, "hml_object_set_field(%s, \"%s\", %s);",
                                  result, escaped_key, val);
                    free(escaped_key);
                    codegen_writeln(ctx, "hml_release(&%s);", val);
                    free(val);
                }
            }
            break;
        }

        case EXPR_FUNCTION: {
            // Generate anonymous function with closure support
            char *func_name = codegen_anon_func(ctx);

            // Create a scope for analyzing free variables
            Scope *func_scope = scope_new(NULL);

            // Add parameters to the function's scope
            for (int i = 0; i < expr->as.function.num_params; i++) {
                scope_add_var(func_scope, expr->as.function.param_names[i]);
            }

            // Find free variables
            FreeVarSet *free_vars = free_var_set_new();
            find_free_vars_stmt(expr->as.function.body, func_scope, free_vars);

            // Filter out builtins and global functions from free vars
            // (We only want to capture actual local/shadow variables)
            FreeVarSet *captured = free_var_set_new();
            for (int i = 0; i < free_vars->num_vars; i++) {
                const char *var = free_vars->vars[i];
                // Check if it's a local variable, shadow variable (catch params etc.),
                // or a variable defined in the current block scope
                if (codegen_is_local(ctx, var) ||
                    codegen_is_shadow(ctx, var) ||
                    (ctx->current_scope && scope_is_defined(ctx->current_scope, var))) {
                    free_var_set_add(captured, var);
                }
            }

            // Register closure for later code generation
            // If using shared environment, store indices into shared env in captured_vars
            ClosureInfo *closure = malloc(sizeof(ClosureInfo));
            if (!closure) {
                codegen_error(ctx, 0, "Memory allocation failed for closure info");
                free(result);
                return strdup("hml_val_null()");
            }
            closure->func_name = strdup(func_name);
            if (!closure->func_name) {
                codegen_error(ctx, 0, "Memory allocation failed for closure function name");
                free(closure);
                free(result);
                return strdup("hml_val_null()");
            }
            closure->func_expr = expr;
            closure->source_module = ctx->current_module;  // Save module context for function resolution
            closure->budget_max_allocs = -1;
            closure->overflow_wrap = 0;
            closure->next = ctx->closures;
            ctx->closures = closure;

            if (captured->num_vars == 0) {
                // No captures - simple function pointer
                closure->captured_vars = NULL;
                closure->num_captured = 0;
                closure->shared_env_indices = NULL;
                closure->captured_is_local = NULL;
                int num_required = count_required_params(expr->as.function.param_defaults, expr->as.function.num_params);
                int has_rest = expr->as.function.rest_param ? 1 : 0;
                codegen_writeln(ctx, "HmlValue %s = hml_val_function_rest((void*)%s, %d, %d, %d, %d);",
                              result, func_name, expr->as.function.num_params, num_required, expr->as.function.is_async, has_rest);
            } else if (ctx->shared_env_name) {
                // Store the captured variable names and their shared env indices
                closure->captured_vars = malloc(captured->num_vars * sizeof(char*));
                closure->shared_env_indices = malloc(captured->num_vars * sizeof(int));
                closure->captured_is_local = calloc(captured->num_vars, sizeof(uint8_t));
                if (!closure->captured_vars || !closure->shared_env_indices || !closure->captured_is_local) {
                    codegen_error(ctx, 0, "Memory allocation failed for closure captured vars");
                    free(closure->captured_vars);
                    free(closure->shared_env_indices);
                    free(closure->captured_is_local);
                    closure->captured_vars = NULL;
                    closure->shared_env_indices = NULL;
                    closure->captured_is_local = NULL;
                    closure->num_captured = 0;
                } else {
                    closure->num_captured = captured->num_vars;
                    for (int i = 0; i < captured->num_vars; i++) {
                        closure->captured_vars[i] = strdup(captured->vars[i]);
                        closure->shared_env_indices[i] = shared_env_get_index(ctx, captured->vars[i]);
                        closure->captured_is_local[i] = codegen_is_local_shadowing_global(ctx, captured->vars[i]) ? 1 : 0;
                    }
                }

                // Locals are seeded at declaration and kept live by writes.
                // Re-seeding from a stale C local here would undo a sibling's
                // mutations (and read an undeclared local for a recursive fn).
                for (int i = 0; i < captured->num_vars; i++) {
                    const char *var = captured->vars[i];
                    int shared_idx = shared_env_get_index(ctx, var);
                    if (shared_idx >= 0 && !ctx->shared_env_borrowed &&
                        codegen_captured_var_env_index(ctx, var) < 0) {
                        emit_capture(ctx, ctx->shared_env_name, shared_idx, var);
                    }
                }
                int num_required = count_required_params(expr->as.function.param_defaults, expr->as.function.num_params);
                int has_rest = expr->as.function.rest_param ? 1 : 0;
                // Retain the shared env for this closure (each closure owns a reference)
                codegen_writeln(ctx, "hml_closure_env_retain(%s);", ctx->shared_env_name);
                codegen_writeln(ctx, "HmlValue %s = hml_val_function_with_env_rest((void*)%s, (void*)%s, %d, %d, %d, %d);",
                              result, func_name, ctx->shared_env_name, expr->as.function.num_params, num_required, expr->as.function.is_async, has_rest);
            } else {
                // No shared environment - create a per-closure environment (original behavior)
                closure->captured_vars = malloc(captured->num_vars * sizeof(char*));
                closure->captured_is_local = calloc(captured->num_vars, sizeof(uint8_t));
                if (!closure->captured_vars || !closure->captured_is_local) {
                    codegen_error(ctx, 0, "Memory allocation failed for closure captured vars");
                    free(closure->captured_vars);
                    free(closure->captured_is_local);
                    closure->captured_vars = NULL;
                    closure->captured_is_local = NULL;
                    closure->num_captured = 0;
                } else {
                    closure->num_captured = captured->num_vars;
                }
                closure->shared_env_indices = NULL;  // Not using shared environment
                for (int i = 0; i < closure->num_captured; i++) {
                    closure->captured_vars[i] = strdup(captured->vars[i]);
                    closure->captured_is_local[i] =
                        (binding && strcmp(binding, captured->vars[i]) == 0) ||
                        codegen_is_local_shadowing_global(ctx, captured->vars[i]) ? 1 : 0;
                }

                int env_id = ctx->temp_counter;
                codegen_writeln(ctx, "HmlClosureEnv *_env_%d = hml_closure_env_new(%d);",
                              env_id, captured->num_vars);
                int num_required = count_required_params(expr->as.function.param_defaults, expr->as.function.num_params);
                int has_rest = expr->as.function.rest_param ? 1 : 0;
                codegen_writeln(ctx, "HmlValue %s = hml_val_function_with_env_rest((void*)%s, (void*)_env_%d, %d, %d, %d, %d);",
                              result, func_name, env_id, expr->as.function.num_params, num_required, expr->as.function.is_async, has_rest);
                ctx->temp_counter++;
                // The binding itself isn't declared yet. Use the newly created
                // function value directly for a recursive private capture.
                char env_name_buf[CODEGEN_ENV_NAME_SIZE];
                snprintf(env_name_buf, sizeof(env_name_buf), "_env_%d", env_id);
                for (int i = 0; i < captured->num_vars; i++) {
                    if (binding && strcmp(binding, captured->vars[i]) == 0) {
                        codegen_writeln(ctx, "hml_closure_env_set(%s, %d, %s);", env_name_buf, i, result);
                    } else {
                        emit_capture(ctx, env_name_buf, i, captured->vars[i]);
                    }
                }
            }

            codegen_param_names(ctx, result, expr);
            scope_free(func_scope);
            free_var_set_free(free_vars);
            free_var_set_free(captured);
            free(func_name);
            break;
        }

        case EXPR_PREFIX_INC: {
            // ++x is equivalent to x = x + 1, returns new value
            if (expr->as.prefix_inc.operand->type == EXPR_IDENT) {
                const char *raw_var = expr->as.prefix_inc.operand->as.ident.name;
                const char *var;
                char prefixed_name[CODEGEN_MANGLED_NAME_SIZE];
                char *safe_var = NULL;
                if (ctx->current_module && !codegen_is_local(ctx, raw_var)) {
                    snprintf(prefixed_name, sizeof(prefixed_name), "%s%s",
                            ctx->current_module->module_prefix, raw_var);
                    var = prefixed_name;
                } else if (codegen_is_main_var(ctx, raw_var) && !codegen_is_local(ctx, raw_var) &&
                           !codegen_is_block_local(ctx, raw_var)) {
                    snprintf(prefixed_name, sizeof(prefixed_name), "_main_%s", raw_var);
                    var = prefixed_name;
                } else {
                    // Local variable - sanitize to avoid C keyword conflicts
                    safe_var = codegen_sanitize_ident(raw_var);
                    var = safe_var;
                }
                // Check if variable is unboxed (native C type)
                // Skip if captured variable - captured vars are always HmlValue in closure env
                if (ctx->optimize && ctx->type_ctx && !codegen_is_main_var(ctx, raw_var) &&
                    !is_captured_variable(ctx, raw_var)) {
                    CheckedTypeKind native_type = type_check_get_unboxable(ctx->type_ctx, raw_var);
                    if (native_type != CHECKED_UNKNOWN && checked_kind_is_numeric(native_type)) {
                        const char *box_func = checked_type_to_box_func(native_type);
                        if (box_func) {
                            // Unboxed variable - use simple C increment
                            codegen_writeln(ctx, "++%s;", var);
                            codegen_writeln(ctx, "HmlValue %s = %s(%s);", result, box_func, var);
                            if (safe_var) free(safe_var);
                            break;
                        }
                    }
                }
                // Refresh the local from the shared/closure environment first - a
                // sibling closure may have modified this captured variable
                {
                    int cap_idx = codegen_captured_var_env_index(ctx, raw_var);
                    if (cap_idx >= 0) {
                        codegen_writeln(ctx, "hml_release(&%s);", var);
                        codegen_writeln(ctx, "%s = hml_closure_env_get(%s, %d);",
                                      var, ctx->shared_env_name, cap_idx);
                    } else {
                        int closure_idx = codegen_current_closure_env_index(ctx, raw_var);
                        if (closure_idx >= 0) {
                            codegen_writeln(ctx, "hml_release(&%s);", var);
                            codegen_writeln(ctx, "%s = hml_closure_env_get(_closure_env, %d);",
                                          var, closure_idx);
                        }
                    }
                }
                // Fast path for i32, fallback to generic binary_op
                codegen_writeln(ctx, "%s = %s.type == HML_VAL_I32 ? hml_i32_inc(%s) : hml_value_inc(%s);", var, var, var, var);
                // If captured variable, update closure environment
                {
                    int env_index = codegen_current_closure_env_index(ctx, raw_var);
                    if (env_index >= 0) {
                        codegen_writeln(ctx, "hml_closure_env_set(_closure_env, %d, %s);", env_index, var);
                    }
                }
                codegen_sync_captured_var(ctx, raw_var, var);
                codegen_writeln(ctx, "HmlValue %s = %s;", result, var);
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                if (safe_var) free(safe_var);
            } else if (expr->as.prefix_inc.operand->type == EXPR_INDEX) {
                // ++arr[i]
                char *arr = codegen_expr(ctx, expr->as.prefix_inc.operand->as.index.object);
                char *idx = codegen_expr(ctx, expr->as.prefix_inc.operand->as.index.index);
                char *old_val = codegen_temp(ctx);
                char *new_val = codegen_temp(ctx);
                codegen_writeln(ctx, "HmlValue %s = hml_array_get(%s, %s);", old_val, arr, idx);
                codegen_writeln(ctx, "HmlValue %s = %s.type == HML_VAL_I32 ? hml_i32_inc(%s) : hml_value_inc(%s);", new_val, old_val, old_val, old_val);
                codegen_writeln(ctx, "hml_array_set(%s, %s, %s);", arr, idx, new_val);
                codegen_writeln(ctx, "HmlValue %s = %s;", result, new_val);
                codegen_writeln(ctx, "hml_retain(&%s);", result);
                codegen_writeln(ctx, "hml_release(&%s);", old_val);
                codegen_writeln(ctx, "hml_release(&%s);", new_val);
                codegen_writeln(ctx, "hml_release(&%s);", idx);
                codegen_writeln(ctx, "hml_release(&%s);", arr);
                free(arr); free(idx); free(old_val); free(new_val);
            } else if (expr->as.prefix_inc.operand->type == EXPR_GET_PROPERTY) {
                // ++obj.prop
                char *obj = codegen_expr(ctx, expr->as.prefix_inc.operand->as.get_property.object);
                const char *prop = expr->as.prefix_inc.operand->as.get_property.property;
                char *old_val = codegen_temp(ctx);
                char *new_val = codegen_temp(ctx);
                codegen_writeln(ctx, "HmlValue %s = hml_object_get_field(%s, \"%s\");", old_val, obj, prop);
                codegen_writeln(ctx, "HmlValue %s = %s.type == HML_VAL_I32 ? hml_i32_inc(%s) : hml_value_inc(%s);", new_val, old_val, old_val, old_val);
                codegen_writeln(ctx, "hml_object_set_field(%s, \"%s\", %s);", obj, prop, new_val);
                codegen_writeln(ctx, "HmlValue %s = %s;", result, new_val);
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", old_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", new_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", obj);
                free(obj); free(old_val); free(new_val);
            } else {
                codegen_writeln(ctx, "hml_runtime_error(\"Invalid operand for ++\");");
                codegen_writeln(ctx, "HmlValue %s = hml_val_null();", result);
            }
            break;
        }

        case EXPR_PREFIX_DEC: {
            if (expr->as.prefix_dec.operand->type == EXPR_IDENT) {
                const char *raw_var = expr->as.prefix_dec.operand->as.ident.name;
                const char *var;
                char prefixed_name[CODEGEN_MANGLED_NAME_SIZE];
                char *safe_var = NULL;
                if (ctx->current_module && !codegen_is_local(ctx, raw_var)) {
                    snprintf(prefixed_name, sizeof(prefixed_name), "%s%s",
                            ctx->current_module->module_prefix, raw_var);
                    var = prefixed_name;
                } else if (codegen_is_main_var(ctx, raw_var) && !codegen_is_local(ctx, raw_var) &&
                           !codegen_is_block_local(ctx, raw_var)) {
                    snprintf(prefixed_name, sizeof(prefixed_name), "_main_%s", raw_var);
                    var = prefixed_name;
                } else {
                    // Local variable - sanitize to avoid C keyword conflicts
                    safe_var = codegen_sanitize_ident(raw_var);
                    var = safe_var;
                }
                // Check if variable is unboxed (native C type)
                // Skip if captured variable - captured vars are always HmlValue in closure env
                if (ctx->optimize && ctx->type_ctx && !codegen_is_main_var(ctx, raw_var) &&
                    !is_captured_variable(ctx, raw_var)) {
                    CheckedTypeKind native_type = type_check_get_unboxable(ctx->type_ctx, raw_var);
                    if (native_type != CHECKED_UNKNOWN && checked_kind_is_numeric(native_type)) {
                        const char *box_func = checked_type_to_box_func(native_type);
                        if (box_func) {
                            // Unboxed variable - use simple C decrement
                            codegen_writeln(ctx, "--%s;", var);
                            codegen_writeln(ctx, "HmlValue %s = %s(%s);", result, box_func, var);
                            if (safe_var) free(safe_var);
                            break;
                        }
                    }
                }
                // Refresh the local from the shared/closure environment first - a
                // sibling closure may have modified this captured variable
                {
                    int cap_idx = codegen_captured_var_env_index(ctx, raw_var);
                    if (cap_idx >= 0) {
                        codegen_writeln(ctx, "hml_release(&%s);", var);
                        codegen_writeln(ctx, "%s = hml_closure_env_get(%s, %d);",
                                      var, ctx->shared_env_name, cap_idx);
                    } else {
                        int closure_idx = codegen_current_closure_env_index(ctx, raw_var);
                        if (closure_idx >= 0) {
                            codegen_writeln(ctx, "hml_release(&%s);", var);
                            codegen_writeln(ctx, "%s = hml_closure_env_get(_closure_env, %d);",
                                          var, closure_idx);
                        }
                    }
                }
                // Fast path for i32, fallback to generic binary_op
                codegen_writeln(ctx, "%s = %s.type == HML_VAL_I32 ? hml_i32_dec(%s) : hml_value_dec(%s);", var, var, var, var);
                // If captured variable, update closure environment
                {
                    int env_index = codegen_current_closure_env_index(ctx, raw_var);
                    if (env_index >= 0) {
                        codegen_writeln(ctx, "hml_closure_env_set(_closure_env, %d, %s);", env_index, var);
                    }
                }
                codegen_sync_captured_var(ctx, raw_var, var);
                codegen_writeln(ctx, "HmlValue %s = %s;", result, var);
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                if (safe_var) free(safe_var);
            } else if (expr->as.prefix_dec.operand->type == EXPR_INDEX) {
                // --arr[i]
                char *arr = codegen_expr(ctx, expr->as.prefix_dec.operand->as.index.object);
                char *idx = codegen_expr(ctx, expr->as.prefix_dec.operand->as.index.index);
                char *old_val = codegen_temp(ctx);
                char *new_val = codegen_temp(ctx);
                codegen_writeln(ctx, "HmlValue %s = hml_array_get(%s, %s);", old_val, arr, idx);
                codegen_writeln(ctx, "HmlValue %s = %s.type == HML_VAL_I32 ? hml_i32_dec(%s) : hml_value_dec(%s);", new_val, old_val, old_val, old_val);
                codegen_writeln(ctx, "hml_array_set(%s, %s, %s);", arr, idx, new_val);
                codegen_writeln(ctx, "HmlValue %s = %s;", result, new_val);
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", old_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", new_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", idx);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", arr);
                free(arr); free(idx); free(old_val); free(new_val);
            } else if (expr->as.prefix_dec.operand->type == EXPR_GET_PROPERTY) {
                // --obj.prop
                char *obj = codegen_expr(ctx, expr->as.prefix_dec.operand->as.get_property.object);
                const char *prop = expr->as.prefix_dec.operand->as.get_property.property;
                char *old_val = codegen_temp(ctx);
                char *new_val = codegen_temp(ctx);
                codegen_writeln(ctx, "HmlValue %s = hml_object_get_field(%s, \"%s\");", old_val, obj, prop);
                codegen_writeln(ctx, "HmlValue %s = %s.type == HML_VAL_I32 ? hml_i32_dec(%s) : hml_value_dec(%s);", new_val, old_val, old_val, old_val);
                codegen_writeln(ctx, "hml_object_set_field(%s, \"%s\", %s);", obj, prop, new_val);
                codegen_writeln(ctx, "HmlValue %s = %s;", result, new_val);
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", old_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", new_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", obj);
                free(obj); free(old_val); free(new_val);
            } else {
                codegen_writeln(ctx, "hml_runtime_error(\"Invalid operand for --\");");
                codegen_writeln(ctx, "HmlValue %s = hml_val_null();", result);
            }
            break;
        }

        case EXPR_POSTFIX_INC: {
            // x++ returns old value, then increments
            if (expr->as.postfix_inc.operand->type == EXPR_IDENT) {
                const char *raw_var = expr->as.postfix_inc.operand->as.ident.name;
                const char *var;
                char prefixed_name[CODEGEN_MANGLED_NAME_SIZE];
                char *safe_var = NULL;
                if (ctx->current_module && !codegen_is_local(ctx, raw_var)) {
                    snprintf(prefixed_name, sizeof(prefixed_name), "%s%s",
                            ctx->current_module->module_prefix, raw_var);
                    var = prefixed_name;
                } else if (codegen_is_main_var(ctx, raw_var) && !codegen_is_local(ctx, raw_var) &&
                           !codegen_is_block_local(ctx, raw_var)) {
                    snprintf(prefixed_name, sizeof(prefixed_name), "_main_%s", raw_var);
                    var = prefixed_name;
                } else {
                    // Local variable - sanitize to avoid C keyword conflicts
                    safe_var = codegen_sanitize_ident(raw_var);
                    var = safe_var;
                }
                // Check if variable is unboxed (native C type)
                // Skip if captured variable - captured vars are always HmlValue in closure env
                if (ctx->optimize && ctx->type_ctx && !codegen_is_main_var(ctx, raw_var) &&
                    !is_captured_variable(ctx, raw_var)) {
                    CheckedTypeKind native_type = type_check_get_unboxable(ctx->type_ctx, raw_var);
                    if (native_type != CHECKED_UNKNOWN && checked_kind_is_numeric(native_type)) {
                        const char *box_func = checked_type_to_box_func(native_type);
                        if (box_func) {
                            // Unboxed variable - return old value, then increment
                            codegen_writeln(ctx, "HmlValue %s = %s(%s);", result, box_func, var);
                            codegen_writeln(ctx, "%s++;", var);
                            if (safe_var) free(safe_var);
                            break;
                        }
                    }
                }
                // Refresh the local from the shared/closure environment BEFORE
                // capturing the old value - a sibling closure may have modified it
                {
                    int cap_idx = codegen_captured_var_env_index(ctx, raw_var);
                    if (cap_idx >= 0) {
                        codegen_writeln(ctx, "hml_release(&%s);", var);
                        codegen_writeln(ctx, "%s = hml_closure_env_get(%s, %d);",
                                      var, ctx->shared_env_name, cap_idx);
                    } else {
                        int closure_idx = codegen_current_closure_env_index(ctx, raw_var);
                        if (closure_idx >= 0) {
                            codegen_writeln(ctx, "hml_release(&%s);", var);
                            codegen_writeln(ctx, "%s = hml_closure_env_get(_closure_env, %d);",
                                          var, closure_idx);
                        }
                    }
                }
                codegen_writeln(ctx, "HmlValue %s = %s;", result, var);
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                // Fast path for i32, fallback to generic binary_op
                codegen_writeln(ctx, "%s = %s.type == HML_VAL_I32 ? hml_i32_inc(%s) : hml_value_inc(%s);", var, var, var, var);
                // If captured variable, update closure environment
                {
                    int env_index = codegen_current_closure_env_index(ctx, raw_var);
                    if (env_index >= 0) {
                        codegen_writeln(ctx, "hml_closure_env_set(_closure_env, %d, %s);", env_index, var);
                    }
                }
                codegen_sync_captured_var(ctx, raw_var, var);
                if (safe_var) free(safe_var);
            } else if (expr->as.postfix_inc.operand->type == EXPR_INDEX) {
                // arr[i]++
                char *arr = codegen_expr(ctx, expr->as.postfix_inc.operand->as.index.object);
                char *idx = codegen_expr(ctx, expr->as.postfix_inc.operand->as.index.index);
                char *old_val = codegen_temp(ctx);
                char *new_val = codegen_temp(ctx);
                codegen_writeln(ctx, "HmlValue %s = hml_array_get(%s, %s);", old_val, arr, idx);
                codegen_writeln(ctx, "HmlValue %s = %s;", result, old_val);  // Return old value
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                codegen_writeln(ctx, "HmlValue %s = %s.type == HML_VAL_I32 ? hml_i32_inc(%s) : hml_value_inc(%s);", new_val, old_val, old_val, old_val);
                codegen_writeln(ctx, "hml_array_set(%s, %s, %s);", arr, idx, new_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", old_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", new_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", idx);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", arr);
                free(arr); free(idx); free(old_val); free(new_val);
            } else if (expr->as.postfix_inc.operand->type == EXPR_GET_PROPERTY) {
                // obj.prop++
                char *obj = codegen_expr(ctx, expr->as.postfix_inc.operand->as.get_property.object);
                const char *prop = expr->as.postfix_inc.operand->as.get_property.property;
                char *old_val = codegen_temp(ctx);
                char *new_val = codegen_temp(ctx);
                codegen_writeln(ctx, "HmlValue %s = hml_object_get_field(%s, \"%s\");", old_val, obj, prop);
                codegen_writeln(ctx, "HmlValue %s = %s;", result, old_val);  // Return old value
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                codegen_writeln(ctx, "HmlValue %s = %s.type == HML_VAL_I32 ? hml_i32_inc(%s) : hml_value_inc(%s);", new_val, old_val, old_val, old_val);
                codegen_writeln(ctx, "hml_object_set_field(%s, \"%s\", %s);", obj, prop, new_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", old_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", new_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", obj);
                free(obj); free(old_val); free(new_val);
            } else {
                codegen_writeln(ctx, "hml_runtime_error(\"Invalid operand for ++\");");
                codegen_writeln(ctx, "HmlValue %s = hml_val_null();", result);
            }
            break;
        }

        case EXPR_POSTFIX_DEC: {
            if (expr->as.postfix_dec.operand->type == EXPR_IDENT) {
                const char *raw_var = expr->as.postfix_dec.operand->as.ident.name;
                const char *var;
                char prefixed_name[CODEGEN_MANGLED_NAME_SIZE];
                char *safe_var = NULL;
                if (ctx->current_module && !codegen_is_local(ctx, raw_var)) {
                    snprintf(prefixed_name, sizeof(prefixed_name), "%s%s",
                            ctx->current_module->module_prefix, raw_var);
                    var = prefixed_name;
                } else if (codegen_is_main_var(ctx, raw_var) && !codegen_is_local(ctx, raw_var) &&
                           !codegen_is_block_local(ctx, raw_var)) {
                    snprintf(prefixed_name, sizeof(prefixed_name), "_main_%s", raw_var);
                    var = prefixed_name;
                } else {
                    // Local variable - sanitize to avoid C keyword conflicts
                    safe_var = codegen_sanitize_ident(raw_var);
                    var = safe_var;
                }
                // Check if variable is unboxed (native C type)
                // Skip if captured variable - captured vars are always HmlValue in closure env
                if (ctx->optimize && ctx->type_ctx && !codegen_is_main_var(ctx, raw_var) &&
                    !is_captured_variable(ctx, raw_var)) {
                    CheckedTypeKind native_type = type_check_get_unboxable(ctx->type_ctx, raw_var);
                    if (native_type != CHECKED_UNKNOWN && checked_kind_is_numeric(native_type)) {
                        const char *box_func = checked_type_to_box_func(native_type);
                        if (box_func) {
                            // Unboxed variable - return old value, then decrement
                            codegen_writeln(ctx, "HmlValue %s = %s(%s);", result, box_func, var);
                            codegen_writeln(ctx, "%s--;", var);
                            if (safe_var) free(safe_var);
                            break;
                        }
                    }
                }
                // Refresh the local from the shared/closure environment BEFORE
                // capturing the old value - a sibling closure may have modified it
                {
                    int cap_idx = codegen_captured_var_env_index(ctx, raw_var);
                    if (cap_idx >= 0) {
                        codegen_writeln(ctx, "hml_release(&%s);", var);
                        codegen_writeln(ctx, "%s = hml_closure_env_get(%s, %d);",
                                      var, ctx->shared_env_name, cap_idx);
                    } else {
                        int closure_idx = codegen_current_closure_env_index(ctx, raw_var);
                        if (closure_idx >= 0) {
                            codegen_writeln(ctx, "hml_release(&%s);", var);
                            codegen_writeln(ctx, "%s = hml_closure_env_get(_closure_env, %d);",
                                          var, closure_idx);
                        }
                    }
                }
                codegen_writeln(ctx, "HmlValue %s = %s;", result, var);
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                // Fast path for i32, fallback to generic binary_op
                codegen_writeln(ctx, "%s = %s.type == HML_VAL_I32 ? hml_i32_dec(%s) : hml_value_dec(%s);", var, var, var, var);
                // If captured variable, update closure environment
                {
                    int env_index = codegen_current_closure_env_index(ctx, raw_var);
                    if (env_index >= 0) {
                        codegen_writeln(ctx, "hml_closure_env_set(_closure_env, %d, %s);", env_index, var);
                    }
                }
                codegen_sync_captured_var(ctx, raw_var, var);
                if (safe_var) free(safe_var);
            } else if (expr->as.postfix_dec.operand->type == EXPR_INDEX) {
                // arr[i]--
                char *arr = codegen_expr(ctx, expr->as.postfix_dec.operand->as.index.object);
                char *idx = codegen_expr(ctx, expr->as.postfix_dec.operand->as.index.index);
                char *old_val = codegen_temp(ctx);
                char *new_val = codegen_temp(ctx);
                codegen_writeln(ctx, "HmlValue %s = hml_array_get(%s, %s);", old_val, arr, idx);
                codegen_writeln(ctx, "HmlValue %s = %s;", result, old_val);  // Return old value
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                codegen_writeln(ctx, "HmlValue %s = %s.type == HML_VAL_I32 ? hml_i32_dec(%s) : hml_value_dec(%s);", new_val, old_val, old_val, old_val);
                codegen_writeln(ctx, "hml_array_set(%s, %s, %s);", arr, idx, new_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", old_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", new_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", idx);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", arr);
                free(arr); free(idx); free(old_val); free(new_val);
            } else if (expr->as.postfix_dec.operand->type == EXPR_GET_PROPERTY) {
                // obj.prop--
                char *obj = codegen_expr(ctx, expr->as.postfix_dec.operand->as.get_property.object);
                const char *prop = expr->as.postfix_dec.operand->as.get_property.property;
                char *old_val = codegen_temp(ctx);
                char *new_val = codegen_temp(ctx);
                codegen_writeln(ctx, "HmlValue %s = hml_object_get_field(%s, \"%s\");", old_val, obj, prop);
                codegen_writeln(ctx, "HmlValue %s = %s;", result, old_val);  // Return old value
                codegen_writeln(ctx, "hml_retain_if_needed(&%s);", result);
                codegen_writeln(ctx, "HmlValue %s = %s.type == HML_VAL_I32 ? hml_i32_dec(%s) : hml_value_dec(%s);", new_val, old_val, old_val, old_val);
                codegen_writeln(ctx, "hml_object_set_field(%s, \"%s\", %s);", obj, prop, new_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", old_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", new_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", obj);
                free(obj); free(old_val); free(new_val);
            } else {
                codegen_writeln(ctx, "hml_runtime_error(\"Invalid operand for --\");");
                codegen_writeln(ctx, "HmlValue %s = hml_val_null();", result);
            }
            break;
        }

        case EXPR_STRING_INTERPOLATION: {
            // Build the string by concatenating parts
            emit_literal(ctx, result, "", 0);

            for (int i = 0; i <= expr->as.string_interpolation.num_parts; i++) {
                // Add string part (there are num_parts+1 string parts)
                if (expr->as.string_interpolation.string_parts[i] &&
                    strlen(expr->as.string_interpolation.string_parts[i]) > 0) {
                    char *part_temp = codegen_temp(ctx);
                    emit_literal(ctx, part_temp, expr->as.string_interpolation.string_parts[i], 0);
                    codegen_writeln(ctx, "HmlValue _concat%d = hml_string_concat(%s, %s);", ctx->temp_counter, result, part_temp);
                    codegen_writeln(ctx, "hml_release(&%s);", result);
                    codegen_writeln(ctx, "hml_release(&%s);", part_temp);
                    codegen_writeln(ctx, "%s = _concat%d;", result, ctx->temp_counter);
                    free(part_temp);
                }

                // Add expression part (there are num_parts expression parts)
                // Use display concat: ${[1,2]} renders "[1, 2]" like the interpreter
                if (i < expr->as.string_interpolation.num_parts) {
                    char *expr_val = codegen_expr(ctx, expr->as.string_interpolation.expr_parts[i]);
                    codegen_writeln(ctx, "HmlValue _concat%d = hml_string_concat_display(%s, %s);", ctx->temp_counter, result, expr_val);
                    codegen_writeln(ctx, "hml_release(&%s);", result);
                    codegen_writeln(ctx, "hml_release(&%s);", expr_val);
                    codegen_writeln(ctx, "%s = _concat%d;", result, ctx->temp_counter);
                    free(expr_val);
                }
            }
            break;
        }

        case EXPR_AWAIT: {
            // await expr - if value is a task, join it; otherwise return as-is
            char *awaited = codegen_expr(ctx, expr->as.await_expr.awaited_expr);
            codegen_writeln(ctx, "HmlValue %s;", result);
            codegen_writeln(ctx, "if (%s.type == HML_VAL_TASK) {", awaited);
            codegen_indent_inc(ctx);
            codegen_writeln(ctx, "%s = hml_join(%s);", result, awaited);
            codegen_writeln(ctx, "hml_release(&%s);", awaited);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "} else {");
            codegen_indent_inc(ctx);
            codegen_writeln(ctx, "%s = %s;", result, awaited);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");
            free(awaited);
            break;
        }

        case EXPR_NULL_COALESCE: {
            // left ?? right
            char *left = codegen_expr(ctx, expr->as.null_coalesce.left);
            codegen_writeln(ctx, "HmlValue %s;", result);
            codegen_writeln(ctx, "if (!hml_is_null(%s)) {", left);
            codegen_indent_inc(ctx);
            codegen_writeln(ctx, "%s = %s;", result, left);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "} else {");
            codegen_indent_inc(ctx);
            codegen_writeln(ctx, "hml_release(&%s);", left);
            char *right = codegen_expr(ctx, expr->as.null_coalesce.right);
            codegen_writeln(ctx, "%s = %s;", result, right);
            free(right);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");
            free(left);
            break;
        }

        case EXPR_OPTIONAL_CHAIN: {
            // obj?.property or obj?.[index] or obj?.method()
            char *obj = codegen_expr(ctx, expr->as.optional_chain.object);
            codegen_writeln(ctx, "HmlValue %s;", result);
            codegen_writeln(ctx, "if (hml_is_null(%s)) {", obj);
            codegen_indent_inc(ctx);
            codegen_writeln(ctx, "%s = hml_val_null();", result);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "} else {");
            codegen_indent_inc(ctx);

            if (expr->as.optional_chain.is_property) {
                // obj?.property - check for built-in properties like .length
                const char *prop = expr->as.optional_chain.property;
                if (strcmp(prop, "length") == 0) {
                    codegen_writeln(ctx, "if (%s.type == HML_VAL_ARRAY) {", obj);
                    codegen_indent_inc(ctx);
                    codegen_writeln(ctx, "%s = hml_array_length(%s);", result, obj);
                    codegen_indent_dec(ctx);
                    codegen_writeln(ctx, "} else if (%s.type == HML_VAL_STRING) {", obj);
                    codegen_indent_inc(ctx);
                    codegen_writeln(ctx, "%s = hml_string_length(%s);", result, obj);
                    codegen_indent_dec(ctx);
                    codegen_writeln(ctx, "} else if (%s.type == HML_VAL_BUFFER) {", obj);
                    codegen_indent_inc(ctx);
                    codegen_writeln(ctx, "%s = hml_buffer_length(%s);", result, obj);
                    codegen_indent_dec(ctx);
                    codegen_writeln(ctx, "} else {");
                    codegen_indent_inc(ctx);
                    codegen_writeln(ctx, "%s = hml_object_get_field(%s, \"length\");", result, obj);
                    codegen_indent_dec(ctx);
                    codegen_writeln(ctx, "}");
                } else {
                    codegen_writeln(ctx, "%s = hml_object_get_field(%s, \"%s\");", result, obj, prop);
                }
            } else if (expr->as.optional_chain.is_call) {
                // obj?.(args) - call obj directly if not null
                int num_args = expr->as.optional_chain.num_args;
                int args_counter = ctx->temp_counter++;

                // Evaluate arguments
                char **arg_temps = NULL;
                if (num_args > 0) {
                    arg_temps = malloc(num_args * sizeof(char*));
                    if (!arg_temps) {
                        codegen_error(ctx, 0, "Memory allocation failed for optional chain call arguments");
                        free(result);
                        free(obj);
                        return strdup("hml_val_null()");
                    }
                }
                for (int i = 0; i < num_args; i++) {
                    arg_temps[i] = codegen_expr(ctx, expr->as.optional_chain.args[i]);
                }

                // Build args array and call
                if (num_args > 0) {
                    codegen_writeln(ctx, "HmlValue _args%d[%d];", args_counter, num_args);
                    for (int i = 0; i < num_args; i++) {
                        codegen_writeln(ctx, "_args%d[%d] = %s;", args_counter, i, arg_temps[i]);
                    }
                    codegen_writeln(ctx, "%s = hml_call_function(%s, _args%d, %d);",
                                  result, obj, args_counter, num_args);
                } else {
                    codegen_writeln(ctx, "%s = hml_call_function(%s, NULL, 0);", result, obj);
                }

                // Release argument temporaries
                for (int i = 0; i < num_args; i++) {
                    codegen_writeln(ctx, "hml_release(&%s);", arg_temps[i]);
                    free(arg_temps[i]);
                }
                free(arg_temps);
            } else {
                // obj?.[index] or obj?[index]
                char *idx = codegen_expr(ctx, expr->as.optional_chain.index);
                codegen_writeln(ctx, "if (%s.type == HML_VAL_OBJECT && %s.type == HML_VAL_STRING) {", obj, idx);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_object_get_field(%s, %s.as.as_string->data);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_OBJECT) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_object_get_field_coerce(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_ARRAY) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_array_get(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_STRING) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_string_index(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else if (%s.type == HML_VAL_BUFFER) {", obj);
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_buffer_get(%s, %s);", result, obj, idx);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "%s = hml_val_null();", result);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
                codegen_writeln(ctx, "hml_release(&%s);", idx);
                free(idx);
            }

            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");
            codegen_writeln(ctx, "hml_release(&%s);", obj);
            free(obj);
            break;
        }

        case EXPR_MATCH: {
            // Match expression: match (scrutinee) { pattern => body, ... }
            char *scrutinee = codegen_expr(ctx, expr->as.match_expr.scrutinee);
            codegen_writeln(ctx, "HmlValue %s;", result);

            // Generate labels for each arm and the end
            char **arm_labels = NULL;
            if (expr->as.match_expr.num_arms > 0) {
                arm_labels = malloc(expr->as.match_expr.num_arms * sizeof(char*));
                if (!arm_labels) {
                    codegen_error(ctx, 0, "Memory allocation failed for match expression arm labels");
                    free(result);
                    free(scrutinee);
                    return strdup("hml_val_null()");
                }
            }
            char *end_label = codegen_label(ctx);
            char *no_match_label = codegen_label(ctx);

            for (int i = 0; i < expr->as.match_expr.num_arms; i++) {
                arm_labels[i] = codegen_label(ctx);
            }

            // Generate pattern matching code for each arm
            for (int i = 0; i < expr->as.match_expr.num_arms; i++) {
                MatchArm *arm = &expr->as.match_expr.arms[i];
                char *next_arm = (i + 1 < expr->as.match_expr.num_arms) ? arm_labels[i + 1] : no_match_label;

                codegen_writeln(ctx, "// Match arm %d", i);
                codegen_writeln(ctx, "%s:;", arm_labels[i]);
                int arm_locals_start = ctx->num_locals;
                int arm_unbox_mark = codegen_match_unbox_mark();
                codegen_push_scope(ctx);
                codegen_writeln(ctx, "{");
                codegen_indent_inc(ctx);

                // Generate pattern match condition
                codegen_pattern_match(ctx, arm->pattern, scrutinee, next_arm);

                // Locals added by the pattern are bindings (e.g. `n`, destructured
                // fields/elements). They each hold a retained reference that must be
                // released when the arm finishes, otherwise every successful match
                // leaks the bound heap values.
                int arm_bindings_end = ctx->num_locals;

                // Generate guard check if present
                if (arm->guard) {
                    char *guard_val = codegen_expr(ctx, arm->guard);
                    codegen_writeln(ctx, "if (!hml_to_bool(%s)) {", guard_val);
                    codegen_indent_inc(ctx);
                    codegen_writeln(ctx, "hml_release(&%s);", guard_val);
                    // Release bindings created by the pattern before jumping away.
                    codegen_release_locals_range(ctx, arm_locals_start, arm_bindings_end);
                    codegen_writeln(ctx, "goto %s;", next_arm);
                    codegen_indent_dec(ctx);
                    codegen_writeln(ctx, "}");
                    codegen_writeln(ctx, "hml_release(&%s);", guard_val);
                    free(guard_val);
                }

                // Evaluate body and store result. The body retains its own value
                // (codegen_expr returns an owned temp), so the result is independent
                // of the pattern bindings and they can be safely released below.
                char *body_val = codegen_expr(ctx, arm->body);
                codegen_writeln(ctx, "%s = %s;", result, body_val);
                free(body_val);

                // Release pattern bindings now that the body result is captured.
                codegen_release_locals_range(ctx, arm_locals_start, arm_bindings_end);

                // Jump to end
                codegen_writeln(ctx, "goto %s;", end_label);

                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
                // Restore num_locals (match arm bindings are out of C scope)
                ctx->num_locals = arm_locals_start;
                codegen_pop_scope(ctx);
                codegen_match_unbox_restore(ctx, arm_unbox_mark);
            }

            // No match - runtime error
            codegen_writeln(ctx, "%s:;", no_match_label);
            codegen_writeln(ctx, "hml_runtime_error(\"No pattern matched in match expression\");");
            codegen_writeln(ctx, "%s = hml_val_null();", result);

            // End label
            codegen_writeln(ctx, "%s:;", end_label);

            // Cleanup
            codegen_writeln(ctx, "hml_release(&%s);", scrutinee);
            free(scrutinee);

            for (int i = 0; i < expr->as.match_expr.num_arms; i++) {
                free(arm_labels[i]);
            }
            free(arm_labels);
            free(end_label);
            free(no_match_label);
            break;
        }

        default:
            codegen_error(ctx, expr->line, "unsupported expression type %d", expr->type);
            codegen_writeln(ctx, "HmlValue %s = hml_val_null();", result);
            break;
    }

    return result;
}


