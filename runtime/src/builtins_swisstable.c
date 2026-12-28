/*
 * Hemlock Runtime Library - SIMD SwissTable Builtins
 *
 * Powers @stdlib/collections HashMap and Set with a C-level 16-slot SIMD
 * SwissTable backed by a refcounted HmlBuffer (metadata + dense hashes) and
 * parallel dense HmlArray storage for keys and values.
 */

#include "hemlock_alloc.h"
#include "builtins_internal.h"
#include "swisstable.h"
#include <math.h>
#include <string.h>

static int hml_is_numeric_type(HmlValueType t) {
    return t >= HML_VAL_I8 && t <= HML_VAL_F64;
}

static int hml_is_signed_int(HmlValueType t) {
    return t >= HML_VAL_I8 && t <= HML_VAL_I64;
}

static int64_t hml_as_i64(HmlValue v) {
    switch (v.type) {
        case HML_VAL_I8:  return v.as.as_i8;
        case HML_VAL_I16: return v.as.as_i16;
        case HML_VAL_I32: return v.as.as_i32;
        case HML_VAL_I64: return v.as.as_i64;
        default: return 0;
    }
}

static uint64_t hml_as_u64(HmlValue v) {
    switch (v.type) {
        case HML_VAL_U8:  return v.as.as_u8;
        case HML_VAL_U16: return v.as.as_u16;
        case HML_VAL_U32: return v.as.as_u32;
        case HML_VAL_U64: return v.as.as_u64;
        default: return 0;
    }
}

static double hml_as_f64(HmlValue v) {
    switch (v.type) {
        case HML_VAL_I8:  return (double)v.as.as_i8;
        case HML_VAL_I16: return (double)v.as.as_i16;
        case HML_VAL_I32: return (double)v.as.as_i32;
        case HML_VAL_I64: return (double)v.as.as_i64;
        case HML_VAL_U8:  return (double)v.as.as_u8;
        case HML_VAL_U16: return (double)v.as.as_u16;
        case HML_VAL_U32: return (double)v.as.as_u32;
        case HML_VAL_U64: return (double)v.as.as_u64;
        case HML_VAL_F32: return (double)v.as.as_f32;
        case HML_VAL_F64: return v.as.as_f64;
        default: return 0.0;
    }
}

static inline uint64_t hml_swiss_hash_value(HmlValue key, uint64_t seed) {
    switch (key.type) {
        case HML_VAL_STRING: {
            HmlString *s = key.as.as_string;
            return hml_swiss_hash_bytes(s->data, (size_t)s->length, seed);
        }
        case HML_VAL_I8:  return hml_swiss_hash_i64(key.as.as_i8, seed);
        case HML_VAL_I16: return hml_swiss_hash_i64(key.as.as_i16, seed);
        case HML_VAL_I32: return hml_swiss_hash_i64(key.as.as_i32, seed);
        case HML_VAL_I64: return hml_swiss_hash_i64(key.as.as_i64, seed);
        case HML_VAL_U8:  return hml_swiss_hash_u64(key.as.as_u8, seed);
        case HML_VAL_U16: return hml_swiss_hash_u64(key.as.as_u16, seed);
        case HML_VAL_U32: return hml_swiss_hash_u64(key.as.as_u32, seed);
        case HML_VAL_U64: return hml_swiss_hash_u64(key.as.as_u64, seed);
        case HML_VAL_F32: return hml_swiss_hash_f64((double)key.as.as_f32, seed);
        case HML_VAL_F64: return hml_swiss_hash_f64(key.as.as_f64, seed);
        case HML_VAL_BOOL:
            return hml_swiss_hash_i64(key.as.as_bool ? 1 : 0, seed ^ 0x424f4f4c54414701ULL);
        case HML_VAL_NULL:
            return seed ^ 0x4e554c4c54414702ULL;
        case HML_VAL_RUNE:
            return hml_swiss_hash_i64((int64_t)key.as.as_rune, seed ^ 0x52554e4554414703ULL);
        default:
            return hml_swiss_hash_u64((uint64_t)(uintptr_t)key.as.as_ptr, seed ^ 0x50545254414704ULL);
    }
}

