/*
 * Hemlock Interpreter - Binary Operations
 *
 * Handles evaluation of binary expressions: arithmetic, comparison,
 * logical, and bitwise operations with type promotion.
 *
 * Extracted from expressions.c to reduce file size.
 */

#include <stdio.h>

#include "internal.h"
#include "expressions_internal.h"

// Classify an operand for the shared operand-type error hints (op_hints.h,
// included via internal.h)
HmlOperandKind interp_operand_kind(Value v) {
    if (v.type == VAL_STRING) return HML_OPERAND_STRING;
    if (v.type == VAL_RUNE) return HML_OPERAND_RUNE;
    if (is_integer(v)) return HML_OPERAND_INT;
    if (is_float(v)) return HML_OPERAND_FLOAT;
    return HML_OPERAND_OTHER;
}

static const char *interp_binary_op_symbol(BinaryOp op) {
    switch (op) {
        case OP_ADD: return "+";
        case OP_SUB: return "-";
        case OP_MUL: return "*";
        case OP_DIV: return "/";
        case OP_MOD: return "%";
        case OP_EQUAL: return "==";
        case OP_NOT_EQUAL: return "!=";
        case OP_LESS: return "<";
        case OP_LESS_EQUAL: return "<=";
        case OP_GREATER: return ">";
        case OP_GREATER_EQUAL: return ">=";
        case OP_AND: return "&&";
        case OP_OR: return "||";
        case OP_BIT_AND: return "&";
        case OP_BIT_OR: return "|";
        case OP_BIT_XOR: return "^";
        case OP_BIT_LSHIFT: return "<<";
        case OP_BIT_RSHIFT: return ">>";
    }
    return "?";
}

// Forward declaration for recursive expression evaluation
Value eval_expr(Expr *expr, Environment *env, ExecutionContext *ctx);

/*
 * Evaluate a binary expression.
 * Handles:
 * - Short-circuit evaluation for && and ||
 * - Fast paths for i32, i64, f64 operations
 * - String concatenation
 * - Type promotion between numeric types
 * - Comparison and equality operators
 * - Bitwise operations
 */
Value eval_binary_expr(Expr *expr, Environment *env, ExecutionContext *ctx) {
    if (expr->as.binary.op == OP_AND) {
        Value left = eval_expr(expr->as.binary.left, env, ctx);
        if (ctx->exception_state.is_throwing) {
            VALUE_RELEASE(left);
            return val_null();
        }
        if (!value_is_truthy(left)) {
            VALUE_RELEASE(left);  // Release left before returning
            return val_bool(0);
        }

        VALUE_RELEASE(left);  // Release left after checking
        Value right = eval_expr(expr->as.binary.right, env, ctx);
        if (ctx->exception_state.is_throwing) {
            VALUE_RELEASE(right);
            return val_null();
        }
        int result = value_is_truthy(right);
        VALUE_RELEASE(right);  // Release right before returning
        return val_bool(result);
    }

    if (expr->as.binary.op == OP_OR) {
        Value left = eval_expr(expr->as.binary.left, env, ctx);
        if (ctx->exception_state.is_throwing) {
            VALUE_RELEASE(left);
            return val_null();
        }
        if (value_is_truthy(left)) {
            VALUE_RELEASE(left);  // Release left before returning
            return val_bool(1);
        }

        VALUE_RELEASE(left);  // Release left after checking
        Value right = eval_expr(expr->as.binary.right, env, ctx);
        if (ctx->exception_state.is_throwing) {
            VALUE_RELEASE(right);
            return val_null();
        }
        int result = value_is_truthy(right);
        VALUE_RELEASE(right);  // Release right before returning
        return val_bool(result);
    }

    // Evaluate both operands
    Value left = eval_expr(expr->as.binary.left, env, ctx);
    if (ctx->exception_state.is_throwing) return val_null();
    Value right = eval_expr(expr->as.binary.right, env, ctx);
    if (ctx->exception_state.is_throwing) { VALUE_RELEASE(left); return val_null(); }
    return eval_binary_values(expr->as.binary.op, expr->line, left, right, ctx);
}

/*
 * Apply a (non-short-circuit) binary operator to two evaluated operands.
 * Consumes both operand references. `line` is used for error messages.
 * Split out of eval_binary_expr so the operator semantics can be checked
 * without an AST (see verification/cbmc/harnesses/int_binop_interp.c).
 */
