#include "hemlock_alloc.h"
#include "json_number.h"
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

// JSON StringBuilder - accumulates output in a single growing buffer
typedef struct {
    char *data;
    size_t len;
    size_t capacity;
} JsonBuffer;

static inline void jbuf_init(JsonBuffer *buf, size_t initial_capacity) {
    buf->capacity = initial_capacity > 64 ? initial_capacity : 64;
    buf->data = hml_xmalloc(buf->capacity);
    buf->len = 0;
}

// Returns 1 on success, 0 on allocation failure
static inline int jbuf_ensure(JsonBuffer *buf, size_t additional) {
    size_t needed = buf->len + additional;
    if (needed > buf->capacity) {
        // SECURITY: Check for overflow before doubling capacity
        if (buf->capacity > SIZE_MAX / 2) {
            return 0;  // Would overflow
        }
        // Grow by at least 2x or to fit needed
        size_t new_cap = buf->capacity * 2;
        if (new_cap < needed) new_cap = needed;
        char *new_data = realloc(buf->data, new_cap);
        if (!new_data) {
            // Allocation failed - signal error to caller
            return 0;
        }
        buf->data = new_data;
        buf->capacity = new_cap;
    }
    return 1;
}

// Returns 1 on success, 0 on allocation failure
static inline int jbuf_append_char(JsonBuffer *buf, char c) {
    if (!jbuf_ensure(buf, 1)) return 0;
    buf->data[buf->len++] = c;
    return 1;
}

// Returns 1 on success, 0 on allocation failure
static inline int jbuf_append_str(JsonBuffer *buf, const char *s, size_t len) {
    if (!jbuf_ensure(buf, len)) return 0;
    memcpy(buf->data + buf->len, s, len);
    buf->len += len;
    return 1;
}

// Fast integer to string - write directly to buffer
// Returns 1 on success, 0 on allocation failure
static inline int jbuf_append_i64(JsonBuffer *buf, int64_t val) {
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
static inline int jbuf_append_u64(JsonBuffer *buf, uint64_t val) {
    char tmp[24];
    char *p = tmp + sizeof(tmp);

    do {
        *--p = '0' + (val % 10);
        val /= 10;
    } while (val > 0);

    return jbuf_append_str(buf, p, (tmp + sizeof(tmp)) - p);
}

// Append escaped JSON string directly to buffer (single pass)
// Returns 1 on success, 0 on allocation failure
static inline int jbuf_append_escaped_string(JsonBuffer *buf, const char *str, size_t str_len) {
    if (!jbuf_append_char(buf, '"')) return 0;

    // Reserve worst-case space (every char escaped = 2x)
    if (!jbuf_ensure(buf, str_len * 2)) return 0;

    const char *end = str + str_len;
    while (str < end) {
        unsigned char c = *str++;
        switch (c) {
            case '"':  buf->data[buf->len++] = '\\'; buf->data[buf->len++] = '"'; break;
            case '\\': buf->data[buf->len++] = '\\'; buf->data[buf->len++] = '\\'; break;
            case '\n': buf->data[buf->len++] = '\\'; buf->data[buf->len++] = 'n'; break;
            case '\r': buf->data[buf->len++] = '\\'; buf->data[buf->len++] = 'r'; break;
            case '\t': buf->data[buf->len++] = '\\'; buf->data[buf->len++] = 't'; break;
            case '\b': buf->data[buf->len++] = '\\'; buf->data[buf->len++] = 'b'; break;
            case '\f': buf->data[buf->len++] = '\\'; buf->data[buf->len++] = 'f'; break;
            default:
                // Control characters (0x00-0x1F) need \uXXXX encoding
                if (c < 0x20) {
                    static const char hex[] = "0123456789abcdef";
                    if (!jbuf_ensure(buf, 6)) return 0;
                    buf->data[buf->len++] = '\\';
                    buf->data[buf->len++] = 'u';
                    buf->data[buf->len++] = '0';
                    buf->data[buf->len++] = '0';
                    buf->data[buf->len++] = hex[c >> 4];
                    buf->data[buf->len++] = hex[c & 0xF];
                } else {
                    buf->data[buf->len++] = c;
                }
                break;
        }
    }

    return jbuf_append_char(buf, '"');
}

// Forward declaration for recursive serialization
static int serialize_to_buffer(Value val, JsonBuffer *buf, SerializeVisitedSet *visited, ExecutionContext *ctx);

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

static int serialize_to_buffer(Value val, JsonBuffer *buf, SerializeVisitedSet *visited, ExecutionContext *ctx) {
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
            if (!jbuf_append_escaped_string(buf, s->data, s->length)) goto alloc_fail;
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
                if (!jbuf_append_escaped_string(buf, name, strlen(name))) goto alloc_fail;
                if (!jbuf_append_char(buf, ':')) goto alloc_fail;

                // Field value
                if (!serialize_to_buffer(obj->fields[i].value, buf, visited, ctx)) {
                    visited->count--;
                    return 0;
                }
            }

            if (!jbuf_append_char(buf, '}')) {
                visited->count--;
                goto alloc_fail;
            }
            visited->count--;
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
                visited->count--;
                goto alloc_fail;
            }

            for (int i = 0; i < arr->length; i++) {
                if (i > 0) {
                    if (!jbuf_append_char(buf, ',')) {
                        visited->count--;
                        goto alloc_fail;
                    }
                }

                if (!serialize_to_buffer(arr->elements[i], buf, visited, ctx)) {
                    visited->count--;
                    return 0;
                }
            }

            if (!jbuf_append_char(buf, ']')) {
                visited->count--;
                goto alloc_fail;
            }
            visited->count--;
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
    set->capacity = 16;
    set->count = 0;
    set->visited = hml_xmalloc(sizeof(Object*) * set->capacity);
}

