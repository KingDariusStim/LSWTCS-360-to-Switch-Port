// Switch platform layer: process entry, data directory, env file, logging, guest memory window,
// thread stacks. GPU / audio backends live in their own files (null_backends.cpp for M2).
#include <switch.h>
#include <malloc.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <new>
#include <typeinfo>

#ifndef LSW_DATA_DIR
#define LSW_DATA_DIR "sdmc:/lswtcs"
#endif

// The runtime's main() is compiled as lsw_runtime_main (-Dmain=lsw_runtime_main on main.cpp).
extern int lsw_runtime_main();

namespace {
FILE* g_stdout_log;
extern "C" FILE* lsw_usblink_stdout_tee(const char* sd_path);   // usb_link.cpp
extern "C" void lsw_fps_share_connect();
extern "C" void lsw_usblink_start();
extern "C" void lsw_usblink_flush_sd();   // usb_link.cpp: the log ring onto the SD now (crash handler, exit)

uint64_t info_u64(uint32_t id) { uint64_t v = 0; svcGetInfo(&v, id, CUR_PROCESS_HANDLE, 0); return v; }
}  // namespace
// ---- clocks ---------------------------------------------------------------------------------
// The hub frame is memory-bandwidth-bound on the GPU (2026-12-21: resolves, composites and full-screen passes run at
// ~1.5-2 Gpx/s, 19.4 ms of GPU per frame), so the GPU and EMC clocks set the frame rate directly. Reported at boot
// and every 30 s of replays ([NX] clocks). LSWTCS_CLK_CPU / LSWTCS_CLK_GPU / LSWTCS_CLK_EMC = MHz (opt-in, user's call:
// heat and battery) ask clkrst for those rates, as RetroArch and sys-clk do; the system may clamp them.
static bool clk_init() { static int ok = -1; if (ok < 0) ok = R_SUCCEEDED(clkrstInitialize()) ? 1 : 0; return ok == 1; }
static const PcvModuleId kClkMods[3] = {PcvModuleId_CpuBus, PcvModuleId_GPU, PcvModuleId_EMC};
static const char* const kClkNames[3] = {"CPU", "GPU", "EMC"};
extern "C" void lsw_clocks_report(const char* when) {
    if (!clk_init()) { printf("[NX] clocks (%s): clkrst unavailable\n", when); return; }
    u32 hz[3] = {};
    for (int i = 0; i < 3; ++i) { ClkrstSession ss; if (R_SUCCEEDED(clkrstOpenSession(&ss, kClkMods[i], 3))) { clkrstGetClockRate(&ss, &hz[i]); clkrstCloseSession(&ss); } }
    printf("[NX] clocks (%s): CPU %u MHz, GPU %u MHz, EMC %u MHz, %s\n", when, hz[0] / 1000000u, hz[1] / 1000000u, hz[2] / 1000000u,
           appletGetOperationMode() == AppletOperationMode_Console ? "docked" : "handheld");
    fflush(stdout);
}
extern "C" void lsw_clocks_setup(void) {
    lsw_clocks_report("boot");
    static const char* const kEnv[3] = {"LSWTCS_CLK_CPU", "LSWTCS_CLK_GPU", "LSWTCS_CLK_EMC"};
    bool any = false;
    for (int i = 0; i < 3; ++i) {
        const char* e = getenv(kEnv[i]);
        if (!e || !*e) continue;
        const u32 mhz = u32(strtoul(e, nullptr, 10));
        if (!mhz || !clk_init()) continue;
        ClkrstSession ss;
        if (R_FAILED(clkrstOpenSession(&ss, kClkMods[i], 3))) { printf("[NX] %s: clkrst session failed\n", kEnv[i]); continue; }
        const Result rc = clkrstSetClockRate(&ss, mhz * 1000000u);
        clkrstCloseSession(&ss);
        printf("[NX] %s=%u MHz: clkrstSetClockRate rc 0x%X\n", kEnv[i], mhz, rc);
        any = true;
    }
    if (any) lsw_clocks_report("after LSWTCS_CLK_*");
}
namespace {

// env.txt: one NAME=VALUE per line, '#' comments. Replaces the PC launch scripts' environment.
void load_env_file(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) { printf("[NX] no %s (using defaults)\n", path); return; }
    char line[512];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        char* s = line;
        while (*s == ' ' || *s == '\t') ++s;
        if (*s == '#' || *s == '\n' || *s == '\r' || !*s) continue;
        char* e = s + strlen(s);
        while (e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
        char* eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        setenv(s, eq + 1, 1);
        printf("[NX] env %s=%s\n", s, eq + 1);
        ++n;
    }
    fclose(f);
    printf("[NX] %d env settings from %s\n", n, path);
    lsw_clocks_setup();
}
}  // namespace

