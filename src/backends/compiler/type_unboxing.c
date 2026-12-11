/*
 * Hemlock Compiler - Unboxing Optimization Analysis
 *
 * Analyzes variables to determine which can use native C types instead of
 * HmlValue (unboxing). Includes loop counter, accumulator, and typed
 * variable analysis.
 */

#include "type_check_internal.h"
#include "type_promotion.h"
#include "hemlock_alloc.h"

// ========== CHECKED <-> SHARED TYPE MAPPING ==========

static HmlTypeKind checked_to_tk(CheckedTypeKind kind) {
    switch (kind) {
        case CHECKED_I8:   return HML_TK_I8;
        case CHECKED_I16:  return HML_TK_I16;
        case CHECKED_I32:  return HML_TK_I32;
        case CHECKED_I64:  return HML_TK_I64;
        case CHECKED_U8:   return HML_TK_U8;
        case CHECKED_U16:  return HML_TK_U16;
        case CHECKED_U32:  return HML_TK_U32;
        case CHECKED_U64:  return HML_TK_U64;
        case CHECKED_F32:  return HML_TK_F32;
        case CHECKED_F64:  return HML_TK_F64;
        case CHECKED_RUNE: return HML_TK_RUNE;
        case CHECKED_BOOL: return HML_TK_BOOL;
        default:           return HML_TK_OTHER;
    }
}

static CheckedTypeKind tk_to_checked(HmlTypeKind tk) {
    switch (tk) {
        case HML_TK_I8:   return CHECKED_I8;
        case HML_TK_I16:  return CHECKED_I16;
        case HML_TK_I32:  return CHECKED_I32;
        case HML_TK_I64:  return CHECKED_I64;
        case HML_TK_U8:   return CHECKED_U8;
        case HML_TK_U16:  return CHECKED_U16;
        case HML_TK_U32:  return CHECKED_U32;
        case HML_TK_U64:  return CHECKED_U64;
        case HML_TK_F32:  return CHECKED_F32;
        case HML_TK_F64:  return CHECKED_F64;
        case HML_TK_RUNE: return CHECKED_RUNE;
        case HML_TK_BOOL: return CHECKED_BOOL;
        default:           return CHECKED_UNKNOWN;
    }
}

// Promote two CheckedTypeKinds using the shared type promotion rules
CheckedTypeKind checked_promote(CheckedTypeKind a, CheckedTypeKind b) {
    HmlTypeKind ta = checked_to_tk(a);
    HmlTypeKind tb = checked_to_tk(b);
    if (ta == HML_TK_OTHER || tb == HML_TK_OTHER) return CHECKED_UNKNOWN;
    return tk_to_checked(hml_tk_promote(ta, tb));
}

// Native result type of `/`. Division always returns a float: f32 when the
// operands promote to f32 (i8..u32 or f32 with f32), f64 otherwise. An
// operand of unknown type could be f32 at runtime, so the result is only
// known when the other side is f64 (#718).
static CheckedTypeKind div_native_type(CheckedTypeKind left, CheckedTypeKind right) {
    if (left == CHECKED_F64 || right == CHECKED_F64) return CHECKED_F64;
    if (left == CHECKED_UNKNOWN || right == CHECKED_UNKNOWN) return CHECKED_UNKNOWN;
    CheckedTypeKind promoted = checked_promote(left, right);
    if (promoted == CHECKED_UNKNOWN) return CHECKED_UNKNOWN;
    return promoted == CHECKED_F32 ? CHECKED_F32 : CHECKED_F64;
}

// ========== UNBOXING OPTIMIZATION ==========

void type_check_mark_unboxable(TypeCheckContext *ctx, const char *name,
                               CheckedTypeKind native_type, int is_loop_counter,
                               int is_accumulator, int is_typed_var) {
    if (!ctx) return;

    // Check if already marked
    for (UnboxableVar *u = ctx->unboxable_vars; u; u = u->next) {
        if (strcmp(u->name, name) == 0) {
            // The function-level analysis decided this name stays boxed;
            // codegen-time re-analysis (e.g. of a for loop) must not undo it.
            if (u->force_boxed) return;
            // Update if more specific
            if (native_type != CHECKED_UNKNOWN) {
                u->native_type = native_type;
            }
            u->is_loop_counter |= is_loop_counter;
            u->is_accumulator |= is_accumulator;
            u->is_typed_var |= is_typed_var;
            return;
        }
    }
    // Add new entry
    UnboxableVar *u = malloc(sizeof(UnboxableVar));
    u->name = strdup(name);
    u->native_type = native_type;
    u->is_loop_counter = is_loop_counter;
    u->is_accumulator = is_accumulator;
    u->is_typed_var = is_typed_var;
    u->decl_count = 0;
    u->decl_conflict = 0;
    u->force_boxed = 0;
    u->next = ctx->unboxable_vars;
    ctx->unboxable_vars = u;
}

// Mark a *declaration* (let / const / for-loop counter) as unboxable and
// record it, so type_check_analyze_function_for_unboxing() can tell whether
// every declaration of the name agreed.
static void mark_declaration_unboxable(TypeCheckContext *ctx, const char *name,
                                       CheckedTypeKind native_type, int is_loop_counter,
                                       int is_typed_var) {
    CheckedTypeKind previous = CHECKED_UNKNOWN;
    int had_decl = 0;
    for (UnboxableVar *u = ctx->unboxable_vars; u; u = u->next) {
        if (strcmp(u->name, name) == 0) {
            previous = u->native_type;
            had_decl = u->decl_count > 0;
            break;
        }
    }
    type_check_mark_unboxable(ctx, name, native_type, is_loop_counter, 0, is_typed_var);
    for (UnboxableVar *u = ctx->unboxable_vars; u; u = u->next) {
        if (strcmp(u->name, name) == 0) {
            if (had_decl && previous != native_type) {
                u->decl_conflict = 1;
            }
            u->decl_count++;
            break;
        }
    }
}

CheckedTypeKind type_check_get_unboxable(TypeCheckContext *ctx, const char *name) {
    if (!ctx) return CHECKED_UNKNOWN;

    // First check if this is a function parameter - parameters are always HmlValue
    // and cannot be unboxed, even if a variable with the same name was marked
    // as unboxable in a different scope
    for (TypeCheckEnv *env = ctx->current_env; env; env = env->parent) {
        for (TypeCheckBinding *b = env->bindings; b; b = b->next) {
            if (strcmp(b->name, name) == 0) {
                if (b->is_param) {
                    return CHECKED_UNKNOWN;  // Parameters cannot be unboxed
                }
                break;  // Found the binding, not a parameter
            }
        }
    }

    for (UnboxableVar *u = ctx->unboxable_vars; u; u = u->next) {
        if (strcmp(u->name, name) == 0) {
            return u->native_type;
        }
    }
    return CHECKED_UNKNOWN;
}

