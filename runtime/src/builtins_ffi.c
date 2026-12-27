/*
 * Hemlock Runtime Library - FFI (Foreign Function Interface)
 *
 * Dynamic loading, function calls, struct marshaling, and callbacks.
 *
 * WASM: the dlopen/libffi machinery below is excluded when building for
 * Emscripten (there is no dynamic loader to talk to); stubs live in
 * wasm_shim.c. The ptr_read / ptr_write / ptr_offset family at the bottom
 * of this file is NOT part of that machinery: it is plain pointer
 * arithmetic on linear memory, which works exactly the same under WASM,
 * so it is compiled unconditionally.
 */

#include "hemlock_alloc.h"
#include "builtins_internal.h"

#ifndef __EMSCRIPTEN__

#include <pthread.h>

#ifndef HEMLOCK_NO_FFI

// ========== CIF CACHE FOR FFI OPTIMIZATION ==========
//
// The CIF (Call Interface) cache avoids calling ffi_prep_cif() on every
// FFI invocation. Since CIF depends only on the function signature (return
// type + arg types), we can cache and reuse it for repeated calls.

#define CIF_CACHE_SIZE 64       // Power of 2 for fast modulo
#define FFI_MAX_STACK_ARGS 8    // Use stack allocation for <= this many args
                                // Note: matches HML_FFI_MAX_STACK_ARGS in hemlock_limits.h

typedef struct CifCacheEntry {
    uint32_t hash;              // Signature hash for quick comparison
    int num_args;               // Number of arguments
    HmlFFIType return_type;     // Return type
    HmlFFIType *arg_types;      // Argument types (heap allocated, owned)
    ffi_cif cif;                // Cached CIF
    ffi_type **ffi_arg_types;   // ffi_type array (heap allocated, owned)
    struct CifCacheEntry *next; // Collision chain
} CifCacheEntry;

static CifCacheEntry *g_cif_cache[CIF_CACHE_SIZE];
static pthread_mutex_t g_cif_cache_mutex = PTHREAD_MUTEX_INITIALIZER;

// Forward declaration for type conversion (used by CIF cache)
static ffi_type* hml_ffi_type_to_ffi(HmlFFIType type);

// FNV-1a hash for signature
static uint32_t cif_hash_signature(HmlFFIType return_type, int num_args, HmlFFIType *types) {
    uint32_t hash = 2166136261u;  // FNV offset basis
    hash ^= (uint32_t)return_type;
    hash *= 16777619u;
    hash ^= (uint32_t)num_args;
    hash *= 16777619u;
    for (int i = 0; i < num_args; i++) {
        hash ^= (uint32_t)types[i + 1];  // types[0] is return type
        hash *= 16777619u;
    }
    return hash;
}

// Lookup or create cached CIF
static ffi_cif* cif_cache_get(HmlFFIType return_type, int num_args, HmlFFIType *types) {
    uint32_t hash = cif_hash_signature(return_type, num_args, types);
    uint32_t bucket = hash & (CIF_CACHE_SIZE - 1);

    pthread_mutex_lock(&g_cif_cache_mutex);

    // Search existing entries
    CifCacheEntry *entry = g_cif_cache[bucket];
    while (entry) {
        if (entry->hash == hash && entry->num_args == num_args &&
            entry->return_type == return_type) {
            // Verify full match
            int match = 1;
            for (int i = 0; i < num_args && match; i++) {
                if (entry->arg_types[i] != types[i + 1]) match = 0;
            }
            if (match) {
                pthread_mutex_unlock(&g_cif_cache_mutex);
                return &entry->cif;
            }
        }
        entry = entry->next;
    }

    // Create new entry
    entry = hml_xmalloc(sizeof(CifCacheEntry));
    entry->hash = hash;
    entry->num_args = num_args;
    entry->return_type = return_type;
    entry->arg_types = num_args > 0 ? malloc(num_args * sizeof(HmlFFIType)) : NULL;
    entry->ffi_arg_types = num_args > 0 ? malloc(num_args * sizeof(ffi_type*)) : NULL;

    for (int i = 0; i < num_args; i++) {
        entry->arg_types[i] = types[i + 1];
        entry->ffi_arg_types[i] = hml_ffi_type_to_ffi(types[i + 1]);
    }

    ffi_type *ret_type = hml_ffi_type_to_ffi(return_type);
    ffi_status status = ffi_prep_cif(&entry->cif, FFI_DEFAULT_ABI, num_args,
                                      ret_type, entry->ffi_arg_types);

    if (status != FFI_OK) {
        free(entry->arg_types);
        free(entry->ffi_arg_types);
        free(entry);
        pthread_mutex_unlock(&g_cif_cache_mutex);
        return NULL;
    }

    // Insert at head of chain
    entry->next = g_cif_cache[bucket];
    g_cif_cache[bucket] = entry;

    pthread_mutex_unlock(&g_cif_cache_mutex);
    return &entry->cif;
}

// ========== FFI HELPERS ==========

// Helper to check if a file exists (used on macOS for library path translation)
#ifdef __APPLE__
static int ffi_file_exists(const char *path) {
    return access(path, F_OK) == 0;
}
#endif

// Translate Linux library names to macOS equivalents (on macOS only)
static const char* translate_library_path(const char *path) {
#ifdef __APPLE__
    // libc.so.6 -> libSystem.B.dylib (macOS system C library)
    if (strcmp(path, "libc.so.6") == 0) {
        return "libSystem.B.dylib";
    }
    // libm.so.6 -> libSystem.B.dylib (math is part of libSystem on macOS)
    if (strcmp(path, "libm.so.6") == 0) {
        return "libSystem.B.dylib";
    }
    // libcrypto.so.3 -> Homebrew OpenSSL
    if (strcmp(path, "libcrypto.so.3") == 0 || strcmp(path, "libcrypto.dylib") == 0) {
        if (ffi_file_exists("/opt/homebrew/opt/openssl@3/lib/libcrypto.dylib")) {
            return "/opt/homebrew/opt/openssl@3/lib/libcrypto.dylib";
        }
        if (ffi_file_exists("/usr/local/opt/openssl@3/lib/libcrypto.dylib")) {
            return "/usr/local/opt/openssl@3/lib/libcrypto.dylib";
        }
        return "libcrypto.dylib";
    }
    // Generic .so to .dylib translation
    static char translated[512];
    size_t len = strlen(path);
    // Handle .so.N pattern (e.g., libfoo.so.6)
    const char *so_pos = strstr(path, ".so.");
    if (so_pos) {
        size_t base_len = so_pos - path;
        if (base_len < sizeof(translated) - 7) {
            strncpy(translated, path, base_len);
            strcpy(translated + base_len, ".dylib");
            return translated;
        }
    }
    // Handle plain .so (e.g., libfoo.so)
    if (len > 3 && strcmp(path + len - 3, ".so") == 0) {
        if (len < sizeof(translated) - 4) {
            strncpy(translated, path, len - 3);
            strcpy(translated + len - 3, ".dylib");
            return translated;
        }
    }
#elif defined(_WIN32)
    // Translate Linux library names to Windows equivalents so
    // cross-platform bindings (e.g. `import "libraylib.so"`) work unmodified
    if (strcmp(path, "libc.so.6") == 0 || strcmp(path, "libm.so.6") == 0) {
        return "msvcrt.dll";
    }
    size_t len = strlen(path);
    size_t base_len;
    const char *so_pos = strstr(path, ".so.");
    if (so_pos != NULL) {
        base_len = (size_t)(so_pos - path);
    } else if (len > 3 && strcmp(path + len - 3, ".so") == 0) {
        base_len = len - 3;
    } else {
        return path;
    }
    static char translated[512];
    if (base_len + 5 >= sizeof(translated)) {
        return path;
    }
    // MSYS2-style name first (libfoo.so -> libfoo.dll) ...
    memcpy(translated, path, base_len);
    strcpy(translated + base_len, ".dll");
    void *probe = dlopen(translated, RTLD_LAZY);
    if (probe) {
        dlclose(probe);
        return translated;
    }
    // ... then official-release style without the lib prefix
    // (libraylib.so -> raylib.dll)
    const char *basename = strrchr(translated, '/');
    const char *bs = strrchr(translated, '\\');
    if (bs > basename) basename = bs;
    basename = basename ? basename + 1 : translated;
    if (strncmp(basename, "lib", 3) == 0) {
        memmove((char *)basename, basename + 3, strlen(basename + 3) + 1);
        probe = dlopen(translated, RTLD_LAZY);
        if (probe) {
            dlclose(probe);
            return translated;
        }
    }
    return path;  // nothing loadable found; let dlopen report the original
#endif
    return path;  // No translation on Linux or if no pattern matched
}

