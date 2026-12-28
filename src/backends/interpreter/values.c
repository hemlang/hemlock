#include "hemlock_alloc.h"
#include "hemlock_compat.h"  // flockfile/funlockfile on Windows
#include "internal.h"
#include "shared/obj_shape.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <limits.h>
#include <math.h>

// ========== OBJECT POOL ==========
// Pre-allocate Object structs + FieldEntry arrays to avoid malloc/free overhead
// for short-lived objects (e.g., factory patterns that create objects in loops).
// Uses a free list for O(1) alloc/free, matching the environment pool pattern.

#define OBJ_POOL_SIZE HML_OBJECT_POOL_SIZE
#define OBJ_POOL_FIELDS_CAP HML_OBJECT_POOL_FIELDS_CAPACITY

typedef struct {
    Object objects[OBJ_POOL_SIZE];
    FieldEntry fields_storage[OBJ_POOL_SIZE][OBJ_POOL_FIELDS_CAP];
    int free_list[OBJ_POOL_SIZE];
    int free_count;
    pthread_mutex_t mutex;
} ObjectPool;

static ObjectPool obj_pool = {0};
static pthread_once_t obj_pool_once = PTHREAD_ONCE_INIT;

static void obj_pool_init_internal(void) {
    pthread_mutex_init(&obj_pool.mutex, NULL);
    for (int i = 0; i < OBJ_POOL_SIZE; i++) {
        obj_pool.free_list[i] = OBJ_POOL_SIZE - 1 - i;
    }
    obj_pool.free_count = OBJ_POOL_SIZE;
}

static void obj_pool_init(void) {
    pthread_once(&obj_pool_once, obj_pool_init_internal);
}

// Allocate an Object from the pool. Returns NULL if pool exhausted.
static Object* obj_pool_alloc(int initial_capacity) {
    if (initial_capacity > OBJ_POOL_FIELDS_CAP) return NULL;

    obj_pool_init();
    pthread_mutex_lock(&obj_pool.mutex);
    if (obj_pool.free_count > 0) {
        int idx = obj_pool.free_list[--obj_pool.free_count];
        pthread_mutex_unlock(&obj_pool.mutex);

        Object *obj = &obj_pool.objects[idx];
        obj->type_name = NULL;
        obj->fields = obj_pool.fields_storage[idx];
        obj->num_fields = 0;
        obj->capacity = OBJ_POOL_FIELDS_CAP;
        obj->ref_count = 1;
        atomic_store(&obj->freed, 0);
        obj->hash_table = NULL;
        obj->hash_capacity = 0;
        obj->is_pooled = 1;
        obj->shape = NULL;
        return obj;
    }
    pthread_mutex_unlock(&obj_pool.mutex);
    return NULL;
}

static int obj_is_pooled(Object *obj) {
    return obj >= &obj_pool.objects[0] && obj < &obj_pool.objects[OBJ_POOL_SIZE];
}

static void obj_pool_free(Object *obj) {
    if (!obj_is_pooled(obj)) return;
    int idx = (int)(obj - &obj_pool.objects[0]);

    // If fields were grown beyond pooled storage, free the grown array.
    // If fields is NULL (e.g., after builtin_free cleared it), free(NULL) is a safe noop.
    if (obj->fields != obj_pool.fields_storage[idx]) {
        free(obj->fields);
    }
    // Hash table is always heap-allocated (may be NULL after builtin_free)
    if (obj->hash_table) {
        free(obj->hash_table);
    }
    // Reset fields pointer back to pool storage for reuse
    obj->fields = obj_pool.fields_storage[idx];
    obj->hash_table = NULL;
    obj->is_pooled = 0;

    pthread_mutex_lock(&obj_pool.mutex);
    obj_pool.free_list[obj_pool.free_count++] = idx;
    pthread_mutex_unlock(&obj_pool.mutex);
}

// ========== FUNCTION POOL ==========
// Pre-allocate Function structs for closures created in hot loops.
// Param arrays are typically borrowed from the AST (borrows_ast_params=1),
// so only the struct itself needs pooling.

#define FN_POOL_SIZE HML_FUNCTION_POOL_SIZE

typedef struct {
    Function functions[FN_POOL_SIZE];
    int free_list[FN_POOL_SIZE];
    int free_count;
    pthread_mutex_t mutex;
} FunctionPool;

static FunctionPool fn_pool = {0};
static pthread_once_t fn_pool_once = PTHREAD_ONCE_INIT;

static void fn_pool_init_internal(void) {
    pthread_mutex_init(&fn_pool.mutex, NULL);
    for (int i = 0; i < FN_POOL_SIZE; i++) {
        fn_pool.free_list[i] = FN_POOL_SIZE - 1 - i;
    }
    fn_pool.free_count = FN_POOL_SIZE;
}

static void fn_pool_init(void) {
    pthread_once(&fn_pool_once, fn_pool_init_internal);
}

// Allocate a Function from the pool. Returns NULL if pool exhausted.
Function* fn_pool_alloc(void) {
    fn_pool_init();
    pthread_mutex_lock(&fn_pool.mutex);
    if (fn_pool.free_count > 0) {
        int idx = fn_pool.free_list[--fn_pool.free_count];
        pthread_mutex_unlock(&fn_pool.mutex);

        Function *fn = &fn_pool.functions[idx];
        memset(fn, 0, sizeof(Function));
        fn->ref_count = 1;
        fn->is_pooled = 1;
        return fn;
    }
    pthread_mutex_unlock(&fn_pool.mutex);
    return NULL;
}

static int fn_is_pooled(Function *fn) {
    return fn >= &fn_pool.functions[0] && fn < &fn_pool.functions[FN_POOL_SIZE];
}

static void fn_pool_return(Function *fn) {
    if (!fn_is_pooled(fn)) return;
    int idx = (int)(fn - &fn_pool.functions[0]);
    fn->is_pooled = 0;

    pthread_mutex_lock(&fn_pool.mutex);
    fn_pool.free_list[fn_pool.free_count++] = idx;
    pthread_mutex_unlock(&fn_pool.mutex);
}

// ========== OBJECT FIELD GROWTH ==========
// Handles growing fields for both pooled and heap objects.
// Pooled objects have fields pointing to static storage that cannot be realloc'd.

FieldEntry* object_grow_fields(Object *obj, int new_capacity) {
    object_unshare_shape(obj);
    if (obj->is_pooled && obj_is_pooled(obj)) {
        int idx = (int)(obj - &obj_pool.objects[0]);
        if (obj->fields == obj_pool.fields_storage[idx]) {
            // Fields still point to pool storage - must malloc + copy
            FieldEntry *new_fields = malloc(sizeof(FieldEntry) * new_capacity);
            if (!new_fields) return NULL;
            memcpy(new_fields, obj->fields, sizeof(FieldEntry) * obj->num_fields);
            obj->fields = new_fields;
            obj->capacity = new_capacity;
            return new_fields;
        }
    }
    // Fields are heap-allocated (or non-pooled object) - safe to realloc
    FieldEntry *new_fields = realloc(obj->fields, sizeof(FieldEntry) * new_capacity);
    if (!new_fields) return NULL;
    obj->fields = new_fields;
    obj->capacity = new_capacity;
    return new_fields;
}

// ========== FORWARD DECLARATIONS FOR CYCLE DETECTION ==========

// VisitedSet typedef is in internal.h
static void object_free_internal(Object *obj, VisitedSet *visited);
static void array_free_internal(Array *arr, VisitedSet *visited);

// ========== STRING OPERATIONS ==========

void string_free(String *str) {
    if (str) {
        free(str->data);
        free(str);
    }
}

void string_retain(String *str) {
    if (str) {
        __atomic_add_fetch(&str->ref_count, 1, __ATOMIC_SEQ_CST);
    }
}

void string_release(String *str) {
    if (str) {
        int old_count = __atomic_sub_fetch(&str->ref_count, 1, __ATOMIC_SEQ_CST);
        if (old_count == 0) {
            string_free(str);
        }
    }
}

