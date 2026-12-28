/*
 * Hemlock Runtime Library - Object Builtins
 *
 * This file implements object-related operations:
 * - Object field get/set
 * - Object keys/values
 * - Hash table operations
 */

#include "hemlock_alloc.h"
#include "slab_alloc.h"
#include "builtins_internal.h"
#include "obj_shape.h"

// ========== OBJECT OPERATIONS ==========

// Materialize owned copies of field names & hash table before structural mutation.
static void hml_object_unshare_shape(HmlObject *obj) {
    if (!obj || !obj->shape) return;
    HmlObjShape *s = obj->shape;
    for (int i = 0; i < obj->num_fields; i++) {
        obj->fields[i].name = hml_xstrdup(obj->fields[i].name);
    }
    if (obj->hash_table && obj->hash_capacity > 0) {
        size_t ht_bytes = sizeof(int) * (size_t)obj->hash_capacity;
        int *ht_copy = hml_xmalloc(ht_bytes);
        memcpy(ht_copy, obj->hash_table, ht_bytes);
        obj->hash_table = ht_copy;
    } else {
        obj->hash_table = NULL;
        obj->hash_capacity = 0;
    }
    obj->shape = NULL;
    hml_obj_shape_release(s);
}

// DJB2 hash function - fast and good distribution for field names
static uint32_t djb2_hash(const char *str) {
    uint32_t hash = 5381;  // HML_DJB2_HASH_SEED
    int c;
    while ((c = *str++)) {
        hash = ((hash << 5) + hash) + c;  // hash * 33 + c
    }
    return hash;
}

// Rebuild hash table for object with power-of-two capacity (load factor <= 0.7)
static void object_hash_rebuild(HmlObject *obj) {
    if (obj->shape) hml_object_unshare_shape(obj);
    free(obj->hash_table);

    int new_capacity = 16;
    while (new_capacity < obj->num_fields * 2 && new_capacity <= INT_MAX / 2) {
        new_capacity *= 2;
    }
    obj->hash_table = hml_xmalloc(sizeof(int) * (size_t)new_capacity);
    obj->hash_capacity = new_capacity;

    for (int i = 0; i < new_capacity; i++) {
        obj->hash_table[i] = -1;
    }

    int mask = new_capacity - 1;
    for (int i = 0; i < obj->num_fields; i++) {
        uint32_t hash = djb2_hash(obj->fields[i].name);
        int slot = (int)(hash & (uint32_t)mask);

        while (obj->hash_table[slot] != -1) {
            slot = (slot + 1) & mask;
        }
        obj->hash_table[slot] = i;
    }
}

void hml_object_build_hash(HmlObject *obj) {
    if (obj && obj->num_fields > 0) {
        object_hash_rebuild(obj);
    }
}

// Amortized O(1) insertion into the object's hash table (rebuilds only when
// uninitialized or load factor exceeds 0.7).
static void object_hash_insert(HmlObject *obj, int field_idx) {
    if (!obj->hash_table || obj->hash_capacity <= 0 ||
        obj->num_fields * 10 > obj->hash_capacity * 7) {
        object_hash_rebuild(obj);
        return;
    }
    int mask = obj->hash_capacity - 1;
    uint32_t hash = djb2_hash(obj->fields[field_idx].name);
    int slot = (int)(hash & (uint32_t)mask);
    while (obj->hash_table[slot] != -1) {
        slot = (slot + 1) & mask;
    }
    obj->hash_table[slot] = field_idx;
}