// SECURITY: Validate FFI library path for obvious security issues
static const char* validate_ffi_path(const char *path) {
    if (!path || path[0] == '\0') {
        return "Empty library path";
    }

    // Check for directory traversal
    if (strstr(path, "..")) {
        return "Library path contains directory traversal (..)";
    }

    // Warn about world-writable locations
    if (strncmp(path, "/tmp/", 5) == 0 ||
        strncmp(path, "/var/tmp/", 9) == 0 ||
        strncmp(path, "/dev/shm/", 9) == 0) {
        fprintf(stderr, "Warning: Loading FFI library from world-writable location: %s\n", path);
        fprintf(stderr, "         This is a security risk - libraries in /tmp could be malicious\n");
    }

    // Check for suspicious patterns
    if (strstr(path, "/../") || strstr(path, "/./")) {
        return "Library path contains suspicious directory references";
    }

    return NULL;  // Path is acceptable
}

// ========== FFI CORE FUNCTIONS ==========

HmlValue hml_ffi_load(const char *path) {
    // SANDBOX: Block dlopen() when FFI is restricted (prevents native library constructors)
    if (hml_sandbox_check(HML_SANDBOX_RESTRICT_FFI)) {
        hml_sandbox_error("FFI (loading native libraries)");
    }

    // Translate library path for cross-platform compatibility (e.g., .so -> .dylib on macOS)
    const char *actual_path = translate_library_path(path);

    // SECURITY: Validate library path before loading
    const char *validation_error = validate_ffi_path(actual_path);
    if (validation_error) {
        hml_runtime_error("FFI security error: %s (path: %s)", validation_error, actual_path);
    }

    void *handle = dlopen(actual_path, RTLD_LAZY);
    if (!handle) {
        hml_runtime_error("Failed to load library '%s': %s", path, dlerror());
    }
    return hml_val_ptr(handle);
}

void hml_ffi_close(HmlValue lib) {
    if (lib.type == HML_VAL_PTR && lib.as.as_ptr) {
        dlclose(lib.as.as_ptr);
    }
}

void* hml_ffi_sym(HmlValue lib, const char *name) {
    if (lib.type != HML_VAL_PTR || !lib.as.as_ptr) {
        // Return NULL for lazy resolution - error will be thrown when function is called
        return NULL;
    }
    dlerror(); // Clear errors
    void *sym = dlsym(lib.as.as_ptr, name);
    // Don't throw here - let the caller handle NULL for lazy resolution
    // This allows modules to export many extern functions without requiring
    // all symbols to exist in the library
    return sym;
}

// `import "lib"` statements share the ffi_open() implementation; the
// distinction only matters in no-FFI builds, where imports warn instead
// of throwing (see the stub section below)
HmlValue hml_ffi_load_import(const char *path) {
    return hml_ffi_load(path);
}

// ========== FFI TYPE CONVERSION ==========

// Convert HmlFFIType to libffi type
static ffi_type* hml_ffi_type_to_ffi(HmlFFIType type) {
    switch (type) {
        case HML_FFI_VOID:   return &ffi_type_void;
        case HML_FFI_I8:     return &ffi_type_sint8;
        case HML_FFI_I16:    return &ffi_type_sint16;
        case HML_FFI_I32:    return &ffi_type_sint32;
        case HML_FFI_I64:    return &ffi_type_sint64;
        case HML_FFI_U8:     return &ffi_type_uint8;
        case HML_FFI_U16:    return &ffi_type_uint16;
        case HML_FFI_U32:    return &ffi_type_uint32;
        case HML_FFI_U64:    return &ffi_type_uint64;
        case HML_FFI_F32:    return &ffi_type_float;
        case HML_FFI_F64:    return &ffi_type_double;
        case HML_FFI_PTR:    return &ffi_type_pointer;
        case HML_FFI_STRING: return &ffi_type_pointer;
        case HML_FFI_BOOL:   return &ffi_type_uint8;
        default:
            hml_runtime_error("Unknown FFI type: %d", type);
    }
}

// Convert HmlValue to C value for FFI call
static void hml_value_to_ffi(HmlValue val, HmlFFIType type, void *out) {
    switch (type) {
        case HML_FFI_I8:     *(int8_t*)out = (int8_t)hml_to_i32(val); break;
        case HML_FFI_I16:    *(int16_t*)out = (int16_t)hml_to_i32(val); break;
        case HML_FFI_I32:    *(int32_t*)out = hml_to_i32(val); break;
        case HML_FFI_I64:    *(int64_t*)out = hml_to_i64(val); break;
        case HML_FFI_U8:     *(uint8_t*)out = (uint8_t)hml_to_i32(val); break;
        case HML_FFI_U16:    *(uint16_t*)out = (uint16_t)hml_to_i32(val); break;
        case HML_FFI_U32:    *(uint32_t*)out = (uint32_t)hml_to_i32(val); break;
        case HML_FFI_U64:    *(uint64_t*)out = (uint64_t)hml_to_i64(val); break;
        case HML_FFI_F32:    *(float*)out = (float)hml_to_f64(val); break;
        case HML_FFI_F64:    *(double*)out = hml_to_f64(val); break;
        case HML_FFI_PTR:
            if (val.type == HML_VAL_PTR) *(void**)out = val.as.as_ptr;
            else if (val.type == HML_VAL_BUFFER) *(void**)out = val.as.as_buffer->data;
            else *(void**)out = NULL;
            break;
        case HML_FFI_STRING:
            if (val.type == HML_VAL_STRING && val.as.as_string)
                *(char**)out = val.as.as_string->data;
            else
                *(char**)out = NULL;
            break;
        case HML_FFI_BOOL:
            *(uint8_t*)out = hml_to_bool(val) ? 1 : 0;
            break;
        default:
            hml_runtime_error("Cannot convert to FFI type: %d", type);
    }
}

// Convert C value to HmlValue after FFI call
static HmlValue hml_ffi_to_value(void *result, HmlFFIType type) {
    switch (type) {
        case HML_FFI_VOID:   return hml_val_null();
        case HML_FFI_I8:     return hml_val_i32(*(int8_t*)result);
        case HML_FFI_I16:    return hml_val_i32(*(int16_t*)result);
        case HML_FFI_I32:    return hml_val_i32(*(int32_t*)result);
        case HML_FFI_I64:    return hml_val_i64(*(int64_t*)result);
        case HML_FFI_U8:     return hml_val_u8(*(uint8_t*)result);
        case HML_FFI_U16:    return hml_val_u16(*(uint16_t*)result);
        case HML_FFI_U32:    return hml_val_u32(*(uint32_t*)result);
        case HML_FFI_U64:    return hml_val_u64(*(uint64_t*)result);
        case HML_FFI_F32:    return hml_val_f32(*(float*)result);
        case HML_FFI_F64:    return hml_val_f64(*(double*)result);
        case HML_FFI_BOOL:   return hml_val_bool(*(uint8_t*)result != 0);
        case HML_FFI_PTR:    return hml_val_ptr(*(void**)result);
        case HML_FFI_STRING: {
            char *s = *(char**)result;
            if (s) return hml_val_string(s);
            return hml_val_null();
        }
        default:
            hml_runtime_error("Cannot convert from FFI type: %d", type);
    }
}

// ========== FFI CALL ==========

