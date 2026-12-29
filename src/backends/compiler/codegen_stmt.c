/*
 * Hemlock Code Generator - Statement Code Generation
 *
 * Handles code generation for all statement types.
 */

#include "codegen_internal.h"
#include "frontend/annotations.h"

// ========== STATEMENT CODE GENERATION ==========

static char *codegen_emit_condition_bool(CodegenContext *ctx, Expr *condition) {
    char *cond_val = codegen_expr(ctx, condition);
    char *cond_bool = codegen_temp(ctx);
    codegen_writeln(ctx, "int %s = hml_to_bool(%s);", cond_bool, cond_val);
    codegen_writeln(ctx, "hml_release(&%s);", cond_val);
    free(cond_val);
    return cond_bool;
}

void codegen_emit_typed_init(CodegenContext *ctx, const char *target, const char *value,
                             Type *type_annotation, int declare_const) {
    char *converted = codegen_temp(ctx);
    int assigned = 0;

    if (type_annotation && type_annotation->kind == TYPE_CUSTOM_OBJECT && type_annotation->type_name) {
        const char *custom_name = type_annotation->type_name;
        CheckedType *resolved_type = NULL;
        if (ctx->type_ctx) {
            TypeAliasDef *alias = type_check_lookup_type_alias(ctx->type_ctx, custom_name);
            if (alias && alias->aliased_type) {
                resolved_type = alias->aliased_type;
            }
        }
        if (resolved_type) {
            const char *hml_type = NULL;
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
                    if (resolved_type->type_name) {
                        codegen_writeln(ctx, "HmlValue %s = hml_validate_object_type(%s, \"%s\");",
                                      converted, value, resolved_type->type_name);
                        assigned = 1;
                    }
                    break;
                default:
                    break;
            }
            if (hml_type) {
                if (type_annotation->nullable) {
                    codegen_writeln(ctx, "HmlValue %s = (%s.type == HML_VAL_NULL) ? %s : hml_convert_to_type(%s, %s);",
                                  converted, value, value, value, hml_type);
                } else {
                    codegen_writeln(ctx, "HmlValue %s = hml_convert_to_type(%s, %s);",
                                  converted, value, hml_type);
                }
                assigned = 1;
            }
        } else {
            const char *builtin_val =
                is_user_defined_type_name(ctx->type_ctx, custom_name)
                ? NULL : builtin_type_name_to_hml_val(custom_name);
            int is_enum = 0;
            if (!builtin_val && ctx->type_ctx) {
                is_enum = (type_check_lookup_enum(ctx->type_ctx, custom_name) != NULL);
            }
            if (builtin_val) {
                if (type_annotation->nullable) {
                    codegen_writeln(ctx, "HmlValue %s = (%s.type == HML_VAL_NULL) ? %s : hml_convert_to_type(%s, %s);",
                                  converted, value, value, value, builtin_val);
                } else {
                    codegen_writeln(ctx, "HmlValue %s = hml_convert_to_type(%s, %s);",
                                  converted, value, builtin_val);
                }
                assigned = 1;
            } else if (is_enum) {
                codegen_writeln(ctx, "HmlValue %s = hml_validate_enum_value(%s, \"%s\");",
                              converted, value, custom_name);
                assigned = 1;
            } else {
                if (type_annotation->nullable) {
                    codegen_writeln(ctx, "HmlValue %s = (%s.type == HML_VAL_NULL) ? %s : hml_validate_object_type(%s, \"%s\");",
                                  converted, value, value, value, custom_name);
                } else {
                    codegen_writeln(ctx, "HmlValue %s = hml_validate_object_type(%s, \"%s\");",
                                  converted, value, custom_name);
                }
                assigned = 1;
            }
        }
    } else if (type_annotation && type_annotation->kind == TYPE_COMPOUND) {
        codegen_writeln(ctx, "HmlValue %s = %s;", converted, value);
        for (int i = 0; i < type_annotation->num_compound_types; i++) {
            Type *constituent = type_annotation->compound_types[i];
            if (constituent->kind == TYPE_CUSTOM_OBJECT && constituent->type_name) {
                codegen_writeln(ctx, "%s = hml_validate_object_type(%s, \"%s\");",
                              converted, converted, constituent->type_name);
            }
        }
        assigned = 1;
    } else if (type_annotation && type_annotation->kind == TYPE_ARRAY) {
        Type *elem_type = type_annotation->element_type;
        if (elem_type && elem_type->kind == TYPE_CUSTOM_OBJECT && elem_type->type_name) {
            const char *elem_builtin =
                is_user_defined_type_name(ctx->type_ctx, elem_type->type_name)
                ? NULL : builtin_type_name_to_hml_val(elem_type->type_name);
            if (elem_builtin) {
                codegen_writeln(ctx, "HmlValue %s = hml_validate_typed_array(%s, %s);",
                              converted, value, elem_builtin);
            } else {
                codegen_writeln(ctx, "HmlValue %s = hml_validate_typed_array_object(%s, \"%s\");",
                              converted, value, elem_type->type_name);
            }
        } else {
            const char *hml_type = elem_type ? type_kind_to_hml_val(elem_type->kind) : NULL;
            if (!hml_type) hml_type = "HML_VAL_NULL";
            codegen_writeln(ctx, "HmlValue %s = hml_validate_typed_array(%s, %s);",
                          converted, value, hml_type);
        }
        assigned = 1;
    } else if (type_annotation) {
        const char *hml_type = type_kind_to_hml_val(type_annotation->kind);
        if (hml_type) {
            if (type_annotation->nullable) {
                codegen_writeln(ctx, "HmlValue %s = (%s.type == HML_VAL_NULL) ? %s : hml_convert_to_type(%s, %s);",
                              converted, value, value, value, hml_type);
            } else {
                codegen_writeln(ctx, "HmlValue %s = hml_convert_to_type(%s, %s);",
                              converted, value, hml_type);
            }
            assigned = 1;
        }
    }

    const char *final_val = assigned ? converted : value;
    if (declare_const) {
        codegen_writeln(ctx, "const HmlValue %s = %s;", target, final_val);
    } else {
        codegen_writeln(ctx, "%s = %s;", target, final_val);
    }
    free(converted);
}

// ========== JUMPS THROUGH TRY-FINALLY ==========

// Determine whether the innermost try-finally context lies between the
// current emission point and a break/continue target - i.e. the jump would
// leave the try body, so the finally block must run first. Returns the
// context index (always the innermost) or -1. Outer finally blocks are
// handled recursively: the post-finally dispatch re-emits the jump, which
// performs this check again against the then-innermost context.
static int jump_crosses_finally(CodegenContext *ctx, int is_break, const char *label) {
    int d = ctx->try_finally_depth - 1;
    if (d < 0) return -1;
    if (label) {
        // Labeled jump: crossed iff the try-finally lives inside the target
        // labeled loop's body.
        for (int i = ctx->loop_label_depth - 1; i >= 0; i--) {
            if (strcmp(ctx->loop_labels[i], label) == 0) {
                return ctx->tf_loop_body[d] > ctx->loop_label_loop_body[i] ? d : -1;
            }
        }
        return -1;
    }
    if (is_break) {
        // If the break targets a switch, crossed iff the try-finally was
        // entered inside that switch (and not inside a deeper loop).
        if (codegen_get_switch_end_label(ctx)) {
            return (ctx->tf_switch_depth[d] == ctx->switch_depth &&
                    ctx->tf_loop_body[d] == ctx->loop_body_depth) ? d : -1;
        }
    }
    // Loop-targeted break, or unlabeled continue: crossed iff the
    // try-finally was entered inside the innermost loop's body.
    return ctx->tf_loop_body[d] == ctx->loop_body_depth ? d : -1;
}

// Route a jump through the innermost finally block: release locals declared
// inside the try body (the goto skips the block-exit releases), pop the
// exception contexts between here and the finally's try, record the pending
// action, and jump to the finally label. The post-finally dispatch re-emits
// the jump.
static void emit_jump_via_finally(CodegenContext *ctx, int tf_index, int action_code) {
    codegen_release_locals_range(ctx, ctx->tf_num_locals[tf_index], ctx->num_locals);
    codegen_emit_exception_pops(ctx, ctx->try_body_depth - ctx->tf_try_depth[tf_index]);
    codegen_writeln(ctx, "%s = %d;", ctx->has_return_vars[tf_index], action_code);
    codegen_writeln(ctx, "goto %s;", ctx->finally_labels[tf_index]);
}

// Emit a break statement (label may be NULL). Called from STMT_BREAK and
// from the post-finally dispatch chain (re-emitting a pending break at the
// try statement's lexical position).
static void emit_break_stmt(CodegenContext *ctx, const char *label, int line) {
    if (label) {
        int tf = jump_crosses_finally(ctx, 1, label);
        if (tf >= 0) {
            emit_jump_via_finally(ctx, tf,
                codegen_try_finally_pending_code(ctx, 0, label));
            return;
        }
        // Labeled break: clean up all locals from here to the target loop
        codegen_emit_labeled_break_cleanup(ctx, label);
        // Pop exception contexts pushed by try-bodies nested inside
        // the target labeled loop.
        codegen_emit_labeled_break_try_pops(ctx, label);
        // Write back any unboxed main-var shadows this goto exits.
        codegen_emit_labeled_jump_shadow_writeback(ctx, label);
        const char *target = codegen_get_labeled_break(ctx, label);
        if (target) {
            codegen_writeln(ctx, "goto %s;", target);
        } else {
            codegen_error(ctx, line, "Unknown loop label '%s'", label);
        }
    } else {
        int tf = jump_crosses_finally(ctx, 1, NULL);
        if (tf >= 0) {
            emit_jump_via_finally(ctx, tf, 2);
            return;
        }
        // Unlabeled break: clean up block-scoped locals in the loop body
        const char *switch_end = codegen_get_switch_end_label(ctx);
        if (!switch_end) {
            codegen_emit_break_cleanup(ctx);
            // Pop exception contexts pushed by try-bodies nested inside
            // the innermost loop being broken out of.
            codegen_emit_break_try_pops(ctx);
        }
        // If inside a switch, use goto to exit (so continue still works for loops)
        if (switch_end) {
            codegen_writeln(ctx, "goto %s;", switch_end);
        } else {
            codegen_writeln(ctx, "break;");
        }
    }
}

// Emit a continue statement (label may be NULL). Same dual use as
// emit_break_stmt.
static void emit_continue_stmt(CodegenContext *ctx, const char *label, int line) {
    if (label) {
        int tf = jump_crosses_finally(ctx, 0, label);
        if (tf >= 0) {
            emit_jump_via_finally(ctx, tf,
                codegen_try_finally_pending_code(ctx, 1, label));
            return;
        }
        // Labeled continue: clean up locals from here down to the
        // target loop's BODY entry. Unlike a labeled break, the
        // target loop keeps running, so its own state (for-in
        // iterable temp, loop variables) must stay alive.
        codegen_emit_labeled_continue_cleanup(ctx, label);
        // Pop exception contexts pushed by try-bodies nested inside
        // the target labeled loop.
        codegen_emit_labeled_break_try_pops(ctx, label);
        // Write back any unboxed main-var shadows this goto exits.
        codegen_emit_labeled_jump_shadow_writeback(ctx, label);
        const char *target = codegen_get_labeled_continue(ctx, label);
        if (target) {
            codegen_writeln(ctx, "goto %s;", target);
        } else {
            codegen_error(ctx, line, "Unknown loop label '%s'", label);
        }
    } else {
        int tf = jump_crosses_finally(ctx, 0, NULL);
        if (tf >= 0) {
            emit_jump_via_finally(ctx, tf, 3);
            return;
        }
        // Unlabeled continue: clean up block-scoped locals in the loop body
        codegen_emit_break_cleanup(ctx);
        // Pop exception contexts pushed by try-bodies nested inside
        // the innermost loop being continued.
        codegen_emit_break_try_pops(ctx);
        // If inside a for loop, use goto to jump to before the increment
        const char *for_continue = codegen_get_for_continue_label(ctx);
        if (for_continue) {
            codegen_writeln(ctx, "goto %s;", for_continue);
        } else {
            codegen_writeln(ctx, "continue;");
        }
    }
}

// Only dispatch here. The ordered case bodies and all cleanup labels are
// shared with the lazy comparison path, including fall-through past default.
typedef struct {
    int64_t value;
    int index;
} SwitchKey;

static int compare_switch_keys(const void *a, const void *b) {
    int64_t x = ((const SwitchKey *)a)->value;
    int64_t y = ((const SwitchKey *)b)->value;
    return (x > y) - (x < y);
}

static int switch_integer(Expr *e, int64_t *out) {
    if (e->type != EXPR_NUMBER || e->as.number.is_float || e->as.number.is_u64) return 0;
    *out = e->as.number.int_value;
    return 1;
}

// Enum namespaces are objects. Only fold unshadowed, unmodified declarations
// with literal initializers and representable i32 auto-increments.
static int switch_enum_value(Stmt *decl, const char *member, int64_t *out) {
    int64_t value = 0;
    for (int i = 0; i < decl->as.enum_decl.num_variants; i++, value++) {
        Expr *init = decl->as.enum_decl.variant_values[i];
        if (init && !switch_integer(init, &value)) return 0;
        if (value < INT32_MIN || value > INT32_MAX) return 0;
        if (strcmp(decl->as.enum_decl.variant_names[i], member) == 0) {
            *out = value;
            return 1;
        }
    }
    return 0;
}

// Returns true when dispatch covers every possible subject (runes).
static int emit_switch_dispatch(CodegenContext *ctx, Stmt *stmt, const char *subject,
                                char **labels, const char *miss) {
    int n = stmt->as.switch_stmt.num_cases;
    if (!n) return 0;
    SwitchKey *keys = malloc(sizeof(*keys) * n);
    if (!keys) return 0; // The ordinary chain still works.
    int count = 0, runes = 0;
    Stmt *enum_decl = NULL;
    for (int i = 0; i < n; i++) {
        Expr *e = stmt->as.switch_stmt.case_values[i];
        if (!e) continue;
        if (count && runes != (e->type == EXPR_RUNE)) goto done;
        runes = e->type == EXPR_RUNE;
        int64_t value;
        if (runes) {
            value = e->as.rune;
        } else if (e->type == EXPR_GET_PROPERTY && e->as.get_property.object->type == EXPR_IDENT) {
            const char *name = e->as.get_property.object->as.ident.name;
            Stmt *decl = codegen_constant_enum(ctx, name);
            if (!decl || (enum_decl && decl != enum_decl) ||
                !switch_enum_value(decl, e->as.get_property.property, &value)) goto done;
            enum_decl = decl;
        } else if (!switch_integer(e, &value)) {
            goto done;
        }
        keys[count++] = (SwitchKey){value, i};
    }
    if (!count) goto done;
    qsort(keys, count, sizeof(*keys), compare_switch_keys);
    for (int i = 1; i < count; i++) {
        if (keys[i].value == keys[i-1].value) goto done;
    }

    if (runes) {
        codegen_writeln(ctx, "if (%s.type != HML_VAL_RUNE) goto %s;", subject, miss);
        codegen_writeln(ctx, "switch (%s.as.as_rune) {", subject);
    } else {
        // A function can be called before the enum's initializer runs.
        codegen_indent(ctx);
        codegen_write(ctx, "if (hml_is_int_switchable(%s)", subject);
        if (enum_decl) codegen_write(ctx, " && _main_%s.type == HML_VAL_OBJECT", enum_decl->as.enum_decl.name);
        codegen_write(ctx, ") {\n");
        codegen_indent_inc(ctx);
        codegen_writeln(ctx, "switch (hml_to_i64(%s)) {", subject);
    }
    codegen_indent_inc(ctx);
    for (int i = 0; i < count; i++) {
        char buf[32];
        codegen_format_i64(buf, sizeof(buf), keys[i].value);
        codegen_writeln(ctx, "case %s: goto %s;", buf, labels[keys[i].index]);
    }
    codegen_writeln(ctx, "default: goto %s;", miss);
    codegen_indent_dec(ctx);
    codegen_writeln(ctx, "}");
    if (!runes) {
        codegen_indent_dec(ctx);
        codegen_writeln(ctx, "}");
    }
    free(keys);
    return runes;
done:
    free(keys);
    return 0;
}

// ========== RANGE-CHECK ELIMINATION & TYPED-ARRAY LOOP HOISTING ==========

#define RANGE_ELIM_MAX_MUTATED 64

typedef enum {
    RANGE_BOUND_NONE = 0,
    RANGE_BOUND_ARR_LEN,
    RANGE_BOUND_IDENT,
    RANGE_BOUND_CONST
} RangeBoundKind;

typedef struct {
    const char *counter_name;
    int32_t init_val;
    RangeBoundKind bound_kind;
    const char *bound_ident;    // For ARR_LEN (array name) or IDENT (var name)
    int32_t bound_const;        // For CONST
    const char *arrays[HML_MAX_RANGE_ELIM_ARRAYS];
    int num_arrays;
    const char *scalars[HML_MAX_RANGE_ELIM_SCALARS];
    int num_scalars;
    const char *mutated[RANGE_ELIM_MAX_MUTATED];
    int num_mutated;
    const char *declared_in_body[RANGE_ELIM_MAX_MUTATED];
    int num_declared_in_body;
    int has_early_exit;         // 1 if body has return/throw/labeled break/continue
} RangeElimPlan;

static int range_elim_name_in_list(const char **list, int count, const char *name) {
    for (int i = 0; i < count; i++) {
        if (strcmp(list[i], name) == 0) return 1;
    }
    return 0;
}

static int range_elim_add_mutated(RangeElimPlan *plan, const char *name) {
    if (!name) return 1;
    if (range_elim_name_in_list(plan->mutated, plan->num_mutated, name)) return 1;
    if (plan->num_mutated >= RANGE_ELIM_MAX_MUTATED) return 0;
    plan->mutated[plan->num_mutated++] = name;
    return 1;
}