int serialize_visited_contains(SerializeVisitedSet *set, Object *obj) {
    for (int i = 0; i < set->count; i++) {
        if (set->visited[i] == obj) {
            return 1;
        }
    }
    return 0;
}

// Returns 1 on success, 0 on allocation failure
int serialize_visited_add(SerializeVisitedSet *set, Object *obj) {
    if (set->count >= set->capacity) {
        // SECURITY: Check for integer overflow before doubling capacity
        if (set->capacity > INT_MAX / 2) {
            return 0;  // Would overflow
        }
        int new_capacity = set->capacity * 2;
        Object **new_visited = realloc(set->visited, sizeof(Object*) * new_capacity);
        if (!new_visited) {
            return 0;  // Allocation failure
        }
        set->visited = new_visited;
        set->capacity = new_capacity;
    }
    set->visited[set->count++] = obj;
    return 1;
}

void serialize_visited_free(SerializeVisitedSet *set) {
    free(set->visited);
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
    JsonBuffer buf;
    jbuf_init(&buf, 256);

    if (!serialize_to_buffer(val, &buf, visited, ctx)) {
        free(buf.data);
        return NULL;
    }

    // Null-terminate
    jbuf_append_char(&buf, '\0');
    return buf.data;
}

// Optimized whitespace skip
void json_skip_whitespace(JSONParser *p) {
    const char *s = p->input + p->pos;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') {
        s++;
    }
    p->pos = s - p->input;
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

