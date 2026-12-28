/*
 * Hemlock Shared Per-Thread Slab Allocator
 *
 * Modeled after per-thread 16 KiB slab allocators (mimalloc / Blood rt.slab):
 *   - 4 size classes: 32, 64, 128, 256 bytes (covers HmlArray, HmlString SSO,
 *     HmlBuffer, HmlFunction, HmlClosureEnv, HmlObject + 8 inline fields,
 *     and their interpreter equivalents).
 *   - 16 KiB slabs aligned to 16 KiB, carved from 1 MiB-aligned anonymous mmap
 *     chunks (64 slabs per chunk).
 *   - 2-level radix bitmap covering 48-bit user VA space so hml_slab_owns(ptr)
 *     is O(1), wait-free, and never dereferences freed memory.
 *   - Lock-free thread-local alloc/free fast paths; cross-thread frees push to
 *     an atomic Treiber stack (slab->remote_free) and never touch the slab
 *     again after CAS succeeds.
 *   - Adaptive physical page return via madvise(MADV_DONTNEED /
 *     MADV_FREE_REUSABLE) above clamp(peak / 4, 4 MiB, 64 MiB).
 */

#include "slab_alloc.h"
#include "hemlock_alloc.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#    define HML_SLAB_UNDER_SANITIZER 1
#  endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#  ifndef HML_SLAB_UNDER_SANITIZER
#    define HML_SLAB_UNDER_SANITIZER 1
#  endif
#endif

#if (defined(__linux__) || defined(__APPLE__)) && !defined(_WIN32) && \
    !defined(__EMSCRIPTEN__) && !defined(HML_SLAB_UNDER_SANITIZER) && \
    (UINTPTR_MAX > 0xFFFFFFFFu)
#  define HML_SLAB_ENABLED 1
#else
#  define HML_SLAB_ENABLED 0
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define HML_SLAB_LIKELY(x)   __builtin_expect(!!(x), 1)
#  define HML_SLAB_UNLIKELY(x) __builtin_expect(!!(x), 0)
#  define HML_SLAB_COLD        __attribute__((cold, noinline))
#else
#  define HML_SLAB_LIKELY(x)   (x)
#  define HML_SLAB_UNLIKELY(x) (x)
#  define HML_SLAB_COLD
#endif

#if !HML_SLAB_ENABLED

void *hml_slab_alloc(size_t size) {
    return malloc(size ? size : 1);
}

void *hml_slab_xalloc(size_t size) {
    return hml_xmalloc(size ? size : 1);
}

void *hml_slab_calloc(size_t size) {
    return calloc(1, size ? size : 1);
}

void *hml_slab_xcalloc(size_t size) {
    return hml_xcalloc(1, size ? size : 1);
}

char *hml_slab_xstrdup(const char *s) {
    return hml_xstrdup(s);
}

void hml_slab_free(void *ptr) {
    free(ptr);
}

int hml_slab_owns(const void *ptr) {
    (void)ptr;
    return 0;
}

#else /* HML_SLAB_ENABLED */

#include <pthread.h>
#include <stdatomic.h>
#include <sys/mman.h>

#ifndef MAP_ANONYMOUS
#  define MAP_ANONYMOUS MAP_ANON
#endif

#define HML_SLAB_SHIFT      14u
#define HML_SLAB_SIZE       (1u << HML_SLAB_SHIFT)       /* 16 KiB */
#define HML_SLAB_MASK       ((uintptr_t)(HML_SLAB_SIZE - 1u))

#define HML_CHUNK_SHIFT     20u
#define HML_CHUNK_SIZE      (1u << HML_CHUNK_SHIFT)      /* 1 MiB */
#define HML_CHUNK_MASK      ((uintptr_t)(HML_CHUNK_SIZE - 1u))
#define HML_SLABS_PER_CHUNK (HML_CHUNK_SIZE / HML_SLAB_SIZE) /* 64 */

#define HML_SLAB_CLASSES    4u
#define HML_SLAB_HDR_SIZE   64u
#define HML_TLS_EMPTY_CAP   4u
#define HML_FULL_SCAN_LIMIT 4u