void type_check_clear_unboxable(TypeCheckContext *ctx, const char *name) {
    if (!ctx || !name) return;

    UnboxableVar **prev = &ctx->unboxable_vars;
    for (UnboxableVar *u = ctx->unboxable_vars; u; u = u->next) {
        if (strcmp(u->name, name) == 0) {
            if (u->force_boxed) {
                // Keep the force_boxed sentinel so later codegen-time
                // re-analysis cannot re-unbox this variable.
                u->native_type = CHECKED_UNKNOWN;
                u->is_loop_counter = 0;
                u->is_accumulator = 0;
                u->is_typed_var = 0;
                return;
            }
            // Remove from list
            *prev = u->next;
            free(u->name);
            free(u);
            return;
        }
        prev = &u->next;
    }
}

void type_check_clear_all_unboxable(TypeCheckContext *ctx) {
    if (!ctx) return;

    UnboxableVar *u = ctx->unboxable_vars;
    while (u) {
        UnboxableVar *next = u->next;
        free(u->name);
        free(u);
        u = next;
    }
    ctx->unboxable_vars = NULL;
}

int type_check_is_loop_counter(TypeCheckContext *ctx, const char *name) {
    if (!ctx) return 0;

    for (UnboxableVar *u = ctx->unboxable_vars; u; u = u->next) {
        if (strcmp(u->name, name) == 0) {
            return u->is_loop_counter;
        }
    }
    return 0;
}

int type_check_is_accumulator(TypeCheckContext *ctx, const char *name) {
    if (!ctx) return 0;

    for (UnboxableVar *u = ctx->unboxable_vars; u; u = u->next) {
        if (strcmp(u->name, name) == 0) {
            return u->is_accumulator;
        }
    }
    return 0;
}

int type_check_is_typed_var(TypeCheckContext *ctx, const char *name) {
    if (!ctx) return 0;

    for (UnboxableVar *u = ctx->unboxable_vars; u; u = u->next) {
        if (strcmp(u->name, name) == 0) {
            return u->is_typed_var;
        }
    }
    return 0;
}

CheckedTypeKind type_check_can_unbox_annotation(Type *type_annotation) {
    if (!type_annotation) return CHECKED_UNKNOWN;

    switch (type_annotation->kind) {
        case TYPE_I8: return CHECKED_I8;
        case TYPE_I16: return CHECKED_I16;
        case TYPE_I32: return CHECKED_I32;
        case TYPE_I64: return CHECKED_I64;
        case TYPE_U8: return CHECKED_U8;
        case TYPE_U16: return CHECKED_U16;
        case TYPE_U32: return CHECKED_U32;
        case TYPE_U64: return CHECKED_U64;
        case TYPE_F32: return CHECKED_F32;
        case TYPE_F64: return CHECKED_F64;
        case TYPE_BOOL: return CHECKED_BOOL;
        default:
            // Non-primitive types cannot be unboxed
            return CHECKED_UNKNOWN;
    }
}

// ========== LOOP ANALYSIS ==========

// Check if an expression is a simple increment pattern: i = i + 1, i++, etc.
int is_simple_increment(Expr *expr, const char *var_name) {
    if (!expr) return 0;

    if (expr->type == EXPR_ASSIGN && strcmp(expr->as.assign.name, var_name) == 0) {
        Expr *val = expr->as.assign.value;
        if (val->type == EXPR_BINARY) {
            if (val->as.binary.left->type == EXPR_IDENT &&
                strcmp(val->as.binary.left->as.ident.name, var_name) == 0) {
                if (val->as.binary.right->type == EXPR_NUMBER &&
                    !val->as.binary.right->as.number.is_float) {
                    BinaryOp op = val->as.binary.op;
                    return op == OP_ADD || op == OP_SUB;
                }
            }
        }
    }

    if (expr->type == EXPR_PREFIX_INC || expr->type == EXPR_PREFIX_DEC) {
        if (expr->as.prefix_inc.operand->type == EXPR_IDENT &&
            strcmp(expr->as.prefix_inc.operand->as.ident.name, var_name) == 0) {
            return 1;
        }
    }
    if (expr->type == EXPR_POSTFIX_INC || expr->type == EXPR_POSTFIX_DEC) {
        if (expr->as.postfix_inc.operand->type == EXPR_IDENT &&
            strcmp(expr->as.postfix_inc.operand->as.ident.name, var_name) == 0) {
            return 1;
        }
    }

    return 0;
}

// Helper: check if a statement (or any nested statement/expression) might mutate `var_name`.
static int expr_mutates_var(Expr *expr, const char *var_name);
static int stmt_mutates_var(Stmt *stmt, const char *var_name) {
    if (!stmt || !var_name) return 0;
    switch (stmt->type) {
        case STMT_EXPR:
            return expr_mutates_var(stmt->as.expr, var_name);
        case STMT_LET:
            return expr_mutates_var(stmt->as.let.value, var_name);
        case STMT_CONST:
            return expr_mutates_var(stmt->as.const_stmt.value, var_name);
        case STMT_RETURN:
            return expr_mutates_var(stmt->as.return_stmt.value, var_name);
        case STMT_THROW:
            return expr_mutates_var(stmt->as.throw_stmt.value, var_name);
        case STMT_DEFER:
            return expr_mutates_var(stmt->as.defer_stmt.call, var_name);
        case STMT_BLOCK:
            for (int i = 0; i < stmt->as.block.count; i++) {
                if (stmt_mutates_var(stmt->as.block.statements[i], var_name)) return 1;
            }
            return 0;
        case STMT_IF:
            return expr_mutates_var(stmt->as.if_stmt.condition, var_name) ||
                   stmt_mutates_var(stmt->as.if_stmt.then_branch, var_name) ||
                   stmt_mutates_var(stmt->as.if_stmt.else_branch, var_name);
        case STMT_WHILE:
            return expr_mutates_var(stmt->as.while_stmt.condition, var_name) ||
                   stmt_mutates_var(stmt->as.while_stmt.body, var_name);
        case STMT_FOR:
            return stmt_mutates_var(stmt->as.for_loop.initializer, var_name) ||
                   expr_mutates_var(stmt->as.for_loop.condition, var_name) ||
                   expr_mutates_var(stmt->as.for_loop.increment, var_name) ||
                   stmt_mutates_var(stmt->as.for_loop.body, var_name);
        case STMT_FOR_IN:
            return expr_mutates_var(stmt->as.for_in.iterable, var_name) ||
                   stmt_mutates_var(stmt->as.for_in.body, var_name);
        case STMT_TRY:
            return stmt_mutates_var(stmt->as.try_stmt.try_block, var_name) ||
                   stmt_mutates_var(stmt->as.try_stmt.catch_block, var_name) ||
                   stmt_mutates_var(stmt->as.try_stmt.finally_block, var_name);
        case STMT_SWITCH:
            if (expr_mutates_var(stmt->as.switch_stmt.expr, var_name)) return 1;
            for (int i = 0; i < stmt->as.switch_stmt.num_cases; i++) {
                if (stmt_mutates_var(stmt->as.switch_stmt.case_bodies[i], var_name)) return 1;
            }
            return 0;
        default:
            return 0;
    }
}

