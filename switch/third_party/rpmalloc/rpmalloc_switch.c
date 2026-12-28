/* rpmalloc as the process allocator on Horizon (switch/CMakeLists.txt LSW_RPMALLOC, default ON).
 *
 * newlib's malloc has one global lock. Mesa's shader compiler allocates millions of small blocks, so
 * shader builds on two or three threads at once spent most of their time waiting on it: 50-70% of
 * acquisitions contended, 9-12 s lost per stalled frame, a 12-program title build took 20.6 s on 3
 * threads vs 0.93 s on one (Eden, 2026-10-08, [GLSTALL] "malloc lock"). rpmalloc keeps per-thread
 * caches, so small allocations take no shared lock.
 *
 * Every newlib entry point (-Wl,--wrap=_malloc_r etc.; malloc / free / new / strdup / stdio all end
 * there) is redirected to rpmalloc. rpmalloc gets its memory in 64 KB-aligned spans from the real
 * newlib allocator: span-sized requests are rare, so the old lock stays cold. Spans come from the real
 * _malloc_r, aligned here: newlib's _memalign_r calls _malloc_r itself, which is wrapped, so taking spans
 * from it recursed into rpmalloc before the first thread heap existed (hang at boot, 2026-10-08).
 *
 * [RPM] diagnostics (2026-11-04, long-session std::bad_alloc hunt): newlib's mallinfo "in use" is everything
 * rpmalloc ever mapped, caches included, so it cannot tell a live leak from allocator cache. This file now
 * (a) builds rpmalloc with ENABLE_STATISTICS, (b) counts the bytes taken from / given back to newlib,
 * (c) records the call site (frame-pointer walk) of every large allocation (> medium size limit, i.e. span-
 * backed: textures, decode scratch, Mesa buffers) in a fixed table, and (d) prints a full breakdown through
 * lsw_rpmalloc_report(): mapped = spans in use + huge + thread caches + global cache + reserved + slack,
 * the busiest span classes and size classes, the heaviest thread caches, and the top live call sites.
 * Offsets are ELF addresses (relative to _start) for one aarch64-none-elf-addr2line call. */
#include <unistd.h>
#include <reent.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define sysconf(name) 4096L   /* page size: rpmalloc's only sysconf use (_SC_PAGESIZE) */
#define LSW_RPMALLOC_TID_TPIDRRO 1   /* thread id = tpidrro_el0 (tpidr_el0 is the same on every thread) */
#define ENABLE_STATISTICS 1          /* per-heap live counts per size class / span class ([RPM] report) */
#define LSW_RP_HORIZON 1   /* rpmalloc.c _rpmalloc_spin: yield the core instead of spinning (priority inversion, 2026-12-20) */
/* Thread-cache caps (rpmalloc defaults 400 / 64 / 100 / 6 spans). 2026-12-22: after 1 h 55 in a level the process
 * hit its memory ceiling (heap arena 2888 MB could not grow) with 212 MB sitting idle in 32 thread caches (47 + 45 MB
 * on the two shader-compile workers alone), and std::bad_alloc ended the run. Smaller caches: 128 x 64 KB = 8 MB of
 * small spans per heap, 40 per large class; the overflow goes to the global cache, which lsw_span_map() drains when a
 * map fails (see there). The large cap must stay above LARGE_CLASS_COUNT / 2 = 31. */
#define MAX_THREAD_SPAN_CACHE 128
#define THREAD_SPAN_CACHE_TRANSFER 32
#define MAX_THREAD_SPAN_LARGE_CACHE 32
#define THREAD_SPAN_LARGE_CACHE_TRANSFER 4
/* The large-class caps are span counts, so a class of 1 MB spans could still hold 30 MB per heap: 2026-12-23 a level
 * session had 240 MB in thread caches (one heap 97 MB). Byte caps per large class (rpmalloc.c, LSWTCS edits): 1 MB per
 * heap, 8 MB in the global cache (which lsw_span_map drains on a failed map anyway). ENABLE_ADAPTIVE_THREAD_CACHE only
 * keeps statistics in this rpmalloc version; it does not limit the caches. */
#define LSW_THREAD_LARGE_CACHE_BYTES ((size_t)1 << 20)
/* 2026-12-27: blocks above 7 x 64 KB (448 KB) take the "huge" path: one newlib block each, given back as soon as it is freed.
 * As spans they stayed in the global cache under their exact size, and every level area brings new texture sizes: 17 areas
 * in one run had 421 MB of freed blocks parked there when the arena hit its ceiling, and the drain then left 290 MB of
 * holes in half-used 4 MB masters. newlib merges neighbours, so any later size can use the space. */