String* string_new(const char *cstr) {
    int len = strlen(cstr);
    String *str = malloc(sizeof(String));
    if (!str) {
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    str->length = len;
    str->char_length = -1;  // Cache not yet computed
    str->capacity = len + 1;
    str->ref_count = 1;  // Start with 1 - caller owns the first reference
    str->data = malloc(str->capacity);
    if (!str->data) {
        free(str);
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    memcpy(str->data, cstr, len);
    str->data[len] = '\0';
    return str;
}

String* string_copy(String *str) {
    String *copy = malloc(sizeof(String));
    if (!copy) {
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    copy->length = str->length;
    copy->char_length = str->char_length;  // Copy cached value
    copy->capacity = str->capacity;
    copy->ref_count = 1;  // Start with 1 - caller owns the first reference
    copy->data = malloc(copy->capacity);
    if (!copy->data) {
        free(copy);
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    memcpy(copy->data, str->data, str->length + 1);
    return copy;
}

String* string_concat(String *a, String *b) {
    // SECURITY: Check for integer overflow before adding lengths
    if (a->length > INT_MAX - b->length) {
        fprintf(stderr, "Runtime error: String concatenation overflow - result too large\n");
        exit(1);
    }
    int new_len = a->length + b->length;
    String *result = malloc(sizeof(String));
    if (!result) {
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    result->length = new_len;
    result->char_length = -1;  // Cache invalidated after concatenation
    result->capacity = new_len + 1;
    result->ref_count = 1;  // Start with 1 - caller owns the first reference
    result->data = malloc(result->capacity);
    if (!result->data) {
        free(result);
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }

    memcpy(result->data, a->data, a->length);
    memcpy(result->data + a->length, b->data, b->length);
    result->data[new_len] = '\0';

    return result;
}

String* string_concat_many(String **strings, int count) {
    if (count == 0) {
        return string_new("");
    }
    if (count == 1) {
        return string_copy(strings[0]);
    }

    // Calculate total length in one pass with overflow checking
    int total_len = 0;
    for (int i = 0; i < count; i++) {
        // SECURITY: Check for integer overflow before adding lengths
        if (strings[i]->length > INT_MAX - total_len) {
            fprintf(stderr, "Runtime error: String concatenation overflow - result too large\n");
            exit(1);
        }
        total_len += strings[i]->length;
    }

    // Allocate result string
    String *result = malloc(sizeof(String));
    if (!result) {
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    result->length = total_len;
    result->char_length = -1;  // Cache invalidated after concatenation
    result->capacity = total_len + 1;
    result->ref_count = 1;  // Start with 1 - caller owns the first reference
    result->data = malloc(result->capacity);
    if (!result->data) {
        free(result);
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }

    // Copy all strings in one pass
    int offset = 0;
    for (int i = 0; i < count; i++) {
        memcpy(result->data + offset, strings[i]->data, strings[i]->length);
        offset += strings[i]->length;
    }
    result->data[total_len] = '\0';

    return result;
}

Value val_string(const char *str) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_STRING;
    v.as.as_string = string_new(str);
    return v;
}

Value val_string_take(char *data, int length, int capacity) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_STRING;
    String *str = malloc(sizeof(String));
    if (!str) {
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    str->data = data;
    str->length = length;
    str->char_length = -1;  // Cache not yet computed
    str->capacity = capacity;
    str->ref_count = 1;  // Start with 1 - caller owns the first reference
    v.as.as_string = str;
    return v;
}

Value val_rune(uint32_t codepoint) {
    if (codepoint > 0x10FFFF) {
        fprintf(stderr, "Runtime error: Invalid Unicode codepoint: 0x%X (max is 0x10FFFF)\n", codepoint);
        exit(1);
    }
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_RUNE;
    v.as.as_rune = codepoint;
    return v;
}

// ========== BUFFER OPERATIONS ==========

void buffer_free(Buffer *buf) {
    if (buf) {
        if (buf->parent) {
            // Zero-copy view: the root becomes freeable again once its last
            // view is gone, then release the parent instead of freeing data
            atomic_fetch_sub(&buf->parent->view_count, 1);
            buffer_release(buf->parent);
        } else {
            free(buf->data);
        }
        free(buf);
    }
}

void buffer_retain(Buffer *buf) {
    if (buf) {
        __atomic_add_fetch(&buf->ref_count, 1, __ATOMIC_SEQ_CST);
    }
}

void buffer_release(Buffer *buf) {
    if (!buf) return;
    int old_count = __atomic_sub_fetch(&buf->ref_count, 1, __ATOMIC_SEQ_CST);
    if (old_count == 0) {
        buffer_free(buf);
    }
}

Value val_buffer(int size) {
    if (size < 0) {
        fprintf(stderr, "Runtime error: buffer size must be positive\n");
        exit(1);
    }

    Buffer *buf = calloc(1, sizeof(Buffer));
    if (!buf) {
        return val_null();
    }
    // Zero-initialized for deterministic contents and parity with the
    // compiled runtime. size == 0 (internal callers: empty reads,
    // read_bytes(off, 0), deep copies of freed buffers) still gets a valid
    // 1-byte allocation so data is never NULL.
    buf->data = calloc(size > 0 ? size : 1, 1);
    if (buf->data == NULL) {
        free(buf);
        return val_null();
    }

    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_BUFFER;
    buf->length = size;
    buf->capacity = size;
    buf->ref_count = 1;  // Start with 1 - caller owns the first reference
    atomic_store(&buf->freed, 0);  // Not freed
    buf->parent = NULL;            // Not a view
    atomic_store(&buf->view_count, 0);
    v.as.as_buffer = buf;
    return v;
}

Value val_file(FileHandle *file) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_FILE;
    v.as.as_file = file;
    return v;
}

// ========== ARRAY OPERATIONS ==========

Array* array_new(void) {
    Array *arr = malloc(sizeof(Array));
    if (!arr) {
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    arr->capacity = HML_INITIAL_ARRAY_CAPACITY;
    arr->length = 0;
    arr->ref_count = 1;  // Start with 1 - caller owns the first reference
    arr->element_type = NULL;  // Untyped array
    atomic_store(&arr->freed, 0);  // Not freed
    arr->elements = malloc(sizeof(Value) * arr->capacity);
    if (!arr->elements) {
        free(arr);
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    return arr;
}

// Public API for array_free - handles circular references
void array_free(Array *arr) {
    if (!arr) return;

    // Create visited set for cycle detection
    VisitedSet *visited = visited_set_new();
    if (!visited) {
        fprintf(stderr, "Runtime error: Failed to allocate visited set for array_free\n");
        exit(1);
    }

    array_free_internal(arr, visited);
    visited_set_free(visited);
}

void array_retain(Array *arr) {
    if (arr) {
        __atomic_add_fetch(&arr->ref_count, 1, __ATOMIC_SEQ_CST);
    }
}

void array_release(Array *arr) {
    if (!arr) return;
    int old_count = __atomic_sub_fetch(&arr->ref_count, 1, __ATOMIC_SEQ_CST);
    if (old_count == 0) {
        array_free(arr);
    }
}

static void array_grow(Array *arr) {
    // SECURITY: Check for integer overflow before doubling capacity
    if (arr->capacity > INT_MAX / 2) {
        fprintf(stderr, "Runtime error: Array capacity overflow - array too large\n");
        exit(1);
    }
    int new_capacity = arr->capacity * 2;

    // Also check allocation size doesn't overflow
    if ((size_t)new_capacity > SIZE_MAX / sizeof(Value)) {
        fprintf(stderr, "Runtime error: Array allocation size overflow\n");
        exit(1);
    }

    Value *new_elements = realloc(arr->elements, sizeof(Value) * (size_t)new_capacity);
    if (!new_elements) {
        fprintf(stderr, "Runtime error: Memory allocation failed during array growth\n");
        exit(1);
    }
    arr->capacity = new_capacity;
    arr->elements = new_elements;
}

// Helper function to check if value matches array element type
static int array_element_type_matches(Array *arr, Value val) {
    if (!arr->element_type) {
        return 1;  // Untyped array, allow any value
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
            fprintf(stderr, "Runtime error: Unsupported array element type constraint\n");
            exit(1);
    }

    return type_matches;
}

static void check_array_element_type(Array *arr, Value val) {
    if (!array_element_type_matches(arr, val)) {
        fprintf(stderr, "Runtime error: Type mismatch in typed array - expected element of specific type\n");
        exit(1);
    }
}

void array_push(Array *arr, Value val) {
    // Fast path: untyped array with capacity available
    if (!arr->element_type && arr->length < arr->capacity) {
        VALUE_RETAIN(val);
        arr->elements[arr->length++] = val;
        return;
    }

    // Check type constraint for typed arrays
    check_array_element_type(arr, val);

    if (arr->length >= arr->capacity) {
        array_grow(arr);
    }
    // Retain value being stored in array (reference counting)
    VALUE_RETAIN(val);
    arr->elements[arr->length++] = val;
}

Value array_pop(Array *arr) {
    if (arr->length == 0) {
        return val_null();
    }
    return arr->elements[--arr->length];
}

Value array_get(Array *arr, int index, ExecutionContext *ctx) {
    if (index < 0 || index >= arr->length) {
        runtime_error(ctx, "Array index %d out of bounds (length %d)", index, arr->length);
        return val_null();  // Return null after error
    }
    return arr->elements[index];
}

void array_set(Array *arr, int index, Value val, ExecutionContext *ctx) {
    if (index < 0) {
        runtime_error(ctx, "Negative array index not supported");
        return;  // runtime_error does not unwind - writing elements[-1] corrupts the heap
    }

    // Fast path: in-bounds assignment to untyped array
    if (index < arr->length && !arr->element_type) {
        VALUE_RELEASE(arr->elements[index]);
        VALUE_RETAIN(val);
        arr->elements[index] = val;
        return;
    }

    // Check type constraint for typed arrays (catchable)
    if (!array_element_type_matches(arr, val)) {
        runtime_error(ctx, "Type mismatch in typed array - expected element of specific type");
        return;
    }

    // Extend array if needed, filling with nulls (the gap is untyped
    // padding, as in the compiled runtime - don't type-check it)
    while (index >= arr->length) {
        if (arr->length >= arr->capacity) {
            array_grow(arr);
        }
        arr->elements[arr->length++] = val_null();
    }

    // Release old value, retain new value (reference counting)
    VALUE_RELEASE(arr->elements[index]);
    VALUE_RETAIN(val);
    arr->elements[index] = val;
}

Value val_array(Array *arr) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_ARRAY;
    v.as.as_array = arr;
    return v;
}

// ========== FILE OPERATIONS ==========

void file_free(FileHandle *file) {
    if (file) {
        if (!__atomic_exchange_n(&file->closed, 1, __ATOMIC_ACQ_REL) && file->fp) {
            fclose(file->fp);
            file->fp = NULL;
        }
        if (file->path) free(file->path);
        if (file->mode) free(file->mode);
        free(file);
    }
}

void file_retain(FileHandle *file) {
    if (!file) return;
    __atomic_add_fetch(&file->ref_count, 1, __ATOMIC_SEQ_CST);
}

void file_release(FileHandle *file) {
    if (!file) return;
    if (__atomic_sub_fetch(&file->ref_count, 1, __ATOMIC_SEQ_CST) == 0) {
        file_free(file);
    }
}

// ========== OBJECT OPERATIONS ==========

// Public API for object_free - handles circular references
void object_free(Object *obj) {
    if (!obj) return;

    // Create visited set for cycle detection
    VisitedSet *visited = visited_set_new();
    if (!visited) {
        fprintf(stderr, "Runtime error: Failed to allocate visited set for object_free\n");
        exit(1);
    }

    object_free_internal(obj, visited);
    visited_set_free(visited);
}

void object_retain(Object *obj) {
    if (obj) {
        __atomic_add_fetch(&obj->ref_count, 1, __ATOMIC_SEQ_CST);
    }
}

void object_release(Object *obj) {
    if (!obj) return;
    int old_count = __atomic_sub_fetch(&obj->ref_count, 1, __ATOMIC_SEQ_CST);
    if (old_count == 0) {
        object_free(obj);
    }
}

// ========== FUNCTION OPERATIONS ==========

void function_free(Function *fn) {
    if (!fn) return;

    // Bound methods share param arrays with their original function, don't free them.
    // AST-borrowing functions point directly to AST data, don't free them either.
    if (!fn->is_bound && !fn->borrows_ast_params) {
        // Free parameter names
        if (fn->param_names) {
            for (int i = 0; i < fn->num_params; i++) {
                if (fn->param_names[i]) free(fn->param_names[i]);
            }
            free(fn->param_names);
        }

        // Free parameter types (these are copies created during EXPR_FUNCTION evaluation)
        if (fn->param_types) {
            for (int i = 0; i < fn->num_params; i++) {
                if (fn->param_types[i]) {
                    type_free(fn->param_types[i]);
                }
            }
            free(fn->param_types);
        }

        // Free rest parameter type
        if (fn->rest_param_type) {
            type_free(fn->rest_param_type);
        }

        // Free rest parameter name
        if (fn->rest_param) {
            free(fn->rest_param);
        }

        // Free return type (also a copy created during evaluation)
        if (fn->return_type) {
            type_free(fn->return_type);
        }

        // Free parameter defaults array (Expr* pointers are owned by AST, just free the array)
        if (fn->param_defaults) {
            free(fn->param_defaults);
        }

        // Free param_is_ref array
        if (fn->param_is_ref) {
            free(fn->param_is_ref);
        }

        // Free param_is_const array
        if (fn->param_is_const) {
            free(fn->param_is_const);
        }

        // Free pre-computed param hashes
        if (fn->param_hashes) {
            free(fn->param_hashes);
        }
    }

    // Release closure environment (reference counted)
    if (fn->closure_env) {
        env_release(fn->closure_env);
    }

    // Note: body (Stmt*) is not freed - owned by AST
    // Note: param_defaults (Expr**) expressions are not freed - owned by AST

    if (fn->is_pooled) {
        fn_pool_return(fn);
    } else {
        free(fn);
    }
}

void function_retain(Function *fn) {
    if (fn) {
        __atomic_add_fetch(&fn->ref_count, 1, __ATOMIC_SEQ_CST);
    }
}

void function_release(Function *fn) {
    if (fn) {
        int old_count = __atomic_sub_fetch(&fn->ref_count, 1, __ATOMIC_SEQ_CST);
        if (old_count == 0) {
            function_free(fn);
        }
    }
}

#include "shared/hash.h"
#define djb2_hash hml_hash_string

void object_unshare_shape(Object *obj) {
    if (!obj || !obj->shape) return;
    HmlObjShape *shape = obj->shape;
    for (int i = 0; i < obj->num_fields; i++) {
        obj->fields[i].name = hml_xstrdup(obj->fields[i].name);
    }
    if (obj->hash_table && obj->hash_capacity > 0) {
        size_t ht_bytes = sizeof(int) * (size_t)obj->hash_capacity;
        int *ht_copy = hml_xmalloc(ht_bytes);
        memcpy(ht_copy, obj->hash_table, ht_bytes);
        obj->hash_table = ht_copy;
    }
    obj->shape = NULL;
    hml_obj_shape_release(shape);
}

// Rebuild hash table with power-of-two capacity (load factor <= 0.7)
static void object_hash_rebuild(Object *obj) {
    object_unshare_shape(obj);
    int new_capacity = 16;
    while (new_capacity < obj->num_fields * 2 && new_capacity <= INT_MAX / 2) {
        new_capacity *= 2;
    }

    free(obj->hash_table);
    obj->hash_capacity = new_capacity;
    obj->hash_table = hml_xmalloc(sizeof(int) * (size_t)new_capacity);

    // Initialize all slots to -1 (empty)
    for (int i = 0; i < new_capacity; i++) {
        obj->hash_table[i] = -1;
    }

    // Rehash all existing fields (using unified field storage)
    int mask = new_capacity - 1;
    for (int i = 0; i < obj->num_fields; i++) {
        uint32_t hash = djb2_hash(obj->fields[i].name);
        int slot = (int)(hash & (uint32_t)mask);

        // Linear probing to find empty slot
        while (obj->hash_table[slot] != -1) {
            slot = (slot + 1) & mask;
        }
        obj->hash_table[slot] = i;
    }
}

void object_hash_build(Object *obj) {
    if (obj && obj->num_fields > 0) {
        object_hash_rebuild(obj);
    }
}

// Look up field index by name, returns -1 if not found
int object_lookup_field(Object *obj, const char *name) {
    if (obj->num_fields <= 0) {
        return -1;  // Empty object
    }

    // Fast path: hash table already built. Read-only — safe under
    // concurrent reads.
    if (obj->hash_table && obj->hash_capacity > 0) {
        int mask = obj->hash_capacity - 1;
        uint32_t hash = djb2_hash(name);
        int slot = (int)(hash & (uint32_t)mask);
        int start_slot = slot;

        // Linear probing (using unified field storage)
        while (obj->hash_table[slot] != -1) {
            int idx = obj->hash_table[slot];
            if (strcmp(obj->fields[idx].name, name) == 0) {
                return idx;  // Found
            }
            slot = (slot + 1) & mask;
            if (slot == start_slot) {
                break;  // Full circle, not found
            }
        }
        return -1;  // Not found
    }

    // No hash table: lock-free linear scan. Does NOT mutate obj, so it
    // is safe under concurrent reads. Deliberately does NOT lazily call
    // object_hash_rebuild() here: object literals / JSON reach readers
    // with hash_table == NULL, so N spawned task threads reading the
    // same shared object would all enter object_hash_rebuild() and race
    // on free(obj->hash_table)+malloc() — heap corruption surfacing as a
    // bogus "key not found" (then "X has no properties") deep in a
    // worker. This mirrors the 2.4.5 fix already applied to the compiled
    // runtime; the interpreter copy was missed. The hash table is still
    // built eagerly by the mutation path for the fast lookups above.
    for (int i = 0; i < obj->num_fields; i++) {
        if (strcmp(obj->fields[i].name, name) == 0) {
            return i;
        }
    }
    return -1;  // Not found
}

// Look up field index by name with pre-computed hash (for inline cache)
// Returns field index or -1 if not found
int object_lookup_field_with_hash(Object *obj, const char *name, uint32_t hash) {
    if (obj->num_fields <= 0) {
        return -1;  // Empty object
    }

    // Fast path: hash table already built. Read-only — safe under
    // concurrent reads.
    if (obj->hash_table && obj->hash_capacity > 0) {
        int mask = obj->hash_capacity - 1;
        int slot = (int)(hash & (uint32_t)mask);
        int start_slot = slot;

        // Linear probing (using unified field storage)
        while (obj->hash_table[slot] != -1) {
            int idx = obj->hash_table[slot];
            if (strcmp(obj->fields[idx].name, name) == 0) {
                return idx;  // Found
            }
            slot = (slot + 1) & mask;
            if (slot == start_slot) {
                break;  // Full circle, not found
            }
        }
        return -1;  // Not found
    }

    // No hash table: lock-free linear scan — see object_lookup_field()
    // for why we must NOT lazily object_hash_rebuild() on the read path
    // (concurrent-reader heap corruption; the 2.4.5 compiled-runtime fix
    // mirrored here).
    for (int i = 0; i < obj->num_fields; i++) {
        if (strcmp(obj->fields[i].name, name) == 0) {
            return i;
        }
    }
    return -1;  // Not found
}

// Validate that a cached field index is still valid for the given object and property
// Returns 1 if valid, 0 if cache is stale
int object_validate_ic(Object *obj, int cached_idx, const char *name) {
    // Check if index is in bounds and name matches (using unified field storage)
    if (cached_idx >= 0 && cached_idx < obj->num_fields) {
        return strcmp(obj->fields[cached_idx].name, name) == 0;
    }
    return 0;
}

// Insert a new field into the hash table (called after field is added to fields array)
// Grows the hash table if load factor is too high
// Returns the field index on success
int object_hash_insert(Object *obj, const char *name, int field_index) {
    object_unshare_shape(obj);
    // If no hash table yet, build it (includes the new field since it's already in fields array)
    if (!obj->hash_table || obj->hash_capacity == 0) {
        object_hash_rebuild(obj);
        return field_index;
    }

    // Check load factor: if > 0.7, rebuild with larger capacity
    // This maintains O(1) average lookup time
    if (obj->num_fields * 10 > obj->hash_capacity * 7) {
        object_hash_rebuild(obj);
        return field_index;
    }

    // Insert into existing hash table (power-of-two bitmask probing)
    int mask = obj->hash_capacity - 1;
    uint32_t hash = djb2_hash(name);
    int slot = (int)(hash & (uint32_t)mask);

    // Linear probing to find empty slot
    while (obj->hash_table[slot] != -1) {
        slot = (slot + 1) & mask;
    }
    obj->hash_table[slot] = field_index;

    return field_index;
}

Object* object_new(char *type_name, int initial_capacity) {
    // Try pool allocation for anonymous objects with small field counts
    if (!type_name && initial_capacity <= OBJ_POOL_FIELDS_CAP) {
        Object *obj = obj_pool_alloc(initial_capacity);
        if (obj) return obj;
    }

    Object *obj = malloc(sizeof(Object));
    if (!obj) {
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    obj->type_name = type_name ? strdup(type_name) : NULL;
    if (type_name && !obj->type_name) {
        free(obj);
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    // Unified field storage - single allocation for all fields (reduces fragmentation)
    obj->fields = malloc(sizeof(FieldEntry) * initial_capacity);
    if (!obj->fields) {
        free(obj->type_name);
        free(obj);
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    obj->num_fields = 0;
    obj->capacity = initial_capacity;
    obj->ref_count = 1;  // Start with 1 - caller owns the first reference
    atomic_store(&obj->freed, 0);  // Not freed

    // Hash table is built lazily on first lookup for efficiency
    obj->hash_table = NULL;
    obj->hash_capacity = 0;
    obj->is_pooled = 0;
    obj->shape = NULL;

    return obj;
}

Value val_object(Object *obj) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_OBJECT;
    v.as.as_object = obj;
    return v;
}

// ========== TASK OPERATIONS ==========

Task* task_new(int id, Function *function, Value *args, int num_args, Environment *env) {
    Task *task = malloc(sizeof(Task));
    if (!task) {
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    task->id = id;
    task->state = TASK_READY;
    task->function = function;
    function_retain(function);  // Retain function since task holds a reference
    task->args = args;
    task->num_args = num_args;
    task->result = val_null();
    task->joined = 0;
    task->env = env;
    // Note: Don't retain env - it's owned by the function which we already retained
    task->ctx = exec_context_new();
    task->waiting_on = NULL;
    task->thread = NULL;
    task->detached = 0;
    task->ref_count = 1;  // Start with 1 - caller owns the first reference
    task->name = NULL;
    task->source_file = NULL;

    // Initialize task mutex for thread-safe state access
    task->task_mutex = malloc(sizeof(pthread_mutex_t));
    if (!task->task_mutex) {
        free(task);
        fprintf(stderr, "Runtime error: Memory allocation failed for task mutex\n");
        exit(1);
    }
    pthread_mutex_init((pthread_mutex_t*)task->task_mutex, NULL);

    return task;
}

/*
 * An exception that reaches the top of a task body is handed to whoever
 * join()s the task. Nobody joins a detached task, or one whose handle was
 * dropped - `spawn(async fn() { ... });` as a statement - and until this
 * existed the exception went with it: the task died, the process carried on,
 * and nothing was written anywhere. That is how an undefined name inside a
 * spawned handler stayed invisible in production for weeks.
 *
 * Reporting at free time rather than at task exit is what makes it sound: by
 * then the task's last reference is gone, so no join() can still arrive to
 * claim the exception.
 */
static void task_report_uncaught(Task *task) {
    if (!task->ctx || !task->ctx->exception_state.is_throwing || task->joined) {
        return;
    }

    char *message = value_to_string(task->ctx->exception_state.exception_value);

    /*
     * The summary line is byte-identical to the compiled runtime's (see
     * task_report_uncaught in runtime/src/value.c). The location and stack
     * trace below it are interpreter-only detail, the same split that already
     * applies to a top-level uncaught exception: both backends print
     * "Uncaught exception: msg", only the interpreter follows it with a trace.
     *
     * One lock for the whole report so a concurrent writer cannot land
     * between the summary line and the trace.
     */
    flockfile(stderr);
    fprintf(stderr, "Uncaught exception in spawned task #%d", task->id);
    if (task->name) {
        fprintf(stderr, " '%s'", task->name);
    }
    fprintf(stderr, ": %s\n", message ? message : "");
    if (task->source_file && task->ctx->current_line > 0) {
        fprintf(stderr, "  at %s:%d\n", task->source_file, task->ctx->current_line);
    } else if (task->ctx->current_line > 0) {
        fprintf(stderr, "  at line %d\n", task->ctx->current_line);
    }
    /* No source text: the snippet printer only has the main file's source,
     * and a task's frames routinely come from other modules. */
    call_stack_print_with_source(&task->ctx->call_stack, NULL);
    funlockfile(stderr);

    free(message);

    /* Claim the exception value. join() moves it to the joiner and
     * exec_context_free() leaves it alone, so an unjoined task's exception is
     * ours to release. */
    VALUE_RELEASE(task->ctx->exception_state.exception_value);
    task->ctx->exception_state.is_throwing = 0;
    task->ctx->exception_state.exception_value = val_null();
}

void task_free(Task *task) {
    if (task) {
        task_report_uncaught(task);
        // Release function (reference counted)
        // This will indirectly release the environment since function owns it
        if (task->function) {
            function_release(task->function);
        }
        // Note: Don't release env - it's owned by the function
        if (task->args) {
            // Release each argument value before freeing the array
            for (int i = 0; i < task->num_args; i++) {
                value_release(task->args[i]);
            }
            free(task->args);
        }
        value_release(task->result);
        if (task->ctx) {
            exec_context_free(task->ctx);
        }
        if (task->thread) {
            // If the thread was never joined or detached (e.g. the caller
            // dropped its handle racing with the worker's auto-detach check),
            // detach it now so the pthread's resources are reclaimed.
            if (!task->joined && !task->detached) {
                pthread_detach(*(pthread_t*)task->thread);
            }
            free(task->thread);
        }
        if (task->task_mutex) {
            pthread_mutex_destroy((pthread_mutex_t*)task->task_mutex);
            free(task->task_mutex);
        }
        free(task->name);
        free(task->source_file);
        free(task);
    }
}

// Increment task reference count (thread-safe using atomic operations)
void task_retain(Task *task) {
    if (task) {
        __atomic_add_fetch(&task->ref_count, 1, __ATOMIC_SEQ_CST);
    }
}

// Decrement task reference count and free if it reaches 0 (thread-safe using atomic operations)
void task_release(Task *task) {
    if (task) {
        int old_count = __atomic_sub_fetch(&task->ref_count, 1, __ATOMIC_SEQ_CST);
        if (old_count == 0) {
            task_free(task);
        }
    }
}

Value val_task(Task *task) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_TASK;
    v.as.as_task = task;
    return v;
}

// ========== CHANNEL OPERATIONS ==========

static void channel_item_release(void *item) {
    value_release(*(Value *)item);
}

Channel* channel_new(int capacity) {
    Channel *ch = malloc(sizeof(Channel));
    if (ch) {
        ch->chan = hml_chan_new(capacity, sizeof(Value), channel_item_release);
        ch->ref_count = 1;  // Start with 1 - caller owns the first reference
    }
    if (!ch || !ch->chan) {
        free(ch);
        fprintf(stderr, "Runtime error: Memory allocation failed\n");
        exit(1);
    }
    return ch;
}

void channel_free(Channel *ch) {
    if (ch) {
        hml_chan_free(ch->chan);  // releases any values still queued
        free(ch);
    }
}

// Increment channel reference count (thread-safe using atomic operations)
void channel_retain(Channel *ch) {
    if (ch) {
        __atomic_add_fetch(&ch->ref_count, 1, __ATOMIC_SEQ_CST);
    }
}

// Decrement channel reference count and free if it reaches 0 (thread-safe using atomic operations)
void channel_release(Channel *ch) {
    if (ch) {
        int old_count = __atomic_sub_fetch(&ch->ref_count, 1, __ATOMIC_SEQ_CST);
        if (old_count == 0) {
            channel_free(ch);
        }
    }
}

Value val_channel(Channel *channel) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_CHANNEL;
    v.as.as_channel = channel;
    return v;
}

// ========== VALUE OPERATIONS ==========

Value val_i8(int8_t value) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_I8;
    v.as.as_i8 = value;
    return v;
}

Value val_i16(int16_t value) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_I16;
    v.as.as_i16 = value;
    return v;
}

Value val_i32(int32_t value) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_I32;
    v.as.as_i32 = value;
    return v;
}

Value val_i64(int64_t value) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_I64;
    v.as.as_i64 = value;
    return v;
}

Value val_u8(uint8_t value) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_U8;
    v.as.as_u8 = value;
    return v;
}

Value val_u16(uint16_t value) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_U16;
    v.as.as_u16 = value;
    return v;
}

