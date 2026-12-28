#include "hemlock_alloc.h"
#include "json_number.h"
#include "json_string.h"
#include "obj_shape.h"
#include <math.h>
#include "internal.h"
#include <stdarg.h>
#include <stdatomic.h>
#include <inttypes.h>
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

// ========== OPTIMIZED SERIALIZATION ==========

static inline void jbuf_init(HmlJsonBuffer *buf, size_t initial_capacity) {
    buf->capacity = initial_capacity > 64 ? initial_capacity : 64;
    buf->data = hml_xmalloc(buf->capacity);
    buf->len = 0;
}

// Returns 1 on success, 0 on allocation failure
static inline int jbuf_append_char(HmlJsonBuffer *buf, char c) {
    if (!hml_json_reserve(buf, 1)) return 0;
    buf->data[buf->len++] = c;
    return 1;
}

// Returns 1 on success, 0 on allocation failure
static inline int jbuf_append_str(HmlJsonBuffer *buf, const char *s, size_t len) {
    if (!hml_json_reserve(buf, len)) return 0;
    memcpy(buf->data + buf->len, s, len);
    buf->len += len;
    return 1;
}

// Fast integer to string - write directly to buffer
// Returns 1 on success, 0 on allocation failure
static inline int jbuf_append_i64(HmlJsonBuffer *buf, int64_t val) {
    char tmp[24];
    char *p = tmp + sizeof(tmp);
    int negative = val < 0;
    // Negate in unsigned space: -INT64_MIN overflows int64_t.
    uint64_t mag = negative ? 0 - (uint64_t)val : (uint64_t)val;

    do {
        *--p = (char)('0' + (mag % 10));
        mag /= 10;
    } while (mag > 0);

    if (negative) *--p = '-';

    return jbuf_append_str(buf, p, (tmp + sizeof(tmp)) - p);
}

// Returns 1 on success, 0 on allocation failure
static inline int jbuf_append_u64(HmlJsonBuffer *buf, uint64_t val) {
    char tmp[24];
    char *p = tmp + sizeof(tmp);

    do {
        *--p = '0' + (val % 10);
        val /= 10;
    } while (val > 0);

    return jbuf_append_str(buf, p, (tmp + sizeof(tmp)) - p);
}

// Forward declaration for recursive serialization
static int serialize_to_buffer(Value val, HmlJsonBuffer *buf, SerializeVisitedSet *visited, ExecutionContext *ctx);

// Recursive serialization that writes directly to buffer
// Returns 1 on success, 0 on error (exception thrown or allocation failure)
// Shortest %g form that parses back to the same value (f32: 6-9 digits,
// f64: 15-17). Plain "%g" kept only 6 significant digits, so a
// serialize()/deserialize() round trip silently lost precision.
static int json_format_float(char *buf, size_t size, double value, int is_f32) {
    int lo = is_f32 ? 6 : 15, hi = is_f32 ? 9 : 17;
    int len = 0;
    for (int prec = lo; prec <= hi; prec++) {
        len = snprintf(buf, size, "%.*g", prec, value);
        double back = strtod(buf, NULL);
        if (is_f32 ? ((float)back == (float)value) : (back == value)) break;
    }
    return len;
}

