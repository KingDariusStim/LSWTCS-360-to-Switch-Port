// Guard and diagnosis for freed GPU buffer records (libdrm_nouveau), 2026-12-26.
// Ported from the LSW3 port (PLAYBOOK_NATIVE_GPU_2026-12-26.md); the crash and the counts below are LSW3's.
// Console crash 2026-12-26 17:33 (and 2026-11-05): glFenceSync -> pushbuf_flush -> nouveau_bo_ref freed a record that had
// already been freed (bo->device == NULL). pushbuf_kref takes its reference without checking that the record is alive, so
// a stale pointer in the driver goes 0 -> 1 and the next flush frees it again. Here every free is remembered until
// nouveau_bo_new hands the address out again; a later use is logged with both call chains ([BOGUARD], stdout.log), and
// the second free is skipped. LSWTCS_BOGUARD=0: the plain driver calls; 2: report the first free as a self-test.
//
// CAUSE (caught by this guard in 3 of ~32 starts): nvc0_draw_vbo puts screen->text (the shader code buffer) into the draw's
// buffer list, then state validation uploads a program; when the code space is full nvc0_screen_resize_text_area swaps
// the buffer and drops the old one, and a command-buffer flush in the same upload frees it while the draw still lists it.
// FIX: the old code buffer is never freed (LSWTCS_TEXTKEEP, default on). It doubles from 512 KB to at most 8 MB, so
// at most 7.5 MB stay allocated for the whole run.
#include <switch.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

struct nouveau_bo;
extern "C" {
void __real_nouveau_bo_ref(nouveau_bo* bo, nouveau_bo** pref);
int __real_nouveau_bo_new(void* dev, uint32_t flags, uint32_t align, uint64_t size, void* config, nouveau_bo** pbo);
void* __real_cli_kref_get(void* client, nouveau_bo* bo);
int __real_nvc0_screen_resize_text_area(void* screen, uint64_t size);
void* __real_memalign(size_t align, size_t size);
Result __real_nvGpuChannelCreate(NvGpuChannel* c, NvAddressSpace* as, NvChannelPriority prio);
void _start();   // module base, as the crash handler (libnx's __start__ is absolute, not relocated)
}