Value val_u32(uint32_t value) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_U32;
    v.as.as_u32 = value;
    return v;
}

Value val_u64(uint64_t value) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_U64;
    v.as.as_u64 = value;
    return v;
}

Value val_f32(float value) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_F32;
    v.as.as_f32 = value;
    return v;
}

Value val_f64(double value) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_F64;
    v.as.as_f64 = value;
    return v;
}

Value val_int(int value) {
    return val_i32((int32_t)value);
}

Value val_float(double value) {
    return val_f64(value);
}

Value val_bool(int value) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_BOOL;
    v.as.as_bool = value ? 1 : 0;
    return v;
}

Value val_ptr(void *ptr) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_PTR;
    v.as.as_ptr = ptr;
    return v;
}

Value val_type(TypeKind kind) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_TYPE;
    v.as.as_type = kind;
    return v;
}

Value val_function(Function *fn) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_FUNCTION;
    v.as.as_function = fn;
    return v;
}

Value val_null(void) {
    Value v = {0};  // Zero-initialize entire struct
    v.type = VAL_NULL;
    return v;
}

// Arrays currently being printed/stringified on this thread, as a linked
// list of frames on the C stack. A self-referential array (`a.push(a)`)
// would otherwise recurse until the stack overflows; a back-reference
// prints as "[...]" instead.
typedef struct ArrayPrintFrame {
    const void *arr;
    const struct ArrayPrintFrame *prev;
} ArrayPrintFrame;