static int range_elim_add_declared(RangeElimPlan *plan, const char *name) {
    if (!name) return 1;
    if (range_elim_name_in_list(plan->declared_in_body, plan->num_declared_in_body, name)) return 1;
    if (plan->num_declared_in_body >= RANGE_ELIM_MAX_MUTATED) return 0;
    plan->declared_in_body[plan->num_declared_in_body++] = name;
    return 1;
}

static int range_elim_add_array(RangeElimPlan *plan, const char *name) {
    if (!name) return 0;
    if (range_elim_name_in_list(plan->arrays, plan->num_arrays, name)) return 1;
    if (plan->num_arrays >= HML_MAX_RANGE_ELIM_ARRAYS) return 0;
    plan->arrays[plan->num_arrays++] = name;
    return 1;
}

static void range_elim_add_scalar(RangeElimPlan *plan, const char *name) {
    if (!name) return;
    if (range_elim_name_in_list(plan->scalars, plan->num_scalars, name)) return;
    if (plan->num_scalars >= HML_MAX_RANGE_ELIM_SCALARS) return;
    plan->scalars[plan->num_scalars++] = name;
}

// Resolve a Hemlock variable name to a plain C HmlValue identifier (no pointer
// dereference, no closure env lookup, no unboxed scalar). Returns 1 on success.
static int range_elim_resolve_hml_var(CodegenContext *ctx, const char *name,
                                      char *out_buf, size_t buf_size) {
    if (!name || !out_buf || buf_size == 0) return 0;
    if (codegen_is_ref_param(ctx, name)) return 0;
    if (codegen_current_closure_env_index(ctx, name) >= 0) return 0;
    if (codegen_captured_var_env_index(ctx, name) >= 0) return 0;
    if (codegen_find_range_elim_counter(ctx, name)) return 0;

    if (codegen_is_shadow(ctx, name) ||
        (codegen_is_local(ctx, name) &&
         (ctx->current_module || ctx->in_function || !codegen_is_main_var(ctx, name)))) {
        // Must be a boxed HmlValue (params are always boxed; unboxed locals are not)
        if (!codegen_is_func_param(ctx, name) && ctx->type_ctx &&
            type_check_get_unboxable(ctx->type_ctx, name) != CHECKED_UNKNOWN) {
            return 0;
        }
        char *safe = codegen_sanitize_ident(name);
        snprintf(out_buf, buf_size, "%s", safe);
        free(safe);
        return 1;
    }

    if (!ctx->current_module && codegen_is_main_var(ctx, name) &&
        !codegen_find_main_import(ctx, name)) {
        // Skip if shadowed by an active while-loop unboxed main shadow
        for (int i = 0; i < ctx->num_unboxed_shadows; i++) {
            if (strcmp(ctx->unboxed_shadow_names[i], name) == 0) return 0;
        }
        snprintf(out_buf, buf_size, "_main_%s", name);
        return 1;
    }

    return 0;
}

static int range_elim_scan_stmt(CodegenContext *ctx, Stmt *stmt, RangeElimPlan *plan);

static int range_elim_scan_expr(CodegenContext *ctx, Expr *expr, RangeElimPlan *plan) {
    if (!expr) return 1;
    switch (expr->type) {
        case EXPR_NUMBER:
        case EXPR_BOOL:
        case EXPR_STRING:
        case EXPR_RUNE:
        case EXPR_NULL:
            return 1;

        case EXPR_IDENT:
            if (codegen_is_func_param(ctx, expr->as.ident.name) &&
                !codegen_is_ref_param(ctx, expr->as.ident.name) &&
                codegen_get_local_param_scalar_type(ctx, expr->as.ident.name) != CHECKED_UNKNOWN) {
                range_elim_add_scalar(plan, expr->as.ident.name);
            }
            return 1;

        case EXPR_BINARY:
            return range_elim_scan_expr(ctx, expr->as.binary.left, plan) &&
                   range_elim_scan_expr(ctx, expr->as.binary.right, plan);

        case EXPR_UNARY:
            return range_elim_scan_expr(ctx, expr->as.unary.operand, plan);

        case EXPR_TERNARY:
            return range_elim_scan_expr(ctx, expr->as.ternary.condition, plan) &&
                   range_elim_scan_expr(ctx, expr->as.ternary.true_expr, plan) &&
                   range_elim_scan_expr(ctx, expr->as.ternary.false_expr, plan);

        case EXPR_ASSIGN:
            if (!range_elim_add_mutated(plan, expr->as.assign.name)) return 0;
            return range_elim_scan_expr(ctx, expr->as.assign.value, plan);

        case EXPR_PREFIX_INC:
        case EXPR_PREFIX_DEC: {
            Expr *op = (expr->type == EXPR_PREFIX_INC) ? expr->as.prefix_inc.operand : expr->as.prefix_dec.operand;
            if (!op || op->type != EXPR_IDENT) return 0;
            // Mark in both mutated and declared_in_body so inc/dec targets are not accumulator-hoisted
            return range_elim_add_mutated(plan, op->as.ident.name) &&
                   range_elim_add_declared(plan, op->as.ident.name);
        }

        case EXPR_POSTFIX_INC:
        case EXPR_POSTFIX_DEC: {
            Expr *op = (expr->type == EXPR_POSTFIX_INC) ? expr->as.postfix_inc.operand : expr->as.postfix_dec.operand;
            if (!op || op->type != EXPR_IDENT) return 0;
            return range_elim_add_mutated(plan, op->as.ident.name) &&
                   range_elim_add_declared(plan, op->as.ident.name);
        }

        case EXPR_GET_PROPERTY:
            return range_elim_scan_expr(ctx, expr->as.get_property.object, plan);

        case EXPR_INDEX:
            if (expr->as.index.object && expr->as.index.object->type == EXPR_IDENT &&
                expr->as.index.index && expr->as.index.index->type == EXPR_IDENT &&
                strcmp(expr->as.index.index->as.ident.name, plan->counter_name) == 0) {
                if (!range_elim_add_array(plan, expr->as.index.object->as.ident.name)) return 0;
                return 1;
            }
            return range_elim_scan_expr(ctx, expr->as.index.object, plan) &&
                   range_elim_scan_expr(ctx, expr->as.index.index, plan);

        case EXPR_INDEX_ASSIGN:
            // Only allow in-bounds writes arr[counter] = val; any other index
            // assignment could target an aliased array out-of-bounds and grow
            // (realloc) its elements buffer or insert sparse holes.
            if (!expr->as.index_assign.object || expr->as.index_assign.object->type != EXPR_IDENT ||
                !expr->as.index_assign.index || expr->as.index_assign.index->type != EXPR_IDENT ||
                strcmp(expr->as.index_assign.index->as.ident.name, plan->counter_name) != 0) {
                return 0;
            }
            if (!range_elim_add_array(plan, expr->as.index_assign.object->as.ident.name)) return 0;
            return range_elim_scan_expr(ctx, expr->as.index_assign.value, plan);

        case EXPR_NULL_COALESCE:
            return range_elim_scan_expr(ctx, expr->as.null_coalesce.left, plan) &&
                   range_elim_scan_expr(ctx, expr->as.null_coalesce.right, plan);

        // Any call, closure, await, property write, or allocation/complex expr
        // could mutate or alias arrays or escape state — bail cleanly to fallback.
        default:
            return 0;
    }
}

static int range_elim_scan_stmt(CodegenContext *ctx, Stmt *stmt, RangeElimPlan *plan) {
    if (!stmt) return 1;
    switch (stmt->type) {
        case STMT_BLOCK:
            for (int i = 0; i < stmt->as.block.count; i++) {
                if (!range_elim_scan_stmt(ctx, stmt->as.block.statements[i], plan)) return 0;
            }
            return 1;

        case STMT_EXPR:
            return range_elim_scan_expr(ctx, stmt->as.expr, plan);

        case STMT_LET:
            if (!range_elim_add_mutated(plan, stmt->as.let.name)) return 0;
            if (!range_elim_add_declared(plan, stmt->as.let.name)) return 0;
            return range_elim_scan_expr(ctx, stmt->as.let.value, plan);

        case STMT_CONST:
            if (!range_elim_add_mutated(plan, stmt->as.const_stmt.name)) return 0;
            if (!range_elim_add_declared(plan, stmt->as.const_stmt.name)) return 0;
            return range_elim_scan_expr(ctx, stmt->as.const_stmt.value, plan);

        case STMT_IF:
            return range_elim_scan_expr(ctx, stmt->as.if_stmt.condition, plan) &&
                   range_elim_scan_stmt(ctx, stmt->as.if_stmt.then_branch, plan) &&
                   range_elim_scan_stmt(ctx, stmt->as.if_stmt.else_branch, plan);

        case STMT_WHILE:
            return range_elim_scan_expr(ctx, stmt->as.while_stmt.condition, plan) &&
                   range_elim_scan_stmt(ctx, stmt->as.while_stmt.body, plan);

        case STMT_LOOP:
            return range_elim_scan_stmt(ctx, stmt->as.loop_stmt.body, plan);

        case STMT_FOR:
            return range_elim_scan_stmt(ctx, stmt->as.for_loop.initializer, plan) &&
                   range_elim_scan_expr(ctx, stmt->as.for_loop.condition, plan) &&
                   range_elim_scan_expr(ctx, stmt->as.for_loop.increment, plan) &&
                   range_elim_scan_stmt(ctx, stmt->as.for_loop.body, plan);

        case STMT_RETURN:
            plan->has_early_exit = 1;
            return range_elim_scan_expr(ctx, stmt->as.return_stmt.value, plan);

        case STMT_THROW:
            plan->has_early_exit = 1;
            return range_elim_scan_expr(ctx, stmt->as.throw_stmt.value, plan);

        case STMT_BREAK:
            if (stmt->as.break_stmt.label != NULL) plan->has_early_exit = 1;
            return 1;

        case STMT_CONTINUE:
            if (stmt->as.continue_stmt.label != NULL) plan->has_early_exit = 1;
            return 1;

        default:
            return 0;
    }
}

static int range_elim_is_unit_inc(Expr *inc, const char *counter_name) {
    if (!inc || !counter_name) return 0;
    if (inc->type == EXPR_POSTFIX_INC && inc->as.postfix_inc.operand &&
        inc->as.postfix_inc.operand->type == EXPR_IDENT &&
        strcmp(inc->as.postfix_inc.operand->as.ident.name, counter_name) == 0) {
        return 1;
    }
    if (inc->type == EXPR_PREFIX_INC && inc->as.prefix_inc.operand &&
        inc->as.prefix_inc.operand->type == EXPR_IDENT &&
        strcmp(inc->as.prefix_inc.operand->as.ident.name, counter_name) == 0) {
        return 1;
    }
    if (inc->type == EXPR_ASSIGN &&
        strcmp(inc->as.assign.name, counter_name) == 0 &&
        inc->as.assign.value && inc->as.assign.value->type == EXPR_BINARY &&
        inc->as.assign.value->as.binary.op == OP_ADD) {
        Expr *l = inc->as.assign.value->as.binary.left;
        Expr *r = inc->as.assign.value->as.binary.right;
        if (l && r && l->type == EXPR_IDENT && strcmp(l->as.ident.name, counter_name) == 0 &&
            r->type == EXPR_NUMBER && !r->as.number.is_float && !r->as.number.is_u64 &&
            r->as.number.int_value == 1) {
            return 1;
        }
        if (l && r && r->type == EXPR_IDENT && strcmp(r->as.ident.name, counter_name) == 0 &&
            l->type == EXPR_NUMBER && !l->as.number.is_float && !l->as.number.is_u64 &&
            l->as.number.int_value == 1) {
            return 1;
        }
    }
    return 0;
}

static const char *range_elim_hml_val_tag(CheckedTypeKind kind) {
    switch (kind) {
        case CHECKED_I32: return "HML_VAL_I32";
        case CHECKED_I64: return "HML_VAL_I64";
        case CHECKED_F32: return "HML_VAL_F32";
        case CHECKED_F64: return "HML_VAL_F64";
        default:          return NULL;
    }
}

static const char *range_elim_as_field(CheckedTypeKind kind) {
    switch (kind) {
        case CHECKED_I32: return "as_i32";
        case CHECKED_I64: return "as_i64";
        case CHECKED_F32: return "as_f32";
        case CHECKED_F64: return "as_f64";
        default:          return NULL;
    }
}

