/*
 * Hemlock Runtime - Array Operations
 *
 * Array manipulation and higher-order functions:
 * - Basic: push, pop, shift, unshift, insert, remove
 * - Access: get, set, length, first, last, clear
 * - Search: find, contains
 * - Transform: slice, join, concat, reverse
 * - Higher-order: map, filter, reduce
 * - Typed arrays: validate and set element type constraints
 */

#include "hemlock_alloc.h"
#include "builtins_internal.h"
#include <stdatomic.h>

// Forward declaration from builtins.c
HmlValue hml_call_function(HmlValue fn, HmlValue *args, int num_args);

// ========== ARRAY OPERATIONS ==========

void hml_array_push(HmlValue arr, HmlValue val) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("push() requires array");
    }

    HmlArray *a = arr.as.as_array;
    if (atomic_load(&a->freed)) {
        hml_runtime_error("Cannot modify freed array");
    }

    // Check element type for typed arrays
    if (a->element_type != HML_VAL_NULL && val.type != a->element_type) {
        hml_runtime_error("Type mismatch in typed array - expected element of specific type");
    }

    // Grow if needed
    if (a->length >= a->capacity) {
        // SECURITY: Check for integer overflow before doubling capacity
        if (a->capacity > INT_MAX / 2) {
            hml_runtime_error("Array capacity overflow");
        }
        int new_cap = (a->capacity == 0) ? 8 : a->capacity * 2;
        HmlValue *new_elements = realloc(a->elements, new_cap * sizeof(HmlValue));
        if (!new_elements) {
            hml_runtime_error("Out of memory expanding array");
        }
        a->elements = new_elements;
        a->capacity = new_cap;
    }

    a->elements[a->length] = val;
    hml_retain(&a->elements[a->length]);
    a->length++;
}

HmlValue hml_array_get(HmlValue arr, HmlValue index) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("Index access requires array");
    }

    int idx = hml_to_i32(index);
    HmlArray *a = arr.as.as_array;

    if (idx < 0 || idx >= a->length) {
        hml_runtime_error_loc("Array index %d out of bounds (length %d)", idx, a->length);
    }

    HmlValue result = a->elements[idx];
    // OPTIMIZATION: Skip retain for primitive types
    hml_retain_if_needed(&result);
    return result;
}

void hml_array_set(HmlValue arr, HmlValue index, HmlValue val) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("Index assignment requires array");
    }

    int idx = hml_to_i32(index);
    HmlArray *a = arr.as.as_array;

    // Check element type for typed arrays (catchable, like push()).
    if (a->element_type != HML_VAL_NULL && val.type != a->element_type) {
        hml_runtime_error("Type mismatch in typed array - expected element of specific type");
    }

    if (idx < 0) {
        hml_runtime_error("Negative array index not supported");
    }

    // Extend array if needed, filling with nulls (match interpreter behavior)
    if (idx > a->length) {
        a->has_holes = 1;
    }
    while (idx >= a->length) {
        // Grow capacity if needed
        if (a->length >= a->capacity) {
            // SECURITY: Check for integer overflow before doubling capacity
            if (a->capacity > INT_MAX / 2) {
                hml_runtime_error("Array capacity overflow");
            }
            int new_cap = (a->capacity == 0) ? 8 : a->capacity * 2;
            HmlValue *new_elements = realloc(a->elements, new_cap * sizeof(HmlValue));
            if (!new_elements) {
                hml_runtime_error("Out of memory expanding array");
            }
            a->elements = new_elements;
            a->capacity = new_cap;
        }
        a->elements[a->length] = hml_val_null();
        a->length++;
    }

    // Retain new value FIRST to prevent use-after-free when old == new
    hml_retain(&val);
    hml_release(&a->elements[idx]);
    a->elements[idx] = val;
}

HmlValue hml_array_length(HmlValue arr) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        return hml_val_i32(0);
    }
    return hml_val_i32(arr.as.as_array->length);
}

HmlValue hml_array_pop(HmlValue arr) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("pop() requires array");
    }

    HmlArray *a = arr.as.as_array;
    if (a->length == 0) {
        return hml_val_null();
    }

    HmlValue result = a->elements[a->length - 1];
    // Don't release - we're transferring ownership
    a->length--;
    return result;
}