#define LSW_LARGE_SPANS_MAX 7
/* rpmalloc's own consistency checks (2026-12-24: a data abort inside _rpmalloc_allocate_large on a span pointer of 1
 * after the first byte-cap build; the checks name the first inconsistent cache instead). error_callback below. */
#define ENABLE_ASSERTS 1
#include "rpmalloc.c"
#undef sysconf

extern void* __real__malloc_r(struct _reent*, size_t);
extern void __real__free_r(struct _reent*, void*);
extern char _start[];   /* NRO load base: offsets printed as +0x... match the ELF */

/* ---- bytes taken from newlib (what mallinfo counts as "in use") ----------------------------------- */
static uint64_t g_nl_mapped_bytes, g_nl_map_calls, g_nl_release_calls, g_nl_released_bytes, g_nl_map_fail;
static uint64_t g_nl_map_retry, g_nl_map_retry_ok, g_nl_map_retry_freed;   /* maps that failed, were retried after a cache drain, and succeeded */
#define LSW_ATOMIC_ADD(v, n) __atomic_add_fetch(&(v), (uint64_t)(n), __ATOMIC_RELAXED)
#define LSW_ATOMIC_SUB(v, n) __atomic_sub_fetch(&(v), (uint64_t)(n), __ATOMIC_RELAXED)
#define LSW_ATOMIC_LD(v) __atomic_load_n(&(v), __ATOMIC_RELAXED)

#define LSW_SPAN_ALIGN ((size_t)64 * 1024)   /* rpmalloc's span size */
#define LSW_DRAIN_MAX_REQUEST ((size_t)32 << 20)
/* The arena is at the process ceiling (newlib's malloc failed): give the idle allocator caches back to newlib so the
 * retry can succeed. Only this thread's span caches and the global cache can be touched from here (other heaps are
 * lock-free thread-private; the lower caps above keep them small). Runs inside rpmalloc on this thread's heap, so no
 * printf (it may allocate): the counters show up in the [RPM] report. */
static uint64_t lsw_rp_release_caches(void) {
    uint64_t freed = 0;
    heap_t* heap = get_thread_heap_raw();
    if (heap) {   /* only the idle span caches: this runs inside an allocation on this heap, so no deferred-free adoption here */
        for (size_t iclass = 0; iclass < LARGE_CLASS_COUNT; ++iclass) {
            span_cache_t* sc = !iclass ? &heap->span_cache : (span_cache_t*)(heap->span_large_cache + (iclass - 1));
            for (size_t i = 0; i < sc->count; ++i) { freed += (uint64_t)(iclass + 1) * _memory_span_size; _rpmalloc_span_unmap(sc->span[i]); }
            sc->count = 0;
        }
    }
#if ENABLE_GLOBAL_CACHE
    for (size_t k = 0; k < LARGE_CLASS_COUNT; ++k) {
        global_cache_t* gc = &_memory_span_cache[k];
        freed += (uint64_t)gc->count * (k + 1) * _memory_span_size;   /* the overflow list is not counted */
        _rpmalloc_global_cache_finalize(gc);
    }
#endif
    return freed;
}
static void* lsw_span_map(size_t size, size_t* offset) {
    char* p = (char*)__real__malloc_r(_REENT, size + LSW_SPAN_ALIGN);
    if (!p) LSW_ATOMIC_ADD(g_nl_map_fail, 1);
    /* Only for requests a drain could plausibly satisfy. Draining strands memory: a span goes back to newlib only with
     * its whole master, so spans of partly used masters become unusable. Three 512 MB capture snapshots (which have a
     * fallback) each drained the caches for nothing and cost ~250 MB (2026-12-24, handoff 2g). */
    if (!p && size <= LSW_DRAIN_MAX_REQUEST) {
        LSW_ATOMIC_ADD(g_nl_map_retry, 1);
        LSW_ATOMIC_ADD(g_nl_map_retry_freed, lsw_rp_release_caches());
        p = (char*)__real__malloc_r(_REENT, size + LSW_SPAN_ALIGN);
        if (p) LSW_ATOMIC_ADD(g_nl_map_retry_ok, 1);
    }
    if (!p) { *offset = 0; return 0; }
    LSW_ATOMIC_ADD(g_nl_mapped_bytes, size + LSW_SPAN_ALIGN);
    LSW_ATOMIC_ADD(g_nl_map_calls, 1);
    char* a = (char*)(((uintptr_t)p + LSW_SPAN_ALIGN - 1) & ~(uintptr_t)(LSW_SPAN_ALIGN - 1));
    *offset = (size_t)(a - p);   /* handed back to lsw_span_unmap */
    return a;
}
static void lsw_span_unmap(void* address, size_t size, size_t offset, size_t release) {
    (void)size;
    if (release) {   /* whole master span / huge block: back to newlib. Partial decommit: nothing to do. */
        __real__free_r(_REENT, (char*)address - offset);
        LSW_ATOMIC_SUB(g_nl_mapped_bytes, release + LSW_SPAN_ALIGN);
        LSW_ATOMIC_ADD(g_nl_released_bytes, release + LSW_SPAN_ALIGN);
        LSW_ATOMIC_ADD(g_nl_release_calls, 1);
    }
}

