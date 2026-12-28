/*
 * Hemlock Runtime - Serialization (JSON)
 *
 * Optimized JSON serialization and parsing:
 * - hml_serialize() - Convert values to JSON strings
 * - hml_deserialize() - Parse JSON strings to values
 *
 * Features:
 * - Cycle detection for circular references
 * - Single-allocation string building
 * - Fast path for strings without escapes
 * - Direct array/object building during parsing
 */

#include "hemlock_alloc.h"
#include "builtins_internal.h"
#include "json_number.h"
#include "json_simd.h"
#include "json_string.h"
#include "obj_shape.h"
#include <stdatomic.h>

// ========== OPTIMIZED SERIALIZATION (JSON) ==========

typedef HmlJsonVisitedSet HmlVisitedSet;

static inline void visited_init(HmlVisitedSet *set) {
    hml_json_visited_init(set);
}

static inline void visited_free(HmlVisitedSet *set) {
    hml_json_visited_free(set);
}

static inline int visited_contains(HmlVisitedSet *set, void *ptr) {
    return hml_json_visited_contains(set, ptr);
}

static inline void visited_add(HmlVisitedSet *set, void *ptr) {
    if (!hml_json_visited_push(set, ptr)) {
        hml_runtime_error("Out of memory expanding visited set");
    }
}

static inline void visited_remove(HmlVisitedSet *set, void *ptr) {
    hml_json_visited_pop(set, ptr);
}

static inline void hjbuf_init(HmlJsonBuffer *buf, size_t initial_capacity) {
    buf->capacity = initial_capacity > 64 ? initial_capacity : 64;
    buf->data = hml_xmalloc(buf->capacity);
    buf->len = 0;
}

static inline void hjbuf_ensure(HmlJsonBuffer *buf, size_t additional) {
    if (!hml_json_reserve(buf, additional)) {
        hml_runtime_error("Out of memory expanding JSON buffer");
    }
}

static inline void hjbuf_append_char(HmlJsonBuffer *buf, char c) {
    hjbuf_ensure(buf, 1);
    buf->data[buf->len++] = c;
}

static inline void hjbuf_append_str(HmlJsonBuffer *buf, const char *s, size_t len) {
    hjbuf_ensure(buf, len);
    memcpy(buf->data + buf->len, s, len);
    buf->len += len;
}

// Fast integer to string - write directly to buffer
static inline void hjbuf_append_i64(HmlJsonBuffer *buf, int64_t val) {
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
    hjbuf_append_str(buf, p, (tmp + sizeof(tmp)) - p);
}

static inline void hjbuf_append_u64(HmlJsonBuffer *buf, uint64_t val) {
    char tmp[24];
    char *p = tmp + sizeof(tmp);

    do {
        *--p = '0' + (val % 10);
        val /= 10;
    } while (val > 0);

    hjbuf_append_str(buf, p, (tmp + sizeof(tmp)) - p);
}

// Forward declaration
static const char *serialize_to_buffer_impl(HmlValue val, HmlJsonBuffer *buf, HmlVisitedSet *visited);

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