static __thread const ArrayPrintFrame *g_array_print_frames = NULL;

static int array_print_in_progress(const void *arr) {
    for (const ArrayPrintFrame *f = g_array_print_frames; f; f = f->prev) {
        if (f->arr == arr) return 1;
    }
    return 0;
}

void fprint_value(FILE *out, Value val) {
    switch (val.type) {
        case VAL_I8:
            fprintf(out, "%d", val.as.as_i8);
            break;
        case VAL_I16:
            fprintf(out, "%d", val.as.as_i16);
            break;
        case VAL_I32:
            fprintf(out, "%d", val.as.as_i32);
            break;
        case VAL_I64:
            fprintf(out, "%" PRId64, val.as.as_i64);
            break;
        case VAL_U8:
            fprintf(out, "%u", val.as.as_u8);
            break;
        case VAL_U16:
            fprintf(out, "%u", val.as.as_u16);
            break;
        case VAL_U32:
            fprintf(out, "%u", val.as.as_u32);
            break;
        case VAL_U64:
            fprintf(out, "%" PRIu64, val.as.as_u64);
            break;
        case VAL_F32:
            fprintf(out, "%g", val.as.as_f32);
            break;
        case VAL_F64:
            fprintf(out, "%g", val.as.as_f64);
            break;
        case VAL_BOOL:
            fprintf(out, "%s", val.as.as_bool ? "true" : "false");
            break;
        case VAL_STRING:
            fprintf(out, "%s", val.as.as_string->data);
            break;
        case VAL_RUNE: {
            // Print rune as character if printable, otherwise as U+XXXX
            uint32_t r = val.as.as_rune;
            if (r >= HML_ASCII_PRINTABLE_START && r < HML_ASCII_PRINTABLE_END) {
                fprintf(out, "'%c'", (char)r);
            } else {
                fprintf(out, "U+%04X", r);
            }
            break;
        }
        case VAL_PTR:
            fprintf(out, "%p", val.as.as_ptr);
            break;
        case VAL_BUFFER:
            fprintf(out, "<buffer %p length=%d capacity=%d>",
                   val.as.as_buffer->data,
                   val.as.as_buffer->length,
                   val.as.as_buffer->capacity);
            break;
        case VAL_ARRAY: {
            Array *arr = val.as.as_array;
            if (array_print_in_progress(arr)) {
                fprintf(out, "[...]");
                break;
            }
            ArrayPrintFrame frame = { arr, g_array_print_frames };
            g_array_print_frames = &frame;
            fprintf(out, "[");
            for (int i = 0; i < arr->length; i++) {
                if (i > 0) fprintf(out, ", ");
                fprint_value(out, arr->elements[i]);
            }
            fprintf(out, "]");
            g_array_print_frames = frame.prev;
            break;
        }
        case VAL_FILE: {
            FileHandle *file = val.as.as_file;
            if (file->closed) {
                fprintf(out, "<file (closed)>");
            } else {
                fprintf(out, "<file '%s' mode='%s'>", file->path, file->mode);
            }
            break;
        }
        case VAL_SOCKET: {
            SocketHandle *sock = val.as.as_socket;
            if (sock->closed) {
                fprintf(out, "<socket (closed)>");
            } else if (sock->address) {
                fprintf(out, "<socket %s:%d fd=%d%s>",
                       sock->address, sock->port, sock->fd,
                       sock->listening ? " listening" : "");
            } else {
                fprintf(out, "<socket fd=%d>", sock->fd);
            }
            break;
        }
        case VAL_WEBSOCKET: {
            WebSocketHandle *ws = val.as.as_websocket;
            if (ws->closed) {
                fprintf(out, "<websocket (closed)>");
            } else if (ws->is_server) {
                fprintf(out, "<websocket-server %s:%d>", ws->host ? ws->host : "0.0.0.0", ws->port);
            } else {
                fprintf(out, "<websocket %s>", ws->url ? ws->url : "?");
            }
            break;
        }
        case VAL_OBJECT:
            if (val.as.as_object->type_name) {
                fprintf(out, "<object:%s>", val.as.as_object->type_name);
            } else {
                fprintf(out, "<object>");
            }
            break;
        case VAL_TYPE:
            fprintf(out, "<type>");
            break;
        case VAL_BUILTIN_FN:
            fprintf(out, "<builtin function>");
            break;
        case VAL_FUNCTION:
            fprintf(out, "<function>");
            break;
        case VAL_FFI_FUNCTION:
            fprintf(out, "<ffi function>");
            break;
        case VAL_TASK:
            fprintf(out, "<task id=%d state=%d>", val.as.as_task->id, val.as.as_task->state);
            break;
        case VAL_CHANNEL:
            fprintf(out, "<channel capacity=%d count=%d%s>",
                   hml_chan_capacity(val.as.as_channel->chan),
                   hml_chan_count(val.as.as_channel->chan),
                   hml_chan_is_closed(val.as.as_channel->chan) ? " closed" : "");
            break;
        case VAL_REF:
            fprintf(out, "<ref>");
            break;
        case VAL_NULL:
            fprintf(out, "null");
            break;
    }
}