// Optimized string parsing - scan first to get length, handle escapes efficiently
Value json_parse_string(JSONParser *p, ExecutionContext *ctx) {
    if (p->input[p->pos] != '"') {
        return throw_runtime_error(ctx, "Expected '\"' in JSON");
    }
    p->pos++;  // skip opening quote

    const char *start = p->input + p->pos;
    const char *s = start;

    // Fast path: scan for end quote and check if we need escape handling
    int has_escapes = 0;
    while (*s != '"' && *s != '\0') {
        if (*s == '\\') {
            has_escapes = 1;
            s++;
            if (*s) s++;
        } else {
            s++;
        }
    }

    if (*s != '"') {
        return throw_runtime_error(ctx, "Unterminated string in JSON");
    }

    size_t raw_len = s - start;

    if (!has_escapes) {
        // Fast path: no escapes, direct copy - use val_string_take to avoid double allocation
        char *buf = hml_xmalloc(raw_len + 1);
        memcpy(buf, start, raw_len);
        buf[raw_len] = '\0';
        p->pos += raw_len + 1;  // +1 for closing quote
        return val_string_take(buf, raw_len, raw_len + 1);
    }

    // Slow path: handle escapes
    char *buf = hml_xmalloc(raw_len + 1);  // Can't be larger than raw
    char *out = buf;
    s = start;

    while (*s != '"') {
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
                    if (!hex_start[0] || !hex_start[1] || !hex_start[2] || !hex_start[3]) {
                        free(buf);
                        return throw_runtime_error(ctx, "Invalid Unicode escape in JSON string");
                    }

                    uint32_t codepoint = 0;
                    if (!json_parse_hex4(hex_start, &codepoint)) {
                        free(buf);
                        return throw_runtime_error(ctx, "Invalid Unicode escape in JSON string");
                    }

                    if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
                        const char *pair_start = hex_start + 4;
                        if (pair_start[0] != '\\' || pair_start[1] != 'u') {
                            free(buf);
                            return throw_runtime_error(ctx, "Invalid Unicode surrogate pair in JSON string");
                        }

                        uint32_t low_surrogate = 0;
                        if (!pair_start[2] || !pair_start[3] || !pair_start[4] || !pair_start[5] ||
                            !json_parse_hex4(pair_start + 2, &low_surrogate) ||
                            low_surrogate < 0xDC00 || low_surrogate > 0xDFFF) {
                            free(buf);
                            return throw_runtime_error(ctx, "Invalid Unicode surrogate pair in JSON string");
                        }

                        codepoint = 0x10000 + ((codepoint - 0xD800) << 10) + (low_surrogate - 0xDC00);
                        s = pair_start + 5;
                    } else {
                        if (codepoint >= 0xDC00 && codepoint <= 0xDFFF) {
                            free(buf);
                            return throw_runtime_error(ctx, "Invalid Unicode surrogate pair in JSON string");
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
                        return throw_runtime_error(ctx, "Invalid Unicode code point in JSON string");
                    }
                    break;
                }
                default:
                    free(buf);
                    return throw_runtime_error(ctx, "Invalid escape sequence in JSON string");
            }
            s++;
        } else {
            *out++ = *s++;
        }
    }

    *out = '\0';
    p->pos = (s - p->input) + 1;  // +1 for closing quote

    // Use val_string_take to avoid double allocation
    return val_string_take(buf, out - buf, raw_len + 1);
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