static const char *serialize_to_buffer_impl(HmlValue val, HmlJsonBuffer *buf, HmlVisitedSet *visited) {
    char tmp[32];

    switch (val.type) {
        case HML_VAL_I8:
            hjbuf_append_i64(buf, val.as.as_i8);
            return NULL;
        case HML_VAL_I16:
            hjbuf_append_i64(buf, val.as.as_i16);
            return NULL;
        case HML_VAL_I32:
            hjbuf_append_i64(buf, val.as.as_i32);
            return NULL;
        case HML_VAL_I64:
            hjbuf_append_i64(buf, val.as.as_i64);
            return NULL;
        case HML_VAL_U8:
            hjbuf_append_u64(buf, val.as.as_u8);
            return NULL;
        case HML_VAL_U16:
            hjbuf_append_u64(buf, val.as.as_u16);
            return NULL;
        case HML_VAL_U32:
            hjbuf_append_u64(buf, val.as.as_u32);
            return NULL;
        case HML_VAL_U64:
            hjbuf_append_u64(buf, val.as.as_u64);
            return NULL;
        case HML_VAL_F32: {
            if (!isfinite(val.as.as_f32)) {
                return "serialize() cannot represent NaN or Infinity in JSON";
            }
            int len = json_format_float(tmp, sizeof(tmp), val.as.as_f32, 1);
            hjbuf_append_str(buf, tmp, len);
            return NULL;
        }
        case HML_VAL_F64: {
            if (!isfinite(val.as.as_f64)) {
                return "serialize() cannot represent NaN or Infinity in JSON";
            }
            int len = json_format_float(tmp, sizeof(tmp), val.as.as_f64, 0);
            hjbuf_append_str(buf, tmp, len);
            return NULL;
        }
        case HML_VAL_BOOL:
            if (val.as.as_bool) {
                hjbuf_append_str(buf, "true", 4);
            } else {
                hjbuf_append_str(buf, "false", 5);
            }
            return NULL;
        case HML_VAL_STRING: {
            HmlString *s = val.as.as_string;
            if (!hml_json_append_quoted(buf, s->data, s->length, visited->count == 0)) {
                return "Out of memory expanding JSON buffer";
            }
            return NULL;
        }
        case HML_VAL_NULL:
            hjbuf_append_str(buf, "null", 4);
            return NULL;
        case HML_VAL_OBJECT: {
            HmlObject *obj = val.as.as_object;
            if (!obj) {
                hjbuf_append_str(buf, "null", 4);
                return NULL;
            }

            if (visited_contains(visited, obj)) {
                return "serialize() detected circular reference";
            }
            visited_add(visited, obj);

            hjbuf_append_char(buf, '{');

            for (int i = 0; i < obj->num_fields; i++) {
                if (i > 0) hjbuf_append_char(buf, ',');

                const char *name = obj->fields[i].name;
                if (!hml_json_append_quoted(buf, name, strlen(name), 0)) {
                    return "Out of memory expanding JSON buffer";
                }
                hjbuf_append_char(buf, ':');

                const char *error = serialize_to_buffer_impl(obj->fields[i].value, buf, visited);
                if (error) return error;
            }

            hjbuf_append_char(buf, '}');
            visited_remove(visited, obj);
            return NULL;
        }
        case HML_VAL_ARRAY: {
            HmlArray *arr = val.as.as_array;
            if (!arr) {
                hjbuf_append_str(buf, "null", 4);
                return NULL;
            }

            if (visited_contains(visited, arr)) {
                return "serialize() detected circular reference";
            }
            visited_add(visited, arr);

            hjbuf_append_char(buf, '[');

            for (int i = 0; i < arr->length; i++) {
                if (i > 0) hjbuf_append_char(buf, ',');

                const char *error = serialize_to_buffer_impl(arr->elements[i], buf, visited);
                if (error) return error;
            }

            hjbuf_append_char(buf, ']');
            visited_remove(visited, arr);
            return NULL;
        }
        default:
            return "Cannot serialize value of this type";
    }
}

HmlValue hml_serialize(HmlValue val) {
    HmlVisitedSet visited;
    visited_init(&visited);

    HmlJsonBuffer buf;
    hjbuf_init(&buf, 256);

    // Unwind before throwing so rejected numbers and cycles release both allocations.
    const char *error = serialize_to_buffer_impl(val, &buf, &visited);
    visited_free(&visited);
    if (error || !hml_json_reserve(&buf, 1)) {
        free(buf.data);
        hml_runtime_error("%s", error ? error : "Out of memory expanding JSON buffer");
    }
    buf.data[buf.len++] = '\0';
    return hml_val_string_owned(buf.data, buf.len - 1, buf.capacity);
}

// ========== JSON PARSER ==========

// JSON Parser state
typedef struct {
    const char *input;
    size_t len;
    int pos;
    int depth;   // current nesting depth (bounds recursion on untrusted JSON)
} HmlJSONParser;

// SIMD-accelerated whitespace skip
static inline void json_skip_whitespace(HmlJSONParser *p) {
    const char *s = hml_json_skip_ws(p->input + p->pos, p->input + p->len);
    p->pos = (int)(s - p->input);
}

// Forward declarations
static HmlValue json_parse_value(HmlJSONParser *p);
static HmlValue json_parse_value_inner(HmlJSONParser *p);
// Parse exactly four hex digits; returns 0 if any is not a hex digit.
static int json_parse_hex4(const char *s, uint32_t *out) {
    uint32_t value = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i];
        int digit;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
        else return 0;
        value = (value << 4) | (uint32_t)digit;
    }
    *out = value;
    return 1;
}