HmlValue hml_ffi_call(void *func_ptr, HmlValue *args, int num_args, HmlFFIType *types) {
    // SANDBOX: Check if FFI is allowed
    if (hml_sandbox_check(HML_SANDBOX_RESTRICT_FFI)) {
        hml_sandbox_error("FFI (calling native functions)");
    }

    if (!func_ptr) {
        hml_runtime_error("FFI call with null function pointer");
    }

    // types[0] is return type, types[1..] are arg types
    HmlFFIType return_type = types[0];

    // Get cached CIF (avoids ffi_prep_cif on every call)
    ffi_cif *cif = cif_cache_get(return_type, num_args, types);
    if (!cif) {
        hml_runtime_error("Failed to prepare FFI call interface");
    }

    // Stack-based allocation for common case (<=8 args)
    // This avoids malloc/free overhead for the majority of FFI calls
    void *stack_values[FFI_MAX_STACK_ARGS];
    uint64_t stack_storage[FFI_MAX_STACK_ARGS];  // 8 bytes each, enough for any type

    void **arg_values;
    uint64_t *bulk_storage;
    int use_stack = (num_args <= FFI_MAX_STACK_ARGS);

    if (num_args > 0) {
        if (use_stack) {
            arg_values = stack_values;
            bulk_storage = stack_storage;
        } else {
            // Heap allocation for large arg counts (rare case)
            arg_values = hml_xmalloc(num_args * sizeof(void*));
            bulk_storage = hml_xmalloc(num_args * sizeof(uint64_t));
        }

        // Convert all arguments into bulk storage
        for (int i = 0; i < num_args; i++) {
            hml_value_to_ffi(args[i], types[i + 1], &bulk_storage[i]);
            arg_values[i] = &bulk_storage[i];
        }
    } else {
        arg_values = NULL;
        bulk_storage = NULL;
    }

    // Call the function using cached CIF
    union {
        int8_t i8; int16_t i16; int32_t i32; int64_t i64;
        uint8_t u8; uint16_t u16; uint32_t u32; uint64_t u64;
        float f32; double f64;
        void *ptr;
    } result;

    ffi_call(cif, func_ptr, &result, arg_values);

    // Convert result
    HmlValue ret = hml_ffi_to_value(&result, return_type);

    // Cleanup (only needed for heap allocation)
    if (num_args > 0 && !use_stack) {
        free(arg_values);
        free(bulk_storage);
    }

    return ret;
}

// ========== FFI STRUCT SUPPORT ==========

// Global struct registry
static HmlFFIStructType *g_ffi_struct_registry = NULL;
static pthread_rwlock_t g_ffi_struct_lock = PTHREAD_RWLOCK_INITIALIZER;

// Get ffi_type for an HmlFFIType (helper for struct field types)
static ffi_type* hml_ffi_type_to_ffi_internal(HmlFFIType type) {
    switch (type) {
        case HML_FFI_VOID:   return &ffi_type_void;
        case HML_FFI_I8:     return &ffi_type_sint8;
        case HML_FFI_I16:    return &ffi_type_sint16;
        case HML_FFI_I32:    return &ffi_type_sint32;
        case HML_FFI_I64:    return &ffi_type_sint64;
        case HML_FFI_U8:     return &ffi_type_uint8;
        case HML_FFI_U16:    return &ffi_type_uint16;
        case HML_FFI_U32:    return &ffi_type_uint32;
        case HML_FFI_U64:    return &ffi_type_uint64;
        case HML_FFI_F32:    return &ffi_type_float;
        case HML_FFI_F64:    return &ffi_type_double;
        case HML_FFI_PTR:    return &ffi_type_pointer;
        case HML_FFI_STRING: return &ffi_type_pointer;
        case HML_FFI_BOOL:   return &ffi_type_uint8;
        default:             return &ffi_type_void;
    }
}

// Get size of an HmlFFIType in bytes
static size_t hml_ffi_type_size_internal(HmlFFIType type) {
    switch (type) {
        case HML_FFI_I8:     return sizeof(int8_t);
        case HML_FFI_I16:    return sizeof(int16_t);
        case HML_FFI_I32:    return sizeof(int32_t);
        case HML_FFI_I64:    return sizeof(int64_t);
        case HML_FFI_U8:     return sizeof(uint8_t);
        case HML_FFI_U16:    return sizeof(uint16_t);
        case HML_FFI_U32:    return sizeof(uint32_t);
        case HML_FFI_U64:    return sizeof(uint64_t);
        case HML_FFI_F32:    return sizeof(float);
        case HML_FFI_F64:    return sizeof(double);
        case HML_FFI_PTR:    return sizeof(void*);
        case HML_FFI_STRING: return sizeof(char*);
        case HML_FFI_BOOL:   return sizeof(uint8_t);
        default:             return 0;
    }
}

// Lookup a registered struct type by name
HmlFFIStructType* hml_ffi_lookup_struct(const char *name) {
    if (!name) return NULL;
    pthread_rwlock_rdlock(&g_ffi_struct_lock);
    HmlFFIStructType *st = g_ffi_struct_registry;
    while (st) {
        if (strcmp(st->name, name) == 0) {
            pthread_rwlock_unlock(&g_ffi_struct_lock);
            return st;
        }
        st = st->next;
    }
    pthread_rwlock_unlock(&g_ffi_struct_lock);
    return NULL;
}

// Register a struct type for FFI use
HmlFFIStructType* hml_ffi_register_struct(const char *name, const char **field_names,
                                           HmlFFIType *field_types, int num_fields) {
    // Check if already registered
    HmlFFIStructType *existing = hml_ffi_lookup_struct(name);
    if (existing) {
        return existing;
    }

    // Create the struct type
    HmlFFIStructType *st = malloc(sizeof(HmlFFIStructType));
    if (!st) {
        return NULL;
    }

    st->name = strdup(name);
    if (!st->name) {
        free(st);
        return NULL;
    }

    st->num_fields = num_fields;
    st->fields = malloc(sizeof(HmlFFIStructField) * num_fields);
    if (!st->fields) {
        free((void*)st->name);
        free(st);
        return NULL;
    }

    // Build ffi_type array for struct
    ffi_type **ffi_field_types = malloc(sizeof(ffi_type*) * (num_fields + 1));
    if (!ffi_field_types) {
        free(st->fields);
        free((void*)st->name);
        free(st);
        return NULL;
    }

    for (int i = 0; i < num_fields; i++) {
        st->fields[i].name = strdup(field_names[i]);
        if (!st->fields[i].name) {
            // Free previously allocated field names
            for (int j = 0; j < i; j++) {
                free((void*)st->fields[j].name);
            }
            free(ffi_field_types);
            free(st->fields);
            free((void*)st->name);
            free(st);
            return NULL;
        }
        st->fields[i].type = field_types[i];
        st->fields[i].size = hml_ffi_type_size_internal(field_types[i]);
        ffi_field_types[i] = hml_ffi_type_to_ffi_internal(field_types[i]);
    }
    ffi_field_types[num_fields] = NULL;  // NULL-terminate

    // Create the libffi struct type
    ffi_type *struct_ffi_type = malloc(sizeof(ffi_type));
    if (!struct_ffi_type) {
        for (int i = 0; i < num_fields; i++) {
            free((void*)st->fields[i].name);
        }
        free(ffi_field_types);
        free(st->fields);
        free((void*)st->name);
        free(st);
        return NULL;
    }
    struct_ffi_type->size = 0;  // Let libffi compute
    struct_ffi_type->alignment = 0;  // Let libffi compute
    struct_ffi_type->type = FFI_TYPE_STRUCT;
    struct_ffi_type->elements = ffi_field_types;
    st->ffi_type = struct_ffi_type;

    // Compute offsets using libffi's layout
    ffi_cif dummy_cif;
    ffi_type *dummy_args[1] = { struct_ffi_type };
    ffi_prep_cif(&dummy_cif, FFI_DEFAULT_ABI, 1, &ffi_type_void, dummy_args);

    // Store computed size and alignment
    st->size = struct_ffi_type->size;
    st->alignment = struct_ffi_type->alignment;

    // Compute field offsets
    size_t offset = 0;
    for (int i = 0; i < num_fields; i++) {
        size_t field_align = ffi_field_types[i]->alignment;
        if (field_align > 0) {
            offset = (offset + field_align - 1) & ~(field_align - 1);
        }
        st->fields[i].offset = offset;
        offset += st->fields[i].size;
    }

    // Add to registry under write lock (double-check in case another thread raced)
    pthread_rwlock_wrlock(&g_ffi_struct_lock);
    for (HmlFFIStructType *cur = g_ffi_struct_registry; cur; cur = cur->next) {
        if (strcmp(cur->name, name) == 0) {
            pthread_rwlock_unlock(&g_ffi_struct_lock);
            for (int i = 0; i < num_fields; i++) {
                free((void*)st->fields[i].name);
            }
            free(ffi_field_types);
            free(struct_ffi_type);
            free(st->fields);
            free((void*)st->name);
            free(st);
            return cur;
        }
    }
    st->next = g_ffi_struct_registry;
    g_ffi_struct_registry = st;
    pthread_rwlock_unlock(&g_ffi_struct_lock);

    return st;
}