namespace {
constexpr uint32_t kSlots = 16384, kFrames = 8;
struct FreeRec { uint64_t tick, tid; uint32_t ret[kFrames]; };
std::atomic<uintptr_t> g_freed[kSlots];
FreeRec g_rec[kSlots];
std::mutex g_log_mtx;
std::atomic<uint32_t> g_reports{0};
thread_local bool t_keep_text = false;   // inside nvc0_screen_resize_text_area
thread_local bool t_big_pages = false;   // inside nouveau_bo_new for a compressed surface

// LSWTCS_GLZCOMP=1 (default off): Mesa asks for compressed memory kinds (depth, 64-bit colour), but libdrm_nouveau aligns
// every buffer to 4 KB, and the kernel driver only compresses memory mapped with big pages: such surfaces get 128 KB
// alignment. Large ones only: the 64-bit kind also covers block-compressed game textures.
bool zcomp_on() { static const bool on = [] { const char* e = getenv("LSWTCS_GLZCOMP"); return e && e[0] == '1'; }(); return on; }
constexpr uint32_t kBigPage = 0x20000;
// The driver frees the pointer it got (record + 0x58), which is not what rpmalloc handed out for these: remember the
// original and put it back just before the last release, so render targets that are dropped give their memory back.
constexpr uint32_t kMaxBig = 256;                // live compressed surfaces; more than that stay uncompressed-aligned
struct BigRec { nouveau_bo* bo; void* aligned; void* raw; };
BigRec g_big[kMaxBig];
std::mutex g_big_mtx;
std::atomic<uint32_t> g_big_live{0};
thread_local void* t_big_raw = nullptr;
thread_local void* t_big_aligned = nullptr;
inline void*& bo_memory(nouveau_bo* bo) { return *reinterpret_cast<void**>(reinterpret_cast<char*>(bo) + 0x58); }
bool big_add(nouveau_bo* bo, void* aligned, void* raw) {
    std::lock_guard<std::mutex> lk(g_big_mtx);
    for (auto& b : g_big) if (!b.bo) { b = {bo, aligned, raw}; ++g_big_live; return true; }
    return false;
}
// True: `bo` may be freed (its memory pointer is the allocator's own again, or it never was a big one).
bool big_release(nouveau_bo* bo) {
    if (!g_big_live.load()) return true;
    std::lock_guard<std::mutex> lk(g_big_mtx);
    for (auto& b : g_big) if (b.bo == bo) {
        if (bo_memory(bo) != b.aligned) return false;   // not the layout we know: leave it allocated
        bo_memory(bo) = b.raw;
        b = {}; --g_big_live;
        return true;
    }
    return true;
}
// rpmalloc refuses an alignment of a span (64 KB) or more: take more and align inside.
// The result itself can't be freed, only `raw_out`.
void* big_alloc(size_t align, size_t size, void** raw_out = nullptr) {
    void* raw = __real_memalign(0x1000, size + align);
    if (raw_out) *raw_out = raw;
    return raw ? reinterpret_cast<void*>((uintptr_t(raw) + align - 1) & ~uintptr_t(align - 1)) : nullptr;
}
bool compressed_kind(uint32_t k) { return k == 0xCE || k == 0x86 || k == 0x17 || k == 0x51 || k == 0xDB; }

inline uint32_t slot_of(const void* p) { return uint32_t((uintptr_t(p) >> 4) * 0x9E3779B1u) >> 18; }
inline std::atomic<int>& refcnt(nouveau_bo* bo) { return *reinterpret_cast<std::atomic<int>*>(reinterpret_cast<char*>(bo) + 0x50); }
inline bool is_freed(const nouveau_bo* bo) { return g_freed[slot_of(bo)].load(std::memory_order_acquire) == uintptr_t(bo); }
bool guard_on() { static const bool on = [] { const char* e = getenv("LSWTCS_BOGUARD"); return !(e && e[0] == '0'); }(); return on; }
uint64_t tid() { u64 t = 0; svcGetThreadId(&t, CUR_THREAD_HANDLE); return t; }

__attribute__((noinline)) void walk(uint32_t (&out)[kFrames]) {
    uintptr_t fp = uintptr_t(__builtin_frame_address(0));
    MemoryInfo mi{}; u32 pi = 0;
    for (auto& o : out) o = 0;
    if (R_FAILED(svcQueryMemory(&mi, &pi, fp))) return;
    const uintptr_t end = mi.addr + mi.size, base = uintptr_t(&_start);
    for (uint32_t i = 0; i < kFrames && (fp & 15) == 0 && fp + 16 <= end; ++i) {
        const uintptr_t next = reinterpret_cast<uintptr_t*>(fp)[0];
        out[i] = uint32_t(reinterpret_cast<uintptr_t*>(fp)[1] - base);
        if (next <= fp) break;
        fp = next;
    }
}

__attribute__((noinline)) void report(const char* what, nouveau_bo* bo) {
    const uint32_t n = ++g_reports;
    if (n > 40) return;
    uint32_t now[kFrames]; walk(now);
    std::lock_guard<std::mutex> lk(g_log_mtx);
    const FreeRec r = g_rec[slot_of(bo)];
    printf("[BOGUARD] #%u %s of a freed buffer record %p, refs %d, thread %llu\n[BOGUARD]   now  :", n, what, (void*)bo,
           refcnt(bo).load(), (unsigned long long)tid());
    for (uint32_t v : now) printf(" +0x%X", v);
    printf("\n[BOGUARD]   freed: %.3f ms ago by thread %llu:", double(armTicksToNs(armGetSystemTick() - r.tick)) / 1e6, (unsigned long long)r.tid);
    for (uint32_t v : r.ret) printf(" +0x%X", v);
    printf("\n");
    fflush(stdout);
}

void mark_freed(nouveau_bo* bo) {
    const uint32_t s = slot_of(bo);
    FreeRec r; r.tick = armGetSystemTick(); r.tid = tid(); walk(r.ret);
    { std::lock_guard<std::mutex> lk(g_log_mtx); g_rec[s] = r; }
    g_freed[s].store(uintptr_t(bo), std::memory_order_release);
}
}  // namespace

uint32_t lsw_zcomp_live() { return g_big_live.load(); }

extern "C" int __wrap_nouveau_bo_new(void* dev, uint32_t flags, uint32_t align, uint64_t size, void* config, nouveau_bo** pbo) {
    const uint32_t kind = config ? *static_cast<const uint32_t*>(config) : 0;
    const bool big = zcomp_on() && guard_on() && compressed_kind(kind) && g_big_live.load() < kMaxBig - 8;
    if (big) { size = (size + kBigPage - 1) & ~uint64_t(kBigPage - 1); align = kBigPage; t_big_pages = true; t_big_raw = t_big_aligned = nullptr; }
    const int rc = __real_nouveau_bo_new(dev, flags, align, size, config, pbo);
    t_big_pages = false;
    if (big && rc == 0 && (!big_add(*pbo, t_big_aligned, t_big_raw) || bo_memory(*pbo) != t_big_aligned))
        printf("[ZCOMP] unexpected record layout: memory %p, wanted %p\n", bo_memory(*pbo), t_big_aligned);
    if (big && rc != 0 && t_big_raw) { printf("[ZCOMP] surface of %llu KB failed (rc %d)\n", (unsigned long long)(size >> 10), rc); }
    if (big) {
        static std::atomic<uint32_t> n{0};
        if (++n <= 40) { printf("[ZCOMP] surface of %llu KB, memory kind %02X, 128 KB pages (rc %d), %u live\n", (unsigned long long)(size >> 10), kind, rc, g_big_live.load()); fflush(stdout); }
    }
    if (rc == 0 && pbo && *pbo) { uintptr_t p = uintptr_t(*pbo); g_freed[slot_of(*pbo)].compare_exchange_strong(p, 0); }
    return rc;
}