/* Adaptive kept-slab cache bounds: clamp(peak / 4, 4 MiB, 64 MiB). */
#define HML_KEEP_MIN_BYTES  (4u * 1024u * 1024u)
#define HML_KEEP_MAX_BYTES  (64u * 1024u * 1024u)

/* 2-level radix bitmap for 48-bit user VA space (chunk = 1 MiB = 2^20):
 *   L1: bits 47..36 (4096 entries) -> pointer to L2 (65536 bits = 8 KiB)
 *   L2: bits 35..20 (1024 uint64_t words, 1 bit per 1 MiB chunk) */
#define HML_RADIX_L1_SHIFT  36u
#define HML_RADIX_L1_SIZE   4096u
#define HML_RADIX_L2_WORDS  1024u

#define HML_SLAB_FLAG_FULL  1u

static const uint32_t k_class_sizes[HML_SLAB_CLASSES] = { 32u, 64u, 128u, 256u };
static const uint32_t k_class_first_off[HML_SLAB_CLASSES] = { 64u, 64u, 128u, 256u };

typedef struct HmlSlabTls HmlSlabTls;

typedef struct HmlSlab {
    struct HmlSlab *next;
    struct HmlSlab *prev;
    _Atomic(HmlSlabTls *) owner;
    void *local_free;
    _Atomic(void *) remote_free;
    uint32_t class_idx;
    uint32_t obj_size;
    uint32_t local_used;
    uint32_t bump_next;
    uint32_t total_slots;
    uint32_t flags;
} HmlSlab;

_Static_assert(sizeof(HmlSlab) <= HML_SLAB_HDR_SIZE, "HmlSlab header must fit in 64 bytes");

struct HmlSlabTls {
    HmlSlab *partial[HML_SLAB_CLASSES];
    HmlSlab *full[HML_SLAB_CLASSES];
    HmlSlab *full_tail[HML_SLAB_CLASSES];
    HmlSlab *empty_cache;
    uint32_t empty_count;
};

/* Global state (only touched on cold paths: chunk mmap, slab recycle, thread exit). */
static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_tls_key;
static pthread_mutex_t g_global_lock = PTHREAD_MUTEX_INITIALIZER;

static int g_slab_disabled = 0;  /* Set if HEMLOCK_RT_NOCACHE=1 */
static int g_slab_scrub = 0;     /* Set if HEMLOCK_RT_SCRUB=1 */

/* 2-level radix bitmap (monotonically set 0 -> 1; L2 tables live until process exit). */
static _Atomic(_Atomic uint64_t *) g_radix_l1[HML_RADIX_L1_SIZE];

/* Global recycled slabs:
 *   g_global_hot:  empty slabs with physical pages still resident
 *   g_global_cold: empty slabs whose pages were returned via madvise()
 *   g_orphans[c]:  non-empty slabs orphaned by exited threads, awaiting adoption */
static HmlSlab *g_global_hot = NULL;
static HmlSlab *g_global_cold = NULL;
static HmlSlab *g_orphans[HML_SLAB_CLASSES] = { NULL };

/* Bump cursor into the most recently mapped 1 MiB chunk so unfaulted slabs
 * stay at 0 RSS until actually handed out. Protected by g_global_lock. */
static uintptr_t g_chunk_cur = 0;
static uint32_t g_chunk_rem = 0;

static size_t g_live_bytes = 0;     /* Bytes currently assigned to active/orphan slabs */
static size_t g_peak_bytes = 0;     /* High-water mark of g_live_bytes */
static size_t g_hot_bytes = 0;      /* Bytes resident in g_global_hot */

static _Thread_local HmlSlabTls *t_slab_tls = NULL;
static _Thread_local int t_tls_exiting = 0;

/* ========== LINKED LIST HELPERS ========== */

static inline void list_push(HmlSlab **head, HmlSlab *s) {
    s->prev = NULL;
    s->next = *head;
    if (*head) (*head)->prev = s;
    *head = s;
}

static inline void list_remove(HmlSlab **head, HmlSlab *s) {
    if (s->prev) {
        s->prev->next = s->next;
    } else if (*head == s) {
        *head = s->next;
    }
    if (s->next) {
        s->next->prev = s->prev;
    }
    s->prev = NULL;
    s->next = NULL;
}

