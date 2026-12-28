/*
 * Shared refcounted object shape descriptor for homogeneous JSON object arrays.
 *
 * When deserializing an array of objects with identical key schemas (e.g. API
 * responses, records, logs), element 0 builds an immutable HmlObjShape owning
 * the key names and (for >8 fields) the precomputed lookup hash table.
 * Subsequent matching objects borrow shape->names[i] and shape->hash_table
 * directly with zero per-field string allocations and zero hash-table copies.
 *
 * Any structural mutation (adding a new field or deleting a field) materializes
 * private copies via unshare_shape() before mutating, preserving full dynamic
 * object semantics and lock-free concurrent reads.
 */
#ifndef HEMLOCK_OBJ_SHAPE_H
#define HEMLOCK_OBJ_SHAPE_H

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct HmlObjShape {
    _Atomic int ref_count;
    int num_fields;
    char **names;       /* num_fields owned NUL-terminated key strings */
    int *hash_table;    /* optional prebuilt field-lookup table (immutable) */
    int hash_capacity;
} HmlObjShape;

static inline HmlObjShape *hml_obj_shape_new(int num_fields, char **names,
                                             const int *hash_table, int hash_capacity) {
    HmlObjShape *s = (HmlObjShape *)malloc(sizeof(HmlObjShape));
    if (!s) return NULL;
    s->names = (char **)malloc(sizeof(char *) * (size_t)num_fields);
    if (!s->names) {
        free(s);
        return NULL;
    }
    for (int i = 0; i < num_fields; i++) {
        size_t len = strlen(names[i]);
        s->names[i] = (char *)malloc(len + 1);
        if (!s->names[i]) {
            for (int j = 0; j < i; j++) free(s->names[j]);
            free(s->names);
            free(s);
            return NULL;
        }
        memcpy(s->names[i], names[i], len + 1);
    }
    if (hash_table && hash_capacity > 0) {
        size_t ht_bytes = sizeof(int) * (size_t)hash_capacity;
        s->hash_table = (int *)malloc(ht_bytes);
        if (!s->hash_table) {
            for (int i = 0; i < num_fields; i++) free(s->names[i]);
            free(s->names);
            free(s);
            return NULL;
        }
        memcpy(s->hash_table, hash_table, ht_bytes);
        s->hash_capacity = hash_capacity;
    } else {
        s->hash_table = NULL;
        s->hash_capacity = 0;
    }
    s->num_fields = num_fields;
    atomic_init(&s->ref_count, 1);
    return s;
}

static inline void hml_obj_shape_retain(HmlObjShape *s) {
    if (s) {
        atomic_fetch_add_explicit(&s->ref_count, 1, memory_order_relaxed);
    }
}

static inline void hml_obj_shape_release(HmlObjShape *s) {
    if (!s) return;
    if (atomic_fetch_sub_explicit(&s->ref_count, 1, memory_order_acq_rel) == 1) {
        for (int i = 0; i < s->num_fields; i++) {
            free(s->names[i]);
        }
        free(s->names);
        free(s->hash_table);
        free(s);
    }
}

#endif /* HEMLOCK_OBJ_SHAPE_H */