static int expr_mutates_var(Expr *expr, const char *var_name) {
    if (!expr || !var_name) return 0;
    switch (expr->type) {
        case EXPR_ASSIGN:
            if (expr->as.assign.name && strcmp(expr->as.assign.name, var_name) == 0) return 1;
            return expr_mutates_var(expr->as.assign.value, var_name);
        case EXPR_PREFIX_INC:
            return (expr->as.prefix_inc.operand &&
                    expr->as.prefix_inc.operand->type == EXPR_IDENT &&
                    strcmp(expr->as.prefix_inc.operand->as.ident.name, var_name) == 0) ||
                   expr_mutates_var(expr->as.prefix_inc.operand, var_name);
        case EXPR_PREFIX_DEC:
            return (expr->as.prefix_dec.operand &&
                    expr->as.prefix_dec.operand->type == EXPR_IDENT &&
                    strcmp(expr->as.prefix_dec.operand->as.ident.name, var_name) == 0) ||
                   expr_mutates_var(expr->as.prefix_dec.operand, var_name);
        case EXPR_POSTFIX_INC:
            return (expr->as.postfix_inc.operand &&
                    expr->as.postfix_inc.operand->type == EXPR_IDENT &&
                    strcmp(expr->as.postfix_inc.operand->as.ident.name, var_name) == 0) ||
                   expr_mutates_var(expr->as.postfix_inc.operand, var_name);
        case EXPR_POSTFIX_DEC:
            return (expr->as.postfix_dec.operand &&
                    expr->as.postfix_dec.operand->type == EXPR_IDENT &&
                    strcmp(expr->as.postfix_dec.operand->as.ident.name, var_name) == 0) ||
                   expr_mutates_var(expr->as.postfix_dec.operand, var_name);
        case EXPR_BINARY:
            return expr_mutates_var(expr->as.binary.left, var_name) ||
                   expr_mutates_var(expr->as.binary.right, var_name);
        case EXPR_UNARY:
            return expr_mutates_var(expr->as.unary.operand, var_name);
        case EXPR_CALL:
            // Any function call might mutate a captured/global bound variable
            if (expr->as.call.func && expr_mutates_var(expr->as.call.func, var_name)) return 1;
            for (int i = 0; i < expr->as.call.num_args; i++) {
                // Passing the bound as an argument (e.g. ref param) or calling closures
                if (expr->as.call.args[i] && expr->as.call.args[i]->type == EXPR_IDENT &&
                    strcmp(expr->as.call.args[i]->as.ident.name, var_name) == 0) {
                    return 1;
                }
                if (expr_mutates_var(expr->as.call.args[i], var_name)) return 1;
            }
            return 0;
        case EXPR_TERNARY:
            return expr_mutates_var(expr->as.ternary.condition, var_name) ||
                   expr_mutates_var(expr->as.ternary.true_expr, var_name) ||
                   expr_mutates_var(expr->as.ternary.false_expr, var_name);
        case EXPR_INDEX:
            return expr_mutates_var(expr->as.index.object, var_name) ||
                   expr_mutates_var(expr->as.index.index, var_name);
        case EXPR_INDEX_ASSIGN:
            return expr_mutates_var(expr->as.index_assign.object, var_name) ||
                   expr_mutates_var(expr->as.index_assign.index, var_name) ||
                   expr_mutates_var(expr->as.index_assign.value, var_name);
        case EXPR_SET_PROPERTY:
            return expr_mutates_var(expr->as.set_property.object, var_name) ||
                   expr_mutates_var(expr->as.set_property.value, var_name);
        default:
            return 0;
    }
}

// Check if a condition is a simple comparison on the variable with a safe, hoistable integer bound.
int is_simple_comparison(Expr *expr, const char *var_name) {
    if (!expr || expr->type != EXPR_BINARY) return 0;

    BinaryOp op = expr->as.binary.op;
    if (op != OP_LESS && op != OP_LESS_EQUAL &&
        op != OP_GREATER && op != OP_GREATER_EQUAL &&
        op != OP_EQUAL && op != OP_NOT_EQUAL) {
        return 0;
    }

    Expr *left = expr->as.binary.left;
    Expr *right = expr->as.binary.right;

    int left_is_var = (left->type == EXPR_IDENT && strcmp(left->as.ident.name, var_name) == 0);
    int right_is_var = (right->type == EXPR_IDENT && strcmp(right->as.ident.name, var_name) == 0);

    Expr *bound = NULL;
    if (left_is_var) bound = right;
    else if (right_is_var) bound = left;
    else return 0;

    // Integer literals (non-float, non-u64) are always safe to hoist.
    if (bound->type == EXPR_NUMBER) {
        return !bound->as.number.is_float && !bound->as.number.is_u64;
    }
    // Plain identifiers are checked further in type_check_analyze_for_loop
    // (must be integer-typed and not mutated in the loop body).
    // EXPR_GET_PROPERTY (e.g. arr.length) is intentionally NOT hoisted because
    // mutations/calls in the loop body can change the property value.
    if (bound->type == EXPR_IDENT) {
        return 1;
    }

    return 0;
}

int type_check_analyze_for_loop(TypeCheckContext *ctx, Stmt *stmt) {
    if (!ctx || !stmt || stmt->type != STMT_FOR) return 0;

    Stmt *init = stmt->as.for_loop.initializer;
    Expr *cond = stmt->as.for_loop.condition;
    Expr *inc = stmt->as.for_loop.increment;
    Stmt *body = stmt->as.for_loop.body;

    if (!init || init->type != STMT_LET) return 0;

    const char *var_name = init->as.let.name;
    Expr *init_value = init->as.let.value;

    // Respect function-level force_boxed decision
    for (UnboxableVar *u = ctx->unboxable_vars; u; u = u->next) {
        if (strcmp(u->name, var_name) == 0 && u->force_boxed) {
            return 0;
        }
    }

    // Check initializer is an integer literal
    if (!init_value || init_value->type != EXPR_NUMBER || init_value->as.number.is_float || init_value->as.number.is_u64) {
        return 0;
    }

    // Check condition is a simple comparison
    if (!is_simple_comparison(cond, var_name)) {
        return 0;
    }

    // If the bound is an identifier, verify it is integer-typed (not a float
    // that would be truncated by hml_to_i64) and is not mutated in the loop body.
    Expr *left = cond->as.binary.left;
    Expr *right = cond->as.binary.right;
    Expr *bound = (left->type == EXPR_IDENT && strcmp(left->as.ident.name, var_name) == 0) ? right : left;
    if (bound->type == EXPR_IDENT) {
        if (stmt_mutates_var(body, bound->as.ident.name) ||
            expr_mutates_var(inc, bound->as.ident.name)) {
            return 0;
        }
        CheckedType *bt = type_check_infer_expr(ctx, bound);
        if (!bt || !(bt->kind == CHECKED_I8 || bt->kind == CHECKED_I16 ||
                     bt->kind == CHECKED_I32 || bt->kind == CHECKED_I64 ||
                     bt->kind == CHECKED_U8 || bt->kind == CHECKED_U16 ||
                     bt->kind == CHECKED_U32)) {
            return 0;
        }
    }

    // Check increment is a simple increment
    if (!is_simple_increment(inc, var_name)) {
        return 0;
    }

    // Check if variable escapes in the loop body
    if (variable_escapes_in_stmt_internal(body, var_name)) {
        return 0;
    }

    // All checks passed - this loop counter can be unboxed!
    CheckedTypeKind native_type = CHECKED_I32;
    if (init_value->as.number.int_value > 2147483647LL ||
        init_value->as.number.int_value < -2147483648LL) {
        native_type = CHECKED_I64;
    }

    mark_declaration_unboxable(ctx, var_name, native_type, 1, 0);
    return 1;
}