// Marshal a Hemlock object to C struct memory
void* hml_ffi_object_to_struct(HmlValue obj, HmlFFIStructType *struct_type) {
    if (obj.type != HML_VAL_OBJECT || !obj.as.as_object) {
        hml_runtime_error("FFI struct conversion requires an object");
    }

    HmlObject *o = obj.as.as_object;
    void *struct_mem = hml_xcalloc(1, struct_type->size);

    for (int i = 0; i < struct_type->num_fields; i++) {
        HmlFFIStructField *field = &struct_type->fields[i];
        void *field_ptr = (char*)struct_mem + field->offset;

        // Look up field in object
        HmlValue field_val = hml_val_null();
        for (int j = 0; j < o->num_fields; j++) {
            if (strcmp(o->fields[j].name, field->name) == 0) {
                field_val = o->fields[j].value;
                break;
            }
        }

        // Convert and write field value
        switch (field->type) {
            case HML_FFI_I8:
                *(int8_t*)field_ptr = (int8_t)hml_to_i32(field_val);
                break;
            case HML_FFI_I16:
                { int16_t stored = (int16_t)hml_to_i32(field_val); memcpy(field_ptr, &stored, sizeof(stored)); }
                break;
            case HML_FFI_I32:
                { int32_t stored = hml_to_i32(field_val); memcpy(field_ptr, &stored, sizeof(stored)); }
                break;
            case HML_FFI_I64:
                { int64_t stored = hml_to_i64(field_val); memcpy(field_ptr, &stored, sizeof(stored)); }
                break;
            case HML_FFI_U8:
                *(uint8_t*)field_ptr = (uint8_t)hml_to_i32(field_val);
                break;
            case HML_FFI_BOOL:
                *(uint8_t*)field_ptr = hml_to_bool(field_val) ? 1 : 0;
                break;
            case HML_FFI_U16:
                { uint16_t stored = (uint16_t)hml_to_i32(field_val); memcpy(field_ptr, &stored, sizeof(stored)); }
                break;
            case HML_FFI_U32:
                { uint32_t stored = (uint32_t)hml_to_i32(field_val); memcpy(field_ptr, &stored, sizeof(stored)); }
                break;
            case HML_FFI_U64:
                { uint64_t stored = (uint64_t)hml_to_i64(field_val); memcpy(field_ptr, &stored, sizeof(stored)); }
                break;
            case HML_FFI_F32:
                { float stored = (float)hml_to_f64(field_val); memcpy(field_ptr, &stored, sizeof(stored)); }
                break;
            case HML_FFI_F64:
                { double stored = hml_to_f64(field_val); memcpy(field_ptr, &stored, sizeof(stored)); }
                break;
            case HML_FFI_PTR:
                if (field_val.type == HML_VAL_PTR) {
                    *(void**)field_ptr = field_val.as.as_ptr;
                } else if (field_val.type == HML_VAL_BUFFER) {
                    *(void**)field_ptr = field_val.as.as_buffer->data;
                } else {
                    *(void**)field_ptr = NULL;
                }
                break;
            case HML_FFI_STRING:
                if (field_val.type == HML_VAL_STRING && field_val.as.as_string) {
                    *(char**)field_ptr = field_val.as.as_string->data;
                } else {
                    *(char**)field_ptr = NULL;
                }
                break;
            default:
                break;
        }
    }

    return struct_mem;
}

// Marshal C struct memory to a Hemlock object
HmlValue hml_ffi_struct_to_object(void *struct_ptr, HmlFFIStructType *struct_type) {
    HmlValue obj = hml_val_object();

    for (int i = 0; i < struct_type->num_fields; i++) {
        HmlFFIStructField *field = &struct_type->fields[i];
        void *field_ptr = (char*)struct_ptr + field->offset;
        HmlValue field_val;

        switch (field->type) {
            case HML_FFI_I8:
                field_val = hml_val_i8(*(int8_t*)field_ptr);
                break;
            case HML_FFI_I16:
                { int16_t loaded; memcpy(&loaded, field_ptr, sizeof(loaded)); field_val = hml_val_i16(loaded); }
                break;
            case HML_FFI_I32:
                { int32_t loaded; memcpy(&loaded, field_ptr, sizeof(loaded)); field_val = hml_val_i32(loaded); }
                break;
            case HML_FFI_I64:
                { int64_t loaded; memcpy(&loaded, field_ptr, sizeof(loaded)); field_val = hml_val_i64(loaded); }
                break;
            case HML_FFI_U8:
                field_val = hml_val_u8(*(uint8_t*)field_ptr);
                break;
            case HML_FFI_BOOL:
                field_val = hml_val_bool(*(uint8_t*)field_ptr != 0);
                break;
            case HML_FFI_U16:
                { uint16_t loaded; memcpy(&loaded, field_ptr, sizeof(loaded)); field_val = hml_val_u16(loaded); }
                break;
            case HML_FFI_U32:
                { uint32_t loaded; memcpy(&loaded, field_ptr, sizeof(loaded)); field_val = hml_val_u32(loaded); }
                break;
            case HML_FFI_U64:
                { uint64_t loaded; memcpy(&loaded, field_ptr, sizeof(loaded)); field_val = hml_val_u64(loaded); }
                break;
            case HML_FFI_F32:
                { float loaded; memcpy(&loaded, field_ptr, sizeof(loaded)); field_val = hml_val_f32(loaded); }
                break;
            case HML_FFI_F64:
                { double loaded; memcpy(&loaded, field_ptr, sizeof(loaded)); field_val = hml_val_f64(loaded); }
                break;
            case HML_FFI_PTR:
                field_val = hml_val_ptr(*(void**)field_ptr);
                break;
            case HML_FFI_STRING: {
                char *str = *(char**)field_ptr;
                if (str) {
                    field_val = hml_val_string(str);
                } else {
                    field_val = hml_val_null();
                }
                break;
            }
            default:
                field_val = hml_val_null();
                break;
        }

        // Add field to object
        hml_object_set_field(obj, field->name, field_val);
        hml_release(&field_val);
    }

    return obj;
}

// Free FFI struct registry on cleanup
void hml_ffi_struct_cleanup(void) {
    HmlFFIStructType *st = g_ffi_struct_registry;
    while (st) {
        HmlFFIStructType *next = st->next;
        free((void*)st->name);
        for (int i = 0; i < st->num_fields; i++) {
            free((void*)st->fields[i].name);
        }
        free(st->fields);
        if (st->ffi_type) {
            ffi_type *ft = (ffi_type*)st->ffi_type;
            free(ft->elements);
            free(ft);
        }
        free(st);
        st = next;
    }
    g_ffi_struct_registry = NULL;
}