static int serialize_to_buffer(Value val, HmlJsonBuffer *buf, SerializeVisitedSet *visited, ExecutionContext *ctx) {
    char tmp[32];

    switch (val.type) {
        case VAL_I8:
            if (!jbuf_append_i64(buf, val.as.as_i8)) goto alloc_fail;
            return 1;
        case VAL_I16:
            if (!jbuf_append_i64(buf, val.as.as_i16)) goto alloc_fail;
            return 1;
        case VAL_I32:
            if (!jbuf_append_i64(buf, val.as.as_i32)) goto alloc_fail;
            return 1;
        case VAL_I64:
            if (!jbuf_append_i64(buf, val.as.as_i64)) goto alloc_fail;
            return 1;
        case VAL_U8:
            if (!jbuf_append_u64(buf, val.as.as_u8)) goto alloc_fail;
            return 1;
        case VAL_U16:
            if (!jbuf_append_u64(buf, val.as.as_u16)) goto alloc_fail;
            return 1;
        case VAL_U32:
            if (!jbuf_append_u64(buf, val.as.as_u32)) goto alloc_fail;
            return 1;
        case VAL_U64:
            if (!jbuf_append_u64(buf, val.as.as_u64)) goto alloc_fail;
            return 1;
        case VAL_F32: {
            if (!isfinite(val.as.as_f32)) {
                throw_runtime_error(ctx, "serialize() cannot represent NaN or Infinity in JSON");
                return 0;
            }
            int len = json_format_float(tmp, sizeof(tmp), val.as.as_f32, 1);
            if (!jbuf_append_str(buf, tmp, len)) goto alloc_fail;
            return 1;
        }
        case VAL_F64: {
            if (!isfinite(val.as.as_f64)) {
                throw_runtime_error(ctx, "serialize() cannot represent NaN or Infinity in JSON");
                return 0;
            }
            int len = json_format_float(tmp, sizeof(tmp), val.as.as_f64, 0);
            if (!jbuf_append_str(buf, tmp, len)) goto alloc_fail;
            return 1;
        }
        case VAL_BOOL:
            if (val.as.as_bool) {
                if (!jbuf_append_str(buf, "true", 4)) goto alloc_fail;
            } else {
                if (!jbuf_append_str(buf, "false", 5)) goto alloc_fail;
            }
            return 1;
        case VAL_STRING: {
            String *s = val.as.as_string;
            if (!hml_json_append_quoted(buf, s->data, s->length, 0)) goto alloc_fail;
            return 1;
        }
        case VAL_NULL:
            if (!jbuf_append_str(buf, "null", 4)) goto alloc_fail;
            return 1;
        case VAL_OBJECT: {
            Object *obj = val.as.as_object;

            // Check for cycles
            if (serialize_visited_contains(visited, obj)) {
                throw_runtime_error(ctx, "serialize() detected circular reference");
                return 0;
            }
            if (!serialize_visited_add(visited, obj)) goto alloc_fail;

            if (!jbuf_append_char(buf, '{')) goto alloc_fail;

            for (int i = 0; i < obj->num_fields; i++) {
                if (i > 0) {
                    if (!jbuf_append_char(buf, ',')) goto alloc_fail;
                }

                // Field name (escaped)
                const char *name = obj->fields[i].name;
                if (!hml_json_append_quoted(buf, name, strlen(name), 0)) goto alloc_fail;
                if (!jbuf_append_char(buf, ':')) goto alloc_fail;

                // Field value
                if (!serialize_to_buffer(obj->fields[i].value, buf, visited, ctx)) {
                    hml_json_visited_pop(visited, obj);
                    return 0;
                }
            }

            if (!jbuf_append_char(buf, '}')) {
                hml_json_visited_pop(visited, obj);
                goto alloc_fail;
            }
            hml_json_visited_pop(visited, obj);
            return 1;
        }
        case VAL_ARRAY: {
            Array *arr = val.as.as_array;

            // Check for cycles
            if (serialize_visited_contains(visited, (Object*)arr)) {
                throw_runtime_error(ctx, "serialize() detected circular reference");
                return 0;
            }
            if (!serialize_visited_add(visited, (Object*)arr)) goto alloc_fail;

            if (!jbuf_append_char(buf, '[')) {
                hml_json_visited_pop(visited, (void*)arr);
                goto alloc_fail;
            }

            for (int i = 0; i < arr->length; i++) {
                if (i > 0) {
                    if (!jbuf_append_char(buf, ',')) {
                        hml_json_visited_pop(visited, (void*)arr);
                        goto alloc_fail;
                    }
                }

                if (!serialize_to_buffer(arr->elements[i], buf, visited, ctx)) {
                    hml_json_visited_pop(visited, (void*)arr);
                    return 0;
                }
            }

            if (!jbuf_append_char(buf, ']')) {
                hml_json_visited_pop(visited, (void*)arr);
                goto alloc_fail;
            }
            hml_json_visited_pop(visited, (void*)arr);
            return 1;
        }
        default:
            throw_runtime_error(ctx, "Cannot serialize value of this type");
            return 0;
    }

alloc_fail:
    throw_runtime_error(ctx, "Memory allocation failed during serialization");
    return 0;
}

// ========== SERIALIZATION VISITED SET ==========

void serialize_visited_init(SerializeVisitedSet *set) {
    hml_json_visited_init(set);
}

int serialize_visited_contains(SerializeVisitedSet *set, Object *obj) {
    return hml_json_visited_contains(set, (void*)obj);
}

// Returns 1 on success, 0 on allocation failure
int serialize_visited_add(SerializeVisitedSet *set, Object *obj) {
    return hml_json_visited_push(set, (void*)obj);
}

void serialize_visited_free(SerializeVisitedSet *set) {
    hml_json_visited_free(set);
}