static inline void full_push_tail(HmlSlabTls *tls, uint32_t cls, HmlSlab *s) {
    s->flags |= HML_SLAB_FLAG_FULL;
    s->next = NULL;
    s->prev = tls->full_tail[cls];
    if (tls->full_tail[cls]) {
        tls->full_tail[cls]->next = s;
    } else {
        tls->full[cls] = s;
    }
    tls->full_tail[cls] = s;
}

static inline void full_remove(HmlSlabTls *tls, uint32_t cls, HmlSlab *s) {
    if (s->prev) {
        s->prev->next = s->next;
    } else if (tls->full[cls] == s) {
        tls->full[cls] = s->next;
    }
    if (s->next) {
        s->next->prev = s->prev;
    } else if (tls->full_tail[cls] == s) {
        tls->full_tail[cls] = s->prev;
    }
    s->prev = NULL;
    s->next = NULL;
    s->flags &= ~HML_SLAB_FLAG_FULL;
}

/* ========== RADIX BITMAP ========== */

static inline int radix_contains(const void *ptr) {
    uintptr_t addr = (uintptr_t)ptr;
    if (HML_SLAB_UNLIKELY((addr >> 48) != 0)) return 0;
    size_t l1 = (size_t)((addr >> HML_RADIX_L1_SHIFT) & (HML_RADIX_L1_SIZE - 1u));
    _Atomic uint64_t *l2 = atomic_load_explicit(&g_radix_l1[l1], memory_order_acquire);
    if (HML_SLAB_UNLIKELY(!l2)) return 0;
    size_t chunk_idx = (size_t)((addr >> HML_CHUNK_SHIFT) & 0xFFFFu);
    uint64_t word = atomic_load_explicit(&l2[chunk_idx >> 6], memory_order_relaxed);
    return (int)((word >> (chunk_idx & 63u)) & 1u);
}

/* Caller must hold g_global_lock. */
static int radix_register_chunk(uintptr_t chunk_base) {
    if ((chunk_base >> 48) != 0) return 0;
    size_t l1 = (size_t)((chunk_base >> HML_RADIX_L1_SHIFT) & (HML_RADIX_L1_SIZE - 1u));
    _Atomic uint64_t *l2 = atomic_load_explicit(&g_radix_l1[l1], memory_order_relaxed);
    if (!l2) {
        void *mem = mmap(NULL, HML_RADIX_L2_WORDS * sizeof(uint64_t),
                         PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) return 0;
        l2 = (_Atomic uint64_t *)mem;
        atomic_store_explicit(&g_radix_l1[l1], l2, memory_order_release);
    }
    size_t chunk_idx = (size_t)((chunk_base >> HML_CHUNK_SHIFT) & 0xFFFFu);
    uint64_t bit = (uint64_t)1u << (chunk_idx & 63u);
    atomic_fetch_or_explicit(&l2[chunk_idx >> 6], bit, memory_order_release);
    return 1;
}

/* ========== OS PAGE RETURN ========== */

static void slab_madvise_dontneed(HmlSlab *slab) {
    if (g_slab_scrub) return;
#if defined(__APPLE__) && defined(MADV_FREE_REUSABLE)
    (void)madvise((void *)slab, HML_SLAB_SIZE, MADV_FREE_REUSABLE);
#elif defined(MADV_DONTNEED)
    (void)madvise((void *)slab, HML_SLAB_SIZE, MADV_DONTNEED);
#else
    (void)slab;
#endif
}

static size_t adaptive_keep_cap(void) {
    size_t cap = g_peak_bytes / 4u;
    if (cap < HML_KEEP_MIN_BYTES) cap = HML_KEEP_MIN_BYTES;
    if (cap > HML_KEEP_MAX_BYTES) cap = HML_KEEP_MAX_BYTES;
    return cap;
}

/* ========== REMOTE DRAIN & INITIALIZATION ========== */