static HmlValue json_parse_string(HmlJSONParser *p);
static HmlValue json_parse_number(HmlJSONParser *p);
static HmlValue json_parse_object(HmlJSONParser *p);
static HmlValue json_parse_array(HmlJSONParser *p);

// Shared string body decoder: parses a JSON string at p->pos (must be '"'),
// returning a malloc'd NUL-terminated buffer and setting *out_len and *out_cap.
// If raw_span_out is non-NULL and the string contained no escapes, records the
// exact wire span including both quotes (for homogeneous object shape matching).
static char *json_parse_string_raw(HmlJSONParser *p, size_t *out_len, size_t *out_cap,
                                   const char **raw_span_out, size_t *raw_span_len_out) {
    if (p->input[p->pos] != '"') {
        hml_runtime_error("Expected '\"' in JSON");
    }
    const char *quote_start = p->input + p->pos;
    p->pos++;  // skip opening quote

    const char *start = p->input + p->pos;
    const char *input_end = p->input + p->len;
    int has_escapes = 0;
    const char *s = hml_json_scan_str_end(start, input_end, &has_escapes);

    if (s >= input_end || *s != '"') {
        hml_runtime_error("Unterminated string in JSON");
    }

    size_t raw_len = (size_t)(s - start);

    if (!has_escapes) {
        char *buf = malloc(raw_len + 1);
        if (!buf) {
            hml_runtime_error("Out of memory parsing JSON string");
        }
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

    // Slow path: handle escapes. The scan above found the real closing
    // quote, so every read below stays inside [start, end).
    const char *end = s;
    char *buf = malloc(raw_len + 1);
    if (!buf) {
        hml_runtime_error("Out of memory parsing JSON string");
    }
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
                        hml_runtime_error("Invalid Unicode escape in JSON string");
                    }

                    if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
                        const char *pair_start = hex_start + 4;
                        uint32_t low_surrogate = 0;
                        if (end - pair_start < 6 || pair_start[0] != '\\' || pair_start[1] != 'u' ||
                            !json_parse_hex4(pair_start + 2, &low_surrogate) ||
                            low_surrogate < 0xDC00 || low_surrogate > 0xDFFF) {
                            free(buf);
                            hml_runtime_error("Invalid Unicode surrogate pair in JSON string");
                        }
                        codepoint = 0x10000 + ((codepoint - 0xD800) << 10) + (low_surrogate - 0xDC00);
                        s = pair_start + 5;
                    } else {
                        if (codepoint >= 0xDC00 && codepoint <= 0xDFFF) {
                            free(buf);
                            hml_runtime_error("Invalid Unicode surrogate pair in JSON string");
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
                    } else {
                        *out++ = (char)(0xF0 | (codepoint >> 18));
                        *out++ = (char)(0x80 | ((codepoint >> 12) & 0x3F));
                        *out++ = (char)(0x80 | ((codepoint >> 6) & 0x3F));
                        *out++ = (char)(0x80 | (codepoint & 0x3F));
                    }
                    break;
                }
                default:
                    free(buf);
                    hml_runtime_error("Invalid escape sequence in JSON string");
            }
            s++;
        } else {
            *out++ = *s++;
        }
    }

    *out = '\0';
    p->pos = (int)((s - p->input) + 1);
    size_t len = (size_t)(out - buf);
    if (out_len) *out_len = len;
    if (out_cap) *out_cap = raw_len + 1;
    return buf;
}

// Optimized string parsing with SIMD fast path + single-allocation hml_val_string_n
static HmlValue json_parse_string(HmlJSONParser *p) {
    if (p->input[p->pos] != '"') {
        hml_runtime_error("Expected '\"' in JSON");
    }
    p->pos++;  // skip opening quote

    const char *start = p->input + p->pos;
    const char *input_end = p->input + p->len;
    int has_escapes = 0;
    const char *s = hml_json_scan_str_end(start, input_end, &has_escapes);

    if (s >= input_end || *s != '"') {
        hml_runtime_error("Unterminated string in JSON");
    }

    size_t raw_len = (size_t)(s - start);
    if (!has_escapes) {
        p->pos += (int)(raw_len + 1);
        return hml_val_string_n(start, (int32_t)raw_len);
    }

    // Rewind to opening quote for escape decoder
    p->pos--;
    size_t len = 0, cap = 0;
    char *buf = json_parse_string_raw(p, &len, &cap, NULL, NULL);
    return hml_val_string_owned(buf, len, cap);
}