/* ENABLE_ASSERTS: rpmalloc found an inconsistency. Say which, then abort (the [NX] abort hook prints a backtrace). */
static uint64_t g_cu_foreign, g_cu_other_heap;   /* cache uses by a thread that is not the heap's owner / is, but has another heap (reused thread id) */
static int32_t g_cu_foreign_heap, g_cu_other_id;
static uintptr_t g_cu_foreign_tid, g_cu_foreign_owner;
static struct { int32_t heap, mine; uint32_t span_count, count; uintptr_t tid, owner; } g_cu_bad;
static void lsw_note_cache_use(heap_t* heap, size_t span_count, uint32_t count, int refill) {   /* inside the allocator: no printf */
    const uintptr_t tid = get_thread_id();
    heap_t* mine = get_thread_heap_raw();
    if (UNEXPECTED(heap != mine)) {
        if (heap->owner_thread != tid) {
            LSW_ATOMIC_ADD(g_cu_foreign, 1);
            g_cu_foreign_heap = heap->id; g_cu_foreign_tid = tid; g_cu_foreign_owner = heap->owner_thread;
        } else { LSW_ATOMIC_ADD(g_cu_other_heap, 1); g_cu_other_id = heap->id; }
    }
    if (UNEXPECTED(refill && count)) {
        g_cu_bad.heap = heap->id; g_cu_bad.mine = mine ? mine->id : -1; g_cu_bad.span_count = (uint32_t)span_count;
        g_cu_bad.count = count; g_cu_bad.tid = tid; g_cu_bad.owner = heap->owner_thread;
    }
}
static void lsw_rp_error(const char* message) {
    printf("[RPM] ASSERT: %s\n", message);
    printf("[RPM] refill: heap %d (this thread's %d), class %u spans, count %u (0x%X), thread %llx, owner %llx | caches used by a non-owner %llu times (last: heap %d, thread %llx, owner %llx), "
           "by a reused thread id %llu times (last heap %d)\n", g_cu_bad.heap, g_cu_bad.mine, g_cu_bad.span_count, g_cu_bad.count, g_cu_bad.count,
           (unsigned long long)g_cu_bad.tid, (unsigned long long)g_cu_bad.owner, (unsigned long long)g_cu_foreign, g_cu_foreign_heap,
           (unsigned long long)g_cu_foreign_tid, (unsigned long long)g_cu_foreign_owner, (unsigned long long)g_cu_other_heap, g_cu_other_id);
    fflush(stdout);
    abort();
}
static void lsw_rp_ensure(void) {
    if (rpmalloc_is_thread_initialized()) return;
    if (!_rpmalloc_initialized) {   /* first allocation of the process (crt0, single-threaded) */
        rpmalloc_config_t cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.memory_map = lsw_span_map;
        cfg.memory_unmap = lsw_span_unmap;
        cfg.error_callback = lsw_rp_error;
        cfg.page_size = 4096;
        rpmalloc_initialize_config(&cfg);
        return;
    }
    rpmalloc_thread_initialize();
}

/* ---- large-allocation call-site table ------------------------------------------------------------
 * Every block whose usable size is above the medium limit (~32 KB: span-backed large or huge block) is
 * recorded with 5 return addresses from the frame-pointer chain (frame 0 = newlib's malloc, skipped).
 * Open addressing with tombstones; a spinlock, taken only on these rare paths. */
#define LSW_BIG_SLOTS 32768
#define LSW_BIG_RETS 6
typedef struct { void* p; uint64_t size; uintptr_t ret[LSW_BIG_RETS]; } lsw_big_t;
static lsw_big_t g_big[LSW_BIG_SLOTS];
static atomic32_t g_big_lock;
static uint32_t g_big_count, g_big_drops, g_big_adds, g_big_removes, g_big_miss;
static uint64_t g_big_bytes;
#define LSW_TOMB ((void*)1)