static inline int hml_swiss_keys_equal(HmlValue a, HmlValue b) {
    if (a.type == b.type) {
        switch (a.type) {
            case HML_VAL_STRING: {
                HmlString *sa = a.as.as_string;
                HmlString *sb = b.as.as_string;
                if (sa == sb) return 1;
                return sa->length == sb->length &&
                       memcmp(sa->data, sb->data, (size_t)sa->length) == 0;
            }
            case HML_VAL_I32:  return a.as.as_i32 == b.as.as_i32;
            case HML_VAL_I64:  return a.as.as_i64 == b.as.as_i64;
            case HML_VAL_I8:   return a.as.as_i8 == b.as.as_i8;
            case HML_VAL_I16:  return a.as.as_i16 == b.as.as_i16;
            case HML_VAL_U8:   return a.as.as_u8 == b.as.as_u8;
            case HML_VAL_U16:  return a.as.as_u16 == b.as.as_u16;
            case HML_VAL_U32:  return a.as.as_u32 == b.as.as_u32;
            case HML_VAL_U64:  return a.as.as_u64 == b.as.as_u64;
            case HML_VAL_F32:  return a.as.as_f32 == b.as.as_f32;
            case HML_VAL_F64:  return a.as.as_f64 == b.as.as_f64;
            case HML_VAL_BOOL: return (a.as.as_bool != 0) == (b.as.as_bool != 0);
            case HML_VAL_NULL: return 1;
            case HML_VAL_RUNE: return a.as.as_rune == b.as.as_rune;
            default:           return a.as.as_ptr == b.as.as_ptr;
        }
    }
    if (hml_is_numeric_type(a.type) && hml_is_numeric_type(b.type)) {
        if (a.type == HML_VAL_F32 || a.type == HML_VAL_F64 ||
            b.type == HML_VAL_F32 || b.type == HML_VAL_F64) {
            return hml_as_f64(a) == hml_as_f64(b);
        }
        int sa = hml_is_signed_int(a.type);
        int sb = hml_is_signed_int(b.type);
        if (sa && sb) return hml_as_i64(a) == hml_as_i64(b);
        if (!sa && !sb) return hml_as_u64(a) == hml_as_u64(b);
        int64_t sv = sa ? hml_as_i64(a) : hml_as_i64(b);
        uint64_t uv = sa ? hml_as_u64(b) : hml_as_u64(a);
        return sv >= 0 && (uint64_t)sv == uv;
    }
    return 0;
}

static HmlSwissHeader *hml_swiss_get_hdr(HmlValue tbl_val, HmlBuffer **out_buf) {
    if (tbl_val.type != HML_VAL_BUFFER || !tbl_val.as.as_buffer ||
        atomic_load(&tbl_val.as.as_buffer->freed)) {
        hml_runtime_error("__swiss: invalid table handle");
    }
    HmlBuffer *buf = tbl_val.as.as_buffer;
    if ((size_t)buf->length < sizeof(HmlSwissHeader)) {
        hml_runtime_error("__swiss: corrupt table buffer");
    }
    HmlSwissHeader *hdr = (HmlSwissHeader *)buf->data;
    if (hdr->magic != HML_SWISS_MAGIC) {
        hml_runtime_error("__swiss: invalid table magic");
    }
    if (out_buf) *out_buf = buf;
    return hdr;
}

static HmlArray *hml_swiss_get_arr(HmlValue v) {
    if (v.type != HML_VAL_ARRAY || !v.as.as_array ||
        atomic_load(&v.as.as_array->freed)) {
        hml_runtime_error("__swiss: expected array");
    }
    return v.as.as_array;
}

static inline int32_t hml_swiss_probe_find(HmlSwissHeader *hdr, HmlArray *keys, HmlValue key,
                                           uint64_t h, uint32_t *out_slot) {
    uint32_t mask = hdr->cap - 1u;
    const uint8_t *ctrl = hml_swiss_ctrl(hdr);
    const uint32_t *indices = hml_swiss_indices(hdr);
    uint8_t tag = hml_swiss_h2(h);
    uint32_t pos = hml_swiss_h1(h) & mask;
    uint32_t step = 0;

    for (;;) {
        uint32_t m = hml_swiss_match_byte(ctrl + pos, tag);
        while (m) {
            uint32_t bit = hml_swiss_ctz(m);
            uint32_t slot = (pos + bit) & mask;
            uint32_t d = indices[slot];
            if (d < (uint32_t)keys->length && hml_swiss_keys_equal(keys->elements[d], key)) {
                if (out_slot) *out_slot = slot;
                return (int32_t)d;
            }
            m &= m - 1u;
        }
        if (hml_swiss_match_byte(ctrl + pos, HML_SWISS_EMPTY)) {
            return -1;
        }
        step += HML_SWISS_GROUP_WIDTH;
        pos = (pos + step) & mask;
    }
}