// Look up field index by name, returns -1 if not found.
//
// THREAD SAFETY: this is a read-only operation and MUST NOT mutate
// `obj`. It used to lazily build the hash table here ("if no hash
// table, object_hash_rebuild(obj)"), which is a data race the moment
// the same object is read from more than one thread: JSON-parsed and
// some literal-constructed objects reach readers with hash_table ==
// NULL (see builtins_serialization.c "Lazy initialization"), so N
// concurrent obj[key] readers all enter the rebuild and race on
// free(obj->hash_table)+malloc — manifesting as "free(): double free
// / unaligned chunk" and SIGSEGV far from the cause. (Observed in a
// Hemlock HTTP server doing spawn-per-request: a shared parsed config
// object indexed concurrently by request-handler threads core-dumped
// the process every ~73 min.)
//
// Fix: when no hash table is present, fall back to a lock-free linear
// scan instead of building one. Pure concurrent reads of a shared
// object are then safe with zero locking. The hash table is still
// built eagerly by hml_object_set_field / hml_object_delete_field for
// the mutation path's own lookup speed; objects that are only ever
// read (the common shared-data case) just pay O(n) per lookup, which
// is fine — they're typically small, and correctness beats a micro-
// optimization that corrupts the heap.
static int object_lookup_field(HmlObject *obj, const char *name) {
    if (obj->num_fields <= 0) {
        return -1;  // Empty object
    }

    // Fast path: hash table already built (by set/delete/json_parse). Read-only.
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

    // No hash table: linear scan. Does NOT mutate obj, so safe under
    // concurrent reads. (Deliberately does not lazily build the hash
    // here — see the thread-safety note above.)
    for (int i = 0; i < obj->num_fields; i++) {
        if (strcmp(obj->fields[i].name, name) == 0) {
            return i;
        }
    }
    return -1;  // Not found
}

static int hml_file_get_property(HmlFileHandle *fh, const char *field, HmlValue *out) {
    if (strcmp(field, "path") == 0) {
        *out = hml_val_string(fh->path ? fh->path : "");
        return 1;
    }
    if (strcmp(field, "mode") == 0) {
        *out = hml_val_string(fh->mode ? fh->mode : "");
        return 1;
    }
    if (strcmp(field, "closed") == 0) {
        *out = hml_val_bool(fh->closed);
        return 1;
    }
    return 0;
}

HmlValue hml_object_get_field(HmlValue obj, const char *field) {
    if (obj.type == HML_VAL_FILE && obj.as.as_file) {
        HmlValue out;
        if (hml_file_get_property(obj.as.as_file, field, &out)) {
            return out;
        }
        return hml_val_null();
    }
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        hml_runtime_error("Property access requires object (trying to get '%s' from type %s)",
                field, hml_typeof_str(obj));
    }

    HmlObject *o = obj.as.as_object;
    int idx = object_lookup_field(o, field);
    if (idx >= 0) {
        HmlValue result = o->fields[idx].value;
        hml_retain(&result);
        return result;
    }

    return hml_val_null();  // Field not found
}

// Get field from object - throws error if field not found (for strict property access)
HmlValue hml_object_get_field_required(HmlValue obj, const char *field) {
    if (obj.type == HML_VAL_FILE && obj.as.as_file) {
        HmlValue out;
        if (hml_file_get_property(obj.as.as_file, field, &out)) {
            return out;
        }
        hml_runtime_error_loc("File has no property '%s'", field);
        return hml_val_null();
    }
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        hml_runtime_error("Property access requires object (trying to get '%s' from type %s)",
                field, hml_typeof_str(obj));
    }

    HmlObject *o = obj.as.as_object;
    int idx = object_lookup_field(o, field);
    if (idx >= 0) {
        HmlValue result = o->fields[idx].value;
        hml_retain(&result);
        return result;
    }

    hml_runtime_error_loc("Object has no field '%s' (use ?. for optional access)", field);
    return hml_val_null();  // Unreachable but needed for compiler
}

// Property access variant used by compiled `obj.prop` expressions: function
// fields are returned as bound methods so that extracting a method
// (let g = obj.method;) keeps 'self' referring to the source object, matching
// the interpreter's property access semantics.
HmlValue hml_object_get_field_bound(HmlValue obj, const char *field) {
    HmlValue result = hml_object_get_field_required(obj, field);
    if (result.type == HML_VAL_FUNCTION && result.as.as_function) {
        HmlValue bound = hml_function_bind_self(result, obj);
        hml_release(&result);
        return bound;
    }
    return result;
}