// Attempt to emit a guarded, range-check-eliminated fast path for a canonical
// `for (let i = <const>=0; i < <bound>; i++)` loop.
// Returns 1 if the fast path was emitted and an open `} else {` block was left
// for the caller to emit the normal fallback loop and close `} }`.
// Returns 0 if the loop is ineligible (nothing emitted).
static int try_emit_range_elim_for_loop(CodegenContext *ctx, Stmt *stmt,
                                        Annotation **for_ann, int for_ann_count) {
    if (!ctx->optimize || stmt->as.for_loop.label != NULL) return 0;

    // Limit versioning nesting depth to avoid exponential code growth
    int depth = 0;
    for (RangeElimScope *s = ctx->range_elim; s; s = s->parent) depth++;
    if (depth >= 2) return 0;

    // 1. Check initializer: `let i [: i32] = <non-negative int32 const>`
    Stmt *init = stmt->as.for_loop.initializer;
    if (!init || init->type != STMT_LET || !init->as.let.value) return 0;
    if (init->as.let.type_annotation && init->as.let.type_annotation->kind != TYPE_I32) return 0;
    Expr *init_expr = init->as.let.value;
    if (init_expr->type != EXPR_NUMBER || init_expr->as.number.is_float || init_expr->as.number.is_u64) return 0;
    if (init_expr->as.number.int_value < 0 || init_expr->as.number.int_value > INT32_MAX) return 0;

    RangeElimPlan plan;
    memset(&plan, 0, sizeof(plan));
    plan.counter_name = init->as.let.name;
    plan.init_val = (int32_t)init_expr->as.number.int_value;

    // 2. Check condition: `i < bound`
    Expr *cond = stmt->as.for_loop.condition;
    if (!cond || cond->type != EXPR_BINARY || cond->as.binary.op != OP_LESS) return 0;
    if (!cond->as.binary.left || cond->as.binary.left->type != EXPR_IDENT ||
        strcmp(cond->as.binary.left->as.ident.name, plan.counter_name) != 0) return 0;
    Expr *bound = cond->as.binary.right;
    if (!bound) return 0;

    char bound_c_var[CODEGEN_MANGLED_NAME_SIZE + 16];
    int bound_is_unboxed = 0;
    if (bound->type == EXPR_GET_PROPERTY &&
        bound->as.get_property.property &&
        strcmp(bound->as.get_property.property, "length") == 0 &&
        bound->as.get_property.object &&
        bound->as.get_property.object->type == EXPR_IDENT) {
        if (!range_elim_resolve_hml_var(ctx, bound->as.get_property.object->as.ident.name,
                                        bound_c_var, sizeof(bound_c_var))) {
            return 0;
        }
        plan.bound_kind = RANGE_BOUND_ARR_LEN;
        plan.bound_ident = bound->as.get_property.object->as.ident.name;
    } else if (bound->type == EXPR_IDENT) {
        const char *bname = bound->as.ident.name;
        if (ctx->type_ctx && !codegen_is_func_param(ctx, bname) &&
            codegen_is_local(ctx, bname)) {
            CheckedTypeKind bt = type_check_get_unboxable(ctx->type_ctx, bname);
            if (bt == CHECKED_I32 || bt == CHECKED_I64) {
                char *safe = codegen_sanitize_ident(bname);
                snprintf(bound_c_var, sizeof(bound_c_var), "%s", safe);
                free(safe);
                bound_is_unboxed = 1;
            }
        }
        if (!bound_is_unboxed &&
            !range_elim_resolve_hml_var(ctx, bname, bound_c_var, sizeof(bound_c_var))) {
            return 0;
        }
        plan.bound_kind = RANGE_BOUND_IDENT;
        plan.bound_ident = bname;
    } else if (bound->type == EXPR_NUMBER && !bound->as.number.is_float && !bound->as.number.is_u64 &&
               bound->as.number.int_value >= 0 && bound->as.number.int_value <= INT32_MAX) {
        plan.bound_kind = RANGE_BOUND_CONST;
        plan.bound_const = (int32_t)bound->as.number.int_value;
    } else {
        return 0;
    }

    // 3. Check unit increment (`i++`, `++i`, `i += 1`, `i = i + 1`)
    if (!range_elim_is_unit_inc(stmt->as.for_loop.increment, plan.counter_name)) return 0;

    // 4. Scan body for soundness and collect array/scalar candidates
    if (!range_elim_scan_stmt(ctx, stmt->as.for_loop.body, &plan)) return 0;
    if (plan.num_arrays == 0) return 0;
    if (range_elim_name_in_list(plan.mutated, plan.num_mutated, plan.counter_name)) return 0;
    if (plan.bound_ident && range_elim_name_in_list(plan.mutated, plan.num_mutated, plan.bound_ident)) return 0;

    // Verify every candidate array is non-mutated and resolves to a plain HmlValue var
    char arr_c_vars[HML_MAX_RANGE_ELIM_ARRAYS][CODEGEN_MANGLED_NAME_SIZE + 16];
    int arr_elem_types[HML_MAX_RANGE_ELIM_ARRAYS];
    for (int k = 0; k < plan.num_arrays; k++) {
        const char *aname = plan.arrays[k];
        if (range_elim_name_in_list(plan.mutated, plan.num_mutated, aname)) return 0;
        if (!range_elim_resolve_hml_var(ctx, aname, arr_c_vars[k], sizeof(arr_c_vars[k]))) return 0;
        int et = CHECKED_UNKNOWN;
        if (codegen_is_local(ctx, aname)) {
            et = codegen_get_local_array_elem_type(ctx, aname);
        } else if (!ctx->current_module && codegen_is_main_var(ctx, aname)) {
            et = codegen_get_main_array_elem_type(ctx, aname);
        }
        arr_elem_types[k] = et;
    }

    // Filter hoisted scalar parameters (drop any mutated or unresolvable)
    const char *scalar_names[HML_MAX_RANGE_ELIM_SCALARS];
    char scalar_c_vars[HML_MAX_RANGE_ELIM_SCALARS][CODEGEN_MANGLED_NAME_SIZE + 16];
    int scalar_types[HML_MAX_RANGE_ELIM_SCALARS];
    int scalar_is_mutable[HML_MAX_RANGE_ELIM_SCALARS];
    int num_hoisted_scalars = 0;
    for (int k = 0; k < plan.num_scalars; k++) {
        const char *sname = plan.scalars[k];
        if (strcmp(sname, plan.counter_name) == 0) continue;
        if (range_elim_name_in_list(plan.mutated, plan.num_mutated, sname)) continue;
        if (range_elim_name_in_list(plan.arrays, plan.num_arrays, sname)) continue;
        if (!range_elim_resolve_hml_var(ctx, sname, scalar_c_vars[num_hoisted_scalars],
                                        sizeof(scalar_c_vars[num_hoisted_scalars]))) continue;
        int st = codegen_get_local_param_scalar_type(ctx, sname);
        if (st == CHECKED_UNKNOWN) continue;
        scalar_names[num_hoisted_scalars] = sname;
        scalar_types[num_hoisted_scalars] = st;
        scalar_is_mutable[num_hoisted_scalars] = 0;
        num_hoisted_scalars++;
    }

    // Also hoist outer boxed local typed accumulators (e.g. `let s: f64 = 0.0;`)
    // when the loop has no early return/throw/labeled jump and enclosing function
    // has no try block (so register state never diverges from an enclosing catch).
    if (!plan.has_early_exit && !ctx->function_has_try && !ctx->range_elim) {
        for (int k = 0; k < plan.num_mutated && num_hoisted_scalars < HML_MAX_RANGE_ELIM_SCALARS; k++) {
            const char *mname = plan.mutated[k];
            if (strcmp(mname, plan.counter_name) == 0) continue;
            if (range_elim_name_in_list(plan.declared_in_body, plan.num_declared_in_body, mname)) continue;
            if (range_elim_name_in_list(plan.arrays, plan.num_arrays, mname)) continue;
            if (!codegen_is_local(ctx, mname) || codegen_is_func_param(ctx, mname)) continue;
            if (codegen_is_const(ctx, mname)) continue;
            const char *annot = codegen_get_local_annot(ctx, mname);
            if (!annot) continue;
            int st = CHECKED_UNKNOWN;
            if (strcmp(annot, "HML_VAL_I32") == 0) st = CHECKED_I32;
            else if (strcmp(annot, "HML_VAL_I64") == 0) st = CHECKED_I64;
            else if (strcmp(annot, "HML_VAL_F32") == 0) st = CHECKED_F32;
            else if (strcmp(annot, "HML_VAL_F64") == 0) st = CHECKED_F64;
            if (st == CHECKED_UNKNOWN) continue;
            if (!range_elim_resolve_hml_var(ctx, mname, scalar_c_vars[num_hoisted_scalars],
                                            sizeof(scalar_c_vars[num_hoisted_scalars]))) continue;
            scalar_names[num_hoisted_scalars] = mname;
            scalar_types[num_hoisted_scalars] = st;
            scalar_is_mutable[num_hoisted_scalars] = 1;
            num_hoisted_scalars++;
        }
    }

    // 5. Emit versioned fast path + open `else {` for fallback
    char *bound_var = codegen_temp(ctx);
    char *ok_var = codegen_temp(ctx);
    char *end_var = codegen_temp(ctx);
    char *ctr_var = codegen_temp(ctx);

    codegen_writeln(ctx, "{");
    codegen_indent_inc(ctx);
    codegen_writeln(ctx, "int64_t %s = 0;", bound_var);
    if (plan.bound_kind == RANGE_BOUND_ARR_LEN) {
        codegen_writeln(ctx, "int %s = (%s.type == HML_VAL_ARRAY && !atomic_load_explicit(&%s.as.as_array->freed, memory_order_relaxed));",
                        ok_var, bound_c_var, bound_c_var);
        codegen_writeln(ctx, "if (%s) %s = (int64_t)%s.as.as_array->length;", ok_var, bound_var, bound_c_var);
    } else if (plan.bound_kind == RANGE_BOUND_IDENT) {
        if (bound_is_unboxed) {
            codegen_writeln(ctx, "%s = (int64_t)%s;", bound_var, bound_c_var);
            codegen_writeln(ctx, "int %s = 1;", ok_var);
        } else {
            codegen_writeln(ctx, "int %s = (%s.type == HML_VAL_I32 ? ((%s = (int64_t)%s.as.as_i32), 1) : (%s.type == HML_VAL_I64 ? ((%s = %s.as.as_i64), 1) : 0));",
                            ok_var, bound_c_var, bound_var, bound_c_var, bound_c_var, bound_var, bound_c_var);
        }
    } else {
        codegen_writeln(ctx, "%s = %d;", bound_var, plan.bound_const);
        codegen_writeln(ctx, "int %s = 1;", ok_var);
    }

    // Emit pre-loop guard proving 0 <= i < bound <= arr_k->length, !freed,
    // and (for typed arrays) element_type == T && !has_holes.
    codegen_indent(ctx);
    codegen_write(ctx, "if (HML_LIKELY(%s && %s >= 0 && %s <= INT32_MAX", ok_var, bound_var, bound_var);
    for (int k = 0; k < plan.num_arrays; k++) {
        codegen_write(ctx, " && %s.type == HML_VAL_ARRAY && !atomic_load_explicit(&%s.as.as_array->freed, memory_order_relaxed) && %s <= (int64_t)%s.as.as_array->length",
                      arr_c_vars[k], arr_c_vars[k], bound_var, arr_c_vars[k]);
        if (arr_elem_types[k] != CHECKED_UNKNOWN) {
            const char *tag = range_elim_hml_val_tag((CheckedTypeKind)arr_elem_types[k]);
            if (tag) {
                codegen_write(ctx, " && %s.as.as_array->element_type == %s && !%s.as.as_array->has_holes",
                              arr_c_vars[k], tag, arr_c_vars[k]);
            }
        }
    }
    for (int k = 0; k < num_hoisted_scalars; k++) {
        const char *tag = range_elim_hml_val_tag((CheckedTypeKind)scalar_types[k]);
        if (tag) {
            codegen_write(ctx, " && %s.type == %s", scalar_c_vars[k], tag);
        }
    }
    codegen_write(ctx, ")) {\n");
    codegen_indent_inc(ctx);

    // Populate stack-allocated RangeElimScope and emit hoisted pointers/scalars
    RangeElimScope scope;
    memset(&scope, 0, sizeof(scope));
    scope.counter_name = (char *)plan.counter_name;
    scope.c_counter_var = ctr_var;
    scope.num_arrays = plan.num_arrays;
    scope.num_scalars = num_hoisted_scalars;
    scope.parent = ctx->range_elim;

    for (int k = 0; k < plan.num_arrays; k++) {
        char *c_arr = codegen_temp(ctx);
        char *c_data = codegen_temp(ctx);
        scope.arrays[k].arr_name = (char *)plan.arrays[k];
        scope.arrays[k].c_arr_var = c_arr;
        scope.arrays[k].c_data_var = c_data;
        scope.arrays[k].elem_type = arr_elem_types[k];
        codegen_writeln(ctx, "HmlArray *%s = %s.as.as_array;", c_arr, arr_c_vars[k]);
        codegen_writeln(ctx, "HmlValue *%s = %s->elements;", c_data, c_arr);
    }

    for (int k = 0; k < num_hoisted_scalars; k++) {
        char *c_s = codegen_temp(ctx);
        const char *ctype = checked_type_to_c_type((CheckedTypeKind)scalar_types[k]);
        const char *field = range_elim_as_field((CheckedTypeKind)scalar_types[k]);
        scope.scalars[k].var_name = (char *)scalar_names[k];
        scope.scalars[k].c_var = c_s;
        scope.scalars[k].scalar_type = scalar_types[k];
        scope.scalars[k].is_mutable = scalar_is_mutable[k];
        codegen_writeln(ctx, "%s %s = %s.as.%s;", ctype, c_s, scalar_c_vars[k], field);
    }

    codegen_writeln(ctx, "int32_t %s = (int32_t)%s;", end_var, bound_var);

    // Push RangeElimScope and emit fast native loop
    ctx->range_elim = &scope;
    int rng_locals_start = ctx->num_locals;
    codegen_push_scope(ctx);
    char *rng_continue_label = codegen_label(ctx);
    codegen_push_for_continue(ctx, rng_continue_label);
    codegen_emit_loop_pragmas(ctx, for_ann, for_ann_count);
    codegen_writeln(ctx, "for (int32_t %s = %d; %s < %s; %s++) {",
                    ctr_var, plan.init_val, ctr_var, end_var, ctr_var);
    codegen_indent_inc(ctx);
    codegen_push_loop_body(ctx);
    codegen_stmt(ctx, stmt->as.for_loop.body);
    codegen_pop_loop_body(ctx);
    codegen_writeln(ctx, "%s:;", rng_continue_label);
    codegen_release_locals_range(ctx, rng_locals_start, ctx->num_locals);
    codegen_indent_dec(ctx);
    codegen_writeln(ctx, "}");

    // Write back any hoisted mutable accumulators to their boxed HmlValue slots
    for (int k = 0; k < num_hoisted_scalars; k++) {
        if (scalar_is_mutable[k]) {
            const char *box_fn = checked_type_to_box_func((CheckedTypeKind)scalar_types[k]);
            if (box_fn) {
                codegen_writeln(ctx, "%s = %s(%s);", scalar_c_vars[k], box_fn, scope.scalars[k].c_var);
            }
        }
    }

    // Clean up fast-loop tracking state before fallback branch
    for (int i = rng_locals_start; i < ctx->num_locals; i++) {
        free(ctx->local_vars[i]);
        ctx->local_vars[i] = NULL;
    }
    ctx->num_locals = rng_locals_start;
    codegen_pop_scope(ctx);
    codegen_pop_for_continue(ctx);
    ctx->range_elim = scope.parent;

    for (int k = 0; k < scope.num_arrays; k++) {
        free(scope.arrays[k].c_arr_var);
        free(scope.arrays[k].c_data_var);
    }
    for (int k = 0; k < scope.num_scalars; k++) {
        free(scope.scalars[k].c_var);
    }
    free(rng_continue_label);
    free(bound_var);
    free(ok_var);
    free(end_var);
    free(ctr_var);

    codegen_indent_dec(ctx);
    codegen_writeln(ctx, "} else {");
    codegen_indent_inc(ctx);
    return 1;
}