HmlValue hml_swiss_new(void) {
    size_t sz = hml_swiss_layout_size(HML_SWISS_INIT_CAP, NULL, NULL);
    HmlValue buf_val = hml_val_buffer_uninit((int32_t)sz);
    if (buf_val.type != HML_VAL_BUFFER) {
        hml_runtime_error("Out of memory allocating SwissTable");
    }
    hml_swiss_init_mem(buf_val.as.as_buffer->data, HML_SWISS_INIT_CAP, hml_swiss_next_seed());
    return buf_val;
}

HmlValue hml_swiss_get(HmlValue tbl_val, HmlValue keys_val, HmlValue vals_val, HmlValue key) {
    HmlSwissHeader *hdr = hml_swiss_get_hdr(tbl_val, NULL);
    if (hdr->count == 0) return hml_val_null();
    HmlArray *keys = hml_swiss_get_arr(keys_val);
    HmlArray *vals = hml_swiss_get_arr(vals_val);
    uint64_t h = hml_swiss_hash_value(key, hdr->seed);
    int32_t d = hml_swiss_probe_find(hdr, keys, key, h, NULL);
    if (d < 0 || d >= vals->length) return hml_val_null();
    HmlValue v = vals->elements[d];
    hml_retain(&v);
    return v;
}

HmlValue hml_swiss_has(HmlValue tbl_val, HmlValue keys_val, HmlValue key) {
    HmlSwissHeader *hdr = hml_swiss_get_hdr(tbl_val, NULL);
    if (hdr->count == 0) return hml_val_bool(0);
    HmlArray *keys = hml_swiss_get_arr(keys_val);
    uint64_t h = hml_swiss_hash_value(key, hdr->seed);
    int32_t d = hml_swiss_probe_find(hdr, keys, key, h, NULL);
    return hml_val_bool(d >= 0);
}

HmlValue hml_swiss_set(HmlValue tbl_val, HmlValue keys_val, HmlValue vals_val,
                       HmlValue key, HmlValue val) {
    HmlBuffer *buf = NULL;
    HmlSwissHeader *hdr = hml_swiss_get_hdr(tbl_val, &buf);
    HmlArray *keys = hml_swiss_get_arr(keys_val);
    HmlArray *vals = hml_swiss_get_arr(vals_val);

    uint64_t h = hml_swiss_hash_value(key, hdr->seed);
    uint32_t mask = hdr->cap - 1u;
    uint8_t *ctrl = hml_swiss_ctrl(hdr);
    uint32_t *indices = hml_swiss_indices(hdr);
    uint8_t tag = hml_swiss_h2(h);

    uint32_t pos = hml_swiss_h1(h) & mask;
    uint32_t step = 0;
    int32_t first_avail = -1;

    for (;;) {
        uint32_t m = hml_swiss_match_byte(ctrl + pos, tag);
        while (m) {
            uint32_t bit = hml_swiss_ctz(m);
            uint32_t slot = (pos + bit) & mask;
            uint32_t d = indices[slot];
            if (d < (uint32_t)keys->length && hml_swiss_keys_equal(keys->elements[d], key)) {
                /* Update existing value in place */
                hml_retain(&val);
                hml_release(&vals->elements[d]);
                vals->elements[d] = val;
                return hml_val_bool(0);
            }
            m &= m - 1u;
        }
        if (first_avail < 0) {
            uint32_t avail = hml_swiss_match_empty_or_deleted(ctrl + pos);
            if (avail) first_avail = (int32_t)((pos + hml_swiss_ctz(avail)) & mask);
        }
        if (hml_swiss_match_byte(ctrl + pos, HML_SWISS_EMPTY)) {
            break;
        }
        step += HML_SWISS_GROUP_WIDTH;
        pos = (pos + step) & mask;
    }

    /* New insertion: grow or rehash in place if growth_left == 0 */
    uint32_t target_slot;
    if (hdr->growth_left == 0 || first_avail < 0) {
        /* If many tombstones depleted growth_left without filling half the table,
         * rehash at the same capacity; otherwise double capacity. */
        uint32_t new_cap = (hdr->count < (hdr->cap >> 1)) ? hdr->cap : (hdr->cap * 2u);
        size_t new_sz = 0;
        void *new_mem = hml_swiss_rehash_alloc(hdr, new_cap, &new_sz);
        if (!new_mem) hml_runtime_error("Out of memory resizing SwissTable");
        free(buf->data);
        buf->data = new_mem;
        buf->length = (int)new_sz;
        buf->capacity = (int)new_sz;
        hdr = (HmlSwissHeader *)new_mem;
        mask = hdr->cap - 1u;
        ctrl = hml_swiss_ctrl(hdr);
        indices = hml_swiss_indices(hdr);
        target_slot = hml_swiss_find_first_non_full(ctrl, mask, h);
    } else {
        target_slot = (uint32_t)first_avail;
    }

    if (ctrl[target_slot] == HML_SWISS_EMPTY && hdr->growth_left > 0) {
        hdr->growth_left--;
    }

    uint32_t dense_idx = hdr->count;
    hml_swiss_set_ctrl(ctrl, mask, target_slot, tag);
    indices[target_slot] = dense_idx;
    hml_swiss_hashes(hdr)[dense_idx] = h;
    hdr->count = dense_idx + 1u;

    hml_array_push(keys_val, key);
    hml_array_push(vals_val, val);
    return hml_val_bool(1);
}