void print_value(Value val) {
    fprint_value(stdout, val);
}



static void format_float_for_string(char *buffer, size_t size, double value, int precision) {
    snprintf(buffer, size, precision == 9 ? "%.9g" : "%.15g", value);
    if (isfinite(value) && floor(value) == value &&
        !strchr(buffer, '.') && !strchr(buffer, 'e') && !strchr(buffer, 'E')) {
        size_t len = strlen(buffer);
        if (len + 2 < size) {
            buffer[len] = '.';
            buffer[len + 1] = '0';
            buffer[len + 2] = '\0';
        }
    }
}

// Convert value to string (caller must free the result)
char* value_to_string(Value val) {
    char buffer[1024];  // Temporary buffer for formatting

    switch (val.type) {
        case VAL_I8:
            snprintf(buffer, sizeof(buffer), "%d", val.as.as_i8);
            return hml_xstrdup(buffer);
        case VAL_I16:
            snprintf(buffer, sizeof(buffer), "%d", val.as.as_i16);
            return hml_xstrdup(buffer);
        case VAL_I32:
            snprintf(buffer, sizeof(buffer), "%d", val.as.as_i32);
            return hml_xstrdup(buffer);
        case VAL_I64:
            snprintf(buffer, sizeof(buffer), "%" PRId64, val.as.as_i64);
            return hml_xstrdup(buffer);
        case VAL_U8:
            snprintf(buffer, sizeof(buffer), "%u", val.as.as_u8);
            return hml_xstrdup(buffer);
        case VAL_U16:
            snprintf(buffer, sizeof(buffer), "%u", val.as.as_u16);
            return hml_xstrdup(buffer);
        case VAL_U32:
            snprintf(buffer, sizeof(buffer), "%u", val.as.as_u32);
            return hml_xstrdup(buffer);
        case VAL_U64:
            snprintf(buffer, sizeof(buffer), "%" PRIu64, val.as.as_u64);
            return hml_xstrdup(buffer);
        case VAL_F32:
            format_float_for_string(buffer, sizeof(buffer), val.as.as_f32, 9);
            return hml_xstrdup(buffer);
        case VAL_F64:
            format_float_for_string(buffer, sizeof(buffer), val.as.as_f64, 15);
            return hml_xstrdup(buffer);
        case VAL_BOOL:
            return hml_xstrdup(val.as.as_bool ? "true" : "false");
        case VAL_STRING:
            return hml_xstrdup(val.as.as_string->data);
        case VAL_RUNE: {
            // Convert rune to UTF-8 string
            uint32_t r = val.as.as_rune;
            char utf8[5] = {0};

            if (r < 0x80) {
                utf8[0] = (char)r;
            } else if (r < 0x800) {
                utf8[0] = 0xC0 | (r >> 6);
                utf8[1] = 0x80 | (r & 0x3F);
            } else if (r < 0x10000) {
                utf8[0] = 0xE0 | (r >> 12);
                utf8[1] = 0x80 | ((r >> 6) & 0x3F);
                utf8[2] = 0x80 | (r & 0x3F);
            } else {
                utf8[0] = 0xF0 | (r >> 18);
                utf8[1] = 0x80 | ((r >> 12) & 0x3F);
                utf8[2] = 0x80 | ((r >> 6) & 0x3F);
                utf8[3] = 0x80 | (r & 0x3F);
            }

            return hml_xstrdup(utf8);
        }
        case VAL_PTR:
            snprintf(buffer, sizeof(buffer), "%p", val.as.as_ptr);
            return hml_xstrdup(buffer);
        case VAL_BUFFER:
            snprintf(buffer, sizeof(buffer), "<buffer %p length=%d capacity=%d>",
                   val.as.as_buffer->data,
                   val.as.as_buffer->length,
                   val.as.as_buffer->capacity);
            return hml_xstrdup(buffer);
        case VAL_ARRAY: {
            // Simple array representation
            Array *arr = val.as.as_array;
            if (array_print_in_progress(arr)) {
                return hml_xstrdup("[...]");
            }
            ArrayPrintFrame frame = { arr, g_array_print_frames };
            g_array_print_frames = &frame;
            size_t total_len = 2;  // [ and ]
            char **parts = hml_xmalloc(sizeof(char*) * (arr->length > 0 ? arr->length : 1));
            size_t *part_lens = hml_xmalloc(sizeof(size_t) * (arr->length > 0 ? arr->length : 1));
            for (int i = 0; i < arr->length; i++) {
                parts[i] = value_to_string(arr->elements[i]);
                part_lens[i] = strlen(parts[i]);
                total_len += part_lens[i];
                if (i > 0) total_len += 2;  // ", "
            }
            g_array_print_frames = frame.prev;

            // SECURITY: Use memcpy with explicit position tracking instead of strcat
            char *result = hml_xmalloc(total_len + 1);
            size_t pos = 0;
            result[pos++] = '[';
            for (int i = 0; i < arr->length; i++) {
                if (i > 0) {
                    memcpy(result + pos, ", ", 2);
                    pos += 2;
                }
                memcpy(result + pos, parts[i], part_lens[i]);
                pos += part_lens[i];
                free(parts[i]);
            }
            result[pos++] = ']';
            result[pos] = '\0';
            free(parts);
            free(part_lens);
            return result;
        }
        case VAL_FILE: {
            FileHandle *file = val.as.as_file;
            if (file->closed) {
                return hml_xstrdup("<file (closed)>");
            } else {
                snprintf(buffer, sizeof(buffer), "<file '%s' mode='%s'>", file->path, file->mode);
                return hml_xstrdup(buffer);
            }
        }
        case VAL_SOCKET: {
            SocketHandle *sock = val.as.as_socket;
            if (sock->closed) {
                return hml_xstrdup("<socket (closed)>");
            } else if (sock->address) {
                snprintf(buffer, sizeof(buffer), "<socket %s:%d fd=%d%s>",
                       sock->address, sock->port, sock->fd,
                       sock->listening ? " listening" : "");
                return hml_xstrdup(buffer);
            } else {
                snprintf(buffer, sizeof(buffer), "<socket fd=%d>", sock->fd);
                return hml_xstrdup(buffer);
            }
        }
        case VAL_WEBSOCKET: {
            WebSocketHandle *ws = val.as.as_websocket;
            if (ws->closed) {
                return hml_xstrdup("<websocket (closed)>");
            } else if (ws->is_server) {
                snprintf(buffer, sizeof(buffer), "<websocket-server %s:%d>",
                       ws->host ? ws->host : "0.0.0.0", ws->port);
                return hml_xstrdup(buffer);
            } else {
                snprintf(buffer, sizeof(buffer), "<websocket %s>",
                       ws->url ? ws->url : "?");
                return hml_xstrdup(buffer);
            }
        }
        case VAL_OBJECT:
            if (val.as.as_object->type_name) {
                snprintf(buffer, sizeof(buffer), "<object:%s>", val.as.as_object->type_name);
                return hml_xstrdup(buffer);
            } else {
                return hml_xstrdup("<object>");
            }
        case VAL_TYPE:
            return hml_xstrdup("<type>");
        case VAL_BUILTIN_FN:
            return hml_xstrdup("<builtin function>");
        case VAL_FUNCTION:
            return hml_xstrdup("<function>");
        case VAL_FFI_FUNCTION:
            return hml_xstrdup("<ffi function>");
        case VAL_TASK:
            snprintf(buffer, sizeof(buffer), "<task %d>", val.as.as_task->id);
            return hml_xstrdup(buffer);
        case VAL_CHANNEL:
            snprintf(buffer, sizeof(buffer), "<channel capacity=%d count=%d%s>",
                   hml_chan_capacity(val.as.as_channel->chan),
                   hml_chan_count(val.as.as_channel->chan),
                   hml_chan_is_closed(val.as.as_channel->chan) ? " closed" : "");
            return hml_xstrdup(buffer);
        case VAL_REF:
            return hml_xstrdup("<ref>");
        case VAL_NULL:
            return hml_xstrdup("null");
    }

    return hml_xstrdup("<unknown>");
}

