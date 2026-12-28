/*
 * Shared SIMD JSON scanners and fast cycle-detection visited set.
 *
 * Used by both the compiled runtime (runtime/src/builtins_serialization.c)
 * and the interpreter (src/backends/interpreter/io/serialization.c).
 *
 * Every SIMD load is guarded by `s + 16 <= end` so no read ever crosses the
 * input buffer boundary (ASan / Valgrind clean).
 */
#ifndef HEMLOCK_JSON_SIMD_H
#define HEMLOCK_JSON_SIMD_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#define HML_JSON_SIMD_SSE2 1
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define HML_JSON_SIMD_NEON 1
#endif

static inline int hml_json_is_ws_byte(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

#if defined(HML_JSON_SIMD_NEON)
static inline uint16_t hml_json_neon_movemask(uint8x16_t mask) {
    static const uint8_t bit_weights[16] = {
        1, 2, 4, 8, 16, 32, 64, 128,
        1, 2, 4, 8, 16, 32, 64, 128
    };
    uint8x16_t w = vld1q_u8(bit_weights);
    uint8x16_t b = vandq_u8(mask, w);
    uint8x8_t lo = vget_low_u8(b);
    uint8x8_t hi = vget_high_u8(b);
    uint8x8_t p1 = vpadd_u8(lo, hi);
    uint8x8_t p2 = vpadd_u8(p1, p1);
    uint8x8_t p3 = vpadd_u8(p2, p2);
    return (uint16_t)vget_lane_u16(vreinterpret_u16_u8(p3), 0);
}
#endif

/* Skip RFC 8259 JSON whitespace (' ', '\t', '\n', '\r'). */
static inline const char *hml_json_skip_ws(const char *s, const char *end) {
    /* Fast path for compact JSON (most tokens have 0 or 1 leading space). */
    if (s >= end || !hml_json_is_ws_byte((unsigned char)*s)) {
        return s;
    }
    s++;
    if (s >= end || !hml_json_is_ws_byte((unsigned char)*s)) {
        return s;
    }
    s++;

#if defined(HML_JSON_SIMD_SSE2)
    const __m128i v_sp = _mm_set1_epi8(' ');
    const __m128i v_tb = _mm_set1_epi8('\t');
    const __m128i v_nl = _mm_set1_epi8('\n');
    const __m128i v_cr = _mm_set1_epi8('\r');
    while (s + 16 <= end) {
        __m128i v = _mm_loadu_si128((const __m128i *)s);
        __m128i ws = _mm_or_si128(
            _mm_or_si128(_mm_cmpeq_epi8(v, v_sp), _mm_cmpeq_epi8(v, v_tb)),
            _mm_or_si128(_mm_cmpeq_epi8(v, v_nl), _mm_cmpeq_epi8(v, v_cr)));
        unsigned int non_ws = (~(unsigned int)_mm_movemask_epi8(ws)) & 0xFFFFu;
        if (non_ws != 0) {
            return s + __builtin_ctz(non_ws);
        }
        s += 16;
    }
#elif defined(HML_JSON_SIMD_NEON)
    const uint8x16_t v_sp = vdupq_n_u8(' ');
    const uint8x16_t v_tb = vdupq_n_u8('\t');
    const uint8x16_t v_nl = vdupq_n_u8('\n');
    const uint8x16_t v_cr = vdupq_n_u8('\r');
    while (s + 16 <= end) {
        uint8x16_t v = vld1q_u8((const uint8_t *)s);
        uint8x16_t ws = vorrq_u8(
            vorrq_u8(vceqq_u8(v, v_sp), vceqq_u8(v, v_tb)),
            vorrq_u8(vceqq_u8(v, v_nl), vceqq_u8(v, v_cr)));
        unsigned int non_ws = (~(unsigned int)hml_json_neon_movemask(ws)) & 0xFFFFu;
        if (non_ws != 0) {
            return s + __builtin_ctz(non_ws);
        }
        s += 16;
    }
#endif

    while (s < end && hml_json_is_ws_byte((unsigned char)*s)) {
        s++;
    }
    return s;
}

/*
 * Scan forward inside a JSON string starting at `s` (just after opening '"')
 * until the closing '"', or '\0', or `end`. Sets *has_escapes = 1 if any '\'
 * was seen. Returns pointer to the stopping byte (or `end`).
 */
static inline const char *hml_json_scan_str_end(const char *s, const char *end,
                                                int *has_escapes) {
    int escaped = 0;

#if defined(HML_JSON_SIMD_SSE2)
    const __m128i v_quote = _mm_set1_epi8('"');
    const __m128i v_slash = _mm_set1_epi8('\\');
    const __m128i v_zero  = _mm_setzero_si128();
    for (;;) {
        while (s + 16 <= end) {
            __m128i v = _mm_loadu_si128((const __m128i *)s);
            __m128i hit = _mm_or_si128(
                _mm_or_si128(_mm_cmpeq_epi8(v, v_quote), _mm_cmpeq_epi8(v, v_slash)),
                _mm_cmpeq_epi8(v, v_zero));
            unsigned int mask = (unsigned int)_mm_movemask_epi8(hit);
            if (mask != 0) {
                s += __builtin_ctz(mask);
                if (*s == '\\') {
                    escaped = 1;
                    s++;
                    if (s < end && *s != '\0') s++;
                    continue;
                }
                *has_escapes = escaped;
                return s;
            }
            s += 16;
        }
        while (s < end && *s != '"' && *s != '\0') {
            if (*s == '\\') {
                escaped = 1;
                s++;
                if (s < end && *s != '\0') s++;
            } else {
                s++;
            }
        }
        *has_escapes = escaped;
        return s;
    }
#elif defined(HML_JSON_SIMD_NEON)
    const uint8x16_t v_quote = vdupq_n_u8('"');
    const uint8x16_t v_slash = vdupq_n_u8('\\');
    const uint8x16_t v_zero  = vdupq_n_u8(0);
    for (;;) {
        while (s + 16 <= end) {
            uint8x16_t v = vld1q_u8((const uint8_t *)s);
            uint8x16_t hit = vorrq_u8(
                vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_slash)),
                vceqq_u8(v, v_zero));
            unsigned int mask = (unsigned int)hml_json_neon_movemask(hit);
            if (mask != 0) {
                s += __builtin_ctz(mask);
                if (*s == '\\') {
                    escaped = 1;
                    s++;
                    if (s < end && *s != '\0') s++;
                    continue;
                }
                *has_escapes = escaped;
                return s;
            }
            s += 16;
        }
        while (s < end && *s != '"' && *s != '\0') {
            if (*s == '\\') {
                escaped = 1;
                s++;
                if (s < end && *s != '\0') s++;
            } else {
                s++;
            }
        }
        *has_escapes = escaped;
        return s;
    }