static inline int lsw_is_big(void* p) { return p && rpmalloc_usable_size(p) > _memory_medium_size_limit; }
static inline void lsw_big_lock(void) { while (!atomic_cas32_acquire(&g_big_lock, 1, 0)) _rpmalloc_spin(); }
static inline void lsw_big_unlock(void) { atomic_store32_release(&g_big_lock, 0); }
static inline uint32_t lsw_big_hash(void* p) { return (uint32_t)(((uintptr_t)p >> 7) * 0x9E3779B1u) & (LSW_BIG_SLOTS - 1); }

/* Frame-pointer walk without syscalls: frames must move up the stack by less than 1 MB each. */
static __attribute__((noinline)) void lsw_big_frames(uintptr_t* out) {
    const uintptr_t base = (uintptr_t)_start;
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
    for (int i = 0; i < LSW_BIG_RETS; ++i) out[i] = 0;
    /* frame 0 = this function, frame 1 = lsw_big_add (noinline), frame 2 = the __wrap__*_r entry whose return
     * address is in newlib's malloc (or operator new); the frames after it are the caller chain. */
    int depth = 0;
    for (int d = 0; d < LSW_BIG_RETS + 2 && fp && !(fp & 15); ++d) {
        const uintptr_t next = ((uintptr_t*)fp)[0];
        const uintptr_t ret = ((uintptr_t*)fp)[1];
        if (d >= 2) out[depth++] = ret - base;
        if (next <= fp || next - fp > (1u << 20)) break;
        fp = next;
    }
}

static __attribute__((noinline)) void lsw_big_add(void* p) {
    if (!lsw_is_big(p)) return;
    uintptr_t rets[LSW_BIG_RETS];
    lsw_big_frames(rets);
    const uint64_t sz = rpmalloc_usable_size(p);
    lsw_big_lock();
    uint32_t i = lsw_big_hash(p);
    for (int probe = 0; probe < 256; ++probe, i = (i + 1) & (LSW_BIG_SLOTS - 1)) {
        if (g_big[i].p == 0 || g_big[i].p == LSW_TOMB) {
            g_big[i].p = p; g_big[i].size = sz; memcpy(g_big[i].ret, rets, sizeof rets);
            ++g_big_count; ++g_big_adds; g_big_bytes += sz;
            lsw_big_unlock();
            return;
        }
    }
    ++g_big_drops;
    lsw_big_unlock();
}
static void lsw_big_remove(void* p) {
    if (!lsw_is_big(p)) return;
    lsw_big_lock();
    uint32_t i = lsw_big_hash(p);
    for (int probe = 0; probe < 256; ++probe, i = (i + 1) & (LSW_BIG_SLOTS - 1)) {
        if (g_big[i].p == 0) break;
        if (g_big[i].p == p) {
            g_big[i].p = LSW_TOMB; --g_big_count; ++g_big_removes; g_big_bytes -= g_big[i].size;
            lsw_big_unlock();
            return;
        }
    }
    ++g_big_miss;   /* dropped at add time (table full) or allocated before tracking */
    lsw_big_unlock();
}

/* ---- small-block sampling ------------------------------------------------------------------------
 * 2026-11-04 hardware run: the leak is 80/128/192/224-byte blocks (2M live, +37 per frame), below the large table.
 * Blocks with usable size in [LSW_SM_MIN, LSW_SM_MAX] are sampled by ADDRESS (1 in LSW_SM_RATE block addresses), so
 * free() can tell a sampled block without any lookup; only sampled blocks touch the table lock. Live counts and bytes
 * in the report are the sample x LSW_SM_RATE. */