// Helper to escape strings for JSON (legacy - kept for compatibility)
char* escape_json_string(const char *str) {
    int escape_count = 0;
    for (const char *p = str; *p; p++) {
        if (*p == '"' || *p == '\\' || *p == '\n' || *p == '\r' || *p == '\t') {
            escape_count++;
        }
    }

    int len = strlen(str);
    char *escaped = hml_xmalloc(len + escape_count + 1);
    char *out = escaped;

    for (const char *p = str; *p; p++) {
        if (*p == '"') {
            *out++ = '\\';
            *out++ = '"';
        } else if (*p == '\\') {
            *out++ = '\\';
            *out++ = '\\';
        } else if (*p == '\n') {
            *out++ = '\\';
            *out++ = 'n';
        } else if (*p == '\r') {
            *out++ = '\\';
            *out++ = 'r';
        } else if (*p == '\t') {
            *out++ = '\\';
            *out++ = 't';
        } else {
            *out++ = *p;
        }
    }
    *out = '\0';
    return escaped;
}

// Optimized serialize_value using the buffer-based approach
char* serialize_value(Value val, SerializeVisitedSet *visited, ExecutionContext *ctx) {
    HmlJsonBuffer buf;
    jbuf_init(&buf, 256);

    if (!serialize_to_buffer(val, &buf, visited, ctx)) {
        free(buf.data);
        return NULL;
    }

    if (!jbuf_append_char(&buf, '\0')) {
        free(buf.data);
        throw_runtime_error(ctx, "Memory allocation failed during serialization");
        return NULL;
    }
    return buf.data;
}

// SIMD-accelerated whitespace skip
void json_skip_whitespace(JSONParser *p) {
    const char *s = hml_json_skip_ws(p->input + p->pos, p->input + p->len);
    p->pos = (int)(s - p->input);
}

static int json_hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int json_parse_hex4(const char *s, uint32_t *out) {
    uint32_t value = 0;
    for (int i = 0; i < 4; i++) {
        int digit = json_hex_value(s[i]);
        if (digit < 0) return 0;
        value = (value << 4) | (uint32_t)digit;
    }
    *out = value;
    return 1;
}

// Shared raw string decoder for both JSON string values and object keys.
// Returns NULL on error (exception set on ctx).
static char *interp_json_parse_string_raw(JSONParser *p, ExecutionContext *ctx,
                                          size_t *out_len, size_t *out_cap,
                                          const char **raw_span_out, size_t *raw_span_len_out) {
    if (p->input[p->pos] != '"') {
        throw_runtime_error(ctx, "Expected '\"' in JSON");
        return NULL;
    }
    const char *quote_start = p->input + p->pos;
    p->pos++;  // skip opening quote

    const char *start = p->input + p->pos;
    const char *input_end = p->input + p->len;
    int has_escapes = 0;
    const char *s = hml_json_scan_str_end(start, input_end, &has_escapes);

    if (s >= input_end || *s != '"') {
        throw_runtime_error(ctx, "Unterminated string in JSON");
        return NULL;
    }

    size_t raw_len = (size_t)(s - start);

    if (!has_escapes) {
        char *buf = hml_xmalloc(raw_len + 1);
        memcpy(buf, start, raw_len);
        buf[raw_len] = '\0';
        p->pos += (int)(raw_len + 1);
        if (out_len) *out_len = raw_len;
        if (out_cap) *out_cap = raw_len + 1;
        if (raw_span_out) {
            *raw_span_out = quote_start;
            *raw_span_len_out = raw_len + 2;
        }
        return buf;
    }

    if (raw_span_out) {
        *raw_span_out = NULL;
        *raw_span_len_out = 0;
    }

    const char *end = s;
    char *buf = hml_xmalloc(raw_len + 1);
    char *out = buf;
    s = start;

    while (s < end) {
        if (*s == '\\') {
            s++;
            switch (*s) {
                case 'n': *out++ = '\n'; break;
                case 'r': *out++ = '\r'; break;
                case 't': *out++ = '\t'; break;
                case 'b': *out++ = '\b'; break;
                case 'f': *out++ = '\f'; break;
                case '"': *out++ = '"'; break;
                case '\\': *out++ = '\\'; break;
                case '/': *out++ = '/'; break;
                case 'u': {
                    const char *hex_start = s + 1;
                    uint32_t codepoint = 0;
                    if (end - hex_start < 4 || !json_parse_hex4(hex_start, &codepoint)) {
                        free(buf);
                        throw_runtime_error(ctx, "Invalid Unicode escape in JSON string");
                        return NULL;
                    }

                    if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
                        const char *pair_start = hex_start + 4;
                        uint32_t low_surrogate = 0;
                        if (end - pair_start < 6 || pair_start[0] != '\\' || pair_start[1] != 'u' ||
                            !json_parse_hex4(pair_start + 2, &low_surrogate) ||
                            low_surrogate < 0xDC00 || low_surrogate > 0xDFFF) {
                            free(buf);
                            throw_runtime_error(ctx, "Invalid Unicode surrogate pair in JSON string");
                            return NULL;
                        }
                        codepoint = 0x10000 + ((codepoint - 0xD800) << 10) + (low_surrogate - 0xDC00);
                        s = pair_start + 5;
                    } else {
                        if (codepoint >= 0xDC00 && codepoint <= 0xDFFF) {
                            free(buf);
                            throw_runtime_error(ctx, "Invalid Unicode surrogate pair in JSON string");
                            return NULL;
                        }
                        s = hex_start + 3;
                    }

                    if (codepoint <= 0x7F) {
                        *out++ = (char)codepoint;
                    } else if (codepoint <= 0x7FF) {
                        *out++ = (char)(0xC0 | (codepoint >> 6));
                        *out++ = (char)(0x80 | (codepoint & 0x3F));
                    } else if (codepoint <= 0xFFFF) {
                        *out++ = (char)(0xE0 | (codepoint >> 12));
                        *out++ = (char)(0x80 | ((codepoint >> 6) & 0x3F));
                        *out++ = (char)(0x80 | (codepoint & 0x3F));
                    } else if (codepoint <= 0x10FFFF) {
                        *out++ = (char)(0xF0 | (codepoint >> 18));
                        *out++ = (char)(0x80 | ((codepoint >> 12) & 0x3F));
                        *out++ = (char)(0x80 | ((codepoint >> 6) & 0x3F));
                        *out++ = (char)(0x80 | (codepoint & 0x3F));
                    } else {
                        free(buf);
                        throw_runtime_error(ctx, "Invalid Unicode code point in JSON string");
                        return NULL;
                    }
                    break;
                }
                default:
                    free(buf);
                    throw_runtime_error(ctx, "Invalid escape sequence in JSON string");
                    return NULL;
            }
            s++;
        } else {
            *out++ = *s++;
        }
    }

    *out = '\0';
    p->pos = (int)((s - p->input) + 1);
    if (out_len) *out_len = (size_t)(out - buf);
    if (out_cap) *out_cap = raw_len + 1;
    return buf;
}