#else
    while (s < end && *s != '"' && *s != '\0') {
        if (*s == '\\') {
            escaped = 1;
            s++;
            if (s < end && *s != '\0') s++;
        } else {
            s++;
        }
    }
    *has_escapes = escaped;
    return s;
#endif
}

/*
 * Scan forward in a plain string being serialized to JSON until the first byte
 * that needs escaping (< 0x20, '"', '\\') — or also >= 0x80 if `stop_non_ascii`.
 * Returns pointer to that byte, or `end` if the entire span can be memcpy'd raw.
 */
static inline const char *hml_json_scan_needs_escape(const char *s, const char *end,
                                                     int stop_non_ascii) {
#if defined(HML_JSON_SIMD_SSE2)
    const __m128i v_quote = _mm_set1_epi8('"');
    const __m128i v_slash = _mm_set1_epi8('\\');
    if (stop_non_ascii) {
        const __m128i v_0x20 = _mm_set1_epi8(0x20);
        while (s + 16 <= end) {
            __m128i v = _mm_loadu_si128((const __m128i *)s);
            /* Signed compare < 0x20 catches BOTH [0x00..0x1F] and [0x80..0xFF]. */
            __m128i hit = _mm_or_si128(
                _mm_cmplt_epi8(v, v_0x20),
                _mm_or_si128(_mm_cmpeq_epi8(v, v_quote), _mm_cmpeq_epi8(v, v_slash)));
            unsigned int mask = (unsigned int)_mm_movemask_epi8(hit);
            if (mask != 0) {
                return s + __builtin_ctz(mask);
            }
            s += 16;
        }
    } else {
        const __m128i v_hi3  = _mm_set1_epi8((char)0xE0);
        const __m128i v_zero = _mm_setzero_si128();
        while (s + 16 <= end) {
            __m128i v = _mm_loadu_si128((const __m128i *)s);
            /* (c & 0xE0) == 0 iff 0x00 <= (uint8_t)c <= 0x1F */
            __m128i ctrl = _mm_cmpeq_epi8(_mm_and_si128(v, v_hi3), v_zero);
            __m128i hit = _mm_or_si128(
                ctrl,
                _mm_or_si128(_mm_cmpeq_epi8(v, v_quote), _mm_cmpeq_epi8(v, v_slash)));
            unsigned int mask = (unsigned int)_mm_movemask_epi8(hit);
            if (mask != 0) {
                return s + __builtin_ctz(mask);
            }
            s += 16;
        }
    }
#elif defined(HML_JSON_SIMD_NEON)
    const uint8x16_t v_quote = vdupq_n_u8('"');
    const uint8x16_t v_slash = vdupq_n_u8('\\');
    const uint8x16_t v_0x20  = vdupq_n_u8(0x20);
    if (stop_non_ascii) {
        const uint8x16_t v_0x80 = vdupq_n_u8(0x80);
        while (s + 16 <= end) {
            uint8x16_t v = vld1q_u8((const uint8_t *)s);
            uint8x16_t hit = vorrq_u8(
                vorrq_u8(vcltq_u8(v, v_0x20), vcgeq_u8(v, v_0x80)),
                vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_slash)));
            unsigned int mask = (unsigned int)hml_json_neon_movemask(hit);
            if (mask != 0) {
                return s + __builtin_ctz(mask);
            }
            s += 16;
        }
    } else {
        while (s + 16 <= end) {
            uint8x16_t v = vld1q_u8((const uint8_t *)s);
            uint8x16_t hit = vorrq_u8(
                vcltq_u8(v, v_0x20),
                vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_slash)));
            unsigned int mask = (unsigned int)hml_json_neon_movemask(hit);
            if (mask != 0) {
                return s + __builtin_ctz(mask);
            }
            s += 16;
        }
    }