// ---- thread stacks --------------------------------------------------------------------------
// Each guest call is a host call, so deep guest recursion needs a deep host stack. std::thread
// passes no attributes; give every thread at least kMinStack (linked with --wrap=pthread_create).
static constexpr size_t kMinStack = 8u << 20;
extern "C" int __real_pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
// Core hint for threads that third-party code creates (Mesa's glthread worker): libnx starts every thread on the
// process's default core (0 = the guest threads). While lsw_set_new_thread_core(c) is set, new threads first pin
// themselves to core c.
// The hint is per creating thread (thread_local): other threads creating threads meanwhile (shader-compile workers,
// Mesa queues) are not affected. Pinned threads get priority 0x2C: below the audio output thread (0x2B, also core 2;
// with LSWTCS_GLPIPE the worker spins in nouveau's GPU fence wait, which made audio extremely choppy on hardware,
// 2026-10-09) and above the core-2 shader-compile worker (0x2D): Horizon does not time-slice equal priorities.
extern "C" void _start();                 // NRO load base (offsets in the log are relative to it)
extern "C" int lsw_rp_thread_heap_id(void);   // rpmalloc_switch.c
static thread_local int g_new_thread_core = -1;
extern "C" void lsw_set_new_thread_core(int core) { g_new_thread_core = core; }
namespace {
struct PinnedStart { void* (*fn)(void*); void* arg; int core; uint32_t n; u64 by[4]; };
// Thread table for the [RPM] heaps lines: the per-thread printf below is lost when several threads start at once
// (2026-11-04 hardware log kept 7 of 21), so lsw_thread_table_print() reprints the whole table from the render thread.
struct ThreadRec { u64 fn; u64 by[4]; int heap; int core; u32 handle; };
constexpr uint32_t kThreadTab = 128;
ThreadRec g_thread_tab[kThreadTab];
std::atomic<uint32_t> g_thread_tab_n{0};
void* pinned_start(void* p) {
    PinnedStart s = *static_cast<PinnedStart*>(p);
    delete static_cast<PinnedStart*>(p);
    if (s.core >= 0) {
        const Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, s.core, 1u << s.core);
        const Result rp = svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2C);
        printf("[NX] new thread pinned to core %d, priority 0x2C (rc 0x%X / 0x%X)\n", s.core, rc, rp);
    }
    // Thread function offset (addr2line names it; std::thread's is always execute_native_thread_routine, so the
    // creator's frames follow) and rpmalloc heap id: matches the [RPM] "heaps" entries.
    const int heap = lsw_rp_thread_heap_id();
    if (s.n < kThreadTab) {
        ThreadRec& r = g_thread_tab[s.n];
        r.fn = (u64)s.fn - (u64)&_start; for (int i = 0; i < 4; ++i) r.by[i] = s.by[i];
        r.heap = heap; r.core = s.core; r.handle = threadGetCurHandle();
        uint32_t want = s.n + 1, cur = g_thread_tab_n.load();
        while (cur < want && !g_thread_tab_n.compare_exchange_weak(cur, want)) {}
    }
    printf("[NX] thread #%u fn=+0x%llX by +0x%llX +0x%llX +0x%llX +0x%llX rp heap %d\n", s.n,
           (unsigned long long)((u64)s.fn - (u64)&_start), (unsigned long long)s.by[0], (unsigned long long)s.by[1],
           (unsigned long long)s.by[2], (unsigned long long)s.by[3], heap);
    fflush(stdout);
    return s.fn(s.arg);
}
}  // namespace
// Reprint the thread table when it grew since the last call (from the render thread's [NXMEM] report).
extern "C" void lsw_thread_table_print(void) {
    static uint32_t printed = 0;
    const uint32_t n = g_thread_tab_n.load();
    if (n == printed) return;
    for (uint32_t i = 0; i < n && i < kThreadTab; ++i) {
        const ThreadRec& r = g_thread_tab[i];
        if (!r.fn) continue;
        printf("[NX] thread #%u fn=+0x%llX by +0x%llX +0x%llX +0x%llX +0x%llX rp heap %d\n", i, (unsigned long long)r.fn,
               (unsigned long long)r.by[0], (unsigned long long)r.by[1], (unsigned long long)r.by[2],
               (unsigned long long)r.by[3], r.heap);
    }
    printed = n;
    fflush(stdout);
}
namespace {
// Return addresses of the thread creator (frame-pointer chain from __wrap_pthread_create: frame 0 is its own,
// so out[0] is pthread_create's caller, e.g. std::thread's constructor, then that one's callers).
__attribute__((noinline)) void creator_frames(u64* out, int n) {
    const u64 b = (u64)&_start;
    u64 fp = (u64)__builtin_frame_address(0);
    for (int i = 0; i < n; ++i) out[i] = 0;
    int k = 0;
    for (int d = 0; d < n + 1 && fp && !(fp & 15); ++d) {
        const u64 next = ((u64*)fp)[0], ret = ((u64*)fp)[1];
        if (d >= 1) out[k++] = ret - b;   // frame 0 = creator_frames itself; frame 1's return is pthread_create's caller
        if (next <= fp || next - fp > (1u << 20)) break;
        fp = next;
    }
}
}  // namespace
// Host threads ever created: detached ones are never reclaimed (__wrap_pthread_detach below) and each keeps its
// kMinStack stack, so a count that keeps rising is a heap leak of 8 MB per thread ([NXMEM]).
static std::atomic<uint32_t> g_threads_created{0};
extern "C" uint32_t lsw_threads_created() { return g_threads_created.load(); }
// Heap state for [NXMEM] and the bad_alloc log: newlib's sbrk arena (the libnx heap), bytes in use, free in the arena.
extern "C" void lsw_heap_stats(uint64_t* arena, uint64_t* used, uint64_t* free_bytes) {
    const struct mallinfo mi = mallinfo();
    *arena = uint64_t(mi.arena); *used = uint64_t(mi.uordblks); *free_bytes = uint64_t(mi.fordblks);
}
// Process-wide memory as the kernel sees it (heap + code + stacks + GPU/nvmap allocations), for the same line.
extern "C" void lsw_process_mem(uint64_t* used, uint64_t* total) {
    *used = info_u64(InfoType_UsedMemorySize);
    *total = info_u64(InfoType_TotalMemorySize);
}
// rpmalloc_switch.c: allocator breakdown (live / cached / slack, top call sites) and the calling thread's heap id.
extern "C" void lsw_rpmalloc_report(int level);
extern "C" int lsw_rp_thread_heap_id(void);
// DIAG ([NXSVC], every 5 s): kernel calls that run long inside the kernel on the calling core. CPTRACE 2026-12-22:
// the CP thread's 250 us sleeps returned 3-6 ms late whenever a GL thread (glthread worker, or the render thread with
// glthread off) shared its core, at any CP priority up to 0x1C, so the GL thread holds the core non-preemptibly:
// in-kernel memory work (nvMap allocations = svcSetMemoryAttribute over the buffer, mappings) is the suspect.
// Counts, total and worst time, bytes, and the core that called, per call kind.
extern "C" void lsw_ioctl_report();
namespace {
struct SvcStat { const char* name; std::atomic<uint64_t> n{0}, ns{0}, max_ns{0}, bytes{0}, by_core[4];
                 std::atomic<uint64_t> max_lr{0}; std::atomic<int> max_thr{-1}; std::atomic<uint32_t> max_h{0}; };   // the worst call: caller offset, thread #, handle
SvcStat g_svc[9] = {{"SetMemoryAttribute"}, {"MapPhysicalMemory"}, {"UnmapPhysicalMemory"}, {"CreateTransferMemory"},
                    {"MapTransferMemory"}, {"UnmapTransferMemory"}, {"SendSyncRequest"}, {"MapSharedMemory"}, {"SetMemoryPermission"}};
std::atomic<uint64_t> g_svc_report_tick{0};
inline void svc_note(int i, uint64_t t0, uint64_t bytes, const void* lr = nullptr, uint32_t h = 0) {
    const uint64_t t1 = armGetSystemTick();
    const uint64_t ns = armTicksToNs(t1 - t0);
    SvcStat& s = g_svc[i];
    s.n.fetch_add(1, std::memory_order_relaxed); s.ns.fetch_add(ns, std::memory_order_relaxed); s.bytes.fetch_add(bytes, std::memory_order_relaxed);
    uint64_t m = s.max_ns.load(std::memory_order_relaxed);
    bool worst = false;
    while (ns > m && !(worst = s.max_ns.compare_exchange_weak(m, ns, std::memory_order_relaxed))) {}
    if (worst && ns > 2000000) {   // > 2 ms and the window's worst so far: remember who (2026-12-22: a 55-65 ms call every 30-40 s = the walk hitch)
        const u32 me = threadGetCurHandle();
        int idx = -1;
        const uint32_t n = g_thread_tab_n.load(std::memory_order_relaxed);
        for (uint32_t k = 0; k < n && k < kThreadTab; ++k) if (g_thread_tab[k].handle == me) { idx = int(k); break; }
        s.max_lr.store(lr ? (u64)lr - (u64)&_start : 0, std::memory_order_relaxed);
        s.max_thr.store(idx, std::memory_order_relaxed); s.max_h.store(h, std::memory_order_relaxed);
    }
    if (ns > 200000) {   // > 0.2 ms: which core paid
        u64 mask = 0; s32 core = -1;
        if (R_SUCCEEDED(svcGetThreadCoreMask(&core, &mask, CUR_THREAD_HANDLE)) && core >= 0 && core < 4) s.by_core[core].fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t due = g_svc_report_tick.load(std::memory_order_relaxed);
    if (due == 0) { g_svc_report_tick.compare_exchange_strong(due, t1 + armNsToTicks(5000000000ull)); return; }
    if (t1 < due || !g_svc_report_tick.compare_exchange_strong(due, t1 + armNsToTicks(5000000000ull))) return;
    char line[1024]; int k = snprintf(line, sizeof line, "[NXSVC] 5 s:");
    for (SvcStat& x : g_svc) {
        const uint64_t n = x.n.exchange(0), tot = x.ns.exchange(0), mx = x.max_ns.exchange(0), by = x.bytes.exchange(0);
        const uint64_t c0 = x.by_core[0].exchange(0), c1 = x.by_core[1].exchange(0), c2 = x.by_core[2].exchange(0);
        const uint64_t wlr = x.max_lr.exchange(0); const int wthr = x.max_thr.exchange(-1); const uint32_t wh = x.max_h.exchange(0);
        if (!n) continue;
        k += snprintf(line + k, sizeof line - k, " %s n=%llu %.2f ms max %.2f ms %llu KB slow/core %llu/%llu/%llu", x.name, (unsigned long long)n,
                      tot / 1e6, mx / 1e6, (unsigned long long)(by >> 10), (unsigned long long)c0, (unsigned long long)c1, (unsigned long long)c2);
        if (wlr || wthr >= 0) k += snprintf(line + k, sizeof line - k, " worst thr#%d from +0x%llX h=%X", wthr, (unsigned long long)wlr, wh);
        k += snprintf(line + k, sizeof line - k, " |");
        if (k >= int(sizeof line) - 80) break;
    }
    printf("%s\n", line);
    lsw_ioctl_report();
}
}
extern "C" Result __real_svcSetMemoryAttribute(void*, u64, u32, u32);
extern "C" Result __wrap_svcSetMemoryAttribute(void* a, u64 s, u32 v0, u32 v1) { const uint64_t t0 = armGetSystemTick(); const Result r = __real_svcSetMemoryAttribute(a, s, v0, v1); svc_note(0, t0, s); return r; }
extern "C" Result __real_svcMapPhysicalMemory(void*, u64);
extern "C" Result __wrap_svcMapPhysicalMemory(void* a, u64 s) { const uint64_t t0 = armGetSystemTick(); const Result r = __real_svcMapPhysicalMemory(a, s); svc_note(1, t0, s); return r; }
extern "C" Result __real_svcUnmapPhysicalMemory(void*, u64);
extern "C" Result __wrap_svcUnmapPhysicalMemory(void* a, u64 s) { const uint64_t t0 = armGetSystemTick(); const Result r = __real_svcUnmapPhysicalMemory(a, s); svc_note(2, t0, s); return r; }
extern "C" Result __real_svcCreateTransferMemory(Handle*, void*, size_t, u32);
extern "C" Result __wrap_svcCreateTransferMemory(Handle* h, void* a, size_t s, u32 p) { const uint64_t t0 = armGetSystemTick(); const Result r = __real_svcCreateTransferMemory(h, a, s, p); svc_note(3, t0, s); return r; }
extern "C" Result __real_svcMapTransferMemory(Handle, void*, size_t, u32);
extern "C" Result __wrap_svcMapTransferMemory(Handle h, void* a, size_t s, u32 p) { const uint64_t t0 = armGetSystemTick(); const Result r = __real_svcMapTransferMemory(h, a, s, p); svc_note(4, t0, s); return r; }
extern "C" Result __real_svcUnmapTransferMemory(Handle, void*, size_t);
extern "C" Result __wrap_svcUnmapTransferMemory(Handle h, void* a, size_t s) { const uint64_t t0 = armGetSystemTick(); const Result r = __real_svcUnmapTransferMemory(h, a, s); svc_note(5, t0, s); return r; }
extern "C" void lsw_cpev_ext(char k, uint32_t a, uint32_t b);   // kernel_stubs.cpp CPTRACE: Q/q = slow IPC begin/end on core 2 (a = us, b = core)
extern "C" Result __real_svcSendSyncRequest(Handle);
extern "C" Result __wrap_svcSendSyncRequest(Handle h) {
    const uint64_t t0 = armGetSystemTick(); const Result r = __real_svcSendSyncRequest(h); svc_note(6, t0, 0, __builtin_return_address(0), h);
    const uint64_t us = armTicksToNs(armGetSystemTick() - t0) / 1000;
    if (us > 300) { u64 mask = 0; s32 core = -1; svcGetThreadCoreMask(&core, &mask, CUR_THREAD_HANDLE);
        lsw_cpev_ext('Q', uint32_t(us), uint32_t(core)); }   // its begin = end - us
    return r;
}
// nvdrv ioctls by request code (type:nr), count / total / worst, in the [NXSVC] line (table of 24, first come).
namespace {
struct IoctlStat { std::atomic<uint32_t> code{0}; std::atomic<uint64_t> n{0}, ns{0}, max_ns{0}; };
IoctlStat g_ioctl[24];
void ioctl_note(u32 request, uint64_t t0) {
    const uint64_t ns = armTicksToNs(armGetSystemTick() - t0);
    const uint32_t code = ((request >> 8) & 0xFFu) << 8 | (request & 0xFFu) | 0x10000u;   // never 0
    for (IoctlStat& s : g_ioctl) {
        uint32_t c = s.code.load(std::memory_order_relaxed);
        if (c == 0 && !s.code.compare_exchange_strong(c, code)) { if (c != code) continue; }
        else if (c != code) continue;
        s.n.fetch_add(1, std::memory_order_relaxed); s.ns.fetch_add(ns, std::memory_order_relaxed);
        uint64_t m = s.max_ns.load(std::memory_order_relaxed);
        while (ns > m && !s.max_ns.compare_exchange_weak(m, ns, std::memory_order_relaxed)) {}
        return;
    }
}
}
extern "C" void lsw_ioctl_report() {   // appended to the [NXSVC] print
    char line[640]; int k = snprintf(line, sizeof line, "[NXSVC] nvdrv ioctls (type:nr n total-ms max-ms):");
    for (IoctlStat& s : g_ioctl) {
        const uint32_t c = s.code.load(); if (!c) break;
        const uint64_t n = s.n.exchange(0), tot = s.ns.exchange(0), mx = s.max_ns.exchange(0);
        if (!n) continue;
        k += snprintf(line + k, sizeof line - k, " %02X:%02X %llu %.1f %.2f |", (c >> 8) & 0xFF, c & 0xFF, (unsigned long long)n, tot / 1e6, mx / 1e6);
        if (k >= int(sizeof line) - 40) break;
    }
    printf("%s\n", line);
}
extern "C" Result __real_nvIoctl(u32, u32, void*);
extern "C" Result __wrap_nvIoctl(u32 fd, u32 request, void* argp) { const uint64_t t0 = armGetSystemTick(); const Result r = __real_nvIoctl(fd, request, argp); ioctl_note(request, t0); return r; }
extern "C" Result __real_nvIoctl2(u32, u32, void*, const void*, size_t);
extern "C" Result __wrap_nvIoctl2(u32 fd, u32 request, void* argp, const void* ib, size_t ibs) { const uint64_t t0 = armGetSystemTick(); const Result r = __real_nvIoctl2(fd, request, argp, ib, ibs); ioctl_note(request, t0); return r; }
extern "C" Result __real_nvIoctl3(u32, u32, void*, void*, size_t);
extern "C" Result __wrap_nvIoctl3(u32 fd, u32 request, void* argp, void* ob, size_t obs) { const uint64_t t0 = armGetSystemTick(); const Result r = __real_nvIoctl3(fd, request, argp, ob, obs); ioctl_note(request, t0); return r; }
extern "C" Result __real_svcMapSharedMemory(Handle, void*, size_t, u32);
extern "C" Result __wrap_svcMapSharedMemory(Handle h, void* a, size_t s, u32 p) { const uint64_t t0 = armGetSystemTick(); const Result r = __real_svcMapSharedMemory(h, a, s, p); svc_note(7, t0, s); return r; }
extern "C" Result __real_svcSetMemoryPermission(void*, u64, u32);
extern "C" Result __wrap_svcSetMemoryPermission(void* a, u64 s, u32 p) { const uint64_t t0 = armGetSystemTick(); const Result r = __real_svcSetMemoryPermission(a, s, p); svc_note(8, t0, s); return r; }
extern "C" int __wrap_pthread_create(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
    g_threads_created.fetch_add(1);
    pthread_attr_t a;
    if (attr) a = *attr; else pthread_attr_init(&a);
    size_t sz = 0;
    pthread_attr_getstacksize(&a, &sz);
    if (sz < kMinStack) pthread_attr_setstacksize(&a, kMinStack);
    int rc;
    {   // every thread goes through pinned_start: it logs the thread function + rpmalloc heap id (core -1 = no pin)
        auto* s = new PinnedStart{fn, arg, g_new_thread_core, g_threads_created.load(), {}};
        creator_frames(s->by, 4);
        rc = __real_pthread_create(t, &a, pinned_start, s);
        if (rc) delete s;
    }
    if (!attr) pthread_attr_destroy(&a);
    return rc;
}

// Host-only bursts of work by a guest thread that has left the scheduler rotation (native_reverb.cpp,
// LSWTCS_REVERBOFF): every guest thread is on core 0, so the work moves to core 2 at the audio output thread's
// priority (0x2B: ahead of the glthread worker 0x2C and the compile worker 0x2D, which would otherwise keep the core;
// Horizon does not time-slice equal priorities) and comes back afterwards.
static thread_local s32 g_offcore_prev_core = -1;
static thread_local u64 g_offcore_prev_mask = 0;
static thread_local s32 g_offcore_prev_prio = -1;
extern "C" void lsw_offcore_begin_prio(int prio);
extern "C" void lsw_offcore_begin() { lsw_offcore_begin_prio(0x2B); }
// Same with a chosen priority (the PM4 walk, kernel_stubs.cpp LSWTCS_WALKOFF: its multi-ms bursts at 0x2B starved the
// glthread worker on core 2 and with it the render thread).
extern "C" void lsw_offcore_begin_prio(int new_prio) {
    s32 core = 0; u64 mask = 0;
    if (R_FAILED(svcGetThreadCoreMask(&core, &mask, CUR_THREAD_HANDLE))) { g_offcore_prev_core = -1; return; }
    s32 prio = 0;
    g_offcore_prev_prio = R_SUCCEEDED(svcGetThreadPriority(&prio, CUR_THREAD_HANDLE)) ? prio : -1;
    g_offcore_prev_core = core; g_offcore_prev_mask = mask;
    svcSetThreadPriority(CUR_THREAD_HANDLE, new_prio);
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1u << 2);
}
extern "C" void lsw_offcore_end() {
    if (g_offcore_prev_core < 0) return;
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, g_offcore_prev_core, g_offcore_prev_mask);
    if (g_offcore_prev_prio >= 0) svcSetThreadPriority(CUR_THREAD_HANDLE, g_offcore_prev_prio);
    g_offcore_prev_core = -1;
}