HmlValue hml_array_shift(HmlValue arr) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("shift() requires array");
    }

    HmlArray *a = arr.as.as_array;
    if (a->length == 0) {
        return hml_val_null();
    }

    HmlValue result = a->elements[0];
    // Shift elements left
    for (int i = 0; i < a->length - 1; i++) {
        a->elements[i] = a->elements[i + 1];
    }
    a->length--;
    return result;
}

void hml_array_unshift(HmlValue arr, HmlValue val) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("unshift() requires array");
    }

    HmlArray *a = arr.as.as_array;
    if (atomic_load(&a->freed)) {
        hml_runtime_error("Cannot modify freed array");
    }

    // Check element type for typed arrays
    if (a->element_type != HML_VAL_NULL && val.type != a->element_type) {
        hml_runtime_error("Type mismatch in typed array - expected element of specific type");
    }

    // Grow if needed
    if (a->length >= a->capacity) {
        // SECURITY: Check for integer overflow before doubling capacity
        if (a->capacity > INT_MAX / 2) {
            hml_runtime_error("Array capacity overflow");
        }
        int new_cap = (a->capacity == 0) ? 8 : a->capacity * 2;
        HmlValue *new_elements = realloc(a->elements, new_cap * sizeof(HmlValue));
        if (!new_elements) {
            hml_runtime_error("Out of memory expanding array");
        }
        a->elements = new_elements;
        a->capacity = new_cap;
    }

    // Shift elements right
    for (int i = a->length; i > 0; i--) {
        a->elements[i] = a->elements[i - 1];
    }

    a->elements[0] = val;
    hml_retain(&a->elements[0]);
    a->length++;
}

void hml_array_insert(HmlValue arr, HmlValue index, HmlValue val) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("insert() requires array");
    }

    int idx = hml_to_i32(index);
    HmlArray *a = arr.as.as_array;
    if (atomic_load(&a->freed)) {
        hml_runtime_error("Cannot modify freed array");
    }

    // Check element type for typed arrays
    if (a->element_type != HML_VAL_NULL && val.type != a->element_type) {
        hml_runtime_error("Type mismatch in typed array - expected element of specific type");
    }

    if (idx < 0 || idx > a->length) {
        hml_runtime_error("insert index %d out of bounds (length %d)", idx, a->length);
    }

    // Grow if needed
    if (a->length >= a->capacity) {
        // SECURITY: Check for integer overflow before doubling capacity
        if (a->capacity > INT_MAX / 2) {
            hml_runtime_error("Array capacity overflow");
        }
        int new_cap = (a->capacity == 0) ? 8 : a->capacity * 2;
        HmlValue *new_elements = realloc(a->elements, new_cap * sizeof(HmlValue));
        if (!new_elements) {
            hml_runtime_error("Out of memory expanding array");
        }
        a->elements = new_elements;
        a->capacity = new_cap;
    }

    // Shift elements right from idx
    for (int i = a->length; i > idx; i--) {
        a->elements[i] = a->elements[i - 1];
    }

    a->elements[idx] = val;
    hml_retain(&a->elements[idx]);
    a->length++;
}

HmlValue hml_array_remove(HmlValue arr, HmlValue index) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("remove() requires array");
    }

    int idx = hml_to_i32(index);
    HmlArray *a = arr.as.as_array;

    if (idx < 0 || idx >= a->length) {
        hml_runtime_error("remove index %d out of bounds (length %d)", idx, a->length);
    }

    HmlValue result = a->elements[idx];
    // Shift elements left
    for (int i = idx; i < a->length - 1; i++) {
        a->elements[i] = a->elements[i + 1];
    }
    a->length--;
    return result;
}

HmlValue hml_array_find(HmlValue arr, HmlValue val) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("find() requires array");
    }

    HmlArray *a = arr.as.as_array;
    for (int i = 0; i < a->length; i++) {
        if (hml_values_equal(a->elements[i], val)) {
            return hml_val_i32(i);
        }
    }
    return hml_val_i32(-1);
}

