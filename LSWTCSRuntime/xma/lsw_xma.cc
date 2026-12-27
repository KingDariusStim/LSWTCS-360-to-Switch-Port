// ── XMA decoder hardware (replaces Xenia's XmaDecoder; the per-context decode is Xenia's
// XmaContextNew, compiled unchanged against xma/shim) ─────────────────────────────────────────
// The 360 decodes XMA in hardware: 320 64-byte contexts in physical memory, whose physical base
// the game reads from MMIO 0x7FEA1800 (ContextArrayAddress). The game's XMA library writes
// bitmasks to Kick (0x7FEA1940+), Lock (0x7FEA1A40+) and Clear (0x7FEA1A80+) registers; those
// stwbrx sites in ppc_recomp.493.cpp call lswtcs_xma_mmio_store (our guest memory has no MMIO
// traps). Kicks decode synchronously (Xenia use_dedicated_xma_thread=false behaviour) and a host
// worker thread keeps decoding enabled contexts afterwards, like Xenia's WorkerThreadMain.
#include <windows.h>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>

#include "xenia/apu/xma_context_new.h"
#include "xenia/memory.h"

extern "C" void dbg_ram(const char* fmt, ...);
extern "C" void lswtcs_sched_snapshot();   // DIAG (kernel_stubs.cpp)

namespace {
constexpr uint32_t kContextCount = 320;
constexpr uint32_t kMmioBase = 0x7FEA0000u;
constexpr uint32_t kRegContextArrayAddress = 0x600, kRegKick = 0x650, kRegLock = 0x690,
                   kRegClear = 0x6A0;

uint8_t* g_xbase = nullptr;
xe::Memory* g_mem = nullptr;
// Created when the game first allocates that index, then kept for reuse (2026-12-27). All 320 at start-up held 220 MB
// (0.7 MB of ffmpeg state each) while the game has about 40 allocated at a time. Atomic: the worker scans the table.
std::atomic<xe::apu::XmaContext*> g_ctx[kContextCount] = {};
uint32_t g_first = 0;                 // guest VA of context 0
bool g_used[kContextCount] = {};
std::mutex g_alloc_mx;
HANDLE g_work_event = nullptr;
std::atomic<uint64_t> g_fn[8];   // DIAG call counters (lswtcs_fncount)
std::atomic<uint64_t> g_kicks{0}, g_works{0}, g_locks{0}, g_clears{0}, g_other{0};

// The worker's core / priority (Switch: platform_switch.cpp pins it off core 0, where the guest audio thread runs).
extern "C" __attribute__((weak)) void lsw_xma_worker_setup() {}
// LSWTCS_XMA_SYNC=1: decode on the kicking guest thread as before (2026-12-21: the decode was ~2 ms of core 0 per
// frame under the guest audio thread's turn; default = the worker thread decodes, woken by the kick).
bool xma_sync() { static const bool on = [] { const char* e = getenv("LSWTCS_XMA_SYNC"); return e && e[0] == '1'; }(); return on; }
void worker_main() {
    lsw_xma_worker_setup();
    for (;;) {
        bool did = false;
        for (uint32_t i = 0; i < kContextCount; ++i)
            if (g_ctx[i] && g_ctx[i].load()->is_enabled() && g_ctx[i].load()->Work()) { did = true; ++g_works; }
        if (!did) WaitForSingleObject(g_work_event, 4);
        static DWORD last = GetTickCount();
        if (GetTickCount() - last >= 5000) {   // periodic activity report
            last = GetTickCount();
            uint32_t en = 0, al = 0;
            for (uint32_t i = 0; i < kContextCount; ++i) if (g_ctx[i]) { en += g_ctx[i].load()->is_enabled(); al += g_ctx[i].load()->is_allocated(); }
            dbg_ram("[XMA] stat: kicks=%llu locks=%llu clears=%llu other=%llu works=%llu allocated=%u enabled=%u\n",
                    (unsigned long long)g_kicks.load(), (unsigned long long)g_locks.load(), (unsigned long long)g_clears.load(),
                    (unsigned long long)g_other.load(), (unsigned long long)g_works.load(), al, en);
            lswtcs_sched_snapshot();
            dbg_ram("[XMA] chain: DAA20=%llu DAB90=%llu F1258=%llu EF820=%llu EF920=%llu F0D30=%llu\n",
                    (unsigned long long)g_fn[0].load(), (unsigned long long)g_fn[1].load(), (unsigned long long)g_fn[2].load(),
                    (unsigned long long)g_fn[3].load(), (unsigned long long)g_fn[4].load(), (unsigned long long)g_fn[5].load());
        }
    }
}
}  // namespace