#endif

    while (s < end) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == '"' || c == '\\' || (stop_non_ascii && c >= 0x80)) {
            return s;
        }
        s++;
    }
    return end;
}

/* ========== Fast Stack-Inline + Hash-Set Cycle Detector ========== */

#define HML_JSON_VISITED_INLINE 16

typedef struct {
    void *inline_items[HML_JSON_VISITED_INLINE];
    void **ht;          /* NULL while count <= HML_JSON_VISITED_INLINE */
    size_t ht_cap;      /* power of two when ht != NULL */
    int count;
} HmlJsonVisitedSet;

static inline void hml_json_visited_init(HmlJsonVisitedSet *set) {
    set->ht = NULL;
    set->ht_cap = 0;
    set->count = 0;
}

static inline void hml_json_visited_free(HmlJsonVisitedSet *set) {
    free(set->ht);
    set->ht = NULL;
    set->ht_cap = 0;
    set->count = 0;
}

static inline size_t hml_json_visited_hash(void *ptr) {
    uintptr_t x = (uintptr_t)ptr;
    x ^= x >> 33;
    x *= (uintptr_t)0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return (size_t)x;
}

static inline int hml_json_visited_contains(const HmlJsonVisitedSet *set, void *ptr) {
    if (!set->ht) {
        for (int i = 0; i < set->count; i++) {
            if (set->inline_items[i] == ptr) return 1;
        }
        return 0;
    }
    size_t mask = set->ht_cap - 1;
    size_t idx = hml_json_visited_hash(ptr) & mask;
    for (;;) {
        void *cur = set->ht[idx];
        if (cur == NULL) return 0;
        if (cur == ptr) return 1;
        idx = (idx + 1) & mask;
    }
}

static inline int hml_json_visited_ht_grow(HmlJsonVisitedSet *set, size_t new_cap) {
    void **new_ht = (void **)calloc(new_cap, sizeof(void *));
    if (!new_ht) return 0;
    size_t mask = new_cap - 1;
    if (set->ht) {
        for (size_t i = 0; i < set->ht_cap; i++) {
            void *p = set->ht[i];
            if (p) {
                size_t idx = hml_json_visited_hash(p) & mask;
                while (new_ht[idx] != NULL) idx = (idx + 1) & mask;
                new_ht[idx] = p;
            }
        }
        free(set->ht);
    } else {
        for (int i = 0; i < set->count; i++) {
            void *p = set->inline_items[i];
            size_t idx = hml_json_visited_hash(p) & mask;
            while (new_ht[idx] != NULL) idx = (idx + 1) & mask;
            new_ht[idx] = p;
        }
    }
    set->ht = new_ht;
    set->ht_cap = new_cap;
    return 1;
}

/* Returns 1 on success, 0 on OOM. Caller must have checked !contains(). */
static inline int hml_json_visited_push(HmlJsonVisitedSet *set, void *ptr) {
    if (!set->ht) {
        if (set->count < HML_JSON_VISITED_INLINE) {
            set->inline_items[set->count++] = ptr;
            return 1;
        }
        if (!hml_json_visited_ht_grow(set, 64)) return 0;
    } else if ((size_t)(set->count + 1) * 2 >= set->ht_cap) {
        if (!hml_json_visited_ht_grow(set, set->ht_cap * 2)) return 0;
    }
    size_t mask = set->ht_cap - 1;
    size_t idx = hml_json_visited_hash(ptr) & mask;
    while (set->ht[idx] != NULL) idx = (idx + 1) & mask;
    set->ht[idx] = ptr;
    set->count++;
    return 1;
}

/* Remove `ptr` (backward-shift deletion keeps probe chains tombstone-free). */
static inline void hml_json_visited_pop(HmlJsonVisitedSet *set, void *ptr) {
    if (!set->ht) {
        if (set->count > 0) set->count--;
        return;
    }
    size_t mask = set->ht_cap - 1;
    size_t idx = hml_json_visited_hash(ptr) & mask;
    while (set->ht[idx] != NULL) {
        if (set->ht[idx] == ptr) {
            /* Backward-shift subsequent elements in the same cluster */
            size_t hole = idx;
            size_t cur = (hole + 1) & mask;
            while (set->ht[cur] != NULL) {
                size_t home = hml_json_visited_hash(set->ht[cur]) & mask;
                /* Does `cur` belong at or before `hole` in cyclic order? */
                if (((cur - home) & mask) >= ((cur - hole) & mask)) {
                    set->ht[hole] = set->ht[cur];
                    hole = cur;
                }
                cur = (cur + 1) & mask;
            }
            set->ht[hole] = NULL;
            set->count--;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

#endif /* HEMLOCK_JSON_SIMD_H */