// DIAG: per-core load ([CPULOAD], printed with [GLPROF]). Horizon reports a core's idle ticks only to a thread running
// on that core (InfoType_IdleTickCount, sub-id -1 = the caller's core), so one sampler thread per core, at the lowest
// application priority, reads its core's counter every 100 ms. A sampler only misses its wake-up when its core has no
// idle time at all, so a missing sample means the core was fully busy. libnx threads with 16 KB stacks: std::thread
// would get the 8 MB minimum above. Opt-in (LSWTCS_CPULOAD=1): on hardware (2026-10-11 s8) it read core 0 as 66-75 %
// busy while the guest threads alone used >90 % of it ([SCHEDPROF] cpu=), so its numbers are not trusted yet.
namespace {
struct CoreSample { std::atomic<uint32_t> seq{0}; uint64_t idle = 0, tick = 0; };
CoreSample g_core_sample[4];
Thread g_core_thread[4];
bool g_core_thread_ok[4];
void core_sampler(void* arg) {
    CoreSample& s = g_core_sample[uintptr_t(arg)];
    for (;;) {
        uint64_t idle = 0;
        if (R_SUCCEEDED(svcGetInfo(&idle, InfoType_IdleTickCount, INVALID_HANDLE, UINT64_MAX))) {
            const uint64_t tick = armGetSystemTick();
            s.seq.fetch_add(1, std::memory_order_acq_rel);   // odd: being written
            s.idle = idle; s.tick = tick;
            s.seq.fetch_add(1, std::memory_order_acq_rel);
        }
        svcSleepThread(100000000);
    }
}
}  // namespace
extern "C" void lsw_core_load_start() {
    const char* e = getenv("LSWTCS_CPULOAD");
    if (!(e && e[0] == '1')) return;
    for (int c = 0; c < 4; ++c) {
        const Result rc = threadCreate(&g_core_thread[c], core_sampler, reinterpret_cast<void*>(uintptr_t(c)), nullptr,
                                       0x4000, 0x3B, c);
        const Result rs = R_SUCCEEDED(rc) ? threadStart(&g_core_thread[c]) : rc;
        g_core_thread_ok[c] = R_SUCCEEDED(rs);
        printf("[CPULOAD] core %d sampler: rc 0x%X / 0x%X\n", c, rc, rs);
    }
    fflush(stdout);
}
// [SCHEDPROF] cpu= (kernel_stubs.cpp): the calling thread's handle, and a thread's CPU time across all cores.
// USB `threads`: every pinned host thread with its CPU time since the previous call (core load by thread).
extern "C" void lsw_thread_cpu_table_print(void) {
    static uint64_t last[kThreadTab], t_last = 0;
    const uint64_t now = armTicksToNs(armGetSystemTick());
    const double span = t_last ? double(now - t_last) : 0.0;
    const uint32_t n = g_thread_tab_n.load();
    printf("[THREADS] %u host threads, window %.1f s (cpu %% of one core over the window; fn offsets: addr2line)\n",
           n < kThreadTab ? n : kThreadTab, span / 1e9);
    for (uint32_t i = 0; i < n && i < kThreadTab; ++i) {
        const ThreadRec& r = g_thread_tab[i];
        if (!r.handle) continue;
        uint64_t ticks = 0;
        if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, r.handle, UINT64_MAX))) continue;
        const uint64_t cpu = armTicksToNs(ticks);
        const double pct = (span > 0 && cpu >= last[i]) ? 100.0 * double(cpu - last[i]) / span : -1.0;
        printf("[THREADS]   #%u core %d fn=+0x%llX by +0x%llX cpu total %.1f s, window %.1f %%\n", i, r.core,
               (unsigned long long)r.fn, (unsigned long long)r.by[0], double(cpu) / 1e9, pct);
        last[i] = cpu;
    }
    t_last = now;
}
extern "C" int lsw_thread_tab_count() { const uint32_t n = g_thread_tab_n.load(); return int(n < kThreadTab ? n : kThreadTab); }
extern "C" uint32_t lsw_thread_tab_handle(int i) { return (i >= 0 && uint32_t(i) < kThreadTab) ? g_thread_tab[i].handle : 0; }
extern "C" uint64_t lsw_thread_tab_fn(int i) { return (i >= 0 && uint32_t(i) < kThreadTab) ? g_thread_tab[i].fn : 0; }