// FFI call with struct support
// struct_names: array of struct type names, one for each type that is HML_FFI_STRUCT (or NULL for non-struct types)
//               struct_names[0] is for return type, struct_names[1..] for args
HmlValue hml_ffi_call_with_structs(void *func_ptr, HmlValue *args, int num_args,
                                    HmlFFIType *types, const char **struct_names) {
    // SANDBOX: Check if FFI is allowed
    if (hml_sandbox_check(HML_SANDBOX_RESTRICT_FFI)) {
        hml_sandbox_error("FFI (calling native functions)");
    }

    if (!func_ptr) {
        hml_runtime_error("FFI call with null function pointer");
    }

    // types[0] is return type, types[1..] are arg types
    HmlFFIType return_type = types[0];
    HmlFFIStructType *return_struct = NULL;

    if (return_type == HML_FFI_STRUCT && struct_names && struct_names[0]) {
        return_struct = hml_ffi_lookup_struct(struct_names[0]);
        if (!return_struct) {
            hml_runtime_error("FFI struct type '%s' not registered", struct_names[0]);
        }
    }

    // Stack-based allocation for pointer arrays (small arg counts)
    ffi_type *stack_arg_types[FFI_MAX_STACK_ARGS];
    void *stack_arg_values[FFI_MAX_STACK_ARGS];
    void *stack_arg_storage[FFI_MAX_STACK_ARGS];
    HmlFFIStructType *stack_arg_structs[FFI_MAX_STACK_ARGS];
    uint64_t stack_scalar_storage[FFI_MAX_STACK_ARGS];  // For non-struct args

    int use_stack = (num_args <= FFI_MAX_STACK_ARGS);

    ffi_type **arg_types;
    void **arg_values;
    void **arg_storage;
    HmlFFIStructType **arg_structs;
    uint64_t *scalar_storage;

    if (num_args > 0) {
        if (use_stack) {
            arg_types = stack_arg_types;
            arg_values = stack_arg_values;
            arg_storage = stack_arg_storage;
            arg_structs = stack_arg_structs;
            scalar_storage = stack_scalar_storage;
        } else {
            arg_types = malloc(num_args * sizeof(ffi_type*));
            arg_values = malloc(num_args * sizeof(void*));
            arg_storage = malloc(num_args * sizeof(void*));
            arg_structs = malloc(num_args * sizeof(HmlFFIStructType*));
            scalar_storage = malloc(num_args * sizeof(uint64_t));

            // Check all allocations succeeded
            if (!arg_types || !arg_values || !arg_storage || !arg_structs || !scalar_storage) {
                free(arg_types);
                free(arg_values);
                free(arg_storage);
                free(arg_structs);
                free(scalar_storage);
                hml_runtime_error("FFI call memory allocation failed");
            }
        }

        for (int i = 0; i < num_args; i++) {
            HmlFFIType arg_type = types[i + 1];
            arg_structs[i] = NULL;

            if (arg_type == HML_FFI_STRUCT && struct_names && struct_names[i + 1]) {
                // Struct argument (heap allocated - variable size)
                arg_structs[i] = hml_ffi_lookup_struct(struct_names[i + 1]);
                if (!arg_structs[i]) {
                    hml_runtime_error("FFI struct type '%s' not registered", struct_names[i + 1]);
                }
                arg_types[i] = (ffi_type*)arg_structs[i]->ffi_type;
                arg_storage[i] = hml_ffi_object_to_struct(args[i], arg_structs[i]);
                arg_values[i] = arg_storage[i];
            } else {
                // Non-struct argument - use bulk scalar storage
                arg_types[i] = hml_ffi_type_to_ffi(arg_type);
                hml_value_to_ffi(args[i], arg_type, &scalar_storage[i]);
                arg_storage[i] = NULL;  // Mark as using scalar_storage
                arg_values[i] = &scalar_storage[i];
            }
        }
    } else {
        arg_types = NULL;
        arg_values = NULL;
        arg_storage = NULL;
        arg_structs = NULL;
        scalar_storage = NULL;
    }

    ffi_type *ret_type;
    if (return_struct) {
        ret_type = (ffi_type*)return_struct->ffi_type;
    } else {
        ret_type = hml_ffi_type_to_ffi(return_type);
    }

    // Prepare CIF (struct calls still use dynamic prep - CIF caching would require
    // hashing struct type pointers which adds complexity for rare cases)
    ffi_cif cif;
    ffi_status status = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, num_args, ret_type, arg_types);

    if (status != FFI_OK) {
        hml_runtime_error("Failed to prepare FFI call");
    }

    // Stack-based return storage for non-struct returns
    union {
        int8_t i8; int16_t i16; int32_t i32; int64_t i64;
        uint8_t u8; uint16_t u16; uint32_t u32; uint64_t u64;
        float f32; double f64;
        void *ptr;
    } stack_result;

    void *result_ptr;
    int free_result = 0;
    if (return_struct) {
        result_ptr = hml_xcalloc(1, return_struct->size);
        free_result = 1;
    } else {
        result_ptr = &stack_result;
    }

    ffi_call(&cif, func_ptr, result_ptr, arg_values);

    // Convert result
    HmlValue ret;
    if (return_struct) {
        ret = hml_ffi_struct_to_object(result_ptr, return_struct);
    } else {
        ret = hml_ffi_to_value(result_ptr, return_type);
    }

    // Cleanup
    if (free_result) {
        free(result_ptr);
    }
    if (num_args > 0) {
        // Only free struct storage (non-struct uses scalar_storage)
        for (int i = 0; i < num_args; i++) {
            if (arg_storage[i]) {
                free(arg_storage[i]);
            }
        }
        if (!use_stack) {
            free(arg_types);
            free(arg_values);
            free(arg_storage);
            free(arg_structs);
            free(scalar_storage);
        }
    }

    return ret;
}

// ========== FFI CALLBACKS ==========

// Structure for FFI callback handle
struct HmlFFICallback {
    void *closure;           // ffi_closure (opaque)
    void *code_ptr;          // C-callable function pointer
    ffi_cif cif;             // Call interface
    ffi_type **arg_types;    // libffi argument types
    ffi_type *return_type;   // libffi return type
    HmlValue hemlock_fn;     // The Hemlock function to invoke
    HmlFFIType *param_types; // Hemlock parameter types
    HmlFFIType ret_type;     // Hemlock return type
    int num_params;
    int id;                  // Unique callback ID
};

// Global callback tracking
static HmlFFICallback **g_callbacks = NULL;
static int g_num_callbacks = 0;
static int g_callbacks_capacity = 0;
static int g_next_callback_id = 1;
static pthread_mutex_t g_callback_mutex = PTHREAD_MUTEX_INITIALIZER;

// Forward declaration
HmlValue hml_call_function(HmlValue fn, HmlValue *args, int num_args);

// Convert C value to HmlValue for callback arguments
static HmlValue hml_ffi_ptr_to_value(void *ptr, HmlFFIType type) {
    switch (type) {
        case HML_FFI_I8:     return hml_val_i32(*(int8_t*)ptr);
        case HML_FFI_I16:    return hml_val_i32(*(int16_t*)ptr);
        case HML_FFI_I32:    return hml_val_i32(*(int32_t*)ptr);
        case HML_FFI_I64:    return hml_val_i64(*(int64_t*)ptr);
        case HML_FFI_U8:     return hml_val_u32(*(uint8_t*)ptr);
        case HML_FFI_U16:    return hml_val_u32(*(uint16_t*)ptr);
        case HML_FFI_U32:    return hml_val_u32(*(uint32_t*)ptr);
        case HML_FFI_U64:    return hml_val_u64(*(uint64_t*)ptr);
        case HML_FFI_F32:    return hml_val_f64(*(float*)ptr);
        case HML_FFI_F64:    return hml_val_f64(*(double*)ptr);
        case HML_FFI_PTR:    return hml_val_ptr(*(void**)ptr);
        case HML_FFI_STRING: return hml_val_string(*(char**)ptr);
        case HML_FFI_BOOL:   return hml_val_bool(*(uint8_t*)ptr != 0);
        default:             return hml_val_null();
    }
}

// Convert HmlValue to C storage for callback return
static void hml_value_to_ffi_storage(HmlValue val, HmlFFIType type, void *storage) {
    switch (type) {
        case HML_FFI_VOID:
            break;
        case HML_FFI_I8:
            *(int8_t*)storage = (int8_t)hml_to_i32(val);
            break;
        case HML_FFI_I16:
            *(int16_t*)storage = (int16_t)hml_to_i32(val);
            break;
        case HML_FFI_I32:
            *(int32_t*)storage = hml_to_i32(val);
            break;
        case HML_FFI_I64:
            *(int64_t*)storage = hml_to_i64(val);
            break;
        case HML_FFI_U8:
            *(uint8_t*)storage = (uint8_t)hml_to_i32(val);
            break;
        case HML_FFI_U16:
            *(uint16_t*)storage = (uint16_t)hml_to_i32(val);
            break;
        case HML_FFI_U32:
            *(uint32_t*)storage = (uint32_t)hml_to_i64(val);
            break;
        case HML_FFI_U64:
            *(uint64_t*)storage = (uint64_t)hml_to_i64(val);
            break;
        case HML_FFI_F32:
            *(float*)storage = (float)hml_to_f64(val);
            break;
        case HML_FFI_F64:
            *(double*)storage = hml_to_f64(val);
            break;
        case HML_FFI_PTR:
            *(void**)storage = (val.type == HML_VAL_PTR) ? val.as.as_ptr : NULL;
            break;
        case HML_FFI_STRING:
            *(char**)storage = (val.type == HML_VAL_STRING && val.as.as_string)
                              ? val.as.as_string->data : NULL;
            break;
        case HML_FFI_BOOL:
            *(uint8_t*)storage = hml_to_bool(val) ? 1 : 0;
            break;
        case HML_FFI_STRUCT:
            // Struct types are not supported as callback return values
            break;
    }
}