// Optimized string parsing with SIMD fast path
Value json_parse_string(JSONParser *p, ExecutionContext *ctx) {
    size_t len = 0, cap = 0;
    char *buf = interp_json_parse_string_raw(p, ctx, &len, &cap, NULL, NULL);
    if (!buf) return val_null();
    return val_string_take(buf, len, cap);
}

// Optimized number parsing - parse directly without allocation
Value json_parse_number(JSONParser *p, ExecutionContext *ctx) {
    size_t consumed = 0;
    int64_t ival = 0;
    double dval = 0.0;
    HmlJsonNumKind kind = hml_json_scan_number(p->input + p->pos, &consumed, &ival, &dval);
    if (kind == HML_JSON_NUM_INVALID) {
        return throw_runtime_error(ctx, "Invalid number in JSON");
    }
    p->pos += (int)consumed;
    switch (kind) {
        case HML_JSON_NUM_I32: return val_i32((int32_t)ival);
        case HML_JSON_NUM_I64: return val_i64(ival);
        default:               return val_f64(dval);
    }
}

#define INTERP_JSON_SHAPE_MAX_FIELDS 64

typedef struct {
    int valid;
    int num_fields;
    const char *raw_keys[INTERP_JSON_SHAPE_MAX_FIELDS];
    size_t raw_key_lens[INTERP_JSON_SHAPE_MAX_FIELDS];
    char *names[INTERP_JSON_SHAPE_MAX_FIELDS];
    HmlObjShape *shared;
} InterpJsonObjShape;

static void interp_json_cleanup_fields(FieldEntry *fields, int num_fields) {
    for (int i = 0; i < num_fields; i++) {
        free(fields[i].name);
        value_release(fields[i].value);
    }
    free(fields);
}

static void interp_json_cleanup_shaped_fields(FieldEntry *fields, int num_fields) {
    for (int i = 0; i < num_fields; i++) {
        value_release(fields[i].value);
    }
    free(fields);
}

static Value interp_json_finish_object(FieldEntry *fields, int num_fields, int capacity,
                                       HmlObjShape *shared_shape) {
    Object *obj = hml_xmalloc(sizeof(Object));
    obj->fields = fields;
    obj->num_fields = num_fields;
    obj->capacity = capacity;
    obj->type_name = NULL;
    obj->ref_count = 1;
    atomic_store(&obj->freed, 0);
    obj->hash_table = NULL;
    obj->hash_capacity = 0;
    obj->is_pooled = 0;
    obj->shape = NULL;
    if (shared_shape) {
        hml_obj_shape_retain(shared_shape);
        obj->shape = shared_shape;
        obj->hash_table = shared_shape->hash_table;
        obj->hash_capacity = shared_shape->hash_capacity;
    } else if (num_fields > 8) {
        object_hash_build(obj);
    }
    return val_object(obj);
}

