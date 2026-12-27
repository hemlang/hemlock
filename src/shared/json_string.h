/* Shared JSON output buffer and string escaping for both backends. */
#ifndef HEMLOCK_JSON_STRING_H
#define HEMLOCK_JSON_STRING_H

#include "utf8.h"
#include <limits.h>
#include <stdlib.h>

typedef struct {
    char *data;
    size_t len;
    size_t capacity;
} HmlJsonBuffer;

// Length and capacity must fit in a Hemlock string, including the final NUL.
static inline int hml_json_reserve(HmlJsonBuffer *buf, size_t additional) {
    if (additional > INT_MAX - buf->len) return 0;
    size_t needed = buf->len + additional;
    if (needed <= buf->capacity) return 1;
    size_t capacity = buf->capacity > INT_MAX / 2 ? INT_MAX : buf->capacity * 2;
    if (capacity < needed) capacity = needed;
    char *data = realloc(buf->data, capacity);
    if (!data) return 0;
    buf->data = data;
    buf->capacity = capacity;
    return 1;
}

// Top-level stringify historically iterates runes. Preserve replacement of
// malformed UTF-8 there, while nested .serialize() strings retain raw bytes.
static inline int hml_json_append_quoted(HmlJsonBuffer *buf, const char *str,
                                         size_t len, int by_rune) {
    if (len > INT_MAX - 2 || !hml_json_reserve(buf, len + 2)) return 0;
    buf->data[buf->len++] = '"';
    for (size_t i = 0; i < len; i++) {
        uint32_t c = (unsigned char)str[i];
        if (by_rune && c >= 0x80) {
            if ((c & 0xc0) == 0x80) continue;
            c = hml_utf8_decode_at(str, (int)i);
            i = hml_utf8_next_start(str, (int)len, (int)i) - 1;
        }

        // A control escape consumes six bytes. Earlier escapes can exhaust
        // the initial reservation even before a run of ordinary characters.
        if (buf->capacity - buf->len < 6 && !hml_json_reserve(buf, 6)) return 0;
        char escape;
        switch (c) {
            case '"':  escape = '"';  break;
            case '\\': escape = '\\'; break;
            case '\n': escape = 'n';  break;
            case '\r': escape = 'r';  break;
            case '\t': escape = 't';  break;
            case '\b': escape = 'b';  break;
            case '\f': escape = 'f';  break;
            default:
                if (c < 0x20) {
                    static const char hex[] = "0123456789abcdef";
                    buf->data[buf->len++] = '\\';
                    buf->data[buf->len++] = 'u';
                    buf->data[buf->len++] = '0';
                    buf->data[buf->len++] = '0';
                    buf->data[buf->len++] = hex[c >> 4];
                    buf->data[buf->len++] = hex[c & 15];
                } else if (by_rune && c >= 0x80) {
                    buf->len += hml_utf8_encode(c, buf->data + buf->len);
                } else {
                    buf->data[buf->len++] = (char)c;
                }
                continue;
        }
        buf->data[buf->len++] = '\\';
        buf->data[buf->len++] = escape;
    }
    if (!hml_json_reserve(buf, 1)) return 0;
    buf->data[buf->len++] = '"';
    return 1;
}

#endif