// Sampling profiler thread (kernel_stubs.cpp sampleprof_loop): above every worker on its core so a 1 ms sleep really
// wakes it 1 ms later, whatever the glthread worker or a compile is doing there.
extern "C" void lsw_profiler_thread_setup() {
    const Result rc = svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2A);
    printf("[NX] sampling profiler thread priority 0x2A (rc 0x%X), 1 ms, sampleprof.txt every 20 s\n", rc);
}
extern "C" uint64_t lsw_tick_ns(void) { return armTicksToNs(armGetSystemTick()); }
// CPU time the calling thread has run so far (all cores): wall minus this is time it spent descheduled or blocked.
uint64_t g_cpu_ns_render = 0;   // gl_backend.cpp frame_done samples it; kernel_stubs.cpp prints it
extern "C" uint64_t lsw_self_cpu_ns(void) {
    u64 t = 0;
    if (R_FAILED(svcGetInfo(&t, hosversionAtLeast(13, 0, 0) ? InfoType_ThreadTickCount : InfoType_ThreadTickCountDeprecated, CUR_THREAD_HANDLE, UINT64_MAX))) return 0;
    return armTicksToNs(t);
}
// CP thread (kernel_stubs.cpp LSWTCS_CPTHREAD): core 2 below the glthread worker (0x2C), so the driver work the render
// thread waits on still comes first there; LSWTCS_CPTHREAD_PRIO overrides.
// XMA decode worker (lsw_xma.cc): core 1 below the render thread (0x2C); LSWTCS_XMA_CORE / LSWTCS_XMA_PRIO override.
extern "C" void lsw_xma_worker_setup(void) {
    const char* c = getenv("LSWTCS_XMA_CORE"); const int core = c ? int(strtol(c, nullptr, 0)) : 1;
    const char* p = getenv("LSWTCS_XMA_PRIO"); const int prio = p ? int(strtol(p, nullptr, 0)) : 0x2D;
    const Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    const Result rp = svcSetThreadPriority(CUR_THREAD_HANDLE, prio);
    printf("[NX] XMA worker pinned to core %d, priority 0x%X (rc 0x%X / 0x%X)\n", core, prio, rc, rp);
}
// Network worker (lsw_net.inc net_worker): since the socket readiness cache (2026-12-22) it polls the guest sockets
// every 2 ms, an IPC each time. A std::thread without a core lands on its creator's core = the game's core 0; here it
// goes to core 2 below the CP thread (0x2B), glthread (0x2C) and the compile worker (0x2D). LSWTCS_NET_CORE / _PRIO.
extern "C" void lsw_net_worker_setup(void) {
    const char* c = getenv("LSWTCS_NET_CORE"); const int core = c ? int(strtol(c, nullptr, 0)) : 2;
    const char* p = getenv("LSWTCS_NET_PRIO"); const int prio = p ? int(strtol(p, nullptr, 0)) : 0x2E;
    const Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    const Result rp = svcSetThreadPriority(CUR_THREAD_HANDLE, prio);
    printf("[NX] network worker pinned to core %d, priority 0x%X (rc 0x%X / 0x%X)\n", core, prio, rc, rp);
}
extern "C" void lsw_cp_thread_prio(int prio) { svcSetThreadPriority(CUR_THREAD_HANDLE, prio); }   // CP split: pass 2 at LSWTCS_CPSPLIT_PRIO2
extern "C" void lsw_cp_thread_setup(void) {
    // Default core 2, priority 0x2B: above the glthread worker (0x2C). The CP thread is on the game's critical path
    // (the guest blocks on its fences); measured 2026-12-21 hub: 0x2D 50.7 fps -> 0x2B 52.3 fps. LSWTCS_CPTHREAD_CORE /
    // LSWTCS_CPTHREAD_PRIO override.
    const char* e = getenv("LSWTCS_CPTHREAD_PRIO");
    const int prio = e ? int(strtol(e, nullptr, 0)) : 0x2B;
    const char* c = getenv("LSWTCS_CPTHREAD_CORE");
    const int core = c ? int(strtol(c, nullptr, 0)) : 2;
    const Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    const Result rp = svcSetThreadPriority(CUR_THREAD_HANDLE, prio);
    printf("[NX] CP thread pinned to core %d, priority 0x%X (rc 0x%X / 0x%X)\n", core, prio, rc, rp);
}
// Sampling profiler: 0.7-1.2 ms between samples, not a fixed 1 ms (a fixed period locks onto the kernel's timer tick
// and over-samples the moments right after it, e.g. the scheduler hand-offs that timed waits trigger).
extern "C" void lsw_profiler_sleep(void) {
    static uint32_t x = 0x9E3779B9u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    svcSleepThread(700000ll + (x & 0x7FFFF));
}
extern "C" uint64_t lsw_thread_token() { return threadGetCurHandle(); }
extern "C" uint64_t lsw_thread_cpu_ns(uint64_t token) {
    uint64_t ticks = 0;
    if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, Handle(token), UINT64_MAX))) return 0;
    return armTicksToNs(ticks);
}
// Busy % per core since the previous call (one caller: the render thread). -1 = no sampler on that core.
extern "C" void lsw_core_load(float out[4]) {
    static uint64_t prev_idle[4], prev_tick[4];
    for (int c = 0; c < 4; ++c) {
        out[c] = -1.0f;
        if (!g_core_thread_ok[c]) continue;
        CoreSample& s = g_core_sample[c];
        uint64_t idle, tick;
        uint32_t q0, q1;
        do {
            q0 = s.seq.load(std::memory_order_acquire);
            idle = s.idle; tick = s.tick;
            q1 = s.seq.load(std::memory_order_acquire);
        } while ((q0 & 1) || q0 != q1);
        if (!tick) continue;
        if (prev_tick[c] && tick > prev_tick[c]) {
            const double busy = 1.0 - double(idle - prev_idle[c]) / double(tick - prev_tick[c]);
            out[c] = float(std::clamp(busy, 0.0, 1.0) * 100.0);
        } else if (prev_tick[c]) {
            out[c] = 100.0f;   // no new sample: the sampler never got the core
        }
        if (tick > prev_tick[c]) { prev_idle[c] = idle; prev_tick[c] = tick; }
    }
}