static Value interp_json_parse_object_tail(JSONParser *p, ExecutionContext *ctx,
                                           FieldEntry *fields, int num_fields, int capacity,
                                           InterpJsonObjShape *learn_shape) {
    int can_learn = (learn_shape != NULL);
    if (can_learn) {
        learn_shape->valid = 0;
        learn_shape->num_fields = 0;
        learn_shape->shared = NULL;
    }

    while (p->input[p->pos] != '}' && p->input[p->pos] != '\0') {
        if (num_fields >= capacity) {
            if (capacity > INT_MAX / 2 / (int)sizeof(FieldEntry)) {
                interp_json_cleanup_fields(fields, num_fields);
                return throw_runtime_error(ctx, "JSON object has too many fields");
            }
            capacity = capacity > 0 ? capacity * 2 : 8;
            FieldEntry *new_fields = realloc(fields, sizeof(FieldEntry) * (size_t)capacity);
            if (!new_fields) {
                interp_json_cleanup_fields(fields, num_fields);
                return throw_runtime_error(ctx, "Out of memory parsing JSON object");
            }
            fields = new_fields;
        }

        json_skip_whitespace(p);

        size_t key_len = 0;
        const char *raw_span = NULL;
        size_t raw_span_len = 0;
        char *key_cstr = interp_json_parse_string_raw(
            p, ctx, &key_len, NULL,
            can_learn ? &raw_span : NULL,
            can_learn ? &raw_span_len : NULL);
        if (!key_cstr || ctx->exception_state.is_throwing) {
            free(key_cstr);
            interp_json_cleanup_fields(fields, num_fields);
            return val_null();
        }

        fields[num_fields].name = key_cstr;
        if (can_learn) {
            if (num_fields < INTERP_JSON_SHAPE_MAX_FIELDS && raw_span != NULL) {
                learn_shape->raw_keys[num_fields] = raw_span;
                learn_shape->raw_key_lens[num_fields] = raw_span_len;
                learn_shape->names[num_fields] = key_cstr;
            } else {
                can_learn = 0;
            }
        }

        json_skip_whitespace(p);

        if (p->input[p->pos] != ':') {
            free(fields[num_fields].name);
            interp_json_cleanup_fields(fields, num_fields);
            return throw_runtime_error(ctx, "Expected ':' in JSON object");
        }
        p->pos++;

        json_skip_whitespace(p);

        fields[num_fields].value = json_parse_value(p, ctx);
        if (ctx->exception_state.is_throwing) {
            free(fields[num_fields].name);
            interp_json_cleanup_fields(fields, num_fields);
            return val_null();
        }
        num_fields++;

        json_skip_whitespace(p);

        if (p->input[p->pos] == ',') {
            p->pos++;
            json_skip_whitespace(p);
            if (p->input[p->pos] == '}') {
                interp_json_cleanup_fields(fields, num_fields);
                return throw_runtime_error(ctx, "Trailing comma in JSON object");
            }
        } else if (p->input[p->pos] != '}') {
            interp_json_cleanup_fields(fields, num_fields);
            return throw_runtime_error(ctx, "Expected ',' or '}' in JSON object");
        }
    }

    if (p->input[p->pos] != '}') {
        interp_json_cleanup_fields(fields, num_fields);
        return throw_runtime_error(ctx, "Unterminated object in JSON");
    }
    p->pos++;

    Value result = interp_json_finish_object(fields, num_fields, capacity, NULL);
    if (can_learn && num_fields > 0) {
        Object *tpl = result.as.as_object;
        HmlObjShape *shared = hml_obj_shape_new(num_fields, learn_shape->names,
                                                tpl->hash_table, tpl->hash_capacity);
        if (shared) {
            learn_shape->valid = 1;
            learn_shape->num_fields = num_fields;
            learn_shape->shared = shared;
        }
    }
    return result;
}

