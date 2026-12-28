/*
 * Hemlock Shared SwissTable Core (SIMD 16-slot open addressing + dense storage)
 *
 * Used by both the interpreter and compiled runtime to back @stdlib/collections
 * HashMap and Set. All keys and values live in ordinary refcounted Hemlock
 * arrays (dense indices 0..count-1) so lifetime management, cycle detection,
 * and O(N) keys()/values()/entries() stay trivial and leak-free, while the
 * SwissTable metadata + dense hashes live in a single contiguous buffer.
 *
 * Key design points (inspired by Abseil SwissTable & Blood std/map/table.blood):
 * - 16-byte control groups probed in parallel (SSE2 / NEON / portable SWAR).
 * - Mirrored 16-byte sentinel trailer on `ctrl` so unaligned 16-byte loads at
 *   any index in [0, cap) never wrap or bounds-check.
 * - Cached 64-bit `dense_hashes[d]` so resize/rehash and swap-remove reseat
 *   NEVER rehash keys or invoke key equality.
 * - Abseil `was_never_full` erase rule: writes EMPTY instead of DELETED and
 *   refunds `growth_left` whenever every 16-slot probe window covering the
 *   erased slot already contains an EMPTY byte.
 * - Per-table salted wyhash-style 64-bit mixing (8 bytes/step for strings).
 */

#ifndef HEMLOCK_SWISSTABLE_H
#define HEMLOCK_SWISSTABLE_H

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>

#if defined(__SSE2__)
#  include <emmintrin.h>
#  define HML_SWISS_SSE2 1
#elif defined(__aarch64__) || defined(_M_ARM64)
#  include <arm_neon.h>
#  define HML_SWISS_NEON 1
#endif

#define HML_SWISS_MAGIC       0x53574953u /* "SWIS" */
#define HML_SWISS_GROUP_WIDTH 16u
#define HML_SWISS_INIT_CAP    16u

#define HML_SWISS_EMPTY       ((uint8_t)0x80u)
#define HML_SWISS_DELETED     ((uint8_t)0xFEu)

typedef struct HmlSwissHeader {
    uint32_t magic;
    uint32_t cap;         /* Power of 2, >= 16 */
    uint32_t count;       /* Live entries (matches dense keys/vals length) */
    uint32_t growth_left; /* Slots remaining before resize/rehash */
    uint64_t seed;        /* Per-table salt */
    uint32_t off_indices; /* Byte offset to uint32_t indices[cap] */
    uint32_t off_hashes;  /* Byte offset to uint64_t dense_hashes[cap] */
} HmlSwissHeader;

_Static_assert(sizeof(HmlSwissHeader) == 32, "HmlSwissHeader must be 32 bytes (16B aligned)");

static inline size_t hml_swiss_layout_size(uint32_t cap, uint32_t *out_off_indices, uint32_t *out_off_hashes) {
    uint32_t off_ctrl = (uint32_t)sizeof(HmlSwissHeader);
    uint32_t off_idx = off_ctrl + cap + HML_SWISS_GROUP_WIDTH;
    /* Align to 8 bytes for dense_hashes */
    uint32_t off_h = (off_idx + cap * (uint32_t)sizeof(uint32_t) + 7u) & ~7u;
    if (out_off_indices) *out_off_indices = off_idx;
    if (out_off_hashes) *out_off_hashes = off_h;
    return (size_t)off_h + (size_t)cap * sizeof(uint64_t);
}

static inline uint8_t *hml_swiss_ctrl(HmlSwissHeader *hdr) {
    return (uint8_t *)(hdr + 1);
}

static inline uint32_t *hml_swiss_indices(HmlSwissHeader *hdr) {
    return (uint32_t *)((uint8_t *)hdr + hdr->off_indices);
}

static inline uint64_t *hml_swiss_hashes(HmlSwissHeader *hdr) {
    return (uint64_t *)((uint8_t *)hdr + hdr->off_hashes);
}

static inline uint32_t hml_swiss_max_load(uint32_t cap) {
    /* 7/8 = 87.5% load factor (standard SwissTable) */
    return cap - (cap >> 3);
}