// Helper: Check if a statement modifies a variable as an accumulator
static int is_accumulator_update(Stmt *stmt, const char *var_name) {
    if (!stmt || stmt->type != STMT_EXPR) return 0;
    Expr *expr = stmt->as.expr;
    if (!expr || expr->type != EXPR_ASSIGN) return 0;

    if (strcmp(expr->as.assign.name, var_name) != 0) return 0;

    Expr *val = expr->as.assign.value;
    if (!val || val->type != EXPR_BINARY) return 0;

    if (val->as.binary.left->type != EXPR_IDENT) return 0;
    if (strcmp(val->as.binary.left->as.ident.name, var_name) != 0) return 0;

    BinaryOp op = val->as.binary.op;
    return op == OP_ADD || op == OP_SUB || op == OP_MUL ||
           op == OP_BIT_OR || op == OP_BIT_XOR || op == OP_BIT_AND;
}

static int find_accumulator_in_block(Stmt *body, const char *var_name) {
    if (!body) return 0;

    if (body->type == STMT_BLOCK) {
        for (int i = 0; i < body->as.block.count; i++) {
            if (is_accumulator_update(body->as.block.statements[i], var_name)) {
                return 1;
            }
        }
    } else if (is_accumulator_update(body, var_name)) {
        return 1;
    }
    return 0;
}

void type_check_analyze_while_loop(TypeCheckContext *ctx, Stmt *stmt) {
    if (!ctx || !stmt || stmt->type != STMT_WHILE) return;

    Stmt *body = stmt->as.while_stmt.body;
    if (!body) return;

    // Look for accumulator patterns in the type environment
    for (TypeCheckBinding *b = ctx->current_env->bindings; b; b = b->next) {
        // Skip function parameters - they are always HmlValue and cannot be unboxed
        if (b->is_param) continue;

        CheckedTypeKind kind = b->type ? b->type->kind : CHECKED_UNKNOWN;
        if ((kind == CHECKED_I32 || kind == CHECKED_I64) &&
            find_accumulator_in_block(body, b->name)) {
            if (!variable_escapes_in_stmt_internal(body, b->name)) {
                type_check_mark_unboxable(ctx, b->name, kind, 0, 1, 0);
            }
        }
    }
}

// ========== TYPED VARIABLE UNBOXING ==========

// Helper: Infer the native type of an expression for unboxing
// Returns CHECKED_UNKNOWN if the type cannot be determined or is not unboxable
CheckedTypeKind infer_expr_native_type(TypeCheckContext *ctx, Expr *expr) {
    if (!expr) return CHECKED_UNKNOWN;

    switch (expr->type) {
        case EXPR_NUMBER:
            if (expr->as.number.is_float) {
                return CHECKED_F64;
            }
            if (expr->as.number.is_u64) {
                return CHECKED_U64;
            }
            // Determine integer type based on value range
            if (expr->as.number.int_value >= -128 && expr->as.number.int_value <= 127) {
                return CHECKED_I32;  // Promote small integers to i32 for performance
            }
            if (expr->as.number.int_value >= -2147483648LL && expr->as.number.int_value <= 2147483647LL) {
                return CHECKED_I32;
            }
            return CHECKED_I64;

        case EXPR_BOOL:
            return CHECKED_BOOL;

        case EXPR_RUNE:
            // Runes must stay boxed: unboxing to a native i32 loses the rune
            // type tag, so `let ch = 'A'; print(ch)` printed 65 instead of
            // 'A' and typeof(ch) reported i32.
            return CHECKED_UNKNOWN;

        case EXPR_IDENT: {
            // Check if this variable is already marked as unboxable
            if (ctx) {
                CheckedTypeKind kind = type_check_get_unboxable(ctx, expr->as.ident.name);
                if (kind != CHECKED_UNKNOWN) {
                    return kind;
                }
                // Also check the type environment for typed variables
                CheckedType *var_type = type_check_lookup(ctx, expr->as.ident.name);
                if (var_type) {
                    switch (var_type->kind) {
                        case CHECKED_I8: return CHECKED_I8;
                        case CHECKED_I16: return CHECKED_I16;
                        case CHECKED_I32: return CHECKED_I32;
                        case CHECKED_I64: return CHECKED_I64;
                        case CHECKED_U8: return CHECKED_U8;
                        case CHECKED_U16: return CHECKED_U16;
                        case CHECKED_U32: return CHECKED_U32;
                        case CHECKED_U64: return CHECKED_U64;
                        case CHECKED_F32: return CHECKED_F32;
                        case CHECKED_F64: return CHECKED_F64;
                        case CHECKED_BOOL: return CHECKED_BOOL;
                        default: break;
                    }
                }
            }
            return CHECKED_UNKNOWN;
        }

        case EXPR_BINARY: {
            CheckedTypeKind left = infer_expr_native_type(ctx, expr->as.binary.left);
            CheckedTypeKind right = infer_expr_native_type(ctx, expr->as.binary.right);

            if (expr->as.binary.op == OP_DIV) {
                return div_native_type(left, right);
            }

            if (left == CHECKED_UNKNOWN || right == CHECKED_UNKNOWN) {
                return CHECKED_UNKNOWN;
            }

            // Comparison operators return bool
            if (expr->as.binary.op >= OP_EQUAL && expr->as.binary.op <= OP_GREATER_EQUAL) {
                return CHECKED_BOOL;
            }

            // Logical operators return bool
            if (expr->as.binary.op == OP_AND || expr->as.binary.op == OP_OR) {
                return CHECKED_BOOL;
            }

            // Use shared type promotion rules (matches interpreter exactly)
            return checked_promote(left, right);
        }

        case EXPR_UNARY:
            if (expr->as.unary.op == UNARY_NOT) {
                return CHECKED_BOOL;
            }
            // Negation and bit-not preserve type
            return infer_expr_native_type(ctx, expr->as.unary.operand);

        case EXPR_PREFIX_INC:
        case EXPR_PREFIX_DEC:
            return infer_expr_native_type(ctx, expr->as.prefix_inc.operand);

        case EXPR_POSTFIX_INC:
        case EXPR_POSTFIX_DEC:
            return infer_expr_native_type(ctx, expr->as.postfix_inc.operand);

        case EXPR_TERNARY: {
            // Both branches must have the SAME type. A ternary does not
            // promote: `c ? true : 5` yields a bool or an i32 depending on
            // the branch taken at runtime, so collapsing mixed branch types
            // to one native type broke dynamic typing (`typeof` reported
            // i32 for a bool result, and `true` printed as 1).
            CheckedTypeKind true_type = infer_expr_native_type(ctx, expr->as.ternary.true_expr);
            CheckedTypeKind false_type = infer_expr_native_type(ctx, expr->as.ternary.false_expr);
            if (true_type == CHECKED_UNKNOWN || false_type == CHECKED_UNKNOWN) {
                return CHECKED_UNKNOWN;
            }
            if (true_type == false_type) {
                return true_type;
            }
            return CHECKED_UNKNOWN;
        }

        default:
            return CHECKED_UNKNOWN;
    }
}