static Value interp_json_parse_object_impl(JSONParser *p, ExecutionContext *ctx,
                                           InterpJsonObjShape *learn_shape) {
    if (p->input[p->pos] != '{') {
        return throw_runtime_error(ctx, "Expected '{' in JSON");
    }
    p->pos++;

    json_skip_whitespace(p);

    if (p->input[p->pos] == '}') {
        p->pos++;
        int capacity = 4;
        FieldEntry *fields = hml_xmalloc(sizeof(FieldEntry) * (size_t)capacity);
        return interp_json_finish_object(fields, 0, capacity, NULL);
    }

    int capacity = 8;
    FieldEntry *fields = hml_xmalloc(sizeof(FieldEntry) * (size_t)capacity);
    return interp_json_parse_object_tail(p, ctx, fields, 0, capacity, learn_shape);
}

Value json_parse_object(JSONParser *p, ExecutionContext *ctx) {
    return interp_json_parse_object_impl(p, ctx, NULL);
}

static Value interp_json_parse_object_shaped(JSONParser *p, ExecutionContext *ctx,
                                             const InterpJsonObjShape *shape,
                                             int *matched_out) {
    p->pos++;
    *matched_out = 1;

    HmlObjShape *shared = shape->shared;
    int capacity = shape->num_fields;
    FieldEntry *fields = hml_xmalloc(sizeof(FieldEntry) * (size_t)capacity);
    int num_fields = 0;

    for (int k = 0; k < shape->num_fields; k++) {
        json_skip_whitespace(p);

        size_t rlen = shape->raw_key_lens[k];
        if ((size_t)p->pos + rlen > p->len ||
            memcmp(p->input + p->pos, shape->raw_keys[k], rlen) != 0) {
            *matched_out = 0;
            if (k == 0 && p->input[p->pos] == '}') {
                p->pos++;
                return interp_json_finish_object(fields, 0, capacity, NULL);
            }
            for (int j = 0; j < num_fields; j++) {
                fields[j].name = hml_xstrdup(shared->names[j]);
            }
            return interp_json_parse_object_tail(p, ctx, fields, num_fields, capacity, NULL);
        }
        p->pos += (int)rlen;

        json_skip_whitespace(p);
        if (p->input[p->pos] != ':') {
            interp_json_cleanup_shaped_fields(fields, num_fields);
            return throw_runtime_error(ctx, "Expected ':' in JSON object");
        }
        p->pos++;

        fields[k].name = shared->names[k];

        json_skip_whitespace(p);
        fields[k].value = json_parse_value(p, ctx);
        if (ctx->exception_state.is_throwing) {
            interp_json_cleanup_shaped_fields(fields, num_fields);
            return val_null();
        }
        num_fields++;

        json_skip_whitespace(p);
        char sep = p->input[p->pos];
        if (sep == ',') {
            p->pos++;
            json_skip_whitespace(p);
            if (p->input[p->pos] == '}') {
                interp_json_cleanup_shaped_fields(fields, num_fields);
                return throw_runtime_error(ctx, "Trailing comma in JSON object");
            }
            if (k + 1 == shape->num_fields) {
                *matched_out = 0;
                for (int j = 0; j < num_fields; j++) {
                    fields[j].name = hml_xstrdup(shared->names[j]);
                }
                return interp_json_parse_object_tail(p, ctx, fields, num_fields, capacity, NULL);
            }
        } else if (sep == '}') {
            p->pos++;
            if (k + 1 == shape->num_fields) {
                return interp_json_finish_object(fields, num_fields, capacity, shared);
            }
            *matched_out = 0;
            for (int j = 0; j < num_fields; j++) {
                fields[j].name = hml_xstrdup(shared->names[j]);
            }
            return interp_json_finish_object(fields, num_fields, capacity, NULL);
        } else {
            interp_json_cleanup_shaped_fields(fields, num_fields);
            return throw_runtime_error(ctx, "Expected ',' or '}' in JSON object");
        }
    }

    return interp_json_finish_object(fields, num_fields, capacity, shared);
}