static inline uint32_t slab_drain_remote(HmlSlab *slab) {
    void *list = atomic_exchange_explicit(&slab->remote_free, NULL, memory_order_acquire);
    if (!list) return 0;
    uint32_t drained = 0;
    void *cur = list;
    while (cur) {
        void *next = *(void **)cur;
        *(void **)cur = slab->local_free;
        slab->local_free = cur;
        drained++;
        cur = next;
    }
    slab->local_used -= drained;
    return drained;
}

static void slab_init_for_class(HmlSlab *slab, HmlSlabTls *owner, uint32_t cls) {
    uint32_t obj_size = k_class_sizes[cls];
    uint32_t first_off = k_class_first_off[cls];
    slab->next = NULL;
    slab->prev = NULL;
    atomic_store_explicit(&slab->owner, owner, memory_order_release);
    slab->local_free = NULL;
    atomic_store_explicit(&slab->remote_free, NULL, memory_order_relaxed);
    slab->class_idx = cls;
    slab->obj_size = obj_size;
    slab->local_used = 0;
    slab->bump_next = first_off;
    slab->total_slots = (HML_SLAB_SIZE - first_off) / obj_size;
    slab->flags = 0;
}

/* ========== GLOBAL SLAB ACQUIRE / RETURN (COLD PATHS) ========== */

/* Caller must hold g_global_lock. Carves a 1 MiB-aligned anonymous chunk into
 * 64 slabs, registers it in the radix bitmap, returns 1 slab and pushes 63 to
 * g_global_hot. */
HML_SLAB_COLD static HmlSlab *chunk_alloc_locked(void) {
    /* Over-allocate by 1 MiB so we can guarantee strict 1 MiB alignment, then
     * trim the unaligned prefix and suffix back to the OS immediately. */
    size_t map_len = (size_t)HML_CHUNK_SIZE * 2u;
    void *raw = mmap(NULL, map_len, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) return NULL;

    uintptr_t raw_addr = (uintptr_t)raw;
    uintptr_t aligned = (raw_addr + HML_CHUNK_MASK) & ~HML_CHUNK_MASK;
    size_t prefix = (size_t)(aligned - raw_addr);
    size_t suffix = map_len - prefix - HML_CHUNK_SIZE;
    if (prefix > 0) (void)munmap((void *)raw_addr, prefix);
    if (suffix > 0) (void)munmap((void *)(aligned + HML_CHUNK_SIZE), suffix);

    if (!radix_register_chunk(aligned)) {
        (void)munmap((void *)aligned, HML_CHUNK_SIZE);
        return NULL;
    }

    /* Keep slabs 1..63 untouched (0 RSS) behind the chunk bump cursor. */
    g_chunk_cur = aligned + HML_SLAB_SIZE;
    g_chunk_rem = HML_SLABS_PER_CHUNK - 1u;
    return (HmlSlab *)aligned;
}

/* Caller must hold g_global_lock. */
static void global_return_empty_locked(HmlSlab *slab) {
    if (g_live_bytes >= HML_SLAB_SIZE) g_live_bytes -= HML_SLAB_SIZE;
    atomic_store_explicit(&slab->owner, NULL, memory_order_release);
    if (g_hot_bytes + HML_SLAB_SIZE <= adaptive_keep_cap()) {
        slab->prev = NULL;
        slab->next = g_global_hot;
        g_global_hot = slab;
        g_hot_bytes += HML_SLAB_SIZE;
    } else {
        slab_madvise_dontneed(slab);
        slab->prev = NULL;
        slab->next = g_global_cold;
        g_global_cold = slab;
    }
}

/* Caller must hold g_global_lock. */
static HmlSlab *global_take_empty_locked(void) {
    HmlSlab *s = NULL;
    if (g_global_hot) {
        s = g_global_hot;
        g_global_hot = s->next;
        if (g_hot_bytes >= HML_SLAB_SIZE) g_hot_bytes -= HML_SLAB_SIZE;
    } else if (g_global_cold) {
        s = g_global_cold;
        g_global_cold = s->next;
    } else if (g_chunk_rem > 0) {
        s = (HmlSlab *)g_chunk_cur;
        g_chunk_cur += HML_SLAB_SIZE;
        g_chunk_rem--;
    } else {
        s = chunk_alloc_locked();
        if (!s) return NULL;
    }
    g_live_bytes += HML_SLAB_SIZE;
    if (g_live_bytes > g_peak_bytes) g_peak_bytes = g_live_bytes;
    return s;
}