Value json_parse_object(JSONParser *p, ExecutionContext *ctx) {
    if (p->input[p->pos] != '{') {
        return throw_runtime_error(ctx, "Expected '{' in JSON");
    }
    p->pos++;  // skip opening brace

    int capacity = 32;
    FieldEntry *fields = hml_xmalloc(sizeof(FieldEntry) * (size_t)capacity);
    int num_fields = 0;

    json_skip_whitespace(p);

    // Handle empty object
    if (p->input[p->pos] == '}') {
        p->pos++;
        Object *obj = hml_xmalloc(sizeof(Object));
        obj->fields = fields;
        obj->num_fields = 0;
        obj->capacity = capacity;
        obj->type_name = NULL;
        obj->ref_count = 1;  // Start with 1 - caller owns the first reference
        atomic_store(&obj->freed, 0);  // Not freed
        obj->hash_table = NULL;  // No hash table for empty objects
        obj->hash_capacity = 0;
        obj->is_pooled = 0;  // Heap-allocated, not from the object pool
        return val_object(obj);
    }

    while (p->input[p->pos] != '}' && p->input[p->pos] != '\0') {
        // Grow the fields array if needed. SECURITY: a JSON object may contain
        // any number of keys; this array previously had a hardcoded capacity of
        // 32 and was never grown, so the 33rd key overflowed the heap buffer
        // with attacker-controlled data. Guard the doubling against overflow.
        if (num_fields >= capacity) {
            if (capacity > INT_MAX / 2) {
                for (int i = 0; i < num_fields; i++) {
                    free(fields[i].name);
                    value_release(fields[i].value);
                }
                free(fields);
                return throw_runtime_error(ctx, "JSON object has too many fields");
            }
            capacity *= 2;
            FieldEntry *new_fields = realloc(fields, sizeof(FieldEntry) * (size_t)capacity);
            if (!new_fields) {
                for (int i = 0; i < num_fields; i++) {
                    free(fields[i].name);
                    value_release(fields[i].value);
                }
                free(fields);
                return throw_runtime_error(ctx, "Out of memory parsing JSON object");
            }
            fields = new_fields;
        }

        json_skip_whitespace(p);

        // Parse field name (must be a string)
        Value name_val = json_parse_string(p, ctx);
        if (ctx->exception_state.is_throwing) {
            // Clean up and propagate error
            for (int i = 0; i < num_fields; i++) {
                free(fields[i].name);
                value_release(fields[i].value);
            }
            free(fields);
            return val_null();
        }
        // Grow the field array on demand (the initial 32 is only a hint).
        if (num_fields >= capacity) {
            if (capacity > INT_MAX / 2 / (int)sizeof(FieldEntry)) {
                value_release(name_val);
                for (int i = 0; i < num_fields; i++) {
                    free(fields[i].name);
                    value_release(fields[i].value);
                }
                free(fields);
                return throw_runtime_error(ctx, "JSON object too large");
            }
            capacity *= 2;
            FieldEntry *grown = realloc(fields, sizeof(FieldEntry) * capacity);
            if (!grown) {
                value_release(name_val);
                for (int i = 0; i < num_fields; i++) {
                    free(fields[i].name);
                    value_release(fields[i].value);
                }
                free(fields);
                return throw_runtime_error(ctx, "Out of memory in JSON parse");
            }
            fields = grown;
        }
        fields[num_fields].name = hml_xstrdup(name_val.as.as_string->data);
        value_release(name_val);  // Release the temporary string after copying

        json_skip_whitespace(p);

        // Expect colon
        if (p->input[p->pos] != ':') {
            // Clean up allocated memory before error
            for (int i = 0; i < num_fields; i++) {
                free(fields[i].name);
                value_release(fields[i].value);
            }
            free(fields);
            return throw_runtime_error(ctx, "Expected ':' in JSON object");
        }
        p->pos++;

        json_skip_whitespace(p);

        // Parse field value
        fields[num_fields].value = json_parse_value(p, ctx);
        if (ctx->exception_state.is_throwing) {
            // Clean up and propagate error
            for (int i = 0; i < num_fields; i++) {
                free(fields[i].name);
                value_release(fields[i].value);
            }
            free(fields);
            return val_null();
        }
        num_fields++;

        json_skip_whitespace(p);

        // Check for comma
        if (p->input[p->pos] == ',') {
            p->pos++;
            json_skip_whitespace(p);
            if (p->input[p->pos] == '}') {
                for (int i = 0; i < num_fields; i++) {
                    free(fields[i].name);
                    value_release(fields[i].value);
                }
                free(fields);
                return throw_runtime_error(ctx, "Trailing comma in JSON object");
            }
        } else if (p->input[p->pos] != '}') {
            // Clean up allocated memory
            for (int i = 0; i < num_fields; i++) {
                free(fields[i].name);
                value_release(fields[i].value);
            }
            free(fields);
            return throw_runtime_error(ctx, "Expected ',' or '}' in JSON object");
        }
    }

    if (p->input[p->pos] != '}') {
        // Clean up allocated memory
        for (int i = 0; i < num_fields; i++) {
            free(fields[i].name);
            value_release(fields[i].value);
        }
        free(fields);
        return throw_runtime_error(ctx, "Unterminated object in JSON");
    }
    p->pos++;  // skip closing brace

    Object *obj = hml_xmalloc(sizeof(Object));
    obj->fields = fields;
    obj->num_fields = num_fields;
    obj->capacity = capacity;
    obj->type_name = NULL;
    obj->ref_count = 1;  // Start with 1 - caller owns the first reference
    atomic_store(&obj->freed, 0);  // Not freed
    obj->hash_table = NULL;
    obj->hash_capacity = 0;
    obj->is_pooled = 0;  // Heap-allocated, not from the object pool
    if (num_fields > 8) {
        object_hash_build(obj);
    }
    return val_object(obj);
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

    while (p->input[p->pos] != ']' && p->input[p->pos] != '\0') {
        json_skip_whitespace(p);

        // Parse element value
        Value element = json_parse_value(p, ctx);
        if (ctx->exception_state.is_throwing) {
            // Error already set, free array and return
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
                array_free(arr);
                return throw_runtime_error(ctx, "Trailing comma in JSON array");
            }
        } else if (p->input[p->pos] != ']') {
            array_free(arr);
            return throw_runtime_error(ctx, "Expected ',' or ']' in JSON array");
        }
    }

    if (p->input[p->pos] != ']') {
        array_free(arr);
        return throw_runtime_error(ctx, "Unterminated array in JSON");
    }
    p->pos++;  // skip closing bracket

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