// C11 thrd_create for Mesa: newlib defines thrd_success = 4, but switch-mesa 20.1's u_thread_create() does
// `if (ret) return 0;` (assumes thrd_success == 0), so every Mesa worker thread was created and then reported as
// failed: util_queue_init() returned false -> glthread never enabled, Mesa's other queues (e.g. the shader disk-cache
// writer) never ran. Only Mesa uses C11 threads here (our code and libstdc++ use pthreads).
extern "C" int __real_thrd_create(void* thr, int (*func)(void*), void* arg);
extern "C" int __wrap_thrd_create(void* thr, int (*func)(void*), void* arg) {
    const int r = __real_thrd_create(thr, func, arg);
    return r == 4 /* newlib thrd_success */ ? 0 : (r ? r : 2 /* thrd_error */);
}

// ---- crash reports --------------------------------------------------------------------------
// libnx calls this for CPU exceptions (alignment, undefined instruction, brk, host data aborts).
// NOTE: Eden does not raise data aborts for unmapped addresses (EDEN_MEMORY.md probe #2).
// Offsets are relative to _start (ELF address 0 = NRO load base; libnx's __start__ is an absolute,
// unrelocated symbol). Symbolize with: aarch64-none-elf-addr2line -fCe switch/build/lswtcs.elf <offset>
extern "C" void _start();
#define __start__ (*(char*)_start)
alignas(16) u8 __nx_exception_stack[0x10000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
extern "C" void __libnx_exception_handler(ThreadExceptionDump* ctx) {
    const u64 b = (u64)&__start__;
    FILE* f = fopen(LSW_DATA_DIR "/crash.log", "w");
    FILE* outs[2] = {f, stdout};
    for (FILE* o : outs) {
        if (!o) continue;
        fprintf(o, "[CRASH] desc=0x%X pc=0x%llX (+0x%llX) lr=0x%llX (+0x%llX) far=0x%llX sp=0x%llX\n",
                ctx->error_desc, (unsigned long long)ctx->pc.x, (unsigned long long)(ctx->pc.x - b),
                (unsigned long long)ctx->lr.x, (unsigned long long)(ctx->lr.x - b),
                (unsigned long long)ctx->far.x, (unsigned long long)ctx->sp.x);
        for (int i = 0; i < 29; ++i) fprintf(o, "[CRASH] x%-2d=0x%016llX\n", i, (unsigned long long)ctx->cpu_gprs[i].x);
        // Frame-pointer walk (x29 chain), offsets only.
        u64 fp = ctx->fp.x;
        for (int d = 0; d < 32 && fp && !(fp & 7); ++d) {
            MemoryInfo mi; u32 pi;
            if (R_FAILED(svcQueryMemory(&mi, &pi, fp)) || !(mi.perm & Perm_R)) break;
            u64 ret = ((u64*)fp)[1];
            fprintf(o, "[CRASH]   frame %2d ret=+0x%llX\n", d, (unsigned long long)(ret - b));
            fp = ((u64*)fp)[0];
        }
        fflush(o);
    }
    if (f) fclose(f);
    lsw_usblink_flush_sd();   // the log ring (the last lines before the fault) onto the SD
    svcExitProcess();
}

// ---- page write-watch: exception entry with a resume path ------------------------------------
// libnx's weak __libnx_exception_entry copies the kernel's frame into one global dump and runs
// __libnx_exception_handler on one static stack with no way back to the faulting instruction. The page
// write-watch (kernel_stubs.cpp gpu_shm_track, LSWTCS_PAGEWATCH) needs exactly that way back: a guest
// store into a read-only vertex page must be noted, the page made writable, the store re-executed.
// How the kernel delivers a user exception (mesosphere kern_exception_handlers.cpp HandleUserException):
// the ExceptionInfo (x0..x8, lr, sp, pc, pstate, afsr, esr, far = ThreadExceptionFrameA64) is written
// into the process-local region, x0 = type (0x101 data abort), x1 = its address, sp = the end of the
// PLR's small data area (~300 bytes), pc = _start; x9..x28, fp and the NEON registers keep the faulting
// thread's values. svcReturnFromException(0) restores x0..x8, lr, sp, pc, pstate FROM THE PLR and
// resumes, so a handler that leaves the frame alone and preserves x9..x28/q0..q31 re-executes the
// faulting store. One user exception runs at a time per process (KProcess::EnterUserException makes a
// second faulting thread wait), so the single exception stack below is safe to borrow.
// This entry: fast path on __nx_exception_stack (the PLR stack is too small for the NEON save), C
// lsw_fault_handler decides; handled -> svcReturnFromException(0); not ours -> libnx's own sequence,
// transcribed from the installed libnx exception.o, which ends in __libnx_exception_handler above.
extern "C" int lsw_pagewatch_fault(uint64_t far);   // kernel_stubs.cpp: 1 = page made writable, resume
extern "C" int lsw_fault_handler(u64 type, const ThreadExceptionFrameA64* f) {
    if (!f || type != 0x101 /* ExceptionType_DataAbort */) return 0;
    const u32 esr = f->esr;
    // EC 0x24 = data abort from EL0; WnR (bit 6) = a write; FnV (bit 10) = FAR not valid; DFSC 0b0011xx = permission fault
    if ((esr >> 26) != 0x24 || !(esr & (1u << 6)) || (esr & (1u << 10)) || (esr & 0x3Cu) != 0x0Cu) return 0;
    return lsw_pagewatch_fault(f->far);
}
__asm__(R"ASM(
    .section .text.__libnx_exception_entry, "ax", %progbits
    .global __libnx_exception_entry
    .type __libnx_exception_entry, %function
    .balign 4
__libnx_exception_entry:
    cbz     x1, 9f
    // fast path: x2 = PLR sp, switch to the exception stack, save what C may clobber (x9-x18, q0-q31)
    mov     x2, sp
    adrp    x3, __nx_exception_stack
    add     x3, x3, :lo12:__nx_exception_stack
    adrp    x4, __nx_exception_stack_size
    ldr     x4, [x4, :lo12:__nx_exception_stack_size]
    add     x3, x3, x4
    and     x3, x3, #0xFFFFFFFFFFFFFFF0
    sub     x3, x3, #624
    mov     sp, x3
    stp     x9, x10, [sp, #0]
    stp     x11, x12, [sp, #16]
    stp     x13, x14, [sp, #32]
    stp     x15, x16, [sp, #48]
    stp     x17, x18, [sp, #64]
    stp     x0, x1, [sp, #80]
    str     x2, [sp, #96]
    stp     q0, q1, [sp, #112]
    stp     q2, q3, [sp, #144]
    stp     q4, q5, [sp, #176]
    stp     q6, q7, [sp, #208]
    stp     q8, q9, [sp, #240]
    stp     q10, q11, [sp, #272]
    stp     q12, q13, [sp, #304]
    stp     q14, q15, [sp, #336]
    stp     q16, q17, [sp, #368]
    stp     q18, q19, [sp, #400]
    stp     q20, q21, [sp, #432]
    stp     q22, q23, [sp, #464]
    stp     q24, q25, [sp, #496]
    stp     q26, q27, [sp, #528]
    stp     q28, q29, [sp, #560]
    stp     q30, q31, [sp, #592]
    bl      lsw_fault_handler
    mov     x8, x0
    ldp     q0, q1, [sp, #112]
    ldp     q2, q3, [sp, #144]
    ldp     q4, q5, [sp, #176]
    ldp     q6, q7, [sp, #208]
    ldp     q8, q9, [sp, #240]
    ldp     q10, q11, [sp, #272]
    ldp     q12, q13, [sp, #304]
    ldp     q14, q15, [sp, #336]
    ldp     q16, q17, [sp, #368]
    ldp     q18, q19, [sp, #400]
    ldp     q20, q21, [sp, #432]
    ldp     q22, q23, [sp, #464]
    ldp     q24, q25, [sp, #496]
    ldp     q26, q27, [sp, #528]
    ldp     q28, q29, [sp, #560]
    ldp     q30, q31, [sp, #592]
    ldp     x9, x10, [sp, #0]
    ldp     x11, x12, [sp, #16]
    ldp     x13, x14, [sp, #32]
    ldp     x15, x16, [sp, #48]
    ldp     x17, x18, [sp, #64]
    ldp     x0, x1, [sp, #80]
    ldr     x2, [sp, #96]
    mov     sp, x2
    cbz     w8, 1f
    mov     w0, wzr
    bl      svcReturnFromException
    b       .
1:
    // not ours: libnx's __libnx_exception_entry (exception.o), transcribed. Abort if being debugged
    // (unless __nx_exception_ignoredebug), copy the frame into __nx_exceptiondump, redirect the thread
    // to __libnx_exception_returnentry on __nx_exception_stack, which calls __libnx_exception_handler.
    stp     x9, x10, [sp, #-16]!
    stp     x11, x12, [sp, #-16]!
    stp     x13, x14, [sp, #-16]!
    stp     x15, x16, [sp, #-16]!
    stp     x17, x18, [sp, #-16]!
    stp     x19, x20, [sp, #-16]!
    str     x21, [sp, #-16]!
    stp     x0, x1, [sp, #-16]!
    sub     sp, sp, #0x10
    mov     x0, sp
    mov     x1, #8
    mov     w2, wzr
    mov     x3, #0
    bl      svcGetInfo
    mov     w6, w0
    ldr     x7, [sp], #16
    ldp     x0, x1, [sp], #16
    ldr     x21, [sp], #16
    ldp     x19, x20, [sp], #16
    ldp     x17, x18, [sp], #16
    ldp     x15, x16, [sp], #16
    ldp     x13, x14, [sp], #16
    ldp     x11, x12, [sp], #16
    ldp     x9, x10, [sp], #16
    cbnz    w6, 9f
    adrp    x6, __nx_exception_ignoredebug
    ldr     w5, [x6, :lo12:__nx_exception_ignoredebug]
    cbnz    w5, 2f
    cbnz    x7, 9f
2:
    adrp    x2, __nx_exceptiondump
    add     x2, x2, :lo12:__nx_exceptiondump
    mov     x5, x2
    str     w0, [x2], #4
    str     wzr, [x2], #4
    str     wzr, [x2], #4
    str     wzr, [x2], #4
    ldp     x3, x4, [x1]
    str     x5, [x1], #16
    stp     x3, x4, [x2], #16
    ldp     x3, x4, [x1], #16
    stp     x3, x4, [x2], #16
    ldp     x3, x4, [x1], #16
    stp     x3, x4, [x2], #16
    ldp     x3, x4, [x1], #16
    stp     x3, x4, [x2], #16
    ldr     x3, [x1], #8
    str     x3, [x2], #8
    str     x9, [x2], #8
    stp     x10, x11, [x2], #16
    stp     x12, x13, [x2], #16
    stp     x14, x15, [x2], #16
    stp     x16, x17, [x2], #16
    stp     x18, x19, [x2], #16
    stp     x20, x21, [x2], #16
    stp     x22, x23, [x2], #16
    stp     x24, x25, [x2], #16
    stp     x26, x27, [x2], #16
    str     x28, [x2], #8
    str     x29, [x2], #8
    ldr     x3, [x1], #8
    str     x3, [x2], #8
    adrp    x4, __nx_exception_stack
    add     x4, x4, :lo12:__nx_exception_stack
    adrp    x5, __nx_exception_stack_size
    ldr     x5, [x5, :lo12:__nx_exception_stack_size]
    add     x4, x4, x5
    ldr     x3, [x1]
    str     x4, [x1], #8
    str     x3, [x2], #8
    adrp    x4, __libnx_exception_returnentry
    add     x4, x4, :lo12:__libnx_exception_returnentry
    ldr     x3, [x1]
    str     x4, [x1], #8
    str     x3, [x2], #8
    str     xzr, [x2], #8
    stp     q0, q1, [x2], #32
    stp     q2, q3, [x2], #32
    stp     q4, q5, [x2], #32
    stp     q6, q7, [x2], #32
    stp     q8, q9, [x2], #32
    stp     q10, q11, [x2], #32
    stp     q12, q13, [x2], #32
    stp     q14, q15, [x2], #32
    stp     q16, q17, [x2], #32
    stp     q18, q19, [x2], #32
    stp     q20, q21, [x2], #32
    stp     q22, q23, [x2], #32
    stp     q24, q25, [x2], #32
    stp     q26, q27, [x2], #32
    stp     q28, q29, [x2], #32
    stp     q30, q31, [x2], #32
    ldr     w3, [x1], #4
    str     w3, [x2], #4
    ldr     w3, [x1], #4
    str     w3, [x2], #4
    ldr     w3, [x1], #4
    str     w3, [x2], #4
    ldr     w3, [x1], #4
    str     w3, [x2], #4
    ldr     x3, [x1], #8
    str     x3, [x2], #8
    mov     w0, wzr
    b       8f
9:
    mov     w0, #0xf801
8:
    bl      svcReturnFromException
    b       .
    .size __libnx_exception_entry, . - __libnx_exception_entry
    .previous
)ASM");

// exit/abort wrappers (-Wl,--wrap=...): log who ended the process. Symbolize like crash offsets.
extern "C" [[noreturn]] void __real_exit(int);
extern "C" [[noreturn]] void __real_abort(void);
extern "C" volatile int g_lsw_exiting = 0;   // gl_backend.cpp: the render thread parks instead of swapping on a torn-down window (fatal 2349-0008)
extern "C" [[noreturn]] void __wrap_exit(int code) {
    g_lsw_exiting = 1;
    printf("[NX] exit(%d) called from +0x%llX\n", code,
           (unsigned long long)((u64)__builtin_return_address(0) - (u64)&__start__));
    fflush(stdout);
    lsw_usblink_flush_sd();
    __real_exit(code);
}
extern "C" [[noreturn]] void __wrap_abort(void) {
    printf("[NX] abort() called from +0x%llX\n",
           (unsigned long long)((u64)__builtin_return_address(0) - (u64)&__start__));
    fflush(stdout);
    __real_abort();
}

// C++ throws (-Wl,--wrap=__cxa_throw): the runtime is built without exception handling, so any
// libstdc++ throw ends in std::terminate. Log the type and the thrower's frames first.
static void log_backtrace(const char* tag) {
    const u64 b = (u64)&__start__;
    u64 fp = (u64)__builtin_frame_address(0);
    for (int d = 0; d < 24 && fp && !(fp & 7); ++d) {
        MemoryInfo mi; u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, fp)) || !(mi.perm & Perm_R)) break;
        printf("[NX] %s frame %2d ret=+0x%llX\n", tag, d, (unsigned long long)(((u64*)fp)[1] - b));
        fp = ((u64*)fp)[0];
    }
    fflush(stdout);
}
extern "C" [[noreturn]] void __real___cxa_throw(void*, std::type_info*, void (*)(void*));
extern "C" void lsw_usblink_flush_sd();   // usb_link.cpp: fsync the SD copy of the log
extern "C" [[noreturn]] void __wrap___cxa_throw(void* obj, std::type_info* type, void (*dtor)(void*)) {
    printf("[NX] C++ throw of %s\n", type ? type->name() : "?");
    // Backtrace first: the 2026-12-22 bad_alloc log ended inside the [RPM] report (the process died before the next
    // SD flush), so the thrower was never seen. Then the heap picture, then an explicit sync.
    log_backtrace("throw");
    if (type && *type == typeid(std::bad_alloc)) {
        uint64_t arena, used, fr;
        lsw_heap_stats(&arena, &used, &fr);
        uint64_t pu, pt;
        lsw_process_mem(&pu, &pt);
        printf("[NXMEM] at bad_alloc: heap arena %llu MB, in use %llu MB, free in arena %llu MB, process %llu of %llu MB, "
               "host threads created %u, rp heap %d\n",
               (unsigned long long)(arena >> 20), (unsigned long long)(used >> 20), (unsigned long long)(fr >> 20),
               (unsigned long long)(pu >> 20), (unsigned long long)(pt >> 20), lsw_threads_created(), lsw_rp_thread_heap_id());
        fflush(stdout);
        lsw_rpmalloc_report(2);   // full breakdown + top 40 call sites + rpmalloc's per-heap dump
    }
    fflush(stdout);
    lsw_usblink_flush_sd();
    __real___cxa_throw(obj, type, dtor);
}

// ---- C++ runtime self-test ------------------------------------------------------------------
// The runtime relies on std::call_once / std::thread / std::condition_variable (dbg_ram, the GIL
// scheduler). Exercise each once at startup and log, so a libstdc++/libnx gap shows up by name.
static void runtime_selftest() {
    printf("[NX] selftest: call_once..."); fflush(stdout);
    static std::once_flag once; int hits = 0;
    std::call_once(once, [&] { ++hits; });
    std::call_once(once, [&] { ++hits; });
    printf(" ok (%d)\n[NX] selftest: thread...", hits); fflush(stdout);
    int v = 0;
    std::thread t([&] { v = 42; });
    t.join();
    printf(" ok (%d)\n[NX] selftest: condvar...", v); fflush(stdout);
    std::mutex m; std::condition_variable cv; bool ready = false;
    std::thread t2([&] { std::lock_guard<std::mutex> lk(m); ready = true; cv.notify_all(); });
    { std::unique_lock<std::mutex> lk(m); cv.wait_for(lk, std::chrono::seconds(2), [&] { return ready; }); }
    t2.join();
    printf(" ok (%d)\n", (int)ready); fflush(stdout);
}

// libnx's pthread_detach fails, so std::thread::detach() throws (-> terminate). The runtime detaches
// long-lived workers (trace flusher, XMA, ...): report success; the thread runs on and its control
// block is simply never reclaimed (-Wl,--wrap=pthread_detach).
extern "C" int __wrap_pthread_detach(pthread_t) { return 0; }

// DIAG: time threads spend acquiring newlib's single malloc lock (-Wl,--wrap=__malloc_lock). Parallel
// shader builds ran 10-20x slower than one build alone (2026-10-08); this measures whether malloc
// contention is why. Acquisitions over ~1 us (20 ticks of the 19.2 MHz counter) count as contended.
struct _reent;
extern "C" void __real___malloc_lock(struct _reent*);
static uint64_t s_malloc_wait_ticks = 0, s_malloc_contended = 0, s_malloc_calls = 0;
extern "C" void __wrap___malloc_lock(struct _reent* r) {
    const uint64_t t0 = armGetSystemTick();
    __real___malloc_lock(r);
    const uint64_t d = armGetSystemTick() - t0;
    ++s_malloc_calls;   // under the lock: exact
    if (d > 20) { s_malloc_wait_ticks += d; ++s_malloc_contended; }
}
// Totals so far: wait in ns, contended acquisitions, all acquisitions.
extern "C" void lsw_malloc_lock_stats(uint64_t* wait_ns, uint64_t* contended, uint64_t* calls) {
    *wait_ns = armTicksToNs(s_malloc_wait_ticks);
    *contended = s_malloc_contended;
    *calls = s_malloc_calls;
}

// ---- init -----------------------------------------------------------------------------------
extern "C" void lsw_switch_init() {
    mkdir(LSW_DATA_DIR, 0777);
    chdir(LSW_DATA_DIR);
    // The previous session's logs are kept as *_prev.log (a relaunch used to overwrite them before they were read:
    // the [FTRING] of a camera capture was lost, 2026-10-09). Capture triggers left by a session that ended
    // mid-capture are dropped, or the first frame of this one is captured (a black shot_1.png).
    for (const char* n : {"stdout", "trace", "frames"}) {
        char cur[32], prev[32];
        snprintf(cur, sizeof cur, "%s.log", n);
        snprintf(prev, sizeof prev, "%s_prev.log", n);
        remove(prev);
        rename(cur, prev);
    }
    remove("shot_now");
    remove("resdump_now");
    // stdout/stderr -> log file (printf is the runtime's main log; dbg_ram writes trace.log).
    g_stdout_log = lsw_usblink_stdout_tee(LSW_DATA_DIR "/stdout.log");   // usb_link.cpp: SD file + live USB mirror
    freopen(LSW_DATA_DIR "/stderr.log", "w", stderr);
    printf("[NX] LSWTCS Switch runtime\n");
    printf("[NX] TotalMemory %llu MB, UsedMemory %llu MB at start\n",
           (unsigned long long)(info_u64(InfoType_TotalMemorySize) >> 20),
           (unsigned long long)(info_u64(InfoType_UsedMemorySize) >> 20));
    // Profile-guided optimisation (LSW_GAME_PGO=generate builds): libgcov writes one .gcda per game-code unit at exit
    // or on the link's "pgodump", under GCOV_PREFIX. The compiler embedded the PC build directory (backslashes, then
    // "/GameCode.dir/unity/game_N.gcda"); only '/' is a separator here, so STRIP=3 leaves "/game_N.gcda" and the
    // files land flat in the data dir. The aarch64-none-elf libgcov has no mkdir: a missing directory is a silent
    // skip (that is why the earlier pgo/GameCode.dir/unity layout produced nothing). env.txt may override.
    setenv("GCOV_PREFIX", LSW_DATA_DIR, 0);
    setenv("GCOV_PREFIX_STRIP", "3", 0);
    load_env_file(LSW_DATA_DIR "/env.txt");
    lsw_fps_share_connect();   // fps_share.cpp: Status Monitor overlay; needs sm: to itself, so before any other thread
    lsw_usblink_start();   // live log / stats / file transfer over the USB cable (LSWTCS_USBLINK=0 turns it off)
    runtime_selftest();
}

// ---- guest memory window ----------------------------------------------------------------------
// Probe #2 (Eden/EDEN_MEMORY.md): no overcommit, no svcMapPhysicalMemory, so each used range is
// heap memory turned into code memory and mapped RW (MapOwner) at its exact window offset.
// Unbacked parts of the window stay unmapped. NOTE: Eden does not fault on unmapped accesses
// (reads 0, drops writes); real hardware does.
// Measured on PC (kernel_stubs "memscan_now", hub, single-view): touched guest memory is
// 0x7FC/0x7FE MMIO pages, 0x80000000-0x9F400000 and the table; plus ONE page each at 0x00000000,
// 0x01000000 and 0x79600000 (near-null reads? not investigated yet; backed so hardware does not fault
// where Windows read zeros). The 0xE0000000 pool is skipped when LSWTCS_HEAPBYPASS=0 (the run config).
namespace {
struct Range { uint64_t off, size; const char* what; bool bypass_only; };
const Range kRanges[] = {
    { 0x00000000ull, 0x00100000ull, "stray page 0x00000000 (1 MB)", false },
    { 0x01000000ull, 0x00100000ull, "stray page 0x01000000 (1 MB)", false },
    { 0x79600000ull, 0x00100000ull, "stray page 0x79600000 (1 MB)", false },
    { 0x7F000000ull, 0x01000000ull, "GPU writeback + MMIO 0x7F000000", false },
    { 0x80000000ull, 0x20000000ull, "physical 512 MB (image, vheap, phys)", false },
    { 0xE0000000ull, 0x10000000ull, "small-alloc pool (unless LSWTCS_HEAPBYPASS=0)", true },
    { 0x100000000ull, 0x04000000ull, "dispatch table", false },
};
}

// Page write-watch support (kernel_stubs.cpp gpu_shm_track): single pages of the 512 MB range go read-only and
// back. svcSetMemoryPermission needs a memory state with KMemoryState_FlagCanReprotect (mesosphere
// kern_k_memory_block.hpp: Normal, CodeData, AliasCodeData only). Code memory (svcControlCodeMemory MapOwner) is
// GeneratedCode and refuses it, so that range is mapped with svcMapProcessCodeMemory (AliasCode) and made writable
// with svcSetProcessMemoryPermission (-> AliasCodeData) instead. Both SVCs are in hbloader's capabilities and the
// process handle comes from hbloader (envGetOwnProcessHandle). LSWTCS_ALIASMAP=0 keeps the code-memory mapping.
static int g_guest_reprotectable = 0;
extern "C" int lsw_switch_guest_reprotectable(void) { return g_guest_reprotectable; }
extern "C" uint32_t lsw_switch_page_protect(void* p, size_t n, int writable) {
    return svcSetMemoryPermission(p, n, writable ? Perm_Rw : Perm_R);
}
extern "C" int lsw_switch_page_writable(const void* p) {
    MemoryInfo mi; u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, (u64)p))) return 1;
    return (mi.perm & Perm_W) != 0;
}

extern "C" uint8_t* lsw_switch_guest_window(size_t size) {
    virtmemLock();
    uint8_t* w = (uint8_t*)virtmemFindAslr(size, 0x10000);
    VirtmemReservation* res = w ? virtmemAddReservation(w, size) : nullptr;
    virtmemUnlock();
    if (!res) { printf("[NX] cannot reserve 0x%zX-byte guest window\n", size); return nullptr; }
    printf("[NX] guest window %p (0x%zX bytes)\n", (void*)w, size);
    const char* hb = getenv("LSWTCS_HEAPBYPASS");
    const bool bypass = !(hb && hb[0] == '0');   // same default as main.cpp lswtcs_bypass_on(): ON unless "0"
    for (const Range& r : kRanges) {
        if (r.off + r.size > size || (r.bypass_only && !bypass)) continue;
        void* src = aligned_alloc(0x1000, r.size);
        if (!src) { printf("[NX]   %-40s alloc 0x%llX FAILED\n", r.what, (unsigned long long)r.size); return nullptr; }
        Handle h;
        Result rc = 0;
        bool aliased = false;
        const char* am = getenv("LSWTCS_ALIASMAP");
        if (r.off == 0x80000000ull && !(am && am[0] == '0')) {
            const Handle proc = envGetOwnProcessHandle();
            if (proc == INVALID_HANDLE) printf("[NX]   no own process handle from the loader: 512 MB range stays code memory (no page write-watch)\n");
            else {
                rc = svcMapProcessCodeMemory(proc, (u64)(w + r.off), (u64)src, r.size);
                if (R_SUCCEEDED(rc)) {
                    rc = svcSetProcessMemoryPermission(proc, (u64)(w + r.off), r.size, Perm_Rw);
                    if (R_FAILED(rc)) svcUnmapProcessCodeMemory(proc, (u64)(w + r.off), (u64)src, r.size);
                }
                if (R_SUCCEEDED(rc)) { aliased = true; g_guest_reprotectable = 1; }
                else printf("[NX]   alias mapping of the 512 MB range failed rc=0x%X: code memory instead (no page write-watch)\n", rc);
            }
        }
        if (!aliased) {
            rc = svcCreateCodeMemory(&h, src, r.size);
            if (R_SUCCEEDED(rc)) rc = svcControlCodeMemory(h, CodeMapOperation_MapOwner, w + r.off, r.size, Perm_Rw);
            if (R_FAILED(rc)) { printf("[NX]   %-40s map FAILED rc=0x%X\n", r.what, rc); return nullptr; }
        }
        memset(w + r.off, 0, r.size);
        printf("[NX]   +0x%09llX %-40s %4llu MB%s\n", (unsigned long long)r.off, r.what, (unsigned long long)(r.size >> 20),
               aliased ? " (alias mapping, pages reprotectable)" : "");
    }
    printf("[NX] UsedMemory after window: %llu MB\n", (unsigned long long)(info_u64(InfoType_UsedMemorySize) >> 20));
    return w;
}

// ---- entry ----------------------------------------------------------------------------------
static void* runtime_thread(void*) { int rc = lsw_runtime_main(); printf("[NX] runtime main returned %d\n", rc); return nullptr; }

int main(int, char**) {
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 16u << 20);
    if (pthread_create(&t, &a, runtime_thread, nullptr) != 0) return 1;
    pthread_attr_destroy(&a);
    pthread_join(t, nullptr);
    if (g_stdout_log) fflush(g_stdout_log);
    lsw_usblink_flush_sd();
    return 0;
}