#define LSW_SM_SLOTS 65536
#define LSW_SM_RATE 64
#define LSW_SM_MIN 48
#define LSW_SM_MAX 256
typedef struct { void* p; uint32_t size; uintptr_t ret[LSW_BIG_RETS]; } lsw_sm_t;
static lsw_sm_t g_sm[LSW_SM_SLOTS];
static atomic32_t g_sm_lock;
static uint32_t g_sm_count, g_sm_drops, g_sm_miss;
static uint64_t g_sm_bytes;
static inline int lsw_sm_sampled(void* p, size_t usable) {
    return usable >= LSW_SM_MIN && usable <= LSW_SM_MAX &&
           ((((uintptr_t)p >> 4) * 0x9E3779B1u) >> 26) % LSW_SM_RATE == 0;
}
static inline void lsw_sm_lock(void) { while (!atomic_cas32_acquire(&g_sm_lock, 1, 0)) _rpmalloc_spin(); }
static inline void lsw_sm_unlock(void) { atomic_store32_release(&g_sm_lock, 0); }
static inline uint32_t lsw_sm_hash(void* p) { return (uint32_t)(((uintptr_t)p >> 4) * 0x85EBCA6Bu) & (LSW_SM_SLOTS - 1); }
static __attribute__((noinline)) void lsw_sm_add(void* p, size_t usable) {
    uintptr_t rets[LSW_BIG_RETS];
    lsw_big_frames(rets);
    lsw_sm_lock();
    uint32_t i = lsw_sm_hash(p);
    for (int probe = 0; probe < 256; ++probe, i = (i + 1) & (LSW_SM_SLOTS - 1)) {
        if (g_sm[i].p == 0 || g_sm[i].p == LSW_TOMB) {
            g_sm[i].p = p; g_sm[i].size = (uint32_t)usable; memcpy(g_sm[i].ret, rets, sizeof rets);
            ++g_sm_count; g_sm_bytes += usable;
            lsw_sm_unlock();
            return;
        }
    }
    ++g_sm_drops;
    lsw_sm_unlock();
}
static __attribute__((noinline)) void lsw_sm_remove(void* p) {
    lsw_sm_lock();
    uint32_t i = lsw_sm_hash(p);
    for (int probe = 0; probe < 256; ++probe, i = (i + 1) & (LSW_SM_SLOTS - 1)) {
        if (g_sm[i].p == 0) break;
        if (g_sm[i].p == p) {
            g_sm[i].p = LSW_TOMB; --g_sm_count; g_sm_bytes -= g_sm[i].size;
            lsw_sm_unlock();
            return;
        }
    }
    ++g_sm_miss;
    lsw_sm_unlock();
}

static inline void lsw_track_add(void* p) {
    if (!p) return;
    const size_t u = rpmalloc_usable_size(p);
    if (u > _memory_medium_size_limit) lsw_big_add(p);
    else if (lsw_sm_sampled(p, u)) lsw_sm_add(p, u);
}
static inline void lsw_track_remove(void* p) {
    const size_t u = rpmalloc_usable_size(p);
    if (u > _memory_medium_size_limit) lsw_big_remove(p);
    else if (lsw_sm_sampled(p, u)) lsw_sm_remove(p);
}

void* __wrap__malloc_r(struct _reent* r, size_t n) { (void)r; lsw_rp_ensure(); void* p = rpmalloc(n); lsw_track_add(p); return p; }
void __wrap__free_r(struct _reent* r, void* p) { (void)r; if (p) { lsw_rp_ensure(); lsw_track_remove(p); rpfree(p); } }
void* __wrap__realloc_r(struct _reent* r, void* p, size_t n) {
    (void)r; lsw_rp_ensure();
    if (p) lsw_track_remove(p);
    void* q = rprealloc(p, n);
    if (q) lsw_track_add(q); else if (p) lsw_track_add(p);   /* failed realloc keeps the old block */
    return q;
}
void* __wrap__calloc_r(struct _reent* r, size_t a, size_t b) { (void)r; lsw_rp_ensure(); void* p = rpcalloc(a, b); lsw_track_add(p); return p; }
void* __wrap__memalign_r(struct _reent* r, size_t align, size_t n) { (void)r; lsw_rp_ensure(); void* p = rpaligned_alloc(align, n); lsw_track_add(p); return p; }
size_t __wrap__malloc_usable_size_r(struct _reent* r, void* p) { (void)r; return rpmalloc_usable_size(p); }

/* Heap id of the calling thread (created on first use): printed with each new thread so the per-heap
 * lines of the report can be matched to a thread function. */
int lsw_rp_thread_heap_id(void) {
    lsw_rp_ensure();
    heap_t* h = get_thread_heap_raw();
    return h ? h->id : -1;
}

/* ---- report ------------------------------------------------------------------------------------ */
#define LSW_GRP_MAX 512
typedef struct { uintptr_t ret[LSW_BIG_RETS]; uint64_t bytes; uint32_t count; } lsw_grp_t;
static lsw_grp_t g_grp[LSW_GRP_MAX];   /* scratch, filled under the big lock */

static unsigned mb(uint64_t b) { return (unsigned)(b >> 20); }