// ========== VALUE CLEANUP ==========

// ========== CYCLE DETECTION FOR DEALLOCATION ==========

// Shared VisitedSet implementation (declared in internal.h)
// Used by both values.c and environment.c for cycle detection
VisitedSet* visited_set_new(void) {
    VisitedSet *set = malloc(sizeof(VisitedSet));
    if (!set) return NULL;
    set->capacity = HML_INITIAL_VISITED_SET_CAPACITY;
    set->count = 0;
    set->pointers = malloc(sizeof(void*) * set->capacity);
    if (!set->pointers) {
        free(set);
        return NULL;
    }
    return set;
}

void visited_set_free(VisitedSet *set) {
    if (set) {
        free(set->pointers);
        free(set);
    }
}

int visited_set_contains(VisitedSet *set, void *ptr) {
    for (int i = 0; i < set->count; i++) {
        if (set->pointers[i] == ptr) {
            return 1;
        }
    }
    return 0;
}

void visited_set_add(VisitedSet *set, void *ptr) {
    if (set->count >= set->capacity) {
        // SECURITY: Check for integer overflow before doubling
        if (set->capacity > INT_MAX / 2) {
            fprintf(stderr, "Runtime error: Visited set capacity overflow\n");
            exit(1);
        }
        int new_capacity = set->capacity * 2;
        if ((size_t)new_capacity > SIZE_MAX / sizeof(void*)) {
            fprintf(stderr, "Runtime error: Visited set allocation overflow\n");
            exit(1);
        }
        void **new_pointers = realloc(set->pointers, sizeof(void*) * (size_t)new_capacity);
        if (!new_pointers) {
            fprintf(stderr, "Runtime error: Memory allocation failed during visited set growth\n");
            exit(1);
        }
        set->capacity = new_capacity;
        set->pointers = new_pointers;
    }
    set->pointers[set->count++] = ptr;
}