extern "C" void lswtcs_fncount(int id) { if (id >= 0 && id < 8) ++g_fn[id]; }

// base = g_base; ctx_va = guest VA of a 320*64-byte, 256-aligned block in physical memory.
extern "C" int lswtcs_xma_init(uint8_t* base, uint32_t ctx_va) {
    if (g_mem) return 1;
    g_xbase = base;
    g_mem = new xe::Memory(base);
    g_first = ctx_va;
    memset(ppc_view_base[ctx_va >> 29] + ctx_va, 0, kContextCount * 64);  // folded (single-view)
    // Registers the game READS: ContextArrayAddress (lwbrx -> stored little-endian).
    uint32_t phys = ctx_va & 0x1FFFFFFFu;
    *reinterpret_cast<uint32_t*>(base + kMmioBase + kRegContextArrayAddress * 4) = phys;
    g_work_event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    std::thread(worker_main).detach();
    dbg_ram("[XMA] decoder up: %u contexts at VA 0x%08X (phys 0x%08X)\n", kContextCount, ctx_va, phys);
    printf("[XMA] decoder up: %u contexts at VA 0x%08X\n", kContextCount, ctx_va); fflush(stdout);
    return 1;
}

extern "C" uint32_t lswtcs_xma_alloc() {
    if (!g_mem) return 0;
    std::lock_guard<std::mutex> lk(g_alloc_mx);
    for (uint32_t i = 0; i < kContextCount; ++i) {
        if (g_used[i]) continue;
        xe::apu::XmaContext* c = g_ctx[i].load();
        if (!c) {
            auto* n = new xe::apu::XmaContextNew();
            if (n->Setup(i, g_mem, g_first + i * 64)) { dbg_ram("[XMA] context %u setup FAILED\n", i); delete n; continue; }
            g_ctx[i].store(c = n);
            static uint32_t made = 0;
            if (++made % 16 == 0) { printf("[XMA] %u decoder contexts created\n", made); fflush(stdout); }
        }
        g_used[i] = true; c->set_is_allocated(true);
        return g_first + i * 64;
    }
    return 0;
}

extern "C" void lswtcs_xma_release(uint32_t ptr) {
    if (!g_mem || ptr < g_first || ptr >= g_first + kContextCount * 64) return;
    uint32_t i = (ptr - g_first) >> 6;
    std::lock_guard<std::mutex> lk(g_alloc_mx);
    if (g_ctx[i]) g_ctx[i].load()->Release();
    g_used[i] = false;
}

// A guest stwbrx to addr; value = the source register (the logical register value). The raw
// store keeps stwbrx semantics (host-native bytes, read back by the game's lwbrx).
extern "C" void lswtcs_xma_mmio_store(uint8_t* base, uint32_t addr, uint32_t value) {
    *reinterpret_cast<volatile uint32_t*>(base + addr) = value;
    if ((addr & 0xFFFF0000u) != kMmioBase || !g_mem) return;
    uint32_t r = (addr & 0xFFFF) / 4;
    if (r >= kRegKick && r < kRegKick + 10) {
        uint32_t id0 = (r - kRegKick) * 32, v = value;
        while (v) {
            uint32_t id = id0 + std::countr_zero(v); v &= v - 1;
            if (id < kContextCount && g_ctx[id]) {
                g_ctx[id].load()->Enable();
                if (xma_sync() && g_ctx[id].load()->Work()) ++g_works;
                ++g_kicks;
            }
        }
        if (g_work_event) SetEvent(g_work_event);
        static uint64_t last = 0;
        if (g_kicks - last >= 2000 || last == 0) { last = g_kicks; dbg_ram("[XMA] kicks=%llu works=%llu\n", (unsigned long long)g_kicks.load(), (unsigned long long)g_works.load()); }
    } else if (r >= kRegLock && r < kRegLock + 10) {
        ++g_locks;
        uint32_t id0 = (r - kRegLock) * 32, v = value;
        while (v) {
            uint32_t id = id0 + std::countr_zero(v); v &= v - 1;
            if (id < kContextCount && g_ctx[id]) { g_ctx[id].load()->Disable(); g_ctx[id].load()->Block(false); }
        }
    } else if (r >= kRegClear && r < kRegClear + 10) {
        ++g_clears;
        uint32_t id0 = (r - kRegClear) * 32, v = value;
        while (v) {
            uint32_t id = id0 + std::countr_zero(v); v &= v - 1;
            if (id < kContextCount && g_ctx[id]) g_ctx[id].load()->Clear();
        }
    } else {
        ++g_other;
    }
}