/* level 0: one summary line. 1: + class tables, heaps, top call sites. 2: + rpmalloc's own per-heap dump. */
void lsw_rpmalloc_report(int level) {
    const uint64_t span = _memory_span_size;
    rpmalloc_global_statistics_t gs;
    rpmalloc_global_statistics(&gs);

    uint64_t class_live[SIZE_CLASS_COUNT];
    uint64_t use_spans[LARGE_CLASS_COUNT], tc_spans[LARGE_CLASS_COUNT], gc_spans[LARGE_CLASS_COUNT];
    memset(class_live, 0, sizeof class_live);
    memset(use_spans, 0, sizeof use_spans); memset(tc_spans, 0, sizeof tc_spans); memset(gc_spans, 0, sizeof gc_spans);
    uint64_t live_sc = 0, use_bytes = 0, tc_bytes = 0, gc_bytes = 0, reserved_bytes = 0, deferred_spans = 0;
    int heaps = 0;
    enum { HEAP_MAX = 96 };
    struct { int id; uintptr_t owner; uint64_t tc, live, use; } hs[HEAP_MAX];
    for (size_t li = 0; li < HEAP_ARRAY_SIZE; ++li) {
        for (heap_t* h = _memory_heaps[li]; h; h = h->next_heap) {
            uint64_t hl = 0, htc = 0, huse = 0;
            for (size_t c = 0; c < SIZE_CLASS_COUNT; ++c) {
                const int32_t cur = atomic_load32(&h->size_class_use[c].alloc_current);
                if (cur > 0) { const uint64_t b = (uint64_t)cur * _memory_size_class[c].block_size; class_live[c] += b; hl += b; }
            }
            for (size_t k = 0; k < LARGE_CLASS_COUNT; ++k) {
                const int32_t cur = atomic_load32(&h->span_use[k].current);
                if (cur > 0) { use_spans[k] += (uint64_t)cur; huse += (uint64_t)cur * (k + 1) * span; }
            }
            tc_spans[0] += h->span_cache.count; htc += (uint64_t)h->span_cache.count * span;
            for (size_t k = 0; k < LARGE_CLASS_COUNT - 1; ++k) {
                tc_spans[k + 1] += h->span_large_cache[k].count;
                htc += (uint64_t)h->span_large_cache[k].count * (k + 2) * span;
            }
            reserved_bytes += (uint64_t)h->spans_reserved * span;
            for (span_t* s = (span_t*)atomic_load_ptr(&h->span_free_deferred); s; s = (span_t*)s->free_list) ++deferred_spans;
            live_sc += hl; tc_bytes += htc; use_bytes += huse;
            if (heaps < HEAP_MAX) { hs[heaps].id = h->id; hs[heaps].owner = h->owner_thread; hs[heaps].tc = htc; hs[heaps].live = hl; hs[heaps].use = huse; }
            ++heaps;
        }
    }
    for (size_t k = 0; k < LARGE_CLASS_COUNT; ++k) {   /* unlocked read: a readout, not a decision */
        gc_spans[k] = _memory_span_cache[k].count;
        gc_bytes += (uint64_t)_memory_span_cache[k].count * (k + 1) * span;
    }
    reserved_bytes += (uint64_t)_memory_global_reserve_count * span;
    const uint64_t nl = LSW_ATOMIC_LD(g_nl_mapped_bytes);
    const int64_t slack = (int64_t)gs.mapped - (int64_t)(use_bytes + gs.huge_alloc + tc_bytes + gc_bytes + reserved_bytes);
    lsw_big_lock();
    const uint64_t big_bytes = g_big_bytes; const uint32_t big_n = g_big_count, big_drop = g_big_drops, big_miss = g_big_miss;
    lsw_big_unlock();
    printf("[RPM] newlib-mapped %u MB (%llu maps, %llu releases, %llu failed, %llu retried after a cache drain: %llu ok, %llu MB freed) | rp mapped %u MB (peak %u) = spans in use %u MB "
           "(small/med live %u MB) + huge %u MB (peak %u) + thread cache %u MB + global cache %u MB + reserved %u MB + slack %lld MB "
           "| masters %d, deferred spans %llu, heaps %d | big live %u (%u MB, %u drops, %u misses)\n",
           mb(nl), (unsigned long long)LSW_ATOMIC_LD(g_nl_map_calls), (unsigned long long)LSW_ATOMIC_LD(g_nl_release_calls),
           (unsigned long long)LSW_ATOMIC_LD(g_nl_map_fail), (unsigned long long)LSW_ATOMIC_LD(g_nl_map_retry),
           (unsigned long long)LSW_ATOMIC_LD(g_nl_map_retry_ok), (unsigned long long)(LSW_ATOMIC_LD(g_nl_map_retry_freed) >> 20),
           mb(gs.mapped), mb(gs.mapped_peak), mb(use_bytes), mb(live_sc),
           mb(gs.huge_alloc), mb(gs.huge_alloc_peak), mb(tc_bytes), mb(gc_bytes), mb(reserved_bytes), (long long)(slack >> 20),
           atomic_load32(&_master_spans), (unsigned long long)deferred_spans, heaps, big_n, mb(big_bytes), big_drop, big_miss);
    if (level < 1) return;

    /* span classes: k spans of 64 KB; in use / thread-cached / global-cached, top 12 by total bytes */
    {
        int order[LARGE_CLASS_COUNT];
        for (int k = 0; k < LARGE_CLASS_COUNT; ++k) order[k] = k;
        for (int i = 0; i < 12 && i < LARGE_CLASS_COUNT; ++i) {
            int best = i;
            for (int j = i + 1; j < LARGE_CLASS_COUNT; ++j) {
                const uint64_t a = (use_spans[order[j]] + tc_spans[order[j]] + gc_spans[order[j]]) * (order[j] + 1);
                const uint64_t b = (use_spans[order[best]] + tc_spans[order[best]] + gc_spans[order[best]]) * (order[best] + 1);
                if (a > b) best = j;
            }
            const int t = order[i]; order[i] = order[best]; order[best] = t;
        }
        printf("[RPM] span classes (k x 64 KB: use/tcache/gcache spans, MB):");
        for (int i = 0; i < 12; ++i) {
            const int k = order[i];
            const uint64_t tot = (use_spans[k] + tc_spans[k] + gc_spans[k]) * (k + 1) * span;
            if (!tot) break;
            printf(" %d:%llu/%llu/%llu=%uMB", k + 1, (unsigned long long)use_spans[k], (unsigned long long)tc_spans[k],
                   (unsigned long long)gc_spans[k], mb(tot));
        }
        printf("\n");
    }
    /* size classes: live small/medium blocks, top 10 by bytes */
    {
        int order[SIZE_CLASS_COUNT];
        for (int c = 0; c < SIZE_CLASS_COUNT; ++c) order[c] = c;
        for (int i = 0; i < 10; ++i) {
            int best = i;
            for (int j = i + 1; j < SIZE_CLASS_COUNT; ++j) if (class_live[order[j]] > class_live[order[best]]) best = j;
            const int t = order[i]; order[i] = order[best]; order[best] = t;
        }
        printf("[RPM] size classes live (block size: count = MB):");
        for (int i = 0; i < 10; ++i) {
            const int c = order[i];
            if (!class_live[c]) break;
            printf(" %u:%llu=%uMB", _memory_size_class[c].block_size,
                   (unsigned long long)(class_live[c] / _memory_size_class[c].block_size), mb(class_live[c]));
        }
        printf("\n");
    }
    /* heaps: top 8 by thread cache + live */
    {
        const int n = heaps < HEAP_MAX ? heaps : HEAP_MAX;
        for (int i = 0; i < 8 && i < n; ++i) {
            int best = i;
            for (int j = i + 1; j < n; ++j) if (hs[j].tc + hs[j].use > hs[best].tc + hs[best].use) best = j;
            const __typeof__(hs[0]) t = hs[i]; hs[i] = hs[best]; hs[best] = t;
        }
        printf("[RPM] heaps (id@owner: spans-in-use MB, small/med live MB, thread cache MB):");
        for (int i = 0; i < 8 && i < n; ++i)
            printf(" %d@%llx:%u/%u/%u", hs[i].id, (unsigned long long)hs[i].owner, mb(hs[i].use), mb(hs[i].live), mb(hs[i].tc));
        printf("\n");
    }
    /* live large allocations grouped by call site */
    {
        int groups = 0; uint64_t other_bytes = 0; uint32_t other_n = 0;
        lsw_big_lock();
        for (uint32_t i = 0; i < LSW_BIG_SLOTS; ++i) {
            const lsw_big_t* e = &g_big[i];
            if (e->p == 0 || e->p == LSW_TOMB) continue;
            int g = 0;
            for (; g < groups; ++g) if (!memcmp(g_grp[g].ret, e->ret, sizeof e->ret)) break;
            if (g == groups) {
                if (groups == LSW_GRP_MAX) { other_bytes += e->size; ++other_n; continue; }
                memcpy(g_grp[g].ret, e->ret, sizeof e->ret); g_grp[g].bytes = 0; g_grp[g].count = 0; ++groups;
            }
            g_grp[g].bytes += e->size; ++g_grp[g].count;
        }
        lsw_big_unlock();
        const int top = level >= 2 ? LSW_GRP_MAX : 16;
        for (int i = 0; i < top && i < groups; ++i) {
            int best = i;
            for (int j = i + 1; j < groups; ++j) if (g_grp[j].bytes > g_grp[best].bytes) best = j;
            const lsw_grp_t t = g_grp[i]; g_grp[i] = g_grp[best]; g_grp[best] = t;
        }
        printf("[RPM] large live by call site (%d sites%s): MB x count @ frames\n", groups, other_n ? ", more lumped" : "");
        for (int i = 0; i < top && i < groups; ++i) {
            printf("[RPM]   %6u MB x %-6u +0x%llX +0x%llX +0x%llX +0x%llX +0x%llX +0x%llX\n", mb(g_grp[i].bytes), g_grp[i].count,
                   (unsigned long long)g_grp[i].ret[0], (unsigned long long)g_grp[i].ret[1], (unsigned long long)g_grp[i].ret[2],
                   (unsigned long long)g_grp[i].ret[3], (unsigned long long)g_grp[i].ret[4], (unsigned long long)g_grp[i].ret[5]);
        }
        if (other_n) printf("[RPM]   %6u MB x %-6u (lumped: more than %d sites)\n", mb(other_bytes), other_n, LSW_GRP_MAX);
    }
    /* sampled small blocks grouped by call site: counts and KB are estimates (sample x rate) */
    {
        int groups = 0; uint64_t other_bytes = 0; uint32_t other_n = 0, total_n;
        uint64_t total_b;
        lsw_sm_lock();
        total_n = g_sm_count; total_b = g_sm_bytes;
        for (uint32_t i = 0; i < LSW_SM_SLOTS; ++i) {
            const lsw_sm_t* e = &g_sm[i];
            if (e->p == 0 || e->p == LSW_TOMB) continue;
            int g = 0;
            for (; g < groups; ++g) if (!memcmp(g_grp[g].ret, e->ret, sizeof e->ret)) break;
            if (g == groups) {
                if (groups == LSW_GRP_MAX) { other_bytes += e->size; ++other_n; continue; }
                memcpy(g_grp[g].ret, e->ret, sizeof e->ret); g_grp[g].bytes = 0; g_grp[g].count = 0; ++groups;
            }
            g_grp[g].bytes += e->size; ++g_grp[g].count;
        }
        const uint32_t drops = g_sm_drops, miss = g_sm_miss;
        lsw_sm_unlock();
        const int top = level >= 2 ? 40 : 20;
        for (int i = 0; i < top && i < groups; ++i) {
            int best = i;
            for (int j = i + 1; j < groups; ++j) if (g_grp[j].count > g_grp[best].count) best = j;
            const lsw_grp_t t = g_grp[i]; g_grp[i] = g_grp[best]; g_grp[best] = t;
        }
        printf("[RPM] small live sampled 1/%d (%d..%d B, %d sites, ~%u blocks ~%u MB, %u drops %u misses): est blocks x est KB @ frames\n",
               LSW_SM_RATE, LSW_SM_MIN, LSW_SM_MAX, groups, total_n * LSW_SM_RATE, mb(total_b * LSW_SM_RATE), drops, miss);
        for (int i = 0; i < top && i < groups; ++i) {
            printf("[RPM]   %8u blk %7u KB +0x%llX +0x%llX +0x%llX +0x%llX +0x%llX +0x%llX\n", g_grp[i].count * LSW_SM_RATE,
                   (unsigned)((g_grp[i].bytes * LSW_SM_RATE) >> 10), (unsigned long long)g_grp[i].ret[0],
                   (unsigned long long)g_grp[i].ret[1], (unsigned long long)g_grp[i].ret[2], (unsigned long long)g_grp[i].ret[3],
                   (unsigned long long)g_grp[i].ret[4], (unsigned long long)g_grp[i].ret[5]);
        }
        if (other_n) printf("[RPM]   %8u blk %7u KB (lumped: more than %d sites)\n", other_n * LSW_SM_RATE,
                            (unsigned)((other_bytes * LSW_SM_RATE) >> 10), LSW_GRP_MAX);
    }
    fflush(stdout);
    if (level >= 2) { rpmalloc_dump_statistics(stdout); fflush(stdout); }
}