// Helper: Check if expression is unboxable (primitive literal, arithmetic, etc.)
int is_unboxable_expr(Expr *expr) {
    if (!expr) return 0;

    switch (expr->type) {
        case EXPR_NUMBER:
        case EXPR_BOOL:
        case EXPR_IDENT:
        case EXPR_RUNE:
            return 1;

        case EXPR_BINARY:
            return is_unboxable_expr(expr->as.binary.left) &&
                   is_unboxable_expr(expr->as.binary.right);

        case EXPR_UNARY:
            return is_unboxable_expr(expr->as.unary.operand);

        case EXPR_PREFIX_INC:
        case EXPR_PREFIX_DEC:
            return is_unboxable_expr(expr->as.prefix_inc.operand);

        case EXPR_POSTFIX_INC:
        case EXPR_POSTFIX_DEC:
            return is_unboxable_expr(expr->as.postfix_inc.operand);

        case EXPR_TERNARY:
            return is_unboxable_expr(expr->as.ternary.true_expr) &&
                   is_unboxable_expr(expr->as.ternary.false_expr);

        default:
            return 0;
    }
}

// Helper: Check for incompatible assignments
int has_incompatible_assignment_expr(Expr *expr, const char *var_name) {
    if (!expr) return 0;

    switch (expr->type) {
        case EXPR_ASSIGN:
            if (strcmp(expr->as.assign.name, var_name) == 0) {
                if (!is_unboxable_expr(expr->as.assign.value)) {
                    return 1;
                }
            }
            return has_incompatible_assignment_expr(expr->as.assign.value, var_name);

        case EXPR_BINARY:
            return has_incompatible_assignment_expr(expr->as.binary.left, var_name) ||
                   has_incompatible_assignment_expr(expr->as.binary.right, var_name);

        case EXPR_UNARY:
            return has_incompatible_assignment_expr(expr->as.unary.operand, var_name);

        case EXPR_CALL:
            if (has_incompatible_assignment_expr(expr->as.call.func, var_name)) return 1;
            for (int i = 0; i < expr->as.call.num_args; i++) {
                if (has_incompatible_assignment_expr(expr->as.call.args[i], var_name)) return 1;
            }
            return 0;

        case EXPR_TERNARY:
            return has_incompatible_assignment_expr(expr->as.ternary.condition, var_name) ||
                   has_incompatible_assignment_expr(expr->as.ternary.true_expr, var_name) ||
                   has_incompatible_assignment_expr(expr->as.ternary.false_expr, var_name);

        default:
            return 0;
    }
}

int has_incompatible_assignment_stmt(Stmt *stmt, const char *var_name) {
    if (!stmt) return 0;

    switch (stmt->type) {
        case STMT_EXPR:
            return has_incompatible_assignment_expr(stmt->as.expr, var_name);

        case STMT_LET:
        case STMT_CONST:
            if (stmt->as.let.value) {
                return has_incompatible_assignment_expr(stmt->as.let.value, var_name);
            }
            return 0;

        case STMT_RETURN:
            if (stmt->as.return_stmt.value) {
                return has_incompatible_assignment_expr(stmt->as.return_stmt.value, var_name);
            }
            return 0;

        case STMT_BLOCK:
            for (int i = 0; i < stmt->as.block.count; i++) {
                if (has_incompatible_assignment_stmt(stmt->as.block.statements[i], var_name)) {
                    return 1;
                }
            }
            return 0;

        case STMT_IF:
            return has_incompatible_assignment_expr(stmt->as.if_stmt.condition, var_name) ||
                   has_incompatible_assignment_stmt(stmt->as.if_stmt.then_branch, var_name) ||
                   (stmt->as.if_stmt.else_branch && has_incompatible_assignment_stmt(stmt->as.if_stmt.else_branch, var_name));

        case STMT_WHILE:
            return has_incompatible_assignment_expr(stmt->as.while_stmt.condition, var_name) ||
                   has_incompatible_assignment_stmt(stmt->as.while_stmt.body, var_name);

        case STMT_LOOP:
            return has_incompatible_assignment_stmt(stmt->as.loop_stmt.body, var_name);

        case STMT_FOR:
            return (stmt->as.for_loop.initializer && has_incompatible_assignment_stmt(stmt->as.for_loop.initializer, var_name)) ||
                   (stmt->as.for_loop.condition && has_incompatible_assignment_expr(stmt->as.for_loop.condition, var_name)) ||
                   (stmt->as.for_loop.increment && has_incompatible_assignment_expr(stmt->as.for_loop.increment, var_name)) ||
                   has_incompatible_assignment_stmt(stmt->as.for_loop.body, var_name);

        default:
            return 0;
    }
}

void type_check_analyze_typed_let(TypeCheckContext *ctx, Stmt *stmt,
                                  Stmt *containing_block, int stmt_index) {
    if (!ctx || !stmt || stmt->type != STMT_LET) return;
    if (!stmt->as.let.type_annotation) return;

    const char *var_name = stmt->as.let.name;

    CheckedTypeKind native_type = type_check_can_unbox_annotation(stmt->as.let.type_annotation);
    if (native_type == CHECKED_UNKNOWN) return;

    // Check if the initializer is unboxable
    if (stmt->as.let.value && !is_unboxable_expr(stmt->as.let.value)) {
        return;
    }

    // Check if variable escapes in subsequent statements
    if (containing_block && containing_block->type == STMT_BLOCK) {
        for (int i = stmt_index + 1; i < containing_block->as.block.count; i++) {
            if (variable_escapes_in_stmt_internal(containing_block->as.block.statements[i], var_name)) {
                return;
            }
            // Note: For typed variables, we skip the incompatible assignment check.
            // The type annotation guarantees the type — any assigned value will be
            // converted via hml_to_i32()/hml_to_i64()/etc. in the codegen.
        }
    }

    // Variable can be unboxed!
    mark_declaration_unboxable(ctx, var_name, native_type, 0, 1);
}