void codegen_stmt(CodegenContext *ctx, Stmt *stmt) {
    // Function bodies already have a capture scan. At top level, scan just
    // the outermost lexical block/loop and discard its names on exit.
    int scan_block = !ctx->in_function && !ctx->shared_env_vars &&
        (stmt->type == STMT_BLOCK || stmt->type == STMT_FOR || stmt->type == STMT_FOR_IN);
    if (scan_block) scan_closures_stmt(ctx, stmt, NULL);

    // Record the current source line so runtime errors can report it (and the
    // matching source snippet), mirroring the interpreter's per-statement
    // current_line. Limited to executable statement kinds — declarations and
    // type/definition statements don't emit inline code in this context.
    if (stmt->line > 0) {
        switch (stmt->type) {
            case STMT_LET:
            case STMT_CONST:
            case STMT_EXPR:
            case STMT_RETURN:
            case STMT_THROW:
                codegen_writeln(ctx, "hml_error_line = %d;", stmt->line);
                break;
            default:
                break;
        }
    }

    switch (stmt->type) {
        case STMT_LET: {
            codegen_add_local(ctx, stmt->as.let.name);
            // Add to current scope for proper lexical scoping
            if (ctx->current_scope) {
                scope_add_var(ctx->current_scope, stmt->as.let.name);
            }
            // Record primitive annotations so reassignments enforce them with
            // the same hml_convert_to_type the declaration uses (matches the
            // interpreter's runtime annotation enforcement).
            {
                const char *annot_hml_type = codegen_annot_primitive_name(stmt->as.let.type_annotation);
                if (annot_hml_type) {
                    codegen_set_local_annot(ctx, stmt->as.let.name, annot_hml_type);
                }
                if (stmt->as.let.type_annotation &&
                    stmt->as.let.type_annotation->kind == TYPE_ARRAY &&
                    stmt->as.let.type_annotation->element_type) {
                    int et = codegen_type_to_unboxed_prim(stmt->as.let.type_annotation->element_type);
                    if (et != CHECKED_UNKNOWN) {
                        codegen_set_local_array_elem_type(ctx, stmt->as.let.name, et);
                    }
                }
            }
            char *safe_name = codegen_sanitize_ident(stmt->as.let.name);

            // OPTIMIZATION: Check if this typed variable can be unboxed
            // Unboxed variables use native C types for 5-10x faster arithmetic
            // IMPORTANT: Skip unboxing for main-level variables - they're pre-declared as HmlValue
            if (ctx->optimize && ctx->type_ctx && stmt->as.let.type_annotation && stmt->as.let.value &&
                !codegen_is_main_var(ctx, stmt->as.let.name)) {
                CheckedTypeKind native_type = type_check_can_unbox_annotation(stmt->as.let.type_annotation);
                if (native_type != CHECKED_UNKNOWN) {
                    // Check if variable is marked as unboxable (escape analysis passed)
                    if (type_check_is_typed_var(ctx->type_ctx, stmt->as.let.name) ||
                        type_check_get_unboxable(ctx->type_ctx, stmt->as.let.name) != CHECKED_UNKNOWN) {
                        const char *c_type = checked_type_to_c_type(native_type);
                        const char *unbox_cast = checked_type_to_unbox_cast(native_type);
                        if (c_type && unbox_cast) {
                            // Generate unboxed variable with native C type.
                            // volatile when the function contains a try: the
                            // value would otherwise be indeterminate after a
                            // longjmp (setjmp clobbering) when read in catch.
                            char *value = codegen_expr(ctx, stmt->as.let.value);
                            codegen_writeln(ctx, "%s%s %s = %s(%s);",
                                          ctx->function_has_try ? "volatile " : "",
                                          c_type, safe_name, unbox_cast, value);
                            codegen_writeln(ctx, "hml_release(&%s);", value);
                            free(value);
                            free(safe_name);
                            codegen_mark_local_no_cleanup(ctx, stmt->as.let.name);
                            break;
                        }
                    }
                }
            }

            // OPTIMIZATION: Check if untyped variable can be unboxed via type inference
            // This handles patterns like: let x = 42; let sum = a + b;
            // IMPORTANT: Skip unboxing for main-level variables - they're pre-declared as HmlValue
            if (ctx->optimize && ctx->type_ctx && !stmt->as.let.type_annotation && stmt->as.let.value &&
                !codegen_is_main_var(ctx, stmt->as.let.name)) {
                CheckedTypeKind native_type = type_check_get_unboxable(ctx->type_ctx, stmt->as.let.name);
                if (native_type != CHECKED_UNKNOWN) {
                    const char *c_type = checked_type_to_c_type(native_type);
                    const char *unbox_cast = checked_type_to_unbox_cast(native_type);
                    if (c_type && unbox_cast) {
                        // Generate unboxed variable with inferred native C
                        // type (volatile under try - see above).
                        char *value = codegen_expr(ctx, stmt->as.let.value);
                        codegen_writeln(ctx, "%s%s %s = %s(%s);",
                                      ctx->function_has_try ? "volatile " : "",
                                      c_type, safe_name, unbox_cast, value);
                        codegen_writeln(ctx, "hml_release(&%s);", value);
                        free(value);
                        free(safe_name);
                        codegen_mark_local_no_cleanup(ctx, stmt->as.let.name);
                        break;
                    }
                }
            }

            // If we reach here, we're generating standard boxed code
            // Clear any unboxable mark to avoid mismatch with codegen_expr_ident
            if (ctx->type_ctx) {
                type_check_clear_unboxable(ctx->type_ctx, stmt->as.let.name);
            }

            // Standard boxed variable handling
            codegen_bind_block_capture(ctx, stmt->as.let.name);
            if (stmt->as.let.value) {
                char *value = codegen_expr_with_binding(ctx, stmt->as.let.value, stmt->as.let.name);
                if (stmt->as.let.value->type == EXPR_FUNCTION &&
                    stmt->as.let.annotation_count > 0 &&
                    ctx->closures && ctx->closures->func_expr == stmt->as.let.value) {
                    ctx->closures->budget_max_allocs =
                        get_budget_max_allocs(stmt->as.let.annotations, stmt->as.let.annotation_count);
                    ctx->closures->overflow_wrap =
                        get_overflow_mode(stmt->as.let.annotations, stmt->as.let.annotation_count);
                }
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
                                codegen_writeln(ctx, "HmlValue %s = hml_validate_object_type(%s, \"%s\");",
                                              safe_name, value, resolved_type->type_name);
                                handled = 1;
                            }
                            break;
                        default:
                            hml_type = NULL;
                            break;
                    }
                    if (hml_type) {
                        codegen_writeln(ctx, "HmlValue %s = hml_convert_to_type(%s, %s);",
                                      safe_name, value, hml_type);
                    } else if (!handled) {
                        // No specific type check needed, just assign
                        codegen_writeln(ctx, "HmlValue %s = %s;", safe_name, value);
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
                            codegen_writeln(ctx, "HmlValue %s;", safe_name);
                            codegen_writeln(ctx, "if (%s.type == HML_VAL_NULL) {", value);
                            codegen_writeln(ctx, "    %s = %s;", safe_name, value);
                            codegen_writeln(ctx, "} else {");
                            codegen_writeln(ctx, "    %s = hml_convert_to_type(%s, %s);",
                                          safe_name, value, builtin_val);
                            codegen_writeln(ctx, "}");
                        } else {
                            codegen_writeln(ctx, "HmlValue %s = hml_convert_to_type(%s, %s);",
                                          safe_name, value, builtin_val);
                        }
                    } else if (is_enum) {
                        codegen_writeln(ctx, "HmlValue %s = hml_validate_enum_value(%s, \"%s\");",
                                      safe_name, value, custom_name);
                    } else {
                        codegen_writeln(ctx, "HmlValue %s = hml_validate_object_type(%s, \"%s\");",
                                      safe_name, value, custom_name);
                    }
                } else if (stmt->as.let.type_annotation &&
                           stmt->as.let.type_annotation->kind == TYPE_COMPOUND) {
                    // Compound type: validate against each constituent type
                    Type *compound = stmt->as.let.type_annotation;
                    codegen_writeln(ctx, "HmlValue %s = %s;", safe_name, value);
                    for (int i = 0; i < compound->num_compound_types; i++) {
                        Type *constituent = compound->compound_types[i];
                        if (constituent->kind == TYPE_CUSTOM_OBJECT && constituent->type_name) {
                            codegen_writeln(ctx, "%s = hml_validate_object_type(%s, \"%s\");",
                                          safe_name, safe_name, constituent->type_name);
                        }
                    }
                } else if (stmt->as.let.type_annotation &&
                           stmt->as.let.type_annotation->kind == TYPE_ARRAY) {
                    // Typed array: let arr: array<type> = [...]
                    Type *elem_type = stmt->as.let.type_annotation->element_type;
                    if (elem_type && elem_type->kind == TYPE_CUSTOM_OBJECT && elem_type->type_name) {
                        // Builtin identifier-lexed element types (task/file/channel)
                        // validate as value types; user-defined types shadow them.
                        const char *elem_builtin =
                            is_user_defined_type_name(ctx->type_ctx, elem_type->type_name)
                            ? NULL : builtin_type_name_to_hml_val(elem_type->type_name);
                        if (elem_builtin) {
                            codegen_writeln(ctx, "HmlValue %s = hml_validate_typed_array(%s, %s);",
                                          safe_name, value, elem_builtin);
                        } else {
                            // Validate each element against the registered object type so
                            // optional fields get auto-filled (parity with interpreter).
                            codegen_writeln(ctx, "HmlValue %s = hml_validate_typed_array_object(%s, \"%s\");",
                                          safe_name, value, elem_type->type_name);
                        }
                    } else {
                        const char *hml_type = elem_type ? type_kind_to_hml_val(elem_type->kind) : NULL;
                        if (!hml_type) hml_type = "HML_VAL_NULL";
                        codegen_writeln(ctx, "HmlValue %s = hml_validate_typed_array(%s, %s);",
                                      safe_name, value, hml_type);
                    }
                } else if (stmt->as.let.type_annotation) {
                    // Primitive type annotation: let x: i64 = 0;
                    // Convert value to the annotated type with range checking
                    const char *hml_type = type_kind_to_hml_val(stmt->as.let.type_annotation->kind);
                    if (hml_type) {
                        if (stmt->as.let.type_annotation->nullable) {
                            // Nullable annotation: skip conversion if value is null
                            codegen_writeln(ctx, "HmlValue %s;", safe_name);
                            codegen_writeln(ctx, "if (%s.type == HML_VAL_NULL) {", value);
                            codegen_writeln(ctx, "    %s = %s;", safe_name, value);
                            codegen_writeln(ctx, "} else {");
                            codegen_writeln(ctx, "    %s = hml_convert_to_type(%s, %s);",
                                          safe_name, value, hml_type);
                            codegen_writeln(ctx, "}");
                        } else {
                            codegen_writeln(ctx, "HmlValue %s = hml_convert_to_type(%s, %s);",
                                          safe_name, value, hml_type);
                        }
                    } else {
                        codegen_writeln(ctx, "HmlValue %s = %s;", safe_name, value);
                    }
                } else {
                    codegen_writeln(ctx, "HmlValue %s = %s;", safe_name, value);
                }
                free(value);

                // If the value was a function expression, set its name for better error reporting
                if (stmt->as.let.value->type == EXPR_FUNCTION) {
                    codegen_writeln(ctx, "hml_function_set_name(%s, \"%s\");", safe_name, stmt->as.let.name);
                }
            } else {
                codegen_writeln(ctx, "HmlValue %s = hml_val_null();", safe_name);
            }
            // If this local is captured by a closure/defer somewhere in the
            // function, seed the shared environment (the source of truth for
            // captured locals) with its initial value
            codegen_sync_captured_var(ctx, stmt->as.let.name, safe_name);
            free(safe_name);
            break;
        }

        case STMT_CONST: {
            codegen_add_local(ctx, stmt->as.const_stmt.name);
            codegen_add_const(ctx, stmt->as.const_stmt.name);
            // Add to current scope for proper lexical scoping
            if (ctx->current_scope) {
                scope_add_var(ctx->current_scope, stmt->as.const_stmt.name);
            }
            char *safe_name = codegen_sanitize_ident(stmt->as.const_stmt.name);
            codegen_bind_block_capture(ctx, stmt->as.const_stmt.name);
            if (stmt->as.const_stmt.value) {
                char *value = codegen_expr(ctx, stmt->as.const_stmt.value);
                codegen_emit_typed_init(ctx, safe_name, value, stmt->as.const_stmt.type_annotation, 1);
                free(value);
            } else {
                codegen_writeln(ctx, "const HmlValue %s = hml_val_null();", safe_name);
            }
            codegen_sync_captured_var(ctx, stmt->as.const_stmt.name, safe_name);
            free(safe_name);
            break;
        }

        case STMT_EXPR: {
            char *value = codegen_expr(ctx, stmt->as.expr);
            codegen_writeln(ctx, "hml_release(&%s);", value);
            free(value);
            break;
        }

        case STMT_IF: {
            // OPTIMIZATION: Compile-time evaluation of constant conditions
            // Proof: if (true) { A } else { B } -> A (true is always truthy)
            // Proof: if (false) { A } else { B } -> B (false is always falsy)
            if (ctx->optimize && stmt->as.if_stmt.condition->type == EXPR_BOOL) {
                if (stmt->as.if_stmt.condition->as.boolean) {
                    // if (true) -> always execute then branch
                    codegen_stmt(ctx, stmt->as.if_stmt.then_branch);
                } else {
                    // if (false) -> skip then branch, execute else if present
                    if (stmt->as.if_stmt.else_branch) {
                        codegen_stmt(ctx, stmt->as.if_stmt.else_branch);
                    }
                    // if no else branch, emit nothing
                }
                break;
            }

            // OPTIMIZATION: Constant null check
            // Proof: if (null) -> always false (null is falsy)
            if (ctx->optimize && stmt->as.if_stmt.condition->type == EXPR_NULL) {
                if (stmt->as.if_stmt.else_branch) {
                    codegen_stmt(ctx, stmt->as.if_stmt.else_branch);
                }
                break;
            }

            // OPTIMIZATION: Constant number check
            // Proof: if (0) -> false (0 is falsy), if (non-zero) -> true
            if (ctx->optimize && stmt->as.if_stmt.condition->type == EXPR_NUMBER) {
                int is_truthy = 0;
                if (stmt->as.if_stmt.condition->as.number.is_float) {
                    is_truthy = stmt->as.if_stmt.condition->as.number.float_value != 0.0;
                } else if (stmt->as.if_stmt.condition->as.number.is_u64) {
                    is_truthy = stmt->as.if_stmt.condition->as.number.uint_value != 0;
                } else {
                    is_truthy = stmt->as.if_stmt.condition->as.number.int_value != 0;
                }
                if (is_truthy) {
                    codegen_stmt(ctx, stmt->as.if_stmt.then_branch);
                } else if (stmt->as.if_stmt.else_branch) {
                    codegen_stmt(ctx, stmt->as.if_stmt.else_branch);
                }
                break;
            }

            char *cond_bool = codegen_emit_condition_bool(ctx, stmt->as.if_stmt.condition);
            // @likely / @unlikely branch hints -> __builtin_expect
            int annc = stmt->as.if_stmt.annotation_count;
            Annotation **anns = stmt->as.if_stmt.annotations;
            if (annc > 0 && annotation_has(anns, annc, "likely")) {
                codegen_writeln(ctx, "if (__builtin_expect(!!(%s), 1)) {", cond_bool);
            } else if (annc > 0 && annotation_has(anns, annc, "unlikely")) {
                codegen_writeln(ctx, "if (__builtin_expect(!!(%s), 0)) {", cond_bool);
            } else {
                codegen_writeln(ctx, "if (%s) {", cond_bool);
            }
            codegen_indent_inc(ctx);
            codegen_stmt(ctx, stmt->as.if_stmt.then_branch);
            codegen_indent_dec(ctx);
            if (stmt->as.if_stmt.else_branch) {
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                codegen_stmt(ctx, stmt->as.if_stmt.else_branch);
                codegen_indent_dec(ctx);
            }
            codegen_writeln(ctx, "}");
            free(cond_bool);
            break;
        }

        case STMT_WHILE: {
            ctx->loop_depth++;
            const char *loop_label = stmt->as.while_stmt.label;
            char *break_label = NULL;
            char *continue_label = NULL;

            if (loop_label) {
                break_label = codegen_label(ctx);
                continue_label = codegen_label(ctx);
                codegen_push_loop_label(ctx, loop_label, break_label, continue_label);
            }

            // OPTIMIZATION: At top level, shadow main variables with native locals
            // for accumulators and counters detected by the type checker
            int num_unboxed_main = 0;
            int num_shadows_pushed = 0;
            char **unboxed_main_names = NULL;
            CheckedTypeKind *unboxed_main_types = NULL;

            if (ctx->optimize && ctx->type_ctx && !ctx->in_function && !ctx->current_module) {
                // Snapshot existing unboxable var names before analysis
                int num_existing = 0;
                char **existing_names = NULL;
                for (UnboxableVar *u = ctx->type_ctx->unboxable_vars; u; u = u->next) {
                    num_existing++;
                }
                if (num_existing > 0) {
                    existing_names = malloc(num_existing * sizeof(char*));
                    int ei = 0;
                    for (UnboxableVar *u = ctx->type_ctx->unboxable_vars; u; u = u->next) {
                        existing_names[ei++] = u->name;  // borrow, don't strdup
                    }
                }

                // Run accumulator analysis for this while loop
                type_check_analyze_while_loop(ctx->type_ctx, stmt);

                // Collect NEWLY added unboxable main variables only
                // Use a temporary array with max capacity
                int max_new = 0;
                for (UnboxableVar *u = ctx->type_ctx->unboxable_vars; u; u = u->next) max_new++;
                char **new_names = malloc((max_new > 0 ? max_new : 1) * sizeof(char*));
                CheckedTypeKind *new_types = malloc((max_new > 0 ? max_new : 1) * sizeof(CheckedTypeKind));

                // Names to un-mark: analysis marked them unboxable but a
                // closure captures them, so shadowing them with a native
                // local would make the closure read stale values and lose
                // its writes. Cleared after the iteration (clearing during
                // it would free list nodes under the cursor).
                int num_rejected = 0;
                char **rejected_names = malloc((max_new > 0 ? max_new : 1) * sizeof(char*));

                for (UnboxableVar *u = ctx->type_ctx->unboxable_vars; u; u = u->next) {
                    if (!codegen_is_main_var(ctx, u->name) || u->native_type == CHECKED_UNKNOWN) continue;
                    int was_existing = 0;
                    for (int e = 0; e < num_existing; e++) {
                        if (strcmp(existing_names[e], u->name) == 0) { was_existing = 1; break; }
                    }
                    if (was_existing) continue;
                    // A block-local `let` of the same name (in an if, try or
                    // bare block) hides the main variable here: the loop
                    // works on the local, and shadowing `_main_<name>` instead
                    // sent its reads and writes to the top-level variable.
                    if (codegen_is_block_local(ctx, u->name)) {
                        if (rejected_names) rejected_names[num_rejected++] = strdup(u->name);
                        continue;
                    }
                    // A variable captured by ANY closure generated so far must
                    // not be shadowed: the analysis only inspects the loop
                    // body, but a closure created before the loop reads and
                    // writes the boxed _main_ variable while the loop runs.
                    if (codegen_var_captured_by_any_closure(ctx, u->name)) {
                        if (rejected_names) rejected_names[num_rejected++] = strdup(u->name);
                        continue;
                    }
                    new_names[num_unboxed_main] = strdup(u->name);
                    new_types[num_unboxed_main] = u->native_type;
                    num_unboxed_main++;
                }
                free(existing_names);
                for (int r = 0; r < num_rejected; r++) {
                    type_check_clear_unboxable(ctx->type_ctx, rejected_names[r]);
                    free(rejected_names[r]);
                }
                free(rejected_names);

                if (num_unboxed_main > 0) {
                    unboxed_main_names = new_names;
                    unboxed_main_types = new_types;

                    // Generate scope block and native local declarations
                    codegen_push_scope(ctx);
                    codegen_writeln(ctx, "{ // while-loop unboxing");
                    codegen_indent_inc(ctx);
                    for (int i = 0; i < num_unboxed_main; i++) {
                        const char *c_type = checked_type_to_c_type(unboxed_main_types[i]);
                        const char *unbox_cast = checked_type_to_unbox_cast(unboxed_main_types[i]);
                        char *safe_name = codegen_sanitize_ident(unboxed_main_names[i]);
                        if (c_type && unbox_cast) {
                            codegen_writeln(ctx, "%s %s = %s(_main_%s);",
                                          c_type, safe_name, unbox_cast, unboxed_main_names[i]);
                            codegen_add_local(ctx, unboxed_main_names[i]);
                            codegen_mark_local_no_cleanup(ctx, unboxed_main_names[i]);
                            // Track the shadow so a labeled break/continue that
                            // jumps out of this loop writes it back first.
                            codegen_push_unboxed_shadow(ctx, unboxed_main_names[i],
                                                        (int)unboxed_main_types[i]);
                            num_shadows_pushed++;
                        }
                        free(safe_name);
                    }
                } else {
                    free(new_names);
                    free(new_types);
                }
            }

            codegen_emit_loop_pragmas(ctx, stmt->as.while_stmt.annotations,
                                      stmt->as.while_stmt.annotation_count);
            codegen_writeln(ctx, "while (1) {");
            codegen_indent_inc(ctx);

            if (loop_label) {
                codegen_writeln(ctx, "%s:;", continue_label);
            }

            char *cond_bool = codegen_emit_condition_bool(ctx, stmt->as.while_stmt.condition);
            codegen_writeln(ctx, "if (!%s) { break; }", cond_bool);
            codegen_push_loop_body(ctx);
            codegen_stmt(ctx, stmt->as.while_stmt.body);
            codegen_pop_loop_body(ctx);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");

            // The labeled-break target must precede the unboxed write-back:
            // `break <label>` compiles to `goto break_label`, and with the
            // label after the write-back the jump skipped it, losing every
            // update made through the native shadows (e.g. `sum` staying 0).
            if (loop_label) {
                codegen_writeln(ctx, "%s:;", break_label);
                codegen_pop_loop_label(ctx);
                free(break_label);
                free(continue_label);
            }

            // Write back unboxed locals to main variables
            if (num_unboxed_main > 0) {
                codegen_pop_unboxed_shadows(ctx, num_shadows_pushed);
                for (int i = 0; i < num_unboxed_main; i++) {
                    const char *box_func = checked_type_to_box_func(unboxed_main_types[i]);
                    char *safe_name = codegen_sanitize_ident(unboxed_main_names[i]);
                    if (box_func) {
                        codegen_writeln(ctx, "hml_release(&_main_%s);", unboxed_main_names[i]);
                        codegen_writeln(ctx, "_main_%s = %s(%s);",
                                      unboxed_main_names[i], box_func, safe_name);
                    }
                    codegen_remove_local(ctx, unboxed_main_names[i]);
                    type_check_clear_unboxable(ctx->type_ctx, unboxed_main_names[i]);
                    free(safe_name);
                    free(unboxed_main_names[i]);
                }
                free(unboxed_main_names);
                free(unboxed_main_types);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
                codegen_pop_scope(ctx);
            }

            ctx->loop_depth--;
            free(cond_bool);
            break;
        }

        case STMT_LOOP: {
            ctx->loop_depth++;
            const char *loop_label = stmt->as.loop_stmt.label;
            char *break_label = NULL;
            char *continue_label = NULL;

            if (loop_label) {
                break_label = codegen_label(ctx);
                continue_label = codegen_label(ctx);
                codegen_push_loop_label(ctx, loop_label, break_label, continue_label);
            }

            codegen_emit_loop_pragmas(ctx, stmt->as.loop_stmt.annotations,
                                      stmt->as.loop_stmt.annotation_count);
            codegen_writeln(ctx, "while (1) {");
            codegen_indent_inc(ctx);

            if (loop_label) {
                codegen_writeln(ctx, "%s:;", continue_label);
            }

            codegen_push_loop_body(ctx);
            codegen_stmt(ctx, stmt->as.loop_stmt.body);
            codegen_pop_loop_body(ctx);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");

            if (loop_label) {
                codegen_writeln(ctx, "%s:;", break_label);
                codegen_pop_loop_label(ctx);
                free(break_label);
                free(continue_label);
            }

            ctx->loop_depth--;
            break;
        }

        case STMT_FOR: {
            ctx->loop_depth++;
            const char *loop_label = stmt->as.for_loop.label;
            Annotation **for_ann = stmt->as.for_loop.annotations;
            int for_ann_count = stmt->as.for_loop.annotation_count;
            char *loop_break_label = NULL;
            char *loop_continue_label = NULL;

            if (loop_label) {
                loop_break_label = codegen_label(ctx);
                loop_continue_label = codegen_label(ctx);
                codegen_push_loop_label(ctx, loop_label, loop_break_label, loop_continue_label);
            }

            // OPTIMIZATION: Deterministic range-check elimination & typed-array
            // loop hoisting. If eligible, emits a guarded fast path and opens
            // `} else {` for the standard fallback loop below.
            int did_range_elim = try_emit_range_elim_for_loop(ctx, stmt, for_ann, for_ann_count);

            // OPTIMIZATION: Analyze loop for unboxable counter
            int can_unbox_for = 0;
            if (ctx->type_ctx) {
                can_unbox_for = type_check_analyze_for_loop(ctx->type_ctx, stmt);
            }

            // Check if we can generate an optimized loop with native counter
            const char *counter_name = NULL;
            CheckedTypeKind counter_type = CHECKED_UNKNOWN;
            if (stmt->as.for_loop.initializer &&
                stmt->as.for_loop.initializer->type == STMT_LET) {
                counter_name = stmt->as.for_loop.initializer->as.let.name;
                if (ctx->type_ctx) counter_type = type_check_get_unboxable(ctx->type_ctx, counter_name);
            }

            if (can_unbox_for && ctx->optimize && ctx->type_ctx && counter_type == CHECKED_I32 &&
                type_check_is_loop_counter(ctx->type_ctx, counter_name)) {
                // OPTIMIZED: Generate loop with native int32_t counter
                int opt_for_locals_start = ctx->num_locals;
                codegen_push_scope(ctx);
                codegen_writeln(ctx, "{");
                codegen_indent_inc(ctx);

                // Get initial value
                Stmt *init = stmt->as.for_loop.initializer;
                Expr *init_expr = init->as.let.value;
                char *safe_name = codegen_sanitize_ident(counter_name);

                // Declare native counter
                if (init_expr && init_expr->type == EXPR_NUMBER &&
                    !init_expr->as.number.is_float && !init_expr->as.number.is_u64) {
                    // Constant integer initializer - fully optimized
                    int32_t init_val = (int32_t)init_expr->as.number.int_value;
                    codegen_writeln(ctx, "int32_t %s = %d;", safe_name, init_val);
                } else {
                    // Dynamic initializer (e.g. `count - 1`) - evaluate at runtime.
                    // This path is reachable when a stale unboxable mark from an
                    // earlier same-named loop counter causes the optimized path
                    // to be selected even though analyze_for_loop declined to
                    // mark this loop's counter.
                    char *init_val_str = init_expr ? codegen_expr(ctx, init_expr) : NULL;
                    if (init_val_str) {
                        codegen_writeln(ctx, "int32_t %s = hml_to_i32(%s);", safe_name, init_val_str);
                        codegen_writeln(ctx, "hml_release_if_needed(&%s);", init_val_str);
                        free(init_val_str);
                    } else {
                        codegen_writeln(ctx, "int32_t %s = 0;", safe_name);
                    }
                }
                codegen_add_local(ctx, counter_name);
                codegen_mark_local_no_cleanup(ctx, counter_name);
                if (ctx->current_scope) {
                    scope_add_var(ctx->current_scope, counter_name);
                }
                // The native counter is this loop's own state - labeled
                // continues targeting this loop must not release it.
                if (loop_label) {
                    codegen_loop_label_set_continue_base(ctx);
                }

                // Create continue label (use loop_continue_label if this is a labeled loop)
                char *continue_label;
                if (loop_label) {
                    continue_label = strdup(loop_continue_label);
                } else {
                    continue_label = codegen_label(ctx);
                }
                codegen_push_for_continue(ctx, continue_label);

                // Generate optimized condition
                Expr *cond = stmt->as.for_loop.condition;
                if (cond && cond->type == EXPR_BINARY) {
                    const char *op_str = NULL;
                    switch (cond->as.binary.op) {
                        case OP_LESS: op_str = "<"; break;
                        case OP_LESS_EQUAL: op_str = "<="; break;
                        case OP_GREATER: op_str = ">"; break;
                        case OP_GREATER_EQUAL: op_str = ">="; break;
                        case OP_EQUAL: op_str = "=="; break;
                        case OP_NOT_EQUAL: op_str = "!="; break;
                        default: break;
                    }

                    if (op_str) {
                        // Determine the bound expression
                        Expr *bound_expr = NULL;
                        int counter_on_left = 0;
                        if (cond->as.binary.left->type == EXPR_IDENT &&
                            strcmp(cond->as.binary.left->as.ident.name, counter_name) == 0) {
                            bound_expr = cond->as.binary.right;
                            counter_on_left = 1;
                        } else if (cond->as.binary.right->type == EXPR_IDENT &&
                                   strcmp(cond->as.binary.right->as.ident.name, counter_name) == 0) {
                            bound_expr = cond->as.binary.left;
                            counter_on_left = 0;
                        }

                        if (bound_expr && bound_expr->type == EXPR_NUMBER &&
                            !bound_expr->as.number.is_float) {
                            // Constant bound. When the literal fits in int32 we
                            // compare directly; otherwise promote the i32 counter
                            // to int64 so the bound isn't silently truncated. This
                            // keeps parity with the interpreter, which promotes
                            // both operands of the comparison.
                            int64_t bound = bound_expr->as.number.int_value;
                            codegen_emit_loop_pragmas(ctx, for_ann, for_ann_count);
                            if (bound >= INT32_MIN && bound <= INT32_MAX) {
                                if (counter_on_left) {
                                    codegen_writeln(ctx, "while (%s %s %d) {", safe_name, op_str, (int32_t)bound);
                                } else {
                                    codegen_writeln(ctx, "while (%d %s %s) {", (int32_t)bound, op_str, safe_name);
                                }
                            } else if (counter_on_left) {
                                codegen_writeln(ctx, "while ((int64_t)%s %s %" PRId64 "LL) {", safe_name, op_str, bound);
                            } else {
                                codegen_writeln(ctx, "while (%" PRId64 "LL %s (int64_t)%s) {", bound, op_str, safe_name);
                            }
                        } else if (bound_expr) {
                            // Dynamic bound - evaluate once before loop. Convert at
                            // int64 width and promote the i32 counter so an i64
                            // bound whose runtime value exceeds int32 range is not
                            // truncated (parity with the interpreter).
                            char *bound_val = codegen_expr(ctx, bound_expr);
                            codegen_writeln(ctx, "int64_t _bound = hml_to_i64(%s);", bound_val);
                            codegen_writeln(ctx, "hml_release_if_needed(&%s);", bound_val);
                            codegen_emit_loop_pragmas(ctx, for_ann, for_ann_count);
                            if (counter_on_left) {
                                codegen_writeln(ctx, "while ((int64_t)%s %s _bound) {", safe_name, op_str);
                            } else {
                                codegen_writeln(ctx, "while (_bound %s (int64_t)%s) {", op_str, safe_name);
                            }
                            free(bound_val);
                        } else {
                            // Fallback
                            codegen_emit_loop_pragmas(ctx, for_ann, for_ann_count);
                            codegen_writeln(ctx, "while (1) {");
                        }
                    } else {
                        codegen_emit_loop_pragmas(ctx, for_ann, for_ann_count);
                        codegen_writeln(ctx, "while (1) {");
                    }
                } else {
                    codegen_emit_loop_pragmas(ctx, for_ann, for_ann_count);
                    codegen_writeln(ctx, "while (1) {");
                }

                codegen_indent_inc(ctx);

                // Body - but we need to handle references to the counter specially
                // The body expects an HmlValue, so we create a temporary when needed
                codegen_push_loop_body(ctx);
                codegen_stmt(ctx, stmt->as.for_loop.body);
                codegen_pop_loop_body(ctx);

                // Continue label
                codegen_writeln(ctx, "%s:;", continue_label);

                // Optimized increment
                Expr *inc = stmt->as.for_loop.increment;
                if (inc) {
                    if (inc->type == EXPR_POSTFIX_INC || inc->type == EXPR_PREFIX_INC) {
                        // Defined wraparound (via unsigned) so an overflowing i32
                        // counter wraps like the interpreter's `i++` instead of
                        // being undefined behavior the optimizer may exploit.
                        codegen_writeln(ctx, "%s = (int32_t)((uint32_t)%s + 1u);", safe_name, safe_name);
                    } else if (inc->type == EXPR_POSTFIX_DEC || inc->type == EXPR_PREFIX_DEC) {
                        codegen_writeln(ctx, "%s = (int32_t)((uint32_t)%s - 1u);", safe_name, safe_name);
                    } else if (inc->type == EXPR_ASSIGN &&
                               strcmp(inc->as.assign.name, counter_name) == 0 &&
                               inc->as.assign.value->type == EXPR_BINARY) {
                        Expr *binop = inc->as.assign.value;
                        if (binop->as.binary.left->type == EXPR_IDENT &&
                            strcmp(binop->as.binary.left->as.ident.name, counter_name) == 0 &&
                            binop->as.binary.right->type == EXPR_NUMBER &&
                            !binop->as.binary.right->as.number.is_float) {
                            int32_t step = (int32_t)binop->as.binary.right->as.number.int_value;
                            // Unlike `i++` (which wraps by spec), `i = i + N` /
                            // `i += N` is i32 addition and must throw a
                            // catchable "Integer overflow" error. A raw C
                            // `+=` silently wrapped where the interpreter
                            // throws. Set the error line to the increment's
                            // own line (the last body statement's line would
                            // otherwise be reported).
                            {
                                int inc_line = inc->line > 0 ? inc->line
                                             : binop->line > 0 ? binop->line
                                             : stmt->line;
                                if (inc_line > 0 &&
                                    (binop->as.binary.op == OP_ADD || binop->as.binary.op == OP_SUB)) {
                                    codegen_writeln(ctx, "hml_error_line = %d;", inc_line);
                                }
                            }
                            if (binop->as.binary.op == OP_ADD) {
                                if (ctx->overflow_wrap) {
                                    codegen_writeln(ctx, "%s += %d;", safe_name, step);
                                } else {
                                    codegen_writeln(ctx, "{ int32_t _ovt; if (HML_UNLIKELY(__builtin_add_overflow(%s, %d, &_ovt))) hml_runtime_error_line(\"Integer overflow: i32 addition\"); %s = _ovt; }",
                                                  safe_name, step, safe_name);
                                }
                            } else if (binop->as.binary.op == OP_SUB) {
                                if (ctx->overflow_wrap) {
                                    codegen_writeln(ctx, "%s -= %d;", safe_name, step);
                                } else {
                                    codegen_writeln(ctx, "{ int32_t _ovt; if (HML_UNLIKELY(__builtin_sub_overflow(%s, %d, &_ovt))) hml_runtime_error_line(\"Integer overflow: i32 subtraction\"); %s = _ovt; }",
                                                  safe_name, step, safe_name);
                                }
                            }
                        }
                    }
                }

                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
                // Restore num_locals (counter is out of C scope)
                ctx->num_locals = opt_for_locals_start;
                codegen_pop_scope(ctx);
                codegen_pop_for_continue(ctx);
                if (ctx->type_ctx && counter_name) {
                    type_check_clear_unboxable(ctx->type_ctx, counter_name);
                }
                free(continue_label);
                free(safe_name);
            } else {
                // STANDARD: Generate loop with boxed HmlValue counter
                // Clear any unboxable mark since we're NOT unboxing this counter
                if (ctx->type_ctx && counter_name) {
                    type_check_clear_unboxable(ctx->type_ctx, counter_name);
                }
                int for_locals_start = ctx->num_locals;
                codegen_push_scope(ctx);
                codegen_writeln(ctx, "{");
                codegen_indent_inc(ctx);
                // Initializer
                if (stmt->as.for_loop.initializer) {
                    codegen_stmt(ctx, stmt->as.for_loop.initializer);
                }
                // The boxed counter is this loop's own state - labeled
                // continues targeting this loop must not release it (the
                // increment after the continue label still reads it).
                if (loop_label) {
                    codegen_loop_label_set_continue_base(ctx);
                }
                // Create continue label for this for loop (continue jumps here, before increment)
                // Use loop_continue_label if this is a labeled loop
                char *continue_label;
                if (loop_label) {
                    continue_label = strdup(loop_continue_label);
                } else {
                    continue_label = codegen_label(ctx);
                }
                codegen_push_for_continue(ctx, continue_label);

                codegen_emit_loop_pragmas(ctx, for_ann, for_ann_count);
                codegen_writeln(ctx, "while (1) {");
                codegen_indent_inc(ctx);
                // Condition
                if (stmt->as.for_loop.condition) {
                    char *cond_bool = codegen_emit_condition_bool(ctx, stmt->as.for_loop.condition);
                    codegen_writeln(ctx, "if (!%s) { break; }", cond_bool);
                    free(cond_bool);
                }
                // Body
                codegen_push_loop_body(ctx);
                codegen_stmt(ctx, stmt->as.for_loop.body);
                codegen_pop_loop_body(ctx);
                // Continue label - continue jumps here to execute increment
                codegen_writeln(ctx, "%s:;", continue_label);
                // Leave escaped closures pointing at this iteration. Carry
                // the live counter (including body writes) into the next one
                // before the increment, just as on a normal fall-through.
                if (counter_name && ctx->current_scope->env_slots) {
                    const char *env = ctx->shared_env_name;
                    int slot = shared_env_get_index(ctx, counter_name);
                    char *counter = codegen_sanitize_ident(counter_name);
                    codegen_writeln(ctx, "hml_release(&%s);", counter);
                    codegen_writeln(ctx, "%s = hml_closure_env_get(%s, %d);", counter, env, slot);
                    codegen_writeln(ctx, "hml_closure_env_release(%s);", env);
                    codegen_writeln(ctx, "%s = hml_closure_env_new_with_parent(%d, %s);",
                                    env, ctx->shared_env_num_vars,
                                    ctx->current_scope->parent_env_name ? ctx->current_scope->parent_env_name : "NULL");
                    codegen_sync_captured_var(ctx, counter_name, counter);
                    free(counter);
                }
                // Increment. Set the error line to the increment's own line
                // first: a throwing increment (e.g. i32 overflow) would
                // otherwise report the line of the last body statement.
                if (stmt->as.for_loop.increment) {
                    int inc_line = stmt->as.for_loop.increment->line > 0
                                 ? stmt->as.for_loop.increment->line : stmt->line;
                    if (inc_line > 0) {
                        codegen_writeln(ctx, "hml_error_line = %d;", inc_line);
                    }
                    char *inc = codegen_expr(ctx, stmt->as.for_loop.increment);
                    codegen_writeln(ctx, "hml_release(&%s);", inc);
                    free(inc);
                }
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
                // Release for-loop locals (counter, etc.) before closing wrapper
                codegen_release_locals_range(ctx, for_locals_start, ctx->num_locals);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
                // Restore num_locals so outer scope doesn't see for-loop vars
                ctx->num_locals = for_locals_start;
                codegen_pop_scope(ctx);
                codegen_pop_for_continue(ctx);
                free(continue_label);
            }

            if (did_range_elim) {
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            }

            if (loop_label) {
                codegen_writeln(ctx, "%s:;", loop_break_label);
                codegen_pop_loop_label(ctx);
                free(loop_break_label);
                free(loop_continue_label);
            }

            ctx->loop_depth--;
            break;
        }

        case STMT_FOR_IN: {
            // Generate for-in loop for arrays, objects, or strings
            // for (let val in iterable) or for (let key, val in iterable)
            ctx->loop_depth++;
            const char *loop_label = stmt->as.for_in.label;
            char *loop_break_label = NULL;
            char *loop_continue_label = NULL;

            if (loop_label) {
                loop_break_label = codegen_label(ctx);
                loop_continue_label = codegen_label(ctx);
                codegen_push_loop_label(ctx, loop_label, loop_break_label, loop_continue_label);
            }

            // Push a scope for the for-in loop so loop variables shadow outer vars
            int forin_locals_start = ctx->num_locals;
            codegen_push_scope(ctx);

            codegen_writeln(ctx, "{");
            codegen_indent_inc(ctx);

            // Create continue label for this for-in loop (continue jumps here, before increment)
            // Use loop_continue_label if this is a labeled loop
            char *continue_label;
            if (loop_label) {
                continue_label = strdup(loop_continue_label);
            } else {
                continue_label = codegen_label(ctx);
            }
            codegen_push_for_continue(ctx, continue_label);

            // Evaluate the iterable.
            //
            // codegen_expr ALWAYS hands back an owned (+1) temporary
            // for every iterable shape: idents/index/member get an
            // hml_retain_if_needed'd copy, calls return their owned
            // result, literals are freshly built. That +1 is exactly
            // the reference the loop needs — it keeps the collection
            // alive for the whole loop even if the body reassigns the
            // source variable (the temp is an independent reference) —
            // and the single hml_release(&iter_val) at loop end
            // balances it.
            //
            // The for-in must therefore NOT add its own retain. It
            // used to (`hml_retain(&iter_val)` unconditionally), which
            // is a second retain against codegen_expr's already-owned
            // temp with only one matching release: every for-in over a
            // non-call iterable leaked the whole collection + contents
            // on each execution (e.g. `for tk in ts` in a request
            // loop bled MB/s; a Witchgrid CP grew GB). 2.4.7 fixed
            // only the EXPR_CALL subcase; the leak for idents/literals/
            // index/member remained. Dropping the retain entirely is
            // the correct general fix and subsumes the 2.4.7 special
            // case.
            char *iter_val = codegen_expr(ctx, stmt->as.for_in.iterable);

            // Register the owned iterable temp as a cleanup-tracked local for
            // the duration of the loop: a `return` (or labeled break to an
            // outer loop) inside the body jumps past the release at loop end,
            // and jump-site cleanup only releases registered locals. Without
            // this every such jump leaked the entire iterable. (Same fix as
            // the switch subject registration in STMT_SWITCH.) Registered
            // before the loop body starts, so unlabeled break/continue
            // cleanup - which only covers body-scoped locals - does not
            // release it early.
            codegen_add_local_raw(ctx, iter_val);

            // Check for valid iterable type (array, object, or string)
            codegen_writeln(ctx, "if (%s.type != HML_VAL_ARRAY && %s.type != HML_VAL_OBJECT && %s.type != HML_VAL_STRING) {",
                          iter_val, iter_val, iter_val);
            codegen_indent_inc(ctx);
            codegen_writeln(ctx, "hml_release(&%s);", iter_val);
            codegen_writeln(ctx, "hml_runtime_error(\"for-in requires array, object, or string\");");
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");

            // Index counter + cached iterable type + running UTF-8 byte cursor
            char *idx_var = codegen_temp(ctx);
            char *kind_var = codegen_temp(ctx);
            char *str_pos_var = codegen_temp(ctx);
            codegen_writeln(ctx, "int32_t %s = 0;", idx_var);
            codegen_writeln(ctx, "const HmlValueType %s = %s.type;", kind_var, iter_val);
            codegen_writeln(ctx, "int32_t %s = 0;", str_pos_var);

            // Re-evaluate live length each pass (observes mutations during loop)
            // via inline field reads for arrays/objects instead of out-of-line hml_iter_length().
            codegen_emit_loop_pragmas(ctx, stmt->as.for_in.annotations,
                                      stmt->as.for_in.annotation_count);
            codegen_writeln(ctx, "while (%s < (%s == HML_VAL_ARRAY ? %s.as.as_array->length : (%s == HML_VAL_OBJECT ? %s.as.as_object->num_fields : hml_iter_length(%s)))) {",
                          idx_var, kind_var, iter_val, kind_var, iter_val, iter_val);
            codegen_indent_inc(ctx);

            // Create key and value variables based on iterable type
            // Sanitize variable names to avoid C keyword conflicts
            char *safe_key_var = stmt->as.for_in.key_var ? codegen_sanitize_ident(stmt->as.for_in.key_var) : NULL;
            char *safe_value_var = codegen_sanitize_ident(stmt->as.for_in.value_var);

            // For-in loop variables are always emitted as boxed HmlValue.
            // Clear any stale unboxable mark left by a prior same-named variable
            // (e.g. a previous `for (let i = 0; ...)` counter), otherwise
            // codegen_expr_ident would treat this variable as a native C
            // primitive and emit hml_val_i32(x) on an HmlValue.
            if (ctx->type_ctx) {
                if (stmt->as.for_in.key_var) {
                    type_check_clear_unboxable(ctx->type_ctx, stmt->as.for_in.key_var);
                }
                type_check_clear_unboxable(ctx->type_ctx, stmt->as.for_in.value_var);
            }

            // The key/value loop variables hold owned references and are
            // cleanup-tracked: a break/return inside the body jumps past the
            // releases at the continue label, which used to leak the current
            // element on every such exit. The continue-label releases below
            // may then run against an already-released slot on the normal
            // path only after a jump released it first - which cannot happen
            // (a jump leaves the loop entirely) - and hml_release nulls the
            // payload, so the pairing stays balanced. Initialized to null so
            // no path can release an indeterminate value.
            if (stmt->as.for_in.key_var) {
                codegen_writeln(ctx, "HmlValue %s = hml_val_null();", safe_key_var);
                codegen_add_local(ctx, stmt->as.for_in.key_var);
                if (ctx->current_scope) {
                    scope_add_var(ctx->current_scope, stmt->as.for_in.key_var);
                }
            }
            codegen_writeln(ctx, "HmlValue %s = hml_val_null();", safe_value_var);
            codegen_add_local(ctx, stmt->as.for_in.value_var);
            if (ctx->current_scope) {
                scope_add_var(ctx->current_scope, stmt->as.for_in.value_var);
            }

            // Everything registered above (iterable temp, key/value vars) is
            // this loop's own state: a labeled continue targeting this loop
            // must not release it.
            if (loop_label) {
                codegen_loop_label_set_continue_base(ctx);
            }

            // Fast path: array iteration first (most common) using inline hml_array_get_i32_fast
            codegen_writeln(ctx, "if (%s == HML_VAL_ARRAY) {", kind_var);
            codegen_indent_inc(ctx);
            if (stmt->as.for_in.key_var) {
                codegen_writeln(ctx, "%s = hml_val_i32(%s);", safe_key_var, idx_var);
            }
            codegen_writeln(ctx, "%s = hml_array_get_i32_fast(%s.as.as_array, %s);",
                          safe_value_var, iter_val, idx_var);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "} else if (%s == HML_VAL_STRING) {", kind_var);
            codegen_indent_inc(ctx);
            // O(1)-per-step UTF-8 cursor iteration (handles both ASCII and multibyte UTF-8 in O(N))
            if (stmt->as.for_in.key_var) {
                codegen_writeln(ctx, "%s = hml_val_i32(%s);", safe_key_var, idx_var);
            }
            codegen_writeln(ctx, "%s = hml_string_next_rune(%s.as.as_string, &%s);",
                          safe_value_var, iter_val, str_pos_var);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "} else {");
            codegen_indent_inc(ctx);
            // Object iteration
            if (stmt->as.for_in.key_var) {
                codegen_writeln(ctx, "%s = hml_object_key_at(%s, %s);", safe_key_var, iter_val, idx_var);
            }
            codegen_writeln(ctx, "%s = hml_object_value_at(%s, %s);", safe_value_var, iter_val, idx_var);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");
            free(kind_var);
            free(str_pos_var);

            // Keep the shared environment current for captured loop variables
            codegen_push_loop_body(ctx);
            int iteration_start = ctx->num_locals;
            if (stmt->as.for_in.key_var) {
                scope_add_var(ctx->current_scope, stmt->as.for_in.key_var);
                codegen_bind_block_capture(ctx, stmt->as.for_in.key_var);
                codegen_sync_captured_var(ctx, stmt->as.for_in.key_var, safe_key_var);
            }
            scope_add_var(ctx->current_scope, stmt->as.for_in.value_var);
            codegen_bind_block_capture(ctx, stmt->as.for_in.value_var);
            codegen_sync_captured_var(ctx, stmt->as.for_in.value_var, safe_value_var);

            // Generate body
            codegen_stmt(ctx, stmt->as.for_in.body);
            codegen_release_locals_range(ctx, iteration_start, ctx->num_locals);
            codegen_pop_loop_body(ctx);

            // Continue label - continue jumps here to release variables and increment
            codegen_writeln(ctx, "%s:;", continue_label);

            // Release loop variables (skip out-of-line call for primitives like i32/rune)
            if (stmt->as.for_in.key_var) {
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", safe_key_var);
            }
            codegen_writeln(ctx, "hml_release_if_needed(&%s);", safe_value_var);

            // Free sanitized names
            if (safe_key_var) free(safe_key_var);
            free(safe_value_var);

            // Increment index
            codegen_writeln(ctx, "%s++;", idx_var);

            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");

            // Cleanup: release the iterable. Paired with the retain
            // emitted right after it was evaluated (see the gated
            // hml_retain below the codegen_expr call). For a borrowed
            // iterable that pair is net-zero; for an owned call
            // temporary the retain is skipped so this release consumes
            // the call's original +1 instead of leaking it.
            codegen_writeln(ctx, "hml_release(&%s);", iter_val);
            codegen_remove_local(ctx, iter_val);

            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");
            // Restore num_locals (for-in vars are out of C scope)
            ctx->num_locals = forin_locals_start;
            codegen_pop_for_continue(ctx);
            codegen_pop_scope(ctx);
            free(continue_label);

            if (loop_label) {
                codegen_writeln(ctx, "%s:;", loop_break_label);
                codegen_pop_loop_label(ctx);
                free(loop_break_label);
                free(loop_continue_label);
            }

            ctx->loop_depth--;

            free(iter_val);
            free(idx_var);
            break;
        }

        case STMT_BLOCK: {
            // Push a new scope for proper lexical scoping in blocks
            codegen_push_scope(ctx);
            int block_locals_start = ctx->num_locals;
            codegen_writeln(ctx, "{");
            codegen_indent_inc(ctx);

            // OPTIMIZATION: Dead code elimination
            // Skip statements after return, throw, break, continue
            // Proof: Control flow terminators make subsequent code unreachable
            int block_terminated = 0;
            for (int i = 0; i < stmt->as.block.count; i++) {
                codegen_stmt(ctx, stmt->as.block.statements[i]);

                // Check if this statement terminates control flow
                if (ctx->optimize) {
                    Stmt *s = stmt->as.block.statements[i];
                    if (s->type == STMT_RETURN || s->type == STMT_THROW ||
                        s->type == STMT_BREAK || s->type == STMT_CONTINUE) {
                        block_terminated = 1;
                        break;
                    }
                }
            }

            // Release block-scoped boxed locals before exiting the C block.
            // Skip if terminated (return/break/continue already handled cleanup).
            if (!block_terminated) {
                codegen_release_locals_range(ctx, block_locals_start, ctx->num_locals);
            }

            // Restore num_locals so outer scopes don't see block-scoped locals.
            // Don't free local_vars strings — they may be referenced by closure
            // capture logic. They'll be freed by funcgen_restore_state at function exit.
            ctx->num_locals = block_locals_start;

            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");
            codegen_pop_scope(ctx);
            break;
        }

        case STMT_RETURN: {
            // Check if we're inside a try-finally block
            const char *finally_label = codegen_get_finally_label(ctx);
            if (finally_label) {
                // Inside try-finally: save return value and goto finally.
                // The return expression must be evaluated BEFORE popping the
                // exception contexts: if it throws (e.g. `return f();` where
                // f throws), the exception must land in this try's handler so
                // the finally block still runs.
                const char *ret_var = codegen_get_return_value_var(ctx);
                const char *has_ret = codegen_get_has_return_var(ctx);
                int tf = ctx->try_finally_depth - 1;
                if (stmt->as.return_stmt.value) {
                    // The return expression must be evaluated BEFORE popping
                    // exception contexts: if it throws, the exception must
                    // land in this try's handler so the finally still runs.
                    char *value = codegen_expr(ctx, stmt->as.return_stmt.value);
                    codegen_writeln(ctx, "%s = %s;", ret_var, value);
                    free(value);
                } else {
                    codegen_writeln(ctx, "%s = hml_val_null();", ret_var);
                }
                // Release locals declared inside the try body - the goto
                // skips the block-exit releases. The return value took its
                // own retain, so it survives this. (The pre-try locals are
                // released by the dispatch chain's final return cleanup.)
                codegen_release_locals_range(ctx, ctx->tf_num_locals[tf], ctx->num_locals);
                // Pop only the exception contexts between this return and
                // the target finally, INCLUSIVE of the target try's own
                // context (its natural pop is skipped by the goto). Popping
                // everything here (the old behavior) double-popped outer
                // contexts when finallys were nested: the dispatch after
                // each finally pops the next batch as it chains outward.
                codegen_emit_exception_pops(ctx, ctx->try_body_depth - ctx->tf_try_depth[tf]);
                codegen_writeln(ctx, "%s = 1;", has_ret);
                codegen_writeln(ctx, "goto %s;", finally_label);
            } else if (ctx->defer_stack) {
                // We have defers - need to save return value, execute defers, then return
                char *ret_val = codegen_temp(ctx);
                if (stmt->as.return_stmt.value) {
                    char *value = codegen_expr(ctx, stmt->as.return_stmt.value);
                    codegen_writeln(ctx, "HmlValue %s = %s;", ret_val, value);
                    free(value);
                } else {
                    codegen_writeln(ctx, "HmlValue %s = hml_val_null();", ret_val);
                }
                // Pop any exception contexts pushed by enclosing try-bodies
                // before returning, so a later throw on this thread does not
                // longjmp into this now-defunct stack frame.
                codegen_emit_return_try_pops(ctx);
                // Execute all defers in LIFO order
                codegen_defer_execute_all(ctx);
                // Pop this function's defer unwind context and run its defers
                codegen_emit_defer_exit(ctx);
                // Release body-local variables, owned params, and captures
                codegen_emit_local_cleanup(ctx, NULL);
                codegen_emit_param_cleanup(ctx);
                codegen_emit_capture_cleanup(ctx);
                if (ctx->stack_check) {
                    codegen_writeln(ctx, "HML_CALL_EXIT();");
                }
                codegen_emit_budget_check(ctx, ret_val);
                codegen_writeln(ctx, "return %s;", ret_val);
                free(ret_val);
            } else {
                // No defers or try-finally - check for tail call optimization
                // OPTIMIZATION: If returning a tail call to the current function,
                // convert to parameter reassignment + goto instead of actual call
                if (ctx->tail_call_func_name && stmt->as.return_stmt.value &&
                    is_tail_call_expr(stmt->as.return_stmt.value, ctx->tail_call_func_name)) {
                    // Tail call optimization: reassign parameters and goto start
                    Expr *call_expr = stmt->as.return_stmt.value;
                    Expr *func = ctx->tail_call_func_expr;
                    int num_params = func->as.function.num_params;
                    int num_call_args = call_expr->as.call.num_args;

                    // Evaluate new argument values first (before releasing old ones)
                    // Handle both positional and named arguments
                    char **new_arg_vals = NULL;
                    int *arg_provided = NULL;
                    if (num_params > 0) {
                        new_arg_vals = malloc(num_params * sizeof(char*));
                        arg_provided = calloc(num_params, sizeof(int));  // Track which params have values
                        if (!new_arg_vals || !arg_provided) {
                            free(new_arg_vals);
                            free(arg_provided);
                            codegen_error(ctx, 0, "Memory allocation failed for tail call arguments");
                            break;
                        }
                    }

                    // First pass: handle positional arguments (until we hit a named one)
                    int pos_idx = 0;
                    for (int i = 0; i < num_call_args; i++) {
                        if (call_expr->as.call.arg_names && call_expr->as.call.arg_names[i]) {
                            // Named argument - find matching parameter
                            const char *arg_name = call_expr->as.call.arg_names[i];
                            for (int p = 0; p < num_params; p++) {
                                if (strcmp(func->as.function.param_names[p], arg_name) == 0) {
                                    new_arg_vals[p] = codegen_expr(ctx, call_expr->as.call.args[i]);
                                    arg_provided[p] = 1;
                                    break;
                                }
                            }
                        } else {
                            // Positional argument
                            if (pos_idx < num_params) {
                                new_arg_vals[pos_idx] = codegen_expr(ctx, call_expr->as.call.args[i]);
                                arg_provided[pos_idx] = 1;
                                pos_idx++;
                            }
                        }
                    }

                    // Second pass: fill in defaults or null for unprovided parameters
                    for (int i = 0; i < num_params; i++) {
                        if (!arg_provided[i]) {
                            // Check if there's a default value
                            if (func->as.function.param_defaults &&
                                func->as.function.param_defaults[i]) {
                                new_arg_vals[i] = codegen_expr(ctx, func->as.function.param_defaults[i]);
                            } else {
                                new_arg_vals[i] = strdup("hml_val_null()");
                            }
                        }
                    }
                    free(arg_provided);

                    // Release old parameter values and assign new ones
                    for (int i = 0; i < num_params; i++) {
                        char *safe_param = codegen_sanitize_ident(func->as.function.param_names[i]);
                        codegen_writeln(ctx, "hml_release(&%s);", safe_param);
                        codegen_writeln(ctx, "%s = %s;", safe_param, new_arg_vals[i]);
                        funcgen_convert_param(ctx, func, i, safe_param);
                        free(safe_param);
                        free(new_arg_vals[i]);
                    }
                    free(new_arg_vals);

                    // Release body-local variables before looping back
                    codegen_emit_local_cleanup(ctx, NULL);

                    // Pop any exception contexts pushed by enclosing try-bodies
                    // before jumping back to the function start (otherwise each
                    // tail-call iteration would leak a context and a later
                    // throw could longjmp into a defunct frame).
                    codegen_emit_return_try_pops(ctx);

                    // Check tail-call depth before jumping back
                    if (ctx->stack_check) {
                        codegen_writeln(ctx, "HML_TAIL_CALL_CHECK(_tail_depth);");
                    }
                    // Jump back to the start of the function
                    codegen_writeln(ctx, "goto %s;", ctx->tail_call_label);
                } else if (stmt->as.return_stmt.value) {
                    // Regular return with value
                    // codegen_expr retains the value (via hml_retain_if_needed for idents),
                    // so the returned copy survives local cleanup even if the source is a local
                    char *value = codegen_expr(ctx, stmt->as.return_stmt.value);
                    char *ret_tmp = NULL;
                    if (ctx->budget_max_allocs >= 0) {
                        ret_tmp = codegen_temp(ctx);
                        codegen_writeln(ctx, "HmlValue %s = %s;", ret_tmp, value);
                    }
                    // Pop exception contexts pushed by enclosing try-bodies
                    // before returning (otherwise the jmp_buf survives past
                    // this stack frame and a later throw will longjmp into
                    // a defunct frame).
                    codegen_emit_return_try_pops(ctx);
                    // Pop this function's defer unwind context and run its defers
                    codegen_emit_defer_exit(ctx);
                    // Release body-local variables, owned params, and captures
                    codegen_emit_local_cleanup(ctx, NULL);
                    codegen_emit_param_cleanup(ctx);
                    codegen_emit_capture_cleanup(ctx);
                    if (ctx->stack_check) {
                        codegen_writeln(ctx, "HML_CALL_EXIT();");
                    }
                    if (ret_tmp) {
                        codegen_emit_budget_check(ctx, ret_tmp);
                        codegen_writeln(ctx, "return %s;", ret_tmp);
                        free(ret_tmp);
                    } else {
                        codegen_writeln(ctx, "return %s;", value);
                    }
                    free(value);
                } else {
                    // Pop exception contexts pushed by enclosing try-bodies
                    // before returning.
                    codegen_emit_return_try_pops(ctx);
                    // Pop this function's defer unwind context and run its defers
                    codegen_emit_defer_exit(ctx);
                    // Release body-local variables, owned params, and captures
                    codegen_emit_local_cleanup(ctx, NULL);
                    codegen_emit_param_cleanup(ctx);
                    codegen_emit_capture_cleanup(ctx);
                    if (ctx->stack_check) {
                        codegen_writeln(ctx, "HML_CALL_EXIT();");
                    }
                    codegen_emit_budget_check(ctx, NULL);
                    codegen_writeln(ctx, "return hml_val_null();");
                }
            }
            break;
        }

        case STMT_BREAK: {
            // A break that leaves a try body with a finally block routes
            // through the finally first (see emit_break_stmt).
            emit_break_stmt(ctx, stmt->as.break_stmt.label, stmt->line);
            break;
        }

        case STMT_CONTINUE: {
            // A continue that leaves a try body with a finally block routes
            // through the finally first (see emit_continue_stmt).
            emit_continue_stmt(ctx, stmt->as.continue_stmt.label, stmt->line);
            break;
        }

        case STMT_TRY: {
            codegen_writeln(ctx, "{");
            codegen_indent_inc(ctx);
            // Each phase pops before the next starts. Reuse one frame per
            // lexical try, including the catch and finally guards.
            codegen_writeln(ctx, "HmlExceptionContext _ex_ctx;");
            codegen_writeln(ctx, "hml_exception_push_stack(&_ex_ctx);");

            // Track if we need to re-throw after finally
            int has_finally = stmt->as.try_stmt.finally_block != NULL;
            int has_catch = stmt->as.try_stmt.catch_block != NULL;

            // Generate unique names for try-finally support: return, break,
            // and continue statements that leave the try body jump to the
            // finally label with a pending-action code, and the dispatch
            // chain after the finally re-emits the jump. Needed at top level
            // too (break/continue in top-level loops cross finallys there).
            char *finally_label = NULL;
            char *return_value_var = NULL;
            char *has_return_var = NULL;
            int needs_return_tracking = has_finally;

            if (needs_return_tracking) {
                finally_label = codegen_label(ctx);
                return_value_var = codegen_temp(ctx);
                has_return_var = codegen_temp(ctx);

                // Declare variables for tracking return from try block
                codegen_writeln(ctx, "HmlValue %s = hml_val_null();", return_value_var);
                codegen_writeln(ctx, "int %s = 0;", has_return_var);

                // Push try-finally context so return statements inside use goto
                codegen_push_try_finally(ctx, finally_label, return_value_var, has_return_var);
            }

            if (has_finally) {
                // Track exception state so a throw escaping the try body
                // (no catch) or escaping the catch block still runs the
                // finally block before unwinding to the outer handler.
                codegen_writeln(ctx, "int _had_exception = 0;");
                codegen_writeln(ctx, "HmlValue _saved_exception = hml_val_null();");
            }

            // Snapshot `self` so exception unwinding can restore it: a throw
            // inside a method call longjmps past hml_call_method's epilogue
            // (which normally restores the previous hml_self), so without
            // this a caught exception left `self` pointing at the innermost
            // throwing receiver for the rest of the enclosing method.
            char *saved_self_var = codegen_temp(ctx);
            if (has_catch || has_finally) {
                codegen_writeln(ctx, "HmlValue %s = hml_self;", saved_self_var);
            }

            codegen_writeln(ctx, "if (setjmp(_ex_ctx.exception_buf) == 0) {");
            codegen_indent_inc(ctx);
            // Track that we are now emitting code inside a try-body whose
            // exception context is still pushed on the runtime stack. Any
            // return/break/continue that escapes the try-body must pop it,
            // otherwise the jmp_buf survives past its stack frame and a
            // subsequent throw will longjmp into a dead frame.
            ctx->try_body_depth++;
            // Try block
            codegen_stmt(ctx, stmt->as.try_stmt.try_block);
            ctx->try_body_depth--;
            if (has_catch) {
                // Pop exception context on the success path (no exception thrown).
                // Emitted here while still inside the if-block, before indent_dec.
                codegen_writeln(ctx, "hml_exception_pop();");
            }
            codegen_indent_dec(ctx);
            if (has_catch) {
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                // Unwinding skipped the method-call epilogues; restore `self`.
                codegen_writeln(ctx, "hml_self = %s;", saved_self_var);
                // Save exception value BEFORE popping the context (pop frees it).
                // Then pop BEFORE executing catch body so that a rethrow (throw e)
                // inside catch propagates to the outer handler instead of
                // re-entering this catch block infinitely.
                char *saved_ex_var = codegen_temp(ctx);
                codegen_writeln(ctx, "HmlValue %s = hml_exception_get_value();", saved_ex_var);
                codegen_writeln(ctx, "hml_exception_pop();");
                // The catch parameter owns the caught exception. Declare it
                // before the guard below so the guard's handler can release
                // it: a catch body that throws (a rethrow or a wrapped
                // error) used to leak it, along with the exception (#660).
                char *safe_catch_param = NULL;
                if (stmt->as.try_stmt.catch_param) {
                    safe_catch_param = codegen_sanitize_ident(stmt->as.try_stmt.catch_param);
                    codegen_writeln(ctx, "HmlValue %s = %s;", safe_catch_param, saved_ex_var);
                } else {
                    // No catch parameter: release saved exception value
                    codegen_writeln(ctx, "hml_release(&%s);", saved_ex_var);
                }
                free(saved_ex_var);
                // Guard the catch body with its own exception context. A
                // throw out of it releases the catch parameter and, with a
                // finally block, is saved and re-thrown after the finally
                // block runs (matching the interpreter).
                codegen_writeln(ctx, "hml_exception_push_stack(&_ex_ctx);");
                codegen_writeln(ctx, "if (setjmp(_ex_ctx.exception_buf) == 0) {");
                codegen_indent_inc(ctx);
                // The catch body now runs with an extra live exception
                // context; any return/break/continue escaping it must
                // pop that context (same bookkeeping as a try-body).
                ctx->try_body_depth++;
                // Catch block - declare catch param as shadow var to shadow main vars
                if (safe_catch_param) {
                    codegen_add_shadow(ctx, stmt->as.try_stmt.catch_param);
                    // Also register as a cleanup-tracked local: it holds an
                    // owned reference, so a `return` inside the catch block
                    // must release it (codegen_emit_local_cleanup covers
                    // registered locals only). Removed again below so the
                    // function-exit cleanup doesn't release it twice.
                    codegen_add_local(ctx, stmt->as.try_stmt.catch_param);
                    codegen_stmt(ctx, stmt->as.try_stmt.catch_block);
                    codegen_writeln(ctx, "hml_release(&%s);", safe_catch_param);
                    // Remove catch param from shadow vars so outer scope variable is used again
                    codegen_remove_local(ctx, stmt->as.try_stmt.catch_param);
                    codegen_remove_shadow(ctx, stmt->as.try_stmt.catch_param);
                } else {
                    codegen_stmt(ctx, stmt->as.try_stmt.catch_block);
                }
                ctx->try_body_depth--;
                // Catch body completed normally: discard its guard context.
                codegen_writeln(ctx, "hml_exception_pop();");
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                // Unwinding skipped the method-call epilogues; restore `self`.
                codegen_writeln(ctx, "hml_self = %s;", saved_self_var);
                if (has_finally) {
                    // Catch body threw: save the exception for re-throw
                    // after the finally block runs.
                    codegen_writeln(ctx, "_had_exception = 1;");
                    codegen_writeln(ctx, "_saved_exception = hml_exception_get_value();");
                    codegen_writeln(ctx, "hml_exception_pop();");
                    if (safe_catch_param) {
                        codegen_writeln(ctx, "hml_release(&%s);", safe_catch_param);
                    }
                } else {
                    char *rethrow = codegen_temp(ctx);
                    codegen_writeln(ctx, "HmlValue %s = hml_exception_get_value();", rethrow);
                    codegen_writeln(ctx, "hml_exception_pop();");
                    if (safe_catch_param) {
                        codegen_writeln(ctx, "hml_release(&%s);", safe_catch_param);
                    }
                    codegen_writeln(ctx, "hml_throw(%s);", rethrow);
                    free(rethrow);
                }
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
                free(safe_catch_param);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            } else if (has_finally) {
                // try-finally without catch: save exception for re-throw
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                // Unwinding skipped the method-call epilogues; restore `self`.
                codegen_writeln(ctx, "hml_self = %s;", saved_self_var);
                codegen_writeln(ctx, "_had_exception = 1;");
                codegen_writeln(ctx, "_saved_exception = hml_exception_get_value();");
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
            } else {
                codegen_writeln(ctx, "}");
            }

            // For no-catch cases, pop exception context here before the finally block
            // so that exceptions thrown in finally propagate to the outer handler.
            // For has_catch, the pop was already emitted in both branches above.
            if (!has_catch) {
                codegen_writeln(ctx, "hml_exception_pop();");
            }

            // Finally block
            if (has_finally) {
                // Pop try-finally context before generating finally
                // (return statements in finally should not jump to itself).
                // Grab the pending-jump list from the popped slot right away:
                // a nested try inside the finally block would reuse the slot.
                TfPendingJump *pending = NULL;
                int num_pending = 0;
                if (needs_return_tracking) {
                    codegen_pop_try_finally(ctx);
                    int slot = ctx->try_finally_depth;
                    pending = ctx->tf_pending[slot];
                    num_pending = ctx->tf_num_pending[slot];
                    ctx->tf_pending[slot] = NULL;
                    ctx->tf_num_pending[slot] = 0;
                    ctx->tf_pending_cap[slot] = 0;

                    // Generate the finally label (jumped to from return/break/
                    // continue statements in the try body)
                    codegen_writeln(ctx, "%s:;", finally_label);
                }

                // Run the finally block under a guard exception context
                // that owns the pending exception (null if none). If the
                // finally block throws, hml_throw releases the pending one
                // as the new exception replaces it; if it leaves by
                // return/break/continue, popping the guard (emitted for every
                // escape, as for a try body) releases it. Previously the
                // pending exception leaked on both paths (#660).
                char *fin_ex = codegen_temp(ctx);
                codegen_writeln(ctx, "hml_exception_push_stack(&_ex_ctx);");
                codegen_writeln(ctx, "_ex_ctx.exception_value = _saved_exception;");
                codegen_writeln(ctx, "_saved_exception = hml_val_null();");
                codegen_writeln(ctx, "if (setjmp(_ex_ctx.exception_buf) == 0) {");
                codegen_indent_inc(ctx);
                ctx->try_body_depth++;
                codegen_stmt(ctx, stmt->as.try_stmt.finally_block);
                ctx->try_body_depth--;
                // Finally completed normally: take the pending exception back.
                codegen_writeln(ctx, "_saved_exception = _ex_ctx.exception_value;");
                codegen_writeln(ctx, "_ex_ctx.exception_value = hml_val_null();");
                codegen_writeln(ctx, "hml_exception_pop();");
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "} else {");
                codegen_indent_inc(ctx);
                // Finally threw: propagate its exception instead.
                codegen_writeln(ctx, "hml_self = %s;", saved_self_var);
                codegen_writeln(ctx, "HmlValue %s = hml_exception_get_value();", fin_ex);
                codegen_writeln(ctx, "hml_exception_pop();");
                codegen_writeln(ctx, "hml_throw(%s);", fin_ex);
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");
                free(fin_ex);

                // Re-throw the saved exception if the try body threw with no
                // catch, or if the catch block itself threw.
                codegen_writeln(ctx, "if (_had_exception) {");
                codegen_indent_inc(ctx);
                codegen_writeln(ctx, "hml_throw(_saved_exception);");
                codegen_indent_dec(ctx);
                codegen_writeln(ctx, "}");

                // Dispatch the pending action recorded before the jump to the
                // finally label. Each branch re-emits the original jump at
                // this lexical position; if it crosses ANOTHER finally, the
                // emission routes to that one (transferring the pending
                // state), chaining outward until the jump lands.
                if (needs_return_tracking) {
                    // action 1: return (only possible inside a function)
                    if (ctx->in_function) {
                        codegen_writeln(ctx, "if (%s == 1) {", has_return_var);
                        codegen_indent_inc(ctx);
                        const char *outer_label = codegen_get_finally_label(ctx);
                        if (outer_label) {
                            // A nested try-finally: transfer the pending
                            // return to the outer context instead of
                            // returning directly (which skipped every outer
                            // finally block).
                            int od = ctx->try_finally_depth - 1;
                            codegen_emit_exception_pops(ctx,
                                ctx->try_body_depth - ctx->tf_try_depth[od]);
                            codegen_writeln(ctx, "%s = %s;",
                                ctx->return_value_vars[od], return_value_var);
                            codegen_writeln(ctx, "%s = 1;", ctx->has_return_vars[od]);
                            codegen_writeln(ctx, "goto %s;", outer_label);
                        } else {
                            // Pop any exception contexts pushed by try-bodies
                            // that still enclose this finally (contexts up to
                            // here were popped at the jump site / by earlier
                            // links of the chain).
                            codegen_emit_return_try_pops(ctx);
                            // Pop this function's defer unwind context and run its defers
                            codegen_emit_defer_exit(ctx);
                            // Release body-local variables, owned params, and captures
                            codegen_emit_local_cleanup(ctx, NULL);
                            codegen_emit_param_cleanup(ctx);
                            codegen_emit_capture_cleanup(ctx);
                            if (ctx->stack_check) {
                                codegen_writeln(ctx, "HML_CALL_EXIT();");
                            }
                            codegen_emit_budget_check(ctx, return_value_var);
                            codegen_writeln(ctx, "return %s;", return_value_var);
                        }
                        codegen_indent_dec(ctx);
                        codegen_writeln(ctx, "}");
                    }
                    // action 2: unlabeled break (only reachable - and only
                    // valid C - when the try sits inside a loop or switch)
                    if (ctx->loop_body_depth > 0 || ctx->switch_depth > 0) {
                        codegen_writeln(ctx, "if (%s == 2) {", has_return_var);
                        codegen_indent_inc(ctx);
                        emit_break_stmt(ctx, NULL, stmt->line);
                        codegen_indent_dec(ctx);
                        codegen_writeln(ctx, "}");
                    }
                    // action 3: unlabeled continue (only reachable inside a loop)
                    if (ctx->loop_body_depth > 0) {
                        codegen_writeln(ctx, "if (%s == 3) {", has_return_var);
                        codegen_indent_inc(ctx);
                        emit_continue_stmt(ctx, NULL, stmt->line);
                        codegen_indent_dec(ctx);
                        codegen_writeln(ctx, "}");
                    }
                    // actions 4+: labeled break/continue
                    for (int p = 0; p < num_pending; p++) {
                        codegen_writeln(ctx, "if (%s == %d) {", has_return_var, 4 + p);
                        codegen_indent_inc(ctx);
                        if (pending[p].is_continue) {
                            emit_continue_stmt(ctx, pending[p].label, stmt->line);
                        } else {
                            emit_break_stmt(ctx, pending[p].label, stmt->line);
                        }
                        codegen_indent_dec(ctx);
                        codegen_writeln(ctx, "}");
                    }
                    codegen_try_finally_free_pending(pending, num_pending);

                    free(finally_label);
                    free(return_value_var);
                    free(has_return_var);
                }
            }

            free(saved_self_var);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");
            break;
        }

        case STMT_THROW: {
            char *value = codegen_expr(ctx, stmt->as.throw_stmt.value);
            // Execute defers before throwing (they must run)
            if (ctx->defer_stack) {
                codegen_defer_execute_all(ctx);
            }
            codegen_writeln(ctx, "hml_throw(%s);", value);
            free(value);
            break;
        }

        case STMT_SWITCH: {
            // Generate switch with fall-through using goto labels
            // This matches interpreter behavior where execution continues
            // from matched case until break is encountered
            char *expr_val = codegen_expr(ctx, stmt->as.switch_stmt.expr);
            int num_cases = stmt->as.switch_stmt.num_cases;
            int has_default = 0;
            int default_idx = -1;

            // Find default case
            for (int i = 0; i < num_cases; i++) {
                if (stmt->as.switch_stmt.case_values[i] == NULL) {
                    has_default = 1;
                    default_idx = i;
                    break;
                }
            }

            // Generate unique labels for this switch
            char **case_labels = NULL;
            if (num_cases > 0) {
                case_labels = malloc(num_cases * sizeof(char*));
                if (!case_labels) {
                    codegen_error(ctx, 0, "Memory allocation failed for switch case labels");
                    free(expr_val);
                    break;
                }
            }
            for (int i = 0; i < num_cases; i++) {
                case_labels[i] = codegen_label(ctx);
            }
            char *end_label = codegen_label(ctx);

            // Track switch context so break generates goto end_label
            codegen_push_switch(ctx, end_label);

            codegen_writeln(ctx, "{");
            codegen_indent_inc(ctx);

            // Register the subject temp as a cleanup-tracked local while the
            // case bodies are generated: a return, continue, or labeled
            // break inside a case jumps past the release block after
            // end_label, and the jump-site cleanup only releases registered
            // locals. Without this every such jump leaked the switch subject
            // (e.g. a heap-string subject in a `while { switch(s) {
            // default: continue; } }` loop leaked per iteration). Removed
            // again after the end-label release so nothing releases it twice.
            codegen_add_local_raw(ctx, expr_val);

            const char *miss = has_default ? case_labels[default_idx] : end_label;
            int complete = emit_switch_dispatch(ctx, stmt, expr_val, case_labels, miss);

            // Generate case matching logic - jump to first matching case.
            // Case values are evaluated LAZILY, in order, stopping at the
            // first match (interpreter parity): pre-generating every case
            // value ran their side effects even for cases after the match,
            // and a throwing case expression after the matching one raised
            // a phantom exception the interpreter never sees. Each value is
            // released immediately after its comparison, so no case temp
            // survives into the case bodies.
            for (int i = 0; !complete && i < num_cases; i++) {
                if (stmt->as.switch_stmt.case_values[i] == NULL) continue;  // Skip default in matching
                char *case_val = codegen_expr(ctx, stmt->as.switch_stmt.case_values[i]);
                char *match_var = codegen_temp(ctx);
                codegen_writeln(ctx, "int %s = hml_switch_equal(%s, %s);",
                              match_var, expr_val, case_val);
                codegen_writeln(ctx, "hml_release_if_needed(&%s);", case_val);
                codegen_writeln(ctx, "if (%s) goto %s;", match_var, case_labels[i]);
                free(match_var);
                free(case_val);
            }

            // If no case matched, jump to default or end
            if (!complete) codegen_writeln(ctx, "goto %s;", miss);

            // Generate case bodies with labels - fall-through happens naturally
            for (int i = 0; i < num_cases; i++) {
                codegen_writeln(ctx, "%s:;", case_labels[i]);
                codegen_stmt(ctx, stmt->as.switch_stmt.case_bodies[i]);
                // No automatic break - fall through to next case
            }

            // End label for cleanup
            codegen_writeln(ctx, "%s:;", end_label);

            codegen_writeln(ctx, "hml_release(&%s);", expr_val);
            codegen_remove_local(ctx, expr_val);
            codegen_indent_dec(ctx);
            codegen_writeln(ctx, "}");

            // Pop switch context
            codegen_pop_switch(ctx);

            // Free labels
            for (int i = 0; i < num_cases; i++) {
                free(case_labels[i]);
            }
            free(case_labels);
            free(end_label);
            free(expr_val);
            break;
        }

        case STMT_DEFER: {
            ctx->has_defers = 1;  // Mark that this function has defers
            // Wrap the deferred expression in a synthesized zero-arg closure
            // and push it on the runtime defer stack. The closure captures
            // referenced variables through the normal closure machinery, so
            // the expression is evaluated at function exit with the values
            // the variables have THEN - matching the interpreter, which
            // stores the AST plus its environment. (Eagerly evaluating call
            // arguments at registration time diverged: `defer print(x)`
            // printed x's registration-time value.)
            //
            // The synthesized nodes intentionally leak: ClosureInfo keeps a
            // pointer to the function expression until closure bodies are
            // generated at the end of codegen, and the compiler is a
            // short-lived process.
            Stmt *defer_body = calloc(1, sizeof(Stmt));
            Expr *defer_fn = calloc(1, sizeof(Expr));
            if (!defer_body || !defer_fn) {
                free(defer_body);
                free(defer_fn);
                codegen_error(ctx, 0, "Memory allocation failed for defer closure");
                break;
            }
            defer_body->type = STMT_EXPR;
            defer_body->line = stmt->line;
            defer_body->column = stmt->column;
            defer_body->as.expr = stmt->as.defer_stmt.call;
            defer_fn->type = EXPR_FUNCTION;
            defer_fn->line = stmt->line;
            defer_fn->column = stmt->column;
            defer_fn->as.function.body = defer_body;
            // All other function fields stay zero/NULL (no params, not async)

            char *closure_val = codegen_expr(ctx, defer_fn);
            codegen_writeln(ctx, "hml_defer_push_call(%s);", closure_val);
            codegen_writeln(ctx, "hml_release(&%s);", closure_val);
            free(closure_val);
            break;
        }

        case STMT_ENUM: {
            // Generate enum as a const object with variant values
            const char *raw_enum_name = stmt->as.enum_decl.name;

            // Determine the correct variable name with prefix
            char prefixed_name[CODEGEN_MANGLED_NAME_SIZE];
            char *sanitized_local = NULL;
            const char *enum_name = raw_enum_name;
            int is_function_local = 0;
            if (ctx->current_module && !codegen_is_local(ctx, raw_enum_name)) {
                snprintf(prefixed_name, sizeof(prefixed_name), "%s%s",
                        ctx->current_module->module_prefix, raw_enum_name);
                enum_name = prefixed_name;
            } else if (codegen_is_main_var(ctx, raw_enum_name)) {
                snprintf(prefixed_name, sizeof(prefixed_name), "_main_%s", raw_enum_name);
                enum_name = prefixed_name;
            } else {
                // Enum declared inside a function body: there is no
                // pre-declared static for it, so a bare assignment produced
                // `Color = hml_val_object();` with no declaration and the C
                // build failed. Declare it as a fresh local instead.
                is_function_local = 1;
                sanitized_local = codegen_sanitize_ident(raw_enum_name);
                enum_name = sanitized_local;
            }

            if (is_function_local) {
                if (ctx->type_ctx) {
                    type_check_clear_unboxable(ctx->type_ctx, raw_enum_name);
                }
                codegen_writeln(ctx, "HmlValue %s = hml_val_object();", enum_name);
            } else {
                codegen_writeln(ctx, "%s = hml_val_object();", enum_name);
            }

            // Track variant values for registration
            int *variant_values = NULL;
            if (stmt->as.enum_decl.num_variants > 0) {
                variant_values = malloc(sizeof(int) * stmt->as.enum_decl.num_variants);
                if (!variant_values) {
                    codegen_error(ctx, 0, "Memory allocation failed for enum variant values");
                    break;
                }
            }
            // Evaluate enum variant values at runtime so expression values
            // (e.g. `base + 5`, unary `-1`, etc.) auto-increment and register
            // identically to the interpreter.
            codegen_writeln(ctx, "{");
            ctx->indent++;
            codegen_writeln(ctx, "int32_t _enum_next = 0;");
            codegen_writeln(ctx, "int32_t _enum_values_%s[%d];", raw_enum_name,
                          stmt->as.enum_decl.num_variants > 0 ? stmt->as.enum_decl.num_variants : 1);
            for (int i = 0; i < stmt->as.enum_decl.num_variants; i++) {
                char *variant_name = stmt->as.enum_decl.variant_names[i];

                if (stmt->as.enum_decl.variant_values[i]) {
                    char *val = codegen_expr(ctx, stmt->as.enum_decl.variant_values[i]);
                    codegen_writeln(ctx, "int32_t _ev_%d = hml_to_i32(%s);", i, val);
                    codegen_writeln(ctx, "hml_object_set_field(%s, \"%s\", hml_val_i32(_ev_%d));",
                                  enum_name, variant_name, i);
                    codegen_writeln(ctx, "hml_release(&%s);", val);
                    codegen_writeln(ctx, "_enum_values_%s[%d] = _ev_%d;", raw_enum_name, i, i);
                    codegen_writeln(ctx, "_enum_next = _ev_%d + 1;", i);
                    free(val);
                } else {
                    codegen_writeln(ctx, "_enum_values_%s[%d] = _enum_next;", raw_enum_name, i);
                    codegen_writeln(ctx, "hml_object_set_field(%s, \"%s\", hml_val_i32(_enum_next));",
                                  enum_name, variant_name);
                    codegen_writeln(ctx, "_enum_next++;");
                }
            }
            codegen_writeln(ctx, "hml_register_enum(\"%s\", _enum_values_%s, %d);",
                          raw_enum_name, raw_enum_name, stmt->as.enum_decl.num_variants);
            ctx->indent--;
            codegen_writeln(ctx, "}");
            free(variant_values);

            // Add enum as local variable (using raw name for lookup)
            codegen_add_local(ctx, raw_enum_name);
            if (is_function_local && ctx->current_scope) {
                scope_add_var(ctx->current_scope, raw_enum_name);
            }
            free(sanitized_local);
            break;
        }

        case STMT_DEFINE_OBJECT: {
            // Generate type definition registration at runtime
            char *type_name = stmt->as.define_object.name;
            int num_fields = stmt->as.define_object.num_fields;

            // Generate field definitions array
            codegen_writeln(ctx, "{");
            ctx->indent++;
            codegen_writeln(ctx, "HmlTypeField _type_fields_%s[%d];",
                          type_name, num_fields > 0 ? num_fields : 1);

            for (int i = 0; i < num_fields; i++) {
                char *field_name = stmt->as.define_object.field_names[i];
                Type *field_type = stmt->as.define_object.field_types[i];
                int is_optional = stmt->as.define_object.field_optional[i];
                Expr *default_expr = stmt->as.define_object.field_defaults[i];

                codegen_writeln(ctx, "_type_fields_%s[%d].name = \"%s\";",
                              type_name, i, field_name);

                // Map Type to HML_VAL_* type using helper (-1 means any type)
                const char *type_str = field_type ? type_kind_to_hml_val(field_type->kind) : NULL;
                if (type_str) {
                    codegen_writeln(ctx, "_type_fields_%s[%d].type_kind = %s;",
                                  type_name, i, type_str);
                } else {
                    codegen_writeln(ctx, "_type_fields_%s[%d].type_kind = -1;",
                                  type_name, i);
                }
                codegen_writeln(ctx, "_type_fields_%s[%d].is_optional = %d;",
                              type_name, i, is_optional);

                // Generate default value if present
                if (default_expr) {
                    char *default_val = codegen_expr(ctx, default_expr);
                    codegen_writeln(ctx, "_type_fields_%s[%d].default_value = %s;",
                                  type_name, i, default_val);
                    free(default_val);
                } else {
                    codegen_writeln(ctx, "_type_fields_%s[%d].default_value = hml_val_null();",
                                  type_name, i);
                }
            }

            // Register the type
            codegen_writeln(ctx, "hml_register_type(\"%s\", _type_fields_%s, %d);",
                          type_name, type_name, num_fields);
            ctx->indent--;
            codegen_writeln(ctx, "}");
            break;
        }

        case STMT_IMPORT: {
            // Handle module imports
            if (!ctx->module_cache) {
                codegen_warning(ctx, stmt->line, "import without module cache: \"%s\"", stmt->as.import_stmt.module_path);
                break;
            }

            // Resolve the import path
            const char *importer_path = ctx->current_module ? ctx->current_module->absolute_path : NULL;
            char *resolved = resolve_module_path(ctx->module_cache->resolver, importer_path,
                stmt->as.import_stmt.module_path);
            if (!resolved) {
                codegen_error(ctx, stmt->line, "could not resolve import \"%s\"", stmt->as.import_stmt.module_path);
                break;
            }

            // Get or compile the module
            CompiledModule *imported = module_get_cached(ctx->module_cache, resolved);
            if (!imported) {
                imported = module_compile(ctx, resolved);
            }
            free(resolved);

            if (!imported) {
                codegen_error(ctx, stmt->line, "failed to compile import \"%s\"", stmt->as.import_stmt.module_path);
                break;
            }

            // Generate import binding code
            codegen_writeln(ctx, "// Import from \"%s\"", stmt->as.import_stmt.module_path);

            if (stmt->as.import_stmt.is_namespace) {
                char *ns_name = stmt->as.import_stmt.namespace_name;
                if (ns_name != NULL) {
                    // Namespace import: import * as name from "module"
                    // Create an object containing all exports

                    // Determine the correct variable name
                    // - In module context: use module prefix (e.g., _mod15_env)
                    // - In main file: use _main_ prefix (e.g., _main_env)
                    char prefixed_name[CODEGEN_MANGLED_NAME_SIZE];
                    const char *var_name = ns_name;
                    int is_prefixed = 0;
                    if (ctx->current_module) {
                        snprintf(prefixed_name, sizeof(prefixed_name), "%s%s",
                                ctx->current_module->module_prefix, ns_name);
                        var_name = prefixed_name;
                        is_prefixed = 1;
                    } else if (codegen_is_main_var(ctx, ns_name)) {
                        snprintf(prefixed_name, sizeof(prefixed_name), "_main_%s", ns_name);
                        var_name = prefixed_name;
                        is_prefixed = 1;
                    }

                    // Initialize namespace object with exports (variable already declared as static)
                    codegen_writeln(ctx, "%s = hml_val_object();", var_name);

                    // Only register a local when the C symbol really is the
                    // bare name. Registering `rules` for a value that lives in
                    // `_modNN_rules` made every reference from the module's own
                    // top-level code resolve down the local path and emit the
                    // bare name, so `import * as rules` followed by any use of
                    // `rules` in a module initializer - directly, or captured by
                    // a closure there - generated C that said `rules` with
                    // nothing declaring it. Module-level `let`s never register a
                    // local for exactly this reason: the identifier path then
                    // reaches the module-prefix case and emits _modNN_rules.
                    if (!is_prefixed) {
                        codegen_add_local(ctx, ns_name);
                    }

                    for (int i = 0; i < imported->num_exports; i++) {
                        ExportedSymbol *exp = &imported->exports[i];
                        codegen_writeln(ctx, "hml_object_set_field(%s, \"%s\", %s);", var_name, exp->name, exp->mangled_name);
                    }
                } else {
                    // Star import: import * from "module" - import all exports directly
                    for (int i = 0; i < imported->num_exports; i++) {
                        ExportedSymbol *exp = &imported->exports[i];
                        // Defense-in-depth: #undef any name that could be a C preprocessor macro,
                        // so even if sanitization were bypassed, the generated C code compiles.
                        char *safe_name = codegen_sanitize_ident(exp->name);
                        codegen_write(ctx, "#undef %s\n", exp->name);
                        codegen_writeln(ctx, "HmlValue %s = %s;", safe_name, exp->mangled_name);
                        codegen_add_local(ctx, exp->name);
                        free(safe_name);
                    }
                }
            } else {
                // Named imports: import { a, b as c } from "module"
                for (int i = 0; i < stmt->as.import_stmt.num_imports; i++) {
                    const char *import_name = stmt->as.import_stmt.import_names[i];
                    const char *alias = stmt->as.import_stmt.import_aliases[i];
                    const char *bind_name = alias ? alias : import_name;

                    // Find the export in the imported module
                    ExportedSymbol *exp = module_find_export(imported, import_name);
                    if (exp) {
                        // Defense-in-depth: #undef any name that could be a C preprocessor macro
                        char *safe_bind = codegen_sanitize_ident(bind_name);
                        codegen_write(ctx, "#undef %s\n", bind_name);
                        codegen_writeln(ctx, "HmlValue %s = %s;", safe_bind, exp->mangled_name);
                        codegen_add_local(ctx, bind_name);
                        free(safe_bind);
                    } else {
                        codegen_error(ctx, stmt->line, "'%s' is not exported from module \"%s\"",
                                     import_name, stmt->as.import_stmt.module_path);
                        char *safe_bind = codegen_sanitize_ident(bind_name);
                        codegen_writeln(ctx, "HmlValue %s = hml_val_null();", safe_bind);
                        codegen_add_local(ctx, bind_name);
                        free(safe_bind);
                    }
                }
            }
            break;
        }

        case STMT_EXPORT: {
            // Handle export statements
            if (stmt->as.export_stmt.is_declaration && stmt->as.export_stmt.declaration) {
                // Export declaration: export let x = 1; or export fn foo() {}
                Stmt *decl = stmt->as.export_stmt.declaration;

                // If we're in a module context, use prefixed names
                if (ctx->current_module) {
                    const char *name = NULL;
                    if (decl->type == STMT_LET) {
                        name = decl->as.let.name;
                    } else if (decl->type == STMT_CONST) {
                        name = decl->as.const_stmt.name;
                    } else if (decl->type == STMT_EXTERN_FN) {
                        name = decl->as.extern_fn.function_name;
                    }

                    if (name) {
                        // Generate assignment to global mangled name (already declared as static)
                        char mangled[CODEGEN_MANGLED_NAME_SIZE];
                        snprintf(mangled, sizeof(mangled), "%s%s", ctx->current_module->module_prefix, name);

                        if (decl->type == STMT_LET && decl->as.let.value) {
                            // Check if it's a function definition
                            if (decl->as.let.value->type == EXPR_FUNCTION) {
                                Expr *func = decl->as.let.value;
                                codegen_module_function_value(ctx, mangled, name, func);
                            } else {
                                char *val = codegen_expr(ctx, decl->as.let.value);
                                codegen_writeln(ctx, "%s = %s;", mangled, val);
                                free(val);
                            }
                        } else if (decl->type == STMT_CONST && decl->as.const_stmt.value) {
                            char *val = codegen_expr(ctx, decl->as.const_stmt.value);
                            codegen_emit_typed_init(ctx, mangled, val, decl->as.const_stmt.type_annotation, 0);
                            free(val);
                        } else if (decl->type == STMT_EXTERN_FN) {
                            // Export extern function - assign wrapper function to module global
                            int num_params = decl->as.extern_fn.num_params;
                            codegen_writeln(ctx, "%s = hml_val_function((void*)hml_fn_%s, %d, %d, 0);",
                                          mangled, name, num_params, num_params);
                        }
                    } else {
                        // For non-variable exports, just generate the declaration
                        codegen_stmt(ctx, decl);
                    }
                } else {
                    // Not in module context, just generate the declaration
                    codegen_stmt(ctx, decl);
                }
            } else if (stmt->as.export_stmt.is_reexport) {
                // Re-export: export { a, b } from "other"
                // This is handled during module compilation, no runtime code needed
                codegen_writeln(ctx, "// Re-export from \"%s\" (handled at compile time)", stmt->as.export_stmt.module_path);
            } else {
                // Export list: export { a, b }
                // This just marks existing variables as exported, no code needed
                codegen_writeln(ctx, "// Export list (handled at compile time)");
            }
            break;
        }

        case STMT_IMPORT_FFI: {
            // Load the FFI library into a per-library global so two imports
            // (e.g. libsqlite3 + libcrypto via @stdlib/sqlite + @stdlib/uuid)
            // don't clobber each other. The matching wrapper for each extern_fn
            // looks up against the same `_ffi_lib_<sanitized>` name, computed
            // from the same library path string.
            char sanitized[256];
            codegen_ffi_sanitize_libname(stmt->as.import_ffi.library_path,
                                         sanitized, sizeof(sanitized));
            // Escape the raw path before embedding it in a C string literal;
            // Windows-style paths (backslashes) or quotes would otherwise emit
            // malformed C (e.g. `\l`, `\f`) or break the literal entirely.
            char *escaped_path = codegen_escape_string(stmt->as.import_ffi.library_path);
            codegen_writeln(ctx, "_ffi_lib_%s = hml_ffi_load_import(\"%s\");",
                            sanitized, escaped_path);
            free(escaped_path);
            break;
        }

        case STMT_EXTERN_FN:
            // Wrapper function is generated in codegen_program, nothing to do here
            break;

        case STMT_TYPE_ALIAS:
            // Type aliases are handled at compile time during type checking
            // No runtime code is generated for them
            break;

        default:
            codegen_error(ctx, stmt->line, "unsupported statement type %d", stmt->type);
            break;
    }
    if (scan_block) shared_env_clear(ctx);
}