// Internal version of object_free with cycle detection
static void object_free_internal(Object *obj, VisitedSet *visited) {
    if (!obj) return;

    if (atomic_load(&obj->freed)) {
        // Object was manually freed via builtin_free().
        // Internal data (type_name, fields, hash_table) was
        // already freed there. Only free the struct wrapper itself.
        if (obj->is_pooled) {
            obj_pool_free(obj);
        } else {
            free(obj);
        }
        return;
    }

    // Check if already visited (cycle detected)
    if (visited_set_contains(visited, obj)) {
        return;  // Already freeing this object - skip to prevent infinite recursion
    }

    // Mark as visited
    visited_set_add(visited, obj);

    // Free object contents (using unified field storage)
    if (obj->type_name) free(obj->type_name);
    if (obj->shape) {
        for (int i = 0; i < obj->num_fields; i++) {
            value_release(obj->fields[i].value);
        }
        hml_obj_shape_release(obj->shape);
        obj->shape = NULL;
        obj->hash_table = NULL;
        obj->hash_capacity = 0;
    } else {
        for (int i = 0; i < obj->num_fields; i++) {
            free(obj->fields[i].name);
            // Release field values (decrements ref_counts)
            value_release(obj->fields[i].value);
        }
    }

    if (obj->is_pooled) {
        // Return to pool (pool handles fields_storage and hash_table cleanup)
        obj_pool_free(obj);
    } else {
        free(obj->fields);  // Single allocation for all fields
        if (obj->hash_table) free(obj->hash_table);
        free(obj);
    }
}

// Internal version of array cleanup with cycle detection
static void array_free_internal(Array *arr, VisitedSet *visited) {
    if (!arr) return;

    if (atomic_load(&arr->freed)) {
        // Array was manually freed via builtin_free().
        // Internal data (elements, element_type) was already freed there.
        // Only free the struct wrapper itself.
        free(arr);
        return;
    }

    // Check if already visited (cycle detected)
    if (visited_set_contains(visited, arr)) {
        return;  // Already freeing this array - skip to prevent infinite recursion
    }

    // Mark as visited
    visited_set_add(visited, arr);

    // Release each element (decrements ref_counts)
    for (int i = 0; i < arr->length; i++) {
        value_release(arr->elements[i]);
    }
    free(arr->elements);

    // Free element type annotation if present
    if (arr->element_type) {
        type_free(arr->element_type);
    }

    free(arr);
}

// Fast path check - most values don't need refcounting.
// Delegates to the VALUE_NEEDS_REFCOUNT macro (internal.h) so the macro fast
// path and the function-call path can never disagree about which types are
// refcounted — historical desyncs (VAL_SOCKET, VAL_WEBSOCKET missing from the
// macro) caused over-releases and use-after-free.
static inline int value_needs_refcount(ValueType type) {
    return VALUE_NEEDS_REFCOUNT(type);
}

// Public API - increment reference count for heap-allocated values
void value_retain(Value val) {
    // Fast path: skip primitives (i8-u64, f32, f64, bool, rune, ptr, null, etc.)
    if (!value_needs_refcount(val.type)) return;

    switch (val.type) {
        case VAL_STRING:
            if (val.as.as_string) {
                string_retain(val.as.as_string);
            }
            break;
        case VAL_BUFFER:
            if (val.as.as_buffer) {
                buffer_retain(val.as.as_buffer);
            }
            break;
        case VAL_ARRAY:
            if (val.as.as_array) {
                array_retain(val.as.as_array);
            }
            break;
        case VAL_OBJECT:
            if (val.as.as_object) {
                object_retain(val.as.as_object);
            }
            break;
        case VAL_FUNCTION:
            if (val.as.as_function) {
                function_retain(val.as.as_function);
            }
            break;
        case VAL_TASK:
            if (val.as.as_task) {
                task_retain(val.as.as_task);
            }
            break;
        case VAL_FILE:
            if (val.as.as_file) {
                file_retain(val.as.as_file);
            }
            break;
        case VAL_SOCKET:
            if (val.as.as_socket) {
                socket_retain(val.as.as_socket);
            }
            break;
        case VAL_WEBSOCKET:
            if (val.as.as_websocket) {
                websocket_retain(val.as.as_websocket);
            }
            break;
        case VAL_CHANNEL:
            if (val.as.as_channel) {
                channel_retain(val.as.as_channel);
            }
            break;
        case VAL_REF:
            if (val.as.as_ref) {
                __atomic_add_fetch(&val.as.as_ref->ref_count, 1, __ATOMIC_SEQ_CST);
            }
            break;
        // Other types don't need reference counting
        default:
            break;
    }
}

// Public API - decrement reference count and free if reaches 0
void value_release(Value val) {
    // Fast path: skip primitives (i8-u64, f32, f64, bool, rune, ptr, null, etc.)
    if (!value_needs_refcount(val.type)) return;

    switch (val.type) {
        case VAL_STRING:
            if (val.as.as_string) {
                string_release(val.as.as_string);
            }
            break;
        case VAL_BUFFER:
            if (val.as.as_buffer) {
                buffer_release(val.as.as_buffer);
            }
            break;
        case VAL_ARRAY:
            if (val.as.as_array) {
                array_release(val.as.as_array);
            }
            break;
        case VAL_OBJECT:
            if (val.as.as_object) {
                object_release(val.as.as_object);
            }
            break;
        case VAL_FUNCTION:
            if (val.as.as_function) {
                function_release(val.as.as_function);
            }
            break;
        case VAL_TASK:
            if (val.as.as_task) {
                task_release(val.as.as_task);
            }
            break;
        case VAL_FILE:
            if (val.as.as_file) {
                file_release(val.as.as_file);
            }
            break;
        case VAL_SOCKET:
            if (val.as.as_socket) {
                socket_release(val.as.as_socket);
            }
            break;
        case VAL_WEBSOCKET:
            if (val.as.as_websocket) {
                websocket_release(val.as.as_websocket);
            }
            break;
        case VAL_CHANNEL:
            if (val.as.as_channel) {
                channel_release(val.as.as_channel);
            }
            break;
        case VAL_REF:
            if (val.as.as_ref) {
                reference_free(val.as.as_ref);
            }
            break;
        // Other types don't need reference counting
        default:
            break;
    }
}

// ========== VALUE DEEP COPY (for thread isolation) ==========