HmlValue hml_array_contains(HmlValue arr, HmlValue val) {
    HmlValue idx = hml_array_find(arr, val);
    return hml_val_bool(idx.as.as_i32 >= 0);
}

HmlValue hml_array_slice(HmlValue arr, HmlValue start, HmlValue end) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("slice() requires array");
    }

    HmlArray *a = arr.as.as_array;
    int s = hml_to_i32(start);
    int e = hml_to_i32(end);

    // Clamp values
    if (s < 0) s = 0;
    if (e > a->length) e = a->length;
    if (s > e) s = e;

    int new_len = e - s;
    HmlArray *result = hml_xmalloc(sizeof(HmlArray));
    result->ref_count = 1;
    result->length = new_len;
    result->capacity = (new_len > 0) ? new_len : 1;
    result->elements = hml_xmalloc(result->capacity * sizeof(HmlValue));
    result->element_type = HML_VAL_NULL;
    atomic_store(&result->freed, 0);  // Not freed
    result->has_holes = 0;
    hml_record_alloc(sizeof(HmlArray) + (size_t)result->capacity * sizeof(HmlValue));

    for (int i = 0; i < new_len; i++) {
        result->elements[i] = a->elements[s + i];
        hml_retain(&result->elements[i]);
    }

    HmlValue val;
    val.type = HML_VAL_ARRAY;
    val.as.as_array = result;
    return val;
}

HmlValue hml_array_join(HmlValue arr, HmlValue delimiter) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("join() requires array");
    }
    if (delimiter.type != HML_VAL_STRING) {
        hml_runtime_error("join() requires string delimiter");
    }

    HmlArray *a = arr.as.as_array;
    const char *delim = delimiter.as.as_string->data;
    int delim_len = delimiter.as.as_string->length;

    if (a->length == 0) {
        return hml_val_string("");
    }

    // Calculate total length
    int64_t total_len64 = 0;
    for (int i = 0; i < a->length; i++) {
        HmlValue str = hml_to_string(a->elements[i]);
        total_len64 += str.as.as_string->length;
        if (i < a->length - 1) {
            total_len64 += delim_len;
        }
        hml_release(&str);
    }
    if (total_len64 > INT_MAX - 1) {
        hml_runtime_error("join() result string too large");
    }
    int total_len = (int)total_len64;

    char *result = malloc(total_len + 1);
    if (!result) {
        hml_runtime_error("Out of memory in array join");
    }
    int pos = 0;
    for (int i = 0; i < a->length; i++) {
        HmlValue str = hml_to_string(a->elements[i]);
        memcpy(result + pos, str.as.as_string->data, str.as.as_string->length);
        pos += str.as.as_string->length;
        hml_release(&str);
        if (i < a->length - 1) {
            memcpy(result + pos, delim, delim_len);
            pos += delim_len;
        }
    }
    result[total_len] = '\0';

    return hml_val_string_owned(result, total_len, total_len + 1);
}

HmlValue hml_array_concat(HmlValue arr1, HmlValue arr2) {
    if (arr1.type != HML_VAL_ARRAY || !arr1.as.as_array) {
        hml_runtime_error("concat() requires array");
    }
    if (arr2.type != HML_VAL_ARRAY || !arr2.as.as_array) {
        hml_runtime_error("concat() requires array argument");
    }

    HmlArray *a1 = arr1.as.as_array;
    HmlArray *a2 = arr2.as.as_array;

    // Check for integer overflow in length sum
    if (a1->length > INT_MAX - a2->length) {
        hml_runtime_error("Array concat overflow: combined length exceeds maximum");
    }
    int new_len = a1->length + a2->length;

    HmlArray *result = malloc(sizeof(HmlArray));
    if (!result) {
        hml_runtime_error("Out of memory in array concat");
    }
    result->ref_count = 1;
    result->length = new_len;
    result->capacity = (new_len > 0) ? new_len : 1;
    result->elements = malloc(result->capacity * sizeof(HmlValue));
    if (!result->elements) {
        free(result);
        hml_runtime_error("Out of memory in array concat");
    }
    result->element_type = HML_VAL_NULL;
    atomic_store(&result->freed, 0);  // Not freed
    result->has_holes = 0;
    hml_record_alloc(sizeof(HmlArray) + (size_t)result->capacity * sizeof(HmlValue));

    for (int i = 0; i < a1->length; i++) {
        result->elements[i] = a1->elements[i];
        hml_retain(&result->elements[i]);
    }
    for (int i = 0; i < a2->length; i++) {
        result->elements[a1->length + i] = a2->elements[i];
        hml_retain(&result->elements[a1->length + i]);
    }

    HmlValue val;
    val.type = HML_VAL_ARRAY;
    val.as.as_array = result;
    return val;
}