void hml_object_set_field(HmlValue obj, const char *field, HmlValue val) {
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        hml_runtime_error("Property assignment requires object");
    }

    HmlObject *o = obj.as.as_object;

    // Check if field exists using hash lookup
    int idx = object_lookup_field(o, field);
    if (idx >= 0) {
        hml_retain(&val);
        HmlValue old = o->fields[idx].value;
        o->fields[idx].value = val;
        hml_release(&old);
        return;
    }

    // Materialize private field names & hash table before adding a new field
    if (o->shape) {
        hml_object_unshare_shape(o);
    }

    // Add new field - grow storage if needed
    if (o->num_fields >= o->capacity) {
        // SECURITY: Check for integer overflow before doubling capacity
        if (o->capacity > INT_MAX / 2) {
            hml_runtime_error("Object field capacity overflow");
        }
        int new_cap = (o->capacity == 0) ? 4 : o->capacity * 2;
        HmlFieldEntry *new_fields;
        if (o->is_pooled && hml_obj_fields_in_pool_storage(o)) {
            // First growth out of the pool's inline storage — can't realloc pool
            // memory. Later growths are ordinary heap arrays and take realloc.
            new_fields = malloc(new_cap * sizeof(HmlFieldEntry));
            if (new_fields) {
                memcpy(new_fields, o->fields, o->num_fields * sizeof(HmlFieldEntry));
            }
        } else {
            new_fields = realloc(o->fields, new_cap * sizeof(HmlFieldEntry));
        }
        if (!new_fields) {
            hml_runtime_error("Out of memory expanding object fields");
        }
        o->fields = new_fields;
        o->capacity = new_cap;
    }

    int new_idx = o->num_fields;
    o->fields[new_idx].name = hml_slab_xstrdup(field);
    o->fields[new_idx].value = val;
    hml_retain(&o->fields[new_idx].value);
    o->num_fields++;

    // Amortized O(1) hash table insertion (avoids O(N^2) rebuild on every insert
    // while keeping the table eagerly populated for lock-free concurrent reads).
    object_hash_insert(o, new_idx);
}

int hml_object_has_field(HmlValue obj, const char *field) {
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        return 0;
    }

    HmlObject *o = obj.as.as_object;
    return object_lookup_field(o, field) >= 0;
}

// Delete a field from object, returns 1 if deleted, 0 if not found
int hml_object_delete_field(HmlValue obj, const char *field) {
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        return 0;
    }

    HmlObject *o = obj.as.as_object;
    int found_index = object_lookup_field(o, field);

    if (found_index == -1) {
        return 0;  // Not found
    }

    // Materialize private field names & hash table before deleting a field
    if (o->shape) {
        hml_object_unshare_shape(o);
    }

    // Release the value and free the field name (unified storage)
    hml_release(&o->fields[found_index].value);
    hml_slab_free(o->fields[found_index].name);

    // Shift remaining field entries down (single memmove for unified storage)
    for (int i = found_index; i < o->num_fields - 1; i++) {
        o->fields[i] = o->fields[i + 1];
    }

    o->num_fields--;

    // Eagerly rebuild hash table to avoid thread-unsafe lazy initialization
    object_hash_rebuild(o);

    return 1;  // Deleted
}

// Convert a value to a string key for object property access.
// Returns true if the value can be coerced (integers, floats, bools, runes).
int hml_value_coerce_to_key(HmlValue val, char *buf, size_t buf_size) {
    // Check rune before integer since hml_is_integer() includes runes
    if (val.type == HML_VAL_RUNE) {
        int len = utf8_encode_rune(val.as.as_rune, buf);
        buf[len] = '\0';
        return 1;
    }
    if (val.type == HML_VAL_BOOL) {
        snprintf(buf, buf_size, "%s", val.as.as_bool ? "true" : "false");
        return 1;
    }
    if (hml_is_integer(val)) {
        snprintf(buf, buf_size, "%" PRId64, hml_to_i64(val));
        return 1;
    }
    if (hml_is_float_type(val)) {
        snprintf(buf, buf_size, "%.17g", hml_to_f64(val));
        return 1;
    }
    return 0;
}