extern "C" void __wrap_nouveau_bo_ref(nouveau_bo* bo, nouveau_bo** pref) {
    nouveau_bo* old = *pref;
    if (t_keep_text && !bo && old) { *pref = nullptr; return; }   // the old code buffer keeps its reference for good
    if (!guard_on()) { __real_nouveau_bo_ref(bo, pref); return; }
    if (bo) { if (is_freed(bo)) report("new reference", bo); refcnt(bo).fetch_add(1); }
    if (old) {
        if (is_freed(old)) { report("release", old); refcnt(old).fetch_sub(1); }   // already freed: never free it again
        else if (refcnt(old).fetch_sub(1) == 1) {
            mark_freed(old);
            static const bool selftest = [] { const char* e = getenv("LSWTCS_BOGUARD"); return e && e[0] == '2'; }();
            static std::atomic<bool> tested{false};
            if (selftest && !tested.exchange(true) && is_freed(old)) report("SELF-TEST (LSWTCS_BOGUARD=2, not a fault):", old);
            refcnt(old).store(1);   // the driver's own path does the last step: unmap, close, free
            nouveau_bo* last = old;
            if (big_release(old)) __real_nouveau_bo_ref(nullptr, &last);
        }
    }
    *pref = bo;
}

// First thing pushbuf_kref does with a buffer: the only sight of the references it takes by itself.
extern "C" void* __wrap_cli_kref_get(void* client, nouveau_bo* bo) {
    if (bo && is_freed(bo) && guard_on()) report("command-buffer use", bo);
    return __real_cli_kref_get(client, bo);
}

extern "C" int __wrap_nvc0_screen_resize_text_area(void* screen, uint64_t size) {
    static const bool keep = [] { const char* e = getenv("LSWTCS_TEXTKEEP"); return !(e && e[0] == '0'); }();
    t_keep_text = keep;
    const int rc = __real_nvc0_screen_resize_text_area(screen, size);
    t_keep_text = false;
    printf("[TEXTAREA] shader code buffer now %llu KB (rc %d), old one %s\n", (unsigned long long)(size >> 10), rc, keep ? "kept" : "released");
    fflush(stdout);
    return rc;
}

extern "C" void* __wrap_memalign(size_t align, size_t size) {
    if (!t_big_pages || size < kBigPage) return __real_memalign(align, size);
    return t_big_aligned = big_alloc(kBigPage, size, &t_big_raw);
}

// LSWTCS_GLZCULL=1 (default off): the channel needs a memory area where the chip saves its coarse depth on a context switch.
extern "C" Result __wrap_nvGpuChannelCreate(NvGpuChannel* c, NvAddressSpace* as, NvChannelPriority prio) {
    const Result rc = __real_nvGpuChannelCreate(c, as, prio);
    const char* e = getenv("LSWTCS_GLZCULL");
    if (R_FAILED(rc) || !e || e[0] != '1') return rc;
    static NvMap map;
    const uint32_t size = (nvGpuGetZcullCtxSize() + 0xFFFFu) & ~0xFFFFu;
    const nvioctl_zcull_info* zi = nvGpuGetZcullInfo();
    iova_t va = 0;
    Result r = 1;
    if (void* mem = size ? big_alloc(0x10000, size) : nullptr) {
        memset(mem, 0, size);
        r = nvMapCreate(&map, mem, size, 0x10000, NvKind_Pitch, false);
        if (R_SUCCEEDED(r)) r = nvAddressSpaceMap(as, nvMapGetHandle(&map), false, NvKind_Pitch, &va);
        if (R_SUCCEEDED(r)) r = nvGpuChannelZcullBind(c, va);
    }
    printf("[ZCULL] save area %u KB at 0x%llX, rc 0x%X | align %ux%u, %u pixels per aliquot, %u aliquots\n", size >> 10, (unsigned long long)va, r,
           zi ? zi->width_align_pixels : 0, zi ? zi->height_align_pixels : 0, zi ? zi->pixel_squares_by_aliquots : 0, zi ? zi->aliquot_total : 0);
    fflush(stdout);
    if (R_FAILED(r)) { unsetenv("LSW_ZCULL"); setenv("LSWTCS_GLZCULL", "0", 1); }   // the driver then leaves ZCULL off
    return rc;
}