void hml_array_reverse(HmlValue arr) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("reverse() requires array");
    }

    HmlArray *a = arr.as.as_array;
    for (int i = 0; i < a->length / 2; i++) {
        HmlValue tmp = a->elements[i];
        a->elements[i] = a->elements[a->length - 1 - i];
        a->elements[a->length - 1 - i] = tmp;
    }
}

HmlValue hml_array_first(HmlValue arr) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("first() requires array");
    }

    HmlArray *a = arr.as.as_array;
    if (a->length == 0) {
        return hml_val_null();
    }

    HmlValue result = a->elements[0];
    hml_retain(&result);
    return result;
}

HmlValue hml_array_last(HmlValue arr) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("last() requires array");
    }

    HmlArray *a = arr.as.as_array;
    if (a->length == 0) {
        return hml_val_null();
    }

    HmlValue result = a->elements[a->length - 1];
    hml_retain(&result);
    return result;
}

void hml_array_clear(HmlValue arr) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("clear() requires array");
    }

    HmlArray *a = arr.as.as_array;
    for (int i = 0; i < a->length; i++) {
        hml_release(&a->elements[i]);
    }
    a->length = 0;
}

void hml_array_reserve(HmlValue arr, HmlValue capacity) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("reserve() requires array");
    }

    int requested = hml_to_i32(capacity);
    if (requested < 0) {
        hml_runtime_error("reserve() capacity must be non-negative");
    }

    HmlArray *a = arr.as.as_array;
    if (requested > a->capacity) {
        if ((size_t)requested > SIZE_MAX / sizeof(HmlValue)) {
            hml_runtime_error("reserve() capacity too large");
        }
        HmlValue *new_elements = realloc(a->elements, (size_t)requested * sizeof(HmlValue));
        if (!new_elements) {
            hml_runtime_error("Out of memory in reserve()");
        }
        a->elements = new_elements;
        a->capacity = requested;
    }
}

// ========== TYPED ARRAY SUPPORT ==========

void hml_array_set_element_type(HmlValue arr, HmlValueType element_type) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("cannot set element type on non-array");
    }
    arr.as.as_array->element_type = element_type;
}

// Helper: Check if value type matches expected element type
static int hml_type_matches(HmlValue val, HmlValueType expected) {
    if (expected == HML_VAL_NULL) return 1;  // Untyped, accept anything
    return val.type == expected;
}

// Helper: Check if an HmlValueType is numeric
static int hml_is_numeric_type(HmlValueType type) {
    switch (type) {
        case HML_VAL_I8: case HML_VAL_I16: case HML_VAL_I32: case HML_VAL_I64:
        case HML_VAL_U8: case HML_VAL_U16: case HML_VAL_U32: case HML_VAL_U64:
        case HML_VAL_F32: case HML_VAL_F64:
            return 1;
        default:
            return 0;
    }
}

// Validate and set element type constraint on array
HmlValue hml_validate_typed_array(HmlValue arr, HmlValueType element_type) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("Expected array, got non-array");
    }

    HmlArray *a = arr.as.as_array;

    // If HML_VAL_NULL, it's an untyped array - no constraint
    if (element_type == HML_VAL_NULL) {
        return arr;
    }

    // Validate all existing elements match the type constraint,
    // coercing numeric elements to the target numeric type instead of rejecting them.
    for (int i = 0; i < a->length; i++) {
        if (!hml_type_matches(a->elements[i], element_type)) {
            // If both source and target are numeric, coerce the element
            if (hml_is_numeric(a->elements[i]) && hml_is_numeric_type(element_type)) {
                HmlValue converted = hml_convert_to_type(a->elements[i], element_type);
                hml_release(&a->elements[i]);
                a->elements[i] = converted;
                hml_retain(&a->elements[i]);
            } else {
                hml_runtime_error("Type mismatch in typed array - expected element of specific type");
            }
        }
    }

    // Set the element type constraint
    a->element_type = element_type;
    return arr;
}