HmlValue hml_swiss_delete(HmlValue tbl_val, HmlValue keys_val, HmlValue vals_val, HmlValue key) {
    HmlSwissHeader *hdr = hml_swiss_get_hdr(tbl_val, NULL);
    if (hdr->count == 0) return hml_val_bool(0);
    HmlArray *keys = hml_swiss_get_arr(keys_val);
    HmlArray *vals = hml_swiss_get_arr(vals_val);

    uint64_t h = hml_swiss_hash_value(key, hdr->seed);
    uint32_t slot = 0;
    int32_t d = hml_swiss_probe_find(hdr, keys, key, h, &slot);
    if (d < 0) return hml_val_bool(0);

    uint32_t last = hdr->count - 1u;
    hml_swiss_erase_slot(hdr, slot);

    /* Release deleted key/value and swap-remove dense arrays in O(1) */
    hml_release(&keys->elements[d]);
    hml_release(&vals->elements[d]);
    if ((uint32_t)d != last) {
        keys->elements[d] = keys->elements[last];
        vals->elements[d] = vals->elements[last];
        uint64_t *hashes = hml_swiss_hashes(hdr);
        uint64_t moved_h = hashes[last];
        hashes[d] = moved_h;
        hml_swiss_reseat_dense(hdr, moved_h, last, (uint32_t)d);
    }
    keys->length = (int)last;
    vals->length = (int)last;
    return hml_val_bool(1);
}

HmlValue hml_swiss_clear(HmlValue tbl_val, HmlValue keys_val, HmlValue vals_val) {
    HmlSwissHeader *hdr = hml_swiss_get_hdr(tbl_val, NULL);
    HmlArray *keys = hml_swiss_get_arr(keys_val);
    HmlArray *vals = hml_swiss_get_arr(vals_val);

    for (int i = 0; i < keys->length; i++) {
        hml_release(&keys->elements[i]);
    }
    keys->length = 0;
    for (int i = 0; i < vals->length; i++) {
        hml_release(&vals->elements[i]);
    }
    vals->length = 0;

    hdr->count = 0;
    hdr->growth_left = hml_swiss_max_load(hdr->cap);
    memset(hml_swiss_ctrl(hdr), HML_SWISS_EMPTY, (size_t)hdr->cap + HML_SWISS_GROUP_WIDTH);
    return hml_val_null();
}

/* First-class builtin wrappers */
HmlValue hml_builtin_swiss_new(HmlClosureEnv *env) {
    (void)env;
    return hml_swiss_new();
}

HmlValue hml_builtin_swiss_get(HmlClosureEnv *env, HmlValue tbl, HmlValue keys, HmlValue vals, HmlValue key) {
    (void)env;
    return hml_swiss_get(tbl, keys, vals, key);
}

HmlValue hml_builtin_swiss_has(HmlClosureEnv *env, HmlValue tbl, HmlValue keys, HmlValue key) {
    (void)env;
    return hml_swiss_has(tbl, keys, key);
}

HmlValue hml_builtin_swiss_set(HmlClosureEnv *env, HmlValue tbl, HmlValue keys, HmlValue vals,
                               HmlValue key, HmlValue val) {
    (void)env;
    return hml_swiss_set(tbl, keys, vals, key, val);
}

HmlValue hml_builtin_swiss_delete(HmlClosureEnv *env, HmlValue tbl, HmlValue keys, HmlValue vals, HmlValue key) {
    (void)env;
    return hml_swiss_delete(tbl, keys, vals, key);
}

HmlValue hml_builtin_swiss_clear(HmlClosureEnv *env, HmlValue tbl, HmlValue keys, HmlValue vals) {
    (void)env;
    return hml_swiss_clear(tbl, keys, vals);
}