/* ========== THREAD LIFECYCLE & FORK SAFETY ========== */

HML_SLAB_COLD static void slab_tls_destroy(void *arg) {
    HmlSlabTls *tls = (HmlSlabTls *)arg;
    if (!tls) return;
    t_tls_exiting = 1;
    t_slab_tls = NULL;

    pthread_mutex_lock(&g_global_lock);

    /* Return TLS empty cache. */
    HmlSlab *s = tls->empty_cache;
    while (s) {
        HmlSlab *next = s->next;
        global_return_empty_locked(s);
        s = next;
    }

    /* Inspect partial and full lists: empty slabs go to global cache,
     * slabs with live objects are orphaned for another thread to adopt. */
    for (uint32_t cls = 0; cls < HML_SLAB_CLASSES; cls++) {
        HmlSlab *lists[2] = { tls->partial[cls], tls->full[cls] };
        for (int li = 0; li < 2; li++) {
            s = lists[li];
            while (s) {
                HmlSlab *next = s->next;
                slab_drain_remote(s);
                s->prev = NULL;
                s->next = NULL;
                s->flags = 0;
                if (s->local_used == 0) {
                    global_return_empty_locked(s);
                } else {
                    atomic_store_explicit(&s->owner, NULL, memory_order_release);
                    s->next = g_orphans[cls];
                    g_orphans[cls] = s;
                }
                s = next;
            }
        }
    }

    pthread_mutex_unlock(&g_global_lock);
    free(tls);
}

static void slab_atfork_prepare(void) {
    pthread_mutex_lock(&g_global_lock);
}

static void slab_atfork_parent(void) {
    pthread_mutex_unlock(&g_global_lock);
}

static void slab_atfork_child(void) {
    pthread_mutex_unlock(&g_global_lock);
}

static void slab_global_init_once(void) {
    const char *nocache = getenv("HEMLOCK_RT_NOCACHE");
    if (nocache && nocache[0] == '1' && nocache[1] == '\0') {
        g_slab_disabled = 1;
    }
    const char *scrub = getenv("HEMLOCK_RT_SCRUB");
    if (scrub && scrub[0] == '1' && scrub[1] == '\0') {
        g_slab_scrub = 1;
    }
    (void)pthread_key_create(&g_tls_key, slab_tls_destroy);
    (void)pthread_atfork(slab_atfork_prepare, slab_atfork_parent, slab_atfork_child);
}

HML_SLAB_COLD static HmlSlabTls *slab_tls_init_slow(void) {
    pthread_once(&g_init_once, slab_global_init_once);
    if (g_slab_disabled || t_tls_exiting) return NULL;
    HmlSlabTls *tls = (HmlSlabTls *)calloc(1, sizeof(HmlSlabTls));
    if (!tls) return NULL;
    t_slab_tls = tls;
    (void)pthread_setspecific(g_tls_key, tls);
    return tls;
}

static inline HmlSlabTls *slab_tls_get(void) {
    HmlSlabTls *tls = t_slab_tls;
    if (HML_SLAB_LIKELY(tls != NULL)) return tls;
    return slab_tls_init_slow();
}

/* ========== ALLOCATION FAST / SLOW PATHS ========== */

static inline uint32_t size_to_class(size_t size) {
    if (size <= 32u) return 0u;
    if (size <= 64u) return 1u;
    if (size <= 128u) return 2u;
    return 3u;
}

static inline void *slab_pop_from(HmlSlab *slab) {
    void *p = slab->local_free;
    if (HML_SLAB_LIKELY(p != NULL)) {
        slab->local_free = *(void **)p;
        slab->local_used++;
        return p;
    }
    uint32_t bump = slab->bump_next;
    if (HML_SLAB_LIKELY(bump + slab->obj_size <= HML_SLAB_SIZE)) {
        slab->bump_next = bump + slab->obj_size;
        slab->local_used++;
        return (void *)((uintptr_t)slab + bump);
    }
    return NULL;
}