Value eval_binary_values(BinaryOp op, int line, Value left, Value right, ExecutionContext *ctx) {
    Value binary_result = val_null();  // Initialize to avoid undefined behavior

    // FAST PATH: i32 operations (most common case in benchmarks)
    // No refcounting needed for primitives, skip type promotion
    if (left.type == VAL_I32 && right.type == VAL_I32) {
        int32_t l = left.as.as_i32;
        int32_t r = right.as.as_i32;
        switch (op) {
            case OP_ADD: {
                int32_t result;
                if (__builtin_add_overflow(l, r, &result) && !ctx->overflow_wrap) {
                    runtime_error_at(ctx, line, "Integer overflow: i32 addition");
                    return val_null();
                }
                return val_i32(result);
            }
            case OP_SUB: {
                int32_t result;
                if (__builtin_sub_overflow(l, r, &result) && !ctx->overflow_wrap) {
                    runtime_error_at(ctx, line, "Integer overflow: i32 subtraction");
                    return val_null();
                }
                return val_i32(result);
            }
            case OP_MUL: {
                int32_t result;
                if (__builtin_mul_overflow(l, r, &result) && !ctx->overflow_wrap) {
                    runtime_error_at(ctx, line, "Integer overflow: i32 multiplication");
                    return val_null();
                }
                return val_i32(result);
            }
            case OP_DIV:
                if (r == 0) { runtime_error_at(ctx, line, "Division by zero"); return val_null(); }
                return val_f64((double)l / (double)r);  // Division always returns float
            case OP_MOD:
                if (r == 0) { runtime_error_at(ctx, line, "Division by zero"); return val_null(); }
                if (r == -1) { return val_i32(0); }  // Avoid INT32_MIN % -1 trap; remainder is 0
                return val_i32(l % r);
            case OP_LESS: return val_bool(l < r);
            case OP_LESS_EQUAL: return val_bool(l <= r);
            case OP_GREATER: return val_bool(l > r);
            case OP_GREATER_EQUAL: return val_bool(l >= r);
            case OP_EQUAL: return val_bool(l == r);
            case OP_NOT_EQUAL: return val_bool(l != r);
            case OP_BIT_AND: return val_i32(l & r);
            case OP_BIT_OR: return val_i32(l | r);
            case OP_BIT_XOR: return val_i32(l ^ r);
            case OP_BIT_LSHIFT:
                if (r < 0) { runtime_error_at(ctx, line, "Shift amount must be non-negative"); return val_null(); }
                return val_i32(r >= 32 ? 0 : (int32_t)((uint32_t)l << r));
            case OP_BIT_RSHIFT:
                if (r < 0) { runtime_error_at(ctx, line, "Shift amount must be non-negative"); return val_null(); }
                return val_i32(r >= 32 ? (l < 0 ? -1 : 0) : l >> r);
            default: break;  // Fall through to generic path
        }
    }

    // FAST PATH: i64 operations
    if (left.type == VAL_I64 && right.type == VAL_I64) {
        int64_t l = left.as.as_i64;
        int64_t r = right.as.as_i64;
        switch (op) {
            case OP_ADD: {
                int64_t result;
                if (__builtin_add_overflow(l, r, &result) && !ctx->overflow_wrap) {
                    runtime_error_at(ctx, line, "Integer overflow: i64 addition");
                    return val_null();
                }
                return val_i64(result);
            }
            case OP_SUB: {
                int64_t result;
                if (__builtin_sub_overflow(l, r, &result) && !ctx->overflow_wrap) {
                    runtime_error_at(ctx, line, "Integer overflow: i64 subtraction");
                    return val_null();
                }
                return val_i64(result);
            }
            case OP_MUL: {
                int64_t result;
                if (__builtin_mul_overflow(l, r, &result) && !ctx->overflow_wrap) {
                    runtime_error_at(ctx, line, "Integer overflow: i64 multiplication");
                    return val_null();
                }
                return val_i64(result);
            }
            case OP_DIV:
                if (r == 0) { runtime_error_at(ctx, line, "Division by zero"); return val_null(); }
                return val_f64((double)l / (double)r);  // Division always returns float
            case OP_MOD:
                if (r == 0) { runtime_error_at(ctx, line, "Division by zero"); return val_null(); }
                if (r == -1) { return val_i64(0); }  // Avoid INT64_MIN % -1 trap; remainder is 0
                return val_i64(l % r);
            case OP_LESS: return val_bool(l < r);
            case OP_LESS_EQUAL: return val_bool(l <= r);
            case OP_GREATER: return val_bool(l > r);
            case OP_GREATER_EQUAL: return val_bool(l >= r);
            case OP_EQUAL: return val_bool(l == r);
            case OP_NOT_EQUAL: return val_bool(l != r);
            case OP_BIT_AND: return val_i64(l & r);
            case OP_BIT_OR: return val_i64(l | r);
            case OP_BIT_XOR: return val_i64(l ^ r);
            case OP_BIT_LSHIFT:
                if (r < 0) { runtime_error_at(ctx, line, "Shift amount must be non-negative"); return val_null(); }
                return val_i64(r >= 64 ? 0 : (int64_t)((uint64_t)l << r));
            case OP_BIT_RSHIFT:
                if (r < 0) { runtime_error_at(ctx, line, "Shift amount must be non-negative"); return val_null(); }
                return val_i64(r >= 64 ? (l < 0 ? -1 : 0) : l >> r);
            default: break;
        }
    }

    // FAST PATH: f64 operations
    if (left.type == VAL_F64 && right.type == VAL_F64) {
        double l = left.as.as_f64;
        double r = right.as.as_f64;
        switch (op) {
            case OP_ADD: return val_f64(l + r);
            case OP_SUB: return val_f64(l - r);
            case OP_MUL: return val_f64(l * r);
            case OP_DIV:
                // IEEE 754: float division by zero returns Infinity or NaN
                return val_f64(l / r);
            case OP_LESS: return val_bool(l < r);
            case OP_LESS_EQUAL: return val_bool(l <= r);
            case OP_GREATER: return val_bool(l > r);
            case OP_GREATER_EQUAL: return val_bool(l >= r);
            case OP_EQUAL: return val_bool(l == r);
            case OP_NOT_EQUAL: return val_bool(l != r);
            default: break;
        }
    }

    // FAST PATH: Mixed i32/i64 - promote to i64
    if ((left.type == VAL_I32 && right.type == VAL_I64) ||
        (left.type == VAL_I64 && right.type == VAL_I32)) {
        int64_t l = (left.type == VAL_I64) ? left.as.as_i64 : (int64_t)left.as.as_i32;
        int64_t r = (right.type == VAL_I64) ? right.as.as_i64 : (int64_t)right.as.as_i32;
        switch (op) {
            case OP_ADD: {
                int64_t result;
                if (__builtin_add_overflow(l, r, &result) && !ctx->overflow_wrap) {
                    runtime_error_at(ctx, line, "Integer overflow: i64 addition");
                    return val_null();
                }
                return val_i64(result);
            }
            case OP_SUB: {
                int64_t result;
                if (__builtin_sub_overflow(l, r, &result) && !ctx->overflow_wrap) {
                    runtime_error_at(ctx, line, "Integer overflow: i64 subtraction");
                    return val_null();
                }
                return val_i64(result);
            }
            case OP_MUL: {
                int64_t result;
                if (__builtin_mul_overflow(l, r, &result) && !ctx->overflow_wrap) {
                    runtime_error_at(ctx, line, "Integer overflow: i64 multiplication");
                    return val_null();
                }
                return val_i64(result);
            }
            case OP_DIV:
                if (r == 0) { runtime_error_at(ctx, line, "Division by zero"); return val_null(); }
                return val_f64((double)l / (double)r);  // Always float division
            case OP_MOD:
                if (r == 0) { runtime_error_at(ctx, line, "Division by zero"); return val_null(); }
                if (r == -1) { return val_i64(0); }  // Avoid INT64_MIN % -1 trap; remainder is 0
                return val_i64(l % r);
            case OP_LESS: return val_bool(l < r);
            case OP_LESS_EQUAL: return val_bool(l <= r);
            case OP_GREATER: return val_bool(l > r);
            case OP_GREATER_EQUAL: return val_bool(l >= r);
            case OP_EQUAL: return val_bool(l == r);
            case OP_NOT_EQUAL: return val_bool(l != r);
            case OP_BIT_AND: return val_i64(l & r);
            case OP_BIT_OR: return val_i64(l | r);
            case OP_BIT_XOR: return val_i64(l ^ r);
            case OP_BIT_LSHIFT:
                if (r < 0) { runtime_error_at(ctx, line, "Shift amount must be non-negative"); return val_null(); }
                return val_i64(r >= 64 ? 0 : (int64_t)((uint64_t)l << r));
            case OP_BIT_RSHIFT:
                if (r < 0) { runtime_error_at(ctx, line, "Shift amount must be non-negative"); return val_null(); }
                return val_i64(r >= 64 ? (l < 0 ? -1 : 0) : l >> r);
            default: break;
        }
    }

    // String concatenation
    if (op == OP_ADD && left.type == VAL_STRING && right.type == VAL_STRING) {
        String *result = string_concat(left.as.as_string, right.as.as_string);
        binary_result = (Value){ .type = VAL_STRING, .as.as_string = result };
        goto binary_cleanup;
    }

    // String + rune concatenation
    if (op == OP_ADD && left.type == VAL_STRING && right.type == VAL_RUNE) {
        // Encode rune to UTF-8
        char rune_bytes[5];  // Max 4 bytes + null terminator
        int rune_len = utf8_encode(right.as.as_rune, rune_bytes);
        rune_bytes[rune_len] = '\0';

        // Create temporary string from rune
        String *rune_str = string_new(rune_bytes);
        String *result = string_concat(left.as.as_string, rune_str);
        string_free(rune_str);  // Free temporary string
        binary_result = (Value){ .type = VAL_STRING, .as.as_string = result };
        goto binary_cleanup;
    }

    // Rune + string concatenation
    if (op == OP_ADD && left.type == VAL_RUNE && right.type == VAL_STRING) {
        // Encode rune to UTF-8
        char rune_bytes[5];
        int rune_len = utf8_encode(left.as.as_rune, rune_bytes);
        rune_bytes[rune_len] = '\0';

        // Create temporary string from rune
        String *rune_str = string_new(rune_bytes);
        String *result = string_concat(rune_str, right.as.as_string);
        string_free(rune_str);  // Free temporary string
        binary_result = (Value){ .type = VAL_STRING, .as.as_string = result };
        goto binary_cleanup;
    }

    // String + number concatenation (auto-convert number to string)
    if (op == OP_ADD && left.type == VAL_STRING && (is_numeric(right) || right.type == VAL_BOOL)) {
        char *right_str = value_to_string(right);
        String *right_string = string_new(right_str);
        free(right_str);
        String *result = string_concat(left.as.as_string, right_string);
        string_free(right_string);
        binary_result = (Value){ .type = VAL_STRING, .as.as_string = result };
        goto binary_cleanup;
    }

    // Number + string concatenation (auto-convert number to string)
    if (op == OP_ADD && (is_numeric(left) || left.type == VAL_BOOL) && right.type == VAL_STRING) {
        char *left_str = value_to_string(left);
        String *left_string = string_new(left_str);
        free(left_str);
        String *result = string_concat(left_string, right.as.as_string);
        string_free(left_string);
        binary_result = (Value){ .type = VAL_STRING, .as.as_string = result };
        goto binary_cleanup;
    }

    // String + object/array concatenation (auto-serialize to JSON)
    if (op == OP_ADD && left.type == VAL_STRING && (right.type == VAL_OBJECT || right.type == VAL_ARRAY)) {
        SerializeVisitedSet visited;
        serialize_visited_init(&visited);
        char *right_json = serialize_value(right, &visited, ctx);
        serialize_visited_free(&visited);
        if (right_json == NULL) {
            // Serialization failed (exception already thrown)
            goto binary_cleanup;
        }
        String *right_string = string_new(right_json);
        free(right_json);
        String *result = string_concat(left.as.as_string, right_string);
        string_free(right_string);
        binary_result = (Value){ .type = VAL_STRING, .as.as_string = result };
        goto binary_cleanup;
    }

    // Object/array + string concatenation (auto-serialize to JSON)
    if (op == OP_ADD && (left.type == VAL_OBJECT || left.type == VAL_ARRAY) && right.type == VAL_STRING) {
        SerializeVisitedSet visited;
        serialize_visited_init(&visited);
        char *left_json = serialize_value(left, &visited, ctx);
        serialize_visited_free(&visited);
        if (left_json == NULL) {
            // Serialization failed (exception already thrown)
            goto binary_cleanup;
        }
        String *left_string = string_new(left_json);
        free(left_json);
        String *result = string_concat(left_string, right.as.as_string);
        string_free(left_string);
        binary_result = (Value){ .type = VAL_STRING, .as.as_string = result };
        goto binary_cleanup;
    }

    // String + null concatenation (coerce null to "null")
    if (op == OP_ADD && left.type == VAL_STRING && right.type == VAL_NULL) {
        String *null_str = string_new("null");
        String *result = string_concat(left.as.as_string, null_str);
        string_free(null_str);
        binary_result = (Value){ .type = VAL_STRING, .as.as_string = result };
        goto binary_cleanup;
    }

    // Null + string concatenation (coerce null to "null")
    if (op == OP_ADD && left.type == VAL_NULL && right.type == VAL_STRING) {
        String *null_str = string_new("null");
        String *result = string_concat(null_str, right.as.as_string);
        string_free(null_str);
        binary_result = (Value){ .type = VAL_STRING, .as.as_string = result };
        goto binary_cleanup;
    }

    // Pointer arithmetic
    if (((left.type == VAL_PTR && is_integer(right)) ||
         (is_integer(left) && right.type == VAL_PTR)) &&
        (op == OP_ADD || op == OP_SUB) &&
        sandbox_deny_unsafe_mem(ctx, "pointer arithmetic")) {
        goto binary_cleanup;
    }
    if (left.type == VAL_PTR && is_integer(right)) {
        if (op == OP_ADD) {
            void *ptr = left.as.as_ptr;
            int32_t offset = value_to_int(right);
            binary_result = val_ptr((char *)ptr + offset);
            goto binary_cleanup;
        } else if (op == OP_SUB) {
            void *ptr = left.as.as_ptr;
            int32_t offset = value_to_int(right);
            binary_result = val_ptr((char *)ptr - offset);
            goto binary_cleanup;
        }
    }

    if (is_integer(left) && right.type == VAL_PTR) {
        if (op == OP_ADD) {
            int32_t offset = value_to_int(left);
            void *ptr = right.as.as_ptr;
            binary_result = val_ptr((char *)ptr + offset);
            goto binary_cleanup;
        }
    }

    // Boolean comparisons
    if (left.type == VAL_BOOL && right.type == VAL_BOOL) {
        if (op == OP_EQUAL) {
            binary_result = val_bool(left.as.as_bool == right.as.as_bool);
            goto binary_cleanup;
        } else if (op == OP_NOT_EQUAL) {
            binary_result = val_bool(left.as.as_bool != right.as.as_bool);
            goto binary_cleanup;
        }
    }

    // String comparisons (including ordering comparisons)
    if (left.type == VAL_STRING && right.type == VAL_STRING) {
        String *left_str = left.as.as_string;
        String *right_str = right.as.as_string;
        // Use memcmp for lexicographic comparison, comparing up to the shorter length
        size_t min_len = left_str->length < right_str->length ? left_str->length : right_str->length;
        int cmp = memcmp(left_str->data, right_str->data, min_len);
        // If equal up to min_len, the shorter string is "less"
        if (cmp == 0) {
            if (left_str->length < right_str->length) {
                cmp = -1;
            } else if (left_str->length > right_str->length) {
                cmp = 1;
            }
        }
        switch (op) {
            case OP_EQUAL:
                binary_result = val_bool(cmp == 0);
                goto binary_cleanup;
            case OP_NOT_EQUAL:
                binary_result = val_bool(cmp != 0);
                goto binary_cleanup;
            case OP_LESS:
                binary_result = val_bool(cmp < 0);
                goto binary_cleanup;
            case OP_LESS_EQUAL:
                binary_result = val_bool(cmp <= 0);
                goto binary_cleanup;
            case OP_GREATER:
                binary_result = val_bool(cmp > 0);
                goto binary_cleanup;
            case OP_GREATER_EQUAL:
                binary_result = val_bool(cmp >= 0);
                goto binary_cleanup;
            default:
                break;  // Fall through for other operations
        }
    }

    // Rune comparisons (including ordering comparisons)
    if (left.type == VAL_RUNE && right.type == VAL_RUNE) {
        switch (op) {
            case OP_EQUAL:
                binary_result = val_bool(left.as.as_rune == right.as.as_rune);
                goto binary_cleanup;
            case OP_NOT_EQUAL:
                binary_result = val_bool(left.as.as_rune != right.as.as_rune);
                goto binary_cleanup;
            case OP_LESS:
                binary_result = val_bool(left.as.as_rune < right.as.as_rune);
                goto binary_cleanup;
            case OP_LESS_EQUAL:
                binary_result = val_bool(left.as.as_rune <= right.as.as_rune);
                goto binary_cleanup;
            case OP_GREATER:
                binary_result = val_bool(left.as.as_rune > right.as.as_rune);
                goto binary_cleanup;
            case OP_GREATER_EQUAL:
                binary_result = val_bool(left.as.as_rune >= right.as.as_rune);
                goto binary_cleanup;
            default:
                break;  // Fall through for other operations
        }
    }

    // Pointer comparisons (both null and non-null)
    if (left.type == VAL_PTR && right.type == VAL_PTR) {
        void *lp = left.as.as_ptr;
        void *rp = right.as.as_ptr;
        switch (op) {
            case OP_EQUAL:
                binary_result = val_bool(lp == rp);
                goto binary_cleanup;
            case OP_NOT_EQUAL:
                binary_result = val_bool(lp != rp);
                goto binary_cleanup;
            case OP_LESS:
                binary_result = val_bool(lp < rp);
                goto binary_cleanup;
            case OP_LESS_EQUAL:
                binary_result = val_bool(lp <= rp);
                goto binary_cleanup;
            case OP_GREATER:
                binary_result = val_bool(lp > rp);
                goto binary_cleanup;
            case OP_GREATER_EQUAL:
                binary_result = val_bool(lp >= rp);
                goto binary_cleanup;
            default:
                break;
        }
    }

    // Null comparisons (including NULL pointers)
    if (left.type == VAL_NULL || right.type == VAL_NULL ||
        (left.type == VAL_PTR && left.as.as_ptr == NULL) ||
        (right.type == VAL_PTR && right.as.as_ptr == NULL)) {
        if (op == OP_EQUAL) {
            // Check if both are null (either VAL_NULL or VAL_PTR with NULL)
            int left_is_null = (left.type == VAL_NULL) || (left.type == VAL_PTR && left.as.as_ptr == NULL);
            int right_is_null = (right.type == VAL_NULL) || (right.type == VAL_PTR && right.as.as_ptr == NULL);
            binary_result = val_bool(left_is_null && right_is_null);
            goto binary_cleanup;
        } else if (op == OP_NOT_EQUAL) {
            // Check if both are null (either VAL_NULL or VAL_PTR with NULL)
            int left_is_null = (left.type == VAL_NULL) || (left.type == VAL_PTR && left.as.as_ptr == NULL);
            int right_is_null = (right.type == VAL_NULL) || (right.type == VAL_PTR && right.as.as_ptr == NULL);
            binary_result = val_bool(!(left_is_null && right_is_null));
            goto binary_cleanup;
        }
    }

    // Heap values of the same type compare by reference (identity): objects,
    // arrays, buffers, functions, tasks, channels, files and sockets. Two
    // distinct arrays with the same elements are not ==; use a deep-equality
    // helper for structural comparison.
    if ((op == OP_EQUAL || op == OP_NOT_EQUAL) && left.type == right.type) {
        int handled = 1;
        int equal = 0;
        switch (left.type) {
            case VAL_OBJECT:       equal = left.as.as_object == right.as.as_object; break;
            case VAL_ARRAY:        equal = left.as.as_array == right.as.as_array; break;
            case VAL_BUFFER:       equal = left.as.as_buffer == right.as.as_buffer; break;
            case VAL_FUNCTION:     equal = left.as.as_function == right.as.as_function; break;
            case VAL_BUILTIN_FN:   equal = left.as.as_builtin_fn == right.as.as_builtin_fn; break;
            case VAL_FFI_FUNCTION: equal = left.as.as_ffi_function == right.as.as_ffi_function; break;
            case VAL_TASK:         equal = left.as.as_task == right.as.as_task; break;
            case VAL_CHANNEL:      equal = left.as.as_channel == right.as.as_channel; break;
            case VAL_FILE:         equal = left.as.as_file == right.as.as_file; break;
            case VAL_SOCKET:       equal = left.as.as_socket == right.as.as_socket; break;
            case VAL_WEBSOCKET:    equal = left.as.as_websocket == right.as.as_websocket; break;
            default:               handled = 0; break;
        }
        if (handled) {
            binary_result = val_bool(op == OP_EQUAL ? equal : !equal);
            goto binary_cleanup;
        }
    }

    // Cross-type equality comparisons (before numeric type check)
    // If types are different and not both numeric, == returns false, != returns true
    if (op == OP_EQUAL || op == OP_NOT_EQUAL) {
        // Comparing a rune to a string is almost always a bug: string[i] returns
        // a rune, but `s[i] == "x"` silently evaluates to false because the
        // types differ. Match hemlockc's compile-time warning so the mistake
        // isn't silent at runtime either.
        if ((left.type == VAL_RUNE && right.type == VAL_STRING) ||
            (left.type == VAL_STRING && right.type == VAL_RUNE)) {
            const char *file = (ctx && ctx->current_source_file)
                ? ctx->current_source_file
                : get_current_source_file();
            const char *left_name = left.type == VAL_RUNE ? "rune" : "string";
            const char *right_name = right.type == VAL_RUNE ? "rune" : "string";
            fprintf(stderr,
                    "%s:%d: warning: equality comparison between different types '%s' and '%s'\n",
                    file ? file : "<unknown>", line, left_name, right_name);
        }

        int left_is_numeric = is_numeric(left);
        int right_is_numeric = is_numeric(right);

        // If one is numeric and the other is not, types don't match
        if (left_is_numeric != right_is_numeric) {
            binary_result = val_bool(op == OP_NOT_EQUAL);
            goto binary_cleanup;
        }

        // If both are non-numeric but types are different (handled above for strings/bools/runes)
        // this handles any remaining cases
        if (!left_is_numeric && !right_is_numeric && left.type != right.type) {
            binary_result = val_bool(op == OP_NOT_EQUAL);
            goto binary_cleanup;
        }
    }

    // Numeric operations
    if (!is_numeric(left) || !is_numeric(right)) {
        char msg[HML_ERROR_MESSAGE_SIZE];
        hml_format_binary_operand_error(msg, sizeof(msg), interp_binary_op_symbol(op),
                                        value_type_name(left.type), value_type_name(right.type),
                                        interp_operand_kind(left), interp_operand_kind(right));
        runtime_error(ctx, "%s", msg);
        goto binary_cleanup;
    }

    // Determine result type and promote operands
    ValueType result_type = promote_types(left.type, right.type);
    left = promote_value(left, result_type);
    right = promote_value(right, result_type);

    // Perform operation based on result type
    if (is_float(left)) {
        // Float operation
        double l = value_to_float(left);
        double r = value_to_float(right);

        switch (op) {
            case OP_ADD:
                binary_result = (result_type == VAL_F32) ? val_f32((float)(l + r)) : val_f64(l + r);
                goto binary_cleanup;
            case OP_SUB:
                binary_result = (result_type == VAL_F32) ? val_f32((float)(l - r)) : val_f64(l - r);
                goto binary_cleanup;
            case OP_MUL:
                binary_result = (result_type == VAL_F32) ? val_f32((float)(l * r)) : val_f64(l * r);
                goto binary_cleanup;
            case OP_DIV:
                // IEEE 754: float division by zero returns Infinity or NaN
                binary_result = (result_type == VAL_F32) ? val_f32((float)(l / r)) : val_f64(l / r);
                goto binary_cleanup;
            case OP_MOD:
                // IEEE 754: fmod with zero returns NaN
                binary_result = (result_type == VAL_F32) ? val_f32((float)fmod(l, r)) : val_f64(fmod(l, r));
                goto binary_cleanup;
            case OP_EQUAL:
                binary_result = val_bool(l == r);
                goto binary_cleanup;
            case OP_NOT_EQUAL:
                binary_result = val_bool(l != r);
                goto binary_cleanup;
            case OP_LESS:
                binary_result = val_bool(l < r);
                goto binary_cleanup;
            case OP_LESS_EQUAL:
                binary_result = val_bool(l <= r);
                goto binary_cleanup;
            case OP_GREATER:
                binary_result = val_bool(l > r);
                goto binary_cleanup;
            case OP_GREATER_EQUAL:
                binary_result = val_bool(l >= r);
                goto binary_cleanup;
            case OP_BIT_AND:
            case OP_BIT_OR:
            case OP_BIT_XOR:
            case OP_BIT_LSHIFT:
            case OP_BIT_RSHIFT:
                runtime_error(ctx, "Invalid operation for floats");
                goto binary_cleanup;
            default: break;
        }
    } else {
        // Division always uses float regardless of operand types
        if (op == OP_DIV) {
            double l = value_to_float(left);
            double r = value_to_float(right);
            if (r == 0.0) {
                runtime_error_at(ctx, line, "Division by zero");
                goto binary_cleanup;
            }
            binary_result = val_f64(l / r);
            goto binary_cleanup;
        }

        // Integer operation - handle each result type with overflow detection
        switch (op) {
            case OP_ADD:
            case OP_SUB:
            case OP_MUL:
            case OP_MOD: {
                // Extract values according to the promoted type
                switch (result_type) {
                    case VAL_I8: {
                        int8_t l = left.as.as_i8;
                        int8_t r = right.as.as_i8;
                        if ((op == OP_DIV || op == OP_MOD) && r == 0) {
                            runtime_error_at(ctx, line, "Division by zero");
                            goto binary_cleanup;
                        }
                        int8_t result = (op == OP_ADD) ? (l + r) :
                                       (op == OP_SUB) ? (l - r) :
                                       (op == OP_MUL) ? (l * r) :
                                       (op == OP_DIV) ? (l / r) : (l % r);
                        binary_result = val_i8(result);
                        goto binary_cleanup;
                    }
                    case VAL_I16: {
                        int16_t l = left.as.as_i16;
                        int16_t r = right.as.as_i16;
                        if ((op == OP_DIV || op == OP_MOD) && r == 0) {
                            runtime_error_at(ctx, line, "Division by zero");
                            goto binary_cleanup;
                        }
                        int16_t result = (op == OP_ADD) ? (l + r) :
                                        (op == OP_SUB) ? (l - r) :
                                        (op == OP_MUL) ? (l * r) :
                                        (op == OP_DIV) ? (l / r) : (l % r);
                        binary_result = val_i16(result);
                        goto binary_cleanup;
                    }
                    case VAL_I32: {
                        int32_t l = left.as.as_i32;
                        int32_t r = right.as.as_i32;
                        if (op == OP_MOD && r == 0) {
                            runtime_error_at(ctx, line, "Division by zero");
                            goto binary_cleanup;
                        }
                        if (op == OP_MOD) {
                            // Avoid INT32_MIN % -1 trap; remainder is 0
                            binary_result = (r == -1) ? val_i32(0) : val_i32(l % r);
                            goto binary_cleanup;
                        }
                        int32_t result;
                        int overflow = (op == OP_ADD) ? __builtin_add_overflow(l, r, &result) :
                                       (op == OP_SUB) ? __builtin_sub_overflow(l, r, &result) :
                                       __builtin_mul_overflow(l, r, &result);
                        if (overflow && !ctx->overflow_wrap) {
                            runtime_error_at(ctx, line, "Integer overflow: i32 arithmetic");
                            goto binary_cleanup;
                        }
                        binary_result = val_i32(result);
                        goto binary_cleanup;
                    }
                    case VAL_I64: {
                        int64_t l = left.as.as_i64;
                        int64_t r = right.as.as_i64;
                        if (op == OP_MOD && r == 0) {
                            runtime_error_at(ctx, line, "Division by zero");
                            goto binary_cleanup;
                        }
                        if (op == OP_MOD) {
                            // Avoid INT64_MIN % -1 trap; remainder is 0
                            binary_result = (r == -1) ? val_i64(0) : val_i64(l % r);
                            goto binary_cleanup;
                        }
                        int64_t result;
                        int overflow = (op == OP_ADD) ? __builtin_add_overflow(l, r, &result) :
                                       (op == OP_SUB) ? __builtin_sub_overflow(l, r, &result) :
                                       __builtin_mul_overflow(l, r, &result);
                        if (overflow && !ctx->overflow_wrap) {
                            runtime_error_at(ctx, line, "Integer overflow: i64 arithmetic");
                            goto binary_cleanup;
                        }
                        binary_result = val_i64(result);
                        goto binary_cleanup;
                    }
                    case VAL_U8: {
                        uint8_t l = left.as.as_u8;
                        uint8_t r = right.as.as_u8;
                        if ((op == OP_DIV || op == OP_MOD) && r == 0) {
                            runtime_error_at(ctx, line, "Division by zero");
                            goto binary_cleanup;
                        }
                        // Unsigned arithmetic wraps (well-defined C behavior)
                        uint8_t result = (op == OP_ADD) ? (l + r) :
                                        (op == OP_SUB) ? (l - r) :
                                        (op == OP_MUL) ? (l * r) :
                                        (op == OP_DIV) ? (l / r) : (l % r);
                        binary_result = val_u8(result);
                        goto binary_cleanup;
                    }
                    case VAL_U16: {
                        uint16_t l = left.as.as_u16;
                        uint16_t r = right.as.as_u16;
                        if ((op == OP_DIV || op == OP_MOD) && r == 0) {
                            runtime_error_at(ctx, line, "Division by zero");
                            goto binary_cleanup;
                        }
                        // Unsigned arithmetic wraps (well-defined C behavior)
                        // u16 * u16 promotes to int and can exceed INT_MAX (UB
                        // without -fwrapv, e.g. the WASM build): multiply unsigned
                        uint16_t result = (op == OP_ADD) ? (l + r) :
                                         (op == OP_SUB) ? (l - r) :
                                         (op == OP_MUL) ? (uint16_t)((uint32_t)l * r) :
                                         (op == OP_DIV) ? (l / r) : (l % r);
                        binary_result = val_u16(result);
                        goto binary_cleanup;
                    }
                    case VAL_U32: {
                        uint32_t l = left.as.as_u32;
                        uint32_t r = right.as.as_u32;
                        if ((op == OP_DIV || op == OP_MOD) && r == 0) {
                            runtime_error_at(ctx, line, "Division by zero");
                            goto binary_cleanup;
                        }
                        // Unsigned arithmetic wraps (well-defined C behavior)
                        uint32_t result = (op == OP_ADD) ? (l + r) :
                                         (op == OP_SUB) ? (l - r) :
                                         (op == OP_MUL) ? (l * r) :
                                         (op == OP_DIV) ? (l / r) : (l % r);
                        binary_result = val_u32(result);
                        goto binary_cleanup;
                    }
                    case VAL_U64: {
                        uint64_t l = left.as.as_u64;
                        uint64_t r = right.as.as_u64;
                        if ((op == OP_DIV || op == OP_MOD) && r == 0) {
                            runtime_error_at(ctx, line, "Division by zero");
                            goto binary_cleanup;
                        }
                        // Unsigned arithmetic wraps (well-defined C behavior)
                        uint64_t result = (op == OP_ADD) ? (l + r) :
                                         (op == OP_SUB) ? (l - r) :
                                         (op == OP_MUL) ? (l * r) :
                                         (op == OP_DIV) ? (l / r) : (l % r);
                        binary_result = val_u64(result);
                        goto binary_cleanup;
                    }
                    default:
                        runtime_error(ctx, "Invalid integer type for arithmetic");
                        // Fall through to the shared cleanup so the promoted
                        // operands are released (a bare return leaked them)
                        goto binary_cleanup;
                }
            }

            // Comparison operations - can use wider types for comparison
            case OP_EQUAL:
            case OP_NOT_EQUAL:
            case OP_LESS:
            case OP_LESS_EQUAL:
            case OP_GREATER:
            case OP_GREATER_EQUAL: {
                // For comparisons, we need to handle signed vs unsigned properly
                int is_signed = (result_type == VAL_I8 || result_type == VAL_I16 ||
                                result_type == VAL_I32 || result_type == VAL_I64);

                if (is_signed) {
                    int64_t l, r;
                    switch (result_type) {
                        case VAL_I8: l = left.as.as_i8; r = right.as.as_i8; break;
                        case VAL_I16: l = left.as.as_i16; r = right.as.as_i16; break;
                        case VAL_I32: l = left.as.as_i32; r = right.as.as_i32; break;
                        case VAL_I64: l = left.as.as_i64; r = right.as.as_i64; break;
                        default: l = r = 0; break;
                    }
                    switch (op) {
                        case OP_EQUAL:
                            binary_result = val_bool(l == r);
                            goto binary_cleanup;
                        case OP_NOT_EQUAL:
                            binary_result = val_bool(l != r);
                            goto binary_cleanup;
                        case OP_LESS:
                            binary_result = val_bool(l < r);
                            goto binary_cleanup;
                        case OP_LESS_EQUAL:
                            binary_result = val_bool(l <= r);
                            goto binary_cleanup;
                        case OP_GREATER:
                            binary_result = val_bool(l > r);
                            goto binary_cleanup;
                        case OP_GREATER_EQUAL:
                            binary_result = val_bool(l >= r);
                            goto binary_cleanup;
                        default: break;
                    }
                } else {
                    uint64_t l, r;
                    switch (result_type) {
                        case VAL_U8: l = left.as.as_u8; r = right.as.as_u8; break;
                        case VAL_U16: l = left.as.as_u16; r = right.as.as_u16; break;
                        case VAL_U32: l = left.as.as_u32; r = right.as.as_u32; break;
                        case VAL_U64: l = left.as.as_u64; r = right.as.as_u64; break;
                        default: l = r = 0; break;
                    }
                    switch (op) {
                        case OP_EQUAL:
                            binary_result = val_bool(l == r);
                            goto binary_cleanup;
                        case OP_NOT_EQUAL:
                            binary_result = val_bool(l != r);
                            goto binary_cleanup;
                        case OP_LESS:
                            binary_result = val_bool(l < r);
                            goto binary_cleanup;
                        case OP_LESS_EQUAL:
                            binary_result = val_bool(l <= r);
                            goto binary_cleanup;
                        case OP_GREATER:
                            binary_result = val_bool(l > r);
                            goto binary_cleanup;
                        case OP_GREATER_EQUAL:
                            binary_result = val_bool(l >= r);
                            goto binary_cleanup;
                        default: break;
                    }
                }
                break;
            }

            // Bitwise operations - only for integers
            case OP_BIT_AND:
            case OP_BIT_OR:
            case OP_BIT_XOR:
            case OP_BIT_LSHIFT:
            case OP_BIT_RSHIFT: {
                // Bitwise operations require both operands to be integers
                if (result_type == VAL_F32 || result_type == VAL_F64) {
                    runtime_error(ctx, "Invalid operation for floats");
                    goto binary_cleanup;
                }
                int is_signed = (result_type == VAL_I8 || result_type == VAL_I16 ||
                                result_type == VAL_I32 || result_type == VAL_I64);

                if (is_signed) {
                    // Signed integer bitwise operations
                    int64_t l, r;
                    switch (result_type) {
                        case VAL_I8: l = left.as.as_i8; r = right.as.as_i8; break;
                        case VAL_I16: l = left.as.as_i16; r = right.as.as_i16; break;
                        case VAL_I32: l = left.as.as_i32; r = right.as.as_i32; break;
                        case VAL_I64: l = left.as.as_i64; r = right.as.as_i64; break;
                        default: l = r = 0; break;
                    }

                    int64_t result;
                    switch (op) {
                        case OP_BIT_AND: result = l & r; break;
                        case OP_BIT_OR: result = l | r; break;
                        case OP_BIT_XOR: result = l ^ r; break;
                        case OP_BIT_LSHIFT: {
                            if (r < 0) { runtime_error(ctx, "Shift amount must be non-negative"); goto binary_cleanup; }
                            int bw = (result_type == VAL_I8) ? 8 : (result_type == VAL_I16) ? 16 : (result_type == VAL_I32) ? 32 : 64;
                            result = (r >= bw) ? 0 : (int64_t)((uint64_t)l << r);
                            break;
                        }
                        case OP_BIT_RSHIFT: {
                            if (r < 0) { runtime_error(ctx, "Shift amount must be non-negative"); goto binary_cleanup; }
                            int bw = (result_type == VAL_I8) ? 8 : (result_type == VAL_I16) ? 16 : (result_type == VAL_I32) ? 32 : 64;
                            result = (r >= bw) ? (l < 0 ? -1 : 0) : l >> r;
                            break;
                        }
                        default: result = 0; break;
                    }

                    // Return with the original type
                    switch (result_type) {
                        case VAL_I8:
                            binary_result = val_i8((int8_t)result);
                            goto binary_cleanup;
                        case VAL_I16:
                            binary_result = val_i16((int16_t)result);
                            goto binary_cleanup;
                        case VAL_I32:
                            binary_result = val_i32((int32_t)result);
                            goto binary_cleanup;
                        case VAL_I64:
                            binary_result = val_i64(result);
                            goto binary_cleanup;
                        default: break;
                    }
                } else {
                    // Unsigned integer bitwise operations
                    uint64_t l, r;
                    switch (result_type) {
                        case VAL_U8: l = left.as.as_u8; r = right.as.as_u8; break;
                        case VAL_U16: l = left.as.as_u16; r = right.as.as_u16; break;
                        case VAL_U32: l = left.as.as_u32; r = right.as.as_u32; break;
                        case VAL_U64: l = left.as.as_u64; r = right.as.as_u64; break;
                        default: l = r = 0; break;
                    }

                    uint64_t result;
                    switch (op) {
                        case OP_BIT_AND: result = l & r; break;
                        case OP_BIT_OR: result = l | r; break;
                        case OP_BIT_XOR: result = l ^ r; break;
                        case OP_BIT_LSHIFT: {
                            if ((int64_t)r < 0) { runtime_error(ctx, "Shift amount must be non-negative"); goto binary_cleanup; }
                            int bw = (result_type == VAL_U8) ? 8 : (result_type == VAL_U16) ? 16 : (result_type == VAL_U32) ? 32 : 64;
                            result = (r >= (uint64_t)bw) ? 0 : l << r;
                            break;
                        }
                        case OP_BIT_RSHIFT: {
                            if ((int64_t)r < 0) { runtime_error(ctx, "Shift amount must be non-negative"); goto binary_cleanup; }
                            int bw = (result_type == VAL_U8) ? 8 : (result_type == VAL_U16) ? 16 : (result_type == VAL_U32) ? 32 : 64;
                            result = (r >= (uint64_t)bw) ? 0 : l >> r;
                            break;
                        }
                        default: result = 0; break;
                    }

                    // Return with the original type
                    switch (result_type) {
                        case VAL_U8:
                            binary_result = val_u8((uint8_t)result);
                            goto binary_cleanup;
                        case VAL_U16:
                            binary_result = val_u16((uint16_t)result);
                            goto binary_cleanup;
                        case VAL_U32:
                            binary_result = val_u32((uint32_t)result);
                            goto binary_cleanup;
                        case VAL_U64:
                            binary_result = val_u64(result);
                            goto binary_cleanup;
                        default: break;
                    }
                }
                break;
            }
            default: break;
        }
    }

binary_cleanup:
    // Release operands after binary operation completes
    VALUE_RELEASE(left);
    VALUE_RELEASE(right);
    return binary_result;
}