// Universal callback handler - this is called by libffi when C code invokes the callback
static void hml_ffi_callback_handler(ffi_cif *cif, void *ret, void **args, void *user_data) {
    (void)cif;  // Unused parameter
    HmlFFICallback *cb = (HmlFFICallback *)user_data;

    // Lock to ensure thread-safety
    pthread_mutex_lock(&g_callback_mutex);

    // Convert C arguments to Hemlock values
    HmlValue *hemlock_args = NULL;
    if (cb->num_params > 0) {
        hemlock_args = malloc(cb->num_params * sizeof(HmlValue));
        if (!hemlock_args) {
            pthread_mutex_unlock(&g_callback_mutex);
            hml_runtime_error("Failed to allocate FFI callback arguments");
        }
        for (int i = 0; i < cb->num_params; i++) {
            hemlock_args[i] = hml_ffi_ptr_to_value(args[i], cb->param_types[i]);
        }
    }

    // Call the Hemlock function
    HmlValue result = hml_call_function(cb->hemlock_fn, hemlock_args, cb->num_params);

    // Handle return value
    if (cb->ret_type != HML_FFI_VOID) {
        hml_value_to_ffi_storage(result, cb->ret_type, ret);
    }

    // Cleanup
    hml_release(&result);
    if (hemlock_args) {
        for (int i = 0; i < cb->num_params; i++) {
            hml_release(&hemlock_args[i]);
        }
        free(hemlock_args);
    }

    pthread_mutex_unlock(&g_callback_mutex);
}

// Create a C-callable function pointer from a Hemlock function
HmlFFICallback* hml_ffi_callback_create(HmlValue fn, HmlFFIType *param_types, int num_params, HmlFFIType return_type) {
    if (fn.type != HML_VAL_FUNCTION || !fn.as.as_function) {
        hml_runtime_error("callback() requires a function");
    }

    HmlFFICallback *cb = malloc(sizeof(HmlFFICallback));
    if (!cb) {
        hml_runtime_error("Failed to allocate FFI callback");
    }

    cb->hemlock_fn = fn;
    hml_retain(&cb->hemlock_fn);
    cb->num_params = num_params;
    cb->ret_type = return_type;
    cb->id = g_next_callback_id++;

    // Copy parameter types
    cb->param_types = NULL;
    if (num_params > 0) {
        cb->param_types = malloc(sizeof(HmlFFIType) * num_params);
        if (!cb->param_types) {
            hml_release(&cb->hemlock_fn);
            free(cb);
            hml_runtime_error("Failed to allocate FFI callback param types");
        }
        for (int i = 0; i < num_params; i++) {
            cb->param_types[i] = param_types[i];
        }
    }

    // Build libffi type arrays
    cb->arg_types = NULL;
    if (num_params > 0) {
        cb->arg_types = malloc(sizeof(ffi_type*) * num_params);
        if (!cb->arg_types) {
            hml_release(&cb->hemlock_fn);
            free(cb->param_types);
            free(cb);
            hml_runtime_error("Failed to allocate FFI callback arg types");
        }
        for (int i = 0; i < num_params; i++) {
            cb->arg_types[i] = hml_ffi_type_to_ffi(param_types[i]);
        }
    }

    cb->return_type = hml_ffi_type_to_ffi(return_type);

    // Prepare the CIF (Call Interface)
    ffi_status status = ffi_prep_cif(&cb->cif, FFI_DEFAULT_ABI, num_params, cb->return_type, cb->arg_types);
    if (status != FFI_OK) {
        hml_release(&cb->hemlock_fn);
        free(cb->param_types);
        free(cb->arg_types);
        free(cb);
        hml_runtime_error("Failed to prepare FFI callback interface");
    }

    // Allocate the closure
    void *code_ptr;
    ffi_closure *closure = ffi_closure_alloc(sizeof(ffi_closure), &code_ptr);
    if (!closure) {
        hml_release(&cb->hemlock_fn);
        free(cb->param_types);
        free(cb->arg_types);
        free(cb);
        hml_runtime_error("Failed to allocate FFI closure");
    }

    cb->closure = closure;
    cb->code_ptr = code_ptr;

    // Prepare the closure with our handler
    status = ffi_prep_closure_loc(closure, &cb->cif, hml_ffi_callback_handler, cb, code_ptr);
    if (status != FFI_OK) {
        ffi_closure_free(closure);
        hml_release(&cb->hemlock_fn);
        free(cb->param_types);
        free(cb->arg_types);
        free(cb);
        hml_runtime_error("Failed to prepare FFI closure");
    }

    // Track the callback
    pthread_mutex_lock(&g_callback_mutex);
    if (g_num_callbacks >= g_callbacks_capacity) {
        // SECURITY: Check for integer overflow before doubling capacity
        if (g_callbacks_capacity > INT_MAX / 2) {
            pthread_mutex_unlock(&g_callback_mutex);
            ffi_closure_free(cb->closure);
            hml_release(&cb->hemlock_fn);
            free(cb->param_types);
            free(cb->arg_types);
            free(cb);
            hml_runtime_error("FFI callback array capacity overflow");
        }
        int new_capacity = g_callbacks_capacity == 0 ? 8 : g_callbacks_capacity * 2;
        HmlFFICallback **new_callbacks = realloc(g_callbacks, sizeof(HmlFFICallback*) * new_capacity);
        if (!new_callbacks) {
            pthread_mutex_unlock(&g_callback_mutex);
            ffi_closure_free(cb->closure);
            hml_release(&cb->hemlock_fn);
            free(cb->param_types);
            free(cb->arg_types);
            free(cb);
            hml_runtime_error("Out of memory expanding FFI callback array");
        }
        g_callbacks = new_callbacks;
        g_callbacks_capacity = new_capacity;
    }
    g_callbacks[g_num_callbacks++] = cb;
    pthread_mutex_unlock(&g_callback_mutex);

    return cb;
}

// Get the C-callable function pointer from a callback handle
void* hml_ffi_callback_ptr(HmlFFICallback *cb) {
    return cb ? cb->code_ptr : NULL;
}

// Free a callback handle
void hml_ffi_callback_free(HmlFFICallback *cb) {
    if (!cb) return;

    // Remove from tracking list
    pthread_mutex_lock(&g_callback_mutex);
    for (int i = 0; i < g_num_callbacks; i++) {
        if (g_callbacks[i] == cb) {
            for (int j = i; j < g_num_callbacks - 1; j++) {
                g_callbacks[j] = g_callbacks[j + 1];
            }
            g_num_callbacks--;
            break;
        }
    }
    pthread_mutex_unlock(&g_callback_mutex);

    // Free the closure
    if (cb->closure) {
        ffi_closure_free(cb->closure);
    }

    // Release the Hemlock function
    hml_release(&cb->hemlock_fn);

    // Free type arrays
    free(cb->param_types);
    free(cb->arg_types);
    free(cb);
}