HML_SLAB_COLD static void *slab_alloc_slow(HmlSlabTls *tls, uint32_t cls) {
    /* 1. Try draining remote frees on current partial head (if any). */
    HmlSlab *cur = tls->partial[cls];
    if (cur) {
        if (slab_drain_remote(cur) > 0) {
            void *p = slab_pop_from(cur);
            if (p) return p;
        }
        /* Current partial head is completely full; append to FIFO tail of full[cls]. */
        list_remove(&tls->partial[cls], cur);
        full_push_tail(tls, cls, cur);
    }

    /* 2. Check next partial slab if one exists. */
    if (tls->partial[cls]) {
        void *p = slab_pop_from(tls->partial[cls]);
        if (p) return p;
    }

    /* 3. Sweep up to HML_FULL_SCAN_LIMIT oldest full slabs (FIFO head) for
     *    remote frees; rotate un-drained slabs to tail so every full slab is
     *    revisited in O(1) amortized time under producer->consumer streaming. */
    for (uint32_t i = 0; i < HML_FULL_SCAN_LIMIT && tls->full[cls]; i++) {
        HmlSlab *scan = tls->full[cls];
        if (atomic_load_explicit(&scan->remote_free, memory_order_relaxed) != NULL) {
            if (slab_drain_remote(scan) > 0) {
                full_remove(tls, cls, scan);
                list_push(&tls->partial[cls], scan);
                void *p = slab_pop_from(scan);
                if (p) return p;
            }
        }
        /* Rotate head to tail if more than one full slab exists. */
        if (scan->next) {
            full_remove(tls, cls, scan);
            full_push_tail(tls, cls, scan);
        } else {
            break;
        }
    }

    /* 4. Reuse a slab from this thread's local empty cache (zero locking). */
    if (tls->empty_cache) {
        HmlSlab *s = tls->empty_cache;
        tls->empty_cache = s->next;
        tls->empty_count--;
        slab_init_for_class(s, tls, cls);
        list_push(&tls->partial[cls], s);
        return slab_pop_from(s);
    }

    /* 5. Adopt an orphaned slab or take a fresh empty slab from global cache. */
    pthread_mutex_lock(&g_global_lock);
    HmlSlab *adopted = NULL;
    while (g_orphans[cls]) {
        HmlSlab *o = g_orphans[cls];
        g_orphans[cls] = o->next;
        o->next = NULL;
        o->prev = NULL;
        atomic_store_explicit(&o->owner, tls, memory_order_release);
        slab_drain_remote(o);
        if (o->local_used == 0) {
            /* Fully emptied by remote frees; re-init cleanly and use immediately. */
            slab_init_for_class(o, tls, cls);
            adopted = o;
            break;
        }
        if (o->local_free != NULL || o->bump_next + o->obj_size <= HML_SLAB_SIZE) {
            o->flags = 0;
            adopted = o;
            break;
        }
        /* Still full — keep tracking it on our full list so it drains later. */
        full_push_tail(tls, cls, o);
    }

    HmlSlab *fresh = adopted ? adopted : global_take_empty_locked();
    pthread_mutex_unlock(&g_global_lock);

    if (!fresh) return NULL;
    if (!adopted) {
        slab_init_for_class(fresh, tls, cls);
    }
    list_push(&tls->partial[cls], fresh);
    return slab_pop_from(fresh);
}

void *hml_slab_alloc(size_t size) {
    if (HML_SLAB_UNLIKELY(size > HML_SLAB_MAX_SIZE)) {
        return malloc(size);
    }
    HmlSlabTls *tls = slab_tls_get();
    if (HML_SLAB_UNLIKELY(!tls)) {
        return malloc(size ? size : 1);
    }
    uint32_t cls = size_to_class(size);
    HmlSlab *slab = tls->partial[cls];
    if (HML_SLAB_LIKELY(slab != NULL)) {
        void *p = slab_pop_from(slab);
        if (HML_SLAB_LIKELY(p != NULL)) return p;
    }
    void *p = slab_alloc_slow(tls, cls);
    if (HML_SLAB_UNLIKELY(!p)) {
        return malloc(size ? size : 1);
    }
    return p;
}

