#ifndef HEMLOCK_RUNTIME_BYTEORDER_H
#define HEMLOCK_RUNTIME_BYTEORDER_H

#include <stdint.h>
#include <string.h>

// Shared by the @stdlib/bytes builtins and typed buffer methods. Callers
// validate the access and pass a constant byte order. Fixed-size memcpy
// supports unaligned addresses without violating aliasing rules.
static inline uint16_t hml_load_u16(const void *p, int order) {
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return order == __BYTE_ORDER__ ? v : __builtin_bswap16(v);
}

static inline uint32_t hml_load_u32(const void *p, int order) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return order == __BYTE_ORDER__ ? v : __builtin_bswap32(v);
}

static inline uint64_t hml_load_u64(const void *p, int order) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return order == __BYTE_ORDER__ ? v : __builtin_bswap64(v);
}

static inline void hml_store_u16(void *p, uint16_t v, int order) {
    if (order != __BYTE_ORDER__) v = __builtin_bswap16(v);
    memcpy(p, &v, sizeof(v));
}

static inline void hml_store_u32(void *p, uint32_t v, int order) {
    if (order != __BYTE_ORDER__) v = __builtin_bswap32(v);
    memcpy(p, &v, sizeof(v));
}

static inline void hml_store_u64(void *p, uint64_t v, int order) {
    if (order != __BYTE_ORDER__) v = __builtin_bswap64(v);
    memcpy(p, &v, sizeof(v));
}

#endif
