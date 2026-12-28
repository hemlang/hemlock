/*
 * Hemlock Interpreter - SIMD SwissTable Builtins
 *
 * Mirror of runtime/src/builtins_swisstable.c using src/shared/swisstable.h
 * so both backends share identical SwissTable performance and semantics.
 */

#include "internal.h"
#include "swisstable.h"
#include <math.h>
#include <string.h>

static int interp_is_numeric_type(ValueType t) {
    return t >= VAL_I8 && t <= VAL_F64;
}

static int interp_is_signed_int(ValueType t) {
    return t >= VAL_I8 && t <= VAL_I64;
}

static int64_t interp_as_i64(Value v) {
    switch (v.type) {
        case VAL_I8:  return v.as.as_i8;
        case VAL_I16: return v.as.as_i16;
        case VAL_I32: return v.as.as_i32;
        case VAL_I64: return v.as.as_i64;
        default: return 0;
    }
}

static uint64_t interp_as_u64(Value v) {
    switch (v.type) {
        case VAL_U8:  return v.as.as_u8;
        case VAL_U16: return v.as.as_u16;
        case VAL_U32: return v.as.as_u32;
        case VAL_U64: return v.as.as_u64;
        default: return 0;
    }
}

static double interp_as_f64(Value v) {
    switch (v.type) {
        case VAL_I8:  return (double)v.as.as_i8;
        case VAL_I16: return (double)v.as.as_i16;
        case VAL_I32: return (double)v.as.as_i32;
        case VAL_I64: return (double)v.as.as_i64;
        case VAL_U8:  return (double)v.as.as_u8;
        case VAL_U16: return (double)v.as.as_u16;
        case VAL_U32: return (double)v.as.as_u32;
        case VAL_U64: return (double)v.as.as_u64;
        case VAL_F32: return (double)v.as.as_f32;
        case VAL_F64: return v.as.as_f64;
        default: return 0.0;
    }
}

static inline uint64_t interp_swiss_hash_value(Value key, uint64_t seed) {
    switch (key.type) {
        case VAL_STRING: {
            String *s = key.as.as_string;
            return hml_swiss_hash_bytes(s->data, (size_t)s->length, seed);
        }
        case VAL_I8:  return hml_swiss_hash_i64(key.as.as_i8, seed);
        case VAL_I16: return hml_swiss_hash_i64(key.as.as_i16, seed);
        case VAL_I32: return hml_swiss_hash_i64(key.as.as_i32, seed);
        case VAL_I64: return hml_swiss_hash_i64(key.as.as_i64, seed);
        case VAL_U8:  return hml_swiss_hash_u64(key.as.as_u8, seed);
        case VAL_U16: return hml_swiss_hash_u64(key.as.as_u16, seed);
        case VAL_U32: return hml_swiss_hash_u64(key.as.as_u32, seed);
        case VAL_U64: return hml_swiss_hash_u64(key.as.as_u64, seed);
        case VAL_F32: return hml_swiss_hash_f64((double)key.as.as_f32, seed);
        case VAL_F64: return hml_swiss_hash_f64(key.as.as_f64, seed);
        case VAL_BOOL:
            return hml_swiss_hash_i64(key.as.as_bool ? 1 : 0, seed ^ 0x424f4f4c54414701ULL);
        case VAL_NULL:
            return seed ^ 0x4e554c4c54414702ULL;
        case VAL_RUNE:
            return hml_swiss_hash_i64((int64_t)key.as.as_rune, seed ^ 0x52554e4554414703ULL);
        default:
            return hml_swiss_hash_u64((uint64_t)(uintptr_t)key.as.as_ptr, seed ^ 0x50545254414704ULL);
    }
}

