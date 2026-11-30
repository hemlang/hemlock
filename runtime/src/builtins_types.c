/*
 * Hemlock Runtime Library - Type Definition Builtins
 *
 * This file implements:
 * - Type definitions (duck typing)
 * - Enum type registry
 */

#include "hemlock_alloc.h"
#include "builtins_internal.h"
#include <limits.h>
#include <pthread.h>

// ========== TYPE DEFINITIONS (DUCK TYPING) ==========

// Type registry: store heap-allocated HmlTypeDef* pointers so reallocating the
// pointer table never invalidates HmlTypeDef* returned to concurrent readers.
static HmlTypeDef **g_type_registry = NULL;
static int g_type_count = 0;
static int g_type_capacity = 0;
static pthread_rwlock_t g_type_registry_lock = PTHREAD_RWLOCK_INITIALIZER;

void hml_register_type(const char *name, HmlTypeField *fields, int num_fields) {
    // Allocate and populate the new HmlTypeDef before taking the write lock
    HmlTypeDef *type = hml_xmalloc(sizeof(HmlTypeDef));
    type->name = hml_xstrdup(name);
    type->num_fields = num_fields;
    type->fields = num_fields > 0 ? hml_xmalloc(sizeof(HmlTypeField) * (size_t)num_fields) : NULL;

    for (int i = 0; i < num_fields; i++) {
        type->fields[i].name = hml_xstrdup(fields[i].name);
        type->fields[i].type_kind = fields[i].type_kind;
        type->fields[i].is_optional = fields[i].is_optional;
        type->fields[i].default_value = fields[i].default_value;
        hml_retain(&type->fields[i].default_value);
    }

    pthread_rwlock_wrlock(&g_type_registry_lock);

    if (g_type_registry == NULL) {
        g_type_capacity = 16;
        g_type_registry = hml_xmalloc(sizeof(HmlTypeDef *) * (size_t)g_type_capacity);
    }

    if (g_type_count >= g_type_capacity) {
        if (g_type_capacity > INT_MAX / 2) {
            pthread_rwlock_unlock(&g_type_registry_lock);
            hml_runtime_error("Type registry capacity overflow");
        }
        int new_capacity = g_type_capacity * 2;
        HmlTypeDef **new_registry = realloc(g_type_registry, sizeof(HmlTypeDef *) * (size_t)new_capacity);
        if (!new_registry) {
            pthread_rwlock_unlock(&g_type_registry_lock);
            hml_runtime_error("Out of memory expanding type registry");
        }
        g_type_registry = new_registry;
        g_type_capacity = new_capacity;
    }

    g_type_registry[g_type_count++] = type;
    pthread_rwlock_unlock(&g_type_registry_lock);
}

HmlTypeDef* hml_lookup_type(const char *name) {
    pthread_rwlock_rdlock(&g_type_registry_lock);
    HmlTypeDef *found = NULL;
    for (int i = g_type_count - 1; i >= 0; i--) {
        if (strcmp(g_type_registry[i]->name, name) == 0) {
            found = g_type_registry[i];
            break;
        }
    }
    pthread_rwlock_unlock(&g_type_registry_lock);
    return found;
}

HmlValue hml_validate_object_type(HmlValue obj, const char *type_name) {
    // First check if this is actually an enum type - if so, delegate to enum validation
    int num_variants = 0;
    const int32_t *enum_values = hml_lookup_enum(type_name, &num_variants);
    if (enum_values) {
        // This is an enum type - delegate to enum validation
        return hml_validate_enum_value(obj, type_name);
    }

    if (obj.type != HML_VAL_OBJECT) {
        hml_runtime_error("Expected object for type '%s', got non-object", type_name);
    }

    HmlTypeDef *type = hml_lookup_type(type_name);
    if (!type) {
        hml_runtime_error("Unknown type '%s'", type_name);
    }

    HmlObject *o = obj.as.as_object;

    // Check each required field
    for (int i = 0; i < type->num_fields; i++) {
        HmlTypeField *field = &type->fields[i];

        // Find field in object
        int found = 0;
        for (int j = 0; j < o->num_fields; j++) {
            if (strcmp(o->fields[j].name, field->name) == 0) {
                found = 1;
                // Type check if field has a specific type
                if (field->type_kind >= 0) {
                    HmlValue val = o->fields[j].value;
                    int type_ok = 0;

                    switch (field->type_kind) {
                        case HML_VAL_I8: case HML_VAL_I16: case HML_VAL_I32: case HML_VAL_I64:
                        case HML_VAL_U8: case HML_VAL_U16: case HML_VAL_U32: case HML_VAL_U64:
                            type_ok = (val.type >= HML_VAL_I8 && val.type <= HML_VAL_U64);
                            break;
                        case HML_VAL_F32: case HML_VAL_F64:
                            type_ok = (val.type == HML_VAL_F32 || val.type == HML_VAL_F64);
                            break;
                        case HML_VAL_BOOL:
                            type_ok = (val.type == HML_VAL_BOOL);
                            break;
                        case HML_VAL_STRING:
                            type_ok = (val.type == HML_VAL_STRING);
                            break;
                        default:
                            type_ok = 1;  // Accept any type
                            break;
                    }

                    if (!type_ok) {
                        // Coerce to the field's annotated type. This matches the
                        // interpreter, which applies type-annotation coercion to
                        // fields and throws a catchable conversion error (e.g.
                        // "Cannot convert string to i32 via type annotation...")
                        // rather than a generic "wrong type" message.
                        o->fields[j].value = hml_convert_to_type(val, field->type_kind);
                    }
                }
                break;
            }
        }

        if (!found) {
            if (field->is_optional) {
                // Add default value
                hml_object_set_field(obj, field->name, field->default_value);
            } else {
                hml_runtime_error("Object missing required field '%s' for type '%s'",
                                  field->name, type_name);
            }
        }
    }

    // Set the object's type name
    if (o->type_name) free(o->type_name);
    o->type_name = hml_xstrdup(type_name);

    return obj;
}