void *hml_slab_xalloc(size_t size) {
    void *p = hml_slab_alloc(size);
    if (HML_SLAB_UNLIKELY(!p && size != 0)) {
        hml_oom_abort("hml_slab_alloc", size);
    }
    return p;
}

void *hml_slab_calloc(size_t size) {
    size_t n = size ? size : 1;
    if (HML_SLAB_UNLIKELY(n > HML_SLAB_MAX_SIZE)) {
        return calloc(1, n);
    }
    void *p = hml_slab_alloc(n);
    if (HML_SLAB_LIKELY(p != NULL)) {
        memset(p, 0, n);
    }
    return p;
}

void *hml_slab_xcalloc(size_t size) {
    void *p = hml_slab_calloc(size);
    if (HML_SLAB_UNLIKELY(!p && size != 0)) {
        hml_oom_abort("hml_slab_calloc", size);
    }
    return p;
}

char *hml_slab_xstrdup(const char *s) {
    size_t len = strlen(s) + 1u;
    char *p = (char *)hml_slab_xalloc(len);
    memcpy(p, s, len);
    return p;
}

/* ========== FREE FAST / SLOW PATHS ========== */

HML_SLAB_COLD static void slab_recycle_empty(HmlSlabTls *tls, HmlSlab *slab) {
    uint32_t cls = slab->class_idx;
    if (slab->flags & HML_SLAB_FLAG_FULL) {
        full_remove(tls, cls, slab);
    } else {
        list_remove(&tls->partial[cls], slab);
    }

    if (tls->empty_count < HML_TLS_EMPTY_CAP) {
        slab->prev = NULL;
        slab->next = tls->empty_cache;
        tls->empty_cache = slab;
        tls->empty_count++;
        return;
    }

    pthread_mutex_lock(&g_global_lock);
    global_return_empty_locked(slab);
    pthread_mutex_unlock(&g_global_lock);
}

HML_SLAB_COLD static void slab_free_remote(HmlSlab *slab, void *ptr) {
    /* Lock-free Treiber stack push. Once CAS succeeds, do NOT touch `slab`
     * again because the owning thread may drain and recycle it immediately. */
    void *head = atomic_load_explicit(&slab->remote_free, memory_order_relaxed);
    for (;;) {
        *(void **)ptr = head;
        if (atomic_compare_exchange_weak_explicit(
                &slab->remote_free, &head, ptr,
                memory_order_release, memory_order_relaxed)) {
            return;
        }
    }
}

void hml_slab_free(void *ptr) {
    if (HML_SLAB_UNLIKELY(!ptr)) return;

    if (HML_SLAB_UNLIKELY(!radix_contains(ptr))) {
        free(ptr);
        return;
    }

    HmlSlab *slab = (HmlSlab *)((uintptr_t)ptr & ~HML_SLAB_MASK);
    HmlSlabTls *owner = atomic_load_explicit(&slab->owner, memory_order_acquire);
    HmlSlabTls *tls = t_slab_tls;

    if (HML_SLAB_LIKELY(owner != NULL && owner == tls)) {
        if (HML_SLAB_UNLIKELY(g_slab_scrub)) {
            memset(ptr, 0xDE, slab->obj_size);
        }
        *(void **)ptr = slab->local_free;
        slab->local_free = ptr;
        slab->local_used--;

        if (HML_SLAB_UNLIKELY(slab->flags & HML_SLAB_FLAG_FULL)) {
            uint32_t cls = slab->class_idx;
            full_remove(tls, cls, slab);
            list_push(&tls->partial[cls], slab);
        } else if (HML_SLAB_UNLIKELY(slab->local_used == 0)) {
            /* Keep the sole active partial slab hot in place; recycle any
             * secondary empty slab to avoid hoarding memory across bursts. */
            uint32_t cls = slab->class_idx;
            if (slab != tls->partial[cls] || slab->next != NULL) {
                slab_recycle_empty(tls, slab);
            }
        }
        return;
    }

    slab_free_remote(slab, ptr);
}

int hml_slab_owns(const void *ptr) {
    if (!ptr) return 0;
    return radix_contains(ptr);
}

#endif /* HML_SLAB_ENABLED */
