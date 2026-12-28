#include "hemlock_alloc.h"
#include "frontend/annotations.h"
#include "internal.h"
#include "frontend/annotations.h"
#include <stdatomic.h>

// ========== STATEMENT EVALUATION ==========

void eval_stmt(Stmt *stmt, Environment *env, ExecutionContext *ctx) {
    // runtime_error() reports ctx->current_line. Without this it was only
    // updated by calls and property reads, so an error raised by a plain
    // statement (e.g. `s[i] = x;`) pointed at the last call made anywhere.
    if (stmt->line > 0) ctx->current_line = stmt->line;
    switch (stmt->type) {
        case STMT_LET: {
            Value value = eval_expr(stmt->as.let.value, env, ctx);
            // Check for exception after evaluating value
            if (ctx->exception_state.is_throwing) {
                VALUE_RELEASE(value);
                break;
            }
            // Apply function-level annotations (e.g. @overflow(wrap))
            if (value.type == VAL_FUNCTION && value.as.as_function &&
                stmt->as.let.annotation_count > 0) {
                value.as.as_function->overflow_wrap = get_overflow_mode(
                    stmt->as.let.annotations, stmt->as.let.annotation_count);
            }
            // If there's a type annotation, convert/check the value
            if (stmt->as.let.type_annotation != NULL) {
                value = convert_to_type(value, stmt->as.let.type_annotation, env, ctx);
                // Check for exception after type conversion
                if (ctx->exception_state.is_throwing) {
                    VALUE_RELEASE(value);
                    break;
                }
            }
            if (value.type == VAL_FUNCTION && stmt->as.let.annotation_count > 0) {
                value.as.as_function->budget_max_allocs =
                    get_budget_max_allocs(stmt->as.let.annotations, stmt->as.let.annotation_count);
            }
            env_define(env, stmt->as.let.name, value, 0, ctx);  // 0 = mutable
            // Remember the annotation so reassignments enforce it too
            if (stmt->as.let.type_annotation != NULL && !ctx->exception_state.is_throwing) {
                env_set_declared_type_last(env, stmt->as.let.type_annotation);
            }
            VALUE_RELEASE(value);  // Release original reference (env_define retains)
            break;
        }

        case STMT_CONST: {
            Value value = eval_expr(stmt->as.const_stmt.value, env, ctx);
            // Check for exception after evaluating value
            if (ctx->exception_state.is_throwing) {
                VALUE_RELEASE(value);
                break;
            }
            // If there's a type annotation, convert/check the value
            if (stmt->as.const_stmt.type_annotation != NULL) {
                value = convert_to_type(value, stmt->as.const_stmt.type_annotation, env, ctx);
                // Check for exception after type conversion
                if (ctx->exception_state.is_throwing) {
                    VALUE_RELEASE(value);
                    break;
                }
            }
            env_define(env, stmt->as.const_stmt.name, value, 1, ctx);  // 1 = const
            VALUE_RELEASE(value);  // Release original reference (env_define retains)
            break;
        }

        case STMT_EXPR: {
            Value result = eval_expr(stmt->as.expr, env, ctx);
            VALUE_RELEASE(result);  // Release unused expression result
            break;
        }

        case STMT_IF: {
            Value condition = eval_expr(stmt->as.if_stmt.condition, env, ctx);
            // Check for exception after evaluating condition
            if (ctx->exception_state.is_throwing) {
                VALUE_RELEASE(condition);
                break;
            }

            if (VALUE_IS_TRUTHY_FAST(condition)) {
                VALUE_RELEASE(condition);  // Release condition before branching
                eval_stmt(stmt->as.if_stmt.then_branch, env, ctx);
            } else if (stmt->as.if_stmt.else_branch != NULL) {
                VALUE_RELEASE(condition);  // Release condition before branching
                eval_stmt(stmt->as.if_stmt.else_branch, env, ctx);
            } else {
                VALUE_RELEASE(condition);  // Release condition if no else branch
            }
            // No need to check return here, it propagates automatically
            break;
        }

        case STMT_WHILE: {
            // A block body allocates its own scope per iteration, so it runs
            // directly in the enclosing environment (the resolver mirrors
            // this). Only a braceless body gets a reused, cleared iteration
            // environment to hold whatever it declares.
            Stmt *body = stmt->as.while_stmt.body;
            Environment *iter_env = (body->type == STMT_BLOCK) ? NULL : env_new(env);
            const char *loop_label = stmt->as.while_stmt.label;
            for (;;) {
                Value condition = eval_expr(stmt->as.while_stmt.condition, env, ctx);
                // Check for exception after evaluating condition
                if (ctx->exception_state.is_throwing) {
                    VALUE_RELEASE(condition);
                    break;
                }

                if (!VALUE_IS_TRUTHY_FAST(condition)) {
                    VALUE_RELEASE(condition);  // Release condition before breaking
                    break;
                }

                VALUE_RELEASE(condition);  // Release condition after checking

                if (iter_env) {
                    // Clear and reuse iteration environment
                    env_clear(iter_env);
                    eval_stmt(body, iter_env, ctx);
                } else {
                    eval_stmt(body, env, ctx);
                }

                // Check for break/continue/return/exception
                if (ctx->loop_state.is_breaking) {
                    // Check if this break targets us
                    if (ctx->loop_state.target_label == NULL ||
                        (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                        // Break targets this loop
                        ctx->loop_state.is_breaking = 0;
                        if (ctx->loop_state.target_label) {
                            free(ctx->loop_state.target_label);
                            ctx->loop_state.target_label = NULL;
                        }
                        break;
                    }
                    // Break targets an outer loop, propagate
                    break;
                }
                if (ctx->loop_state.is_continuing) {
                    // Check if this continue targets us
                    if (ctx->loop_state.target_label == NULL ||
                        (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                        // Continue targets this loop
                        ctx->loop_state.is_continuing = 0;
                        if (ctx->loop_state.target_label) {
                            free(ctx->loop_state.target_label);
                            ctx->loop_state.target_label = NULL;
                        }
                        continue;
                    }
                    // Continue targets an outer loop, propagate
                    break;
                }
                if (ctx->return_state.is_returning || ctx->exception_state.is_throwing) {
                    break;
                }
            }
            if (iter_env) env_release(iter_env);
            break;
        }

        case STMT_LOOP: {
            // Same scope structure as while: a block body runs in the
            // enclosing environment, a braceless one in a reused iter_env.
            Stmt *body = stmt->as.loop_stmt.body;
            Environment *iter_env = (body->type == STMT_BLOCK) ? NULL : env_new(env);
            const char *loop_label = stmt->as.loop_stmt.label;
            for (;;) {
                if (iter_env) {
                    // Clear and reuse iteration environment
                    env_clear(iter_env);
                    eval_stmt(body, iter_env, ctx);
                } else {
                    eval_stmt(body, env, ctx);
                }

                // Check for break/continue/return/exception
                if (ctx->loop_state.is_breaking) {
                    // Check if this break targets us
                    if (ctx->loop_state.target_label == NULL ||
                        (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                        // Break targets this loop
                        ctx->loop_state.is_breaking = 0;
                        if (ctx->loop_state.target_label) {
                            free(ctx->loop_state.target_label);
                            ctx->loop_state.target_label = NULL;
                        }
                        break;
                    }
                    // Break targets an outer loop, propagate
                    break;
                }
                if (ctx->loop_state.is_continuing) {
                    // Check if this continue targets us
                    if (ctx->loop_state.target_label == NULL ||
                        (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                        // Continue targets this loop
                        ctx->loop_state.is_continuing = 0;
                        if (ctx->loop_state.target_label) {
                            free(ctx->loop_state.target_label);
                            ctx->loop_state.target_label = NULL;
                        }
                        continue;
                    }
                    // Continue targets an outer loop, propagate
                    break;
                }
                if (ctx->return_state.is_returning || ctx->exception_state.is_throwing) {
                    break;
                }
            }
            if (iter_env) env_release(iter_env);
            break;
        }

        case STMT_FOR: {
            // Create new environment for loop scope (holds the loop variable)
            Environment *loop_env = env_new(env);
            const char *loop_label = stmt->as.for_loop.label;

            // Execute initializer (e.g., "let i = 0" defines i in loop_env)
            if (stmt->as.for_loop.initializer) {
                eval_stmt(stmt->as.for_loop.initializer, loop_env, ctx);
                // Check for exception/return after initializer
                if (ctx->return_state.is_returning || ctx->exception_state.is_throwing) {
                    env_release(loop_env);
                    break;
                }
            }

            // Loop
            for (;;) {
                // Check condition (operates on loop_env where the counter lives)
                if (stmt->as.for_loop.condition) {
                    Value cond = eval_expr(stmt->as.for_loop.condition, loop_env, ctx);
                    // Check for exception after condition evaluation
                    if (ctx->exception_state.is_throwing) {
                        VALUE_RELEASE(cond);  // Release condition before breaking
                        break;
                    }
                    if (!VALUE_IS_TRUTHY_FAST(cond)) {
                        VALUE_RELEASE(cond);  // Release condition before breaking
                        break;
                    }
                    VALUE_RELEASE(cond);  // Release condition after checking
                }

                if (stmt->as.for_loop.elide_iter_env) {
                    // The resolver proved nothing in the body can capture a
                    // per-iteration copy of the loop variable (no closures,
                    // no defer), so the body runs in loop_env directly.
                    eval_stmt(stmt->as.for_loop.body, loop_env, ctx);
                } else {
                    // Create a FRESH iteration environment each iteration.
                    // This provides per-iteration variable binding so that closures
                    // created in the loop body capture their own copy of loop variables
                    // (e.g., for (let i = 0; ...) { fns.push(fn() { return i; }); })
                    Environment *iter_env = env_new(loop_env);

                    // Copy loop variables into iter_env for per-iteration capture.
                    // The body sees these copies; condition/increment use loop_env directly.
                    // Names are borrowed: loop_env owns them and outlives iter_env.
                    for (int vi = 0; vi < loop_env->count; vi++) {
                        env_define_borrowed(iter_env, loop_env->names[vi], loop_env->values[vi], 0, ctx);
                    }
                    eval_stmt(stmt->as.for_loop.body, iter_env, ctx);

                    // Copy loop variable values back from iter_env to loop_env
                    // so that body modifications (e.g., i = 100) still affect
                    // the loop counter for condition/increment evaluation.
                    for (int vi = 0; vi < loop_env->count; vi++) {
                        Value old_val = loop_env->values[vi];
                        Value new_val = iter_env->values[vi];
                        VALUE_RETAIN(new_val);
                        loop_env->values[vi] = new_val;
                        VALUE_RELEASE(old_val);
                    }

                    env_release(iter_env);
                }

                // Check for break/continue/return/exception
                if (ctx->loop_state.is_breaking) {
                    // Check if this break targets us
                    if (ctx->loop_state.target_label == NULL ||
                        (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                        // Break targets this loop
                        ctx->loop_state.is_breaking = 0;
                        if (ctx->loop_state.target_label) {
                            free(ctx->loop_state.target_label);
                            ctx->loop_state.target_label = NULL;
                        }
                        break;
                    }
                    // Break targets an outer loop, propagate
                    break;
                }
                if (ctx->loop_state.is_continuing) {
                    // Check if this continue targets us
                    if (ctx->loop_state.target_label == NULL ||
                        (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                        // Continue targets this loop
                        ctx->loop_state.is_continuing = 0;
                        if (ctx->loop_state.target_label) {
                            free(ctx->loop_state.target_label);
                            ctx->loop_state.target_label = NULL;
                        }
                        // Fall through to increment
                    } else {
                        // Continue targets an outer loop, propagate
                        break;
                    }
                }
                if (ctx->return_state.is_returning || ctx->exception_state.is_throwing) {
                    break;
                }

                // Execute increment (operates on loop_env where the counter lives)
                if (stmt->as.for_loop.increment) {
                    Value incr_result = eval_expr(stmt->as.for_loop.increment, loop_env, ctx);
                    VALUE_RELEASE(incr_result);  // Release increment expression result
                    // Check for exception after increment
                    if (ctx->exception_state.is_throwing) {
                        break;
                    }
                }
            }

            env_release(loop_env);
            break;
        }

        case STMT_FOR_IN: {
            Value iterable = eval_expr(stmt->as.for_in.iterable, env, ctx);
            const char *loop_label = stmt->as.for_in.label;

            // Check for exception after evaluating iterable
            if (ctx->exception_state.is_throwing) {
                VALUE_RELEASE(iterable);  // Release iterable before breaking
                break;
            }

            // Validate iterable type before creating loop environment
            if (iterable.type != VAL_ARRAY && iterable.type != VAL_OBJECT && iterable.type != VAL_STRING) {
                VALUE_RELEASE(iterable);  // Release iterable before breaking
                ctx->exception_state.exception_value = val_string("for-in requires array, object, or string");
                ctx->exception_state.is_throwing = 1;
                break;
            }

            Environment *loop_env = env_new(env);

            if (iterable.type == VAL_ARRAY) {
                Array *arr = iterable.as.as_array;

                for (int i = 0; i < arr->length; i++) {
                    // Create a FRESH iteration environment each iteration for
                    // per-iteration variable binding (closure capture correctness)
                    Environment *iter_env = env_new(loop_env);

                    // Define variables in iter_env (not env_set, which walks up scope chain)
                    if (stmt->as.for_in.key_var) {
                        env_define(iter_env, stmt->as.for_in.key_var, val_i32(i), 0, ctx);
                        if (ctx->exception_state.is_throwing) {
                            env_release(iter_env);
                            break;
                        }
                    }
                    env_define(iter_env, stmt->as.for_in.value_var, arr->elements[i], 0, ctx);
                    if (ctx->exception_state.is_throwing) {
                        env_release(iter_env);
                        break;
                    }

                    // Execute body
                    eval_stmt(stmt->as.for_in.body, iter_env, ctx);
                    env_release(iter_env);

                    // Check break/continue/return/exception
                    if (ctx->loop_state.is_breaking) {
                        // Check if this break targets us
                        if (ctx->loop_state.target_label == NULL ||
                            (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                            ctx->loop_state.is_breaking = 0;
                            if (ctx->loop_state.target_label) {
                                free(ctx->loop_state.target_label);
                                ctx->loop_state.target_label = NULL;
                            }
                            break;
                        }
                        break;  // Propagate to outer loop
                    }
                    if (ctx->loop_state.is_continuing) {
                        // Check if this continue targets us
                        if (ctx->loop_state.target_label == NULL ||
                            (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                            ctx->loop_state.is_continuing = 0;
                            if (ctx->loop_state.target_label) {
                                free(ctx->loop_state.target_label);
                                ctx->loop_state.target_label = NULL;
                            }
                            continue;
                        }
                        break;  // Propagate to outer loop
                    }
                    if (ctx->return_state.is_returning || ctx->exception_state.is_throwing) {
                        break;
                    }
                }
            } else if (iterable.type == VAL_OBJECT) {
                Object *obj = iterable.as.as_object;

                for (int i = 0; i < obj->num_fields; i++) {
                    // Create a FRESH iteration environment each iteration
                    Environment *iter_env = env_new(loop_env);

                    // Define variables in iter_env (not env_set, which walks up scope chain)
                    if (stmt->as.for_in.key_var) {
                        Value key_val = val_string(obj->fields[i].name);
                        env_define(iter_env, stmt->as.for_in.key_var, key_val, 0, ctx);
                        VALUE_RELEASE(key_val);  // env_define retained it
                        if (ctx->exception_state.is_throwing) {
                            env_release(iter_env);
                            break;
                        }
                    }
                    env_define(iter_env, stmt->as.for_in.value_var, obj->fields[i].value, 0, ctx);
                    if (ctx->exception_state.is_throwing) {
                        env_release(iter_env);
                        break;
                    }

                    // Execute body
                    eval_stmt(stmt->as.for_in.body, iter_env, ctx);
                    env_release(iter_env);

                    // Check break/continue/return/exception
                    if (ctx->loop_state.is_breaking) {
                        // Check if this break targets us
                        if (ctx->loop_state.target_label == NULL ||
                            (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                            ctx->loop_state.is_breaking = 0;
                            if (ctx->loop_state.target_label) {
                                free(ctx->loop_state.target_label);
                                ctx->loop_state.target_label = NULL;
                            }
                            break;
                        }
                        break;  // Propagate to outer loop
                    }
                    if (ctx->loop_state.is_continuing) {
                        // Check if this continue targets us
                        if (ctx->loop_state.target_label == NULL ||
                            (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                            ctx->loop_state.is_continuing = 0;
                            if (ctx->loop_state.target_label) {
                                free(ctx->loop_state.target_label);
                                ctx->loop_state.target_label = NULL;
                            }
                            continue;
                        }
                        break;  // Propagate to outer loop
                    }
                    if (ctx->return_state.is_returning || ctx->exception_state.is_throwing) {
                        break;
                    }
                }
            } else if (iterable.type == VAL_STRING) {
                String *str = iterable.as.as_string;

                // Compute character length if not cached
                int char_len = atomic_load_explicit(&str->char_length, memory_order_relaxed);
                if (char_len < 0) {
                    char_len = utf8_count_codepoints(str->data, str->length);
                    atomic_store_explicit(&str->char_length, char_len, memory_order_relaxed);
                }

                // Track running byte_pos for O(N) iteration instead of O(N^2) utf8_byte_offset()
                int byte_pos = 0;
                for (int i = 0; i < char_len; i++) {
                    // Create a FRESH iteration environment each iteration
                    Environment *iter_env = env_new(loop_env);

                    // Define index if key_var is specified
                    if (stmt->as.for_in.key_var) {
                        env_define(iter_env, stmt->as.for_in.key_var, val_i32(i), 0, ctx);
                        if (ctx->exception_state.is_throwing) {
                            env_release(iter_env);
                            break;
                        }
                    }

                    // Decode rune at current byte_pos and advance cursor in O(1)
                    uint32_t codepoint = utf8_decode_at(str->data, byte_pos);
                    byte_pos += utf8_char_byte_length((unsigned char)str->data[byte_pos]);
                    if (byte_pos > str->length) byte_pos = str->length;

                    env_define(iter_env, stmt->as.for_in.value_var, val_rune(codepoint), 0, ctx);
                    if (ctx->exception_state.is_throwing) {
                        env_release(iter_env);
                        break;
                    }

                    // Execute body
                    eval_stmt(stmt->as.for_in.body, iter_env, ctx);
                    env_release(iter_env);

                    // Check break/continue/return/exception
                    if (ctx->loop_state.is_breaking) {
                        // Check if this break targets us
                        if (ctx->loop_state.target_label == NULL ||
                            (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                            ctx->loop_state.is_breaking = 0;
                            if (ctx->loop_state.target_label) {
                                free(ctx->loop_state.target_label);
                                ctx->loop_state.target_label = NULL;
                            }
                            break;
                        }
                        break;  // Propagate to outer loop
                    }
                    if (ctx->loop_state.is_continuing) {
                        // Check if this continue targets us
                        if (ctx->loop_state.target_label == NULL ||
                            (loop_label && strcmp(ctx->loop_state.target_label, loop_label) == 0)) {
                            ctx->loop_state.is_continuing = 0;
                            if (ctx->loop_state.target_label) {
                                free(ctx->loop_state.target_label);
                                ctx->loop_state.target_label = NULL;
                            }
                            continue;
                        }
                        break;  // Propagate to outer loop
                    }
                    if (ctx->return_state.is_returning || ctx->exception_state.is_throwing) {
                        break;
                    }
                }
            }

            env_release(loop_env);
            VALUE_RELEASE(iterable);  // Release iterable after loop completes
            break;
        }

        case STMT_BREAK:
            ctx->loop_state.is_breaking = 1;
            // Store target label if present
            if (stmt->as.break_stmt.label) {
                ctx->loop_state.target_label = hml_xstrdup(stmt->as.break_stmt.label);
            } else {
                ctx->loop_state.target_label = NULL;
            }
            break;

        case STMT_CONTINUE:
            ctx->loop_state.is_continuing = 1;
            // Store target label if present
            if (stmt->as.continue_stmt.label) {
                ctx->loop_state.target_label = hml_xstrdup(stmt->as.continue_stmt.label);
            } else {
                ctx->loop_state.target_label = NULL;
            }
            break;

        case STMT_BLOCK: {
            // Create a new environment for the block to enable proper lexical scoping.
            // This allows variables declared with 'let' inside a block to shadow
            // outer variables, matching JavaScript's let/const semantics.
            // When the resolver found nothing declared in the block's own scope
            // (elide_env), the statements run in the enclosing environment.
            Environment *block_env = stmt->as.block.elide_env ? env : env_new(env);
            for (int i = 0; i < stmt->as.block.count; i++) {
                eval_stmt(stmt->as.block.statements[i], block_env, ctx);
                // Check if a return/break/continue/exception happened
                if (ctx->return_state.is_returning || ctx->loop_state.is_breaking ||
                    ctx->loop_state.is_continuing || ctx->exception_state.is_throwing) {
                    break;
                }
            }
            if (block_env != env) env_release(block_env);
            break;
        }

        case STMT_RETURN: {
            // Evaluate return value (or null if none)
            if (stmt->as.return_stmt.value) {
                ctx->return_state.return_value = eval_expr(stmt->as.return_stmt.value, env, ctx);
                // Check for exception - don't set is_returning if exception occurred
                if (ctx->exception_state.is_throwing) {
                    VALUE_RELEASE(ctx->return_state.return_value);
                    ctx->return_state.return_value = val_null();
                    break;
                }
            } else {
                ctx->return_state.return_value = val_null();
            }
            ctx->return_state.is_returning = 1;
            break;
        }

        case STMT_DEFINE_OBJECT: {
            // Create object type definition
            ObjectType *type = hml_xmalloc(sizeof(ObjectType));
            type->name = hml_xstrdup(stmt->as.define_object.name);
            type->num_fields = stmt->as.define_object.num_fields;

            // Copy type parameters (for generic types like define Stack<T>)
            type->num_type_params = stmt->as.define_object.num_type_params;
            if (type->num_type_params > 0) {
                type->type_params = hml_xmalloc(sizeof(char*) * type->num_type_params);
                for (int i = 0; i < type->num_type_params; i++) {
                    type->type_params[i] = hml_xstrdup(stmt->as.define_object.type_params[i]);
                }
            } else {
                type->type_params = NULL;
            }

            // Copy field information
            type->field_names = hml_xmalloc(sizeof(char*) * type->num_fields);
            type->field_types = hml_xmalloc(sizeof(Type*) * type->num_fields);
            type->field_optional = hml_xmalloc(sizeof(int) * type->num_fields);
            type->field_defaults = hml_xmalloc(sizeof(Expr*) * type->num_fields);

            for (int i = 0; i < type->num_fields; i++) {
                type->field_names[i] = hml_xstrdup(stmt->as.define_object.field_names[i]);
                type->field_types[i] = stmt->as.define_object.field_types[i];
                type->field_optional[i] = stmt->as.define_object.field_optional[i];
                type->field_defaults[i] = stmt->as.define_object.field_defaults[i];
            }

            // Copy method signature information
            type->num_methods = stmt->as.define_object.num_methods;
            if (type->num_methods > 0) {
                type->method_names = hml_xmalloc(sizeof(char*) * type->num_methods);
                type->method_types = hml_xmalloc(sizeof(Type*) * type->num_methods);
                type->method_optional = hml_xmalloc(sizeof(int) * type->num_methods);
                type->method_defaults = hml_xmalloc(sizeof(Expr*) * type->num_methods);

                for (int i = 0; i < type->num_methods; i++) {
                    type->method_names[i] = hml_xstrdup(stmt->as.define_object.method_names[i]);
                    type->method_types[i] = stmt->as.define_object.method_types[i];
                    type->method_optional[i] = stmt->as.define_object.method_optional[i];
                    type->method_defaults[i] = stmt->as.define_object.method_defaults[i];
                }
            } else {
                type->method_names = NULL;
                type->method_types = NULL;
                type->method_optional = NULL;
                type->method_defaults = NULL;
            }

            // Register the type
            register_object_type(type);

            // Also register for FFI if all fields have type annotations
            // and it's not a generic type (generic types can't be used for FFI directly)
            // (FFI struct registration is lazy/best-effort - it only fails
            // when the struct is actually used in an FFI function)
            int has_all_types = 1;
            int has_type_params = (type->num_type_params > 0);
            for (int i = 0; i < type->num_fields; i++) {
                if (type->field_types[i] == NULL) {
                    has_all_types = 0;
                    break;
                }
                // Also check if any field type is a type parameter
                if (type->field_types[i]->kind == TYPE_PARAM) {
                    has_type_params = 1;
                    break;
                }
            }
            if (has_all_types && type->num_fields > 0 && !has_type_params) {
                ffi_register_struct(type->name, type->field_names,
                                    type->field_types, type->num_fields);
            }
            break;
        }

        case STMT_ENUM: {
            // Create enum type definition
            EnumType *type = hml_xmalloc(sizeof(EnumType));
            type->name = hml_xstrdup(stmt->as.enum_decl.name);
            type->num_variants = stmt->as.enum_decl.num_variants;

            // Copy variant names
            type->variant_names = hml_xmalloc(sizeof(char*) * type->num_variants);
            type->variant_values = hml_xmalloc(sizeof(int32_t) * type->num_variants);

            // Evaluate variant values (auto-increment or explicit)
            int32_t auto_value = 0;
            int had_error = 0;
            int variants_initialized = 0;  // Track how many variants were actually initialized
            for (int i = 0; i < type->num_variants; i++) {
                type->variant_names[i] = hml_xstrdup(stmt->as.enum_decl.variant_names[i]);
                variants_initialized = i + 1;  // This variant name is now initialized

                if (stmt->as.enum_decl.variant_values[i] != NULL) {
                    // Explicit value - evaluate the expression
                    Value val = eval_expr(stmt->as.enum_decl.variant_values[i], env, ctx);
                    // Check for exception after evaluating variant value
                    if (ctx->exception_state.is_throwing) {
                        VALUE_RELEASE(val);
                        had_error = 1;
                        break;
                    }
                    if (val.type != VAL_I32) {
                        runtime_error(ctx, "Enum variant '%s' value must be i32",
                                     stmt->as.enum_decl.variant_names[i]);
                        VALUE_RELEASE(val);
                        had_error = 1;
                        break;
                    }
                    type->variant_values[i] = val.as.as_i32;
                    auto_value = val.as.as_i32 + 1;  // Next auto value
                    VALUE_RELEASE(val);
                } else {
                    // Auto value
                    type->variant_values[i] = auto_value;
                    auto_value++;
                }
            }
            if (had_error) {
                // Clean up only the variants that were actually initialized
                for (int i = 0; i < variants_initialized; i++) {
                    free(type->variant_names[i]);
                }
                free(type->variant_names);
                free(type->variant_values);
                free(type->name);
                free(type);
                break;
            }

            // Register the enum type
            register_enum_type(type);

            // Create a namespace object with the enum variants
            Object *obj = hml_xmalloc(sizeof(Object));
            obj->type_name = hml_xstrdup(type->name);
            obj->num_fields = type->num_variants;
            obj->capacity = type->num_variants;
            obj->fields = hml_xmalloc(sizeof(FieldEntry) * type->num_variants);
            obj->ref_count = 1;
            atomic_store(&obj->freed, 0);  // Not freed
            obj->hash_table = NULL;  // No hash table - use linear search fallback
            obj->hash_capacity = 0;
            obj->is_pooled = 0;  // Heap-allocated, not from the object pool
            obj->shape = NULL;

            for (int i = 0; i < type->num_variants; i++) {
                obj->fields[i].name = hml_xstrdup(type->variant_names[i]);
                obj->fields[i].value = val_i32(type->variant_values[i]);
            }

            Value enum_obj;
            enum_obj.type = VAL_OBJECT;
            enum_obj.as.as_object = obj;

            // Bind the enum namespace to the environment
            env_define(env, type->name, enum_obj, 1, ctx);  // 1 = const
            VALUE_RELEASE(enum_obj);  // Release caller's reference (env_define retained it)
            break;
        }

        case STMT_TRY: {
            // Remember the stack-trace depth at try entry: unwinding to the
            // catch block abandons every frame pushed inside the try body
            // (including the <throw> marker frames pushed by STMT_THROW).
            // Without truncating, each caught exception permanently leaked
            // its frames, and enough caught throws made every later call
            // fail with "Maximum call stack depth exceeded".
            int try_entry_stack_depth = ctx->call_stack.count;

            // Execute try block
            eval_stmt(stmt->as.try_stmt.try_block, env, ctx);

            // Check if exception was thrown
            if (ctx->exception_state.is_throwing) {
                // Exception thrown - execute catch block if present
                if (stmt->as.try_stmt.catch_block != NULL) {
                    // The exception is being caught: discard the stale
                    // stack-trace frames from the unwound try body. (When
                    // there is no catch block the exception keeps
                    // propagating and the frames stay for the final trace.)
                    ctx->call_stack.count = try_entry_stack_depth;
                    // Create new scope for catch parameter
                    Environment *catch_env = env_new(env);
                    // Use env_define (not env_set) to create a new variable that shadows outer scope
                    env_define(catch_env, stmt->as.try_stmt.catch_param, ctx->exception_state.exception_value, 0, ctx);

                    // Clear exception state and release the exception value
                    // (env_set retained it, so we can release the context's reference)
                    VALUE_RELEASE(ctx->exception_state.exception_value);
                    ctx->exception_state.is_throwing = 0;

                    // Execute catch block
                    eval_stmt(stmt->as.try_stmt.catch_block, catch_env, ctx);

                    env_release(catch_env);
                }
            }

            // Execute finally block if present (always executes)
            if (stmt->as.try_stmt.finally_block != NULL) {
                // Save current state (return/exception/break/continue)
                int was_returning = ctx->return_state.is_returning;
                Value saved_return = ctx->return_state.return_value;
                int was_throwing = ctx->exception_state.is_throwing;
                Value saved_exception = ctx->exception_state.exception_value;
                int was_breaking = ctx->loop_state.is_breaking;
                int was_continuing = ctx->loop_state.is_continuing;
                // A loop inside the finally block overwrites target_label
                // when it handles its own break/continue, so save it too
                // or a pending labeled break/continue loses its label.
                char *saved_target_label = ctx->loop_state.target_label;

                // Clear states before finally
                ctx->return_state.is_returning = 0;
                ctx->exception_state.is_throwing = 0;
                ctx->loop_state.is_breaking = 0;
                ctx->loop_state.is_continuing = 0;
                ctx->loop_state.target_label = NULL;

                // Execute finally block
                eval_stmt(stmt->as.try_stmt.finally_block, env, ctx);

                // If finally didn't throw/return/break/continue, restore previous state
                if (!ctx->return_state.is_returning && !ctx->exception_state.is_throwing &&
                    !ctx->loop_state.is_breaking && !ctx->loop_state.is_continuing) {
                    ctx->return_state.is_returning = was_returning;
                    ctx->return_state.return_value = saved_return;
                    ctx->exception_state.is_throwing = was_throwing;
                    ctx->exception_state.exception_value = saved_exception;
                    ctx->loop_state.is_breaking = was_breaking;
                    ctx->loop_state.is_continuing = was_continuing;
                    ctx->loop_state.target_label = saved_target_label;
                } else {
                    // Finally overrode the saved state (e.g. threw its own
                    // exception) - release the discarded values it owned
                    if (was_throwing) {
                        VALUE_RELEASE(saved_exception);
                    }
                    if (was_returning) {
                        VALUE_RELEASE(saved_return);
                    }
                    // The saved label is only owned when a break/continue
                    // was pending; otherwise it is not ours to free.
                    if ((was_breaking || was_continuing) && saved_target_label &&
                        saved_target_label != ctx->loop_state.target_label) {
                        free(saved_target_label);
                    }
                }
            }
            break;
        }

        case STMT_THROW: {
            // Evaluate the value to throw
            // Ownership is transferred to the context (no retain needed)
            // The value will survive unwinding as long as exception_state holds it
            ctx->exception_state.exception_value = eval_expr(stmt->as.throw_stmt.value, env, ctx);
            ctx->exception_state.is_throwing = 1;

            // Push throw location onto stack trace
            call_stack_push_line(&ctx->call_stack, "<throw>", stmt->line);
            break;
        }

        case STMT_SWITCH: {
            // Evaluate the switch expression
            Value switch_value = eval_expr(stmt->as.switch_stmt.expr, env, ctx);
            // Check for exception after evaluating switch expression
            if (ctx->exception_state.is_throwing) {
                VALUE_RELEASE(switch_value);
                break;
            }

            // Find matching case or default
            int matched_case = -1;
            int default_case = -1;

            for (int i = 0; i < stmt->as.switch_stmt.num_cases; i++) {
                if (stmt->as.switch_stmt.case_values[i] == NULL) {
                    // This is the default case
                    default_case = i;
                } else {
                    // Evaluate case value and compare
                    Value case_value = eval_expr(stmt->as.switch_stmt.case_values[i], env, ctx);
                    // Check for exception after evaluating case value
                    if (ctx->exception_state.is_throwing) {
                        VALUE_RELEASE(case_value);
                        VALUE_RELEASE(switch_value);
                        break;
                    }

                    if (values_equal_loose(switch_value, case_value)) {
                        VALUE_RELEASE(case_value);  // Release case value after comparison
                        matched_case = i;
                        break;
                    }
                    VALUE_RELEASE(case_value);  // Release case value after comparison
                }
            }
            // Check if we broke out of the loop due to an exception
            if (ctx->exception_state.is_throwing) {
                break;
            }

            // If no case matched, use default if available
            if (matched_case == -1 && default_case != -1) {
                matched_case = default_case;
            }

            // Execute from matched case onwards (fall-through behavior)
            if (matched_case != -1) {
                for (int i = matched_case; i < stmt->as.switch_stmt.num_cases; i++) {
                    eval_stmt(stmt->as.switch_stmt.case_bodies[i], env, ctx);

                    // Check for break, return, continue, or exception
                    if (ctx->loop_state.is_breaking) {
                        // A plain `break` ends the switch; `break label`
                        // propagates to the labeled enclosing loop.
                        if (ctx->loop_state.target_label == NULL) {
                            ctx->loop_state.is_breaking = 0;
                        }
                        break;
                    }
                    if (ctx->loop_state.is_continuing) {
                        // Continue propagates up to enclosing loop, exit switch
                        break;
                    }
                    if (ctx->return_state.is_returning || ctx->exception_state.is_throwing) {
                        break;
                    }
                }
            }

            VALUE_RELEASE(switch_value);  // Release switch value after switch completes
            break;
        }

        case STMT_DEFER: {
            // Push the deferred call onto the defer stack
            // It will be executed when the function returns (or exits with exception)
            defer_stack_push(&ctx->defer_stack, stmt->as.defer_stmt.call, env);
            break;
        }

        case STMT_IMPORT:
            // Import statements are handled by the module system during module loading
            // If we encounter one here, it's a no-op (module has already been loaded)
            break;

        case STMT_IMPORT_FFI:
            execute_import_ffi(stmt, ctx);
            break;

        case STMT_EXTERN_FN:
            execute_extern_fn(stmt, env, ctx);
            break;

        case STMT_EXPORT:
            // Export statements are handled by the module system during module loading
            // During normal execution, just execute the declaration if present
            if (stmt->as.export_stmt.is_declaration) {
                eval_stmt(stmt->as.export_stmt.declaration, env, ctx);
            }
            // Export lists and re-exports are no-ops during execution
            break;

        case STMT_TYPE_ALIAS: {
            // Create type alias definition
            TypeAlias *alias = hml_xmalloc(sizeof(TypeAlias));
            alias->name = hml_xstrdup(stmt->as.type_alias.name);
            alias->num_type_params = stmt->as.type_alias.num_type_params;

            // Copy type parameters
            if (alias->num_type_params > 0) {
                alias->type_params = hml_xmalloc(sizeof(char*) * alias->num_type_params);
                for (int i = 0; i < alias->num_type_params; i++) {
                    alias->type_params[i] = hml_xstrdup(stmt->as.type_alias.type_params[i]);
                }
            } else {
                alias->type_params = NULL;
            }

            // Store the aliased type (this is an AST pointer, don't free it)
            alias->aliased_type = stmt->as.type_alias.aliased_type;

            // Register the type alias
            register_type_alias(alias);
            break;
        }
    }
}

void eval_program(Stmt **stmts, int count, Environment *env, ExecutionContext *ctx) {
    for (int i = 0; i < count; i++) {
        eval_stmt(stmts[i], env, ctx);

        // Check for uncaught exception
        if (ctx->exception_state.is_throwing) {
            // Convert exception value to string for stderr output
            char *error_msg = value_to_string(ctx->exception_state.exception_value);
            fprintf(stderr, "Uncaught exception: %s\n", error_msg);
            free(error_msg);
            // Print stack trace with source context
            call_stack_print_with_source(&ctx->call_stack, get_current_source_code());
            // Clear stack for next execution (REPL mode)
            call_stack_free(&ctx->call_stack);
            // Release exception value before exiting
            VALUE_RELEASE(ctx->exception_state.exception_value);
            exit(1);
        }
    }

    // Execute any top-level defers at normal program end. Compiled programs
    // drain the remaining defer stack in hml_runtime_cleanup(); doing the
    // same here keeps `defer` usable for cleanup in top-level scripts.
    if (ctx->defer_stack.count > 0) {
        DeferStack pending = ctx->defer_stack;
        // Detach first so re-entrant pushes don't grow the stack being drained
        defer_stack_init(&ctx->defer_stack);
        defer_stack_execute(&pending, ctx);
        free(pending.calls);
        free(pending.envs);
        if (ctx->exception_state.is_throwing) {
            char *error_msg = value_to_string(ctx->exception_state.exception_value);
            fprintf(stderr, "Uncaught exception: %s\n", error_msg);
            free(error_msg);
            VALUE_RELEASE(ctx->exception_state.exception_value);
            ctx->exception_state.is_throwing = 0;
            exit(1);
        }
    }
}