// Free a callback by its code pointer
int hml_ffi_callback_free_by_ptr(void *ptr) {
    if (!ptr) return 0;

    pthread_mutex_lock(&g_callback_mutex);
    for (int i = 0; i < g_num_callbacks; i++) {
        HmlFFICallback *cb = g_callbacks[i];
        if (cb && cb->code_ptr == ptr) {
            // Remove from list
            for (int j = i; j < g_num_callbacks - 1; j++) {
                g_callbacks[j] = g_callbacks[j + 1];
            }
            g_num_callbacks--;
            pthread_mutex_unlock(&g_callback_mutex);

            // Free the callback
            if (cb->closure) {
                ffi_closure_free(cb->closure);
            }
            hml_release(&cb->hemlock_fn);
            free(cb->param_types);
            free(cb->arg_types);
            free(cb);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_callback_mutex);
    return 0;
}

// Helper: convert type name string to HmlFFIType
static HmlFFIType hml_string_to_ffi_type(const char *name) {
    if (!name) return HML_FFI_VOID;
    if (strcmp(name, "void") == 0) return HML_FFI_VOID;
    if (strcmp(name, "i8") == 0) return HML_FFI_I8;
    if (strcmp(name, "i16") == 0) return HML_FFI_I16;
    if (strcmp(name, "i32") == 0 || strcmp(name, "integer") == 0) return HML_FFI_I32;
    if (strcmp(name, "i64") == 0) return HML_FFI_I64;
    if (strcmp(name, "u8") == 0 || strcmp(name, "byte") == 0) return HML_FFI_U8;
    if (strcmp(name, "u16") == 0) return HML_FFI_U16;
    if (strcmp(name, "u32") == 0) return HML_FFI_U32;
    if (strcmp(name, "u64") == 0) return HML_FFI_U64;
    if (strcmp(name, "f32") == 0) return HML_FFI_F32;
    if (strcmp(name, "f64") == 0 || strcmp(name, "number") == 0) return HML_FFI_F64;
    if (strcmp(name, "ptr") == 0) return HML_FFI_PTR;
    if (strcmp(name, "string") == 0) return HML_FFI_STRING;
    if (strcmp(name, "bool") == 0) return HML_FFI_BOOL;
    return HML_FFI_I32; // Default
}

// ========== BUILTIN WRAPPERS ==========

// Builtin wrapper: callback(fn, param_types, return_type) -> ptr
HmlValue hml_builtin_callback(HmlClosureEnv *env, HmlValue fn, HmlValue param_types, HmlValue return_type) {
    (void)env;

    if (fn.type != HML_VAL_FUNCTION) {
        hml_runtime_error("callback() first argument must be a function");
    }

    if (param_types.type != HML_VAL_ARRAY || !param_types.as.as_array) {
        hml_runtime_error("callback() second argument must be an array of type names");
    }

    HmlArray *params_arr = param_types.as.as_array;
    int num_params = params_arr->length;

    // Build parameter types
    HmlFFIType *types = NULL;
    if (num_params > 0) {
        types = malloc(sizeof(HmlFFIType) * num_params);
        if (!types) {
            hml_runtime_error("callback() failed to allocate parameter types");
        }
        for (int i = 0; i < num_params; i++) {
            HmlValue type_val = params_arr->elements[i];
            if (type_val.type != HML_VAL_STRING || !type_val.as.as_string) {
                free(types);
                hml_runtime_error("callback() param_types must contain type name strings");
            }
            types[i] = hml_string_to_ffi_type(type_val.as.as_string->data);
        }
    }

    // Get return type
    HmlFFIType ret_type = HML_FFI_VOID;
    if (return_type.type == HML_VAL_STRING && return_type.as.as_string) {
        ret_type = hml_string_to_ffi_type(return_type.as.as_string->data);
    }

    // Create the callback
    HmlFFICallback *cb = hml_ffi_callback_create(fn, types, num_params, ret_type);
    free(types);

    // Return the C-callable function pointer
    return hml_val_ptr(hml_ffi_callback_ptr(cb));
}

// Builtin wrapper: callback_free(ptr)
HmlValue hml_builtin_callback_free(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;

    if (ptr.type != HML_VAL_PTR) {
        hml_runtime_error("callback_free() argument must be a ptr");
    }

    int success = hml_ffi_callback_free_by_ptr(ptr.as.as_ptr);
    if (!success) {
        hml_runtime_error("callback_free(): pointer is not a valid callback");
    }

    return hml_val_null();
}

#else /* HEMLOCK_NO_FFI */

// Stub implementations when libffi is not available. The ptr_read_*/
// ptr_write_*/ptr_deref_* accessors below don't need libffi and stay live.
HmlValue hml_ffi_load(const char *path) {
    (void)path;
    hml_runtime_error("ffi_open() is not available in this build (no FFI support)");
}

// `import "lib"` statements warn instead of throwing, mirroring the
// interpreter shim: modules with platform-gated FFI (e.g. @stdlib/termios)
// must still load. Calling an extern fn later fails at symbol lookup.
HmlValue hml_ffi_load_import(const char *path) {
    fprintf(stderr, "Warning: FFI import '%s' ignored in this build (no FFI support)\n", path);
    return hml_val_null();
}

void hml_ffi_close(HmlValue lib) {
    (void)lib;
    hml_runtime_error("ffi_close() is not available in this build (no FFI support)");
}

void* hml_ffi_sym(HmlValue lib, const char *name) {
    (void)lib; (void)name;
    hml_runtime_error("ffi_sym() is not available in this build (no FFI support)");
}

HmlValue hml_ffi_call(void *func_ptr, HmlValue *args, int num_args, HmlFFIType *types) {
    (void)func_ptr; (void)args; (void)num_args; (void)types;
    hml_runtime_error("ffi_call() is not available in this build (no FFI support)");
}

HmlValue hml_ffi_call_with_structs(void *func_ptr, HmlValue *args, int num_args,
                                    HmlFFIType *types, const char **struct_names) {
    (void)func_ptr; (void)args; (void)num_args; (void)types; (void)struct_names;
    hml_runtime_error("ffi_call() is not available in this build (no FFI support)");
}

HmlFFIStructType* hml_ffi_lookup_struct(const char *name) {
    (void)name;
    return NULL;
}

HmlFFIStructType* hml_ffi_register_struct(const char *name, const char **field_names,
                                           HmlFFIType *field_types, int num_fields) {
    (void)name; (void)field_names; (void)field_types; (void)num_fields;
    hml_runtime_error("ffi_register_struct() is not available in this build (no FFI support)");
}

void* hml_ffi_object_to_struct(HmlValue obj, HmlFFIStructType *struct_type) {
    (void)obj; (void)struct_type;
    hml_runtime_error("ffi_object_to_struct() is not available in this build (no FFI support)");
}

HmlValue hml_ffi_struct_to_object(void *struct_ptr, HmlFFIStructType *struct_type) {
    (void)struct_ptr; (void)struct_type;
    hml_runtime_error("ffi_struct_to_object() is not available in this build (no FFI support)");
}

void hml_ffi_struct_cleanup(void) { /* no-op */ }

HmlFFICallback* hml_ffi_callback_create(HmlValue fn, HmlFFIType *param_types, int num_params, HmlFFIType return_type) {
    (void)fn; (void)param_types; (void)num_params; (void)return_type;
    hml_runtime_error("callback() is not available in this build (no FFI support)");
}

void* hml_ffi_callback_ptr(HmlFFICallback *cb) {
    (void)cb;
    return NULL;
}

void hml_ffi_callback_free(HmlFFICallback *cb) {
    (void)cb;
}

int hml_ffi_callback_free_by_ptr(void *ptr) {
    (void)ptr;
    return 0;
}

HmlValue hml_builtin_callback(HmlClosureEnv *env, HmlValue fn, HmlValue param_types, HmlValue return_type) {
    (void)env; (void)fn; (void)param_types; (void)return_type;
    hml_runtime_error("callback() is not available in this build (no FFI support)");
}

HmlValue hml_builtin_callback_free(HmlClosureEnv *env, HmlValue ptr) {
    (void)env; (void)ptr;
    hml_runtime_error("callback_free() is not available in this build (no FFI support)");
}

#endif /* HEMLOCK_NO_FFI */

#endif // !__EMSCRIPTEN__

// ========== RAW POINTER ACCESS (available on every target, WASM included) ==========
//
// These live next to the FFI code because that is where they are most often
// used, but they need neither dlopen nor libffi: they are loads, stores and
// address arithmetic over the process's (or WASM module's) linear memory.
// Keeping them inside the !__EMSCRIPTEN__ guard used to make every one of
// them a panicking stub in the browser, which takes out any program that
// walks a buffer by hand.

// Helper: extract raw pointer from ptr or buffer value, validating that an
// access of `access_size` bytes at offset 0 stays within a (safe) buffer. Raw
// ptr is intentionally unchecked (Hemlock's documented unsafe-pointer
// contract); buffers are bounds-checked so the ptr_read_*/ptr_deref_* family
// cannot read or write past the allocation (this matches the bounds-checked
// hml_extract_ptr_checked() used by the sibling builtins in builtins_memory.c).
static inline void *hml_ffi_extract_ptr(HmlValue val, size_t access_size, const char *op) {
    if (val.type == HML_VAL_PTR) {
        hml_sandbox_deny_unsafe_mem(op);
        if (!val.as.as_ptr) hml_runtime_error("%s cannot access null pointer", op);
        return val.as.as_ptr;
    }
    if (val.type == HML_VAL_BUFFER && val.as.as_buffer) {
        HmlBuffer *b = val.as.as_buffer;
        if (b->freed) hml_runtime_error("%s cannot access freed buffer", op);
        if ((int64_t)access_size > (int64_t)b->length) {
            hml_runtime_error("%s access of size %zu exceeds buffer length %d",
                              op, access_size, b->length);
        }
        if (!b->data) hml_runtime_error("%s cannot access null buffer", op);
        return b->data;
    }
    hml_runtime_error("%s argument must be a ptr or buffer", op);
    return NULL;  // unreachable: hml_runtime_error does not return
}

static inline int hml_ffi_is_ptr_like(HmlValue val) {
    return val.type == HML_VAL_PTR || val.type == HML_VAL_BUFFER;
}

// Builtin: ptr_deref_i32(ptr) -> i32
HmlValue hml_builtin_ptr_deref_i32(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;

    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_deref_i32() argument must be a ptr or buffer");
    }

    void *p = hml_ffi_extract_ptr(ptr, sizeof(int32_t), "ptr_deref_i32()");
    int32_t loaded;
    memcpy(&loaded, p, sizeof(loaded));
    return hml_val_i32(loaded);
}

