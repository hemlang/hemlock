#include "internal.h"
#include <stdarg.h>
#include <limits.h>

// ========== RUNTIME ERROR HELPER ==========

static Value throw_runtime_error(ExecutionContext *ctx, const char *format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    ctx->exception_state.exception_value = val_string(buffer);
    ctx->exception_state.is_throwing = 1;
    return val_null();
}

static Value throw_runtime_error_at(ExecutionContext *ctx, int line, const char *format, ...) {
    char buffer[512];
    char full_buffer[600];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    if (line > 0) {
        snprintf(full_buffer, sizeof(full_buffer), "[line %d] %s", line, buffer);
    } else {
        snprintf(full_buffer, sizeof(full_buffer), "%s", buffer);
    }

    ctx->exception_state.exception_value = val_string(full_buffer);
    ctx->exception_state.is_throwing = 1;
    return val_null();
}

// ========== FUNCTION CALL HELPER ==========

// Helper to call a function value with given arguments
static Value call_function_value(Value func, Value *args, int num_args, ExecutionContext *ctx) {
    if (func.type != VAL_FUNCTION) {
        return throw_runtime_error(ctx, "Callback must be a function");
    }

    Function *fn = func.as.as_function;

    // Check argument count
    if (num_args != fn->num_params) {
        return throw_runtime_error(ctx, "Callback expects %d arguments, got %d",
                fn->num_params, num_args);
    }

    // Create call environment with closure_env as parent
    Environment *call_env = env_new(fn->closure_env);

    // Bind parameters
    for (int i = 0; i < fn->num_params; i++) {
        Value arg_value = args[i];
        // Own a reference: convert_to_type consumes it on failure, and the
        // caller still releases args[i].
        VALUE_RETAIN(arg_value);

        // Type check if parameter has type annotation
        if (fn->param_types[i]) {
            arg_value = convert_to_type(arg_value, fn->param_types[i], call_env, ctx);
            if (ctx->exception_state.is_throwing) {
                VALUE_RELEASE(arg_value);
                env_release(call_env);
                return val_null();
            }
        }

        env_bind_fn_param(call_env, fn, i, arg_value);  // retains
        VALUE_RELEASE(arg_value);
        if (ctx->exception_state.is_throwing) {
            env_release(call_env);
            return val_null();
        }
    }

    // Execute body
    ctx->return_state.is_returning = 0;
    uint64_t budget_allocs_before = interp_tls_alloc_count;
    // Skip the body if binding a typed parameter threw
    if (!ctx->exception_state.is_throwing) {
        int saved_overflow_wrap = ctx->overflow_wrap;
        ctx->overflow_wrap = fn->overflow_wrap;
        eval_stmt(fn->body, call_env, ctx);
        ctx->overflow_wrap = saved_overflow_wrap;
    }

    // Get return value
    Value result = ctx->return_state.is_returning ? ctx->return_state.return_value : val_null();
    ctx->return_state.is_returning = 0;

    if (fn->budget_max_allocs >= 0 && !ctx->exception_state.is_throwing) {
        uint64_t used_allocs = interp_tls_alloc_count - budget_allocs_before;
        if (used_allocs > (uint64_t)fn->budget_max_allocs) {
            VALUE_RELEASE(result);
            result = val_null();
            runtime_error(ctx, "Allocation budget exceeded: used %llu allocations (max %lld)",
                          (unsigned long long)used_allocs, (long long)fn->budget_max_allocs);
        }
    }

    // Clean up
    env_release(call_env);

    return result;
}

// ========== ARRAY SORTING ==========

