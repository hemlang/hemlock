/*
 * Hemlock Shared Per-Thread Slab Allocator
 *
 * Lock-free per-thread 16 KiB slabs carved from 1 MiB mmap chunks for hot
 * small runtime allocations (objects, inline fields, strings, arrays, buffers,
 * functions, closure environments).
 *
 * Key properties:
 * - Zero mutex locks and zero atomics on the same-thread alloc/free fast path.
 * - Cross-thread frees push onto a lock-free MPSC remote freelist on the slab;
 *   owning threads drain remote frees lazily, and exiting threads orphan any
 *   slabs that still have live objects for adoption by other threads.
 * - O(1) lock-free chunk ownership test via a 2-level 48-bit VA radix bitmap,
 *   so hml_slab_free(ptr) safely handles both slab and malloc pointers without
 *   dereferencing freed memory or tracking per-allocation size.
 * - Adaptive physical memory return via MADV_DONTNEED / MADV_FREE_REUSABLE
 *   when cached empty slabs exceed clamp(peak / 4, 4 MiB, 64 MiB).
 * - Automatically bypassed under ASan/TSan, on Windows/WASM, or when
 *   HEMLOCK_RT_NOCACHE=1 is set.
 */

#ifndef HEMLOCK_SLAB_ALLOC_H
#define HEMLOCK_SLAB_ALLOC_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HML_SLAB_MAX_SIZE 256

/* Allocate `size` bytes (returns NULL on OOM). Uses per-thread slab when
 * `size <= HML_SLAB_MAX_SIZE` and slab caching is enabled, else malloc(). */
void *hml_slab_alloc(size_t size);

/* Allocate `size` bytes, aborting on OOM (checked variant like hml_xmalloc). */
void *hml_slab_xalloc(size_t size);

/* Allocate zero-initialized `size` bytes (returns NULL on OOM). */
void *hml_slab_calloc(size_t size);

/* Allocate zero-initialized `size` bytes, aborting on OOM. */
void *hml_slab_xcalloc(size_t size);

/* Duplicate a NUL-terminated string into the slab (or malloc if > max size). */
char *hml_slab_xstrdup(const char *s);

/* Free a pointer allocated by hml_slab_alloc*() OR standard malloc()/calloc().
 * Safe on NULL. Uses the 2-level radix bitmap to distinguish slab vs malloc
 * pointers in O(1) without touching the pointed-to memory. */
void hml_slab_free(void *ptr);

/* Return 1 if `ptr` belongs to a Hemlock slab chunk, 0 otherwise. */
int hml_slab_owns(const void *ptr);

#ifdef __cplusplus
}
#endif

#endif /* HEMLOCK_SLAB_ALLOC_H */