// Optimized number parsing - no allocation
static HmlValue json_parse_number(HmlJSONParser *p) {
    size_t consumed = 0;
    int64_t ival = 0;
    double dval = 0.0;
    HmlJsonNumKind kind = hml_json_scan_number(p->input + p->pos, &consumed, &ival, &dval);
    if (kind == HML_JSON_NUM_INVALID) {
        hml_runtime_error("Invalid number in JSON");
    }
    p->pos += consumed;
    switch (kind) {
        case HML_JSON_NUM_I32: return hml_val_i32((int32_t)ival);
        case HML_JSON_NUM_I64: return hml_val_i64(ival);
        default:               return hml_val_f64(dval);
    }
}

#define HML_JSON_SHAPE_MAX_FIELDS 64

typedef struct {
    int valid;
    int num_fields;
    const char *raw_keys[HML_JSON_SHAPE_MAX_FIELDS];   /* wire `"key"` span in p->input */
    size_t raw_key_lens[HML_JSON_SHAPE_MAX_FIELDS];
    char *names[HML_JSON_SHAPE_MAX_FIELDS];            /* points into template obj's field names */
    HmlObjShape *shared;                               /* lazily allocated refcounted shape */
} HmlJsonObjShape;

static void json_cleanup_fields(HmlFieldEntry *fields, int num_fields) {
    for (int i = 0; i < num_fields; i++) {
        free(fields[i].name);
        hml_release(&fields[i].value);
    }
    free(fields);
}

static void json_cleanup_shaped_fields(HmlFieldEntry *fields, int num_fields) {
    for (int i = 0; i < num_fields; i++) {
        hml_release(&fields[i].value);
    }
    free(fields);
}

static HmlValue json_finish_object(HmlFieldEntry *fields, int num_fields, int capacity,
                                   HmlObjShape *shared_shape) {
    HmlObject *obj = hml_xmalloc(sizeof(HmlObject));
    obj->type_name = NULL;
    obj->fields = fields;
    obj->num_fields = num_fields;
    obj->capacity = capacity;
    obj->ref_count = 1;
    atomic_store(&obj->freed, 0);
    // Hand-built (not via obj_pool_alloc): must mark non-pooled.
    obj->is_pooled = 0;
    obj->hash_table = NULL;
    obj->hash_capacity = 0;
    obj->shape = NULL;
    if (shared_shape) {
        hml_obj_shape_retain(shared_shape);
        obj->shape = shared_shape;
        obj->hash_table = shared_shape->hash_table;
        obj->hash_capacity = shared_shape->hash_capacity;
    } else if (num_fields > 8) {
        hml_object_build_hash(obj);
    }
    HmlValue result;
    result.type = HML_VAL_OBJECT;
    result.as.as_object = obj;
    return result;
}