// Type-aware inference helper for checking reassignments to a candidate
// untyped local variable before it has been marked unboxable.
static CheckedTypeKind infer_expr_native_type_assuming(TypeCheckContext *ctx, Expr *expr,
                                                       const char *var_name,
                                                       CheckedTypeKind assumed_type) {
    if (!expr) return CHECKED_UNKNOWN;
    switch (expr->type) {
        case EXPR_IDENT:
            if (strcmp(expr->as.ident.name, var_name) == 0) {
                return assumed_type;
            }
            return infer_expr_native_type(ctx, expr);
        case EXPR_BINARY: {
            CheckedTypeKind left = infer_expr_native_type_assuming(ctx, expr->as.binary.left, var_name, assumed_type);
            CheckedTypeKind right = infer_expr_native_type_assuming(ctx, expr->as.binary.right, var_name, assumed_type);
            if (expr->as.binary.op == OP_DIV) {
                return div_native_type(left, right);
            }
            if (left == CHECKED_UNKNOWN || right == CHECKED_UNKNOWN) {
                return CHECKED_UNKNOWN;
            }
            if (expr->as.binary.op >= OP_EQUAL && expr->as.binary.op <= OP_GREATER_EQUAL) {
                return CHECKED_BOOL;
            }
            if (expr->as.binary.op == OP_AND || expr->as.binary.op == OP_OR) {
                return CHECKED_BOOL;
            }
            return checked_promote(left, right);
        }
        case EXPR_UNARY:
            if (expr->as.unary.op == UNARY_NOT) return CHECKED_BOOL;
            return infer_expr_native_type_assuming(ctx, expr->as.unary.operand, var_name, assumed_type);
        case EXPR_TERNARY: {
            CheckedTypeKind t = infer_expr_native_type_assuming(ctx, expr->as.ternary.true_expr, var_name, assumed_type);
            CheckedTypeKind f = infer_expr_native_type_assuming(ctx, expr->as.ternary.false_expr, var_name, assumed_type);
            return (t != CHECKED_UNKNOWN && t == f) ? t : CHECKED_UNKNOWN;
        }
        default:
            return infer_expr_native_type(ctx, expr);
    }
}

static int has_incompatible_inferred_assignment_expr(TypeCheckContext *ctx, Expr *expr,
                                                     const char *var_name,
                                                     CheckedTypeKind expected_type) {
    if (!expr) return 0;

    switch (expr->type) {
        case EXPR_ASSIGN:
            if (strcmp(expr->as.assign.name, var_name) == 0) {
                if (!is_unboxable_expr(expr->as.assign.value)) {
                    return 1;
                }
                CheckedTypeKind rhs_type = infer_expr_native_type_assuming(
                    ctx, expr->as.assign.value, var_name, expected_type);
                if (rhs_type != expected_type) {
                    return 1;
                }
            }
            return has_incompatible_inferred_assignment_expr(ctx, expr->as.assign.value, var_name, expected_type);

        case EXPR_PREFIX_INC:
        case EXPR_PREFIX_DEC:
            if (expected_type == CHECKED_BOOL &&
                expr->as.prefix_inc.operand &&
                expr->as.prefix_inc.operand->type == EXPR_IDENT &&
                strcmp(expr->as.prefix_inc.operand->as.ident.name, var_name) == 0) {
                return 1;
            }
            return has_incompatible_inferred_assignment_expr(ctx, expr->as.prefix_inc.operand, var_name, expected_type);

        case EXPR_POSTFIX_INC:
        case EXPR_POSTFIX_DEC:
            if (expected_type == CHECKED_BOOL &&
                expr->as.postfix_inc.operand &&
                expr->as.postfix_inc.operand->type == EXPR_IDENT &&
                strcmp(expr->as.postfix_inc.operand->as.ident.name, var_name) == 0) {
                return 1;
            }
            return has_incompatible_inferred_assignment_expr(ctx, expr->as.postfix_inc.operand, var_name, expected_type);

        case EXPR_BINARY:
            return has_incompatible_inferred_assignment_expr(ctx, expr->as.binary.left, var_name, expected_type) ||
                   has_incompatible_inferred_assignment_expr(ctx, expr->as.binary.right, var_name, expected_type);

        case EXPR_UNARY:
            return has_incompatible_inferred_assignment_expr(ctx, expr->as.unary.operand, var_name, expected_type);

        case EXPR_CALL:
            if (has_incompatible_inferred_assignment_expr(ctx, expr->as.call.func, var_name, expected_type)) return 1;
            for (int i = 0; i < expr->as.call.num_args; i++) {
                if (has_incompatible_inferred_assignment_expr(ctx, expr->as.call.args[i], var_name, expected_type)) return 1;
            }
            return 0;

        case EXPR_TERNARY:
            return has_incompatible_inferred_assignment_expr(ctx, expr->as.ternary.condition, var_name, expected_type) ||
                   has_incompatible_inferred_assignment_expr(ctx, expr->as.ternary.true_expr, var_name, expected_type) ||
                   has_incompatible_inferred_assignment_expr(ctx, expr->as.ternary.false_expr, var_name, expected_type);

        case EXPR_INDEX:
            return has_incompatible_inferred_assignment_expr(ctx, expr->as.index.object, var_name, expected_type) ||
                   has_incompatible_inferred_assignment_expr(ctx, expr->as.index.index, var_name, expected_type);

        case EXPR_INDEX_ASSIGN:
            return has_incompatible_inferred_assignment_expr(ctx, expr->as.index_assign.object, var_name, expected_type) ||
                   has_incompatible_inferred_assignment_expr(ctx, expr->as.index_assign.index, var_name, expected_type) ||
                   has_incompatible_inferred_assignment_expr(ctx, expr->as.index_assign.value, var_name, expected_type);

        case EXPR_SET_PROPERTY:
            return has_incompatible_inferred_assignment_expr(ctx, expr->as.set_property.object, var_name, expected_type) ||
                   has_incompatible_inferred_assignment_expr(ctx, expr->as.set_property.value, var_name, expected_type);

        case EXPR_GET_PROPERTY:
            return has_incompatible_inferred_assignment_expr(ctx, expr->as.get_property.object, var_name, expected_type);

        default:
            return 0;
    }
}