Value json_parse_array(JSONParser *p, ExecutionContext *ctx) {
    if (p->input[p->pos] != '[') {
        return throw_runtime_error(ctx, "Expected '[' in JSON");
    }
    p->pos++;  // skip opening bracket

    Array *arr = array_new();

    json_skip_whitespace(p);

    // Handle empty array
    if (p->input[p->pos] == ']') {
        p->pos++;
        return val_array(arr);
    }

    InterpJsonObjShape shape;
    shape.valid = 0;
    shape.shared = NULL;
    int shape_misses = 0;

    while (p->input[p->pos] != ']' && p->input[p->pos] != '\0') {
        json_skip_whitespace(p);

        Value element;
        if (p->input[p->pos] == '{') {
            if (p->depth >= HML_MAX_JSON_DEPTH) {
                hml_obj_shape_release(shape.shared);
                array_free(arr);
                return throw_runtime_error(ctx, "JSON nesting too deep (max %d)", HML_MAX_JSON_DEPTH);
            }
            p->depth++;
            if (arr->length == 0) {
                element = interp_json_parse_object_impl(p, ctx, &shape);
            } else if (shape.valid) {
                int matched = 0;
                element = interp_json_parse_object_shaped(p, ctx, &shape, &matched);
                if (!matched && ++shape_misses >= 2) {
                    shape.valid = 0;
                    hml_obj_shape_release(shape.shared);
                    shape.shared = NULL;
                }
            } else {
                element = interp_json_parse_object_impl(p, ctx, NULL);
            }
            p->depth--;
        } else {
            element = json_parse_value(p, ctx);
        }
        if (ctx->exception_state.is_throwing) {
            hml_obj_shape_release(shape.shared);
            array_free(arr);
            return val_null();
        }
        array_push(arr, element);
        VALUE_RELEASE(element);  // array_push retained it

        json_skip_whitespace(p);

        // Check for comma
        if (p->input[p->pos] == ',') {
            p->pos++;
            json_skip_whitespace(p);
            if (p->input[p->pos] == ']') {
                hml_obj_shape_release(shape.shared);
                array_free(arr);
                return throw_runtime_error(ctx, "Trailing comma in JSON array");
            }
        } else if (p->input[p->pos] != ']') {
            hml_obj_shape_release(shape.shared);
            array_free(arr);
            return throw_runtime_error(ctx, "Expected ',' or ']' in JSON array");
        }
    }

    if (p->input[p->pos] != ']') {
        hml_obj_shape_release(shape.shared);
        array_free(arr);
        return throw_runtime_error(ctx, "Unterminated array in JSON");
    }
    p->pos++;  // skip closing bracket

    hml_obj_shape_release(shape.shared);
    return val_array(arr);
}

// Optimized json_parse_value with direct character comparisons
static Value json_parse_value_inner(JSONParser *p, ExecutionContext *ctx);

// Public entry: bound recursion on deeply nested JSON so untrusted input raises
// a catchable error instead of overflowing the C stack. depth is incremented
// per nesting level and decremented when the subtree finishes, so flat siblings
// do not accumulate.
Value json_parse_value(JSONParser *p, ExecutionContext *ctx) {
    if (p->depth >= HML_MAX_JSON_DEPTH) {
        return throw_runtime_error(ctx, "JSON nesting too deep (max %d)", HML_MAX_JSON_DEPTH);
    }
    p->depth++;
    Value v = json_parse_value_inner(p, ctx);
    p->depth--;
    return v;
}

static Value json_parse_value_inner(JSONParser *p, ExecutionContext *ctx) {
    json_skip_whitespace(p);

    const char *s = p->input + p->pos;
    char c = *s;

    switch (c) {
        case '"':
            return json_parse_string(p, ctx);
        case '{':
            return json_parse_object(p, ctx);
        case '[':
            return json_parse_array(p, ctx);
        case 't':
            if (s[1] == 'r' && s[2] == 'u' && s[3] == 'e') {
                p->pos += 4;
                return val_bool(1);
            }
            break;
        case 'f':
            if (s[1] == 'a' && s[2] == 'l' && s[3] == 's' && s[4] == 'e') {
                p->pos += 5;
                return val_bool(0);
            }
            break;
        case 'n':
            if (s[1] == 'u' && s[2] == 'l' && s[3] == 'l') {
                p->pos += 4;
                return val_null();
            }
            break;
        case '-':
        case '0': case '1': case '2': case '3': case '4':
        case '5': case '6': case '7': case '8': case '9':
            return json_parse_number(p, ctx);
    }

    return throw_runtime_error(ctx, "Unexpected character in JSON: '%c'", c);
}

// ========== OBJECT METHOD HANDLING ==========