// Validate each element of an array against a registered object/enum type.
// Mirrors interpreter behavior for `let arr: array<CustomType> = [...]`,
// in particular auto-filling optional fields with their default (or null).
HmlValue hml_validate_typed_array_object(HmlValue arr, const char *type_name) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("Expected array, got non-array");
    }
    if (!type_name) return arr;

    HmlArray *a = arr.as.as_array;
    for (int i = 0; i < a->length; i++) {
        a->elements[i] = hml_validate_object_type(a->elements[i], type_name);
    }
    return arr;
}

// ========== HIGHER-ORDER ARRAY FUNCTIONS ==========

HmlValue hml_array_map(HmlValue arr, HmlValue callback) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("map() requires array");
    }

    HmlArray *a = arr.as.as_array;
    HmlValue result = hml_val_array();

    for (int i = 0; i < a->length; i++) {
        HmlValue args[1] = { a->elements[i] };
        HmlValue mapped = hml_call_function(callback, args, 1);
        hml_array_push(result, mapped);
        hml_release(&mapped);
    }

    return result;
}

HmlValue hml_array_filter(HmlValue arr, HmlValue predicate) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("filter() requires array");
    }

    HmlArray *a = arr.as.as_array;
    HmlValue result = hml_val_array();

    for (int i = 0; i < a->length && a->elements != NULL; i++) {
        // Retain element before invoking user predicate so mutations or free(arr)
        // inside the predicate cannot cause UAF or NULL dereference.
        HmlValue elem = a->elements[i];
        hml_retain(&elem);
        HmlValue args[1] = { elem };
        HmlValue keep = hml_call_function(predicate, args, 1);
        if (hml_to_bool(keep)) {
            hml_array_push(result, elem);
        }
        hml_release(&keep);
        hml_release(&elem);
    }

    return result;
}

// has_initial distinguishes an explicit initial value from an absent one:
// `reduce(f, null)` passes null as a REAL initial accumulator (interpreter
// parity) - inferring absence from initial's null-ness conflated the two.
HmlValue hml_array_reduce_n(HmlValue arr, HmlValue reducer, HmlValue initial, int has_initial) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("reduce() requires array");
    }

    HmlArray *a = arr.as.as_array;

    // Handle empty array
    if (a->length == 0) {
        if (!has_initial) {
            hml_runtime_error("reduce() on empty array with no initial value");
        }
        hml_retain(&initial);
        return initial;
    }

    // Determine starting accumulator and index
    HmlValue acc;
    int start_idx;
    if (!has_initial) {
        // No initial value - use first element
        acc = a->elements[0];
        hml_retain(&acc);
        start_idx = 1;
    } else {
        acc = initial;
        hml_retain(&acc);
        start_idx = 0;
    }

    // Reduce
    for (int i = start_idx; i < a->length; i++) {
        HmlValue args[2] = { acc, a->elements[i] };
        HmlValue new_acc = hml_call_function(reducer, args, 2);
        hml_release(&acc);
        acc = new_acc;
    }

    return acc;
}

HmlValue hml_array_reduce(HmlValue arr, HmlValue reducer, HmlValue initial) {
    return hml_array_reduce_n(arr, reducer, initial, initial.type != HML_VAL_NULL);
}

HmlValue hml_array_every(HmlValue arr, HmlValue predicate) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("every() requires array");
    }

    HmlArray *a = arr.as.as_array;

    // Empty array returns true (vacuous truth)
    if (a->length == 0) {
        return hml_val_bool(1);
    }

    for (int i = 0; i < a->length; i++) {
        HmlValue args[2] = { a->elements[i], hml_val_i32(i) };
        HmlValue result = hml_call_function(predicate, args, 1);
        int is_true = hml_to_bool(result);
        hml_release(&result);
        if (!is_true) {
            return hml_val_bool(0);
        }
    }

    return hml_val_bool(1);
}