static HmlValue json_parse_object_tail(HmlJSONParser *p, HmlFieldEntry *fields,
                                       int num_fields, int capacity,
                                       HmlJsonObjShape *learn_shape) {
    int can_learn = (learn_shape != NULL);
    if (can_learn) {
        learn_shape->valid = 0;
        learn_shape->num_fields = 0;
        learn_shape->shared = NULL;
    }

    while (p->input[p->pos] != '}' && p->input[p->pos] != '\0') {
        json_skip_whitespace(p);

        size_t key_len = 0;
        const char *raw_span = NULL;
        size_t raw_span_len = 0;
        char *key_cstr = json_parse_string_raw(
            p, &key_len, NULL,
            can_learn ? &raw_span : NULL,
            can_learn ? &raw_span_len : NULL);
        (void)key_len;

        // Grow array if needed
        if (num_fields >= capacity) {
            if (capacity > INT_MAX / 2) {
                free(key_cstr);
                json_cleanup_fields(fields, num_fields);
                hml_runtime_error("JSON object field capacity overflow");
            }
            int new_capacity = capacity > 0 ? capacity * 2 : 8;
            HmlFieldEntry *new_fields = realloc(fields, sizeof(HmlFieldEntry) * (size_t)new_capacity);
            if (!new_fields) {
                free(key_cstr);
                json_cleanup_fields(fields, num_fields);
                hml_runtime_error("Out of memory parsing JSON object");
            }
            fields = new_fields;
            capacity = new_capacity;
        }

        fields[num_fields].name = key_cstr;
        if (can_learn) {
            if (num_fields < HML_JSON_SHAPE_MAX_FIELDS && raw_span != NULL) {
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
            json_cleanup_fields(fields, num_fields);
            hml_runtime_error("Expected ':' in JSON object");
        }
        p->pos++;

        json_skip_whitespace(p);

        // Parse value directly into the array (already has ref_count=1)
        fields[num_fields].value = json_parse_value(p);
        num_fields++;

        json_skip_whitespace(p);

        if (p->input[p->pos] == ',') {
            p->pos++;
            json_skip_whitespace(p);
            if (p->input[p->pos] == '}') {
                json_cleanup_fields(fields, num_fields);
                hml_runtime_error("Trailing comma in JSON object");
            }
        } else if (p->input[p->pos] != '}') {
            json_cleanup_fields(fields, num_fields);
            hml_runtime_error("Expected ',' or '}' in JSON object");
        }
    }

    if (p->input[p->pos] != '}') {
        json_cleanup_fields(fields, num_fields);
        hml_runtime_error("Unterminated object in JSON");
    }
    p->pos++;

    HmlValue result = json_finish_object(fields, num_fields, capacity, NULL);
    if (can_learn && num_fields > 0) {
        HmlObject *tpl = result.as.as_object;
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

static HmlValue json_parse_object_impl(HmlJSONParser *p, HmlJsonObjShape *learn_shape) {
    if (p->input[p->pos] != '{') {
        hml_runtime_error("Expected '{' in JSON");
    }
    p->pos++;

    json_skip_whitespace(p);

    if (p->input[p->pos] == '}') {
        p->pos++;
        int capacity = 4;
        HmlFieldEntry *fields = hml_xmalloc(sizeof(HmlFieldEntry) * (size_t)capacity);
        return json_finish_object(fields, 0, capacity, NULL);
    }

    int capacity = 8;
    HmlFieldEntry *fields = hml_xmalloc(sizeof(HmlFieldEntry) * (size_t)capacity);
    return json_parse_object_tail(p, fields, 0, capacity, learn_shape);
}

static HmlValue json_parse_object(HmlJSONParser *p) {
    return json_parse_object_impl(p, NULL);
}

// Fast-path shaped object parser for homogeneous object arrays.
// Matches raw `"key"` wire spans via memcmp and borrows key names + hash table
// from the shared refcounted HmlObjShape (0 key allocs, 0 hash-table allocs).
// On any schema drift, materializes names for already-parsed fields and falls
// back cleanly to json_parse_object_tail().
static HmlValue json_parse_object_shaped(HmlJSONParser *p, const HmlJsonObjShape *shape,
                                         int *matched_out) {
    p->pos++;  // caller verified p->input[p->pos] == '{'
    *matched_out = 1;

    HmlObjShape *shared = shape->shared;
    int capacity = shape->num_fields;
    HmlFieldEntry *fields = hml_xmalloc(sizeof(HmlFieldEntry) * (size_t)capacity);
    int num_fields = 0;

    for (int k = 0; k < shape->num_fields; k++) {
        json_skip_whitespace(p);

        size_t rlen = shape->raw_key_lens[k];
        if ((size_t)p->pos + rlen > p->len ||
            memcmp(p->input + p->pos, shape->raw_keys[k], rlen) != 0) {
            *matched_out = 0;
            if (k == 0 && p->input[p->pos] == '}') {
                p->pos++;
                return json_finish_object(fields, 0, capacity, NULL);
            }
            for (int j = 0; j < num_fields; j++) {
                fields[j].name = hml_xstrdup(shared->names[j]);
            }
            return json_parse_object_tail(p, fields, num_fields, capacity, NULL);
        }
        p->pos += (int)rlen;

        json_skip_whitespace(p);
        if (p->input[p->pos] != ':') {
            json_cleanup_shaped_fields(fields, num_fields);
            hml_runtime_error("Expected ':' in JSON object");
        }
        p->pos++;

        fields[k].name = shared->names[k];

        json_skip_whitespace(p);
        fields[k].value = json_parse_value(p);
        num_fields++;

        json_skip_whitespace(p);
        char sep = p->input[p->pos];
        if (sep == ',') {
            p->pos++;
            json_skip_whitespace(p);
            if (p->input[p->pos] == '}') {
                json_cleanup_shaped_fields(fields, num_fields);
                hml_runtime_error("Trailing comma in JSON object");
            }
            if (k + 1 == shape->num_fields) {
                /* Extra keys beyond learned shape: materialize names & finish via generic tail. */
                *matched_out = 0;
                for (int j = 0; j < num_fields; j++) {
                    fields[j].name = hml_xstrdup(shared->names[j]);
                }
                return json_parse_object_tail(p, fields, num_fields, capacity, NULL);
            }
        } else if (sep == '}') {
            p->pos++;
            if (k + 1 == shape->num_fields) {
                /* Exact shape match: borrow shared names + hash table (0 allocs!). */
                return json_finish_object(fields, num_fields, capacity, shared);
            }
            /* Fewer fields than learned shape: materialize names & build unshaped object. */
            *matched_out = 0;
            for (int j = 0; j < num_fields; j++) {
                fields[j].name = hml_xstrdup(shared->names[j]);
            }
            return json_finish_object(fields, num_fields, capacity, NULL);
        } else {
            json_cleanup_shaped_fields(fields, num_fields);
            hml_runtime_error("Expected ',' or '}' in JSON object");
        }
    }

    return json_finish_object(fields, num_fields, capacity, shared);
}

static HmlValue json_parse_array(HmlJSONParser *p) {
    if (p->input[p->pos] != '[') {
        hml_runtime_error("Expected '[' in JSON");
    }
    p->pos++;

    // Pre-allocate array for direct building (avoids retain/release overhead)
    int capacity = 8;
    HmlValue *elements = hml_xmalloc(sizeof(HmlValue) * capacity);
    int length = 0;

    json_skip_whitespace(p);

    if (p->input[p->pos] == ']') {
        p->pos++;
        // Build empty array directly
        HmlArray *arr = hml_xmalloc(sizeof(HmlArray));
        arr->elements = elements;
        arr->length = 0;
        arr->capacity = capacity;
        arr->ref_count = 1;
        arr->element_type = HML_VAL_NULL;
        atomic_store(&arr->freed, 0);
        arr->has_holes = 0;
        hml_record_alloc(sizeof(HmlArray));
        HmlValue result;
        result.type = HML_VAL_ARRAY;
        result.as.as_array = arr;
        return result;
    }

    HmlJsonObjShape shape;
    shape.valid = 0;
    shape.shared = NULL;
    int shape_misses = 0;

    while (p->input[p->pos] != ']' && p->input[p->pos] != '\0') {
        json_skip_whitespace(p);

        // Grow if needed
        if (length >= capacity) {
            // SECURITY: Check for integer overflow before doubling capacity
            if (capacity > INT_MAX / 2) {
                hml_obj_shape_release(shape.shared);
                for (int i = 0; i < length; i++) {
                    hml_release(&elements[i]);
                }
                free(elements);
                hml_runtime_error("JSON array capacity overflow");
            }
            int new_capacity = capacity * 2;
            HmlValue *new_elements = realloc(elements, sizeof(HmlValue) * new_capacity);
            if (!new_elements) {
                hml_obj_shape_release(shape.shared);
                for (int i = 0; i < length; i++) {
                    hml_release(&elements[i]);
                }
                free(elements);
                hml_runtime_error("Out of memory parsing JSON array");
            }
            elements = new_elements;
            capacity = new_capacity;
        }

        // Parse directly into array - value already has ref_count=1.
        // Learn homogeneous object shape on element 0 and match subsequent objects.
        if (p->input[p->pos] == '{') {
            if (p->depth >= HML_MAX_JSON_DEPTH) {
                hml_obj_shape_release(shape.shared);
                for (int i = 0; i < length; i++) hml_release(&elements[i]);
                free(elements);
                hml_runtime_error("JSON nesting too deep (max %d)", HML_MAX_JSON_DEPTH);
            }
            p->depth++;
            if (length == 0) {
                elements[length] = json_parse_object_impl(p, &shape);
            } else if (shape.valid) {
                int matched = 0;
                elements[length] = json_parse_object_shaped(p, &shape, &matched);
                if (!matched && ++shape_misses >= 2) {
                    shape.valid = 0;
                    hml_obj_shape_release(shape.shared);
                    shape.shared = NULL;
                }
            } else {
                elements[length] = json_parse_object_impl(p, NULL);
            }
            p->depth--;
        } else {
            elements[length] = json_parse_value(p);
        }
        length++;

        json_skip_whitespace(p);

        if (p->input[p->pos] == ',') {
            p->pos++;
            json_skip_whitespace(p);
            if (p->input[p->pos] == ']') {
                hml_obj_shape_release(shape.shared);
                for (int i = 0; i < length; i++) {
                    hml_release(&elements[i]);
                }
                free(elements);
                hml_runtime_error("Trailing comma in JSON array");
            }
        } else if (p->input[p->pos] != ']') {
            // Cleanup on error
            hml_obj_shape_release(shape.shared);
            for (int i = 0; i < length; i++) {
                hml_release(&elements[i]);
            }
            free(elements);
            hml_runtime_error("Expected ',' or ']' in JSON array");
        }
    }

    if (p->input[p->pos] != ']') {
        // Cleanup on error
        hml_obj_shape_release(shape.shared);
        for (int i = 0; i < length; i++) {
            hml_release(&elements[i]);
        }
        free(elements);
        hml_runtime_error("Unterminated array in JSON");
    }
    p->pos++;

    hml_obj_shape_release(shape.shared);

    // Build array directly with pre-populated elements
    HmlArray *arr = hml_xmalloc(sizeof(HmlArray));
    arr->elements = elements;
    arr->length = length;
    arr->capacity = capacity;
    arr->ref_count = 1;
    arr->element_type = HML_VAL_NULL;
    atomic_store(&arr->freed, 0);
    arr->has_holes = 0;
    hml_record_alloc(sizeof(HmlArray) + (size_t)capacity * sizeof(HmlValue));

    HmlValue result;
    result.type = HML_VAL_ARRAY;
    result.as.as_array = arr;
    return result;
}

// Optimized json_parse_value with direct character comparisons
// Public entry: bound recursion on deeply nested JSON so untrusted input raises
// a catchable error instead of overflowing the C stack. depth is incremented
// per nesting level and decremented when the subtree finishes, so flat siblings
// do not accumulate.
static HmlValue json_parse_value(HmlJSONParser *p) {
    if (p->depth >= HML_MAX_JSON_DEPTH) {
        hml_runtime_error("JSON nesting too deep (max %d)", HML_MAX_JSON_DEPTH);
    }
    p->depth++;
    HmlValue v = json_parse_value_inner(p);
    p->depth--;
    return v;
}

static HmlValue json_parse_value_inner(HmlJSONParser *p) {
    json_skip_whitespace(p);

    const char *s = p->input + p->pos;
    char c = *s;

    switch (c) {
        case '"':
            return json_parse_string(p);
        case '{':
            return json_parse_object(p);
        case '[':
            return json_parse_array(p);
        case 't':
            if (s[1] == 'r' && s[2] == 'u' && s[3] == 'e') {
                p->pos += 4;
                return hml_val_bool(1);
            }
            break;
        case 'f':
            if (s[1] == 'a' && s[2] == 'l' && s[3] == 's' && s[4] == 'e') {
                p->pos += 5;
                return hml_val_bool(0);
            }
            break;
        case 'n':
            if (s[1] == 'u' && s[2] == 'l' && s[3] == 'l') {
                p->pos += 4;
                return hml_val_null();
            }
            break;
        case '-':
        case '0': case '1': case '2': case '3': case '4':
        case '5': case '6': case '7': case '8': case '9':
            return json_parse_number(p);
    }

    hml_runtime_error("Unexpected character '%c' in JSON", c);
}

HmlValue hml_deserialize(HmlValue json_str) {
    if (json_str.type != HML_VAL_STRING || !json_str.as.as_string) {
        hml_runtime_error("deserialize() requires string argument");
    }

    HmlJSONParser parser = {
        .input = json_str.as.as_string->data,
        .len = (size_t)json_str.as.as_string->length,
        .pos = 0,
        .depth = 0
    };

    HmlValue result = json_parse_value(&parser);

    // The whole input must be one JSON value (matches the interpreter)
    json_skip_whitespace(&parser);
    if (parser.input[parser.pos] != '\0') {
        hml_release(&result);
        hml_runtime_error("Unexpected trailing characters in JSON");
    }
    return result;
}