// Deep copy a value for passing to spawned tasks
// This ensures tasks don't share mutable state with the parent thread
Value value_deep_copy(Value val) {
    Value result = {0};

    switch (val.type) {
        // Primitive types - just copy the value
        case VAL_I8:
        case VAL_I16:
        case VAL_I32:
        case VAL_I64:
        case VAL_U8:
        case VAL_U16:
        case VAL_U32:
        case VAL_U64:
        case VAL_F32:
        case VAL_F64:
        case VAL_BOOL:
        case VAL_RUNE:
        case VAL_NULL:
        case VAL_TYPE:
        case VAL_BUILTIN_FN:
            return val;  // Immutable, safe to share

        case VAL_STRING:
            if (val.as.as_string) {
                // Create a new string with copied data
                result.type = VAL_STRING;
                result.as.as_string = string_copy(val.as.as_string);
            } else {
                result = val_null();
            }
            break;

        case VAL_BUFFER:
            if (val.as.as_buffer) {
                Buffer *src = val.as.as_buffer;
                // A freed source has data == NULL and length == 0; the copy
                // degenerates to a valid empty buffer without touching data.
                result = val_buffer(src->length);
                if (result.type == VAL_BUFFER && src->length > 0) {
                    memcpy(result.as.as_buffer->data, src->data, src->length);
                }
            } else {
                result = val_null();
            }
            break;

        case VAL_ARRAY:
            if (val.as.as_array) {
                Array *src = val.as.as_array;
                Array *dst = array_new();
                // Copy element type if present
                if (src->element_type) {
                    dst->element_type = hml_xmalloc(sizeof(Type));
                    dst->element_type->kind = src->element_type->kind;
                    dst->element_type->type_name = src->element_type->type_name ? strdup(src->element_type->type_name) : NULL;
                    dst->element_type->element_type = NULL;  // Don't support nested typed arrays
                    dst->element_type->nullable = 0;
                    dst->element_type->compound_types = NULL;
                    dst->element_type->num_compound_types = 0;
                    dst->element_type->type_args = NULL;
                    dst->element_type->num_type_args = 0;
                    // Initialize function type fields to NULL
                    dst->element_type->fn_param_types = NULL;
                    dst->element_type->fn_param_names = NULL;
                    dst->element_type->fn_param_optional = NULL;
                    dst->element_type->fn_param_is_const = NULL;
                    dst->element_type->fn_num_params = 0;
                    dst->element_type->fn_rest_param_name = NULL;
                    dst->element_type->fn_rest_param_type = NULL;
                    dst->element_type->fn_return_type = NULL;
                    dst->element_type->fn_is_async = 0;
                }
                // Deep copy each element
                for (int i = 0; i < src->length; i++) {
                    Value elem_copy = value_deep_copy(src->elements[i]);
                    array_push(dst, elem_copy);
                    value_release(elem_copy);  // array_push retains
                }
                result.type = VAL_ARRAY;
                result.as.as_array = dst;
            } else {
                result = val_null();
            }
            break;

        case VAL_OBJECT:
            if (val.as.as_object) {
                Object *src = val.as.as_object;
                Object *dst = object_new(src->type_name, src->capacity);
                // Deep copy each field (using unified field storage)
                for (int i = 0; i < src->num_fields; i++) {
                    // Grow if needed - single realloc for unified storage
                    if (dst->num_fields >= dst->capacity) {
                        // SECURITY: Check for integer overflow before doubling
                        if (dst->capacity > INT_MAX / 2) {
                            fprintf(stderr, "Runtime error: Object field capacity overflow\n");
                            exit(1);
                        }
                        int new_capacity = dst->capacity * 2;
                        FieldEntry *new_fields = object_grow_fields(dst, new_capacity);
                        if (!new_fields) {
                            fprintf(stderr, "Runtime error: Memory allocation failed during object growth\n");
                            exit(1);
                        }
                    }
                    dst->fields[dst->num_fields].name = hml_xstrdup(src->fields[i].name);
                    // value_deep_copy returns an owned reference; storing it
                    // transfers ownership to the field (released in
                    // object_free), so no extra retain here.
                    dst->fields[dst->num_fields].value = value_deep_copy(src->fields[i].value);
                    dst->num_fields++;
                }
                result.type = VAL_OBJECT;
                result.as.as_object = dst;
            } else {
                result = val_null();
            }
            break;

        case VAL_PTR:
            // Share raw pointers by reference - the programmer is responsible
            // for synchronization, matching Hemlock's "unsafe is a feature" philosophy.
            // This enables FFI handles (e.g. WebSocket ptrs) inside objects passed to tasks.
            return val;

        case VAL_FILE:
            // File handles are OS resources - kernel handles concurrent access
            // Share by reference, retaining for the owned copy.
            if (val.as.as_file) {
                file_retain(val.as.as_file);
            }
            return val;

        case VAL_SOCKET:
            // Socket handles are OS resources - kernel handles concurrent access
            // We share by reference, but must retain: the copy is an owned
            // reference (task_free releases task arguments)
            if (val.as.as_socket) {
                socket_retain(val.as.as_socket);
            }
            return val;

        case VAL_WEBSOCKET:
            // WebSocket handles are OS resources - kernel handles concurrent access
            // We share by reference, but must retain: the copy is an owned
            // reference (task_free releases task arguments)
            if (val.as.as_websocket) {
                websocket_retain(val.as.as_websocket);
            }
            return val;

        case VAL_FUNCTION:
            // Functions are retained (shared) but their closure env is isolated
            // The spawn function will handle this specially
            if (val.as.as_function) {
                function_retain(val.as.as_function);
            }
            return val;

        case VAL_FFI_FUNCTION:
            // FFI functions are stateless, safe to share
            return val;

        case VAL_TASK:
            // Task handles are retained (shared) - they're used for coordination
            if (val.as.as_task) {
                task_retain(val.as.as_task);
            }
            return val;

        case VAL_CHANNEL:
            // Channels are retained (shared) - they're the communication mechanism
            if (val.as.as_channel) {
                channel_retain(val.as.as_channel);
            }
            return val;

        case VAL_REF:
            // References point to locations - need special handling
            // For now, don't allow refs to be deep copied across threads
            return val_null();
    }

    return result;
}

// Reference operations (for pass-by-reference parameters)

Reference* reference_new_variable(Environment *env, const char *name) {
    Reference *ref = hml_xmalloc(sizeof(Reference));
    ref->ref_type = REF_VARIABLE;
    ref->as.variable.env = env;
    ref->as.variable.name = hml_xstrdup(name);
    ref->ref_count = 1;
    env_retain(env);
    return ref;
}

Reference* reference_new_array_index(Array *array, int index) {
    Reference *ref = hml_xmalloc(sizeof(Reference));
    ref->ref_type = REF_ARRAY_INDEX;
    ref->as.array_index.array = array;
    ref->as.array_index.index = index;
    ref->ref_count = 1;
    array_retain(array);  // Use atomic retain
    return ref;
}

Reference* reference_new_object_property(Object *object, const char *property) {
    Reference *ref = malloc(sizeof(Reference));
    ref->ref_type = REF_OBJECT_PROPERTY;
    ref->as.object_property.object = object;
    ref->as.object_property.property = hml_xstrdup(property);
    ref->ref_count = 1;
    object_retain(object);  // Use atomic retain
    return ref;
}

void reference_free(Reference *ref) {
    if (!ref) return;
    int old_count = __atomic_sub_fetch(&ref->ref_count, 1, __ATOMIC_SEQ_CST);
    if (old_count > 0) return;

    switch (ref->ref_type) {
        case REF_VARIABLE:
            env_release(ref->as.variable.env);
            free(ref->as.variable.name);
            break;
        case REF_ARRAY_INDEX:
            array_release(ref->as.array_index.array);  // Use atomic release
            break;
        case REF_OBJECT_PROPERTY:
            object_release(ref->as.object_property.object);  // Use atomic release
            free(ref->as.object_property.property);
            break;
    }
    free(ref);
}

Value ref_deref(Reference *ref, ExecutionContext *ctx) {
    switch (ref->ref_type) {
        case REF_VARIABLE: {
            Value val = env_get(ref->as.variable.env, ref->as.variable.name, ctx);
            VALUE_RETAIN(val);
            return val;
        }
        case REF_ARRAY_INDEX: {
            Value val = array_get(ref->as.array_index.array, ref->as.array_index.index, ctx);
            VALUE_RETAIN(val);
            return val;
        }
        case REF_OBJECT_PROPERTY: {
            Object *obj = ref->as.object_property.object;
            int idx = object_lookup_field(obj, ref->as.object_property.property);
            if (idx < 0) {
                runtime_error(ctx, "Object has no property '%s'", ref->as.object_property.property);
                return val_null();
            }
            Value val = obj->fields[idx].value;
            VALUE_RETAIN(val);
            return val;
        }
    }
    return val_null();
}

void ref_assign(Reference *ref, Value value, ExecutionContext *ctx) {
    switch (ref->ref_type) {
        case REF_VARIABLE:
            env_set(ref->as.variable.env, ref->as.variable.name, value, ctx);
            break;
        case REF_ARRAY_INDEX:
            array_set(ref->as.array_index.array, ref->as.array_index.index, value, ctx);
            break;
        case REF_OBJECT_PROPERTY: {
            Object *obj = ref->as.object_property.object;
            int idx = object_lookup_field(obj, ref->as.object_property.property);
            if (idx >= 0) {
                VALUE_RELEASE(obj->fields[idx].value);
                VALUE_RETAIN(value);
                obj->fields[idx].value = value;
            } else {
                // Property doesn't exist - this shouldn't happen for refs
                // since we created the ref from an existing property
                runtime_error(ctx, "Object property '%s' no longer exists", ref->as.object_property.property);
            }
            break;
        }
    }
}

Value val_ref(Reference *ref) {
    Value v = {0};
    v.type = VAL_REF;
    v.as.as_ref = ref;
    return v;
}