HmlValue hml_array_some(HmlValue arr, HmlValue predicate) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("some() requires array");
    }

    HmlArray *a = arr.as.as_array;

    // Empty array returns false
    if (a->length == 0) {
        return hml_val_bool(0);
    }

    for (int i = 0; i < a->length; i++) {
        HmlValue args[2] = { a->elements[i], hml_val_i32(i) };
        HmlValue result = hml_call_function(predicate, args, 1);
        int is_true = hml_to_bool(result);
        hml_release(&result);
        if (is_true) {
            return hml_val_bool(1);
        }
    }

    return hml_val_bool(0);
}

HmlValue hml_array_index_of(HmlValue arr, HmlValue value) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("indexOf() requires array");
    }

    HmlArray *a = arr.as.as_array;
    for (int i = 0; i < a->length; i++) {
        if (hml_values_equal(a->elements[i], value)) {
            return hml_val_i32(i);
        }
    }
    return hml_val_i32(-1);
}

HmlValue hml_array_last_index_of(HmlValue arr, HmlValue value) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("lastIndexOf() requires array");
    }

    HmlArray *a = arr.as.as_array;
    for (int i = a->length - 1; i >= 0; i--) {
        if (hml_values_equal(a->elements[i], value)) {
            return hml_val_i32(i);
        }
    }
    return hml_val_i32(-1);
}

HmlValue hml_array_find_index(HmlValue arr, HmlValue predicate) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("findIndex() requires array");
    }

    HmlArray *a = arr.as.as_array;
    for (int i = 0; i < a->length; i++) {
        HmlValue args[1] = { a->elements[i] };
        HmlValue result = hml_call_function(predicate, args, 1);
        if (hml_to_bool(result)) {
            hml_release(&result);
            return hml_val_i32(i);
        }
        hml_release(&result);
    }
    return hml_val_i32(-1);
}

HmlValue hml_array_flat(HmlValue arr) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("flat() requires array");
    }

    HmlArray *a = arr.as.as_array;
    HmlValue result = hml_val_array();

    for (int i = 0; i < a->length; i++) {
        if (a->elements[i].type == HML_VAL_ARRAY && a->elements[i].as.as_array) {
            HmlArray *inner = a->elements[i].as.as_array;
            for (int j = 0; j < inner->length; j++) {
                hml_array_push(result, inner->elements[j]);
            }
        } else {
            hml_array_push(result, a->elements[i]);
        }
    }

    return result;
}

// Merge sort comparator context
typedef struct {
    HmlValue comparator;
    int has_comparator;
    HmlArray *array;       // array being sorted, for the mid-sort resize/realloc check
    int expected_length;
    int expected_capacity;
    HmlValue *expected_elements;
} SortContext;