// ========== ENUM TYPE REGISTRY ==========

typedef struct {
    char *name;
    int32_t *variant_values;
    int num_variants;
} HmlEnumDef;

static HmlEnumDef g_enum_registry[256];
static int g_enum_count = 0;
static pthread_rwlock_t g_enum_registry_lock = PTHREAD_RWLOCK_INITIALIZER;

void hml_register_enum(const char *name, const int32_t *variant_values, int num_variants) {
    int32_t *copy = hml_xmalloc(sizeof(int32_t) * (size_t)(num_variants > 0 ? num_variants : 1));
    if (num_variants > 0) {
        memcpy(copy, variant_values, sizeof(int32_t) * (size_t)num_variants);
    }

    pthread_rwlock_wrlock(&g_enum_registry_lock);

    // Check if already registered (update if so)
    for (int i = 0; i < g_enum_count; i++) {
        if (strcmp(g_enum_registry[i].name, name) == 0) {
            free(g_enum_registry[i].variant_values);
            g_enum_registry[i].variant_values = copy;
            g_enum_registry[i].num_variants = num_variants;
            pthread_rwlock_unlock(&g_enum_registry_lock);
            return;
        }
    }

    if (g_enum_count >= 256) {
        pthread_rwlock_unlock(&g_enum_registry_lock);
        free(copy);
        fprintf(stderr, "Error: Too many enum types registered\n");
        exit(1);
    }

    // Register new
    g_enum_registry[g_enum_count].name = hml_xstrdup(name);
    g_enum_registry[g_enum_count].variant_values = copy;
    g_enum_registry[g_enum_count].num_variants = num_variants;
    g_enum_count++;
    pthread_rwlock_unlock(&g_enum_registry_lock);
}

const int32_t* hml_lookup_enum(const char *name, int *num_variants) {
    pthread_rwlock_rdlock(&g_enum_registry_lock);
    const int32_t *res = NULL;
    for (int i = 0; i < g_enum_count; i++) {
        if (strcmp(g_enum_registry[i].name, name) == 0) {
            if (num_variants) {
                *num_variants = g_enum_registry[i].num_variants;
            }
            res = g_enum_registry[i].variant_values;
            break;
        }
    }
    pthread_rwlock_unlock(&g_enum_registry_lock);
    return res;
}

HmlValue hml_validate_enum_value(HmlValue val, const char *enum_name) {
    // Enum values must be i32
    if (val.type != HML_VAL_I32) {
        hml_runtime_error("Expected enum value (i32) for type '%s'", enum_name);
    }

    int32_t value = val.as.as_i32;
    int found_enum = 0;
    int valid = 0;

    pthread_rwlock_rdlock(&g_enum_registry_lock);
    for (int i = 0; i < g_enum_count; i++) {
        if (strcmp(g_enum_registry[i].name, enum_name) == 0) {
            found_enum = 1;
            for (int j = 0; j < g_enum_registry[i].num_variants; j++) {
                if (g_enum_registry[i].variant_values[j] == value) {
                    valid = 1;
                    break;
                }
            }
            break;
        }
    }
    pthread_rwlock_unlock(&g_enum_registry_lock);

    if (!found_enum) {
        fprintf(stderr, "Runtime error: Unknown enum type '%s'\n", enum_name);
        exit(1);
    }
    if (valid) {
        return val;
    }

    hml_runtime_error("Value %d is not a valid variant of enum '%s'", value, enum_name);
}

// FFI (Foreign Function Interface) operations moved to builtins_ffi.c