Value call_object_method(Object *obj, const char *method, Value *args, int num_args, ExecutionContext *ctx) {
    (void)args;  // Unused for some methods

    // keys() - return array of object keys
    if (strcmp(method, "keys") == 0) {
        if (num_args != 0) {
            return throw_runtime_error(ctx, "keys() expects no arguments");
        }

        // Create array of keys
        Array *keys_array = array_new();
        for (int i = 0; i < obj->num_fields; i++) {
            Value key_val = val_string(obj->fields[i].name);
            array_push(keys_array, key_val);
            value_release(key_val);  // array_push retains, so release our reference
        }

        // Ownership of array transfers to caller via return value
        return val_array(keys_array);
    }

    // values() - return array of object field values (same order as keys())
    if (strcmp(method, "values") == 0) {
        if (num_args != 0) {
            return throw_runtime_error(ctx, "values() expects no arguments");
        }

        Array *values_array = array_new();
        for (int i = 0; i < obj->num_fields; i++) {
            array_push(values_array, obj->fields[i].value);  // array_push retains
        }
        return val_array(values_array);
    }

    // entries() - return array of [key, value] pairs (same order as keys())
    if (strcmp(method, "entries") == 0) {
        if (num_args != 0) {
            return throw_runtime_error(ctx, "entries() expects no arguments");
        }

        Array *entries_array = array_new();
        for (int i = 0; i < obj->num_fields; i++) {
            Array *pair = array_new();
            Value key_val = val_string(obj->fields[i].name);
            array_push(pair, key_val);
            value_release(key_val);
            array_push(pair, obj->fields[i].value);

            Value pair_val = val_array(pair);
            array_push(entries_array, pair_val);
            value_release(pair_val);  // entries_array now holds the only reference
        }
        return val_array(entries_array);
    }

    // has(key) - check if object has a field
    if (strcmp(method, "has") == 0) {
        if (num_args != 1) {
            return throw_runtime_error(ctx, "has() expects 1 argument (key)");
        }

        const char *key;
        char key_buf[64];
        if (args[0].type == VAL_STRING) {
            key = args[0].as.as_string->data;
        } else if (value_coerce_to_key(args[0], key_buf, sizeof(key_buf))) {
            key = key_buf;
        } else {
            return throw_runtime_error(ctx, "has() key must be a string, number, bool, or rune");
        }
        for (int i = 0; i < obj->num_fields; i++) {
            if (strcmp(obj->fields[i].name, key) == 0) {
                return val_bool(1);
            }
        }
        return val_bool(0);
    }

    // serialize() - convert object to JSON string
    if (strcmp(method, "serialize") == 0) {
        if (num_args != 0) {
            return throw_runtime_error(ctx, "serialize() expects no arguments");
        }

        SerializeVisitedSet visited;
        serialize_visited_init(&visited);

        Value obj_val = val_object(obj);
        char *json = serialize_value(obj_val, &visited, ctx);

        serialize_visited_free(&visited);

        if (json == NULL) {
            // Exception was already thrown by serialize_value
            return val_null();
        }

        Value result = val_string(json);
        free(json);

        return result;
    }

    // delete(key) - remove a field from the object
    if (strcmp(method, "delete") == 0) {
        if (num_args != 1) {
            return throw_runtime_error(ctx, "delete() expects 1 argument (key)");
        }

        const char *key;
        char key_buf[64];
        if (args[0].type == VAL_STRING) {
            key = args[0].as.as_string->data;
        } else if (value_coerce_to_key(args[0], key_buf, sizeof(key_buf))) {
            key = key_buf;
        } else {
            return throw_runtime_error(ctx, "delete() key must be a string, number, bool, or rune");
        }

        // Find the field index
        int found_index = -1;
        for (int i = 0; i < obj->num_fields; i++) {
            if (strcmp(obj->fields[i].name, key) == 0) {
                found_index = i;
                break;
            }
        }

        if (found_index == -1) {
            return val_bool(0);  // Field not found, return false
        }

        // Materialize private names & hash table before structural mutation
        object_unshare_shape(obj);

        // Release the value being deleted
        VALUE_RELEASE(obj->fields[found_index].value);

        // Free the field name
        free(obj->fields[found_index].name);

        // Shift remaining fields down
        for (int i = found_index; i < obj->num_fields - 1; i++) {
            obj->fields[i] = obj->fields[i + 1];
        }

        obj->num_fields--;

        // Rebuild hash table to reflect new indices
        if (obj->hash_table && obj->num_fields > 0) {
            // Clear hash table
            for (int i = 0; i < obj->hash_capacity; i++) {
                obj->hash_table[i] = -1;
            }
            // Rehash all remaining fields
            for (int i = 0; i < obj->num_fields; i++) {
                uint32_t hash = 5381;  // DJB2 hash
                const char *str = obj->fields[i].name;
                int c;
                while ((c = *str++)) {
                    hash = ((hash << 5) + hash) + c;
                }
                int slot = hash % obj->hash_capacity;
                while (obj->hash_table[slot] != -1) {
                    slot = (slot + 1) % obj->hash_capacity;
                }
                obj->hash_table[slot] = i;
            }
        } else if (obj->hash_table && obj->num_fields == 0) {
            // Free hash table if object is now empty
            free(obj->hash_table);
            obj->hash_table = NULL;
            obj->hash_capacity = 0;
        }

        return val_bool(1);  // Field deleted, return true
    }

    return throw_runtime_error(ctx, "Object has no method '%s'", method);
}