static inline uint64_t hml_swiss_next_seed(void) {
    static _Atomic uint64_t g_seed_ctr = 0x9e3779b97f4a7c15ULL;
    uint64_t x = atomic_fetch_add_explicit(&g_seed_ctr, 0x9e3779b97f4a7c15ULL, memory_order_relaxed);
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static inline void hml_swiss_init_mem(void *mem, uint32_t cap, uint64_t seed) {
    uint32_t off_idx = 0, off_h = 0;
    (void)hml_swiss_layout_size(cap, &off_idx, &off_h);
    HmlSwissHeader *hdr = (HmlSwissHeader *)mem;
    hdr->magic = HML_SWISS_MAGIC;
    hdr->cap = cap;
    hdr->count = 0;
    hdr->growth_left = hml_swiss_max_load(cap);
    hdr->seed = seed;
    hdr->off_indices = off_idx;
    hdr->off_hashes = off_h;
    memset(hml_swiss_ctrl(hdr), HML_SWISS_EMPTY, (size_t)cap + HML_SWISS_GROUP_WIDTH);
}

/* ========== FAST 64-BIT HASHING (WYHASH-STYLE MIX) ========== */

static inline uint64_t hml_swiss_mum(uint64_t a, uint64_t b) {
#if defined(__SIZEOF_INT128__)
    __uint128_t r = (__uint128_t)a * (__uint128_t)b;
    return (uint64_t)r ^ (uint64_t)(r >> 64);
#else
    uint64_t ha = a >> 32, la = (uint32_t)a;
    uint64_t hb = b >> 32, lb = (uint32_t)b;
    uint64_t rh = ha * hb, rm0 = ha * lb, rm1 = hb * la, rl = la * lb;
    uint64_t t = rl + (rm0 << 32);
    uint64_t c = t < rl;
    uint64_t lo = t + (rm1 << 32);
    c += lo < t;
    uint64_t hi = rh + (rm0 >> 32) + (rm1 >> 32) + c;
    return lo ^ hi;
#endif
}

static inline uint64_t hml_swiss_read8(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static inline uint64_t hml_swiss_read4(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return (uint64_t)v;
}

static inline uint64_t hml_swiss_hash_bytes(const void *data, size_t len, uint64_t seed) {
    static const uint64_t k0 = 0xa0761d6478bd642fULL;
    static const uint64_t k1 = 0xe7037ed1a0b428dbULL;
    static const uint64_t k2 = 0x8ebc6af09c88c6e3ULL;
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = seed ^ k0;
    uint64_t a, b;

    if (len <= 16) {
        if (len >= 4) {
            a = (hml_swiss_read4(p) << 32) | hml_swiss_read4(p + ((len >> 3) << 2));
            b = (hml_swiss_read4(p + len - 4) << 32) | hml_swiss_read4(p + len - 4 - ((len >> 3) << 2));
        } else if (len > 0) {
            a = ((uint64_t)p[0] << 16) | ((uint64_t)p[len >> 1] << 8) | (uint64_t)p[len - 1];
            b = 0;
        } else {
            a = 0;
            b = 0;
        }
    } else {
        size_t i = len;
        if (i > 48) {
            uint64_t s1 = h, s2 = h;
            do {
                h  = hml_swiss_mum(hml_swiss_read8(p)      ^ k1, hml_swiss_read8(p + 8)  ^ h);
                s1 = hml_swiss_mum(hml_swiss_read8(p + 16) ^ k2, hml_swiss_read8(p + 24) ^ s1);
                s2 = hml_swiss_mum(hml_swiss_read8(p + 32) ^ k0, hml_swiss_read8(p + 40) ^ s2);
                p += 48;
                i -= 48;
            } while (i > 48);
            h ^= s1 ^ s2;
        }
        while (i > 16) {
            h = hml_swiss_mum(hml_swiss_read8(p) ^ k1, hml_swiss_read8(p + 8) ^ h);
            p += 16;
            i -= 16;
        }
        a = hml_swiss_read8(p + i - 16);
        b = hml_swiss_read8(p + i - 8);
    }
    return hml_swiss_mum(k1 ^ len, hml_swiss_mum(a ^ k1, b ^ h));
}

static inline uint64_t hml_swiss_hash_i64(int64_t v, uint64_t seed) {
    uint64_t x = (uint64_t)v ^ seed ^ 0x517cc1b727220a95ULL;
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static inline uint64_t hml_swiss_hash_u64(uint64_t v, uint64_t seed) {
    /* Integers fitting in signed i64 hash identically to i64 so i32(5)==u64(5). */
    if (v <= (uint64_t)INT64_MAX) {
        return hml_swiss_hash_i64((int64_t)v, seed);
    }
    uint64_t x = v ^ seed ^ 0xd6e8feb86659fd93ULL;
    x ^= x >> 32;
    x *= 0xd6e8feb86659fd93ULL;
    x ^= x >> 32;
    return x;
}

static inline uint64_t hml_swiss_hash_f64(double d, uint64_t seed) {
    /* Exact integer floats (including -0.0) hash identically to i64 so
     * 42.0 == 42 and -0.0 == 0 collide into the exact same bucket. */
    if (isfinite(d) && trunc(d) == d &&
        d >= -9007199254740992.0 && d <= 9007199254740992.0) {
        return hml_swiss_hash_i64((int64_t)d, seed);
    }
    if (isnan(d)) {
        return hml_swiss_hash_i64(0x7ff8000000000000LL, seed ^ 0x123456789abcdef0ULL);
    }
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return hml_swiss_mum(bits ^ seed, 0x9e3779b97f4a7c15ULL);
}

/* ========== SIMD 16-SLOT CONTROL GROUP OPERATIONS ========== */

static inline uint8_t hml_swiss_h2(uint64_t hash) {
    return (uint8_t)(hash & 0x7Fu);
}

static inline uint32_t hml_swiss_h1(uint64_t hash) {
    return (uint32_t)(hash >> 7);
}

static inline uint32_t hml_swiss_match_byte(const uint8_t *group, uint8_t byte) {
#if defined(HML_SWISS_SSE2)
    __m128i ctrl = _mm_loadu_si128((const __m128i *)group);
    __m128i needle = _mm_set1_epi8((char)byte);
    return (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(ctrl, needle));
#elif defined(HML_SWISS_NEON)
    uint8x16_t ctrl = vld1q_u8(group);
    uint8x16_t cmp = vceqq_u8(ctrl, vdupq_n_u8(byte));
    static const uint8_t k_bits[16] = {
        1, 2, 4, 8, 16, 32, 64, 128,
        1, 2, 4, 8, 16, 32, 64, 128
    };
    uint8x16_t masked = vandq_u8(cmp, vld1q_u8(k_bits));
    uint8x8_t lo = vget_low_u8(masked);
    uint8x8_t hi = vget_high_u8(masked);
    return (uint32_t)vaddv_u8(lo) | ((uint32_t)vaddv_u8(hi) << 8);
#else
    uint32_t mask = 0;
    for (uint32_t i = 0; i < 16u; i++) {
        if (group[i] == byte) mask |= (1u << i);
    }
    return mask;
#endif
}

/* Matches EMPTY (0x80) or DELETED (0xFE) — i.e. high bit set! */
static inline uint32_t hml_swiss_match_empty_or_deleted(const uint8_t *group) {
#if defined(HML_SWISS_SSE2)
    __m128i ctrl = _mm_loadu_si128((const __m128i *)group);
    return (uint32_t)_mm_movemask_epi8(ctrl);
#elif defined(HML_SWISS_NEON)
    uint8x16_t ctrl = vld1q_u8(group);
    uint8x16_t cmp = vcltq_s8(vreinterpretq_s8_u8(ctrl), vdupq_n_s8(0));
    static const uint8_t k_bits[16] = {
        1, 2, 4, 8, 16, 32, 64, 128,
        1, 2, 4, 8, 16, 32, 64, 128
    };
    uint8x16_t masked = vandq_u8(cmp, vld1q_u8(k_bits));
    return (uint32_t)vaddv_u8(vget_low_u8(masked)) |
           ((uint32_t)vaddv_u8(vget_high_u8(masked)) << 8);
#else
    uint32_t mask = 0;
    for (uint32_t i = 0; i < 16u; i++) {
        if (group[i] & 0x80u) mask |= (1u << i);
    }
    return mask;
#endif
}

static inline uint32_t hml_swiss_ctz(uint32_t mask) {
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctz(mask);
#else
    uint32_t n = 0;
    while ((mask & 1u) == 0) { mask >>= 1; n++; }
    return n;
#endif
}

static inline uint32_t hml_swiss_clz16(uint32_t mask) {
    if (mask == 0) return 16u;
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_clz(mask) - 16u;
#else
    uint32_t n = 0;
    for (int i = 15; i >= 0; i--) {
        if (mask & (1u << i)) return n;
        n++;
    }
    return 16u;
#endif
}

/* Set control byte at `idx` and keep the 16-byte mirrored trailer in sync. */
static inline void hml_swiss_set_ctrl(uint8_t *ctrl, uint32_t mask, uint32_t idx, uint8_t val) {
    ctrl[idx] = val;
    /* Mirror indices 0..15 into cap..cap+15 */
    uint32_t cap = mask + 1u;
    if (idx < HML_SWISS_GROUP_WIDTH) {
        ctrl[cap + idx] = val;
    }
}

/* Find first EMPTY or DELETED slot starting from hash `h` (used on insert/rehash). */
static inline uint32_t hml_swiss_find_first_non_full(const uint8_t *ctrl, uint32_t mask, uint64_t hash) {
    uint32_t pos = hml_swiss_h1(hash) & mask;
    uint32_t step = 0;
    for (;;) {
        uint32_t m = hml_swiss_match_empty_or_deleted(ctrl + pos);
        if (m) return (pos + hml_swiss_ctz(m)) & mask;
        step += HML_SWISS_GROUP_WIDTH;
        pos = (pos + step) & mask;
    }
}

/* Rebuild/grow table purely from cached `dense_hashes[0..count-1]` (ZERO key
 * rehashing or equality checks!). Returns new allocated buffer or NULL on OOM. */
static inline void *hml_swiss_rehash_alloc(const HmlSwissHeader *old_hdr, uint32_t new_cap, size_t *out_size) {
    uint32_t off_idx = 0, off_h = 0;
    size_t sz = hml_swiss_layout_size(new_cap, &off_idx, &off_h);
    void *mem = malloc(sz);
    if (!mem) return NULL;

    hml_swiss_init_mem(mem, new_cap, old_hdr->seed);
    HmlSwissHeader *nh = (HmlSwissHeader *)mem;
    uint8_t *nctrl = hml_swiss_ctrl(nh);
    uint32_t *nidx = hml_swiss_indices(nh);
    uint64_t *nhashes = hml_swiss_hashes(nh);
    const uint64_t *ohashes = (const uint64_t *)((const uint8_t *)old_hdr + old_hdr->off_hashes);

    uint32_t count = old_hdr->count;
    uint32_t nmask = new_cap - 1u;
    if (count > 0) {
        memcpy(nhashes, ohashes, (size_t)count * sizeof(uint64_t));
        for (uint32_t d = 0; d < count; d++) {
            uint64_t h = nhashes[d];
            uint32_t slot = hml_swiss_find_first_non_full(nctrl, nmask, h);
            hml_swiss_set_ctrl(nctrl, nmask, slot, hml_swiss_h2(h));
            nidx[slot] = d;
        }
    }
    nh->count = count;
    nh->growth_left = hml_swiss_max_load(new_cap) - count;
    if (out_size) *out_size = sz;
    return mem;
}

/* Erase table slot `slot` using Abseil's `was_never_full` rule. */
static inline void hml_swiss_erase_slot(HmlSwissHeader *hdr, uint32_t slot) {
    uint32_t mask = hdr->cap - 1u;
    uint8_t *ctrl = hml_swiss_ctrl(hdr);
    uint32_t before = (slot - HML_SWISS_GROUP_WIDTH) & mask;
    uint32_t empty_before = hml_swiss_match_byte(ctrl + before, HML_SWISS_EMPTY);
    uint32_t empty_after = hml_swiss_match_byte(ctrl + slot, HML_SWISS_EMPTY);
    int was_never_full = (empty_before != 0 && empty_after != 0 &&
                          (hml_swiss_ctz(empty_after) + hml_swiss_clz16(empty_before) < HML_SWISS_GROUP_WIDTH));
    if (was_never_full) {
        hml_swiss_set_ctrl(ctrl, mask, slot, HML_SWISS_EMPTY);
        hdr->growth_left++;
    } else {
        hml_swiss_set_ctrl(ctrl, mask, slot, HML_SWISS_DELETED);
    }
    hdr->count--;
}

/* Locate dense index `target_dense` whose cached hash is `h` and rewrite its
 * table entry to `new_dense` (used after O(1) swap-remove — ZERO rehashing!). */
static inline void hml_swiss_reseat_dense(HmlSwissHeader *hdr, uint64_t h, uint32_t target_dense, uint32_t new_dense) {
    uint32_t mask = hdr->cap - 1u;
    const uint8_t *ctrl = hml_swiss_ctrl(hdr);
    uint32_t *indices = hml_swiss_indices(hdr);
    uint8_t tag = hml_swiss_h2(h);
    uint32_t pos = hml_swiss_h1(h) & mask;
    uint32_t step = 0;
    for (;;) {
        uint32_t m = hml_swiss_match_byte(ctrl + pos, tag);
        while (m) {
            uint32_t bit = hml_swiss_ctz(m);
            uint32_t slot = (pos + bit) & mask;
            if (indices[slot] == target_dense) {
                indices[slot] = new_dense;
                return;
            }
            m &= m - 1u;
        }
        step += HML_SWISS_GROUP_WIDTH;
        pos = (pos + step) & mask;
    }
}

#endif /* HEMLOCK_SWISSTABLE_H */