static inline int interp_swiss_keys_equal(Value a, Value b) {
    if (a.type == b.type) {
        switch (a.type) {
            case VAL_STRING: {
                String *sa = a.as.as_string;
                String *sb = b.as.as_string;
                if (sa == sb) return 1;
                return sa->length == sb->length &&
                       memcmp(sa->data, sb->data, (size_t)sa->length) == 0;
            }
            case VAL_I32:  return a.as.as_i32 == b.as.as_i32;
            case VAL_I64:  return a.as.as_i64 == b.as.as_i64;
            case VAL_I8:   return a.as.as_i8 == b.as.as_i8;
            case VAL_I16:  return a.as.as_i16 == b.as.as_i16;
            case VAL_U8:   return a.as.as_u8 == b.as.as_u8;
            case VAL_U16:  return a.as.as_u16 == b.as.as_u16;
            case VAL_U32:  return a.as.as_u32 == b.as.as_u32;
            case VAL_U64:  return a.as.as_u64 == b.as.as_u64;
            case VAL_F32:  return a.as.as_f32 == b.as.as_f32;
            case VAL_F64:  return a.as.as_f64 == b.as.as_f64;
            case VAL_BOOL: return (a.as.as_bool != 0) == (b.as.as_bool != 0);
            case VAL_NULL: return 1;
            case VAL_RUNE: return a.as.as_rune == b.as.as_rune;
            default:       return a.as.as_ptr == b.as.as_ptr;
        }
    }
    if (interp_is_numeric_type(a.type) && interp_is_numeric_type(b.type)) {
        if (a.type == VAL_F32 || a.type == VAL_F64 ||
            b.type == VAL_F32 || b.type == VAL_F64) {
            return interp_as_f64(a) == interp_as_f64(b);
        }
        int sa = interp_is_signed_int(a.type);
        int sb = interp_is_signed_int(b.type);
        if (sa && sb) return interp_as_i64(a) == interp_as_i64(b);
        if (!sa && !sb) return interp_as_u64(a) == interp_as_u64(b);
        int64_t sv = sa ? interp_as_i64(a) : interp_as_i64(b);
        uint64_t uv = sa ? interp_as_u64(b) : interp_as_u64(a);
        return sv >= 0 && (uint64_t)sv == uv;
    }
    return 0;
}

static HmlSwissHeader *interp_swiss_get_hdr(Value tbl_val, Buffer **out_buf, ExecutionContext *ctx) {
    if (tbl_val.type != VAL_BUFFER || !tbl_val.as.as_buffer ||
        atomic_load(&tbl_val.as.as_buffer->freed)) {
        runtime_error(ctx, "__swiss: invalid table handle");
        return NULL;
    }
    Buffer *buf = tbl_val.as.as_buffer;
    if ((size_t)buf->length < sizeof(HmlSwissHeader)) {
        runtime_error(ctx, "__swiss: corrupt table buffer");
        return NULL;
    }
    HmlSwissHeader *hdr = (HmlSwissHeader *)buf->data;
    if (hdr->magic != HML_SWISS_MAGIC) {
        runtime_error(ctx, "__swiss: invalid table magic");
        return NULL;
    }
    if (out_buf) *out_buf = buf;
    return hdr;
}

static Array *interp_swiss_get_arr(Value v, ExecutionContext *ctx) {
    if (v.type != VAL_ARRAY || !v.as.as_array ||
        atomic_load(&v.as.as_array->freed)) {
        runtime_error(ctx, "__swiss: expected array");
        return NULL;
    }
    return v.as.as_array;
}

static inline int32_t interp_swiss_probe_find(HmlSwissHeader *hdr, Array *keys, Value key,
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
            if (d < (uint32_t)keys->length && interp_swiss_keys_equal(keys->elements[d], key)) {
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

Value builtin_swiss_new(Value *args, int num_args, ExecutionContext *ctx) {
    (void)args;
    if (num_args != 0) {
        runtime_error(ctx, "__swiss_new() expects 0 arguments");
        return val_null();
    }
    size_t sz = hml_swiss_layout_size(HML_SWISS_INIT_CAP, NULL, NULL);
    Value v = val_buffer((int)sz);
    if (v.type != VAL_BUFFER || !v.as.as_buffer || !v.as.as_buffer->data) {
        runtime_error(ctx, "Out of memory allocating SwissTable");
        return val_null();
    }
    hml_swiss_init_mem(v.as.as_buffer->data, HML_SWISS_INIT_CAP, hml_swiss_next_seed());
    return v;
}

Value builtin_swiss_get(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 4) {
        runtime_error(ctx, "__swiss_get() expects 4 arguments");
        return val_null();
    }
    HmlSwissHeader *hdr = interp_swiss_get_hdr(args[0], NULL, ctx);
    if (!hdr) return val_null();
    if (hdr->count == 0) return val_null();
    Array *keys = interp_swiss_get_arr(args[1], ctx);
    Array *vals = interp_swiss_get_arr(args[2], ctx);
    if (!keys || !vals) return val_null();

    uint64_t h = interp_swiss_hash_value(args[3], hdr->seed);
    int32_t d = interp_swiss_probe_find(hdr, keys, args[3], h, NULL);
    if (d < 0 || d >= vals->length) return val_null();
    Value v = vals->elements[d];
    value_retain(v);
    return v;
}

Value builtin_swiss_has(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 3) {
        runtime_error(ctx, "__swiss_has() expects 3 arguments");
        return val_null();
    }
    HmlSwissHeader *hdr = interp_swiss_get_hdr(args[0], NULL, ctx);
    if (!hdr) return val_null();
    if (hdr->count == 0) return val_bool(0);
    Array *keys = interp_swiss_get_arr(args[1], ctx);
    if (!keys) return val_null();

    uint64_t h = interp_swiss_hash_value(args[2], hdr->seed);
    int32_t d = interp_swiss_probe_find(hdr, keys, args[2], h, NULL);
    return val_bool(d >= 0);
}