// Default comparison function for sorting
// Sign of a numeric sort key: integers compare exactly (u64 included),
// anything involving a float compares as double.
static int numeric_compare(HmlValue a, HmlValue b) {
    if (hml_is_float_type(a) || hml_is_float_type(b)) {
        double x = hml_val_to_double(a), y = hml_val_to_double(b);
        return (x < y) ? -1 : (x > y) ? 1 : 0;
    }
    __int128 x = (a.type == HML_VAL_U64) ? (__int128)a.as.as_u64 : (__int128)hml_val_to_int64(a);
    __int128 y = (b.type == HML_VAL_U64) ? (__int128)b.as.as_u64 : (__int128)hml_val_to_int64(b);
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

static int default_compare(HmlValue a, HmlValue b) {
    // Numbers of different types order by value ([3, 1.5, 2] -> [1.5, 2, 3])
    if (a.type != b.type && hml_is_numeric(a) && hml_is_numeric(b)) {
        return numeric_compare(a, b);
    }
    // Compare by type first
    if (a.type != b.type) {
        return (int)a.type - (int)b.type;
    }

    switch (a.type) {
        case HML_VAL_I8:  return (a.as.as_i8 < b.as.as_i8) ? -1 : (a.as.as_i8 > b.as.as_i8) ? 1 : 0;
        case HML_VAL_I16: return (a.as.as_i16 < b.as.as_i16) ? -1 : (a.as.as_i16 > b.as.as_i16) ? 1 : 0;
        case HML_VAL_I32: return (a.as.as_i32 < b.as.as_i32) ? -1 : (a.as.as_i32 > b.as.as_i32) ? 1 : 0;
        case HML_VAL_I64: return (a.as.as_i64 < b.as.as_i64) ? -1 : (a.as.as_i64 > b.as.as_i64) ? 1 : 0;
        case HML_VAL_U8:  return (a.as.as_u8 < b.as.as_u8) ? -1 : (a.as.as_u8 > b.as.as_u8) ? 1 : 0;
        case HML_VAL_U16: return (a.as.as_u16 < b.as.as_u16) ? -1 : (a.as.as_u16 > b.as.as_u16) ? 1 : 0;
        case HML_VAL_U32: return (a.as.as_u32 < b.as.as_u32) ? -1 : (a.as.as_u32 > b.as.as_u32) ? 1 : 0;
        case HML_VAL_U64: return (a.as.as_u64 < b.as.as_u64) ? -1 : (a.as.as_u64 > b.as.as_u64) ? 1 : 0;
        case HML_VAL_F32: return (a.as.as_f32 < b.as.as_f32) ? -1 : (a.as.as_f32 > b.as.as_f32) ? 1 : 0;
        case HML_VAL_F64: return (a.as.as_f64 < b.as.as_f64) ? -1 : (a.as.as_f64 > b.as.as_f64) ? 1 : 0;
        case HML_VAL_BOOL: return (int)a.as.as_bool - (int)b.as.as_bool;
        case HML_VAL_STRING:
            return strcmp(a.as.as_string->data, b.as.as_string->data);
        default:
            return 0;  // Objects, arrays, etc. - no default ordering
    }
}

// Compare two values using either default or custom comparator.
//
// A comparator that resizes the array mid-sort would invalidate the element
// pointer the merge is walking, so that is rejected with a clear error rather
// than left as a use-after-free.
static int compare_values(HmlValue a, HmlValue b, SortContext *ctx) {
    if (!ctx->has_comparator) {
        return default_compare(a, b);
    }

    // Call user-provided comparator
    HmlValue args[2] = { a, b };
    HmlValue result = hml_call_function(ctx->comparator, args, 2);
    // Only the sign matters. `/` always yields a float, so comparators like
    // `(a - b) / 10` are common; truncating them to int would treat small
    // differences as equal (and large i64 results could flip sign).
    if (!hml_is_numeric(result)) {
        hml_release(&result);
        hml_runtime_error("sort() comparator must return a number");
    }
    int cmp = numeric_compare(result, hml_val_i32(0));
    hml_release(&result);

    if (ctx->array->length != ctx->expected_length ||
        ctx->array->capacity != ctx->expected_capacity ||
        ctx->array->elements != ctx->expected_elements) {
        hml_runtime_error("sort() comparator resized the array being sorted");
    }
    return cmp;
}

// Merge the adjacent sorted runs arr[lo..mid) and arr[mid..hi).
//
// The merged output is built in scratch[lo..hi) and only copied back over the
// array once the merge has completed. A comparator that throws longjmps out of
// this function, so leaving `arr` untouched until the very end is what keeps
// the array a valid permutation of its elements (no duplicated slots, so no
// reference-count corruption) when a sort is abandoned mid-flight.
static void merge_runs(HmlValue *arr, HmlValue *scratch, int lo, int mid, int hi,
                       SortContext *ctx) {
    // Fast path: the two runs are already in order, so nothing has to move.
    // This is what keeps an already-sorted array at O(n) comparisons overall.
    if (compare_values(arr[mid - 1], arr[mid], ctx) <= 0) {
        return;
    }

    int i = lo, j = mid, k = lo;
    while (i < mid && j < hi) {
        // `<= 0` takes from the left run on ties, which makes the sort stable.
        if (compare_values(arr[i], arr[j], ctx) <= 0) {
            scratch[k++] = arr[i++];
        } else {
            scratch[k++] = arr[j++];
        }
    }
    while (i < mid) scratch[k++] = arr[i++];
    while (j < hi)  scratch[k++] = arr[j++];

    memcpy(arr + lo, scratch + lo, (size_t)(hi - lo) * sizeof(HmlValue));
}

// Bottom-up merge sort: stable, O(n log n) comparisons on every input, and
// iterative so no input can blow the C stack. Replaces a Lomuto quicksort that
// degraded to O(n^2) time and O(n) recursion depth on sorted input.
//
// Note: a comparator that throws longjmps straight past this frame, so the
// scratch buffer is leaked on that path. hml_throw() does not unwind or run
// defers, so there is no cleanup hook to hang the free() on; the same is true
// of the result array in map()/filter(). The array itself stays intact, which
// is the property that matters for reference counting.
static void merge_sort(HmlValue *arr, int n, SortContext *ctx) {
    if ((size_t)n > SIZE_MAX / sizeof(HmlValue)) {
        hml_runtime_error("sort() array too large");
    }
    HmlValue *scratch = malloc((size_t)n * sizeof(HmlValue));
    if (!scratch) {
        hml_runtime_error("sort() failed to allocate scratch space for %d elements", n);
    }

    // `width` is 64-bit so the doubling cannot overflow for large `n`.
    for (long long width = 1; width < n; width *= 2) {
        for (long long lo = 0; lo + width < n; lo += 2 * width) {
            long long end = lo + 2 * width;
            merge_runs(arr, scratch, (int)lo, (int)(lo + width),
                       end < n ? (int)end : n, ctx);
        }
    }

    free(scratch);
}

void hml_array_sort(HmlValue arr, HmlValue comparator) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("sort() requires array");
    }

    HmlArray *a = arr.as.as_array;
    if (a->length <= 1) {
        return;  // Already sorted
    }

    SortContext ctx;
    ctx.comparator = comparator;
    ctx.has_comparator = (comparator.type == HML_VAL_FUNCTION);
    ctx.array = a;
    ctx.expected_length = a->length;
    ctx.expected_capacity = a->capacity;
    ctx.expected_elements = a->elements;

    int n = a->length;
    if ((size_t)n > SIZE_MAX / sizeof(HmlValue)) {
        hml_runtime_error("sort() array too large");
    }

    // Sort a retained snapshot of the elements so comparator-side element
    // overwrites (e.g. arr[0] = "new") or reallocs cannot free values that
    // merge_sort holds in its working buffers.
    HmlValue *work = malloc((size_t)n * sizeof(HmlValue));
    if (!work) {
        hml_runtime_error("sort() failed to allocate working buffer for %d elements", n);
    }
    for (int i = 0; i < n; i++) {
        work[i] = a->elements[i];
        hml_retain(&work[i]);
    }

    merge_sort(work, n, &ctx);

    if (a->length != n || a->elements != ctx.expected_elements) {
        for (int i = 0; i < n; i++) hml_release(&work[i]);
        free(work);
        hml_runtime_error("sort() comparator resized the array being sorted");
    }

    // Transfer retained ownership from work[] into a->elements[], releasing old slots.
    for (int i = 0; i < n; i++) {
        HmlValue old = a->elements[i];
        a->elements[i] = work[i];
        hml_release(&old);
    }
    free(work);
}

void hml_array_fill(HmlValue arr, HmlValue value, HmlValue start, HmlValue end) {
    if (arr.type != HML_VAL_ARRAY || !arr.as.as_array) {
        hml_runtime_error("fill() requires array");
    }

    HmlArray *a = arr.as.as_array;

    // Get start and end indices
    int s = (start.type == HML_VAL_NULL) ? 0 : hml_to_i32(start);
    int e = (end.type == HML_VAL_NULL) ? a->length : hml_to_i32(end);

    // Handle negative indices (from end)
    if (s < 0) s = a->length + s;
    if (e < 0) e = a->length + e;

    // Clamp values
    if (s < 0) s = 0;
    if (e > a->length) e = a->length;
    if (s >= e) return;  // Nothing to fill

    // Check element type for typed arrays
    if (a->element_type != HML_VAL_NULL && value.type != a->element_type) {
        hml_runtime_error("Type mismatch in typed array - expected element of specific type");
    }

    // Fill the range
    for (int i = s; i < e; i++) {
        hml_retain(&value);
        HmlValue old = a->elements[i];
        a->elements[i] = value;
        hml_release(&old);
    }
}