static int has_incompatible_inferred_assignment_stmt(TypeCheckContext *ctx, Stmt *stmt,
                                                     const char *var_name,
                                                     CheckedTypeKind expected_type) {
    if (!stmt) return 0;

    switch (stmt->type) {
        case STMT_EXPR:
            return has_incompatible_inferred_assignment_expr(ctx, stmt->as.expr, var_name, expected_type);

        case STMT_LET:
            return stmt->as.let.value ? has_incompatible_inferred_assignment_expr(ctx, stmt->as.let.value, var_name, expected_type) : 0;

        case STMT_CONST:
            return stmt->as.const_stmt.value ? has_incompatible_inferred_assignment_expr(ctx, stmt->as.const_stmt.value, var_name, expected_type) : 0;

        case STMT_RETURN:
            return stmt->as.return_stmt.value ? has_incompatible_inferred_assignment_expr(ctx, stmt->as.return_stmt.value, var_name, expected_type) : 0;

        case STMT_THROW:
            return stmt->as.throw_stmt.value ? has_incompatible_inferred_assignment_expr(ctx, stmt->as.throw_stmt.value, var_name, expected_type) : 0;

        case STMT_DEFER:
            return has_incompatible_inferred_assignment_expr(ctx, stmt->as.defer_stmt.call, var_name, expected_type);

        case STMT_BLOCK:
            for (int i = 0; i < stmt->as.block.count; i++) {
                if (has_incompatible_inferred_assignment_stmt(ctx, stmt->as.block.statements[i], var_name, expected_type)) {
                    return 1;
                }
            }
            return 0;

        case STMT_IF:
            return has_incompatible_inferred_assignment_expr(ctx, stmt->as.if_stmt.condition, var_name, expected_type) ||
                   has_incompatible_inferred_assignment_stmt(ctx, stmt->as.if_stmt.then_branch, var_name, expected_type) ||
                   (stmt->as.if_stmt.else_branch &&
                    has_incompatible_inferred_assignment_stmt(ctx, stmt->as.if_stmt.else_branch, var_name, expected_type));

        case STMT_WHILE:
            return has_incompatible_inferred_assignment_expr(ctx, stmt->as.while_stmt.condition, var_name, expected_type) ||
                   has_incompatible_inferred_assignment_stmt(ctx, stmt->as.while_stmt.body, var_name, expected_type);

        case STMT_LOOP:
            return has_incompatible_inferred_assignment_stmt(ctx, stmt->as.loop_stmt.body, var_name, expected_type);

        case STMT_FOR:
            return (stmt->as.for_loop.initializer && has_incompatible_inferred_assignment_stmt(ctx, stmt->as.for_loop.initializer, var_name, expected_type)) ||
                   (stmt->as.for_loop.condition && has_incompatible_inferred_assignment_expr(ctx, stmt->as.for_loop.condition, var_name, expected_type)) ||
                   (stmt->as.for_loop.increment && has_incompatible_inferred_assignment_expr(ctx, stmt->as.for_loop.increment, var_name, expected_type)) ||
                   has_incompatible_inferred_assignment_stmt(ctx, stmt->as.for_loop.body, var_name, expected_type);

        case STMT_FOR_IN:
            return has_incompatible_inferred_assignment_expr(ctx, stmt->as.for_in.iterable, var_name, expected_type) ||
                   has_incompatible_inferred_assignment_stmt(ctx, stmt->as.for_in.body, var_name, expected_type);

        case STMT_TRY:
            return has_incompatible_inferred_assignment_stmt(ctx, stmt->as.try_stmt.try_block, var_name, expected_type) ||
                   (stmt->as.try_stmt.catch_block &&
                    has_incompatible_inferred_assignment_stmt(ctx, stmt->as.try_stmt.catch_block, var_name, expected_type)) ||
                   (stmt->as.try_stmt.finally_block &&
                    has_incompatible_inferred_assignment_stmt(ctx, stmt->as.try_stmt.finally_block, var_name, expected_type));

        case STMT_SWITCH:
            if (has_incompatible_inferred_assignment_expr(ctx, stmt->as.switch_stmt.expr, var_name, expected_type)) {
                return 1;
            }
            for (int i = 0; i < stmt->as.switch_stmt.num_cases; i++) {
                if (stmt->as.switch_stmt.case_values[i] &&
                    has_incompatible_inferred_assignment_expr(ctx, stmt->as.switch_stmt.case_values[i], var_name, expected_type)) {
                    return 1;
                }
                if (has_incompatible_inferred_assignment_stmt(ctx, stmt->as.switch_stmt.case_bodies[i], var_name, expected_type)) {
                    return 1;
                }
            }
            return 0;

        default:
            return 0;
    }
}

// Analyze an untyped let statement for inferred type unboxing
// This enables unboxing for patterns like: let x = 42; let sum = a + b;
static void type_check_analyze_inferred_let(TypeCheckContext *ctx, Stmt *stmt,
                                             Stmt *containing_block, int stmt_index) {
    if (!ctx || !stmt || stmt->type != STMT_LET) return;

    // Skip if already has explicit type annotation (handled by type_check_analyze_typed_let)
    if (stmt->as.let.type_annotation) return;

    // Must have an initializer to infer type from
    if (!stmt->as.let.value) return;

    const char *var_name = stmt->as.let.name;

    // Infer the type from the initializer expression
    CheckedTypeKind native_type = infer_expr_native_type(ctx, stmt->as.let.value);
    if (native_type == CHECKED_UNKNOWN) return;

    // Only unbox numeric types (i32, i64, f64) and bool for now
    // Skip i8/i16/u8/u16 etc. unless the expression explicitly produces them
    if (native_type != CHECKED_I32 && native_type != CHECKED_I64 &&
        native_type != CHECKED_F64 && native_type != CHECKED_BOOL) {
        return;
    }

    // Check if the initializer expression is structurally unboxable
    if (!is_unboxable_expr(stmt->as.let.value)) {
        return;
    }

    // Check if variable escapes or has incompatible assignments in subsequent statements
    if (containing_block && containing_block->type == STMT_BLOCK) {
        for (int i = stmt_index + 1; i < containing_block->as.block.count; i++) {
            if (variable_escapes_in_stmt_internal(containing_block->as.block.statements[i], var_name)) {
                return;
            }
            if (has_incompatible_inferred_assignment_stmt(ctx, containing_block->as.block.statements[i], var_name, native_type)) {
                return;
            }
        }
    }

    // Variable can be unboxed with inferred type!
    // Mark as typed_var since it behaves like a typed variable for codegen purposes
    mark_declaration_unboxable(ctx, var_name, native_type, 0, 1);
}

void type_check_analyze_block_for_unboxing(TypeCheckContext *ctx, Stmt *block) {
    if (!ctx || !block) return;

    if (block->type == STMT_BLOCK) {
        for (int i = 0; i < block->as.block.count; i++) {
            Stmt *stmt = block->as.block.statements[i];

            // Analyze typed let statements
            if (stmt->type == STMT_LET && stmt->as.let.type_annotation) {
                type_check_analyze_typed_let(ctx, stmt, block, i);
            }
            // Analyze untyped let statements for inferred type unboxing
            else if (stmt->type == STMT_LET && !stmt->as.let.type_annotation && stmt->as.let.value) {
                type_check_analyze_inferred_let(ctx, stmt, block, i);
            }

            // Analyze for loops for loop counters
            if (stmt->type == STMT_FOR) {
                type_check_analyze_for_loop(ctx, stmt);
            }

            // Analyze while loops for accumulators
            if (stmt->type == STMT_WHILE) {
                type_check_analyze_while_loop(ctx, stmt);
            }

            // Recursively analyze nested blocks
            if (stmt->type == STMT_IF) {
                type_check_analyze_block_for_unboxing(ctx, stmt->as.if_stmt.then_branch);
                if (stmt->as.if_stmt.else_branch) {
                    type_check_analyze_block_for_unboxing(ctx, stmt->as.if_stmt.else_branch);
                }
            } else if (stmt->type == STMT_WHILE) {
                type_check_analyze_block_for_unboxing(ctx, stmt->as.while_stmt.body);
            } else if (stmt->type == STMT_FOR) {
                type_check_analyze_block_for_unboxing(ctx, stmt->as.for_loop.body);
            } else if (stmt->type == STMT_FOR_IN) {
                type_check_analyze_block_for_unboxing(ctx, stmt->as.for_in.body);
            } else if (stmt->type == STMT_BLOCK) {
                type_check_analyze_block_for_unboxing(ctx, stmt);
            } else if (stmt->type == STMT_TRY) {
                type_check_analyze_block_for_unboxing(ctx, stmt->as.try_stmt.try_block);
                if (stmt->as.try_stmt.catch_block) {
                    type_check_analyze_block_for_unboxing(ctx, stmt->as.try_stmt.catch_block);
                }
                if (stmt->as.try_stmt.finally_block) {
                    type_check_analyze_block_for_unboxing(ctx, stmt->as.try_stmt.finally_block);
                }
            }
        }
    } else if (block->type == STMT_LET) {
        // Handle single-statement let (both typed and untyped)
        if (block->as.let.type_annotation) {
            type_check_analyze_typed_let(ctx, block, NULL, 0);
        } else if (block->as.let.value) {
            type_check_analyze_inferred_let(ctx, block, NULL, 0);
        }
    }
}