// Builtin: ptr_write_i32(ptr, value)
HmlValue hml_builtin_ptr_write_i32(HmlClosureEnv *env, HmlValue ptr, HmlValue value) {
    (void)env;

    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_write_i32() first argument must be a ptr or buffer");
    }

    void *p = hml_ffi_extract_ptr(ptr, sizeof(int32_t), "ptr_write_i32()");
    { int32_t stored = hml_to_i32(value); memcpy(p, &stored, sizeof(stored)); }
    return hml_val_null();
}

// Builtin: ptr_offset(ptr, offset, element_size) -> ptr
HmlValue hml_builtin_ptr_offset(HmlClosureEnv *env, HmlValue ptr, HmlValue offset, HmlValue element_size) {
    (void)env;
    hml_sandbox_deny_unsafe_mem("ptr_offset()");

    if (ptr.type != HML_VAL_PTR) {
        hml_runtime_error("ptr_offset() first argument must be a ptr");
    }

    // Integers only, as in the interpreter
    if (!hml_is_integer(offset) || offset.type == HML_VAL_RUNE ||
        !hml_is_integer(element_size) || element_size.type == HML_VAL_RUNE) {
        hml_runtime_error("ptr_offset() offset and element_size must be integers");
    }
    void *p = ptr.as.as_ptr;
    int64_t off = hml_to_i64(offset);
    int64_t elem_size = hml_to_i64(element_size);

    // Unsigned arithmetic: the product may overflow, and where the result
    // points is the caller's business, but the runtime itself must not
    // execute a signed-overflow multiply.
    return hml_val_ptr((char *)((uintptr_t)p + (uintptr_t)off * (uintptr_t)elem_size));
}

// Builtin: ptr_read_i32(ptr) -> i32  (dereference pointer-to-pointer, for qsort)
HmlValue hml_builtin_ptr_read_i32(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;

    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_read_i32() argument must be a ptr or buffer");
    }

    void *p = hml_ffi_extract_ptr(ptr, sizeof(int32_t), "ptr_read_i32()");
    int32_t loaded;
    memcpy(&loaded, p, sizeof(loaded));
    return hml_val_i32(loaded);
}

// ptr_read_i8(ptr) -> i8
HmlValue hml_builtin_ptr_read_i8(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;
    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_read_i8() argument must be a ptr or buffer");
    }
    void *p = hml_ffi_extract_ptr(ptr, sizeof(int8_t), "ptr_read_i8()");
    return hml_val_i8(*(int8_t*)p);
}

// ptr_read_i16(ptr) -> i16
HmlValue hml_builtin_ptr_read_i16(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;
    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_read_i16() argument must be a ptr or buffer");
    }
    void *p = hml_ffi_extract_ptr(ptr, sizeof(int16_t), "ptr_read_i16()");
    int16_t loaded;
    memcpy(&loaded, p, sizeof(loaded));
    return hml_val_i16(loaded);
}

// ptr_read_u8(ptr) -> u8
HmlValue hml_builtin_ptr_read_u8(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;
    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_read_u8() argument must be a ptr or buffer");
    }
    void *p = hml_ffi_extract_ptr(ptr, sizeof(uint8_t), "ptr_read_u8()");
    return hml_val_u8(*(uint8_t*)p);
}

// ptr_read_u16(ptr) -> u16
HmlValue hml_builtin_ptr_read_u16(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;
    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_read_u16() argument must be a ptr or buffer");
    }
    void *p = hml_ffi_extract_ptr(ptr, sizeof(uint16_t), "ptr_read_u16()");
    uint16_t loaded;
    memcpy(&loaded, p, sizeof(loaded));
    return hml_val_u16(loaded);
}

// ptr_read_u32(ptr) -> u32
HmlValue hml_builtin_ptr_read_u32(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;
    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_read_u32() argument must be a ptr or buffer");
    }
    void *p = hml_ffi_extract_ptr(ptr, sizeof(uint32_t), "ptr_read_u32()");
    uint32_t loaded;
    memcpy(&loaded, p, sizeof(loaded));
    return hml_val_u32(loaded);
}

// ptr_read_ptr(ptr) -> ptr
HmlValue hml_builtin_ptr_read_ptr(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;
    hml_sandbox_deny_unsafe_mem("ptr_read_ptr()");
    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_read_ptr() argument must be a ptr or buffer");
    }
    void *p = hml_ffi_extract_ptr(ptr, sizeof(void*), "ptr_read_ptr()");
    void *result = *(void**)p;
    if (!result) return hml_val_null();
    return hml_val_ptr(result);
}

// ptr_read_i64(ptr) -> i64
HmlValue hml_builtin_ptr_read_i64(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;
    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_read_i64() argument must be a ptr or buffer");
    }
    void *p = hml_ffi_extract_ptr(ptr, sizeof(int64_t), "ptr_read_i64()");
    int64_t loaded;
    memcpy(&loaded, p, sizeof(loaded));
    return hml_val_i64(loaded);
}

// ptr_read_u64(ptr) -> u64
HmlValue hml_builtin_ptr_read_u64(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;
    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_read_u64() argument must be a ptr or buffer");
    }
    void *p = hml_ffi_extract_ptr(ptr, sizeof(uint64_t), "ptr_read_u64()");
    uint64_t loaded;
    memcpy(&loaded, p, sizeof(loaded));
    return hml_val_u64(loaded);
}

// ptr_read_f32(ptr) -> f32
HmlValue hml_builtin_ptr_read_f32(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;
    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_read_f32() argument must be a ptr or buffer");
    }
    void *p = hml_ffi_extract_ptr(ptr, sizeof(float), "ptr_read_f32()");
    float loaded;
    memcpy(&loaded, p, sizeof(loaded));
    return hml_val_f32(loaded);
}

// ptr_read_f64(ptr) -> f64
HmlValue hml_builtin_ptr_read_f64(HmlClosureEnv *env, HmlValue ptr) {
    (void)env;
    if (!hml_ffi_is_ptr_like(ptr)) {
        hml_runtime_error("ptr_read_f64() argument must be a ptr or buffer");
    }
    void *p = hml_ffi_extract_ptr(ptr, sizeof(double), "ptr_read_f64()");
    double loaded;
    memcpy(&loaded, p, sizeof(loaded));
    return hml_val_f64(loaded);
}