Value builtin_swiss_set(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 5) {
        runtime_error(ctx, "__swiss_set() expects 5 arguments");
        return val_null();
    }
    Buffer *buf = NULL;
    HmlSwissHeader *hdr = interp_swiss_get_hdr(args[0], &buf, ctx);
    Array *keys = interp_swiss_get_arr(args[1], ctx);
    Array *vals = interp_swiss_get_arr(args[2], ctx);
    if (!hdr || !keys || !vals) return val_null();

    Value key = args[3];
    Value val = args[4];

    uint64_t h = interp_swiss_hash_value(key, hdr->seed);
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
            if (d < (uint32_t)keys->length && interp_swiss_keys_equal(keys->elements[d], key)) {
                value_retain(val);
                value_release(vals->elements[d]);
                vals->elements[d] = val;
                return val_bool(0);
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

    uint32_t target_slot;
    if (hdr->growth_left == 0 || first_avail < 0) {
        uint32_t new_cap = (hdr->count < (hdr->cap >> 1)) ? hdr->cap : (hdr->cap * 2u);
        size_t new_sz = 0;
        void *new_mem = hml_swiss_rehash_alloc(hdr, new_cap, &new_sz);
        if (!new_mem) {
            runtime_error(ctx, "Out of memory resizing SwissTable");
            return val_null();
        }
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

    array_push(keys, key);
    array_push(vals, val);
    return val_bool(1);
}

Value builtin_swiss_delete(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 4) {
        runtime_error(ctx, "__swiss_delete() expects 4 arguments");
        return val_null();
    }
    HmlSwissHeader *hdr = interp_swiss_get_hdr(args[0], NULL, ctx);
    if (!hdr) return val_null();
    if (hdr->count == 0) return val_bool(0);
    Array *keys = interp_swiss_get_arr(args[1], ctx);
    Array *vals = interp_swiss_get_arr(args[2], ctx);
    if (!keys || !vals) return val_null();

    uint64_t h = interp_swiss_hash_value(args[3], hdr->seed);
    uint32_t slot = 0;
    int32_t d = interp_swiss_probe_find(hdr, keys, args[3], h, &slot);
    if (d < 0) return val_bool(0);

    uint32_t last = hdr->count - 1u;
    hml_swiss_erase_slot(hdr, slot);

    value_release(keys->elements[d]);
    value_release(vals->elements[d]);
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
    return val_bool(1);
}

Value builtin_swiss_clear(Value *args, int num_args, ExecutionContext *ctx) {
    if (num_args != 3) {
        runtime_error(ctx, "__swiss_clear() expects 3 arguments");
        return val_null();
    }
    HmlSwissHeader *hdr = interp_swiss_get_hdr(args[0], NULL, ctx);
    Array *keys = interp_swiss_get_arr(args[1], ctx);
    Array *vals = interp_swiss_get_arr(args[2], ctx);
    if (!hdr || !keys || !vals) return val_null();

    for (int i = 0; i < keys->length; i++) {
        value_release(keys->elements[i]);
    }
    keys->length = 0;
    for (int i = 0; i < vals->length; i++) {
        value_release(vals->elements[i]);
    }
    vals->length = 0;

    hdr->count = 0;
    hdr->growth_left = hml_swiss_max_load(hdr->cap);
    memset(hml_swiss_ctrl(hdr), HML_SWISS_EMPTY, (size_t)hdr->cap + HML_SWISS_GROUP_WIDTH);
    return val_null();
}