// Count the declarations of `name` in a function body: let/const, for-loop
// initializers, for-in variables and catch parameters, in every nested
// block. Nested function bodies are separate (analyzed on their own) and
// are not entered.
static int count_declarations(Stmt *stmt, const char *name) {
    if (!stmt) return 0;
    int n = 0;
    switch (stmt->type) {
        case STMT_LET:
            return strcmp(stmt->as.let.name, name) == 0;
        case STMT_CONST:
            return strcmp(stmt->as.const_stmt.name, name) == 0;
        case STMT_BLOCK:
            for (int i = 0; i < stmt->as.block.count; i++) {
                n += count_declarations(stmt->as.block.statements[i], name);
            }
            return n;
        case STMT_IF:
            return count_declarations(stmt->as.if_stmt.then_branch, name) +
                   count_declarations(stmt->as.if_stmt.else_branch, name);
        case STMT_WHILE:
            return count_declarations(stmt->as.while_stmt.body, name);
        case STMT_LOOP:
            return count_declarations(stmt->as.loop_stmt.body, name);
        case STMT_FOR:
            return count_declarations(stmt->as.for_loop.initializer, name) +
                   count_declarations(stmt->as.for_loop.body, name);
        case STMT_FOR_IN:
            if (stmt->as.for_in.key_var && strcmp(stmt->as.for_in.key_var, name) == 0) n++;
            if (stmt->as.for_in.value_var && strcmp(stmt->as.for_in.value_var, name) == 0) n++;
            return n + count_declarations(stmt->as.for_in.body, name);
        case STMT_TRY:
            if (stmt->as.try_stmt.catch_param &&
                strcmp(stmt->as.try_stmt.catch_param, name) == 0) n++;
            return n + count_declarations(stmt->as.try_stmt.try_block, name) +
                   count_declarations(stmt->as.try_stmt.catch_block, name) +
                   count_declarations(stmt->as.try_stmt.finally_block, name);
        case STMT_SWITCH:
            for (int i = 0; i < stmt->as.switch_stmt.num_cases; i++) {
                n += count_declarations(stmt->as.switch_stmt.case_bodies[i], name);
            }
            return n;
        default:
            return 0;
    }
}

// Collect every name declared in a function body (same statements as
// count_declarations), without duplicates.
typedef struct {
    const char **names;
    int count;
    int capacity;
} DeclNames;

static void decl_names_add(DeclNames *d, const char *name) {
    if (!name) return;
    for (int i = 0; i < d->count; i++) {
        if (strcmp(d->names[i], name) == 0) return;
    }
    if (d->count == d->capacity) {
        d->capacity = d->capacity ? d->capacity * 2 : 16;
        d->names = hml_xrealloc(d->names, sizeof(char *) * d->capacity);
    }
    d->names[d->count++] = name;
}

static void collect_declarations(Stmt *stmt, DeclNames *d) {
    if (!stmt) return;
    switch (stmt->type) {
        case STMT_LET:
            decl_names_add(d, stmt->as.let.name);
            break;
        case STMT_CONST:
            decl_names_add(d, stmt->as.const_stmt.name);
            break;
        case STMT_BLOCK:
            for (int i = 0; i < stmt->as.block.count; i++) {
                collect_declarations(stmt->as.block.statements[i], d);
            }
            break;
        case STMT_IF:
            collect_declarations(stmt->as.if_stmt.then_branch, d);
            collect_declarations(stmt->as.if_stmt.else_branch, d);
            break;
        case STMT_WHILE:
            collect_declarations(stmt->as.while_stmt.body, d);
            break;
        case STMT_LOOP:
            collect_declarations(stmt->as.loop_stmt.body, d);
            break;
        case STMT_FOR:
            collect_declarations(stmt->as.for_loop.initializer, d);
            collect_declarations(stmt->as.for_loop.body, d);
            break;
        case STMT_FOR_IN:
            decl_names_add(d, stmt->as.for_in.key_var);
            decl_names_add(d, stmt->as.for_in.value_var);
            collect_declarations(stmt->as.for_in.body, d);
            break;
        case STMT_TRY:
            decl_names_add(d, stmt->as.try_stmt.catch_param);
            collect_declarations(stmt->as.try_stmt.try_block, d);
            collect_declarations(stmt->as.try_stmt.catch_block, d);
            collect_declarations(stmt->as.try_stmt.finally_block, d);
            break;
        case STMT_SWITCH:
            for (int i = 0; i < stmt->as.switch_stmt.num_cases; i++) {
                collect_declarations(stmt->as.switch_stmt.case_bodies[i], d);
            }
            break;
        default:
            break;
    }
}

void type_check_analyze_function_for_unboxing(TypeCheckContext *ctx, Expr *func) {
    if (!ctx || !func || func->type != EXPR_FUNCTION) return;
    Stmt *body = func->as.function.body;

    type_check_clear_all_unboxable(ctx);
    type_check_analyze_block_for_unboxing(ctx, body);

    // The marks are per name, but codegen applies them to every use of the
    // name in the function. When a name is declared more than once (e.g.
    // `let x = 0.5;` and `let x = 1;` in sibling blocks, a nested shadow, or
    // a parameter and a let), one native type is only right if every
    // declaration was unboxed with that type; otherwise the name stays boxed
    // everywhere in the function (#679).
    DeclNames decls = {0};
    for (int i = 0; i < func->as.function.num_params; i++) {
        decl_names_add(&decls, func->as.function.param_names[i]);
    }
    decl_names_add(&decls, func->as.function.rest_param);
    collect_declarations(body, &decls);

    for (int n = 0; n < decls.count; n++) {
        const char *name = decls.names[n];
        int total = count_declarations(body, name);
        for (int i = 0; i < func->as.function.num_params; i++) {
            if (strcmp(func->as.function.param_names[i], name) == 0) total++;
        }
        if (func->as.function.rest_param &&
            strcmp(func->as.function.rest_param, name) == 0) {
            total++;
        }

        UnboxableVar *u = NULL;
        for (UnboxableVar *it = ctx->unboxable_vars; it; it = it->next) {
            if (strcmp(it->name, name) == 0) { u = it; break; }
        }
        if (total <= 1 && !(u && u->decl_conflict)) continue;
        if (u && !u->decl_conflict && u->decl_count >= total) continue;

        if (!u) {
            // Not unboxed now; make sure codegen-time analysis (for loops)
            // cannot unbox it later either.
            type_check_mark_unboxable(ctx, name, CHECKED_UNKNOWN, 0, 0, 0);
            u = ctx->unboxable_vars;
        }
        u->force_boxed = 1;
        u->native_type = CHECKED_UNKNOWN;
        u->is_loop_counter = 0;
        u->is_accumulator = 0;
        u->is_typed_var = 0;
    }
    free(decls.names);
}