// Default ordering used by sort() when no comparator is supplied: values are
// ordered by type tag first, then by value within a type.
// Sign of a numeric sort key: integers compare exactly (u64 included),
// anything involving a float compares as double.
static int sort_numeric_compare(Value a, Value b) {
    if (is_float(a) || is_float(b)) {
        double x = value_to_float(a), y = value_to_float(b);
        return (x < y) ? -1 : (x > y) ? 1 : 0;
    }
    __int128 x = (a.type == VAL_U64) ? (__int128)a.as.as_u64 : (__int128)value_to_int64(a);
    __int128 y = (b.type == VAL_U64) ? (__int128)b.as.as_u64 : (__int128)value_to_int64(b);
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

static int sort_default_compare(Value a, Value b) {
    // Numbers of different types order by value ([3, 1.5, 2] -> [1.5, 2, 3])
    if (a.type != b.type && is_numeric(a) && is_numeric(b)) {
        return sort_numeric_compare(a, b);
    }
    if (a.type != b.type) {
        return (int)a.type - (int)b.type;
    }

    switch (a.type) {
        case VAL_I8:  return (a.as.as_i8 < b.as.as_i8) ? -1 : (a.as.as_i8 > b.as.as_i8) ? 1 : 0;
        case VAL_I16: return (a.as.as_i16 < b.as.as_i16) ? -1 : (a.as.as_i16 > b.as.as_i16) ? 1 : 0;
        case VAL_I32: return (a.as.as_i32 < b.as.as_i32) ? -1 : (a.as.as_i32 > b.as.as_i32) ? 1 : 0;
        case VAL_I64: return (a.as.as_i64 < b.as.as_i64) ? -1 : (a.as.as_i64 > b.as.as_i64) ? 1 : 0;
        case VAL_U8:  return (a.as.as_u8 < b.as.as_u8) ? -1 : (a.as.as_u8 > b.as.as_u8) ? 1 : 0;
        case VAL_U16: return (a.as.as_u16 < b.as.as_u16) ? -1 : (a.as.as_u16 > b.as.as_u16) ? 1 : 0;
        case VAL_U32: return (a.as.as_u32 < b.as.as_u32) ? -1 : (a.as.as_u32 > b.as.as_u32) ? 1 : 0;
        case VAL_U64: return (a.as.as_u64 < b.as.as_u64) ? -1 : (a.as.as_u64 > b.as.as_u64) ? 1 : 0;
        case VAL_F32: return (a.as.as_f32 < b.as.as_f32) ? -1 : (a.as.as_f32 > b.as.as_f32) ? 1 : 0;
        case VAL_F64: return (a.as.as_f64 < b.as.as_f64) ? -1 : (a.as.as_f64 > b.as.as_f64) ? 1 : 0;
        case VAL_BOOL: return (int)a.as.as_bool - (int)b.as.as_bool;
        case VAL_STRING: return strcmp(a.as.as_string->data, b.as.as_string->data);
        default: return 0;  // Objects, arrays, etc. - no default ordering
    }
}

// Compare two values with either the default ordering or a user comparator.
// Writes the result to *out and returns 1; returns 0 if the comparator threw.
//
// A comparator that resizes the array mid-sort would invalidate the element
// pointer the merge is walking, so that is rejected with a clear error rather
// than left as a use-after-free.
static int sort_compare(Value a, Value b, Value comparator, int has_comparator,
                        Array *arr, int expected_length, int expected_capacity,
                        Value *expected_elements, ExecutionContext *ctx, int *out) {
    if (!has_comparator) {
        *out = sort_default_compare(a, b);
        return 1;
    }

    Value cmp_args[2] = { a, b };
    Value cmp_result = call_function_value(comparator, cmp_args, 2, ctx);
    if (ctx->exception_state.is_throwing) {
        return 0;
    }
    // Only the sign matters. `/` always yields a float, so comparators like
    // `(a - b) / 10` are common; truncating them to int would treat small
    // differences as equal (and large i64 results could flip sign).
    if (!is_numeric(cmp_result)) {
        value_release(cmp_result);
        throw_runtime_error(ctx, "sort() comparator must return a number");
        return 0;
    }
    *out = sort_numeric_compare(cmp_result, val_i32(0));
    value_release(cmp_result);

    if (arr->length != expected_length ||
        arr->capacity != expected_capacity ||
        arr->elements != expected_elements) {
        throw_runtime_error(ctx, "sort() comparator resized the array being sorted");
        return 0;
    }
    return 1;
}

// Merge the adjacent sorted runs work[lo..mid) and work[mid..hi).
static int sort_merge_runs(Array *arr, Value *work, Value *scratch, int lo, int mid, int hi,
                           Value comparator, int has_comparator, int n, int expected_capacity,
                           Value *expected_elements, ExecutionContext *ctx) {
    int cmp;

    // Fast path: the two runs are already in order, so nothing has to move.
    // This is what keeps an already-sorted array at O(n) comparisons overall.
    if (!sort_compare(work[mid - 1], work[mid], comparator, has_comparator, arr, n, expected_capacity, expected_elements, ctx, &cmp)) {
        return 0;
    }
    if (cmp <= 0) {
        return 1;
    }

    int i = lo, j = mid, k = lo;
    while (i < mid && j < hi) {
        if (!sort_compare(work[i], work[j], comparator, has_comparator, arr, n, expected_capacity, expected_elements, ctx, &cmp)) {
            return 0;
        }
        // `<= 0` takes from the left run on ties, which makes the sort stable.
        if (cmp <= 0) {
            scratch[k++] = work[i++];
        } else {
            scratch[k++] = work[j++];
        }
    }
    while (i < mid) scratch[k++] = work[i++];
    while (j < hi)  scratch[k++] = work[j++];

    memcpy(work + lo, scratch + lo, (size_t)(hi - lo) * sizeof(Value));
    return 1;
}

// Sort an array in place with a stable bottom-up merge sort: O(n log n)
// comparisons on every input, and iterative so no input can exhaust the C
// stack. Returns 0 if the sort was abandoned (comparator threw, or scratch
// space could not be allocated), in which case ctx holds the exception.
static int array_merge_sort(Array *arr, Value comparator, int has_comparator,
                            ExecutionContext *ctx) {
    int n = arr->length;
    int expected_capacity = arr->capacity;
    Value *expected_elements = arr->elements;
    if ((size_t)n > SIZE_MAX / sizeof(Value)) {
        throw_runtime_error(ctx, "sort() array too large");
        return 0;
    }
    // Sort a retained snapshot of elements so comparator-side overwrites or
    // push+pop reallocs cannot cause UAF or element double-free.
    Value *work = malloc((size_t)n * sizeof(Value));
    Value *scratch = malloc((size_t)n * sizeof(Value));
    if (!work || !scratch) {
        free(work);
        free(scratch);
        throw_runtime_error(ctx, "sort() failed to allocate scratch space for %d elements", n);
        return 0;
    }
    for (int i = 0; i < n; i++) {
        work[i] = arr->elements[i];
        value_retain(work[i]);
    }

    // `width` is 64-bit so the doubling cannot overflow for large `n`.
    for (long long width = 1; width < n; width *= 2) {
        for (long long lo = 0; lo + width < n; lo += 2 * width) {
            long long end = lo + 2 * width;
            if (!sort_merge_runs(arr, work, scratch, (int)lo, (int)(lo + width),
                                 end < n ? (int)end : n, comparator, has_comparator,
                                 n, expected_capacity, expected_elements, ctx)) {
                for (int i = 0; i < n; i++) value_release(work[i]);
                free(work);
                free(scratch);
                return 0;
            }
        }
    }

    if (arr->length != n || arr->capacity != expected_capacity || arr->elements != expected_elements) {
        for (int i = 0; i < n; i++) value_release(work[i]);
        free(work);
        free(scratch);
        throw_runtime_error(ctx, "sort() comparator resized the array being sorted");
        return 0;
    }

    // Transfer retained ownership from work[] into arr->elements[], releasing old slots.
    for (int i = 0; i < n; i++) {
        Value old = arr->elements[i];
        arr->elements[i] = work[i];
        value_release(old);
    }

    free(work);
    free(scratch);
    return 1;
}

// ========== ARRAY METHOD HANDLING ==========

// Helper function to check if value matches array element type
static Value check_array_element_type_for_method(Array *arr, Value val, ExecutionContext *ctx) {
    if (!arr->element_type) {
        return val_null();  // Untyped array, allow any value
    }

    TypeKind expected = arr->element_type->kind;
    int type_matches = 0;

    switch (expected) {
        case TYPE_I8:   type_matches = (val.type == VAL_I8); break;
        case TYPE_I16:  type_matches = (val.type == VAL_I16); break;
        case TYPE_I32:  type_matches = (val.type == VAL_I32); break;
        case TYPE_I64:  type_matches = (val.type == VAL_I64); break;
        case TYPE_U8:   type_matches = (val.type == VAL_U8); break;
        case TYPE_U16:  type_matches = (val.type == VAL_U16); break;
        case TYPE_U32:  type_matches = (val.type == VAL_U32); break;
        case TYPE_U64:  type_matches = (val.type == VAL_U64); break;
        case TYPE_F32:  type_matches = (val.type == VAL_F32); break;
        case TYPE_F64:  type_matches = (val.type == VAL_F64); break;
        case TYPE_BOOL: type_matches = (val.type == VAL_BOOL); break;
        case TYPE_STRING: type_matches = (val.type == VAL_STRING); break;
        case TYPE_RUNE: type_matches = (val.type == VAL_RUNE); break;
        case TYPE_PTR:  type_matches = (val.type == VAL_PTR); break;
        case TYPE_BUFFER: type_matches = (val.type == VAL_BUFFER); break;
        default:
            return throw_runtime_error(ctx, "Unsupported array element type constraint");
    }

    if (!type_matches) {
        return throw_runtime_error(ctx, "Type mismatch in typed array - expected element of specific type");
    }

    return val_null();
}

// Helper: Compare two values for equality
int values_equal(Value a, Value b) {
    if (a.type != b.type) {
        return 0;
    }

    switch (a.type) {
        case VAL_I8: return a.as.as_i8 == b.as.as_i8;
        case VAL_I16: return a.as.as_i16 == b.as.as_i16;
        case VAL_I32: return a.as.as_i32 == b.as.as_i32;
        case VAL_I64: return a.as.as_i64 == b.as.as_i64;
        case VAL_U8: return a.as.as_u8 == b.as.as_u8;
        case VAL_U16: return a.as.as_u16 == b.as.as_u16;
        case VAL_U32: return a.as.as_u32 == b.as.as_u32;
        case VAL_U64: return a.as.as_u64 == b.as.as_u64;
        case VAL_F32: return a.as.as_f32 == b.as.as_f32;
        case VAL_F64: return a.as.as_f64 == b.as.as_f64;
        case VAL_BOOL: return a.as.as_bool == b.as.as_bool;
        case VAL_RUNE: return a.as.as_rune == b.as.as_rune;
        case VAL_STRING:
            return strcmp(a.as.as_string->data, b.as.as_string->data) == 0;
        case VAL_PTR: return a.as.as_ptr == b.as.as_ptr;
        case VAL_OBJECT: return a.as.as_object == b.as.as_object;
        case VAL_ARRAY: return a.as.as_array == b.as.as_array;
        // Remaining heap values compare by reference, matching ==
        case VAL_BUFFER: return a.as.as_buffer == b.as.as_buffer;
        case VAL_FUNCTION: return a.as.as_function == b.as.as_function;
        case VAL_BUILTIN_FN: return a.as.as_builtin_fn == b.as.as_builtin_fn;
        case VAL_FFI_FUNCTION: return a.as.as_ffi_function == b.as.as_ffi_function;
        case VAL_TASK: return a.as.as_task == b.as.as_task;
        case VAL_CHANNEL: return a.as.as_channel == b.as.as_channel;
        case VAL_FILE: return a.as.as_file == b.as.as_file;
        case VAL_SOCKET: return a.as.as_socket == b.as.as_socket;
        case VAL_WEBSOCKET: return a.as.as_websocket == b.as.as_websocket;
        case VAL_NULL: return 1;
        default: return 0;
    }
}

// Loose value equality with `==` operator semantics: numeric values compare
// across types (2 == 2.0), runes only equal runes, objects/arrays compare by
// reference, and a ptr holding NULL equals the null literal. Used by switch
// cases and match literal patterns, which the docs define in terms of value
// (==) equality.
int values_equal_loose(Value a, Value b) {
    // Pointers compare by address, so a NULL ptr only equals another NULL ptr.
    // Checked first so ptr operands never take the null path below.
    if (a.type == VAL_PTR && b.type == VAL_PTR) {
        return a.as.as_ptr == b.as.as_ptr;
    }
    // A ptr holding NULL equals the null literal, matching `==`.
    int a_null = (a.type == VAL_NULL) || (a.type == VAL_PTR && a.as.as_ptr == NULL);
    int b_null = (b.type == VAL_NULL) || (b.type == VAL_PTR && b.as.as_ptr == NULL);
    if (a_null || b_null) {
        return a_null && b_null;
    }
    if (is_numeric(a) && is_numeric(b)) {
        return value_to_float(a) == value_to_float(b);
    }
    if (a.type != b.type) {
        return 0;
    }
    return values_equal(a, b);
}

// In-place mutators (sort, reverse, fill) return the receiver itself so calls
// can be chained. The caller owns the returned value, so take a reference.
static Value array_method_return_self(Array *arr) {
    Value self = val_array(arr);
    value_retain(self);
    return self;
}

Value call_array_method(Array *arr, const char *method, Value *args, int num_args, int line, ExecutionContext *ctx) {
    // Fast dispatch by first character to reduce strcmp calls
    switch (method[0]) {
    case 'p':
        // push(value) - add element to end
        if (method[1] == 'u' && strcmp(method, "push") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "push() expects 1 argument");
            }
            // Catchable type check (array_push's own check exits the process)
            Value check_result = check_array_element_type_for_method(arr, args[0], ctx);
            if (ctx->exception_state.is_throwing) {
                return check_result;
            }
            array_push(arr, args[0]);
            return val_null();
        }
        // pop() - remove and return last element
        if (method[1] == 'o' && strcmp(method, "pop") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "pop() expects no arguments");
            }
            return array_pop(arr);
        }
        break;

    case 's':
        // some(predicate) - check if any element satisfies the predicate
        if (method[1] == 'o' && strcmp(method, "some") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "some() expects 1 argument (predicate function)");
            }
            if (args[0].type != VAL_FUNCTION) {
                return throw_runtime_error(ctx, "some() argument must be a function");
            }

            // Empty array returns false
            if (arr->length == 0) {
                return val_bool(0);
            }

            for (int i = 0; i < arr->length; i++) {
                Value callback_args[2];
                callback_args[0] = arr->elements[i];
                callback_args[1] = val_i32(i);

                Value result = call_function_value(args[0], callback_args, 1, ctx);
                if (ctx->exception_state.is_throwing) {
                    return val_null();
                }

                int is_true = value_is_truthy(result);
                value_release(result);
                if (is_true) {
                    return val_bool(1);
                }
            }
            return val_bool(0);
        }
        // sort(comparator?) - sort array in-place
        if (method[1] == 'o' && strcmp(method, "sort") == 0) {
            if (num_args > 1) {
                return throw_runtime_error(ctx, "sort() expects 0 or 1 argument (optional comparator function)");
            }
            if (num_args == 1 && args[0].type != VAL_FUNCTION) {
                return throw_runtime_error(ctx, "sort() argument must be a function");
            }

            if (arr->length > 1) {
                Value comparator = (num_args == 1) ? args[0] : val_null();
                if (!array_merge_sort(arr, comparator, num_args == 1, ctx)) {
                    return val_null();  // Comparator threw, or scratch allocation failed
                }
            }
            return array_method_return_self(arr);  // Sorted in place; returned for chaining
        }
        // serialize() - convert array to JSON string
        if (method[1] == 'e' && strcmp(method, "serialize") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "serialize() expects no arguments");
            }

            SerializeVisitedSet visited;
            serialize_visited_init(&visited);

            Value arr_val = val_array(arr);
            char *json = serialize_value(arr_val, &visited, ctx);

            serialize_visited_free(&visited);

            if (json == NULL) {
                // Exception was already thrown by serialize_value
                return val_null();
            }

            Value result = val_string(json);
            free(json);

            return result;
        }
        // shift() - remove and return first element
        if (method[1] == 'h' && strcmp(method, "shift") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "shift() expects no arguments");
            }
            if (arr->length == 0) {
                return val_null();
            }
            Value first = arr->elements[0];
            // Shift all elements left using memmove for efficiency
            if (arr->length > 1) {
                memmove(&arr->elements[0], &arr->elements[1],
                        (size_t)(arr->length - 1) * sizeof(Value));
            }
            arr->length--;
            return first;
        }
        // slice(start, end) - extract subarray (end is exclusive)
        if (method[1] == 'l' && strcmp(method, "slice") == 0) {
            if (num_args < 1 || num_args > 2) {
                return throw_runtime_error(ctx, "slice() expects 1-2 arguments (start[, end])");
            }
            if (!is_integer(args[0]) || (num_args == 2 && !is_integer(args[1]))) {
                return throw_runtime_error(ctx, "slice() arguments must be integers");
            }
            int32_t start = value_to_int(args[0]);
            int32_t end = (num_args == 2) ? value_to_int(args[1]) : arr->length;

            // Clamp bounds to valid range (Python/JS/Rust behavior)
            if (start < 0) start = 0;
            if (start > arr->length) start = arr->length;
            if (end < start) end = start;  // Empty slice if end < start
            if (end > arr->length) end = arr->length;

            Array *result = array_new();
            for (int i = start; i < end; i++) {
                array_push(result, arr->elements[i]);
            }
            return val_array(result);
        }
        break;

    case 'u':
        // unshift(value) - add element to beginning
        if (strcmp(method, "unshift") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "unshift() expects 1 argument");
            }
            // Check type constraint
            Value check_result = check_array_element_type_for_method(arr, args[0], ctx);
            if (ctx->exception_state.is_throwing) {
                return check_result;
            }

            if (arr->freed) {
                return throw_runtime_error(ctx, "Cannot modify freed array");
            }
            // Ensure capacity
            if (arr->length >= arr->capacity) {
                // SECURITY: Check for integer overflow before doubling
                if (arr->capacity > INT_MAX / 2) {
                    return throw_runtime_error(ctx, "Array capacity overflow");
                }
                int new_capacity = (arr->capacity == 0) ? 4 : arr->capacity * 2;
                Value *new_elements = realloc(arr->elements, sizeof(Value) * (size_t)new_capacity);
                if (!new_elements) {
                    return throw_runtime_error(ctx, "Memory allocation failed");
                }
                arr->capacity = new_capacity;
                arr->elements = new_elements;
            }
            // Shift all elements right using memmove for efficiency
            if (arr->length > 0) {
                memmove(&arr->elements[1], &arr->elements[0],
                        (size_t)arr->length * sizeof(Value));
            }
            value_retain(args[0]);
            arr->elements[0] = args[0];
            arr->length++;
            return val_null();
        }
        break;

    case 'i':
        // indexOf(value) - find first index of value, or -1 if not found
        if (method[1] == 'n' && strcmp(method, "indexOf") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "indexOf() expects 1 argument (value)");
            }
            for (int i = 0; i < arr->length; i++) {
                if (values_equal(arr->elements[i], args[0])) {
                    return val_i32(i);
                }
            }
            return val_i32(-1);
        }
        // insert(index, value) - insert element at index
        if (strcmp(method, "insert") == 0) {
            if (num_args != 2) {
                return throw_runtime_error(ctx, "insert() expects 2 arguments (index, value)");
            }
            if (!is_integer(args[0])) {
                return throw_runtime_error(ctx, "insert() index must be an integer");
            }
            int32_t index = value_to_int(args[0]);
            if (index < 0 || index > arr->length) {
                char error_msg[128];
                snprintf(error_msg, sizeof(error_msg), "insert index %d out of bounds (length %d)", index, arr->length);
                return throw_runtime_error(ctx, "%s", error_msg);
            }
            // Check type constraint
            Value check_result = check_array_element_type_for_method(arr, args[1], ctx);
            if (ctx->exception_state.is_throwing) {
                return check_result;
            }

            if (arr->freed) {
                return throw_runtime_error(ctx, "Cannot modify freed array");
            }
            // Ensure capacity
            if (arr->length >= arr->capacity) {
                // SECURITY: Check for integer overflow before doubling
                if (arr->capacity > INT_MAX / 2) {
                    return throw_runtime_error(ctx, "Array capacity overflow");
                }
                int new_capacity = (arr->capacity == 0) ? 4 : arr->capacity * 2;
                Value *new_elements = realloc(arr->elements, sizeof(Value) * (size_t)new_capacity);
                if (!new_elements) {
                    return throw_runtime_error(ctx, "Memory allocation failed");
                }
                arr->capacity = new_capacity;
                arr->elements = new_elements;
            }
            // Shift elements right from index using memmove for efficiency
            int num_to_move = arr->length - index;
            if (num_to_move > 0) {
                memmove(&arr->elements[index + 1], &arr->elements[index],
                        (size_t)num_to_move * sizeof(Value));
            }
            value_retain(args[1]);
            arr->elements[index] = args[1];
            arr->length++;
            return val_null();
        }
        break;

    case 'r':
        // remove(index) - remove and return element at index
        if (method[1] == 'e' && method[2] == 'm' && strcmp(method, "remove") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "remove() expects 1 argument (index)");
            }
            if (!is_integer(args[0])) {
                return throw_runtime_error(ctx, "remove() index must be an integer");
            }
            int32_t index = value_to_int(args[0]);
            if (index < 0 || index >= arr->length) {
                char error_msg[128];
                snprintf(error_msg, sizeof(error_msg), "remove index %d out of bounds (length %d)", index, arr->length);
                return throw_runtime_error(ctx, "%s", error_msg);
            }
            Value removed = arr->elements[index];
            // Shift elements left from index using memmove for efficiency
            int num_to_move = arr->length - index - 1;
            if (num_to_move > 0) {
                memmove(&arr->elements[index], &arr->elements[index + 1],
                        (size_t)num_to_move * sizeof(Value));
            }
            arr->length--;
            return removed;
        }
        // reverse() - reverse array in-place
        if (method[1] == 'e' && method[2] == 'v' && strcmp(method, "reverse") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "reverse() expects no arguments");
            }
            int left = 0;
            int right = arr->length - 1;
            while (left < right) {
                Value temp = arr->elements[left];
                arr->elements[left] = arr->elements[right];
                arr->elements[right] = temp;
                left++;
                right--;
            }
            return array_method_return_self(arr);  // Reversed in place; returned for chaining
        }
        // reduce(reducer, initial?) - accumulate values into single result
        if (method[1] == 'e' && method[2] == 'd' && strcmp(method, "reduce") == 0) {
            if (num_args < 1 || num_args > 2) {
                return throw_runtime_error(ctx, "reduce() expects 1 or 2 arguments (reducer function, optional initial value)");
            }
            if (args[0].type != VAL_FUNCTION) {
                return throw_runtime_error(ctx, "reduce() first argument must be a function");
            }

            // Empty array handling
            if (arr->length == 0) {
                if (num_args == 2) {
                    // Return initial value. Retain it: the caller releases
                    // every args[i] after the method returns, so returning
                    // it borrowed over-released heap-typed initial values.
                    value_retain(args[1]);
                    return args[1];
                } else {
                    return throw_runtime_error(ctx, "reduce() on empty array with no initial value");
                }
            }

            // Determine starting accumulator and index
            Value accumulator;
            int start_index;
            if (num_args == 2) {
                accumulator = args[1];
                value_retain(accumulator);
                start_index = 0;
            } else {
                accumulator = arr->elements[0];
                value_retain(accumulator);
                start_index = 1;
            }

            // Iterate and reduce
            for (int i = start_index; i < arr->length; i++) {
                // Prepare reducer arguments: (accumulator, element, index)
                Value reducer_args[3];
                reducer_args[0] = accumulator;
                reducer_args[1] = arr->elements[i];
                reducer_args[2] = val_i32(i);

                // Call the reducer function
                Value new_accumulator = call_function_value(args[0], reducer_args, 2, ctx);
                if (ctx->exception_state.is_throwing) {
                    value_release(accumulator);
                    return val_null();
                }

                // Update accumulator
                value_release(accumulator);
                accumulator = new_accumulator;
            }

            return accumulator;
        }
        // reserve(capacity) - pre-allocate capacity to avoid realloc cascades
        if (method[1] == 'e' && method[2] == 's' && strcmp(method, "reserve") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "reserve() expects 1 argument (capacity)");
            }
            if (!is_integer(args[0])) {
                return throw_runtime_error(ctx, "reserve() capacity must be an integer");
            }
            int32_t requested = value_to_int(args[0]);
            if (requested < 0) {
                return throw_runtime_error(ctx, "reserve() capacity must be non-negative");
            }
            if (requested > arr->capacity) {
                if ((size_t)requested > SIZE_MAX / sizeof(Value)) {
                    return throw_runtime_error(ctx, "reserve() capacity too large");
                }
                Value *new_elements = realloc(arr->elements, sizeof(Value) * (size_t)requested);
                if (!new_elements) {
                    return throw_runtime_error(ctx, "reserve() memory allocation failed");
                }
                arr->elements = new_elements;
                arr->capacity = requested;
            }
            return val_null();
        }
        break;

    case 'f':
        // fill(value, start?, end?) - fill array with value
        if (method[1] == 'i' && method[2] == 'l' && strcmp(method, "fill") == 0) {
            if (num_args < 1 || num_args > 3) {
                return throw_runtime_error(ctx, "fill() expects 1 to 3 arguments (value, optional start, optional end)");
            }

            // Get start and end indices
            int start = 0;
            int end = arr->length;

            if (num_args >= 2) {
                if (!is_integer(args[1])) {
                    return throw_runtime_error(ctx, "fill() start index must be an integer");
                }
                start = value_to_int(args[1]);
            }
            if (num_args >= 3) {
                if (!is_integer(args[2])) {
                    return throw_runtime_error(ctx, "fill() end index must be an integer");
                }
                end = value_to_int(args[2]);
            }

            // Handle negative indices (from end)
            if (start < 0) start = arr->length + start;
            if (end < 0) end = arr->length + end;

            // Clamp values
            if (start < 0) start = 0;
            if (end > arr->length) end = arr->length;
            if (start >= end) return array_method_return_self(arr);  // Nothing to fill

            // Check type constraint
            Value check_result = check_array_element_type_for_method(arr, args[0], ctx);
            if (ctx->exception_state.is_throwing) {
                return check_result;
            }

            // Fill the range
            for (int i = start; i < end; i++) {
                value_release(arr->elements[i]);
                arr->elements[i] = args[0];
                value_retain(args[0]);
            }
            return array_method_return_self(arr);  // Filled in place; returned for chaining
        }
        // find(value) - find first occurrence, return index or -1
        if (method[1] == 'i' && method[2] == 'n' && method[3] == 'd' && method[4] == '\0') {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "find() expects 1 argument (value)");
            }
            for (int i = 0; i < arr->length; i++) {
                if (values_equal(arr->elements[i], args[0])) {
                    return val_i32(i);
                }
            }
            return val_i32(-1);
        }
        // findIndex(predicate) - find index of first element matching predicate, or -1
        if (method[1] == 'i' && method[2] == 'n' && method[3] == 'd' && strcmp(method, "findIndex") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "findIndex() expects 1 argument (predicate function)");
            }
            if (args[0].type != VAL_FUNCTION) {
                return throw_runtime_error(ctx, "findIndex() argument must be a function");
            }

            for (int i = 0; i < arr->length; i++) {
                Value callback_args[2];
                callback_args[0] = arr->elements[i];
                callback_args[1] = val_i32(i);

                Value predicate_result = call_function_value(args[0], callback_args, 1, ctx);
                if (ctx->exception_state.is_throwing) {
                    return val_null();
                }

                if (value_is_truthy(predicate_result)) {
                    value_release(predicate_result);
                    return val_i32(i);
                }
                value_release(predicate_result);
            }
            return val_i32(-1);
        }
        // flat() - flatten one level of nested arrays
        if (method[1] == 'l' && strcmp(method, "flat") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "flat() expects no arguments");
            }

            Array *result = array_new();
            for (int i = 0; i < arr->length; i++) {
                if (arr->elements[i].type == VAL_ARRAY) {
                    Array *inner = arr->elements[i].as.as_array;
                    for (int j = 0; j < inner->length; j++) {
                        array_push(result, inner->elements[j]);
                    }
                } else {
                    array_push(result, arr->elements[i]);
                }
            }
            return val_array(result);
        }
        // filter(predicate) - keep elements where predicate returns true
        if (method[1] == 'i' && method[2] == 'l' && strcmp(method, "filter") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "filter() expects 1 argument (predicate function)");
            }
            if (args[0].type != VAL_FUNCTION) {
                return throw_runtime_error(ctx, "filter() argument must be a function");
            }

            Array *result = array_new();
            for (int i = 0; i < arr->length && arr->elements != NULL; i++) {
                // Retain element before invoking user predicate so mutations or free(arr)
                // inside the predicate cannot cause UAF or NULL dereference.
                Value elem = arr->elements[i];
                value_retain(elem);
                Value callback_args[2];
                callback_args[0] = elem;
                callback_args[1] = val_i32(i);

                // Call the predicate function
                Value predicate_result = call_function_value(args[0], callback_args, 1, ctx);
                if (ctx->exception_state.is_throwing) {
                    value_release(elem);
                    array_release(result);
                    return val_null();
                }

                // Check if predicate returned truthy value
                if (value_is_truthy(predicate_result)) {
                    array_push(result, elem);
                }

                value_release(predicate_result);
                value_release(elem);
            }
            return val_array(result);
        }
        // first() - get first element
        if (method[1] == 'i' && method[2] == 'r' && strcmp(method, "first") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "first() expects no arguments");
            }
            if (arr->length == 0) {
                return val_null();
            }
            // Retain: array still owns the element; caller takes its own reference
            Value first = arr->elements[0];
            VALUE_RETAIN(first);
            return first;
        }
        break;

    case 'c':
        // contains(value) - check if array contains value
        if (method[1] == 'o' && method[2] == 'n' && strcmp(method, "contains") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "contains() expects 1 argument (value)");
            }
            for (int i = 0; i < arr->length; i++) {
                if (values_equal(arr->elements[i], args[0])) {
                    return val_bool(1);
                }
            }
            return val_bool(0);
        }
        // concat(other) - concatenate arrays (returns new array)
        if (method[1] == 'o' && method[2] == 'n' && strcmp(method, "concat") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "concat() expects 1 argument (array)");
            }
            if (args[0].type != VAL_ARRAY) {
                return throw_runtime_error(ctx, "concat() argument must be an array");
            }
            Array *other = args[0].as.as_array;
            Array *result = array_new();

            // Copy elements from first array
            for (int i = 0; i < arr->length; i++) {
                array_push(result, arr->elements[i]);
            }
            // Copy elements from second array
            for (int i = 0; i < other->length; i++) {
                array_push(result, other->elements[i]);
            }
            return val_array(result);
        }
        // clear() - remove all elements
        if (method[1] == 'l' && strcmp(method, "clear") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "clear() expects no arguments");
            }
            // Release the elements the array owned, or they leak
            for (int i = 0; i < arr->length; i++) {
                VALUE_RELEASE(arr->elements[i]);
            }
            arr->length = 0;
            return val_null();
        }
        break;

    case 'j':
        // join(delimiter) - join array elements into string
        if (strcmp(method, "join") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "join() expects 1 argument (delimiter)");
            }
            if (args[0].type != VAL_STRING) {
                return throw_runtime_error(ctx, "join() delimiter must be a string");
            }
            String *delim = args[0].as.as_string;

            if (arr->length == 0) {
                return val_string("");
            }

            // Convert each element to string via value_to_string, which handles
            // every value type (including i64/u64, objects, arrays, nested).
            char **parts = malloc(sizeof(char*) * arr->length);
            size_t *part_lens = malloc(sizeof(size_t) * arr->length);
            if (!parts || !part_lens) {
                free(parts);
                free(part_lens);
                return throw_runtime_error(ctx, "Memory allocation failed in join()");
            }

            size_t total_len = 0;
            for (int i = 0; i < arr->length; i++) {
                parts[i] = value_to_string(arr->elements[i]);
                part_lens[i] = parts[i] ? strlen(parts[i]) : 0;
                size_t add = part_lens[i];
                if (i < arr->length - 1) {
                    if (add > (size_t)(INT_MAX - 1) - (size_t)delim->length) {
                        for (int k = 0; k <= i; k++) free(parts[k]);
                        free(parts);
                        free(part_lens);
                        return throw_runtime_error(ctx, "join() result string too large");
                    }
                    add += (size_t)delim->length;
                }
                if (total_len > (size_t)(INT_MAX - 1) - add) {
                    for (int k = 0; k <= i; k++) free(parts[k]);
                    free(parts);
                    free(part_lens);
                    return throw_runtime_error(ctx, "join() result string too large");
                }
                total_len += add;
            }

            char *result = malloc(total_len + 1);
            if (!result) {
                for (int i = 0; i < arr->length; i++) free(parts[i]);
                free(parts);
                free(part_lens);
                return throw_runtime_error(ctx, "Memory allocation failed in join()");
            }

            size_t pos = 0;
            for (int i = 0; i < arr->length; i++) {
                if (part_lens[i] > 0) {
                    memcpy(result + pos, parts[i], part_lens[i]);
                    pos += part_lens[i];
                }
                free(parts[i]);
                if (i < arr->length - 1) {
                    memcpy(result + pos, delim->data, delim->length);
                    pos += delim->length;
                }
            }
            result[pos] = '\0';
            free(parts);
            free(part_lens);

            return val_string_take(result, pos, total_len + 1);
        }
        break;

    case 'l':
        // lastIndexOf(value) - find last index of value, or -1 if not found
        if (method[1] == 'a' && method[2] == 's' && method[3] == 't' && method[4] == 'I' && strcmp(method, "lastIndexOf") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "lastIndexOf() expects 1 argument (value)");
            }
            for (int i = arr->length - 1; i >= 0; i--) {
                if (values_equal(arr->elements[i], args[0])) {
                    return val_i32(i);
                }
            }
            return val_i32(-1);
        }
        // last() - get last element
        if (strcmp(method, "last") == 0) {
            if (num_args != 0) {
                return throw_runtime_error(ctx, "last() expects no arguments");
            }
            if (arr->length == 0) {
                return val_null();
            }
            // Retain: array still owns the element; caller takes its own reference
            Value last = arr->elements[arr->length - 1];
            VALUE_RETAIN(last);
            return last;
        }
        break;

    case 'm':
        // map(callback) - transform each element, return new array
        if (strcmp(method, "map") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "map() expects 1 argument (callback function)");
            }
            if (args[0].type != VAL_FUNCTION) {
                return throw_runtime_error(ctx, "map() argument must be a function");
            }

            Array *result = array_new();
            for (int i = 0; i < arr->length; i++) {
                // Prepare callback arguments: (element, index)
                Value callback_args[2];
                callback_args[0] = arr->elements[i];
                callback_args[1] = val_i32(i);

                // Call the callback function
                Value mapped = call_function_value(args[0], callback_args, 1, ctx);
                if (ctx->exception_state.is_throwing) {
                    // Clean up and propagate exception
                    return val_null();
                }

                // Add result to output array
                array_push(result, mapped);
                value_release(mapped);  // array_push retains, so we can release
            }
            return val_array(result);
        }
        break;

    case 'e':
        // every(predicate) - check if all elements satisfy the predicate
        if (strcmp(method, "every") == 0) {
            if (num_args != 1) {
                return throw_runtime_error(ctx, "every() expects 1 argument (predicate function)");
            }
            if (args[0].type != VAL_FUNCTION) {
                return throw_runtime_error(ctx, "every() argument must be a function");
            }

            // Empty array returns true (vacuous truth)
            if (arr->length == 0) {
                return val_bool(1);
            }

            for (int i = 0; i < arr->length; i++) {
                Value callback_args[2];
                callback_args[0] = arr->elements[i];
                callback_args[1] = val_i32(i);

                Value result = call_function_value(args[0], callback_args, 1, ctx);
                if (ctx->exception_state.is_throwing) {
                    return val_null();
                }

                int is_true = value_is_truthy(result);
                value_release(result);
                if (!is_true) {
                    return val_bool(0);
                }
            }
            return val_bool(1);
        }
        break;

    default:
        break;
    }

    return throw_runtime_error_at(ctx, line, "Array has no method '%s'", method);
}