// Convert non-string key to string and get field from object
HmlValue hml_object_get_field_coerce(HmlValue obj, HmlValue key) {
    char key_buf[64];
    if (hml_value_coerce_to_key(key, key_buf, sizeof(key_buf))) {
        return hml_object_get_field(obj, key_buf);
    }
    return hml_val_null();
}

// Convert non-string key to string and set field on object
void hml_object_set_field_coerce(HmlValue obj, HmlValue key, HmlValue val) {
    char key_buf[64];
    if (hml_value_coerce_to_key(key, key_buf, sizeof(key_buf))) {
        hml_object_set_field(obj, key_buf, val);
    }
}

// Get number of fields in object
int hml_object_num_fields(HmlValue obj) {
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        return 0;
    }
    return obj.as.as_object->num_fields;
}

// Get field name at index
HmlValue hml_object_key_at(HmlValue obj, int index) {
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        hml_runtime_error("Object key access requires object");
    }
    HmlObject *o = obj.as.as_object;
    if (index < 0 || index >= o->num_fields) {
        hml_runtime_error("Object key index out of bounds");
    }
    return hml_val_string(o->fields[index].name);
}

// Get field value at index
HmlValue hml_object_value_at(HmlValue obj, int index) {
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        hml_runtime_error("Object value access requires object");
    }
    HmlObject *o = obj.as.as_object;
    if (index < 0 || index >= o->num_fields) {
        hml_runtime_error("Object value index out of bounds");
    }
    HmlValue result = o->fields[index].value;
    hml_retain(&result);
    return result;
}

// Get all keys of an object as an array
HmlValue hml_object_keys(HmlValue obj) {
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        hml_runtime_error("Object has no method 'keys'");
    }
    HmlObject *o = obj.as.as_object;

    // Create a new array to hold the keys
    HmlValue arr = hml_val_array();

    // Add each field name to the array. hml_array_push() RETAINS the
    // value it's given, so the fresh rc=1 string from hml_val_string()
    // must be released here — otherwise its creation reference is
    // orphaned (array holds rc=1, temp's rc=1 never balanced) and every
    // key string leaks even after the array itself is freed. `obj.keys()`
    // is extremely hot (every `for k in m.keys()`), so this leaked
    // multiple MB/min in a dashboard render loop.
    for (int i = 0; i < o->num_fields; i++) {
        HmlValue key = hml_val_string(o->fields[i].name);
        hml_array_push(arr, key);
        hml_release(&key);
    }

    return arr;
}

// Get all field values of an object as an array (same order as keys())
HmlValue hml_object_values(HmlValue obj) {
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        hml_runtime_error("Object has no method 'values'");
    }
    HmlObject *o = obj.as.as_object;

    HmlValue arr = hml_val_array();
    for (int i = 0; i < o->num_fields; i++) {
        hml_array_push(arr, o->fields[i].value);  // push retains
    }
    return arr;
}

// Get all [key, value] pairs of an object as an array (same order as keys())
HmlValue hml_object_entries(HmlValue obj) {
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        hml_runtime_error("Object has no method 'entries'");
    }
    HmlObject *o = obj.as.as_object;

    HmlValue arr = hml_val_array();
    for (int i = 0; i < o->num_fields; i++) {
        HmlValue pair = hml_val_array();
        HmlValue key = hml_val_string(o->fields[i].name);
        hml_array_push(pair, key);
        hml_release(&key);
        hml_array_push(pair, o->fields[i].value);

        hml_array_push(arr, pair);
        hml_release(&pair);  // arr now holds the only reference
    }
    return arr;
}

