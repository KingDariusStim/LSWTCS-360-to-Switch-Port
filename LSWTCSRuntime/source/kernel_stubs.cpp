// Project root (set by CMake); data files are resolved relative to it.
#ifndef LSW_ROOT_DIR
#define LSW_ROOT_DIR ".."
#endif
// Game files (Switch: sdmc:/lswtcs, set by switch/CMakeLists.txt).
#ifndef LSW_DATA_DIR
#define LSW_DATA_DIR LSW_ROOT_DIR "/Convert 360/LSWTCS"
#endif
#ifdef __SWITCH__
#include <arm_neon.h>
#endif
#include <set>
#include "../../Convert 360/LSWTCS/output/ppc_context.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdarg>
#include <cstdlib>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <vector>
#include <deque>
#include <algorithm>
#include <atomic>
#include <chrono>
#ifdef _WIN32
#  include <windows.h>
#endif
#include "gpu_d3d12.h"
#include "xenos_vs.h"

// g_base is defined in main.cpp; VdSwap needs it to pass to the GPU renderer.
extern uint8_t* g_base;
// Host pointer for a guest address in host-side code: folds the 0xA0000000/0xC0000000 physical views
// onto 0x80000000 like PPC_HOST() does for generated code (ppc_context.h, LSW_ADDR_FOLD).
static inline uint8_t* lsw_host(uint32_t a) { return g_base + ppc_fold(a); }
extern "C" void lswtcs_set_vtable_watch();  // arms the fs-device vtable hardware watchpoint (main.cpp)
extern "C" void lswtcs_set_pending_shad(const char* hash);  // gpu_d3d12.cpp — harvester hash↔HLSL pairing

// If `path` is a SHAD-cache open (…\SHAD\0X<hash>), record the bare hash token so
// the next Path-B compile can be paired with the game's shader hash (harvester).
static void note_shad_open(const std::string& path) {
    size_t s = path.find("SHAD");
    if (s == std::string::npos) return;
    // take the trailing filename component after SHAD's separator
    size_t sep = path.find_last_of("\\/");
    const char* tok = (sep != std::string::npos) ? path.c_str() + sep + 1 : path.c_str() + s;
    if (tok[0]) lswtcs_set_pending_shad(tok);
}

// Diagnostic: logs indirect-call sites whose target is out-of-range or whose
// resolved host function is null (skipped by the guarded PPC_CALL_INDIRECT_FUNC
// macro). target = guest call target; lr = return addr (call site = lr-4).
extern "C" void ppc_indirect_skip_log(uint32_t target, uint32_t lr) {
    static std::mutex m; static std::unordered_map<uint64_t,uint32_t> seen; static int total = 0;
    std::lock_guard<std::mutex> lk(m);
    uint64_t key = ((uint64_t)lr << 32) | target;
    uint32_t n = ++seen[key];
    if (n <= 2 && total < 60) { ++total;
        dbg_ram("[INDSKIP] target=0x%08X callsite=0x%08X (#%u for this site)\n", target, lr - 4, n);

    }
}

// ── CMDLOG: script native-command veneer tracer (LSWTCS_CMDLOG=1) ──────────────
// The GSC script VM calls native commands through six identical 1669-entry ×
// 16-byte veneer ladders; call sites are PATCHED INTO SCRIPT DATA at load time
// (linker loop at 0x825F035C computes base+idx*16 per module), so there is no
// static dispatcher to instrument. Instead: wrap every ladder slot in the
// dispatch table with a tiny x64 thunk (mov r8d,id; jmp lswtcs_cmdlog_hit) that
// logs (cmd idx, ladder, ctx.lr = VM exec call site, r3/r4) then calls the
// original veneer. Goal: see which commands the frontend script issues and where
// it stalls short of #1213 (sub_8220EB58, the titles scene loader).
// 12 ladders: the six EB58-referencing ones found first, plus six more found
// via "which veneers form 0x8220D680" (frontend loop = command 736 in all 12;
// sets differ per module — e.g. only the first six bind cmd 1213 to EB58).
#define LSW_CMDLOG_L 12
static const uint32_t LSW_CMDLOG_BASES[LSW_CMDLOG_L] = {
    0x82AEFBB4, 0x82D345DC, 0x82D4458C, 0x82DB20C8, 0x82E10EAC, 0x82E581DC,
    0x82D83204, 0x82DC3ED4, 0x82DD890C, 0x82E263E0, 0x82E338E4, 0x82E43740 };
static const uint32_t LSW_CMDLOG_N = 1669;
static PPCFunc* g_cmdlog_orig[LSW_CMDLOG_L * 1669];
static uint32_t g_cmdlog_count[LSW_CMDLOG_L * 1669];

extern "C" void lswtcs_cmdlog_hit(PPCContext& ctx, uint8_t* base, uint32_t id) {
    uint32_t idx = id % LSW_CMDLOG_N, ladder = id / LSW_CMDLOG_N;
    uint32_t n = ++g_cmdlog_count[id];
    // first 4 hits per command always; then every 4096th; #1213 always
    if (n <= 4 || idx == 1213 || (n & 0xFFF) == 0) {
        printf("[CMDLOG] cmd=%u L%u #%u lr=%08X r3=%08X r4=%08X\n",
               idx, ladder + 1, n, (uint32_t)ctx.lr, ctx.r3.u32, ctx.r4.u32);
        fflush(stdout);
    }
    g_cmdlog_orig[id](ctx, base);
}

extern "C" void lswtcs_cmdlog_install(uint8_t* base) {
    const char* e = getenv("LSWTCS_CMDLOG");
    if (!e || e[0] == '0') return;
#ifdef _WIN32
    const size_t STUB = 32;
    uint8_t* pool = (uint8_t*)VirtualAlloc(nullptr, LSW_CMDLOG_L * LSW_CMDLOG_N * STUB,
                                           MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!pool) { printf("[CMDLOG] thunk pool alloc failed\n"); return; }
    int installed = 0, missing = 0;
    for (uint32_t L = 0; L < LSW_CMDLOG_L; L++) {
        for (uint32_t i = 0; i < LSW_CMDLOG_N; i++) {
            uint32_t guest = LSW_CMDLOG_BASES[L] + i * 16;
            PPCFunc** slot = &PPC_LOOKUP_FUNC(base, guest);
            PPCFunc* orig = *slot;
            if (!orig) { missing++; continue; }
            uint32_t id = L * LSW_CMDLOG_N + i;
            g_cmdlog_orig[id] = orig;
            uint8_t* st = pool + (size_t)id * STUB;
            st[0] = 0x41; st[1] = 0xB8; memcpy(st + 2, &id, 4);        // mov r8d, id
            uint64_t fp = (uint64_t)&lswtcs_cmdlog_hit;
            st[6] = 0x48; st[7] = 0xB8; memcpy(st + 8, &fp, 8);        // mov rax, imm64
            st[16] = 0xFF; st[17] = 0xE0;                              // jmp rax
            *slot = (PPCFunc*)st;
            installed++;
        }
    }
    FlushInstructionCache(GetCurrentProcess(), pool, LSW_CMDLOG_L * LSW_CMDLOG_N * STUB);
    printf("[CMDLOG] installed %d veneer thunks (%d slots empty)\n", installed, missing);

    // Companion probe: periodically scan guest RAM for BE u32 values that point
    // INTO a ladder (16-aligned to a veneer entry). If the script linker ran,
    // script data is full of such pointers; zero hits ⇒ scripts never linked
    // (blocker is upstream of the VM). Hits also reveal WHERE script data lives.
    std::thread([base]() {
        for (int pass = 1; pass <= 3; pass++) {
            std::this_thread::sleep_for(std::chrono::seconds(45));
            uint64_t hits = 0; int shown = 0;
            uint32_t hist1213 = 0;
            for (uint64_t a = 0x82000000ull; a < 0x96000000ull; a += 4) {
                uint32_t v = __builtin_bswap32(*(uint32_t*)(base + a));
                for (int L = 0; L < LSW_CMDLOG_L; L++) {
                    uint32_t b = LSW_CMDLOG_BASES[L];
                    if (v >= b && v < b + LSW_CMDLOG_N * 16 && ((v - b) & 15) == 0) {
                        // skip self-hits inside the ladders' own code bytes
                        bool inLadder = false;
                        for (int M = 0; M < LSW_CMDLOG_L; M++) {
                            uint32_t bm = LSW_CMDLOG_BASES[M];
                            if (a >= bm && a < bm + LSW_CMDLOG_N * 16) { inLadder = true; break; }
                        }
                        if (inLadder) break;
                        hits++;
                        uint32_t idx = (v - b) / 16;
                        if (idx == 1213) hist1213++;
                        if (shown < 24) {
                            printf("[LADSCAN%d] ptr at 0x%08llX -> L%d cmd=%u\n",
                                   pass, (unsigned long long)a, L + 1, idx);
                            shown++;
                        }
                        break;
                    }
                }
            }
            printf("[LADSCAN%d] total ladder-pointers=%llu (cmd1213 refs=%u)\n",
                   pass, (unsigned long long)hits, hist1213);
            fflush(stdout);
        }
    }).detach();
#endif
}

// ── FNTRACE: generic per-run function tracer (LSWTCS_FNTRACE=hex,hex,…) ────────
// Wraps the dispatch-table slots of the listed guest functions with logging
// thunks (same mechanism as CMDLOG). NOTE: only INDIRECT calls (vtable/function-
// pointer) go through the table — direct `bl` sites compile to direct host calls
// and are NOT seen. Use on indirect-dispatch roots.
static const int FT_MAX = 64;
static struct { uint32_t guest; PPCFunc* orig; uint32_t count; } g_ft[FT_MAX];

extern "C" void lswtcs_fntrace_hit(PPCContext& ctx, uint8_t* base, uint32_t i) {
    auto& e = g_ft[i];
    uint32_t n = ++e.count;
    if (n <= 8 || (n & 0x3FF) == 0) {
        printf("[FNTRACE] %08X #%u lr=%08X r3=%08X r4=%08X r5=%08X r6=%08X\n",
               e.guest, n, (uint32_t)ctx.lr, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
        fflush(stdout);
    }
    e.orig(ctx, base);
}

extern "C" void lswtcs_fntrace_install(uint8_t* base) {
    const char* env = getenv("LSWTCS_FNTRACE");
    if (!env || !*env) return;
#ifdef _WIN32
    const size_t STUB = 32;
    uint8_t* pool = (uint8_t*)VirtualAlloc(nullptr, FT_MAX * STUB,
                                           MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!pool) { printf("[FNTRACE] pool alloc failed\n"); return; }
    char buf[1024]; strncpy(buf, env, sizeof(buf) - 1); buf[sizeof(buf) - 1] = 0;
    int n = 0;
    for (char* tok = strtok(buf, ","); tok && n < FT_MAX; tok = strtok(nullptr, ",")) {
        uint32_t g = (uint32_t)strtoul(tok, nullptr, 16);
        PPCFunc** slot = &PPC_LOOKUP_FUNC(base, g);
        if (!*slot) { printf("[FNTRACE] %08X: no host fn in table\n", g); continue; }
        g_ft[n].guest = g; g_ft[n].orig = *slot; g_ft[n].count = 0;
        uint8_t* st = pool + (size_t)n * STUB;
        uint32_t id = (uint32_t)n;
        st[0] = 0x41; st[1] = 0xB8; memcpy(st + 2, &id, 4);            // mov r8d, id
        uint64_t fp = (uint64_t)&lswtcs_fntrace_hit;
        st[6] = 0x48; st[7] = 0xB8; memcpy(st + 8, &fp, 8);            // mov rax, imm64
        st[16] = 0xFF; st[17] = 0xE0;                                  // jmp rax
        *slot = (PPCFunc*)st;
        n++;
    }
    FlushInstructionCache(GetCurrentProcess(), pool, FT_MAX * STUB);
    printf("[FNTRACE] wrapped %d functions\n", n);
#endif
}

// ── RAM trace facility (replaces printf for timing-sensitive diagnostics) ───────
// printf+fflush in the GPU/load hot paths perturbs the timing-fragile async
// GAME.DAT load race (shifts where the game stalls). Instead, dbg_ram() appends to
// a preallocated RAM buffer at near-constant cost (no syscall/IO during the run)
// and the whole buffer is written ONCE to build/trace.log. A detached timer thread
// triggers the dump after LSWTCS_TRACE_SECS seconds (default 10) — this captures
// the pre-first-frame LOAD phase (where stalls happen) and survives a hard kill
// (taskkill /F skips atexit). Env-gated: set LSWTCS_TRACE=1 to enable.
static char*             g_dbg_buf     = nullptr;
static size_t            g_dbg_cap     = 0;
static size_t            g_dbg_len     = 0;
static bool              g_dbg_on      = false;
static std::mutex        g_dbg_mutex;
// Minimal-overhead hang tracker: emit callees set this on entry (one assignment, no
// dbg_ram → doesn't shift layout enough to tip the startup race). The trace-timer
// thread (separate from the hung compile thread) logs it each flush, so the LAST value
// during a hang = the callee that never returned. (LSWTCS_EMITTRACK gates the callee writes.)
extern "C" volatile int  g_emit_fn = 0;

// CYCLEGUARD (sub_8271ACE8 loc_8271ADC8 type-graph parent-walk): break a corrupted
// 2-node parent cycle (e.g. 0xA0037FDC ↔ 0xA0310718) that spins the compiler parser
// forever. Defined here (C++ linkage) to match the `extern int`/`extern uint32_t[]`
// decls in ppc_recomp.468.cpp. LSWTCS_CYCLEGUARD=0 disables. GIL ⇒ single-threaded.
int      _cycleguard_on = []{ const char* e = getenv("LSWTCS_CYCLEGUARD"); return (e && e[0]=='1') ? 1 : 0; }();
uint32_t _adc8_hist[1024];
int      _adc8_n = 0;

// Snapshot current buffer to build/trace.log (overwrite). Safe to call repeatedly;
// keeps logging active (used both for the periodic flush and the crash handler) so
// the file always holds the lead-up no matter how/when the process dies.
extern "C" void dbg_ram_dump() {
    if (!g_dbg_on) return;
    std::lock_guard<std::mutex> lk(g_dbg_mutex);
    FILE* f = fopen("trace.log", "wb");
    if (f) { fwrite(g_dbg_buf, 1, g_dbg_len, f); fclose(f); }
}

// USB link (switch/source/usb_link.cpp, `get trace.log`): read the RAM trace in pieces without holding the
// mutex across the transfer. Returns the bytes copied (0 past the end or with the trace off).
extern "C" size_t lsw_dbg_ram_len() { std::lock_guard<std::mutex> lk(g_dbg_mutex); return g_dbg_on ? g_dbg_len : 0; }
extern "C" size_t lsw_dbg_ram_read(size_t off, char* out, size_t cap) {
    std::lock_guard<std::mutex> lk(g_dbg_mutex);
    if (!g_dbg_on || off >= g_dbg_len) return 0;
    size_t n = g_dbg_len - off; if (n > cap) n = cap;
    memcpy(out, g_dbg_buf + off, n);
    return n;
}

// Lazy init on first dbg_ram call (NOT static-init time — spawning std::thread
// before main() is unreliable under MinGW). call_once is thread-safe.
static std::once_flag g_dbg_once;
static void dbg_ram_do_init() {
    if (!getenv("LSWTCS_TRACE")) return;
    g_dbg_cap = 256u * 1024 * 1024;                 // 256 MB
    g_dbg_buf = (char*)malloc(g_dbg_cap);
    if (!g_dbg_buf) return;
    g_dbg_on = true;
    // Periodic flush so a SILENT death (no AV → crash handler won't fire) still
    // leaves a recent trace.log. Interval via LSWTCS_TRACE_MS (default 1000ms).
    int ms = 1000;
    if (const char* s = getenv("LSWTCS_TRACE_MS")) { int v = atoi(s); if (v > 0) ms = v; }
    // Incremental: the buffer is append-only, so each flush appends only the bytes logged since the last
    // one, and writes them WITHOUT holding g_dbg_mutex. Rewriting the whole file under the mutex every
    // second (dbg_ram_dump) blocked every logging guest thread for the duration of the write while it
    // held the GIL: on the Switch's SD card that froze the game 80-115 ms every 1-2 s, growing with the
    // file (2026-10-08). dbg_ram_dump still rewrites everything (crash path).
    std::thread([ms]{
        size_t flushed = 0;
        FILE* f = nullptr;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            size_t len;
            { std::lock_guard<std::mutex> lk(g_dbg_mutex); len = g_dbg_len; }
            if (!f) f = fopen("trace.log", "wb");
            if (!f || len <= flushed) continue;
            fwrite(g_dbg_buf + flushed, 1, len - flushed, f);   // bytes below len never change
            fflush(f);
            flushed = len;
        }
    }).detach();

    // WATCH: tight host-poll watch on a type-graph node's link offsets (+0 firstChild, +4 next,
    // +32 prev/parent, +36 next-sibling). Logs each value change into the SAME ordered trace buffer,
    // so the function marker immediately preceding a [WATCH] line = the writer (or its callee).
    // Touches only this host file → guest alloc layout (and the node address) stays stable vs the
    // no-watch build. LSWTCS_WATCHADDR=0xA0037FDC arms it. GIL ⇒ guest writes are serialized.
    if (const char* ws = getenv("LSWTCS_WATCHADDR")) {
        uint32_t waddr = (uint32_t)strtoul(ws, nullptr, 0);
        std::thread([waddr]{
            const int offs[4] = {0, 4, 32, 36};
            uint32_t last[4] = {0xDEAD0000u,0xDEAD0001u,0xDEAD0002u,0xDEAD0003u};
            bool init = false;
            for(;;){
                if (g_base) {
                    for (int i=0;i<4;i++){
                        uint32_t v = __builtin_bswap32(*(volatile uint32_t*)(g_base + ppc_fold(waddr + offs[i])));
                        if (!init || v != last[i]) {
                            if (init) dbg_ram("[WATCH] 0x%08X+%d : 0x%08X -> 0x%08X (tgt node 0x%08X)\n",
                                waddr, offs[i], last[i], v, (v>=0x24 && v<0xF0000000u)?((v&~1u)-36):0);
                            last[i] = v;
                        }
                    }
                    init = true;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }).detach();
    }
}

extern "C" void dbg_ram(const char* fmt, ...) {
    std::call_once(g_dbg_once, dbg_ram_do_init);
    if (!g_dbg_on) return;
    std::lock_guard<std::mutex> lk(g_dbg_mutex);
    if (g_dbg_len + 1024 >= g_dbg_cap) return;
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(g_dbg_buf + g_dbg_len, 1000, fmt, ap);  // printf-compatible (fmt carries its own \n)
    va_end(ap);
    if (n > 0) g_dbg_len += (size_t)(n < 1000 ? n : 1000);
}

// Per-thread "did this guest thread run apiThreadStartup (per-thread init)?" flag,
// for diagnosing whether the compiler runs on an initialized thread vs the main thread.
static thread_local int g_thread_inited = 0;
extern "C" uint32_t dbg_tid()   { return (uint32_t)GetCurrentThreadId(); }
extern "C" int      dbg_tinit() { return g_thread_inited; }

// Milliseconds since module load (process start), for timing diagnostics.
static const unsigned long long g_proc_start_ms = (unsigned long long)GetTickCount64();
// Guest timebase for mftb (see ppc_recomp_shared.h): QPC scaled to 50 MHz (= KeQueryPerformanceFrequency,
// Xenia's guest tick rate), from process start.
// LSWTCS_MFTB_RAW=1 restores the raw x86 TSC.
extern "C" unsigned long long lswtcs_guest_timebase(void) {
    static int raw = -1; if (raw < 0) { const char* e = getenv("LSWTCS_MFTB_RAW"); raw = (e && e[0] == '1') ? 1 : 0; }
    if (raw) return __builtin_ia32_rdtsc();
    static LARGE_INTEGER f{}, t0{};
    if (!f.QuadPart) { QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0); }
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    unsigned long long d = (unsigned long long)(t.QuadPart - t0.QuadPart);
    return (unsigned long long)((__int128)d * 50000000 / f.QuadPart);
}
extern "C" unsigned long long _kstub_start_ms() {
    return (unsigned long long)GetTickCount64() - g_proc_start_ms;
}

// ── Deterministic virtual clock (LSWTCS_VCLOCK, default OFF) ─────────────────────
// All guest time sources (HalGetTickCount/KeQuerySystemTime/KPRCB tick) default to real
// wall-clock (GetTickCount64). That makes any time-based guest logic — load timeouts, the
// asset-worker-vs-deadline race — non-deterministic vs the instruction stream, which is the
// dominant non-determinism the fine GIL quantum exposes (proven: NOQUANTUM/coarse-QDIV are
// deterministic). VCLOCK ties guest time to GUEST PROGRESS instead: g_vclock_ms advances a
// fixed step each quantum boundary (every 1024 guest-fn entries), so it tracks instruction
// count, not real time → the same instruction stream yields the same clock every run, AND it
// still advances during spin-waits (the quantum fires there too) so timeouts still fire.
static std::atomic<uint64_t> g_vclock_ms{0};
// Default ON: this is the determinism fix (proven: VCLOCK runs are bit-identical after warmup
// AND render, vs wall-clock runs that stall non-deterministically). LSWTCS_VCLOCK=0 disables.
static int vclock_on() { static int v=-1; if(v<0){ const char* e=getenv("LSWTCS_VCLOCK"); v=(e&&e[0]=='0')?0:1; } return v; }
static inline uint64_t lswtcs_now_ms() {
    if (vclock_on()) return g_vclock_ms.load(std::memory_order_relaxed);
    return (uint64_t)GetTickCount64();
}
// Advance the virtual clock by 'ms' tenths-of-thousandths... (just ms). Called from the quantum.
static inline void vclock_advance_quantum() {
    if (!vclock_on()) return;
    // LSWTCS_VCLOCK_RATE = ms advanced per quantum boundary (default 1). ~1ms / 1024 fn-entries.
    static int rate = -1; if (rate < 0) { const char* e = getenv("LSWTCS_VCLOCK_RATE"); rate = (e ? atoi(e) : 1); if (rate < 1) rate = 1; }
    g_vclock_ms.fetch_add((uint64_t)rate, std::memory_order_relaxed);
}

// Guest timebase (mftb): scaled to 50 MHz (= KeQueryPerformanceFrequency; see that stub). The
// recompiler emitted mftb as __rdtsc(), i.e. host TSC ticks (~2 GHz+ here), so guest code that
// converts timebase deltas with the 360 frequency ran ~40x fast (the HUD studs' spin angle advanced
// ~a whole number of turns per frame and looked frozen). Real time, scaled to the 360 rate.
extern "C" uint64_t lsw_guest_timebase(void) {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    static LARGE_INTEGER t0 = [] { LARGE_INTEGER x; QueryPerformanceCounter(&x); return x; }();
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    uint64_t d = uint64_t(t.QuadPart - t0.QuadPart), q = uint64_t(f.QuadPart);
    return (d / q) * 50000000ull + ((d % q) * 50000000ull) / q;
}

// Called from sub_822AE698's spin loop so the KPRCB tick counter advances in
// real time, allowing sub_822AFB88 to detect the 5000-tick timeout even while
// no VdSwap call is pending.
extern "C" void ppc_advance_kprcb_tick(uint8_t* base, uint32_t pcr) {
    uint32_t kprcb = PPC_LOAD_U32(pcr + 256);
    if (kprcb) PPC_STORE_U32(kprcb + 88, (uint32_t)(lswtcs_now_ms() * 10000ULL));
}

// Called from sub_822AE698 (the GPU ring-buffer spin-wait) before any spin check.
//
// The GPU control object layout discovered from sub_822AE698:
//   obj + 10896 (0x2A90): guest pointer to the GET-register mirror location
//   obj + 10908 (0x2A9C): current PUT value (write offset, in ring-buffer block units)
//
// Xenia reference: CommandProcessor::UpdateWritePointer / CP_RB_RPTR mirror.
// On real hardware the CP advances GET as it consumes packets; here we advance
// it to PUT immediately since no CP thread runs — the D3D12 backend handles
// actual rendering via VdSwap.
//
// Switch note: this function is pure guest-memory r/w and needs no changes for
// other platforms; only the rendering backend (gpu_d3d12.cpp) is platform-specific.
static void pm4_walk_now(void* ctxp);
static int g_imlog_left_fwd();
// sub_822AE698 is D3D's BlockOnFence(dev=r3, fence=r4): returns once (put-fence) >= (put-get), where
// put = [dev+10908] (next segment fence) and get = *[dev+10896] (last fence the GPU completed).
// LSWTCS_GETMODE: 0 = old model, get = put (claims even the segment still being recorded is done, so
// D3D re-patches shader slots in place that the deferred walk has not read yet -> wrong vfetch strides
// in the shadow pass); 1 (default) = get = max(get, fence): only the awaited fence is completed.
static bool cp_active();
static void cp_kick_and_wait();
static bool cp_wait_until(bool (*pred)(void*), void* arg);   // poll pred off the rotation until true or a full walk round passed
// DIAG: CP timeline (trigger file "cptrace": records ~60 ms of events, dumped as [CPTRACE] lines). Event kinds:
// K kick seen (wptr), B/E walk begin/end (pos, wptr), F/f guest fence wait begin/end (fence, put), n fence free,
// P/p CP-split pass 2 begin/end (events queued / done, mode / left),
// I interrupt (mask), S/s swap-packet present wait begin/end, V VdSwap (guest), T turn switch (tid = old id, a = new id, b = wptr),
// k ring kick store (hook in the recompiled code; a = wptr), L CP loop idle wait overran (a = took us, b = timeout us),
// M CP loop re-took its mutex late after the idle sleep (a = us).
int lsw_cpev_tid();   // this thread's scheduler id (g_sched_id, declared further down)
struct CpEv { uint64_t t; uint32_t a, b; char k; uint8_t tid; };
static CpEv g_cpev[4096]; static std::atomic<uint32_t> g_cpev_n{0}; static std::atomic<bool> g_cpev_on{false};
static uint64_t g_cpev_t0 = 0;
uint64_t lsw_cpev_now();
static inline void cpev(char k, uint32_t a, uint32_t b, int tid) {
    if (!g_cpev_on.load(std::memory_order_relaxed)) return;
    const uint32_t i = g_cpev_n.fetch_add(1, std::memory_order_relaxed);
    if (i < 4096) { g_cpev[i] = CpEv{lsw_cpev_now(), a, b, k, uint8_t(tid)}; }
}
static std::atomic<int> g_cp_state{0};     // CP thread: 0 idle, 1 walking, 2 waiting to post a frame (render thread), 3 waiting for the turn
static uint32_t g_rb_rptr_writeback = 0;   // ring read-pointer write-back address (VdEnableRingBufferRPtrWriteBack)
static uint32_t g_rb_rptr_dwords = 0;      // host read pointer (dwords from g_rb_base)
uint64_t g_cp_hook_calls[3], g_cp_hook_free[3], g_cp_hook_forced[3];   // DIAG per wait hook: fence / ring wrap / phase
uint32_t g_cp_mirror = 0;
uint64_t g_cp_mirror_hits[16], g_cp_hook_diag[3], g_cp_fence_lag[8];   // DIAG: put - fence of the fences actually waited for
static thread_local uint64_t t_vdswap_ns = 0;   // this guest thread's last VdSwap (gp_now)
struct FenceCaller { uint32_t lr; uint64_t waits, forced, skipped; };
static FenceCaller g_fence_callers[16]; static int g_fence_caller_n = 0;
static FenceCaller* fence_caller(uint32_t lr) {
    for (int i = 0; i < g_fence_caller_n; ++i) if (g_fence_callers[i].lr == lr) return &g_fence_callers[i];
    if (g_fence_caller_n >= 16) return nullptr;
    g_fence_callers[g_fence_caller_n] = FenceCaller{lr, 0, 0, 0};
    return &g_fence_callers[g_fence_caller_n++];
}
extern "C" void ppc_ringbuf_advance_get(uint8_t* base, uint32_t gpu_obj_addr, void* ctxp) {
    static int mode = -1; if (mode < 0) { const char* e = getenv("LSWTCS_GETMODE"); mode = e ? atoi(e) : 1; }
    ++g_cp_hook_calls[0];
    if (cp_active() && mode == 1 && ctxp) {
        // CP thread: the fence words are really written by the walk (pm4_write_addr_ok), so a fence already passed
        // needs no wait at all; otherwise ask the CP thread to catch up with everything kicked so far and look again.
        // The old "GPU caught up" store below stays as the safety net (a fence the game never kicked).
        uint32_t get_mirror_addr = PPC_LOAD_U32(gpu_obj_addr + 10896);
        uint32_t put_val         = PPC_LOAD_U32(gpu_obj_addr + 10908);
        uint32_t fence           = static_cast<PPCContext*>(ctxp)->r4.u32;
        if (get_mirror_addr < 0x80000000u) return;
        g_cp_mirror = get_mirror_addr;
        // sub_822AE698 returns once (put - fence) >= (put - get): the fence itself completed counts (the old strict test
        // below stores get = fence in that case, the same outcome).
        auto done = [&] { std::atomic_thread_fence(std::memory_order_acquire); uint32_t get = PPC_LOAD_U32(get_mirror_addr);
                          return !fence || (uint32_t)(put_val - fence) >= (uint32_t)(put_val - get); };
        if (done()) { ++g_cp_hook_free[0]; cpev('n', fence, put_val, lsw_cpev_tid()); return; }
        { const uint32_t lag = put_val - fence; ++g_cp_fence_lag[lag < 7 ? lag : 7]; }
        // Per caller (lr): D3D's present throttle (BlockOnFence(put-2) right after the swap) waits for a fence whose
        // segment this very thread kicks only after the wait, so waiting for the CP is futile there: once a caller's
        // waits have nearly all ended unsatisfied, the hook stores the "caught up" value at once (what the synchronous
        // walk always did) instead of first waiting out the CP's current walk (2026-12-21 CPTRACE: 2.3-2.8 ms a frame).
        // The hook sits after sub_822AE698's prologue (ctx.lr is the __savegprlr return): the real caller is the saved
        // lr on the stack, [entry r1 - 8] = [r1 + 136]. (LSWTCS_AE698EXIT=1 makes the guest skip its own poll loop,
        // so this hook is the whole fence wait.)
        const uint32_t r1 = static_cast<PPCContext*>(ctxp)->r1.u32;
        const uint32_t lr = (r1 >= 0x70000000u && r1 < 0xC0000000u) ? PPC_LOAD_U32(r1 + 136) : uint32_t(static_cast<PPCContext*>(ctxp)->lr);
        FenceCaller* fc = fence_caller(lr);
        // The present throttle: BlockOnFence(put-2) within ~1.5 ms after this thread's VdSwap. Its segment is kicked by
        // this thread only after the wait (CPTRACE 2026-12-21: every one of these waits ended unsatisfied after the
        // CP's current walk, 2.3-3 ms), so the wait is skipped and the "caught up" value stored at once, as before.
        // LSWTCS_CPTHREAD_THROTTLE=1 keeps the wait.
        // 2026-12-21 (build35-40): skipping that wait broke the force-object particles and flashed black frames on
        // hardware: the guest took "caught up" as leave to rewrite its dynamic vertex buffers while the CP thread was
        // still recording the kicked segments that read them. The wait now always runs through a full walk round
        // first (everything kicked is recorded before the lie); LSWTCS_CPTHREAD_THROTTLE=0 restores the skip (A/B only).
        static const bool keep_throttle = [] { const char* e = getenv("LSWTCS_CPTHREAD_THROTTLE"); return !(e && e[0] == '0'); }();
        const bool after_swap = !keep_throttle && t_vdswap_ns && lsw_cpev_now() - t_vdswap_ns < 1500000ull;
        if (after_swap || (!keep_throttle && fc && fc->waits >= 8 && fc->forced * 10 >= fc->waits * 8)) {
            ++fc->skipped; ++g_cp_hook_forced[0]; cpev('x', fence, put_val, lsw_cpev_tid());
            if ((uint32_t)(fence - put_val) < 0x80000000u && fence != put_val) fence = put_val;
            PPC_STORE_U32(get_mirror_addr, fence);
            return;
        }
        cpev('F', fence, put_val, lsw_cpev_tid());
        const bool okw = cp_wait_until([](void* a) { return (*static_cast<decltype(done)*>(a))(); }, &done);
        cpev('f', fence, PPC_LOAD_U32(get_mirror_addr), lsw_cpev_tid());
        if (fc) { ++fc->waits; if (!okw) ++fc->forced; }
        if (okw) return;
        if (++g_cp_hook_forced[0] <= 6)
            dbg_ram("[CP] fence wait not satisfied by the walk: fence=0x%X put=0x%X get=0x%X mirror=0x%08X wptr=%u walk=%u\n", fence, put_val,
                    PPC_LOAD_U32(get_mirror_addr), get_mirror_addr, PPC_LOAD_U32(0x7FC80714u), g_rb_rptr_dwords);
        if ((uint32_t)(fence - put_val) < 0x80000000u && fence != put_val) fence = put_val;
        PPC_STORE_U32(get_mirror_addr, fence);
        return;
    }
    pm4_walk_now(ctxp);   // consume what was submitted before claiming the GPU caught up
    uint32_t get_mirror_addr = PPC_LOAD_U32(gpu_obj_addr + 10896);
    uint32_t put_val         = PPC_LOAD_U32(gpu_obj_addr + 10908);
    if (get_mirror_addr < 0x80000000u) return;
    uint32_t get = PPC_LOAD_U32(get_mirror_addr);
    uint32_t fence = ctxp ? static_cast<PPCContext*>(ctxp)->r4.u32 : put_val;
    if (g_imlog_left_fwd() > 0) { printf("[FENCEWAIT] fence=0x%X put=0x%X get=0x%X mode=%d\n", fence, put_val, get, mode); fflush(stdout); }
    if (mode == 0 || !fence) { PPC_STORE_U32(get_mirror_addr, put_val); return; }
    // fence may be ahead of put only if garbage; clamp to put. Advance get monotonically (wrap-safe).
    if ((uint32_t)(put_val - fence) > (uint32_t)(put_val - get)) return;   // already completed
    if ((uint32_t)(fence - put_val) < 0x80000000u && fence != put_val) fence = put_val;
    PPC_STORE_U32(get_mirror_addr, fence);
}

// Called at sub_822AD6A0 entry (hook in ppc_recomp.339.cpp). That function waits
// until the GPU control block's phase word [[dev+10896]+4] reaches r5's 2-bit
// phase. Only sub_822AE698 had a mirror-advancing hook, so whether this wait ever
// completed depended on scheduling/layout luck — the POST18 device-flush stall
// (2026-07-19): sub_82314CA0 → sub_82324240 → sub_8248C860 → sub_822CFDD0 →
// sub_822ADF40/ADD38/AD6A0 spun forever after a recomp-layout change. With no real
// CP thread the consistent model (same as ppc_ringbuf_advance_get) is "GPU already
// caught up": write the requested phase before the first poll. LSWTCS_GETPHASE=0 off.
// Called at sub_822AD778 entry (hook in ppc_recomp.339.cpp). Ring-wrap wait, same
// family as sub_822AD6A0: polls the ring GET pointer [[dev+10896]+60] until it is
// outside the window [r4, (r4+r5)&mask[dev+14884]) — i.e. until the GPU has consumed
// the range about to be overwritten. No CP thread ever advances that mirror except
// the sub_822AE698 hook, so the titles-loop render maintenance (sub_82314CA0 →
// sub_82324240 → … → sub_822AE4D8 → sub_822AD778) stalled deterministically after
// the table-relocation rebuild (2026-07-19), freezing draws at 3967 while the vsync
// pump kept presenting. Model "GPU already caught up": GET = window start, which
// takes the exit branch in both the normal (start<end: exit when start>=GET) and
// wrapped (start>=end: exit when GET>=start && GET>end) window cases.
// Shares the LSWTCS_GETPHASE gate (same structural class).
extern "C" void lswtcs_ad778_get(uint8_t* base, uint32_t dev, uint32_t start, void* ctxp) {
    static int on = -1;
    if (on < 0) { const char* e = getenv("LSWTCS_GETPHASE"); on = (!e || e[0] != '0') ? 1 : 0; }
    if (!on) return;
    ++g_cp_hook_calls[1];
    if (cp_active() && ctxp) {
        // sub_822AD778's own exit test on the ring GET word [mirror+60] (the CP thread writes the read pointer back
        // after each walk): window [start, end) with end = (start+len) & mask; free when GET is outside it.
        uint32_t mirror = PPC_LOAD_U32(dev + 10896);
        if (mirror < 0x80000000u) return;
        const uint32_t len = static_cast<PPCContext*>(ctxp)->r5.u32, mask = PPC_LOAD_U32(dev + 14884), end = (start + len) & mask;
        auto free_now = [&] { std::atomic_thread_fence(std::memory_order_acquire); const uint32_t get = PPC_LOAD_U32(mirror + 60);
                              return start < end ? (start >= get || get > end) : (get <= start && get > end); };
        if (++g_cp_hook_diag[1] <= 6)
            dbg_ram("[CP] ring-wrap wait: start=0x%X len=0x%X mask=0x%X end=0x%X GET[mirror+60]=0x%X writeback=0x%08X mirror+60=0x%08X walk=%u\n",
                    start, len, mask, end, PPC_LOAD_U32(mirror + 60), g_rb_rptr_writeback, mirror + 60, g_rb_rptr_dwords);
        if (free_now()) { ++g_cp_hook_free[1]; return; }
        if (cp_wait_until([](void* a) { return (*static_cast<decltype(free_now)*>(a))(); }, &free_now)) return;
        ++g_cp_hook_forced[1];
        PPC_STORE_U32(mirror + 60, start);
        return;
    }
    pm4_walk_now(ctxp);   // ring-space wait: consume the ring so the window really is free
    uint32_t mirror = PPC_LOAD_U32(dev + 10896);
    if (mirror >= 0x80000000u)   // GPU physical space (0xA0xxxxxx) — no upper bound
        PPC_STORE_U32(mirror + 60, start);
}

extern "C" void lswtcs_ad6a0_phase(uint8_t* base, uint32_t dev, uint32_t phase, void* ctxp) {
    static int on = -1;
    if (on < 0) { const char* e = getenv("LSWTCS_GETPHASE"); on = (!e || e[0] != '0') ? 1 : 0; }
    if (!on) return;
    ++g_cp_hook_calls[2];
    if (cp_active() && ctxp) {
        // sub_822AD6A0's own exit test on the phase word v = [mirror+4]: d = (phase - v) & 3; reached when d == 0, or
        // d == 1 and r4 <= (v & ~3).
        uint32_t mirror = PPC_LOAD_U32(dev + 10896);
        if (mirror < 0x80000000u) return;
        const uint32_t r4 = static_cast<PPCContext*>(ctxp)->r4.u32;
        auto reached = [&] { std::atomic_thread_fence(std::memory_order_acquire); const uint32_t v = PPC_LOAD_U32(mirror + 4), d = (phase - v) & 3u;
                             return d == 0 || (d == 1 && r4 <= (v & ~3u)); };
        if (++g_cp_hook_diag[2] <= 6)
            dbg_ram("[CP] phase wait: phase=0x%X r4=0x%X v[mirror+4]=0x%X walk=%u wptr=%u\n", phase, r4, PPC_LOAD_U32(mirror + 4), g_rb_rptr_dwords, PPC_LOAD_U32(0x7FC80714u));
        if (reached()) { ++g_cp_hook_free[2]; return; }
        if (cp_wait_until([](void* a) { return (*static_cast<decltype(reached)*>(a))(); }, &reached)) return;
        ++g_cp_hook_forced[2];
        PPC_STORE_U32(mirror + 4, phase);
        return;
    }
    pm4_walk_now(ctxp);   // GPU-phase wait: execute what was submitted before reporting the phase reached
    uint32_t mirror = PPC_LOAD_U32(dev + 10896);
    // The mirror block lives in GPU physical memory (0xA0xxxxxx, e.g. 0xA0214000)
    // — same validity rule as ppc_ringbuf_advance_get: any high-half guest address.
    if (mirror >= 0x80000000u)
        PPC_STORE_U32(mirror + 4, phase);
}

// ── Ring buffer state (set by VdInitializeRingBuffer / VdEnableRingBufferRPtrWriteBack)
static uint32_t g_rb_base  = 0;
static uint32_t g_rb_size  = 0;
static uint32_t g_rb_rptr_block_log2 = 6;  // default: 64-dword blocks

// ── Graphics interrupt callback (set by VdSetGraphicsInterruptCallback)
// Called per-frame: r3=source (0=VBlank, 1=CP swap done), r4=user_data
static uint32_t g_gfx_interrupt_callback = 0;
static uint32_t g_gfx_interrupt_data     = 0;

// ── Kernel object map (guest 32-bit handle → host HANDLE) ────────────────────
// Used by all Nt* sync primitives. Guest handles in 0xF001xxxx range.
// Switch note: replace HANDLE with platform event/mutex primitives.
static std::mutex                            g_kobj_mutex;
static std::unordered_map<uint32_t, HANDLE>  g_kobj_map;
static std::atomic<uint32_t>                 g_kobj_next{0xF0010000u};

static uint32_t kobj_new(HANDLE h) {
    uint32_t id = g_kobj_next.fetch_add(1u, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_kobj_mutex);
    g_kobj_map[id] = h;
    return id;
}
static HANDLE kobj_get(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_kobj_mutex);
    auto it = g_kobj_map.find(id);
    return (it != g_kobj_map.end()) ? it->second : nullptr;
}
static std::unordered_set<uint32_t> g_rah_ids;   // handles that own a read-ahead buffer (g_rah); under g_kobj_mutex
static void rah_drop(uint32_t fd);
static void kobj_close(uint32_t id) {
    HANDLE h = nullptr; bool has_rah = false;
    {
        std::lock_guard<std::mutex> lk(g_kobj_mutex);
        auto it = g_kobj_map.find(id);
        if (it != g_kobj_map.end()) { h = it->second; g_kobj_map.erase(it); has_rah = g_rah_ids.erase(id) != 0; }
    }
    // Before CloseHandle: waits for a read in progress on this file. Only files with a buffer take that lock, so
    // closing an event never waits for the SD card.
    if (has_rah) rah_drop(id);
    if (h) CloseHandle(h);
}

// ── Per-handle read-ahead cache ─────────────────────────────────────────────────
// The game reads archive files (GAME.DAT/game1.DAT) one byte per NtReadFile call
// (fgetc-style). Without buffering that's a SetFilePointer+ReadFile syscall pair
// per byte → hundreds of thousands of syscalls, unusably slow. This cache tracks a
// logical position per kobj handle and refills in 64 KB chunks, turning the 1-byte
// reads into memcpys. The OS file pointer is positioned explicitly on each refill,
// so the cached position (FileRAH::cur) is the single source of truth shared with
// host_xfile_seek; we never rely on the live OS pointer for sequential reads.
struct FileRAH {
    uint64_t             cur         = 0;   // logical current position (authoritative)
    uint64_t             cache_start = 0;   // absolute file offset of cached data
    uint32_t             cache_len   = 0;   // valid bytes in `data`
    std::vector<uint8_t> data;              // read-ahead buffer (kRahSize)
};
static std::mutex                            g_rah_mutex;
static std::unordered_map<uint32_t, FileRAH> g_rah;          // keyed by kobj fd
static const uint32_t                        kRahSize = 65536;

// The entry for an open handle (g_rah_mutex held), nullptr once the handle is closed. Until 2026-12-27 nothing removed
// entries: handle ids are never reused, so every file ever opened kept its 64 KB (the title music reopens its file
// about every 30 s: 12 MB an hour while idle on the title screen).
static FileRAH* rah_get(uint32_t fd) {
    auto it = g_rah.find(fd);
    if (it != g_rah.end()) return &it->second;
    {
        std::lock_guard<std::mutex> lk(g_kobj_mutex);
        if (!g_kobj_map.count(fd)) return nullptr;
        g_rah_ids.insert(fd);
    }
    return &g_rah[fd];
}
static void rah_drop(uint32_t fd) {
    std::lock_guard<std::mutex> lk(g_rah_mutex);
    g_rah.erase(fd);
}

// Read `len` bytes for kobj `fd` into host `dst`. Position is `off` if has_off,
// else the tracked current position. Advances current. Returns bytes read.
static uint32_t host_file_read(uint32_t fd, uint8_t* dst, uint32_t len,
                               uint64_t off, bool has_off) {
    std::lock_guard<std::mutex> lk(g_rah_mutex);
    FileRAH* const e = rah_get(fd);
    HANDLE h = e ? kobj_get(fd) : nullptr;
    if (!h || h == INVALID_HANDLE_VALUE) return 0;
    FileRAH& r = *e;
    if (r.data.empty()) r.data.resize(kRahSize);
    uint64_t rp = has_off ? off : r.cur;
    uint32_t total = 0;
    while (total < len) {
        if (!(rp >= r.cache_start && rp < r.cache_start + r.cache_len)) {
            const auto t0 = std::chrono::steady_clock::now();   // DIAG: [GSPIKE] io_ms / reads
            LARGE_INTEGER li; li.QuadPart = (LONGLONG)rp;
            if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) break;
            DWORD got = 0;
            const bool ok = ReadFile(h, r.data.data(), kRahSize, &got, nullptr) && got != 0;
            extern std::atomic<uint64_t> g_file_read_ns, g_file_reads;
            g_file_read_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
            ++g_file_reads;
            if (!ok) break;
            r.cache_start = rp; r.cache_len = got;
        }
        uint32_t avail = (uint32_t)(r.cache_start + r.cache_len - rp);
        uint32_t take  = (len - total < avail) ? (len - total) : avail;
        memcpy(dst + total, r.data.data() + (size_t)(rp - r.cache_start), take);
        total += take; rp += take;
    }
    r.cur = rp;
    extern std::atomic<uint64_t> g_file_bytes_read; g_file_bytes_read += total;  // asset-load activity probe
    return total;
}
std::atomic<uint64_t> g_file_bytes_read{0};
// Time spent in the card reads that refill the read-ahead buffer (seek + read) and their count: [GSPIKE] io_ms /
// reads separate waiting for the SD card from the game's own processing of what it read.
std::atomic<uint64_t> g_file_read_ns{0}, g_file_reads{0};

// Query the tracked current position for a kobj fd (for FilePositionInformation).
static bool host_file_tell(uint32_t fd, uint64_t* out_pos) {
    std::lock_guard<std::mutex> lk(g_rah_mutex);
    auto it = g_rah.find(fd);
    if (it == g_rah.end()) return false;
    if (out_pos) *out_pos = it->second.cur;
    return true;
}

// Host-backed file seek for kernel-handle fds (id >= 0xF0010000).
// The guest FATX seek path (sub_8250D0F8) only understands slot indices
// 0x8000-0x800F; files opened via NtCreateFile carry real kobj handles and
// must be seeked through the host. whence: 0=SET, 1=CUR, 2=END.
// Updates the shared tracked position (FileRAH::cur). Returns 1 on success
// (writing the resulting absolute position to *out_pos), 0 on failure. fd values
// that are not kobj handles are rejected (return -1) → caller uses FATX path.
extern "C" int host_xfile_seek(uint32_t fd, int64_t offset, uint32_t whence, uint64_t* out_pos) {
    if (fd < 0xF0010000u) return -1;                 // not a kobj handle
    std::lock_guard<std::mutex> lk(g_rah_mutex);
    FileRAH* const e = rah_get(fd);
    HANDLE h = e ? kobj_get(fd) : nullptr;
    if (!h || h == INVALID_HANDLE_VALUE) return 0;
    FileRAH& r = *e;
    uint64_t newpos;
    if (whence == 0) {                               // SET
        newpos = (uint64_t)offset;
    } else if (whence == 1) {                        // CUR (relative to tracked pos)
        newpos = r.cur + (uint64_t)offset;
    } else {                                         // END
        LARGE_INTEGER sz; if (!GetFileSizeEx(h, &sz)) return 0;
        newpos = (uint64_t)sz.QuadPart + (uint64_t)offset;
    }
    r.cur = newpos;
    if (out_pos) *out_pos = newpos;
    return 1;
}

// ── Guest thread management ───────────────────────────────────────────────────
// Each ExCreateThread spawns a real host thread with its own PPCContext.
// Switch note: replace std::thread + Windows resume_ev with nn::os::Thread.
struct GuestThread {
    uint32_t    entry;
    uint32_t    arg;
    uint32_t    api_startup;  // XapiThreadStartup: per-thread CRT/TLS init wrapper (ExCreateThread r6)
    uint32_t    toc;
    uint32_t    stack_ptr;
    uint32_t    pcr_addr;
    HANDLE      resume_ev;   // auto-reset; signaled → thread begins executing
    std::thread host_thread;
    int         sched_id = -1;   // cooperative-scheduler id (assigned at ExCreateThread)
};
static std::mutex                                  g_thread_mutex;
static std::unordered_map<uint32_t, GuestThread*>  g_thread_map;
static uint8_t                                     g_next_cpu_id = 1;

// Cooperative scheduler hooks (defined below, near critical sections):
static thread_local int g_sched_id = -1;   // this thread's scheduler id (main=0)
static void sched_register(int id);        // register + wait for first turn
static void sched_leave(int id);           // thread exiting: drop from rotation

static void guest_thread_body(GuestThread* gt) {
    WaitForSingleObject(gt->resume_ev, INFINITE);
    PPCFunc* fn = PPC_LOOKUP_FUNC(g_base, gt->entry);
    if (!fn) {
        dbg_ram("[Thread 0x%08X] entry not in func table — exiting\n", gt->entry);

        return;
    }
    dbg_ram("[Thread 0x%08X] arg=0x%08X starting\n", gt->entry, gt->arg);

    g_sched_id = gt->sched_id;     // deterministic id assigned at ExCreateThread
    sched_register(g_sched_id);    // join the cooperative scheduler, wait for our turn
    lswtcs_set_vtable_watch();  // arm vtable watchpoint on this guest thread
    PPCContext tctx{};
    tctx.r1.u32       = gt->stack_ptr;
#ifndef PPC_CONFIG_NON_ARGUMENT_AS_LOCAL  // r2 is a per-function local in locals mode (TOC unused)
    tctx.r2.u32       = gt->toc;
#endif
    tctx.r13.u32      = gt->pcr_addr;
    // Seed fpscr.csr so enableFlushModeUnconditional() preserves exception masks.
    // With csr=0 (default), enableFlushModeUnconditional sets MXCSR=FlushMask only,
    // clearing the 0x1F80 exception-mask bits and causing SIGFPE on any FP exception.
    tctx.fpscr.csr    = 0x1F80u;  // all FP exceptions masked, round-to-nearest
    // If the game supplied an apiThreadStartup wrapper (XapiThreadStartup), run THAT —
    // it performs the per-thread CRT/TLS initialization the thread expects, then calls
    // entry(arg). Skipping it (calling entry directly) leaves per-thread TLS unset, which
    // is why our TLS had to be global. XapiThreadStartup(startRoutine, startContext):
    // call it with r3=entry, r4=arg.
    PPCFunc* startup = gt->api_startup ? PPC_LOOKUP_FUNC(g_base, gt->api_startup) : nullptr;
    if (startup) {
        g_thread_inited = 1;   // this thread runs its per-thread init
        dbg_ram("[Thread 0x%08X] via apiStartup 0x%08X tid=%u\n", gt->entry, gt->api_startup, (uint32_t)GetCurrentThreadId());
        tctx.r3.u32 = gt->entry;
        tctx.r4.u32 = gt->arg;
        startup(tctx, g_base);
    } else {
        tctx.r3.u32 = gt->arg;
        fn(tctx, g_base);
    }
    sched_leave(g_sched_id);   // drop out of the scheduler rotation so it doesn't wait on us
    dbg_ram("[Thread 0x%08X] returned\n", gt->entry);

}

// ── Cooperative scheduler (LSWTCS_GIL=1) ────────────────────────────────────────
// Deterministic round-robin over guest threads: exactly ONE runs at a time and, at every
// yield point, the turn is handed to the NEXT runnable thread in a FIXED order (main = id 0,
// workers numbered by ExCreateThread order). This replaces the recursive_mutex GIL whose
// OS-decided handoff left frame counts non-deterministic. Host-blocking waits mark the thread
// not-runnable so the scheduler skips it (and a blocked thread can't be handed the turn);
// cooperative waits (KeWaitForSingleObject) poll under the scheduler. The PPC_FUNC_PROLOGUE
// quantum passes the turn so pure guest spin-waits yield too. All boundaries are count-based,
// so the interleaving is reproducible run-to-run.
static int gil_on() { static int v = -1; if (v < 0) { const char* e = getenv("LSWTCS_GIL"); v = (e && e[0] != '0') ? 1 : 0; } return v; }
static constexpr int            LSW_SCHED_MAX = 64;
static std::mutex               g_sched_mtx;
static std::condition_variable  g_sched_cv;
static int   g_sched_turn  = -1;          // id whose turn it is, or -1 = idle (claimable)
static int   g_sched_count = 0;           // highest registered id + 1
extern "C" int lsw_sched_count() { return g_sched_count; }
static bool  g_sched_runnable[LSW_SCHED_MAX] = {};
static bool  g_sched_alive[LSW_SCHED_MAX]    = {};
static std::atomic<int> g_sched_next_id{1};   // 0 reserved for the main thread
// LSWTCS_SCHEDWAKE1=1 (opt-in): wake only the thread whose turn it is instead of notify_all on one condition variable.
// Same schedule. Eden hub 2026-10-11: no measurable change (p50 18.2 vs 18.3 ms; most guest threads block in host
// waits off the rotation, not on this variable), so the broadcast stays the default.
static std::condition_variable  g_sched_cv_id[LSW_SCHED_MAX];
static bool sched_wake1() {
    static const bool on = [] { const char* e = getenv("LSWTCS_SCHEDWAKE1"); return e && e[0] == '1'; }();
    return on;
}
static void sched_wait_turn(std::unique_lock<std::mutex>& lk, int id) {   // caller holds g_sched_mtx via lk
    if (sched_wake1()) g_sched_cv_id[id].wait(lk, [id] { return g_sched_turn == id; });
    else g_sched_cv.wait(lk, [id] { return g_sched_turn == id; });
}
static void sched_notify_all() { if (!sched_wake1()) g_sched_cv.notify_all(); }   // wake1: sched_turn_set notified
// ── SCHEDPROF (LSWTCS_SCHEDPROF=1, diagnostic): wall time each scheduler id holds the turn, and
// time with NO runnable thread (turn == -1, everyone blocked on host waits). Dumped every 5 s.
static uint32_t g_sp_entry[LSW_SCHED_MAX];           // guest entry of each id (0 = main)
static uint64_t g_sp_acc[LSW_SCHED_MAX + 1];         // [LSW_SCHED_MAX] = idle
static uint64_t g_sp_cnt[LSW_SCHED_MAX + 1];
static uint64_t g_sp_run[LSW_SCHED_MAX + 1];         // same, never reset (per-frame deltas: [GSPIKE])
static uint64_t g_sp_last = 0, g_sp_lastdump = 0, g_sp_switches = 0;
static int      g_sp_cur = -1;
static int schedprof_on() { static int v = -1; if (v < 0) { const char* e = getenv("LSWTCS_SCHEDPROF"); v = (e && e[0] == '1') ? 1 : 0; } return v; }
// CPU time of each id's host thread (cpu=), next to its turn time: a thread that holds the turn while blocked in a host
// wait shows turn > cpu, and its core sits idle meanwhile (Switch 2026-10-11 s8: core 0 only 66-70 % busy at
// IDLE ~1 %). Platform hooks: Switch platform_switch.cpp (thread handle + InfoType_ThreadTickCount); elsewhere none.
extern "C" __attribute__((weak)) uint64_t lsw_thread_token() { return 0; }
extern "C" __attribute__((weak)) uint64_t lsw_thread_cpu_ns(uint64_t) { return 0; }
static uint64_t g_sp_token[LSW_SCHED_MAX], g_sp_cpu_last[LSW_SCHED_MAX];
extern "C" uint64_t lsw_sched_token(int id) { return (id >= 0 && id < LSW_SCHED_MAX) ? g_sp_token[id] : 0; }
extern "C" int lsw_sched_count();
static void sched_turn_set(int n) {   // caller holds g_sched_mtx
    if (schedprof_on() && n != g_sched_turn) {
        static LARGE_INTEGER f{}; if (!f.QuadPart) QueryPerformanceFrequency(&f);
        LARGE_INTEGER t; QueryPerformanceCounter(&t);
        uint64_t now = uint64_t(t.QuadPart);
        if (g_sp_last) { int k = g_sched_turn < 0 ? LSW_SCHED_MAX : g_sched_turn; g_sp_acc[k] += now - g_sp_last; g_sp_cnt[k]++; g_sp_run[k] += now - g_sp_last; }
        g_sp_last = now; ++g_sp_switches;
        if (!g_sp_lastdump) g_sp_lastdump = now;
        if (now - g_sp_lastdump > uint64_t(f.QuadPart) * 5) {
            double tot = double(now - g_sp_lastdump);
            char b[1600]; int k = snprintf(b, sizeof b, "[SCHEDPROF] t=%llums switches=%llu vclock=%llums |", (unsigned long long)_kstub_start_ms(),
                                         (unsigned long long)g_sp_switches, (unsigned long long)g_vclock_ms.load());
            for (int i = 0; i <= LSW_SCHED_MAX && k < 1500; ++i) {
                if (!g_sp_acc[i]) continue;
                double pct = 100.0 * double(g_sp_acc[i]) / tot;
                double avg_us = g_sp_cnt[i] ? 1e6 * double(g_sp_acc[i]) / double(f.QuadPart) / double(g_sp_cnt[i]) : 0;
                if (i == LSW_SCHED_MAX) k += snprintf(b + k, sizeof b - k, " IDLE=%.1f%%", pct);
                else if (pct >= 0.5) {
                    k += snprintf(b + k, sizeof b - k, " %d(%08X)=%.1f%%/%.0fus", i, g_sp_entry[i], pct, avg_us);
                    if (g_sp_token[i]) {
                        const uint64_t c = lsw_thread_cpu_ns(g_sp_token[i]);   // 0 = not available (Eden: other threads)
                        if (c && g_sp_cpu_last[i] && c >= g_sp_cpu_last[i])
                            k += snprintf(b + k, sizeof b - k, " cpu=%.1f%%", 100.0 * double(c - g_sp_cpu_last[i]) / 1e9 * double(f.QuadPart) / tot);
                        if (c) g_sp_cpu_last[i] = c;
                    }
                }
                g_sp_acc[i] = 0; g_sp_cnt[i] = 0;
            }
            dbg_ram("%s\n", b);
            g_sp_lastdump = now; g_sp_switches = 0;
        }
    }
    if (g_cpev_on.load(std::memory_order_relaxed) && n != g_sched_turn && g_base)   // CPTRACE 'T': turn -> id n (255 = idle), b = CP_RB_WPTR
        cpev('T', n < 0 ? 255u : uint32_t(n), PPC_LOAD_U32(0x7FC80714u), g_sched_turn < 0 ? 255 : g_sched_turn);
    g_sched_turn = n;
    if (sched_wake1() && n >= 0 && n < LSW_SCHED_MAX) g_sched_cv_id[n].notify_one();
}

// ── KPRCB tick registry (LAYOUT-LOTTERY 2nd-stall fix, 2026-06-16) ──────────────────────────────
// sub_822AFB88 is a guest 0.5ms timed-wait (polls [KPRCB+88] for a 5000-tick=0.5ms timeout) reached
// via the sub_822AEEB0 render path. That tick was advanced ONLY from the VdSwap/VBlank dispatch and
// the sub_822AE698 GPU-spin hook. Once the VdSwap-mutex deadlock was fixed the render path advanced
// and then RE-STALLED here: cdb shows BOTH thread0 (main) and the GPU worker spinning in
// sub_822AFB88→sub_82533320, BEFORE reaching VdSwap/sub_822AE698 → [KPRCB+88] frozen → the 0.5ms
// timeout never fires → livelock (VdSwap stops climbing). This was the 2nd "layout-lottery" stall.
// FIX: advance EVERY registered KPRCB's tick from the GIL quantum, so any spin-wait sees time pass
// regardless of code path. Driven by VCLOCK now_ms ⇒ deterministic + run-to-run stable. Host-only.
static uint32_t g_kprcb_list[LSW_SCHED_MAX];
static std::atomic<int> g_kprcb_count{0};
extern "C" void lswtcs_register_kprcb(uint32_t kprcb) {
    if (!kprcb) return;
    int n = g_kprcb_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++) if (g_kprcb_list[i] == kprcb) return;     // already present
    if (n < LSW_SCHED_MAX) { g_kprcb_list[n] = kprcb; g_kprcb_count.store(n + 1, std::memory_order_release); }
}
static int ktick_on() { static int s=-1; if(s<0){ const char* e=getenv("LSWTCS_KTICK"); s=(e&&e[0]=='0')?0:1; } return s; }
static inline void lswtcs_advance_all_kprcb_ticks() {
    if (!ktick_on()) return;
    uint8_t* base = g_base; if (!base) return;
    uint32_t ticks = (uint32_t)(lswtcs_now_ms() * 10000ULL);
    int n = g_kprcb_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++) PPC_STORE_U32(g_kprcb_list[i] + 88, ticks);
}

// LSWTCS_AUDIOPRIO (see lswtcs_gil_quantum): the audio chain (the XAudio client workers that run the render-driver
// callback, and the game's XAudio render thread, guest entry 0x827DB318) gets the turn first whenever one of them is
// runnable, so a coarser quantum (LSWTCS_QDIV) does not delay audio. Bit per scheduler id, set at thread creation.
static std::atomic<uint64_t> g_sched_prio_mask{0};
static void sched_mark_prio(int id) { if (id >= 0 && id < LSW_SCHED_MAX) g_sched_prio_mask.fetch_or(1ull << id); }
// 1 = chosen first at every handoff AND a waiting audio thread cuts the LSWTCS_QDIV divisor short; 2 = chosen first only.
static int audioprio_mode() {
    static const int m = [] { const char* e = getenv("LSWTCS_AUDIOPRIO"); return e ? atoi(e) : 0; }();
    return m;
}
static bool audioprio_on() { return audioprio_mode() != 0; }
// A priority thread (other than `self`) that is runnable, i.e. waiting for the turn; -1 if none. Racy read is fine.
static int sched_prio_waiting(int self) {
    if (!audioprio_on()) return -1;
    for (uint64_t m = g_sched_prio_mask.load(std::memory_order_relaxed); m; m &= m - 1) {
        const int p = __builtin_ctzll(m);
        if (p != self && g_sched_alive[p] && g_sched_runnable[p]) return p;
    }
    return -1;
}
// A thread coming back from a short host-only burst (lswtcs_gil_blocking_urgent) that must not wait out a full round:
// it gets the next handoff. -1 = none.
static int g_sched_urgent = -1;   // guarded by g_sched_mtx
static uint64_t g_urg_q = 0, g_urg_qspin = 0, g_urg_qcomp = 0;   // DIAG: quantum calls while a rejoin is pending (racy)
// next runnable id strictly after 'from' (round-robin); -1 if none runnable anywhere.
static int sched_next_locked(int from) {
    if (g_sched_count <= 0) return -1;
    if (const int u = g_sched_urgent; u >= 0 && u != from && g_sched_alive[u] && g_sched_runnable[u]) { g_sched_urgent = -1; return u; }
    if (const int p = sched_prio_waiting(from); p >= 0) return p;
    for (int i = 1; i <= g_sched_count; i++) {
        int c = (from + i) % g_sched_count;
        if (g_sched_alive[c] && g_sched_runnable[c]) return c;
    }
    return (from >= 0 && g_sched_alive[from] && g_sched_runnable[from]) ? from : -1;
}
// ── SAMPLEPROF (LSWTCS_SAMPLEPROF=1, diagnostic): every ~1 ms a host thread suspends whichever guest
// thread holds the scheduler turn, reads its RIP and resumes it (nothing is allocated while it is
// suspended: it may hold the heap lock). Every 20 s writes sampleprof.txt: "<sched id> <rip hex> <count>"
// sorted by count; build/sampleprof.py maps RIPs to functions with nm.
// LSWTCS_SAMPLEPROF=2: sample only while the game is loading (game-file bytes read in the last 250 ms), to see where
// scene/level load time goes (Switch 2026-10-09: ~80% of a 3.8 s level load is guest code on the main thread).
static HANDLE g_sp_thread[LSW_SCHED_MAX] = {};
extern std::atomic<uint64_t> g_file_bytes_read;
extern "C" __attribute__((weak)) void lsw_profiler_thread_setup() {}   // Switch: core / priority of the sampler thread
extern "C" __attribute__((weak)) uint64_t lsw_sample_lr() { return 0; }   // Switch shim: lr of the last GetThreadContext
extern "C" __attribute__((weak)) void lsw_profiler_sleep() { Sleep(1); }    // Switch: jittered 0.7-1.2 ms
int g_sampleprof_extra = -1;   // a host thread with a scheduler slot that works off the rotation (the CP thread): sampled every tick too
int g_sampleprof_extra2 = -1;  // the render thread (slot LSW_SCHED_MAX - 1, lsw_sampleprof_render_thread): nxprof --id 63
extern "C" void lsw_sampleprof_render_thread() {
    const int id = LSW_SCHED_MAX - 1;
    if (!g_sp_thread[id]) g_sp_thread[id] = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId());
    g_sampleprof_extra2 = id;
}
static void sampleprof_loop(int mode) {
    lsw_profiler_thread_setup();
    // LSWTCS_SAMPLEPROF_HOLD=1: no sampling (it slows the game, a replayed route then goes wrong) until the USB link's
    // `set LSWTCS_SAMPLEPROF_HOLD=0`.
    for (const char* e; (e = getenv("LSWTCS_SAMPLEPROF_HOLD")) && e[0] == '1';) Sleep(500);
    std::unordered_map<uint64_t, uint32_t> hist, hist_lr; uint64_t samples = 0, idle = 0, nohandle = 0, t_dump = GetTickCount64();
    uint64_t nohandle_id[LSW_SCHED_MAX] = {};
    uint64_t io_last = 0, t_io = 0;
    // "<sched id> <address> <count>" sorted by count. Exe addresses rebased to the preferred image base (ASLR) so nm
    // addresses match (Switch: offset from _start + 0x140000000, tools/nxprof.py); others as module+offset.
    auto dump = [&](std::unordered_map<uint64_t, uint32_t>& h, const char* name) {
        std::vector<std::pair<uint32_t, uint64_t>> v; v.reserve(h.size());
        for (auto& kv : h) v.push_back({kv.second, kv.first});
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
        FILE* fp = fopen(name, "w");
        if (!fp) return;
        fprintf(fp, "# samples=%llu idle=%llu nohandle=%llu distinct=%zu |", (unsigned long long)samples, (unsigned long long)idle,
                (unsigned long long)nohandle, v.size());
        for (int i = 0; i < LSW_SCHED_MAX; ++i) if (nohandle_id[i]) fprintf(fp, " nohandle[%d]=%llu", i, (unsigned long long)nohandle_id[i]);
        fprintf(fp, "\n");
        const uint64_t exe = uint64_t(reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr)));
        for (auto& e : v) {
            uint64_t rip = e.second & 0xFFFFFFFFFFFFull;
            HMODULE m = nullptr; char name[MAX_PATH] = "?";
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(rip), &m);
            if (uint64_t(reinterpret_cast<uintptr_t>(m)) == exe)
                fprintf(fp, "%u %llx %u\n", unsigned(e.second >> 48), (unsigned long long)(rip - exe + 0x140000000ull), e.first);
            else {
                if (m) { GetModuleFileNameA(m, name, sizeof name); const char* s = strrchr(name, '\\'); if (s) memmove(name, s + 1, strlen(s)); }
                fprintf(fp, "%u %s+%llx %u\n", unsigned(e.second >> 48), name, (unsigned long long)(rip - uint64_t(reinterpret_cast<uintptr_t>(m))), e.first);
            }
        }
        fclose(fp);
    };
    for (;;) {
        lsw_profiler_sleep();
        if (mode == 2) {
            const uint64_t io = g_file_bytes_read.load(), now = GetTickCount64();
            if (io != io_last) { io_last = io; t_io = now; }
            if (now - t_io > 250) continue;   // not loading
        }
        if (((samples + idle + nohandle) & 1023) == 0 && GetFileAttributesA("sampleprof_reset") != INVALID_FILE_ATTRIBUTES) {
            DeleteFileA("sampleprof_reset"); hist.clear(); hist_lr.clear(); samples = idle = nohandle = 0;
            memset(nohandle_id, 0, sizeof nohandle_id); t_dump = GetTickCount64();   // e.g. once the hub is up
        }
        auto sample = [&](int sid) {
            HANDLE h = sid < LSW_SCHED_MAX ? g_sp_thread[sid] : nullptr;
            if (!h) { ++nohandle; if (sid < LSW_SCHED_MAX) ++nohandle_id[sid]; return; }
            if (SuspendThread(h) == (DWORD)-1) return;
            CONTEXT c; c.ContextFlags = CONTEXT_CONTROL;
            BOOL ok = GetThreadContext(h, &c);
            ResumeThread(h);
            if (!ok) return;
            ++hist[(c.Rip & 0xFFFFFFFFFFFFull) | (uint64_t(sid) << 48)]; ++samples;
            if (const uint64_t lr = lsw_sample_lr()) ++hist_lr[(lr & 0xFFFFFFFFFFFFull) | (uint64_t(sid) << 48)];
        };
        const int extra = g_sampleprof_extra, extra2 = g_sampleprof_extra2;
        if (extra >= 0) sample(extra);   // the CP thread: where its walk/record time goes (its samples carry its own id)
        if (extra2 >= 0) sample(extra2); // the render thread
        int id = g_sched_turn;   // racy read: a sample may land just after a handoff
        if (id < 0) { ++idle; continue; }
        if (id == extra || id == extra2) continue;       // already taken this tick (it holds the turn for a guest callback)
        sample(id);
        static const uint64_t dump_ms = [] { const char* e = getenv("LSWTCS_SAMPLEPROF_DUMPMS"); return e ? strtoull(e, nullptr, 10) : 20000ull; }();
        if (GetTickCount64() - t_dump > dump_ms) {
            t_dump = GetTickCount64();
            // LSWTCS_SAMPLEPROF_LOG=1: each window's samples as [SPROF] lines in the log instead (64-byte buckets, "L" = callers),
            // so a run over the USB link needs no file pull: switch/tools/sproflog.py turns them into function shares.
            static const bool to_log = [] { const char* e = getenv("LSWTCS_SAMPLEPROF_LOG"); return e && e[0] == '1'; }();
            if (to_log) {
                const uint64_t exe = uint64_t(reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr)));
                for (int lr = 0; lr < 2; ++lr) {
                    std::unordered_map<uint64_t, uint32_t> b;
                    for (auto& kv : lr ? hist_lr : hist) b[((kv.first & 0xFFFFFFFFFFFFull) - exe) >> (lr ? 2 : 6) | (kv.first >> 48 << 48)] += kv.second;
                    std::vector<std::pair<uint32_t, uint64_t>> v; for (auto& kv : b) v.push_back({kv.second, kv.first});
                    std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.first > y.first; });
                    printf("[SPROF] %s window %llu samples %llu idle, %zu buckets\n", lr ? "L" : "P", (unsigned long long)samples, (unsigned long long)idle, v.size());
                    std::string line;
                    for (size_t i = 0; i < v.size() && i < (lr ? 400u : 1600u); ++i) {
                        char t[48]; snprintf(t, sizeof t, " %u:%llx:%u", unsigned(v[i].second >> 48), (unsigned long long)((v[i].second & 0xFFFFFFFFFFFFull) << (lr ? 2 : 6)), v[i].first);
                        line += t;
                        if (i % 16 == 15) { printf("[SPROF] %s%s\n", lr ? "L" : "P", line.c_str()); line.clear(); }
                    }
                    if (!line.empty()) printf("[SPROF] %s%s\n", lr ? "L" : "P", line.c_str());
                }
                printf("[SPROF] end\n");
                hist.clear(); hist_lr.clear(); samples = idle = nohandle = 0;
                continue;
            }
            dump(hist, "sampleprof.txt");
            if (!hist_lr.empty()) dump(hist_lr, "sampleprof_lr.txt");   // callers (lr): what calls the IPC / the waits
        }
    }
}
static void sched_register(int id) {
    if (!gil_on() || id < 0) return;
    { static int sp = -1; if (sp < 0) { const char* e = getenv("LSWTCS_SAMPLEPROF"); sp = (e && (e[0] == '1' || e[0] == '2')) ? e[0] - '0' : 0;
                                         if (sp) std::thread(sampleprof_loop, sp).detach(); }
      if (sp && id < LSW_SCHED_MAX && !g_sp_thread[id])
          g_sp_thread[id] = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId()); }
    std::unique_lock<std::mutex> lk(g_sched_mtx);
    if (id < LSW_SCHED_MAX) g_sp_token[id] = lsw_thread_token();   // SCHEDPROF cpu= and the Switch watchdog's thread dump
    if (id >= g_sched_count) g_sched_count = id + 1;
    g_sched_alive[id] = true; g_sched_runnable[id] = true;
    if (g_sched_turn == -1) sched_turn_set(id);         // idle → claim immediately
    sched_wait_turn(lk, id);
}
// ⭐ DETERMINISM: add a worker's scheduler slot at the GUEST's create/resume point (called by the
// CREATOR thread, which KEEPS its turn). This makes rotation MEMBERSHIP equal to the guest's create/
// resume ORDER — independent of when the worker's host std::thread actually starts. Without this, a
// worker joined the rotation only when its host thread reached sched_register (host-spawn-timing-
// dependent) → the interleaving (and thus the whole run) was build-fragile. The worker's own
// sched_register then just waits for its turn (alive flag already set, idempotent). If the round-robin
// hands the turn to a slot whose host thread hasn't reached the turn-wait yet, the system cooperatively
// waits for it (deterministic outcome, only a brief real-time delay). (Switch: a create-barrier; real
// cores still join in guest create order.) See [[switch-multithreading-constraint]].
static void sched_add_slot(int id) {
    if (!gil_on() || id < 0 || id >= LSW_SCHED_MAX) return;
    std::unique_lock<std::mutex> lk(g_sched_mtx);
    if (id >= g_sched_count) g_sched_count = id + 1;
    g_sched_alive[id] = true; g_sched_runnable[id] = true;
    if (g_sched_turn == -1) sched_turn_set(id);
    sched_notify_all();
}
static void sched_leave(int id) {
    if (!gil_on() || id < 0) return;
    std::unique_lock<std::mutex> lk(g_sched_mtx);
    g_sched_alive[id] = false; g_sched_runnable[id] = false;
    if (g_sched_turn == id) { int n = sched_next_locked(id); sched_turn_set(n); sched_notify_all(); }
}
// Pass the turn to the next runnable thread, then wait until it's ours again (stay runnable).
static void sched_yield_turn() {
    int id = g_sched_id; if (!gil_on() || id < 0) return;
    std::unique_lock<std::mutex> lk(g_sched_mtx);
    int n = sched_next_locked(id);
    if (n == id || n < 0) return;                        // only us runnable → nothing to do
    sched_turn_set(n); sched_notify_all();
    sched_wait_turn(lk, id);
}
// RAII for a host-blocking call: mark this thread off the rotation (so the scheduler hands the
// turn elsewhere while we block on a host primitive), then rejoin + reclaim the turn after.
struct GilYield {
    int id; bool active = false;
    GilYield() : id(g_sched_id) {
        if (!gil_on() || id < 0) return; active = true;
        std::unique_lock<std::mutex> lk(g_sched_mtx);
        g_sched_runnable[id] = false;
        if (g_sched_turn == id) { int n = sched_next_locked(id); sched_turn_set(n); sched_notify_all(); }
    }
    ~GilYield() {
        if (!active) return;
        std::unique_lock<std::mutex> lk(g_sched_mtx);
        g_sched_runnable[id] = true;
        if (g_sched_turn == -1) sched_turn_set(id);
        sched_wait_turn(lk, id);
    }
};
// LSWTCS_IOWAKE (default on): the game's file loader polls its read-ahead flag [0x83284760] with Sleep(1) per block
// (sub_825048C8 / sub_824F6F10); the I/O thread (sub_824FD9A8) sets it. Each block cost at least one host sleep
// (~1.9 ms on Windows) although the read was long done: the PC hub load slept 95 % of the time. The poll sites now
// call lsw_io_wait (off the rotation, woken by lsw_io_flag_set right after the flag store, 2 ms at most);
// tools/fix_io_wake.py, marker LSW_IOWAKE. =0: the guest's Sleep(1) as before.
static std::mutex g_io_mtx;
static std::condition_variable g_io_cv;
static bool iowake_on() {
    static const bool on = [] { const char* e = getenv("LSWTCS_IOWAKE"); return !(e && e[0] == '0'); }();
    return on;
}
extern "C" bool lsw_io_wait(uint8_t* base) {
    if (!iowake_on()) return false;
    GilYield y;   // declared first: the lock below is released before the turn is reclaimed
    auto ready = [base] { return PPC_LOAD_U32(0x83284760u) != 0; };
    // Up to 2 ms on the steady clock. A condition-variable wait that returns at once without a notify (seen on the
    // console 2026-10-11: loader/I/O turns of 9/3 us, 73,890 switches in 5 s during a level load) must not hand the
    // turn back immediately: sleep 100 us instead and look again.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
    std::unique_lock<std::mutex> lk(g_io_mtx);
    while (!ready()) {
        const auto t0 = std::chrono::steady_clock::now();
        if (t0 >= deadline) break;
        g_io_cv.wait_for(lk, deadline - t0);
        if (!ready() && std::chrono::steady_clock::now() - t0 < std::chrono::microseconds(50)) {
            lk.unlock();
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            lk.lock();
        }
    }
    return true;
}
// DIAG (once at boot, [CVTEST] in stdout): how long a 2 ms condition-variable wait without a notify, and a 1 ms
// sleep, really take on this platform (the console's wall clock is wrong; libstdc++ timed waits may depend on it).
static void lsw_cv_selftest() {
    std::mutex m; std::condition_variable cv;
    char b[256]; int k = snprintf(b, sizeof b, "[CVTEST] cv.wait_for(2ms) took us:");
    for (int i = 0; i < 5; ++i) {
        std::unique_lock<std::mutex> lk(m);
        const auto t0 = std::chrono::steady_clock::now();
        cv.wait_for(lk, std::chrono::milliseconds(2));
        k += snprintf(b + k, sizeof b - k, " %lld", (long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    }
    const auto t1 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    k += snprintf(b + k, sizeof b - k, " | sleep_for(1ms) took %lld us", (long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t1).count());
    printf("%s\n", b); fflush(stdout); dbg_ram("%s\n", b);
}
extern "C" void lsw_io_flag_set(void) {
    if (!iowake_on()) return;
    // sub_824F6E38 also stores 0 there: only a set flag wakes the loader (every futile wake cost two GIL handoffs;
    // console level load 2026-10-11: 73,890 switches in 5 s, loader/I/O turns of 9/3 us).
    { uint8_t* base = g_base; if (!base || PPC_LOAD_U32(0x83284760u) == 0) return; }
    { std::lock_guard<std::mutex> lk(g_io_mtx); }   // a waiter is either before its check or inside wait
    g_io_cv.notify_all();
}
// Host-side blocking call from another TU (gpu_d3d12.cpp GPU fence waits): runs fn off the
// cooperative rotation so guest threads keep running while the host blocks.
// LSWTCS_PRESENTYIELD=0 keeps the turn (old behaviour, for A/B).
extern "C" void lswtcs_gil_blocking(void (*fn)(void*), void* arg) {
    static int on = -1; if (on < 0) { const char* e = getenv("LSWTCS_PRESENTYIELD"); on = (e && e[0] == '0') ? 0 : 1; }
    if (!on) { fn(arg); return; }
    GilYield y; fn(arg);
}
// ⭐ LAYOUT-LOTTERY FIX (2026-06-16): GIL-cooperative std::mutex guard. A guest-callable host
// function that serializes with a raw std::mutex (e.g. VdSwap's g_vdswap_mutex) DEADLOCKS under the
// cooperative GIL: the holder can yield the turn (quantum) while locked, and a second thread blocks on
// the OS mutex via WaitForSingleObject while STILL HOLDING the cooperative turn → neither makes
// progress (cdb proof: main thread0 = ...VdSwap→sched_yield_turn holding the mutex; worker thread11 =
// sub_822D2AB0→VdSwap→std::mutex::lock hostage). Whether the two VdSwap calls overlap this way is set
// by quantum timing, which shifts with binary layout → the render-vs-stall "layout lottery".
// FIX = acquire EXACTLY like RtlEnterCriticalSection: under GIL never block on the host primitive;
// loop {sched_yield_turn(); try_lock()} so the holder runs + releases and acquisition stays guest-
// driven (a blocked waiter is never the turn-holder). Host-only ⇒ does not perturb the lottery.
struct GilMutexGuard {
    std::mutex& m; bool locked = false;
    explicit GilMutexGuard(std::mutex& mm) : m(mm) {
        if (m.try_lock()) { locked = true; return; }   // uncontended fast path (== old lock_guard)
        if (gil_on()) {
            for (int i = 0; i < 1000000; i++) { sched_yield_turn(); if (m.try_lock()) { locked = true; return; } }
        }
        GilYield y; m.lock(); locked = true;            // no-GIL path / loop fallback: drop turn, block
    }
    ~GilMutexGuard() { if (locked) m.unlock(); }
    GilMutexGuard(const GilMutexGuard&) = delete;
    GilMutexGuard& operator=(const GilMutexGuard&) = delete;
};

// Like lswtcs_gil_blocking, for a short host-only burst whose thread is waited on in real time (the native reverb on
// the audio thread, native_reverb.cpp LSWTCS_REVERBOFF): on return it takes the next handoff, and the thread holding
// the turn is made to reach its quantum at its next guest function entry (lswtcs_gil_ctr) instead of the returning
// thread waiting out the rest of that quantum and a round of the other threads (Eden 2026-10-11 without this: 0.49
// -> 1.46 ms of wall time per reverb block, audio underruns).
extern "C" unsigned lswtcs_gil_ctr;
static void sched_leave_turn(int id) {   // off the rotation (the turn goes to the next runnable thread)
    std::unique_lock<std::mutex> lk(g_sched_mtx);
    g_sched_runnable[id] = false;
    if (g_sched_turn == id) { int n = sched_next_locked(id); sched_turn_set(n); sched_notify_all(); }
}
static void sched_rejoin_urgent(int id);
extern "C" void lswtcs_gil_blocking_urgent(void (*fn)(void*), void* arg) {
    const int id = g_sched_id;
    if (!gil_on() || id < 0) { fn(arg); return; }
    sched_leave_turn(id);
    fn(arg);
    sched_rejoin_urgent(id);
}
static void sched_rejoin_urgent(int id) {
    const auto t0 = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lk(g_sched_mtx);
    g_sched_runnable[id] = true;
    const int holder = g_sched_turn;
    if (g_sched_turn == -1) sched_turn_set(id);
    else if (g_sched_turn != id) {
        g_sched_urgent = id;
        lswtcs_gil_ctr |= 0x3FFu;   // racy on purpose: losing it to the holder's own increment only costs one quantum
    }
    sched_wait_turn(lk, id);
    if (g_sched_urgent == id) g_sched_urgent = -1;   // got the turn another way
    {   // DIAG: rejoin wait by the thread that held the turn
        static uint64_t ns[LSW_SCHED_MAX + 1], cnt[LSW_SCHED_MAX + 1], calls = 0;
        const int k = holder < 0 ? LSW_SCHED_MAX : holder;
        ns[k] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        ++cnt[k];
        if (++calls % 3000 == 0) {
            char b[600]; int n = snprintf(b, sizeof b, "[GILURGENT] %llu rejoins (quantum calls while pending %llu, spin-skip %llu, compile-skip %llu), wait by holder:",
                                          (unsigned long long)calls, (unsigned long long)g_urg_q, (unsigned long long)g_urg_qspin, (unsigned long long)g_urg_qcomp);
            for (int i = 0; i <= LSW_SCHED_MAX && n < 540; ++i)
                if (cnt[i]) n += snprintf(b + n, sizeof b - n, " %d:%llux%.3fms", i == LSW_SCHED_MAX ? -1 : i, (unsigned long long)cnt[i], ns[i] / 1e6 / cnt[i]);
            dbg_ram("%s\n", b);
            for (auto& x : ns) x = 0;
            for (auto& x : cnt) x = 0;
        }
    }
}

// ── Walk off the rotation (LSWTCS_WALKOFF) ────────────────────────────────────────────────────────────────────
// The PM4 walk (pm4_extract_ib: register writes, draw records with shader lookup, constant and vertex snapshots) is
// host code a guest thread (mostly the GPU-command thread 0x822D2AB0) ran holding the turn: ~6.8 ms per Eden hub
// frame of core 0. Around a large ring-level IB the walker now leaves the rotation (and, on the Switch, moves to
// core 2: lsw_offcore_begin), so the game's threads keep core 0, as they ran beside the 360's GPU. Whatever runs
// guest code or waits on guest threads takes the turn back for its duration (WalkNeedsTurn: interrupts, the tile
// drain, wait-reg-mem polls). Other threads that want the ring walked (fence / ring-space waits, VdSwap) wait for
// the walk to finish (walk_wait_other) instead of claiming the GPU caught up while it is still reading.
extern "C" __attribute__((weak)) void lsw_offcore_begin_prio(int) {}   // Switch: platform_switch.cpp
extern "C" void lsw_offcore_end();
static bool walkoff_on() { static const bool on = [] { const char* e = getenv("LSWTCS_WALKOFF"); return e && e[0] == '1'; }(); return on; }
static thread_local bool t_walk_off = false;      // this thread is walking off the rotation right now
static std::atomic<int> g_walk_off_sid{-1};       // scheduler id of the thread with an off-rotation walk in progress
static std::mutex g_walk_mtx;
static std::condition_variable g_walk_cv;
static void walk_off_enter() {
    if (t_walk_off || !gil_on() || g_sched_id < 0) return;
    sched_leave_turn(g_sched_id);
    static const int prio = [] { const char* e = getenv("LSWTCS_WALKOFF_PRIO"); return e ? int(strtol(e, nullptr, 0)) : 0x2D; }();
    lsw_offcore_begin_prio(prio);
    t_walk_off = true;
}
static void walk_off_leave() {
    if (!t_walk_off) return;
    t_walk_off = false;
    lsw_offcore_end();
    sched_rejoin_urgent(g_sched_id);
}
static uint64_t lsw_turnwait_now();          // gp_now() (defined with the GPU profile counters below)
static void lsw_turnwait_add(uint64_t ns);   // GP_CPTURN
struct WalkNeedsTurn {   // guest code / guest waits inside an off-rotation walk: hold the turn meanwhile
    bool was = t_walk_off;
    WalkNeedsTurn() { if (was) { const uint64_t t0 = lsw_turnwait_now(); walk_off_leave(); lsw_turnwait_add(lsw_turnwait_now() - t0); } }
    ~WalkNeedsTurn() { if (was) walk_off_enter(); }
};
// Ring-level IB of `len` dwords about to be walked by this thread: go off the rotation if it is worth it.
static bool walk_off_ib_begin(uint32_t len) {
    static const uint32_t min_len = [] { const char* e = getenv("LSWTCS_WALKOFF_MIN"); return e ? uint32_t(atoi(e)) : 4096u; }();
    if (!walkoff_on() || len < min_len || t_walk_off || !gil_on() || g_sched_id < 0) return false;
    g_walk_off_sid.store(g_sched_id);
    walk_off_enter();
    return true;
}
static void walk_off_ib_end(bool began) {
    if (!began) return;
    walk_off_leave();
    { std::lock_guard<std::mutex> lk(g_walk_mtx); g_walk_off_sid.store(-1); }
    g_walk_cv.notify_all();
}
// Called by any thread before it walks the ring or relies on it being walked: if another thread's walk is off the
// rotation, wait (off the rotation too) until it is done.
static void walk_wait_other() {
    const int w = g_walk_off_sid.load();
    if (w < 0 || w == g_sched_id) return;
    GilYield y;
    std::unique_lock<std::mutex> lk(g_walk_mtx);
    g_walk_cv.wait(lk, [] { const int v = g_walk_off_sid.load(); return v < 0 || v == g_sched_id; });
}

// ── CP thread (LSWTCS_CPTHREAD=1): the ring walk and the draw record as a real asynchronous command processor ──────
// Today the walk (pm4_process_ring_flat_impl: PM4 parse, shader lookup, constant and vertex snapshots, ~7 ms of a
// Switch hub frame) runs on whichever guest thread waits for the GPU (VdSwap, fence / ring-space / phase waits), holding
// the scheduler turn, so core 0 pays for it and the waiting thread cannot do anything else. With the CP thread it runs
// on a host thread of its own (Switch: core 2, below the glthread worker), which polls the ring write pointer every
// millisecond like the 360's CP and walks whatever was kicked; guest threads that need the GPU caught up ask for a walk
// and wait off the rotation (cp_kick_and_wait), so the game's other threads keep core 0. Guest code inside the walk (the
// graphics interrupt callback) takes the turn for its duration (WalkNeedsTurn, as LSWTCS_WALKOFF does), on a guest
// stack and PCR of the CP thread's own, like the XAudio client worker. Defined after the walker, before VdSwap.
static bool cp_active();
static void cp_kick();              // VdSwap: the walk (and the present, at the SWAP packet) proceeds on the CP thread
static void cp_kick_and_wait();
static void cp_start(uint32_t toc);
static void walk_pause_for_guest();
static thread_local bool t_cp_thread = false;   // this is the CP thread (walks without the turn)

// DIAG: one-line scheduler snapshot (turn holder, alive/runnable ids), called from a host thread.
extern "C" void lswtcs_sched_snapshot() {
    if (!gil_on()) return;
    char b[512]; int k;
    { std::unique_lock<std::mutex> lk(g_sched_mtx);
      k = snprintf(b, sizeof b, "[SCHEDSNAP] turn=%d count=%d alive/runnable:", g_sched_turn, g_sched_count);
      for (int i = 0; i < g_sched_count && k < 480; ++i)
          if (g_sched_alive[i]) k += snprintf(b + k, sizeof b - k, " %d%s", i, g_sched_runnable[i] ? "R" : "-"); }
    dbg_ram("%s\n", b);
}
extern "C" void lswtcs_gil_enter() {     // main thread joins as id 0 (called before _xstart)
    g_sched_id = 0; sched_register(0);
}
// Fairness: PPC_FUNC_PROLOGUE bumps this every guest-function entry and calls the quantum
// every 1024th → a fixed-count yield so pure spin-waits hand off the turn deterministically.
extern "C" unsigned lswtcs_gil_ctr = 0;
// Quantum yield for spin-waits. BUT: while a shader compile is active (g_compile_active), do NOT yield
// — let the compile run ATOMICALLY. Mid-compile yields hand the turn to the GPU/VdSwap worker, which
// then reads the half-built command/shader state (garbage) → non-deterministic hang-vs-crash AND makes
// the outcome perturbable by instrumentation. Atomic compile = deterministic + instrumentable.
// (Forward note: on the multi-core Switch port this becomes a proper lock so the GPU worker never
// observes a partially-constructed shader — see [[switch-multithreading-constraint]].) Env-escape
// LSWTCS_COMPILE_YIELD=1 restores yielding for A/B testing.
extern "C" volatile int g_compile_active;
// ── Spinlock / raised-IRQL preemption depth (LSWTCS_SPINGUARD, default ON) ──────
// Guest KfAcquireSpinLock/KeAcquireSpinLockAtRaisedIrql/KeRaiseIrqlToDpcLevel were no-ops.
// On real Xbox 360 these DISABLE PREEMPTION (raise IRQL), so the protected critical section
// runs ATOMICALLY w.r.t. other threads on that core. Under our cooperative GIL the fn-entry
// QUANTUM could preempt mid-critical-section → another guest thread enters the same "locked"
// region → corrupts shared kernel structures (the GPU worker queue / device pointer, observed
// as [r28+0]=0x5F5F5F5F → worker crash/exit → rendering dies). Track held-lock depth; while >0
// the quantum does NOT yield, so spinlock/raised-IRQL sections are atomic (matches the console).
// Layout-INDEPENDENT determinism fix. Explicit blocking waits still yield (a thread holding a
// spinlock must not wait — illegal on console — so this is safe).
// PER-THREAD depth: only the thread holding a spinlock runs atomically (its quantum is
// suppressed); OTHER threads preempt normally — so a lock-holder that yields on a wait can be
// resumed (a GLOBAL counter deadlocks: it suppresses everyone while any lock is held).
thread_local int g_spinlock_depth = 0;
thread_local unsigned g_spin_dbg[8];   // DIAG: calls per site (0 KfAcq 1 KfRel 2 AcqRaised 3 Raise 4 RelRaised 5 TryAcq 6 Lower)
static int spinguard_on() { static int s=-1; if(s<0){ const char* e=getenv("LSWTCS_SPINGUARD"); s=(e&&e[0]=='0')?0:1; } return s; }
extern "C" void lswtcs_spin_enter() { if (spinguard_on()) g_spinlock_depth++; }
extern "C" void lswtcs_spin_leave() { if (spinguard_on() && g_spinlock_depth > 0) g_spinlock_depth--; }
extern "C" void lswtcs_gil_quantum() {
    // Advance the deterministic virtual clock (no-op unless LSWTCS_VCLOCK). Done FIRST, before
    // any early-return, so guest time tracks fn-entry count purely (1024 entries / boundary).
    vclock_advance_quantum();
    // Advance all KPRCB ticks so guest timed-waits (sub_822AFB88's 0.5ms poll) progress on ANY code
    // path, not just when VdSwap/sub_822AE698 is reached. See g_kprcb_list comment above.
    lswtcs_advance_all_kprcb_ticks();
    // While THIS thread holds a spinlock / raised IRQL, run its critical section atomically
    // (don't preempt → no shared-state corruption). BUT a real spinlock section is SHORT (spans
    // ≤1 quantum boundary); if a "lock" is still held after many quantum boundaries, it's not a
    // spinlock — it's a SPIN-WAIT holding raised IRQL (e.g. the GPU worker sub_822D2798 polling a
    // fence). Suppressing its yield deadlocks (the thread that would satisfy the wait can't run).
    // So: suppress for the first few boundaries (protect short sections), then force a PERIODIC
    // yield (break the spin-wait). This makes determinism (atomic spinlocks) + liveness coexist.
    {   // DIAG: per-thread spinlock depth and lock-call counts, every 30000 quantum calls of this thread
        static thread_local unsigned qn = 0;
        if (++qn % 30000 == 0)
            dbg_ram("[SPINDBG] sid=%d depth=%d KfAcq=%u KfRel=%u AcqRaised=%u Raise=%u RelRaised=%u TryAcq=%u Lower=%u\n", g_sched_id,
                    g_spinlock_depth, g_spin_dbg[0], g_spin_dbg[1], g_spin_dbg[2], g_spin_dbg[3], g_spin_dbg[4], g_spin_dbg[5], g_spin_dbg[6]);
    }
    const bool urg = g_sched_urgent >= 0;   // DIAG (racy read)
    if (urg) ++g_urg_q;
    {
        static thread_local int held = 0;
        if (g_spinlock_depth > 0) {
            if (++held <= 8) { if (urg) ++g_urg_qspin; return; }   // short critical section: atomic
            held = 0;                  // held too long = spin-wait → fall through and yield
        } else {
            held = 0;
        }
    }
    // LSWTCS_NOQUANTUM=1: disable the fn-entry-count yield entirely. The quantum's yield POINTS
    // depend on the global fn-entry counter, whose distribution across threads is sensitive to code
    // layout → build-fragile interleaving. Switching ONLY at guest sync points (waits/CS/yields) makes
    // the schedule purely guest-driven = build-stable. Risk: a pure guest spin-wait (no kernel call)
    // would hold the turn forever; if that happens we re-enable. Test which regime the game needs.
    { static int noq = -1; if (noq < 0) { const char* e = getenv("LSWTCS_NOQUANTUM"); noq = (e && e[0] != '0') ? 1 : 0; }
      if (noq) return; }
    if (g_compile_active) {
        static int allow = -1;
        if (allow < 0) { const char* e = getenv("LSWTCS_COMPILE_YIELD"); allow = (e && e[0] != '0') ? 1 : 0; }
        if (!allow) { if (urg) ++g_urg_qcomp; return; }   // compile runs to completion without yielding the turn
    }
    // LSWTCS_QDIV=N: only actually yield every Nth quantum boundary (default 1 = every 1024
    // guest-fn entries). Coarser quanta = fewer yield points = fewer chances for a host-event-
    // woken thread to be sampled at a timing-dependent moment → more deterministic, while still
    // providing eventual liveness for guest spin-waits. Sweep to find determinism/liveness balance.
    { static int qdiv = -1; if (qdiv < 0) { const char* e = getenv("LSWTCS_QDIV"); qdiv = (e ? atoi(e) : 1); if (qdiv < 1) qdiv = 1; }
      if (qdiv > 1) {
          // With LSWTCS_AUDIOPRIO a runnable audio thread waiting for the turn is never kept waiting by the divisor.
          const bool prio_waiting = audioprio_mode() == 1 && sched_prio_waiting(g_sched_id) >= 0;
          static thread_local int qc = 0; if (++qc < qdiv && !prio_waiting) return; qc = 0;
      } }
    sched_yield_turn();
}

// ── Critical Sections ─────────────────────────────────────────────────────────
// Each guest RTL_CRITICAL_SECTION address maps to a real recursive_mutex.
// recursive_mutex lets the same thread re-enter (Xbox 360 CS are recursive).
// EXPERIMENTAL_REGEN diag (2026-10-09): each CS remembers its owner (scheduler id, guest lr of the
// outermost Enter, recursion depth), written only by the thread holding it, so a blocked acquire can
// name the holder. Fields are racy-read by the blocked thread (diagnostic only).
struct LswCs : std::recursive_mutex {
    volatile int      own_sid   = -2;
    volatile uint32_t own_lr    = 0;
    volatile int      own_depth = 0;
};
static std::mutex             g_cs_registry_lock;
static std::unordered_map<uint32_t, LswCs*> g_cs_registry;

static LswCs* cs_get(uint32_t addr) {
    if (addr < 0x80000000u || addr >= 0x94000000u) return nullptr;
    std::lock_guard<std::mutex> lk(g_cs_registry_lock);
    auto& slot = g_cs_registry[addr];
    if (!slot) slot = new LswCs();
    return slot;
}
static inline void cs_took(LswCs* m, uint32_t lr) {
    if (m->own_depth++ == 0) { m->own_sid = g_sched_id; m->own_lr = lr; }
    else if (m->own_depth >= 3 && m->own_depth <= 12) {
        static int n = 0; if (++n <= 200)
            dbg_ram("[CSDEPTH] cs=%p depth=%d sid=%d enter lr=0x%08X (outer lr=0x%08X)\n", (void*)m, m->own_depth, g_sched_id, lr, m->own_lr);
    }
}
static inline void cs_left(LswCs* m) {
    if (m->own_depth > 0 && --m->own_depth == 0) { m->own_sid = -1; }
}

static void cs_init_guest(uint32_t cs, uint8_t* base) {
    PPC_STORE_U32(cs +  0, 0x00000000);  // DebugInfo
    PPC_STORE_U32(cs +  4, 0xFFFFFFFF);  // LockCount = -1 (unlocked)
    PPC_STORE_U32(cs +  8, 0x00000000);  // RecursionCount
    PPC_STORE_U32(cs + 12, 0x00000000);  // OwningThread
    PPC_STORE_U32(cs + 16, 0x00000000);  // LockSemaphore
    PPC_STORE_U32(cs + 20, 0x00000000);  // SpinCount
}

PPC_FUNC(__imp__RtlInitializeCriticalSection) {
    PPC_FUNC_PROLOGUE();
    if (ctx.r3.u32 >= 0x82000000u && ctx.r3.u32 < 0x94000000u) {
        cs_init_guest(ctx.r3.u32, base);
        cs_get(ctx.r3.u32);  // pre-allocate mutex
    }
}
PPC_FUNC(__imp__RtlEnterCriticalSection) {
    PPC_FUNC_PROLOGUE();
    auto* m = cs_get(ctx.r3.u32);
    if (m) {
        const uint32_t lr = (uint32_t)ctx.lr;
        if (m->try_lock()) { cs_took(m, lr); return; }   // uncontended: keep the turn, fast path
        if (gil_on()) {
            // Cooperative: yield the turn to the holder (so it runs + releases), retry try_lock.
            // No host m->lock() block → acquisition order is guest-driven, not host-timed.
            bool got = false;
            for (int i = 0; i < 100000; i++) { sched_yield_turn(); if (m->try_lock()) { got = true; cs_took(m, lr); break; } }
            if (!got) {
                // NEVER return without the lock (it used to): when the holder is parked off the
                // run queue (GilYield: FPS limiter, GilMutexGuard, host wait) the yields above are
                // no-ops and the loop exhausts in microseconds. Two D3D workers then ran the device
                // swap (sub_822B7FD8, CS dev+14928) at once and wrote back stale cursors -> negative
                // segment lengths. Block like GilMutexGuard. LSWTCS_CSUNSAFE=1 restores old behaviour.
                static int unsafe = -1; if (unsafe < 0) { const char* e = getenv("LSWTCS_CSUNSAFE"); unsafe = (e && e[0] == '1') ? 1 : 0; }
                if (!unsafe) {
                    static uint64_t nblk = 0; if (++nblk <= 10 || (nblk % 1000) == 0)
                        dbg_ram("[CS] contended CS 0x%08X: blocking acquire #%llu by sid=%d lr=0x%08X; held by sid=%d lr=0x%08X depth=%d\n",
                                ctx.r3.u32, (unsigned long long)nblk, g_sched_id, lr, m->own_sid, m->own_lr, m->own_depth);
                    { GilYield y; m->lock(); }
                    cs_took(m, lr);
                }
            }
        } else {
            { GilYield y;                 // (no GIL) drop turn so the holder can run + release
              m->lock(); }
            cs_took(m, lr);
        }
    }
}
PPC_FUNC(__imp__RtlLeaveCriticalSection) {
    PPC_FUNC_PROLOGUE();
    auto* m = cs_get(ctx.r3.u32);
    if (m) { cs_left(m); m->unlock(); }
}
PPC_FUNC(__imp__RtlTryEnterCriticalSection) {
    PPC_FUNC_PROLOGUE();
    auto* m = cs_get(ctx.r3.u32);
    if (!m) { ctx.r3.u32 = 1; return; }
    if (m->try_lock()) { cs_took(m, (uint32_t)ctx.lr); ctx.r3.u32 = 1; } else ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__RtlInitializeCriticalSectionAndSpinCount) {
    PPC_FUNC_PROLOGUE();
    if (ctx.r3.u32 >= 0x82000000u && ctx.r3.u32 < 0x94000000u) {
        cs_init_guest(ctx.r3.u32, base);
        cs_get(ctx.r3.u32);
    }
    ctx.r3.u32 = 1;
}

// ── Spinlocks ─────────────────────────────────────────────────────────────────
extern "C" void lswtcs_spin_enter(); extern "C" void lswtcs_spin_leave();
PPC_FUNC(__imp__KfAcquireSpinLock) { PPC_FUNC_PROLOGUE(); ++g_spin_dbg[0]; lswtcs_spin_enter(); ctx.r3.u32 = 0; }  // returns old IRQL
PPC_FUNC(__imp__KfReleaseSpinLock) { PPC_FUNC_PROLOGUE(); ++g_spin_dbg[1]; lswtcs_spin_leave(); }

// ── TLS ───────────────────────────────────────────────────────────────────────
// Per-thread (correct: KeTls* is thread-local on the 360). This is now SAFE because
// guest threads run their apiThreadStartup (XapiThreadStartup) wrapper in
// guest_thread_body, which performs the per-thread CRT/TLS init — so each thread sets
// up its own slots instead of reading another thread's (the old global workaround).
// tls_next (index allocator) stays GLOBAL — TLS indices are shared across threads.
static thread_local uint32_t tls_slots[64] = {};
static uint32_t tls_next = 1;

PPC_FUNC(__imp__KeTlsAlloc) {
    PPC_FUNC_PROLOGUE();
    if (tls_next < 64) { ctx.r3.u32 = tls_next++; }
    else ctx.r3.u32 = 0xFFFFFFFF;
}

PPC_FUNC(__imp__KeTlsFree) {
    PPC_FUNC_PROLOGUE();
    ctx.r3.u32 = 1;
}

PPC_FUNC(__imp__KeTlsGetValue) {
    PPC_FUNC_PROLOGUE();
    uint32_t idx = ctx.r3.u32;
    ctx.r3.u32 = (idx < 64) ? tls_slots[idx] : 0;
}

PPC_FUNC(__imp__KeTlsSetValue) {
    PPC_FUNC_PROLOGUE();
    uint32_t idx = ctx.r3.u32;
    if (idx < 64) tls_slots[idx] = ctx.r4.u32;
    ctx.r3.u32 = 1;
}

// ── Memory ────────────────────────────────────────────────────────────────────
PPC_FUNC(__imp__NtAllocateVirtualMemory) {
    PPC_FUNC_PROLOGUE();
    // Xbox 360: r3=*BaseAddress (in/out), r4=*RegionSize (in/out), r5=AllocationType, r6=Protect
    uint32_t base_addr_ptr = ctx.r3.u32;
    uint32_t region_size_ptr = ctx.r4.u32;
    uint32_t region_size = region_size_ptr ? PPC_LOAD_U32(region_size_ptr) : 0x10000;
    // Return error for invalid (zero or negative/huge) sizes
    if (region_size == 0 || region_size > 0x10000000) {
        ctx.r3.u32 = 0xC000000D; // STATUS_INVALID_PARAMETER
        return;
    }
    region_size = (region_size + 0xFFFF) & ~0xFFFF;
    static uint32_t guest_heap = 0x84000000;
    // Honor requested base address if specified and within valid heap range
    uint32_t requested_base = base_addr_ptr ? PPC_LOAD_U32(base_addr_ptr) : 0;
    uint32_t alloc_addr;
    if (requested_base >= 0x84000000 && requested_base < 0x94000000) {
        alloc_addr = requested_base;
        // Advance bump pointer past this allocation if needed
        if (requested_base + region_size > guest_heap)
            guest_heap = requested_base + region_size;
    } else {
        alloc_addr = guest_heap;
        guest_heap += region_size;
    }
    if (base_addr_ptr) PPC_STORE_U32(base_addr_ptr, alloc_addr);
    if (region_size_ptr) PPC_STORE_U32(region_size_ptr, region_size);
    ctx.r3.u32 = 0;
}

PPC_FUNC(__imp__NtFreeVirtualMemory)       { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }

PPC_FUNC(__imp__NtQueryVirtualMemory) {
    PPC_FUNC_PROLOGUE();
    uint32_t addr = ctx.r3.u32;
    uint32_t out_ptr = ctx.r4.u32;
    if (out_ptr) {
        PPC_STORE_U32(out_ptr + 0,  addr);
        PPC_STORE_U32(out_ptr + 4,  addr);
        PPC_STORE_U32(out_ptr + 8,  0x4);
        PPC_STORE_U32(out_ptr + 12, 0x100000);
        PPC_STORE_U32(out_ptr + 16, 0x1000);
        PPC_STORE_U32(out_ptr + 20, 0x4);
        PPC_STORE_U32(out_ptr + 24, 0x20000);
    }
    ctx.r3.u32 = 0;
}

// Guest bump allocator for physical memory requests (0x88000000 upward, page-aligned).
// Limit is 0xC0000000: the game allocates a 387 MB streaming buffer first
// (0x88001000 + 0x17201000 = 0x9F202000), then 16 MB command buffer that ends at
// ~0xA0214000, plus additional pool/thread buffers. 0xC0000000 is safe (896 MB space).
// Returns 0 for allocations too large to fit — callers handle 0 gracefully.
static const uint32_t PPC_IMAGE_SIZE_RT = 0x1460000u;   // image.bin at VA 0x82000000 (= main.cpp PPC_IMAGE_SIZE)
static uint32_t   g_phys_bump = 0x88000000u;
static std::mutex g_phys_mutex;
// Freed blocks are recycled by exact size (MmFreePhysicalMemory used to be a no-op: the game's
// per-frame 8 KB allocate/free churn leaked ~4 blocks a frame until the bump pointer, after wrapping
// to 0xA0000000 = phys 0, walked into the executable image's physical pages and overwrote its
// constants -> a 0.0 loop sentinel read as NaN -> main-thread infinite loop mid-level, 2026-10-06).
static std::unordered_map<uint32_t, uint32_t> g_phys_sizes;               // live block -> size
static std::unordered_map<uint32_t, std::vector<uint32_t>> g_phys_free;   // size -> freed blocks
static uint32_t g_phys_alloc(uint32_t raw_size) {
    if (raw_size == 0) return 0;
    std::lock_guard<std::mutex> lk(g_phys_mutex);
    uint32_t size = (raw_size + 0xFFFu) & ~0xFFFu;
    {
        auto fl = g_phys_free.find(size);
        if (fl != g_phys_free.end() && !fl->second.empty()) {
            uint32_t a = fl->second.back(); fl->second.pop_back();
            memset(lsw_host(a), 0, size);   // fresh physical pages read as zero
            g_phys_sizes[a] = size;
            return a;
        }
    }
    // Physical address = va & 0x1FFFFFFF (0x80/0xA0/0xC0000000 are aliased views of one 512 MB).
    // A block must not straddle VA 0xA0000000: its physical range would wrap 0x1FFFFFFF -> 0 and
    // the D3D runtime computes negative segment lengths (end_phys < start_phys) -> every frame's
    // main command segment got a ~2^20 length and was dropped. Skip to the boundary instead.
    // Cap at 0xA8000000: beyond that, phys >= 0x08000000 aliases our own 0x88000000 start.
    uint32_t addr = g_phys_bump;
    if (addr < 0xA0000000u && addr + size > 0xA0000000u) addr = 0xA0000000u;
    // The executable image (VA 0x82000000, phys 0x02000000) is the same physical memory as
    // 0xA2000000: never hand those pages out.
    const uint32_t img_lo = 0xA2000000u, img_hi = 0xA2000000u + ((PPC_IMAGE_SIZE_RT + 0xFFFFu) & ~0xFFFFu);
    if (addr < img_hi && addr + size > img_lo) addr = img_hi;
    if (addr + size > 0xA8000000u) {
        static int n = 0; if (n++ < 8) dbg_ram("[PHYS] OUT OF MEMORY: 0x%X bytes requested, bump=0x%08X\n", size, g_phys_bump);
        return 0;
    }
    g_phys_bump = addr;
    g_phys_bump += size;
    g_phys_sizes[addr] = size;
    return addr;
}
static void g_phys_free_block(uint32_t addr) {
    std::lock_guard<std::mutex> lk(g_phys_mutex);
    auto it = g_phys_sizes.find(addr);
    if (it == g_phys_sizes.end()) {
        static int n = 0; if (n++ < 8) dbg_ram("[PHYS] free of unknown block 0x%08X ignored\n", addr);
        return;
    }
    g_phys_free[it->second].push_back(addr);
    g_phys_sizes.erase(it);
    static uint64_t nf = 0;
    if (++nf <= 20 || (nf % 2000) == 0) dbg_ram("[PHYS] %llu frees, %zu live blocks, bump=0x%08X\n", (unsigned long long)nf, g_phys_sizes.size(), g_phys_bump);
}
// LSWTCS D070PROG (host-side so the LOGIC can be iterated without reshaping the 468.cpp recomp layout that
// triggers the pre-menu lottery). Called from sub_8271D070's call site (468.cpp) after sub_827144B8 returns
// nonzero. node = the just-processed type node; pre8 = its [+8] BEFORE the call. If [+8] is UNCHANGED (no real
// progress was made on this node — the corrupt-graph reprocess), set the PROCESSED skip-flag (bit25,
// 0x02000000) that sub_826AB148 checks, so the node is skipped next scan, and return 1 = "advance the sibling
// walk instead of restarting". Else return 0 = restart (the original behavior). LSWTCS_D070PROG=0 disables.
extern "C" int lswtcs_d070_advance(uint8_t* base, uint32_t node, uint32_t pre8) {
    static int en = -1; if (en < 0) { const char* e = getenv("LSWTCS_D070PROG"); en = (e && e[0]=='0') ? 0 : 1; }
    if (!en || node < 0xA0000000u || node >= 0xF0000000u) return 0;
    uint32_t cur = __builtin_bswap32(*(volatile uint32_t*)(base + ppc_fold(node + 8)));  // guest BE
    if (cur != pre8) return 0;   // real change happened → let the loop restart (legit fixpoint progress)
    static int _n = 0; if (_n++ < 16) dbg_ram("[D070PROG] node 0x%08X unchanged -> mark done(bit25)+advance\n", node);
    *(volatile uint32_t*)(base + ppc_fold(node + 8)) = __builtin_bswap32(cur | 0x02000000u);  // set skip-flag
    return 1;
}
// Allocate and initialize a PCR block for the main (host) thread.
// The main thread is not created via ExCreateThread, so its r13 is never set up;
// sub_822AFB88 reads r13+256 → KPRCB → tick, and with r13=0 the tick is always 0
// → sub_822AE698 never times out → infinite spin whenever T10 calls it.
extern "C" uint32_t ppc_alloc_main_thread_pcr() {
    uint8_t* base = g_base;  // PPC_STORE_* macros require a local named 'base'
    uint32_t pcr = g_phys_alloc(0x1000);
    if (pcr) {
        memset(lsw_host(pcr), 0, 0x1000);
        PPC_STORE_U8(pcr + 268, 0);              // cpu_id = 0
        PPC_STORE_U32(pcr + 256, pcr + 0x200);  // PCR+256 → KPRCB at PCR+0x200
        PPC_STORE_U32(pcr + 0x200 + 88, (uint32_t)(lswtcs_now_ms() * 10000ULL));
        lswtcs_register_kprcb(pcr + 0x200);     // quantum advances this tick (sub_822AFB88 timeout)
        dbg_ram("[PCR] Main thread PCR=0x%08X KPRCB=0x%08X\n", pcr, pcr + 0x200);

    }
    return pcr;
}

// DIAG (LSWTCS_SHCREPLAY=<file>): the first runtime shader compile parses this file as its vertex-shader source
// instead of the game's (e.g. a shader_abort_N.hlsl saved on the console), to replay a failing compile on PC.
// A leading "// LSWTCS compile abort" line is skipped. Returns the guest copy (0 = no replay).
extern "C" uint32_t lswtcs_shc_replay(uint32_t* outlen) {
    static int done = 0;
    const char* path = getenv("LSWTCS_SHCREPLAY");
    if (done || !path || !path[0]) return 0;
    done = 1;
    FILE* f = fopen(path, "rb");
    if (!f) { printf("[SHCREPLAY] cannot open %s\n", path); return 0; }
    std::string s; char buf[4096]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
    fclose(f);
    if (s.compare(0, 23, "// LSWTCS compile abort") == 0) { size_t e = s.find('\n'); s.erase(0, e == std::string::npos ? s.size() : e + 1); }
    uint32_t a = g_phys_alloc((uint32_t)s.size() + 16);
    if (!a) return 0;
    memcpy(lsw_host(a), s.c_str(), s.size() + 1);
    *outlen = (uint32_t)s.size();
    printf("[SHCREPLAY] %s -> 0x%08X len %u\n", path, a, *outlen); fflush(stdout);
    return a;
}

// Text rename (LSWTCS_TEXTPATCH; default on for the Switch build, off on PC): every "Xbox" the player can read becomes
// "NS-Box" ("Xbox LIVE" -> "Co-Op", "Xbox 360" -> "Nintendo Switch", all-caps "XBOX" -> "NS-BOX"; case-insensitive).
// Game text: the loader sub_8244E2B0 (stuff\text\*.txt) fills a string-pointer table; afterwards each changed string
// gets a copy in guest memory from g_phys_alloc and its entry is repointed (the loader's arena has no slack; the table
// follows it). Called from ppc_recomp.394.cpp. Executable: lswtcs_text_patch_image() rewrites three system messages
// in place at boot (each fits in its own NUL padding). Internal strings (button markup keys, _XBOX shader defines,
// compiler messages) are never touched.
static bool lswtcs_text_patch_on() {
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("LSWTCS_TEXTPATCH");
#ifdef __SWITCH__
        on = (e && e[0] == '0') ? 0 : 1;
#else
        on = (e && e[0] == '1') ? 1 : 0;
#endif
    }
    return on != 0;
}
// Returns true and fills out if s contains "xbox".
static bool lswtcs_nsbox_rewrite(const char* s, size_t len, std::string& out) {
    static const struct { const char* from; const char* to; } kRules[] = {   // first match wins at each position
        {"xbox live", "Co-Op"}, {"xbox 360", "Nintendo Switch"}, {"xbox", nullptr}};
    out.clear(); out.reserve(len + 16);
    bool hit = false;
    for (size_t k = 0; k < len; ) {
        bool done = false;
        for (const auto& r : kRules) {
            size_t n = strlen(r.from);
            if (k + n > len || strncasecmp(s + k, r.from, n) != 0) continue;
            if (r.to) out += r.to;
            else out += (s[k] == 'X' && s[k + 1] == 'B' && s[k + 2] == 'O' && s[k + 3] == 'X') ? "NS-BOX" : "NS-Box";
            k += n; hit = done = true;
            break;
        }
        if (!done) out.push_back(s[k++]);
    }
    return hit;
}
extern "C" void lswtcs_text_patch(uint32_t table, uint32_t count) {
    if (!lswtcs_text_patch_on() || !g_base || table < 0x80000000u || table >= 0xF0000000u || count == 0 || count > 0x10000u) return;
    int patched = 0;
    std::string out;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t p = PPC_LOAD_U32(table + i * 4);
        if (p < 0x80000000u || p >= 0xF0000000u) continue;
        const char* s = (const char*)lsw_host(p);
        size_t len = strnlen(s, 4096);
        if (len < 4 || len >= 4096 || !lswtcs_nsbox_rewrite(s, len, out)) continue;
        uint32_t a = g_phys_alloc((uint32_t)out.size() + 1);
        if (!a) break;
        memcpy(lsw_host(a), out.c_str(), out.size() + 1);
        PPC_STORE_U32(table + i * 4, a);
        patched++;
    }
    if (patched) { printf("[TEXTPATCH] table 0x%08X: %d strings renamed Xbox -> NS-Box\n", table, patched); fflush(stdout); }
}
// CSV text (stuff\text\trc.csv: storage/profile/achievement notices): the key lookup sub_82500F70 returns the value
// pointer at slot = &entry.value. On a hit whose value names Xbox, the entry is repointed once to a renamed copy, so
// this and every later lookup return it (ppc_recomp.417.cpp).
extern "C" void lswtcs_text_patch_entry(uint32_t slot) {
    if (!lswtcs_text_patch_on() || !g_base || slot < 0x80000000u || slot >= 0xF0000000u) return;
    uint32_t p = PPC_LOAD_U32(slot);
    if (p < 0x80000000u || p >= 0xF0000000u) return;
    const char* s = (const char*)lsw_host(p);
    size_t len = strnlen(s, 4096);
    std::string out;
    if (len < 4 || len >= 4096 || !lswtcs_nsbox_rewrite(s, len, out)) return;
    uint32_t a = g_phys_alloc((uint32_t)out.size() + 1);
    if (!a) return;
    memcpy(lsw_host(a), out.c_str(), out.size() + 1);
    PPC_STORE_U32(slot, a);
    printf("[TEXTPATCH] CSV entry renamed: \"%.60s\"\n", out.c_str()); fflush(stdout);
}
extern "C" void lswtcs_text_patch_image() {
    if (!lswtcs_text_patch_on() || !g_base) return;
    // Player-visible system messages in the executable's .rdata (no-profile warning, storage-device notice, loading).
    static const uint32_t kStrings[] = {0x820342C0u, 0x82034740u, 0x82034814u};
    std::string out;
    int patched = 0;
    for (uint32_t a : kStrings) {
        char* s = (char*)lsw_host(a);
        size_t len = strnlen(s, 1024), room = len;
        while (room < len + 64 && s[room] == 0 && s[room + 1] == 0) room++;   // NUL padding up to the next string
        if (!lswtcs_nsbox_rewrite(s, len, out) || out.size() > room) continue;
        memcpy(s, out.c_str(), out.size() + 1);
        patched++;
    }
    printf("[TEXTPATCH] executable: %d system messages renamed Xbox -> NS-Box\n", patched); fflush(stdout);
}

PPC_FUNC(__imp__MmAllocatePhysicalMemory) {
    PPC_FUNC_PROLOGUE();
    uint32_t addr = g_phys_alloc(ctx.r4.u32);
    dbg_ram("[MmAllocatePhysicalMemory] size=0x%X -> 0x%08X\n", ctx.r4.u32, addr);

    ctx.r3.u32 = addr;
}
PPC_FUNC(__imp__MmAllocatePhysicalMemoryEx) {
    PPC_FUNC_PROLOGUE();
    uint32_t addr = g_phys_alloc(ctx.r4.u32);
    { static uint64_t n = 0; if (++n <= 200 || (n % 2000) == 0) dbg_ram("[MmAllocatePhysicalMemoryEx] #%llu size=0x%X -> 0x%08X\n", (unsigned long long)n, ctx.r4.u32, addr); }

    ctx.r3.u32 = addr;
}
// MmFreePhysicalMemory(type r3, base_address r4) [Xenia xboxkrnl_memory.cc]
PPC_FUNC(__imp__MmFreePhysicalMemory)       { PPC_FUNC_PROLOGUE(); g_phys_free_block(ctx.r4.u32); }
PPC_FUNC(__imp__MmQueryAddressProtect)      { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
// Kernel pool (ExAllocatePool[WithTag|TypeWithTag](size r3, tag r4, type r5) / ExFreePool(p r3)). Used by the
// network library (QNet allocator sub_829CBBD0, tag 'NWNP'); the old stubs returned 0, so hosting a session failed
// with E_OUTOFMEMORY right after the local join (Switch, 2026-10-15). Blocks come from g_phys_alloc (4 KB granular,
// freed blocks recycled by size); ExFreePool frees only blocks it handed out. LSWTCS_EXPOOL=0: old stubs.
static std::mutex g_expool_mtx;
static std::unordered_set<uint32_t> g_expool_blocks;
static uint32_t expool_alloc(uint32_t size) {
    static const bool on = [] { const char* e = getenv("LSWTCS_EXPOOL"); return !(e && e[0] == '0'); }();
    if (!on || !size || size > 0x01000000u) return 0;
    uint32_t a = g_phys_alloc(size);
    if (a) { std::lock_guard<std::mutex> lk(g_expool_mtx); g_expool_blocks.insert(a); }
    static int n = 0; if (n++ < 16) dbg_ram("[EXPOOL] alloc 0x%X -> 0x%08X\n", size, a);
    return a;
}
PPC_FUNC(__imp__ExAllocatePool)             { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = expool_alloc(ctx.r3.u32); }
PPC_FUNC(__imp__ExAllocatePoolTypeWithTag)  { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = expool_alloc(ctx.r3.u32); }
PPC_FUNC(__imp__ExAllocatePoolWithTag)      { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = expool_alloc(ctx.r3.u32); }
PPC_FUNC(__imp__ExFreePool) {
    PPC_FUNC_PROLOGUE();
    bool mine;
    { std::lock_guard<std::mutex> lk(g_expool_mtx); mine = g_expool_blocks.erase(ctx.r3.u32) != 0; }
    if (mine) g_phys_free_block(ctx.r3.u32);
}

// ── File I/O ──────────────────────────────────────────────────────────────────
//
// Xbox 360 kernel structures used by Nt file calls (Xenia layout, big-endian):
//
//   X_OBJECT_ATTRIBUTES (12 bytes):
//     +0  HANDLE   RootDirectory
//     +4  PWSTR*   ObjectName  (pointer to X_UNICODE_STRING)
//     +8  ULONG    Attributes
//
//   X_UNICODE_STRING (8 bytes):
//     +0  USHORT   Length        (byte count of Buffer)
//     +2  USHORT   MaximumLength
//     +4  PWSTR    Buffer        (UTF-16 big-endian chars in guest memory)
//
// All pointer/integer fields are read via PPC_LOAD_* which handles big-endian
// byte-swapping.  File HANDLE values reuse the existing g_kobj_map table.
//
// Path translation: strip any Xbox device prefix then open relative to CWD,
// which is "Convert 360/LSWTCS/" (where the runtime is launched from).

static std::string fileio_read_path(uint32_t obj_attr_addr) {
    uint8_t* base = g_base;
    if (!obj_attr_addr) return {};
    uint32_t us_ptr = PPC_LOAD_U32(obj_attr_addr + 4);  // ObjectName pointer
    if (!us_ptr) return {};
    uint16_t len = PPC_LOAD_U16(us_ptr + 0);
    uint32_t buf = PPC_LOAD_U32(us_ptr + 4);
    if (!buf || !len) return {};

    // Detect ANSI vs UTF-16 from the first byte of the buffer:
    // UTF-16 big-endian stores 0x00 as the high byte of ASCII codepoints.
    // ANSI stores the character directly (non-zero for printable chars).
    bool is_unicode = (len >= 2) && (PPC_LOAD_U8(buf) == 0);

    std::string s;
    s.reserve(len);
    if (is_unicode) {
        for (int i = 0; i < (int)(len / 2); i++) {
            uint16_t ch = PPC_LOAD_U16(buf + i * 2);
            if (ch == 0) break;
            s += (ch < 128) ? (char)ch : '?';
        }
    } else {
        // ANSI / Latin-1: 1 byte per char
        for (int i = 0; i < (int)len; i++) {
            uint8_t ch = PPC_LOAD_U8(buf + i);
            if (ch == 0) break;
            s += (char)ch;
        }
    }
    return s;
}

// ── Content roots (saved games) ───────────────────────────────────────────────────────────────
// XamContentCreateEx mounts a content package under a root name ("save" -> "save:\..."); files the
// game opens under that root live in a host folder: <LSWTCS_SAVEDIR, default "saves/">/<content type
// 8 hex>/<package file name>/, with the package's XCONTENT_DATA (guest layout, 0x134 bytes) in
// <package file name>.xcd beside it for enumeration. (Switch: point the save dir at the save FS.)
static std::mutex g_content_mtx;
static std::unordered_map<std::string, std::string> g_content_mounts;   // lower-case root -> host dir ending in '/'
static std::unordered_set<uint32_t> g_content_handles;                   // file handles opened under a content root ([SAVE] read/write log)
static std::string content_lower(std::string s) { for (char& c : s) c = (char)tolower((unsigned char)c); return s; }
// "<root>:\rest" with a mounted root (2+ chars; single letters are drive letters) -> host path.
static bool content_translate(const std::string& xbox, std::string& host) {
    size_t c = xbox.find(':');
    if (c == std::string::npos || c < 2) return false;
    std::string root = content_lower(xbox.substr(0, c));
    std::lock_guard<std::mutex> lk(g_content_mtx);
    auto it = g_content_mounts.find(root);
    if (it == g_content_mounts.end()) return false;
    std::string rest = xbox.substr(c + 1);
    while (!rest.empty() && (rest[0] == '\\' || rest[0] == '/')) rest.erase(0, 1);
    for (char& ch : rest) if (ch == '\\') ch = '/';
    host = it->second + rest;
    return true;
}

static std::string fileio_translate(const std::string& xbox) {
    { std::string h; if (content_translate(xbox, h)) return h; }
    static const char* prefixes[] = {
        "\\Device\\Harddisk0\\Partition1\\",
        "\\Device\\Harddisk0\\Partition0\\",
        "\\Device\\CdRom0\\", "\\Device\\Cdrom0\\", "\\Device\\CDROM0\\",
        "\\Device\\Flash\\", "\\Device\\BuiltinType\\",
        "game:\\", "game:", nullptr
    };
    std::string path = xbox;
    for (int i = 0; prefixes[i]; i++) {
        size_t n = strlen(prefixes[i]);
        if (path.size() >= n && _strnicmp(path.c_str(), prefixes[i], n) == 0) {
            path = path.substr(n); break;
        }
    }
    // Xbox 360 drive-letter paths (D: = game disc, E: = HDD, etc.)
    // Only translate paths that have an actual filename component after "X:\".
    // Bare drive letters ("D:") are NOT translated — keeping the raw "D:" string
    // causes CreateFileA to fail, which is correct: disc presence check should fail
    // so the game takes its disc-unavailable code path (which works).
    if (path.size() >= 3 && isalpha((unsigned char)path[0]) && path[1] == ':'
        && (path[2] == '\\' || path[2] == '/') && path.size() > 3) {
        path = path.substr(3);  // strip "D:\" and keep the filename
    }
    for (char& c : path) if (c == '\\') c = '/';
    // Paths resolve relative to the working directory (LSWTCSRuntime/build), which only holds
    // hand-copied files (game.DAT, SMBPATH.TXT, perm*.dds). If the file isn't there but exists
    // in the real game directory, use that — e.g. MOVIES/NTSC/DEMOINTRO.WMV, which the game
    // opens right after the titles load. LSWTCS_GAMEROOT overrides the directory.
    if (!path.empty() && GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        static std::string root = [] {
            const char* e = getenv("LSWTCS_GAMEROOT");
            std::string r = e ? e : LSW_DATA_DIR "/";
            if (!r.empty() && r.back() != '/' && r.back() != '\\') r += '/';
            return r;
        }();
        std::string alt = root + path;
        if (GetFileAttributesA(alt.c_str()) != INVALID_FILE_ATTRIBUTES) return alt;
        // Audio streams (Audio\_Music\*.xma, cutscene audio) are loose files in the game directory,
        // not in GAME.DAT. Resolve them there even when LSWTCS_GAMEROOT points elsewhere (the
        // usual run config disables the root to keep the attract movie away).
        // LSWTCS_AUDIOROOT overrides the directory.
        if (_strnicmp(path.c_str(), "audio/", 6) == 0) {
            static std::string aroot = [] {
                const char* e = getenv("LSWTCS_AUDIOROOT");
                std::string r = e ? e : LSW_DATA_DIR "/";
                if (!r.empty() && r.back() != '/' && r.back() != '\\') r += '/';
                return r;
            }();
            std::string a2 = aroot + path;
            if (GetFileAttributesA(a2.c_str()) != INVALID_FILE_ATTRIBUTES) return a2;
        }
    }
    return path;
}

static uint32_t fileio_open(const char* host, bool allow_create) {
    DWORD disp = allow_create ? OPEN_ALWAYS : OPEN_EXISTING;
    // Plain opens of existing game files: read-only first (the 360 disc is read-only). Read-write first
    // took a write lock on Switch hardware, so the game's second open of the same file failed: the five
    // D:\SHADERS UI shaders never loaded and the title text / menu options were invisible on the console
    // (2026-10-08; Eden and Windows do not lock). Then read-write, then read-only as before.
    HANDLE h = INVALID_HANDLE_VALUE;
    if (!allow_create)
        h = CreateFileA(host, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        h = CreateFileA(host, GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        h = CreateFileA(host, GENERIC_READ, FILE_SHARE_READ,
                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    // If that still fails, try as a directory (for disc/drive presence checks like D:)
    if (h == INVALID_HANDLE_VALUE)
        h = CreateFileA(host, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    return kobj_new(h);
}

static uint32_t s_fileio_logged = 0;  // limit console spam

PPC_FUNC(__imp__NtClose) {
    PPC_FUNC_PROLOGUE();
    kobj_close(ctx.r3.u32);
    ctx.r3.u32 = 0;
}

PPC_FUNC(__imp__NtCreateFile) {
    PPC_FUNC_PROLOGUE();
    // r3=PHANDLE, r4=Access, r5=POBJECT_ATTRIBUTES, r6=PIOSB, r10=CreateDisposition
    uint32_t hptr = ctx.r3.u32, iosb = ctx.r6.u32;

    std::string xbox = fileio_read_path(ctx.r5.u32);
    std::string host = fileio_translate(xbox);
    note_shad_open(xbox);
    if (s_fileio_logged < 64) {
        dbg_ram("[NtCreateFile] '%s' -> '%s'\n", xbox.c_str(), host.c_str());
 s_fileio_logged++;
    }

    if (hptr) PPC_STORE_U32(hptr, 0xFFFFFFFFu);  // X_INVALID_HANDLE_VALUE
    if (iosb) { PPC_STORE_U32(iosb, 0xC000000Fu); PPC_STORE_U32(iosb + 4, 0); }
    ctx.r3.u32 = 0xC000000Fu;
    if (host.empty()) return;

    // Save-content paths: real NT create semantics (dispositions, truncation, directories). Game data
    // keeps the open-only behaviour below, so no disposition can ever truncate a disc file.
    { std::string hc;
      if (content_translate(xbox, hc)) {
        uint32_t disp = ctx.r10.u32, opts = PPC_LOAD_U32(ctx.r1.u32 + 0x54);   // CreateOptions: 9th argument
        auto finish = [&](uint32_t status, uint32_t info, uint32_t handle) {
            ctx.r3.u32 = status;
            if (iosb) { PPC_STORE_U32(iosb, status); PPC_STORE_U32(iosb + 4, info); }
            if (hptr && handle) PPC_STORE_U32(hptr, handle);
            dbg_ram("[SAVE] NtCreateFile '%s' disp=%u opts=0x%X -> status=0x%08X info=%u handle=0x%X\n", xbox.c_str(), disp, opts, status, info, handle);
            if (handle) { std::lock_guard<std::mutex> lk(g_content_mtx); g_content_handles.insert(handle); }
        };
        DWORD attr = GetFileAttributesA(hc.c_str());
        bool exists = attr != INVALID_FILE_ATTRIBUTES;
        if (opts & 1) {   // FILE_DIRECTORY_FILE
            bool made = false;
            if (!exists) {
                if (disp == 1 || disp == 4) { finish(0xC0000034u, 0, 0); return; }   // OBJECT_NAME_NOT_FOUND
                if (!CreateDirectoryA(hc.c_str(), nullptr)) { finish(0xC000003Au, 0, 0); return; }   // OBJECT_PATH_NOT_FOUND
                made = true;
            } else if (disp == 2) { finish(0xC0000035u, 0, 0); return; }   // OBJECT_NAME_COLLISION
            HANDLE h = CreateFileA(hc.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (h == INVALID_HANDLE_VALUE) { finish(0xC0000022u, 0, 0); return; }   // ACCESS_DENIED
            finish(0, made ? 2u : 1u, kobj_new(h));
            return;
        }
        // NT dispositions: 0 SUPERSEDE, 1 OPEN, 2 CREATE, 3 OPEN_IF, 4 OVERWRITE, 5 OVERWRITE_IF.
        static const DWORD kWinDisp[6] = {CREATE_ALWAYS, OPEN_EXISTING, CREATE_NEW, OPEN_ALWAYS, TRUNCATE_EXISTING, CREATE_ALWAYS};
        if (disp > 5) { finish(0xC000000Du, 0, 0); return; }   // INVALID_PARAMETER
        if (!exists && (disp == 1 || disp == 4)) { finish(0xC0000034u, 0, 0); return; }
        if (exists && disp == 2) { finish(0xC0000035u, 0, 0); return; }
        HANDLE h = CreateFileA(hc.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, kWinDisp[disp], FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            h = CreateFileA(hc.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);   // read-only file
        if (h == INVALID_HANDLE_VALUE) { finish(GetLastError() == ERROR_PATH_NOT_FOUND ? 0xC000003Au : 0xC0000022u, 0, 0); return; }
        // IO_STATUS_BLOCK.Information: FILE_SUPERSEDED 0, FILE_OPENED 1, FILE_CREATED 2, FILE_OVERWRITTEN 3.
        uint32_t info = !exists ? 2u : (disp == 0 ? 0u : (disp == 4 || disp == 5) ? 3u : 1u);
        finish(0, info, kobj_new(h));
        return;
      } }

    bool create = (ctx.r10.u32 == 2 || ctx.r10.u32 == 3 || ctx.r10.u32 == 5);
    uint32_t gh  = fileio_open(host.c_str(), create);
    if (!gh) {
        static std::set<std::string> failed; if (failed.size() < 200 && failed.insert(xbox).second)
            dbg_ram("[NtCreateFile] FAILED '%s' (host '%s', disp=%u)\n", xbox.c_str(), host.c_str(), ctx.r10.u32);
        return;
    }

    if (hptr) PPC_STORE_U32(hptr, gh);
    if (iosb) { PPC_STORE_U32(iosb, 0); PPC_STORE_U32(iosb + 4, 1); }
    ctx.r3.u32 = 0;
    if (s_fileio_logged < 512) {
        dbg_ram("[NtCreateFile] opened handle=0x%X\n", gh);
 s_fileio_logged++;
    }
}

PPC_FUNC(__imp__NtOpenFile) {
    PPC_FUNC_PROLOGUE();
    // r3=PHANDLE, r4=Access, r5=POBJECT_ATTRIBUTES, r6=PIOSB, r7=Share, r8=Options
    uint32_t hptr = ctx.r3.u32, iosb = ctx.r6.u32;

    std::string xbox = fileio_read_path(ctx.r5.u32);
    std::string host = fileio_translate(xbox);
    note_shad_open(xbox);
    if (s_fileio_logged < 512) {
        dbg_ram("[NtOpenFile] '%s' -> '%s'\n", xbox.c_str(), host.c_str());
 s_fileio_logged++;
    }

    if (hptr) PPC_STORE_U32(hptr, 0xFFFFFFFFu);  // X_INVALID_HANDLE_VALUE
    if (iosb) { PPC_STORE_U32(iosb, 0xC000000Fu); PPC_STORE_U32(iosb + 4, 0); }
    ctx.r3.u32 = 0xC000000Fu;
    if (host.empty()) return;

    uint32_t gh = fileio_open(host.c_str(), false);
    if (!gh) { return; }

    if (hptr) PPC_STORE_U32(hptr, gh);
    if (iosb) { PPC_STORE_U32(iosb, 0); PPC_STORE_U32(iosb + 4, 1); }
    ctx.r3.u32 = 0;
    if (s_fileio_logged < 512) {
        dbg_ram("[NtOpenFile] opened handle=0x%X\n", gh);
 s_fileio_logged++;
    }
}

PPC_FUNC(__imp__NtReadFile) {
    PPC_FUNC_PROLOGUE();
    // r3=handle, r4=Event, r5=APC, r6=APCctx, r7=PIOSB,
    // r8=Buffer, r9=Length, r10=PLARGE_INTEGER ByteOffset
    { static std::atomic<uint32_t> _rn{0}; uint32_t c=++_rn;
      if (c<=40) dbg_ram("[NtReadFile] call#%u handle=0x%08X len=0x%X buf=0x%08X\n", c, ctx.r3.u32, ctx.r9.u32, ctx.r8.u32); }
    uint32_t handle  = ctx.r3.u32;
    uint32_t iosb    = ctx.r7.u32;
    uint32_t buf_ptr = ctx.r8.u32;
    uint32_t length  = ctx.r9.u32;
    uint32_t off_ptr = ctx.r10.u32;
    auto fail = [&](uint32_t st) {
        ctx.r3.u32 = st;
        if (iosb) { PPC_STORE_U32(iosb, st); PPC_STORE_U32(iosb + 4, 0); }
    };

    HANDLE h = kobj_get(handle);
    if (!h || h == INVALID_HANDLE_VALUE) {
        uint64_t off = (off_ptr && off_ptr != 0xFFFFFFFFu)
                     ? (((uint64_t)PPC_LOAD_U32(off_ptr) << 32) | PPC_LOAD_U32(off_ptr+4)) : 0;
        static int _bad=0; if (++_bad <= 40) {
            dbg_ram("[BADREAD] handle=0x%X len=0x%X off=0x%llX caller(lr)=0x%08X\n",
                   handle, length, (unsigned long long)off, (uint32_t)ctx.lr); }
        fail(0xC0000008u); return;
    }
    if (!buf_ptr || !length) { fail(0); return; }

    bool     has_off = (off_ptr && off_ptr != 0xFFFFFFFFu);
    uint64_t offset  = 0;
    if (has_off) {
        // LARGE_INTEGER: high 32 at +0, low 32 at +4 (big-endian 64-bit)
        offset = ((uint64_t)PPC_LOAD_U32(off_ptr + 0) << 32)
               |  (uint64_t)PPC_LOAD_U32(off_ptr + 4);
    }

    // Read through the per-handle read-ahead cache (64 KB refills) so the game's
    // 1-byte fgetc-style reads don't each hit a syscall.
    uint32_t bytes_read = host_file_read(handle, lsw_host(buf_ptr), length, offset, has_off);
    { bool content; { std::lock_guard<std::mutex> lk(g_content_mtx); content = g_content_handles.count(handle) != 0; }
      if (content) dbg_ram("[SAVE] NtReadFile handle=0x%X off=%s0x%llX len=0x%X -> read 0x%X into 0x%08X (first dwords %08X %08X %08X %08X)\n",
                           handle, has_off ? "" : "cur+", (unsigned long long)offset, length, bytes_read, buf_ptr,
                           PPC_LOAD_U32(buf_ptr), PPC_LOAD_U32(buf_ptr + 4), PPC_LOAD_U32(buf_ptr + 8), PPC_LOAD_U32(buf_ptr + 12)); }

    ctx.r3.u32 = (bytes_read > 0) ? 0u : 0xC0000011u;  // 0 or STATUS_END_OF_FILE
    if (iosb) { PPC_STORE_U32(iosb, ctx.r3.u32); PPC_STORE_U32(iosb + 4, bytes_read); }
}

PPC_FUNC(__imp__NtWriteFile) {
    PPC_FUNC_PROLOGUE();
    uint32_t handle  = ctx.r3.u32;
    uint32_t iosb    = ctx.r7.u32;
    uint32_t buf_ptr = ctx.r8.u32;
    uint32_t length  = ctx.r9.u32;
    uint32_t off_ptr = ctx.r10.u32;
    HANDLE h = kobj_get(handle);
    if (!h || !buf_ptr || !length) { ctx.r3.u32 = 0xC0000008u; return; }
    // Write at ByteOffset (r10; null or -1/-2 = the current position) and keep the read-ahead cache
    // honest: the tracked position advances and cached bytes are dropped (saves are read back on load).
    // The old version ignored the offset and left a stale read cache.
    bool has_off = off_ptr >= 0x80000000u && off_ptr < 0x94000000u;
    uint64_t pos = has_off ? (((uint64_t)PPC_LOAD_U32(off_ptr) << 32) | PPC_LOAD_U32(off_ptr + 4)) : 0;
    if (pos >= 0xFFFFFFFFFFFFFFFEull) has_off = false;
    DWORD written = 0; BOOL ok;
    {
        std::lock_guard<std::mutex> lk(g_rah_mutex);
        FileRAH* const e = rah_get(handle);
        h = e ? kobj_get(handle) : nullptr;
        if (!h) { ctx.r3.u32 = 0xC0000008u; return; }   // closed by another thread meanwhile
        FileRAH& r = *e;
        if (!has_off) pos = r.cur;
        LARGE_INTEGER li; li.QuadPart = (LONGLONG)pos;
        ok = SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && WriteFile(h, lsw_host(buf_ptr), length, &written, nullptr);
        r.cur = pos + written; r.cache_len = 0;
    }
    ctx.r3.u32 = ok ? 0u : 0xC0000185u;   // STATUS_IO_DEVICE_ERROR
    if (iosb) { PPC_STORE_U32(iosb, ctx.r3.u32); PPC_STORE_U32(iosb + 4, written); }
    { bool content; { std::lock_guard<std::mutex> lk(g_content_mtx); content = g_content_handles.count(handle) != 0; }
      if (content) dbg_ram("[SAVE] NtWriteFile handle=0x%X off=0x%llX len=0x%X -> wrote 0x%X ok=%d\n", handle, (unsigned long long)pos, length, written, ok ? 1 : 0);
      else dbg_ram("[NtWriteFile] handle=0x%X off=0x%llX len=0x%X -> wrote 0x%X ok=%d lr=0x%08X\n", handle, (unsigned long long)pos, length, written, ok ? 1 : 0, (uint32_t)ctx.lr); }
}

PPC_FUNC(__imp__NtQueryInformationFile) {
    PPC_FUNC_PROLOGUE();
    // r3=handle, r4=PIOSB, r5=FileInformation, r6=Length, r7=FileInformationClass
    uint32_t handle     = ctx.r3.u32;
    uint32_t iosb       = ctx.r4.u32;
    uint32_t info_ptr   = ctx.r5.u32;
    uint32_t info_len   = ctx.r6.u32;
    uint32_t info_class = ctx.r7.u32;
    ctx.r3.u32 = 0xC0000008u;
    if (iosb) PPC_STORE_U32(iosb, 0xC0000008u);

    HANDLE h = kobj_get(handle);
    { static std::atomic<uint32_t> _qn{0}; uint32_t c=++_qn;
      if (c<=30) dbg_ram("[NtQueryInfoFile] call#%u handle=0x%08X class=%u valid=%d\n", c, handle, info_class, h?1:0); }
    if (!h) return;

    // Creation / last access / last write / change times (FILETIME, same 1601 epoch on Xbox) at
    // info_ptr + 0/8/16/24 as big-endian 64-bit: classes 4 and 34 start with them. They were zeros,
    // so a save's timestamp (shown on the Load Game screen) came out as a 1601 date.
    auto put_times = [&](uint32_t p) {
        FILETIME c{}, a{}, w{};
        GetFileTime(h, &c, &a, &w);
        const FILETIME t4[4] = {c, a, w, w};
        for (int i = 0; i < 4; ++i) PPC_STORE_U64(p + i * 8, (uint64_t(t4[i].dwHighDateTime) << 32) | t4[i].dwLowDateTime);
    };
    if (info_class == 5 && info_ptr && info_len >= 22) {
        // FileStandardInformation: AllocationSize(8)+EndOfFile(8)+Links(4)+Del(1)+Dir(1)
        LARGE_INTEGER fsz = {}; GetFileSizeEx(h, &fsz);
        uint64_t sz = (uint64_t)fsz.QuadPart;
        // Write as big-endian 64-bit (high 32 at +0, low 32 at +4)
        PPC_STORE_U32(info_ptr +  0, (uint32_t)(sz >> 32));
        PPC_STORE_U32(info_ptr +  4, (uint32_t)(sz & 0xFFFFFFFF));
        PPC_STORE_U32(info_ptr +  8, (uint32_t)(sz >> 32));
        PPC_STORE_U32(info_ptr + 12, (uint32_t)(sz & 0xFFFFFFFF));
        PPC_STORE_U32(info_ptr + 16, 1);
        PPC_STORE_U8 (info_ptr + 20, 0);
        PPC_STORE_U8 (info_ptr + 21, 0);
        ctx.r3.u32 = 0;
        if (iosb) { PPC_STORE_U32(iosb, 0); PPC_STORE_U32(iosb + 4, 22); }
    } else if (info_class == 4 && info_ptr && info_len >= 40) {
        // FileBasicInformation: 4 timestamps + FileAttributes (+32)
        memset(lsw_host(info_ptr), 0, 40);
        put_times(info_ptr);
        PPC_STORE_U32(info_ptr + 32, 0x80);   // FILE_ATTRIBUTE_NORMAL
        ctx.r3.u32 = 0;
        if (iosb) { PPC_STORE_U32(iosb, 0); PPC_STORE_U32(iosb + 4, 40); }
    } else if ((info_class == 14 || info_class == 11) && info_ptr && info_len >= 8) {
        // XFilePositionInformation (Xbox class 14; old code wrongly used 11) — current
        // byte offset as big-endian 64-bit. Use the tracked FileRAH position (the OS
        // pointer isn't authoritative for our cached reads).
        uint64_t p = 0; host_file_tell(handle, &p);
        PPC_STORE_U32(info_ptr + 0, (uint32_t)(p >> 32));
        PPC_STORE_U32(info_ptr + 4, (uint32_t)(p & 0xFFFFFFFF));
        ctx.r3.u32 = 0;
        if (iosb) { PPC_STORE_U32(iosb, 0); PPC_STORE_U32(iosb + 4, 8); }
    } else if (info_class == 34 && info_ptr && info_len >= 56) {
        // FileNetworkOpenInformation (34): times(4x8) + AllocationSize(8) + EndOfFile(8) +
        // Attributes(4). The game uses this to get a file's SIZE in one call; the old stub
        // erroring out here was why GAME.DAT etc. opened but were never read.
        LARGE_INTEGER fsz = {}; GetFileSizeEx(h, &fsz);
        uint64_t sz = (uint64_t)fsz.QuadPart;
        put_times(info_ptr);                                               // 4 timestamps
        PPC_STORE_U32(info_ptr + 32, (uint32_t)(sz >> 32));               // AllocationSize
        PPC_STORE_U32(info_ptr + 36, (uint32_t)(sz & 0xFFFFFFFF));
        PPC_STORE_U32(info_ptr + 40, (uint32_t)(sz >> 32));               // EndOfFile (size)
        PPC_STORE_U32(info_ptr + 44, (uint32_t)(sz & 0xFFFFFFFF));
        PPC_STORE_U32(info_ptr + 48, 0x80);                              // FILE_ATTRIBUTE_NORMAL
        ctx.r3.u32 = 0;
        if (iosb) { PPC_STORE_U32(iosb, 0); PPC_STORE_U32(iosb + 4, 56); }
    } else {
        ctx.r3.u32 = 0xC0000010u;  // STATUS_INVALID_INFO_CLASS
    }
}

PPC_FUNC(__imp__NtQueryVolumeInformationFile) {
    PPC_FUNC_PROLOGUE();
    ctx.r3.u32 = 0;
    // Return zeroed buffer — game mostly ignores volume info
    if (ctx.r5.u32 && ctx.r6.u32 && ctx.r6.u32 <= 256)
        memset(lsw_host(ctx.r5.u32), 0, ctx.r6.u32);
}

PPC_FUNC(__imp__NtQueryFullAttributesFile) {
    PPC_FUNC_PROLOGUE();
    // r3=POBJECT_ATTRIBUTES, r4=PFILE_NETWORK_OPEN_INFORMATION (56 bytes)
    std::string xbox = fileio_read_path(ctx.r3.u32);
    std::string host = fileio_translate(xbox);
    if (s_fileio_logged < 512) {
        dbg_ram("[NtQueryFullAttribs] '%s' -> '%s'\n", xbox.c_str(), host.c_str());
 s_fileio_logged++;
    }
    ctx.r3.u32 = 0xC000000Fu;
    if (host.empty()) return;
    DWORD attr = GetFileAttributesA(host.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return;
    // FILE_NETWORK_OPEN_INFORMATION: 4 timestamps, AllocationSize (+32), EndOfFile (+40), FileAttributes (+48)
    if (ctx.r4.u32) {
        uint32_t p = ctx.r4.u32;
        memset(lsw_host(p), 0, 56);
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (GetFileAttributesExA(host.c_str(), GetFileExInfoStandard, &fa)) {
            const FILETIME t4[4] = {fa.ftCreationTime, fa.ftLastAccessTime, fa.ftLastWriteTime, fa.ftLastWriteTime};
            for (int i = 0; i < 4; ++i) PPC_STORE_U64(p + i * 8, (uint64_t(t4[i].dwHighDateTime) << 32) | t4[i].dwLowDateTime);
            uint64_t sz = (uint64_t(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
            PPC_STORE_U64(p + 32, sz); PPC_STORE_U64(p + 40, sz);
        }
        PPC_STORE_U32(p + 48, (attr & FILE_ATTRIBUTE_DIRECTORY) ? 0x10u : 0x20u);
    }
    ctx.r3.u32 = 0;
}

// Handle out-pointers of the kernel object creators: any guest address the fold maps (0x80000000-0xDFFFFFFF). The
// old bound 0x94000000 dropped handles written to stacks in the physical views (the main thread's stack is at
// 0xA111xxxx): the voice engine's CreateEvent read handle 0 and failed, and with it the network library (two-Switch
// test 2026-10-15). LSWTCS_KOBJOUT=0 restores the old bound.
static bool kout_ok(uint32_t p) {
    static const uint32_t hi = [] { const char* e = getenv("LSWTCS_KOBJOUT"); return (e && e[0] == '0') ? 0x94000000u : 0xE0000000u; }();
    return p >= 0x80000000u && p < hi;
}
// NtDuplicateObject(handle r3, out_handle* r4, options r5): the old stub succeeded without writing the new handle.
// The duplicate is the same handle value (kobj handles are not reference counted; the voice engine duplicates the
// current-thread pseudo handle). LSWTCS_KOBJOUT=0: old behaviour.
PPC_FUNC(__imp__NtDuplicateObject) {
    PPC_FUNC_PROLOGUE();
    static const bool on = [] { const char* e = getenv("LSWTCS_KOBJOUT"); return !(e && e[0] == '0'); }();
    if (on && kout_ok(ctx.r4.u32)) PPC_STORE_U32(ctx.r4.u32, ctx.r3.u32);
    ctx.r3.u32 = 0;
}

// ── Blocking waits (LSWTCS_BLOCKWAIT, default ON; =0 = old cooperative polling) ─────────────────
// A guest thread whose wait is not satisfied leaves the scheduler rotation and blocks on the host
// (real time) instead of polling at every turn. SCHEDPROF showed ~9 waiting threads splitting the
// single run slot evenly (~47 us turns, ~20k OS context switches/s), leaving the loader ~12% of
// wall time. Guest dispatcher objects (KEVENT etc. in guest memory) have no host object: waiters
// sleep on a condition variable that KeSetEvent/KePulseEvent/KeReleaseSemaphore notify, re-checking
// every 1 ms for objects signalled by direct guest stores.
static int blockwait_on() { static int v = -1; if (v < 0) { const char* e = getenv("LSWTCS_BLOCKWAIT"); v = (e && e[0] == '0') ? 0 : 1; } return v; }
static std::mutex              g_kw_mtx;
static std::condition_variable g_kw_cv;
static uint64_t                g_kw_gen = 0;
static void kw_notify() {
    if (!blockwait_on()) return;
    { std::lock_guard<std::mutex> lk(g_kw_mtx); ++g_kw_gen; }
    g_kw_cv.notify_all();
}
// Off the rotation, wait until `ready()` (a racy read-only peek) is true or `ms` elapse. The caller
// re-checks and acquires after the turn is back.
template <typename F> static void kw_block(F ready, uint32_t ms) {
    GilYield y;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    std::unique_lock<std::mutex> lk(g_kw_mtx);
    while (!ready()) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        uint64_t gen = g_kw_gen;
        auto step = std::min<std::chrono::steady_clock::duration>(deadline - now, std::chrono::milliseconds(1));
        g_kw_cv.wait_for(lk, step, [&] { return g_kw_gen != gen; });
    }
}
// Guest relative timeout (LARGE_INTEGER*, 100 ns, negative = relative) -> ms; nullptr = infinite.
static uint32_t guest_timeout_ms(uint8_t* base, uint32_t p, uint32_t infinite_ms) {
    if (p < 0x80000000u || p >= 0xC0000000u) return infinite_ms;
    int64_t t = (int64_t)PPC_LOAD_U64(p);
    if (t == 0) return 0;
    if (t < 0) { uint64_t ms = uint64_t(-t) / 10000u; return ms ? uint32_t(std::min<uint64_t>(ms, 0x7FFFFFFF)) : 1u; }
    return 1;   // absolute times: treat as 'soon'
}

// ── Sync ──────────────────────────────────────────────────────────────────────
// The 360 kernel object-creation ABI is (PHANDLE r3, POBJECT_ATTRIBUTES r4, args r5, r6…).
// These stubs originally read the args one register too high (r6/r7), which made
// NtCreateSemaphore(initial=r5,max=r6) call CreateSemaphore(initial=<max>, max=<garbage r7>)
// — failing outright for the streaming workers' semaphores (returned handle 0, so their
// waits fell through and releases went nowhere). LSWTCS_SYNCABI=0 restores the old registers.
static bool lswtcs_syncabi() {
    static int v = -1;
    if (v < 0) { const char* e = getenv("LSWTCS_SYNCABI"); v = (!e || e[0] != '0') ? 1 : 0; }
    return v != 0;
}
PPC_FUNC(__imp__NtCreateEvent) {
    PPC_FUNC_PROLOGUE();
    // r3=*handle_out, r4=objattr, r5=EventType(0=Notification/manual-reset, 1=Sync/auto-reset), r6=InitialState
    // Switch: replace CreateEvent with nn::os::EventType init
    bool manual, initial;
    if (lswtcs_syncabi()) { manual = (ctx.r5.u32 == 0); initial = (ctx.r6.u32 != 0); }
    else                  { manual = (ctx.r6.u32 == 0); initial = (ctx.r7.u32 != 0); }
    HANDLE h = CreateEvent(nullptr, manual, initial, nullptr);
    if (!h) { ctx.r3.u32 = 0xC0000001u; return; }
    uint32_t id = kobj_new(h);
    if (kout_ok(ctx.r3.u32)) PPC_STORE_U32(ctx.r3.u32, id);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtSetEvent) {
    PPC_FUNC_PROLOGUE();
    HANDLE h = kobj_get(ctx.r3.u32);
    if (h) SetEvent(h);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtClearEvent) {
    PPC_FUNC_PROLOGUE();
    HANDLE h = kobj_get(ctx.r3.u32);
    if (h) ResetEvent(h);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtWaitForSingleObjectEx) {
    PPC_FUNC_PROLOGUE();
    // r3=handle, r6=*timeout (int64 100ns; negative=relative from now)
    // Switch: replace with nn::os::WaitEvent / svcWaitSynchronization
    HANDLE h = kobj_get(ctx.r3.u32);
    if (h) {
        DWORD ms = INFINITE;
        if (ctx.r6.u32 >= 0x80000000u && ctx.r6.u32 < 0x94000000u) {
            int64_t t = (int64_t)PPC_LOAD_U64(ctx.r6.u32);
            if (t == 0) ms = 0;
            else if (t < 0) { uint64_t rel = (uint64_t)(-t); ms = (DWORD)(rel / 10000u); if (!ms) ms = 1; }
        }
        if (gil_on() && blockwait_on()) {
            if (ms != 0 && WaitForSingleObject(h, 0) != WAIT_OBJECT_0) { GilYield y; WaitForSingleObject(h, ms); }
        } else if (gil_on()) {
            // Cooperative wait: POLL the host object non-blocking (WAIT 0) and yield the turn between
            // checks. The poll consumes the signal when ready (auto-reset/semaphore semantics preserved),
            // but we NEVER host-block → the wait's RETURN point is determined by the round-robin (guest
            // signaling order), not host timing → build-stable determinism. budget caps a never-signaled
            // INFINITE wait (a guest deadlock) so debug runs stay bounded. (Switch: real svcWait.)
            int budget = (ms == 0) ? 1 : (ms == INFINITE ? 100000 : (int)ms * 4 + 4);
            for (int i = 0; i < budget; i++) {
                if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) break;
                if (ms == 0) break;
                sched_yield_turn();
            }
        } else {
            GilYield y;   // (no GIL) release during the host block
            WaitForSingleObject(h, ms);
        }
    }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtWaitForMultipleObjectsEx) {
    PPC_FUNC_PROLOGUE();
    // r3=count, r4=*handles_array, r5=wait_type(0=all,1=any), r8=*timeout
    // Switch: replace with svcWaitSynchronizationN
    uint32_t count = ctx.r3.u32;
    if (!count || count > 64 || !ctx.r4.u32) { ctx.r3.u32 = 0; return; }
    HANDLE hs[64]; DWORD valid = 0;
    for (uint32_t i = 0; i < count; i++) {
        HANDLE h = kobj_get(PPC_LOAD_U32(ctx.r4.u32 + i * 4));
        if (h) hs[valid++] = h;
    }
    if (valid) {
        DWORD ms = INFINITE;
        if (ctx.r8.u32 >= 0x80000000u && ctx.r8.u32 < 0x94000000u) {
            int64_t t = (int64_t)PPC_LOAD_U64(ctx.r8.u32);
            if (t == 0) ms = 0;
            else if (t < 0) { uint64_t rel = (uint64_t)(-t); ms = (DWORD)(rel / 10000u); if (!ms) ms = 1; }
        }
        if (gil_on() && blockwait_on()) {
            BOOL all = (ctx.r5.u32 == 0);
            if (ms != 0 && WaitForMultipleObjects(valid, hs, all, 0) == WAIT_TIMEOUT) { GilYield y; WaitForMultipleObjects(valid, hs, all, ms); }
        } else if (gil_on()) {
            // Cooperative poll (see NtWaitForSingleObjectEx) — non-blocking WaitForMultipleObjects(0)
            // + round-robin yield, so the return point is guest-signaling-ordered, not host-timed.
            BOOL all = (ctx.r5.u32 == 0);
            int budget = (ms == 0) ? 1 : (ms == INFINITE ? 100000 : (int)ms * 4 + 4);
            for (int i = 0; i < budget; i++) {
                if (WaitForMultipleObjects(valid, hs, all, 0) != WAIT_TIMEOUT) break;
                if (ms == 0) break;
                sched_yield_turn();
            }
        } else {
            GilYield y;
            WaitForMultipleObjects(valid, hs, ctx.r5.u32 == 0, ms);
        }
    }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtCreateSemaphore) {
    PPC_FUNC_PROLOGUE();
    // r3=*handle_out, r4=objattr, r5=initial_count, r6=max_count
    // Switch: replace with nn::os::SemaphoreType
    LONG init = (LONG)(lswtcs_syncabi() ? ctx.r5.u32 : ctx.r6.u32);
    uint32_t maxr = lswtcs_syncabi() ? ctx.r6.u32 : ctx.r7.u32;
    LONG maxc = maxr ? (LONG)maxr : 0x7FFFFFFF;
    if (maxc < init) maxc = init ? init : 1;
    HANDLE h = CreateSemaphore(nullptr, init, maxc, nullptr);
    if (!h) { ctx.r3.u32 = 0xC0000001u; return; }
    uint32_t id = kobj_new(h);
    if (kout_ok(ctx.r3.u32)) PPC_STORE_U32(ctx.r3.u32, id);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtReleaseSemaphore) {
    PPC_FUNC_PROLOGUE();
    // r3=handle, r4=release_count, r5=*prev_count
    HANDLE h = kobj_get(ctx.r3.u32);
    if (h) {
        LONG prev = 0;
        ReleaseSemaphore(h, ctx.r4.u32 ? (LONG)ctx.r4.u32 : 1, &prev);
        if (ctx.r5.u32 >= 0x80000000u && ctx.r5.u32 < 0x94000000u) PPC_STORE_U32(ctx.r5.u32, (uint32_t)prev);
    }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtCreateMutant) {
    PPC_FUNC_PROLOGUE();
    // r3=*handle_out, r4=objattr, r5=initial_owner
    // Switch: replace with nn::os::MutexType
    uint32_t owner = lswtcs_syncabi() ? ctx.r5.u32 : ctx.r6.u32;
    HANDLE h = CreateMutex(nullptr, owner ? TRUE : FALSE, nullptr);
    if (!h) { ctx.r3.u32 = 0xC0000001u; return; }
    uint32_t id = kobj_new(h);
    if (kout_ok(ctx.r3.u32)) PPC_STORE_U32(ctx.r3.u32, id);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtReleaseMutant) {
    PPC_FUNC_PROLOGUE();
    HANDLE h = kobj_get(ctx.r3.u32);
    if (h) ReleaseMutex(h);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtCancelTimer) {
    PPC_FUNC_PROLOGUE();
    HANDLE h = kobj_get(ctx.r3.u32);
    if (h) CancelWaitableTimer(h);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtCreateTimer) {
    PPC_FUNC_PROLOGUE();
    // r3=*handle_out, r4=objattr, r5=timer_type(0=SyncTimer/auto-reset, 1=NotifTimer/manual-reset)
    // Switch: replace with nn::os::TimerEventType
    uint32_t ttype = lswtcs_syncabi() ? ctx.r5.u32 : ctx.r6.u32;
    HANDLE h = CreateWaitableTimer(nullptr, ttype != 0, nullptr);
    if (!h) { ctx.r3.u32 = 0xC0000001u; return; }
    uint32_t id = kobj_new(h);
    if (kout_ok(ctx.r3.u32)) PPC_STORE_U32(ctx.r3.u32, id);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtSetTimerEx) {
    PPC_FUNC_PROLOGUE();
    // r3=handle, r4=*due_time (LARGE_INTEGER 100ns), r7=period_ms
    HANDLE h = kobj_get(ctx.r3.u32);
    if (h && ctx.r4.u32 >= 0x80000000u && ctx.r4.u32 < 0x94000000u) {
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)(int64_t)PPC_LOAD_U64(ctx.r4.u32);
        SetWaitableTimer(h, &li, (LONG)ctx.r7.u32, nullptr, nullptr, FALSE);
    }
    ctx.r3.u32 = 0;
}
// Guest-pointer range for the event/wait functions below: 0x80000000-0xBFFFFFFF. The physical
// views (0xA0000000+) are valid memory; host-created guest threads (e.g. the XAudio render-driver
// client) have stacks there, and their wait arrays/events used to be rejected (instant 258).
PPC_FUNC(__imp__KeSetEvent) {
    PPC_FUNC_PROLOGUE();
    // r3=*KEVENT (DISPATCHER_HEADER+...), r4=increment, r5=wait
    // SignalState is at +4 in DISPATCHER_HEADER (big-endian int32)
    uint32_t ptr = ctx.r3.u32;
    if (ptr >= 0x83212790u && ptr < 0x832127E0u) { static int n = 0; if (n++ < 60)   // DIAG: XAudio worker sync objects
        dbg_ram("[XAEV] set 0x%08X type=%u state=%d lr=0x%08X\n", ptr, PPC_LOAD_U8(ptr), (int32_t)PPC_LOAD_U32(ptr + 4), (uint32_t)ctx.lr); }
    if (ptr >= 0x80000000u && ptr < 0xC0000000u)
        PPC_STORE_U32(ptr + 4, 1);
    kw_notify();
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__KePulseEvent) {
    PPC_FUNC_PROLOGUE();
    uint32_t ptr = ctx.r3.u32;
    if (ptr >= 0x80000000u && ptr < 0xC0000000u) {
        PPC_STORE_U32(ptr + 4, 1);
        PPC_STORE_U32(ptr + 4, 0);
    }
    kw_notify();
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__KeWaitForSingleObject) {
    PPC_FUNC_PROLOGUE();
    // r3=*KEVENT, r4=reason, r5=wait_mode, r6=alertable, r7=*timeout
    // Poll SignalState (+4) up to 16ms (one 60Hz frame period).
    // Returns 0 (WAIT_OBJECT_0) if signaled, 258 (STATUS_TIMEOUT) if not.
    // Returning 258 is essential: sub_822D2AB0 (worker) only calls VdSwap when
    // KeWaitForSingleObject returns STATUS_TIMEOUT (258), not when it returns 0.
    uint32_t ptr = ctx.r3.u32;
    bool signaled = false;
    if (ptr >= 0x80000000u && ptr < 0xC0000000u) {
        if (gil_on() && blockwait_on()) {
            signaled = PPC_LOAD_U32(ptr + 4) != 0;
            if (!signaled) {
                uint32_t ms = std::min<uint32_t>(16u, guest_timeout_ms(base, ctx.r7.u32, 16u));
                if (ms) kw_block([&] { return PPC_LOAD_U32(ptr + 4) != 0; }, ms);
                signaled = PPC_LOAD_U32(ptr + 4) != 0;
            }
        } else if (gil_on()) {
            // Cooperative poll: at OUR turn check the flag; if unset, hand the turn to other
            // guest threads (which set +4) and retry. No host Sleep → deterministic boundary.
            for (int i = 0; i < 32; i++) {
                if (PPC_LOAD_U32(ptr + 4) != 0) { signaled = true; break; }
                sched_yield_turn();
            }
        } else {
            GilYield y;   // (no GIL) release during the poll so the signaling thread can set +4
            for (int i = 0; i < 16; i++) {
                if (PPC_LOAD_U32(ptr + 4) != 0) { signaled = true; break; }
                Sleep(1);
            }
        }
        if (signaled && PPC_LOAD_U8(ptr) == 1)  // SynchronizationEvent: auto-reset
            PPC_STORE_U32(ptr + 4, 0);
    }
    if (signaled && ptr >= 0x83212790u && ptr < 0x832127E0u) { static int n = 0; if (n++ < 60)
        dbg_ram("[XAEV] wait1 0x%08X -> signaled lr=0x%08X\n", ptr, (uint32_t)ctx.lr); }
    ctx.r3.u32 = signaled ? 0u : 258u;
}
// Acquire a signaled dispatcher object (DISPATCHER_HEADER: +0 type u8, +4 SignalState be32).
// Types: 0 NotificationEvent (stays set), 1 SynchronizationEvent (auto-reset), 2 Mutant and
// 5 Semaphore (count-down), 8/9 timers (9 = synchronization, auto-reset).
static bool kobj_is_signaled(uint8_t* base, uint32_t o) { return (int32_t)PPC_LOAD_U32(o + 4) > 0; }
static void kobj_acquire(uint8_t* base, uint32_t o) {
    uint8_t type = PPC_LOAD_U8(o);
    if (type == 1 || type == 9) PPC_STORE_U32(o + 4, 0);
    else if (type == 2 || type == 5) PPC_STORE_U32(o + 4, PPC_LOAD_U32(o + 4) - 1);
}
PPC_FUNC(__imp__KeWaitForMultipleObjects) {
    PPC_FUNC_PROLOGUE();
    // r3=Count, r4=Object[] (guest ptrs), r5=WaitType (0=WaitAll, 1=WaitAny), r6=reason,
    // r7=mode, r8=alertable, r9=*timeout (0=infinite), r10=WaitBlockArray.
    // Was a stub returning 0 ("object 0 signaled") instantly. The NuSound stream workers
    // (sub_82359118, waiting via sub_827D8CD0 on {frame event, command event}) map index 0 to
    // the audio-feed path and index 1 to the command processor sub_82358F48 — so the command
    // index was never reported, queued commands (e.g. 11 "stop" cmds) were never processed,
    // and NuSoundKillAllAudioWaitEx spun forever. Same cooperative-poll policy as
    // KeWaitForSingleObject: poll at our turn, yield between polls, return STATUS_TIMEOUT
    // (258) after a bounded number of polls (callers loop). LSWTCS_KEWAITMULTI=0 = old stub.
    static int on = -1;
    if (on < 0) { const char* e = getenv("LSWTCS_KEWAITMULTI"); on = (e && e[0] == '0') ? 0 : 1; }
    if (!on) { ctx.r3.u32 = 0; return; }
    uint32_t count = ctx.r3.u32, arr = ctx.r4.u32;
    bool wait_all = (ctx.r5.u32 == 0);
    uint32_t tptr = ctx.r9.u32;
    bool poll_once = false;
    if (tptr >= 0x80000000u && tptr < 0xC0000000u && (int64_t)PPC_LOAD_U64(tptr) == 0) poll_once = true;
    if (count == 0 || count > 64 || arr < 0x80000000u || arr >= 0xC0000000u) { ctx.r3.u32 = 258u; return; }
    uint32_t objs[64];
    for (uint32_t i = 0; i < count; ++i) objs[i] = PPC_LOAD_U32(arr + i * 4);
    { static int n = 0; if (++n <= 12 || (n % 20000) == 0) {
        char b[256]; int k = snprintf(b, sizeof b, "[KWAITM] #%d count=%u all=%d lr=0x%08X:", n, count, wait_all, (uint32_t)ctx.lr);
        for (uint32_t i = 0; i < count && i < 4 && k < 220; ++i) {
            uint32_t o = objs[i];
            bool v = o >= 0x80000000u && o < 0xC0000000u;
            k += snprintf(b + k, sizeof b - k, " [%u]=0x%08X t=%u s=%d", i, o, v ? PPC_LOAD_U8(o) : 0xFF, v ? (int32_t)PPC_LOAD_U32(o + 4) : -999);
        }
        dbg_ram("%s\n", b); } }
    auto valid = [](uint32_t o) { return o >= 0x80000000u && o < 0xC0000000u; };
    if (gil_on() && blockwait_on()) {
        auto try_take = [&]() -> int {
            if (wait_all) {
                for (uint32_t i = 0; i < count; ++i) if (!valid(objs[i]) || !kobj_is_signaled(base, objs[i])) return -1;
                for (uint32_t i = 0; i < count; ++i) kobj_acquire(base, objs[i]);
                return 0;
            }
            for (uint32_t i = 0; i < count; ++i)
                if (valid(objs[i]) && kobj_is_signaled(base, objs[i])) { kobj_acquire(base, objs[i]); return int(i); }
            return -1;
        };
        auto peek = [&]() -> bool {
            if (wait_all) { for (uint32_t i = 0; i < count; ++i) if (!valid(objs[i]) || !kobj_is_signaled(base, objs[i])) return false; return true; }
            for (uint32_t i = 0; i < count; ++i) if (valid(objs[i]) && kobj_is_signaled(base, objs[i])) return true;
            return false;
        };
        int r = try_take();
        if (r < 0 && !poll_once) {
            uint32_t ms = std::min<uint32_t>(16u, guest_timeout_ms(base, tptr, 16u));
            if (ms) kw_block(peek, ms);
            r = try_take();
        }
        if (objs[0] >= 0x83212790u && objs[0] < 0x832127E0u) { static int n = 0; static uint32_t tos = 0;
            if (r < 0) ++tos; else if (n++ < 60)
                dbg_ram("[XAEV] waitN [0]=0x%08X(t=%u s=%d) -> %d after %u timeouts lr=0x%08X\n", objs[0], PPC_LOAD_U8(objs[0]), (int32_t)PPC_LOAD_U32(objs[0] + 4), r, tos, (uint32_t)ctx.lr);
            if (r < 0 && (tos % 500) == 1) dbg_ram("[XAEV] waitN [0]=0x%08X t=%u s=%d [1]=0x%08X t=%u s=%d still waiting (%u timeouts)\n",
                objs[0], PPC_LOAD_U8(objs[0]), (int32_t)PPC_LOAD_U32(objs[0] + 4), objs[1], PPC_LOAD_U8(objs[1]), (int32_t)PPC_LOAD_U32(objs[1] + 4), tos); }
        ctx.r3.u32 = r < 0 ? 258u : uint32_t(r);
        return;
    }
    const int polls = poll_once ? 1 : 32;
    for (int p = 0; p < polls; ++p) {
        if (wait_all) {
            bool all = true;
            for (uint32_t i = 0; i < count; ++i) if (!valid(objs[i]) || !kobj_is_signaled(base, objs[i])) { all = false; break; }
            if (all) { for (uint32_t i = 0; i < count; ++i) kobj_acquire(base, objs[i]); ctx.r3.u32 = 0; return; }
        } else {
            for (uint32_t i = 0; i < count; ++i)
                if (valid(objs[i]) && kobj_is_signaled(base, objs[i])) { kobj_acquire(base, objs[i]); ctx.r3.u32 = i; return; }
        }
        if (p + 1 < polls) {
            if (gil_on()) sched_yield_turn();
            else { GilYield y; Sleep(1); }
        }
    }
    ctx.r3.u32 = 258u;   // STATUS_TIMEOUT
}
PPC_FUNC(__imp__KeInsertQueueApc)           { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeQuerySystemTime) {
    PPC_FUNC_PROLOGUE();
    // Write current system time as 100-ns intervals since Jan 1 1601 (FILETIME format)
    uint64_t t;
    if (vclock_on()) {
        // Virtual ms (×10000 = 100-ns units) on top of a base: the real date/time at launch, so the
        // guest calendar is right (it picks standard vs daylight time from it for the Load Game save
        // timestamps; the old fixed 2012-12 base meant standard time all year). Still advances with
        // guest progress only within a run. LSWTCS_FIXEDEPOCH=1: the old constant base.
        static const uint64_t epoch = [] {
            const char* e = getenv("LSWTCS_FIXEDEPOCH");
            if (e && e[0] == '1') return 130000000000000000ULL;
            FILETIME ft; GetSystemTimeAsFileTime(&ft);
            return (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - lswtcs_now_ms() * 10000ULL;
        }();
        t = epoch + lswtcs_now_ms() * 10000ULL;
    } else {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    }
    if (ctx.r3.u32) PPC_STORE_U64(ctx.r3.u32, t);
}

// ── Threading ─────────────────────────────────────────────────────────────────
// Stub: write a fake handle so callers see success, but no thread actually runs.
static uint32_t g_fake_handle_counter = 0x0000C0DE;
PPC_FUNC(__imp__ExCreateThread) {
    PPC_FUNC_PROLOGUE();
    // r3=*handle_out, r4=stack_size, r5=*thread_id, r6=api_startup(ignored), r7=entry, r8=arg, r9=flags
    // flags: 1=CREATE_SUSPENDED (need KeResumeThread before thread runs)
    // Switch: replace std::thread + Windows resume_ev with nn::os::CreateThread
    uint32_t handle_ptr = ctx.r3.u32;
    uint32_t stack_size = ctx.r4.u32;
    uint32_t api_startup= ctx.r6.u32;   // XapiThreadStartup wrapper (per-thread CRT/TLS init)
    uint32_t entry      = ctx.r7.u32;
    uint32_t arg        = ctx.r8.u32;
    uint32_t flags      = ctx.r9.u32;

    uint32_t fake_handle = ++g_fake_handle_counter;
    if (handle_ptr >= 0x82000000u && kout_ok(handle_ptr))
        PPC_STORE_U32(handle_ptr, fake_handle);

    dbg_ram("[ExCreateThread] entry=0x%08X arg=0x%08X apiStartup=0x%08X flags=0x%X -> handle=0x%08X lr=0x%08X\n",
           entry, arg, api_startup, flags, fake_handle, (uint32_t)ctx.lr);

    // DIAGNOSTIC (LSWTCS_NOTHREADS): don't actually spawn worker threads — return a valid
    // handle so the game believes the thread was created, but it never runs. Tests whether
    // the run-to-run non-determinism is caused by host-thread races. If the game becomes
    // deterministic (or at least the parser stage is consistently reached), threading is the
    // root. The game may hang waiting on a worker; that's fine for a bounded diagnostic run.
    { static int _nt=-1; if(_nt<0){ const char* e=getenv("LSWTCS_NOTHREADS"); _nt=(e&&e[0]!='0')?1:0; }
      if(_nt){ dbg_ram("[ExCreateThread] NOTHREADS: not spawning entry=0x%08X\n", entry); ctx.r3.u32=0; return; } }


    if (entry) {
        // Guest stack: use requested size, clamp to [16KB, 256KB]
        uint32_t gs = (stack_size >= 0x4000 && stack_size <= 0x40000) ? stack_size : 0x40000;
        uint32_t stack_base = g_phys_alloc(gs);
        uint32_t sp = stack_base ? ((stack_base + gs - 0x100u) & ~0xFu) : 0u;

        // Minimal PCR: 4KB block, r13+268 = CPU_ID for interrupt callback mask
        uint32_t pcr = g_phys_alloc(0x1000);
        if (pcr) {
            memset(lsw_host(pcr), 0, 0x1000);
            uint8_t cpu_id;
            { std::lock_guard<std::mutex> lk(g_thread_mutex); cpu_id = g_next_cpu_id++; if (g_next_cpu_id > 5) g_next_cpu_id = 1; }
            // Creation flags bits 24-31 = hardware-thread affinity mask (Xenia: lowest set bit is the
            // thread's processor). XAudio pins its worker (sub_827DB318, flags 0x10000001 = CPU 4) and
            // rendezvous-spins in sub_827D9378 on the byte for [PCR+268]; with a round-robin id the
            // worker marked the wrong byte and spun forever (boot deadlock). LSWTCS_AFFINITY=0 = old.
            { static int aff = -1; if (aff < 0) { const char* e = getenv("LSWTCS_AFFINITY"); aff = (e && e[0] == '0') ? 0 : 1; }
              uint32_t mask = (flags >> 24) & 0x3Fu;
              if (aff && mask) cpu_id = (uint8_t)__builtin_ctz(mask); }
            PPC_STORE_U8(pcr + 268, cpu_id);
            // PCR+256 (offset 0x100) = pointer to KPRCB placed at PCR+0x200.
            // sub_822AFB88 reads: r9 = PPC_LOAD_U32(r13+256); tick = PPC_LOAD_U32(r9+88).
            // Without this, r9=0 → tick always 0 → timing check never expires → infinite spin.
            PPC_STORE_U32(pcr + 256, pcr + 0x200);
            // Seed KPRCB+88 with current wall-clock time in Xbox 360 tick units (10 MHz).
            // 1ms * 10000 ticks/ms = 10000 ticks; large initial value ensures first
            // sub_822AFB88 call sees delta = current - stored_timestamp >> 5000 → returns 0.
            PPC_STORE_U32(pcr + 0x200 + 88, (uint32_t)(lswtcs_now_ms() * 10000ULL));
            lswtcs_register_kprcb(pcr + 0x200);   // quantum advances this tick (sub_822AFB88 timeout)
        }

        GuestThread* gt = new GuestThread();
        gt->sched_id    = g_sched_next_id++;   // deterministic id (main thread assigns in order)
        gt->entry       = entry;
        if (gt->sched_id >= 0 && gt->sched_id < LSW_SCHED_MAX) g_sp_entry[gt->sched_id] = entry;
        if (entry == 0x827DB318u) sched_mark_prio(gt->sched_id);   // XAudio render thread (LSWTCS_AUDIOPRIO)
        gt->arg         = arg;
        gt->api_startup = api_startup;
#ifndef PPC_CONFIG_NON_ARGUMENT_AS_LOCAL  // r2 is a per-function local in locals mode (TOC unused)
        gt->toc         = ctx.r2.u32;
#else
        gt->toc         = 0;
#endif
        gt->stack_ptr = sp;
        gt->pcr_addr  = pcr;
        gt->resume_ev = CreateEvent(nullptr, FALSE, FALSE, nullptr);

        { std::lock_guard<std::mutex> lk(g_thread_mutex); g_thread_map[fake_handle] = gt; }

        gt->host_thread = std::thread(guest_thread_body, gt);
        gt->host_thread.detach();

        if (!(flags & 1u)) {
            SetEvent(gt->resume_ev);          // start immediately if not suspended
            sched_add_slot(gt->sched_id);     // deterministic: join rotation at THIS guest point
        }
    }

    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__ExTerminateThread)          { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__KeGetCurrentProcessType)    { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 1; }
PPC_FUNC(__imp__KeResumeThread) {
    PPC_FUNC_PROLOGUE();
    // r3=handle — signal the thread's resume event so it begins executing
    GuestThread* gt = nullptr;
    { std::lock_guard<std::mutex> lk(g_thread_mutex); auto it = g_thread_map.find(ctx.r3.u32); if (it != g_thread_map.end()) gt = it->second; }
    if (gt) { SetEvent(gt->resume_ev); sched_add_slot(gt->sched_id); dbg_ram("[KeResumeThread] handle=0x%08X\n", ctx.r3.u32); }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__KeSuspendThread)            { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeSetAffinityThread)        { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeSetDisableBoostThread)    { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeSetBasePriorityThread)    { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }

// ── HAL ───────────────────────────────────────────────────────────────────────
PPC_FUNC(__imp__HalReturnToFirmware) {
    PPC_FUNC_PROLOGUE();
    printf("[EXIT] HalReturnToFirmware called! r3=0x%08X lr=0x%08X r4=0x%08X\n", ctx.r3.u32, (uint32_t)ctx.lr, ctx.r4.u32); fflush(stdout);
    exit(0);
}
PPC_FUNC(__imp__HalGetTickCount) {
    PPC_FUNC_PROLOGUE();
    // Returns milliseconds since game start, matching Xbox 360 HalGetTickCount semantics.
    static uint64_t start_ms = lswtcs_now_ms();
    ctx.r3.u32 = (uint32_t)(lswtcs_now_ms() - start_ms);
}

// ── Rtl ───────────────────────────────────────────────────────────────────────
PPC_FUNC(__imp__RtlImageXexHeaderField)     { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__RtlInitAnsiString) {
    PPC_FUNC_PROLOGUE();
    // r3=PANSI_STRING, r4=PCSZ (null-terminated source, or 0)
    uint32_t str_ptr = ctx.r3.u32, src_ptr = ctx.r4.u32;
    if (!str_ptr) return;
    if (!src_ptr) {
        PPC_STORE_U16(str_ptr + 0, 0);
        PPC_STORE_U16(str_ptr + 2, 0);
        PPC_STORE_U32(str_ptr + 4, 0);
        return;
    }
    uint32_t len = 0;
    while (PPC_LOAD_U8(src_ptr + len)) len++;
    PPC_STORE_U16(str_ptr + 0, (uint16_t)len);
    PPC_STORE_U16(str_ptr + 2, (uint16_t)(len + 1));
    PPC_STORE_U32(str_ptr + 4, src_ptr);
}
PPC_FUNC(__imp__RtlNtStatusToDosError)      { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
// RtlTimeToTimeFields(PLARGE_INTEGER time r3, PTIME_FIELDS out r4). Xbox FILETIME = 100 ns since
// 1601 like Windows. TIME_FIELDS = u16 Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday
// (big-endian). The empty stub left the caller's stack garbage in place: the Load Game preview showed
// the save's date as 65535/33575/65535 and its time as 27328:00.
PPC_FUNC(__imp__RtlTimeToTimeFields) {
    PPC_FUNC_PROLOGUE();
    uint32_t tp = ctx.r3.u32, out = ctx.r4.u32;
    if (tp < 0x80000000u || tp >= 0xC0000000u || out < 0x80000000u || out >= 0xC0000000u) return;
    uint64_t t = PPC_LOAD_U64(tp);
    FILETIME ft; ft.dwLowDateTime = uint32_t(t); ft.dwHighDateTime = uint32_t(t >> 32);
    SYSTEMTIME st{};
    if (!FileTimeToSystemTime(&ft, &st)) st = SYSTEMTIME{1601, 1, 1, 1, 0, 0, 0, 0};   // wYear, wMonth, wDayOfWeek, wDay, ...
    const uint16_t f[8] = {st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, st.wDayOfWeek};
    for (int i = 0; i < 8; ++i) PPC_STORE_U16(out + i * 2, f[i]);
}
PPC_FUNC(__imp__RtlUnicodeToMultiByteN)     { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__RtlUnwind)                  { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__RtlMultiByteToUnicodeN)     { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }

// Silent XAM-family stubs log their first 4 calls with lr, so a flow that depends on one shows up.
#define LSW_XSTUB_LOG() do { static int _xs = 0; if (_xs < 4) { _xs++; dbg_ram("[XSTUB] %s #%d lr=0x%08X r3=0x%X r4=0x%X r5=0x%08X r6=0x%08X\n", __func__, _xs, (uint32_t)ctx.lr, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32); \
    if (_xs == 1) { printf("[XSTUB] %s lr=0x%08X r3=0x%X r4=0x%X r5=0x%08X\n", __func__, (uint32_t)ctx.lr, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32); fflush(stdout); } } } while (0)
// ── XAM ───────────────────────────────────────────────────────────────────────
// XamVoiceCreate(unk r3, unk r4, voice* r5): the voice engine calls it when a session is hosted. Online mode
// answers as Xenia does (no voice device: handle 0, ACCESS_DENIED) instead of success without a handle.
PPC_FUNC(__imp__XamVoiceCreate) {
    PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG();
    static const bool net = [] { const char* e = getenv("LSWTCS_NET"); return e && atoi(e) >= 1; }();
    if (!net) { ctx.r3.u32 = 0; return; }
    if (ctx.r5.u32 >= 0x80000000u && ctx.r5.u32 < 0xE0000000u) PPC_STORE_U32(ctx.r5.u32, 0);
    ctx.r3.u32 = 5;   // ERROR_ACCESS_DENIED
}
PPC_FUNC(__imp__XamVoiceClose)              { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__XamVoiceSubmitPacket)       { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamVoiceHeadsetPresent)     { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
// ── XNotify listeners (Xenia xam_notify.cc, xnotifylistener.cc, kernel_state.cc) ──────────────
// Each listener is a real waitable handle (manual-reset event, signalled while its queue is
// non-empty) with its own queue; broadcasts go to every listener whose mask covers the id's
// area ((id >> 25) & 0x3F). Startup notifications match Xenia RegisterNotifyListener.
// System UI (XamShow*UI) posts XN_SYS_UI 1 on open and 0 ~100 ms after close.
// LSWTCS_NOTIFY_OLD=1 restores the old handle-0 / two-stage boot sequence.
struct LswNotification { uint32_t id, param; uint64_t due_ms; };
struct LswListener { uint32_t handle; uint64_t mask; std::deque<LswNotification> q; };
static std::mutex               g_notify_mutex;
static std::vector<LswListener> g_listeners;
static bool g_notified_startup = false, g_notified_live = false;
static bool notify_old() { static int v = -1; if (v < 0) { const char* e = getenv("LSWTCS_NOTIFY_OLD"); v = (e && e[0] == '1') ? 1 : 0; } return v != 0; }
static void notify_enqueue_locked(LswListener& l, uint32_t id, uint32_t param, uint64_t due_ms) {
    if (!(l.mask & (1ull << ((id >> 25) & 0x3F)))) return;
    l.q.push_back({id, param, due_ms});
    if (HANDLE h = kobj_get(l.handle)) SetEvent(h);
}
static void notify_broadcast(uint32_t id, uint32_t param, uint32_t delay_ms = 0) {
    uint64_t due = delay_ms ? lswtcs_now_ms() + delay_ms : 0;
    std::lock_guard<std::mutex> lk(g_notify_mutex);
    for (auto& l : g_listeners) notify_enqueue_locked(l, id, param, due);
    dbg_ram("[XNOTIFY] broadcast id=0x%08X param=%u delay=%ums listeners=%zu\n", id, param, delay_ms, g_listeners.size());
}
PPC_FUNC(__imp__XamNotifyCreateListener)    {
    PPC_FUNC_PROLOGUE();
    uint64_t mask = ctx.r3.u64;
    if (notify_old()) {
        static int n = 0; if (n < 8) { n++;
            dbg_ram("[XAM] XamNotifyCreateListener mask=0x%08X%08X -> handle 0\n", (uint32_t)(mask >> 32), (uint32_t)mask); }
        ctx.r3.u32 = 0;
        return;
    }
    uint32_t h = kobj_new(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    {
        std::lock_guard<std::mutex> lk(g_notify_mutex);
        g_listeners.push_back({h, mask, {}});
        LswListener& l = g_listeners.back();
        if (!g_notified_startup && (mask & 1)) {           // kXNotifySystem
            g_notified_startup = true;
            notify_enqueue_locked(l, 0x00000009u, 0, 0);   // XN_SYS_UI, IsUIActive() = 0
            notify_enqueue_locked(l, 0x0000000Au, 1, 0);   // XN_SYS_SIGNINCHANGED, user 0
        }
        if (!g_notified_live && (mask & 2)) {              // kXNotifyLive
            g_notified_live = true;
            notify_enqueue_locked(l, 0x02000001u, 0x001510F1u, 0);  // LIVE_CONNECTIONCHANGED: LOGON_DISCONNECTED
            notify_enqueue_locked(l, 0x02000003u, 0, 0);            // LIVE_LINK_STATE_CHANGED
        }
    }
    dbg_ram("[XAM] XamNotifyCreateListener mask=0x%08X%08X -> handle 0x%08X\n", (uint32_t)(mask >> 32), (uint32_t)mask, h);
    ctx.r3.u32 = h;
}
// XNotifyGetNext(hListener r3, match_id r4, pdwId r5, pParam r6) -> 1 if dequeued.
// match_id != 0 dequeues only that id. Notifications with a future due time stay queued.
PPC_FUNC(__imp__XNotifyGetNext) {
    PPC_FUNC_PROLOGUE();
    static std::atomic<uint32_t> calls{0};
    uint32_t n = ++calls;
    if (n <= 8 || n % 2000 == 0)
        dbg_ram("[XAM] XNotifyGetNext #%u hListener=0x%X filter=0x%08X id*=0x%08X param*=0x%08X\n",
                n, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
    if (!notify_old()) {
        uint32_t id_ptr = ctx.r5.u32, param_ptr = ctx.r6.u32, match = ctx.r4.u32;
        bool id_ok = id_ptr >= 0x80000000u && id_ptr < 0x94000000u;
        bool param_ok = param_ptr >= 0x80000000u && param_ptr < 0x94000000u;
        if (param_ok) PPC_STORE_U32(param_ptr, 0);
        if (!id_ok) { ctx.r3.u32 = 0; return; }
        PPC_STORE_U32(id_ptr, 0);
        bool got = false; uint32_t id = 0, param = 0;
        {
            std::lock_guard<std::mutex> lk(g_notify_mutex);
            for (auto& l : g_listeners) {
                if (l.handle != ctx.r3.u32) continue;
                uint64_t now = lswtcs_now_ms();
                for (auto it = l.q.begin(); it != l.q.end(); ++it) {
                    if (it->due_ms > now) continue;
                    if (match && it->id != match) continue;
                    got = true; id = it->id; param = it->param;
                    l.q.erase(it);
                    break;
                }
                if (l.q.empty()) if (HANDLE h = kobj_get(l.handle)) ResetEvent(h);
                break;
            }
        }
        if (got) {
            PPC_STORE_U32(id_ptr, id);
            if (param_ok) PPC_STORE_U32(param_ptr, param);
            dbg_ram("[XAM] XNotifyGetNext h=0x%08X delivered id=0x%08X param=0x%X (match=0x%X)\n", ctx.r3.u32, id, param, match);
        }
        ctx.r3.u32 = got ? 1u : 0u;
        return;
    }
    static int stage = 0;
    uint32_t deliver_id = 0, deliver_param = 0;
    uint32_t filter = ctx.r4.u32;
    if (stage == 0)      { deliver_id = 0x0000000Au; deliver_param = 1; }  // XN_SYS_SIGNINCHANGED, user0
    else if (stage == 1) { deliver_id = 0x00000009u; deliver_param = 0; }  // XN_SYS_UI closed
    if (deliver_id && (filter == 0 || filter == deliver_id)) {
        stage++;
        if (ctx.r5.u32 >= 0x80000000u) PPC_STORE_U32(ctx.r5.u32, deliver_id);
        if (ctx.r6.u32 >= 0x80000000u) PPC_STORE_U32(ctx.r6.u32, deliver_param);
        dbg_ram("[XAM] XNotifyGetNext delivered id=0x%08X param=%u (stage %d)\n", deliver_id, deliver_param, stage);
        ctx.r3.u32 = 1;
        return;
    }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XamLoaderTerminateTitle)    { PPC_FUNC_PROLOGUE(); printf("[EXIT] XamLoaderTerminateTitle called! lr=0x%08X\n",(uint32_t)ctx.lr); fflush(stdout); exit(0); }

// ── XMsg ──────────────────────────────────────────────────────────────────────
// XMsgStartIORequest(App r3, Message r4, XOVERLAPPED* r5, Buffer r6, cbBuffer r7).
// The old stub returned 0 (success) but never COMPLETED the overlapped — on real XAM the
// result is written into the XOVERLAPPED (+0 result, +4 length, +12 hEvent signaled) later.
// A title that polls overlapped.result for != ERROR_IO_INCOMPLETE waits FOREVER on the old
// stub — the prime suspect class for the post-mount frontend park. Complete it inline.
// Network layer (lsw_net.inc, included at the end of this file): XGI session / XLiveBase messages in online mode.
static bool lsw_net_xmsg(uint32_t app, uint32_t msg, uint32_t buf, uint32_t len, uint32_t* result);
static uint64_t lsw_net_user_xuid(uint32_t user);
static uint32_t xam_ovl_return(uint8_t* base, uint32_t ovl, uint32_t result, uint32_t length);
static void xmsg_complete_overlapped(uint8_t* base, uint32_t ovl, const char* who) {
    if (ovl < 0x80000000u || ovl >= 0x94000000u) return;
    uint32_t ev = PPC_LOAD_U32(ovl + 12);
    PPC_STORE_U32(ovl + 0, 0);   // InternalLow  = result 0 (success)
    PPC_STORE_U32(ovl + 4, 0);   // InternalHigh = length 0
    PPC_STORE_U32(ovl + 24, 0);  // dwExtendedError = 0
    bool signaled = false;
    if (ev) { HANDLE h = kobj_get(ev); if (h) { SetEvent(h); signaled = true; } }
    static int n = 0; if (n < 12) { n++;
        dbg_ram("[XAM] %s completed ovl=0x%08X (hEvent=0x%08X signaled=%d)\n", who, ovl, ev, (int)signaled); }
}
// Guest thread last error (KTHREAD = [PCR r13 + 256], LastWin32ErrorCode at +352; the game's GetLastError is
// sub_822A3938). XAM's XMsg calls without an overlapped leave their result there, and the SDK wrappers read it:
// XSessionJoinLocal (sub_829F4080) turned a stale error (183 from a CreateEvent) into FUNCTION_FAILED, so the
// network library deleted every session it hosted and the game showed "load failed" (Switch, 2026-10-15).
static void guest_set_last_error(PPCContext& ctx, uint8_t* base, uint32_t err) {
    const uint32_t pcr = ctx.r13.u32;
    if (pcr < 0x80000000u || pcr >= 0xE0000000u || PPC_LOAD_U32(pcr + 336) != 0) return;
    const uint32_t kt = PPC_LOAD_U32(pcr + 256);
    if (kt >= 0x80000000u && kt < 0xE0000000u) PPC_STORE_U32(kt + 352, err);
}
PPC_FUNC(__imp__XMsgStartIORequest) {
    PPC_FUNC_PROLOGUE();
    static int n = 0; if (n < 12) { n++;
        dbg_ram("[XAM] XMsgStartIORequest app=0x%X msg=0x%08X ovl=0x%08X buf=0x%08X len=%u\n",
                ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32); }
    if (ctx.r3.u32 == 0xFB && ctx.r5.u32 >= 0x80000000u && ctx.r5.u32 < 0xE0000000u) {   // DIAG: XOVERLAPPED of session calls
        static int m = 0; if (m++ < 32) { printf("[XMSGOVL] msg=%08X ovl=%08X event=%08X routine=%08X context=%08X lr=%08X\n",
            ctx.r4.u32, ctx.r5.u32, PPC_LOAD_U32(ctx.r5.u32 + 12), PPC_LOAD_U32(ctx.r5.u32 + 16), PPC_LOAD_U32(ctx.r5.u32 + 20), (uint32_t)ctx.lr); fflush(stdout); }
    }
    uint32_t res;
    if (lsw_net_xmsg(ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, ctx.r7.u32, &res)) {
        if (res == 0x001510F0u) res = 0;   // S_LOGON_CONNECTION_ESTABLISHED is a success
        if (!ctx.r5.u32) guest_set_last_error(ctx, base, res);
        ctx.r3.u32 = xam_ovl_return(base, ctx.r5.u32, res, 0); return;
    }
    if (!ctx.r5.u32) guest_set_last_error(ctx, base, 0);
    xmsg_complete_overlapped(base, ctx.r5.u32, "XMsgStartIORequest");
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XMsgCancelIORequest)        { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }

// Env flag read once per call site (the PM4 walker tests diagnostics flags per packet / per draw;
// a raw getenv there cost real time every frame).
#define LSW_ENV_SET(name) ([] { static const bool v = getenv(name) != nullptr; return v; }())
// Trigger-file polls: at most one per 250 ms per call site. GetFileAttributesA is a filesystem query
// (~10-20 us) and the old count-based limits (every 16 / 256 / 1024 calls) still fired several times a
// frame on the walker and input paths (the sampling profile's ZwQueryAttributesFile).
#ifdef __SWITCH__
#define LSW_TRIGGER_MS 2000   // every poll is a stat() on the SD card = an fs IPC on core 0 (~8 triggers: 0.3 ms per frame at 250 ms)
#else
#define LSW_TRIGGER_MS 250
#endif
// The Switch looks for the files on a thread of its own (usb_link.cpp): a busy SD card held the CP thread for 50 ms.
#ifdef __SWITCH__
extern "C" int lsw_trigger_hint(const char* name);
#define LSW_TRIGGER_FILE(name) (lsw_trigger_hint(name) && GetFileAttributesA(name) != INVALID_FILE_ATTRIBUTES)
#else
#define LSW_TRIGGER_FILE(name) (GetFileAttributesA(name) != INVALID_FILE_ATTRIBUTES)
#endif
#define LSW_TRIGGER_DUE() ([] { static uint64_t next = 0; uint64_t now = GetTickCount64(); \
                                if (now < next) return false; next = now + LSW_TRIGGER_MS; return true; }())

// ── PM4 ring buffer parser ─────────────────────────────────────────────────────
// Reads big-endian dword at ring-buffer dword index (wraps).
static inline uint32_t rb_read(uint32_t dw_idx) {
    uint32_t rb_dwords = g_rb_size >> 2;
    uint32_t idx = dw_idx % rb_dwords;
    return __builtin_bswap32(*(const volatile uint32_t*)lsw_host(g_rb_base + idx * 4));
}

// Write a 32-bit value to a guest address (EOS fence completion).
static void gpu_shm_invalidate(uint32_t phys);
// Where a CP memory write (EVENT_WRITE / EVENT_WRITE_SHD / MEM_WRITE) may land. The 0xA0000000 physical view holds
// D3D's GET mirror block (fence word, phase word, ring GET): those writes were skipped while the walk was synchronous
// (the wait hooks below VdSwap modelled "GPU caught up" instead); the CP thread (LSWTCS_CPTHREAD=1) performs them, so
// the hooks can see a fence already passed and skip the wait.
static bool cp_active();
// A CP write address is a GPU *physical* address (Xenia: TranslatePhysical; D3D's mirror block is at physical
// 0x01000000, the ring GET write-back at 0x0100003C). Without the CP thread only the 0x8xxxxxxx form is written, as
// before (the wait hooks model the rest); with it every address is written, at its physical page.
static inline bool pm4_write_addr_ok(uint32_t wa) {
    if (cp_active()) return (wa & 0x1FFFFFFFu) >= 0x1000u;   // not the zero page
    return wa >= 0x80000000u && wa < 0xA0000000u;
}
static inline uint32_t pm4_write_ga(uint32_t wa) { return cp_active() ? (0x80000000u | (wa & 0x1FFFFFFFu)) : wa; }
extern uint32_t g_cp_mirror;              // D3D's GET mirror block (guest address), learnt by the wait hooks
extern uint64_t g_cp_mirror_hits[16];     // DIAG: CP writes into it, by dword offset
static inline void pm4_store32(uint32_t ga, uint32_t val) {
    gpu_shm_invalidate(ga & 0x1FFFFFFFu);
    if (g_cp_mirror && ((ga ^ g_cp_mirror) & 0x1FFFFFC0u) == 0) ++g_cp_mirror_hits[((ga & 0x1FFFFFFFu) >> 2) & 15];
    if (t_cp_thread) std::atomic_thread_fence(std::memory_order_seq_cst);   // another core reads this fence value
    *(volatile uint32_t*)lsw_host(ga) = __builtin_bswap32(val);
}
// GPU memory write as Xenia's command processor does it (EVENT_WRITE_SHD / MEM_WRITE): the low 2
// address bits are the endian swap applied to the (host-order) value, the rest is a physical
// address; addresses above 512 MB fall in the CP writeback window (WRITEBACK_START/SIZE, mapped at
// virtual 0x7F000000 + offset).
static uint32_t* pm4_regs();
static void pm4_gpu_write(uint32_t addr_endian, uint32_t value) {
    uint32_t e = addr_endian & 3, addr = addr_endian & ~3u, v = value;
    switch (e) {
        case 1: v = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu); break;   // k8in16
        case 2: v = __builtin_bswap32(v); break;                                    // k8in32
        case 3: v = (v << 16) | (v >> 16); break;                                   // k16in32
        default: break;
    }
    uint8_t* dst;
    if (addr > 0x1FFFFFFFu) {
        uint32_t wb_base = pm4_regs()[0x0A04], wb_size = pm4_regs()[0x0A05], off = addr - wb_base;
        if (wb_base == 0 || off >= wb_size) return;
        dst = g_base + 0x7F000000ull + off;
    } else {
        dst = g_base + 0x80000000ull + addr;
        gpu_shm_invalidate(addr);
    }
    memcpy(dst, &v, 4);   // host little-endian store of the swapped value (xe::store)
}

// Read big-endian dword from flat IB guest memory.
static inline uint32_t ib_read(uint32_t guest_base, uint32_t offset) {
    return __builtin_bswap32(*(const uint32_t*)lsw_host(guest_base + offset * 4));
}

// Forward-declared so pm4_process_ring can call it.
static PPCContext* g_interrupt_ctx = nullptr;
static void pm4_fire_interrupt(uint32_t cpu_mask);

// Process PM4 commands from a flat (non-circular) Indirect Buffer.
// phys_addr: GPU physical address; translate to guest by adding 0x80000000.
static void pm4_process_ib(uint32_t phys_addr, uint32_t dword_count, int depth = 0) {
    if (depth >= 4 || dword_count == 0 || dword_count > 0x10000u) return;
    uint32_t guest_base = phys_addr + 0x80000000u;
    if (guest_base < 0x80000000u || guest_base >= 0xA0000000u) return;

    static uint32_t s_ib_logged = 0;
    static uint32_t s_ib_interrupts = 0;
    uint32_t pos = 0;

    while (pos < dword_count) {
        uint32_t hdr  = ib_read(guest_base, pos);
        uint32_t type = hdr >> 30;

        if (type == 2) {
            pos++;
        } else if (type == 0) {
            uint32_t total = 1 + (hdr & 0x3FFF) + 1;
            if (pos + total > dword_count) break;
            pos += total;
        } else if (type == 3) {
            uint32_t body  = ((hdr >> 16) & 0x3FFF) + 1;
            uint32_t op    = (hdr >> 8) & 0xFF;
            uint32_t total = 1 + body;
            if (pos + total > dword_count) break;

            if (op == 0x64) {
                pos += total; break;

            } else if ((op == 0x46 || op == 0x58) && body >= 3) {
                uint32_t write_addr = ib_read(guest_base, pos + 2);
                uint32_t write_val  = ib_read(guest_base, pos + 3);
                if (pm4_write_addr_ok(write_addr)) {
                    pm4_store32(pm4_write_ga(write_addr), write_val);
                    if (s_ib_logged < 32) {
                        dbg_ram("[IB] %s [0x%08X]=0x%08X\n",
                               op == 0x46 ? "EVENT_WRITE" : "EVENT_WRITE_SHD",
                               write_addr, write_val);
 s_ib_logged++;
                    }
                }

            } else if (op == 0x3d && body >= 1) {
                uint32_t write_addr = ib_read(guest_base, pos + 1) & ~3u;
                uint32_t data_cnt   = body - 1;
                if (pm4_write_addr_ok(write_addr)) {
                    for (uint32_t i = 0; i < data_cnt; i++)
                        pm4_store32(pm4_write_ga(write_addr) + i * 4, ib_read(guest_base, pos + 2 + i));
                    if (s_ib_logged < 32) {
                        dbg_ram("[IB] MEM_WRITE [0x%08X] x%u dwords\n", write_addr, data_cnt);
 s_ib_logged++;
                    }
                }

            } else if (op == 0x54 && body >= 1) {
                uint32_t cpu_mask = ib_read(guest_base, pos + 1);
                s_ib_interrupts++;
                dbg_ram("[IB] INTERRUPT cpu_mask=0x%02X (total=%u) -- NOT fired from IB\n",
                       cpu_mask, s_ib_interrupts);

                // Do NOT call pm4_fire_interrupt from IBs: IB interrupts are
                // GPU CP-side signals that the ring buffer interrupt covers.

            } else if ((op == 0x3f || op == 0x37) && body >= 2) {
                uint32_t nested_addr = ib_read(guest_base, pos + 1);
                uint32_t nested_len  = ib_read(guest_base, pos + 2) & 0xFFFFF;
                if (s_ib_logged < 8) {
                    dbg_ram("[IB] nested IB addr=0x%08X len=%u\n", nested_addr, nested_len);
 s_ib_logged++;
                }
                pm4_process_ib(nested_addr, nested_len, depth + 1);
            }

            pos += total;
        } else {
            pos++;
        }
    }
}

// ── PM4 reconnaissance: dump-only IB walker ─────────────────────────────────────
// Walks an Indirect Buffer (and nested IBs) and logs the command-stream structure
// WITHOUT executing anything. Used to map out what draw/state commands the game
// emits per frame before building the D3D12 translation. Bounded by g_pm4_dump_budget.
static int      g_pm4_dump_budget = 0;   // dwords-of-logging budget; set per dumped frame
static uint32_t g_pm4_draw_count  = 0;   // draws seen in the current dump

static const char* pm4_op_name(uint32_t op) {
    switch (op) {
        case 0x22: return "DRAW_INDX";
        case 0x36: return "DRAW_INDX_2";
        case 0x21: return "REG_RMW";        // NOT a draw — register read-modify-write
        case 0x2D: return "SET_CONSTANT";
        case 0x2F: return "LOAD_ALU_CONSTANT";
        case 0x2E: return "LOAD_CONSTANT_CONTEXT";
        case 0x27: return "IM_LOAD";
        case 0x2B: return "IM_LOAD_IMMEDIATE";
        case 0x2C: return "IM_STORE";
        case 0x50: return "INVALIDATE_STATE";
        case 0x3B: return "SET_BIN_MASK_LO";
        case 0x37: return "INDIRECT_BUFFER_PFD";
        case 0x3F: return "INDIRECT_BUFFER";
        case 0x46: return "EVENT_WRITE";
        case 0x58: return "EVENT_WRITE_SHD";
        case 0x3D: return "MEM_WRITE";
        case 0x54: return "INTERRUPT";
        case 0x64: return "XE_SWAP";
        case 0x00: return "ME_INIT";
        case 0x10: return "NOP";
        case 0x12: return "WAIT_REG_MEM";
        case 0x6F: return "CONTEXT_UPDATE";
        default:   return "?";
    }
}

static void pm4_dump_ib(uint32_t phys_addr, uint32_t dword_count, int depth) {
    if (depth >= 4 || dword_count == 0 || dword_count > 0x10000u) return;
    uint32_t guest_base = phys_addr + 0x80000000u;
    if (guest_base < 0x80000000u || guest_base >= 0xA0000000u) return;

    uint32_t pos = 0;
    while (pos < dword_count) {
        uint32_t hdr  = ib_read(guest_base, pos);
        uint32_t type = hdr >> 30;

        if (type == 2) { pos++; continue; }

        if (type == 0) {
            uint32_t count = ((hdr >> 16) & 0x3FFF) + 1;   // body dwords (bits[29:16])
            uint32_t reg0  = hdr & 0x7FFF;                 // base register index
            if (g_pm4_dump_budget-- > 0)
                dbg_ram("[IBDUMP%d]   T0 reg=0x%04X x%u\n", depth, reg0, count);
            pos += 1 + count;
            continue;
        }

        if (type == 3) {
            uint32_t body  = ((hdr >> 16) & 0x3FFF) + 1;
            uint32_t op    = (hdr >> 8) & 0xFF;
            uint32_t total = 1 + body;
            if (pos + total > dword_count) break;

            if (op == 0x2D && body >= 1) {              // SET_CONSTANT
                uint32_t d1   = ib_read(guest_base, pos + 1);
                uint32_t ctype= (d1 >> 16) & 0xFF;      // 0=ALU,1=fetch,2=bool,3=loop,4=reg
                uint32_t coff = d1 & 0x7FF;
                if (g_pm4_dump_budget-- > 0)
                    dbg_ram("[IBDUMP%d]   SET_CONSTANT type=%u off=0x%X x%u\n",
                           depth, ctype, coff, body - 1);
            } else if (op == 0x22 || op == 0x36 || op == 0x21) {  // DRAW_*
                uint32_t init = ib_read(guest_base, pos + (op == 0x22 ? 2 : 1));
                uint32_t prim = init & 0x3F;
                uint32_t nidx = (init >> 16) & 0xFFFF;
                g_pm4_draw_count++;
                if (g_pm4_dump_budget-- > 0)
                    dbg_ram("[IBDUMP%d]   %s prim=%u num_indices=%u (init=0x%08X)\n",
                           depth, pm4_op_name(op), prim, nidx, init);
            } else if (op == 0x3F || op == 0x37) {       // nested IB
                uint32_t na = ib_read(guest_base, pos + 1);
                uint32_t nl = ib_read(guest_base, pos + 2) & 0xFFFFF;
                if (g_pm4_dump_budget-- > 0)
                    dbg_ram("[IBDUMP%d]   -> nested IB addr=0x%08X len=%u\n", depth, na, nl);
                pm4_dump_ib(na, nl, depth + 1);
            } else {
                if (g_pm4_dump_budget-- > 0)
                    dbg_ram("[IBDUMP%d]   T3 op=0x%02X %s x%u\n", depth, op, pm4_op_name(op), body);
                if (op == 0x64) { pos += total; break; }  // XE_SWAP
            }
            pos += total;
            continue;
        }
        pos++;  // type 1 / unknown
    }
}

// ── Read-only render-state model ────────────────────────────────────────────────
// Xenos register/constant file, dword-indexed. Updated by walking IBs READ-ONLY
// (Type-0 register writes + SET_CONSTANT). Never writes guest memory, so unlike
// fence-servicing (pm4_process_ib) it cannot trip the game's GPU-completion paths.
static uint32_t g_xe_regs_walk[0x6000] = {0};   // written by the walk (CP split: pass 1)
static uint32_t g_xe_regs_rec[0x6000] = {0};    // CP split: the record's replay of the walk's register-write journal (pass 2)
static uint32_t* g_xe_regs = g_xe_regs_walk;    // the register file of the pass that is running (both passes run on the CP thread)
static uint32_t* pm4_regs() { return g_xe_regs; }
uint32_t g_draw_mode_hist[8] = {0};   // histogram of RB_MODECONTROL mode at each DRAW
static uint32_t g_draw_total = 0;
static uint32_t g_resolve_total = 0;

// DIAG (2026-06-16): log the FIRST write to each render-state register (0x2000-0x23FF)
// during the IB walk, so we can tell whether the game ever sets MODECONTROL/COLOR_INFO
// in the command streams we process. If a register never appears in [REGSET], its setup
// is submitted via a stream we don't walk (system cmd buffer / device-init). Off unless
// LSWTCS_REGSET is set (cheap one-shot-per-register either way).
static uint8_t g_regset_seen[0x400] = {0};
static int g_imlog_left_fwd();
// DIAG: packet window. Opened when a rect-list draw (D3D clear) is recorded inside the imlog_now window,
// closed at the next quad-list draw; every packet the IB walker sees meanwhile is logged as [PKTWIN].
static int g_pktwin = 0;
static std::string g_pktwin_buf;     // buffered window; printed only if it ends in a 40-vertex quad list
static int g_pktwin_arm = 0;         // windows left to capture (file "pktwin_now" in the working dir arms 3)
// DIAG (LSWTCS_CWLOG=<index count>, e.g. 8055 = Yoda in Kashyyyk): the last packet that wrote each of the VS float
// constants c48..c63, and at every draw with that many indices the values of c51..c58 with their writers ([CWLOG],
// trace.log), logged when they change. For LOAD_ALU_CONSTANT the source dwords are re-read at the draw: "src now
// differs" = the game rewrote the constant memory between the walk's copy and the draw (Yoda spike 2026-10-12: the
// skinning shader's c53..c55 block arrives shifted by one register in glitched frames).
struct CwInfo { uint32_t op, src, index, size, ib_pos; };
static CwInfo g_cw_dw[1024];   // per dword of VS c0..c255 (regs 0x4000..0x43FF); op 0x100 = type-0 write, src = IB dword address
static bool g_cw_on = false;    // LSWTCS_CWLOG set
static inline void cw_note(uint32_t reg, uint32_t op, uint32_t src, uint32_t index, uint32_t size, uint32_t pos) {
    if (g_cw_on && reg >= 0x4000 && reg < 0x4400) g_cw_dw[reg - 0x4000] = {op, src, index, size, pos};
}
static inline void regset_note(uint32_t reg, uint32_t val) {
    // DIAG: writes to fetch slot 0 (regs 0x4800-0x4805) while the imlog_now window is open.
    if (reg >= 0x4800 && reg < 0x4806 && g_imlog_left_fwd() > 0) {
        static int n = 0; if (n++ < 300) { printf("[FETCH0] reg=0x%04X = 0x%08X\n", reg, val); fflush(stdout); }
    }
    if (reg >= 0x2000 && reg < 0x2400 && !g_regset_seen[reg - 0x2000]) {
        g_regset_seen[reg - 0x2000] = 1;
        dbg_ram("[REGSET] reg=0x%04X = 0x%08X (draws=%u)\n", reg, val, g_draw_total);
    }
}

// Does regset_note / pm4_reg_side_effect have anything to do for a register of this block? (Once every register of the
// block has been logged, no: the per-register loop was 3 % of the CP thread in a heavy level.)
static inline bool regs_need_hooks(uint32_t reg, uint32_t n) {
    const uint32_t end = reg + n;
    if (reg < 0x580 && end > 0x578) return true;
    if (reg < 0x4806 && end > 0x4800 && g_imlog_left_fwd() > 0) return true;
    for (uint32_t r = std::max(reg, 0x2000u), e = std::min(end, 0x2400u); r < e; ++r) if (!g_regset_seen[r - 0x2000]) return true;
    return false;
}
// Latest resolve target captured from a copy/resolve-mode draw, consumed by VdSwap
// to emulate the EDRAM→framebuffer resolve (currently: clear-color fill only).
static std::atomic<uint32_t> g_resolve_dest{0};    // guest phys of resolve destination
static std::atomic<uint32_t> g_resolve_clear{0};   // RB_COLOR_CLEAR at resolve time
static std::atomic<bool>     g_resolve_pending{false};

// Captured shader microcode loads. g_vs_addr/g_ps_addr are GUEST addresses.
static uint32_t g_vs_addr = 0, g_vs_size = 0, g_ps_addr = 0, g_ps_size = 0;
// Constant-block dirty bits since the last recorded draw (the parser sets them per register write, the record clears
// them): 1 VS float c0-255 (0x4000-0x43FF), 2 PS float (0x4400-0x47FF), 4 fetch (0x4800-0x48FF), 8 bool/loop
// (0x4900-0x49FF), 16 VS microcode (IM_LOAD), 32 PS microcode. A block whose bits are clear equals the previous
// draw's: the bridge skips packing it and the record reuses the arena copy without a compare (CP thread profile
// 2026-12-21: memcmp 10 % + pack_floats 4 % of its work).
static uint32_t g_cb_dirty = 0xFFu;
static inline void cb_mark_range(uint32_t reg, uint32_t n) {
    const uint32_t end = reg + n;
    if (end <= 0x4000u || reg >= 0x4A00u) return;
    if (reg < 0x4400u && end > 0x4000u) g_cb_dirty |= 1u;
    if (reg < 0x4800u && end > 0x4400u) g_cb_dirty |= 2u;
    if (reg < 0x4900u && end > 0x4800u) g_cb_dirty |= 4u;
    if (reg < 0x4A00u && end > 0x4900u) g_cb_dirty |= 8u;
}
// ── CP split (LSWTCS_CPSPLIT=1, with the CP thread): the walk and the record as two passes ───────────────────────────
// Pass 1, the walk: register writes go to the walk's register file AND into a journal; a draw packet resolves its
// shaders (the microcode as it is now), snapshots its vertex and index data (gpu_shm_track / copies) and queues a draw
// event; fences are written as before. So the guest's fence waits end after the walk and the copies alone, not after
// the record (shader modifications, constant packing, arena blocks: ~5 ms of a hub frame on the CP thread), and the
// guest's own frame is that much shorter. Pass 2, on the CP thread between kicks: replays the journal into a second
// register file and runs the unchanged record code from it, in order; the frame is published at the SWAP event. The
// walk may be at most one SWAP ahead of the record: at the second SWAP it runs pass 2 through the first one itself.
extern "C" __attribute__((weak)) int lsw_gpu_split_capable(void) { return 0; }   // gl_bridge.cc: 1
extern "C" __attribute__((weak)) void* lsw_gpu_resolve_shader(int, const uint32_t*, uint32_t) { return nullptr; }
extern "C" __attribute__((weak)) uint32_t lsw_gpu_vfetch_ranges(const uint32_t*, void*, uint32_t*, uint32_t*, uint32_t) { return 0; }
static bool cpsplit_on() {
    static int on = -1;
    if (on < 0) { const char* e = getenv("LSWTCS_CPSPLIT"); on = (e && e[0] == '1' && lsw_gpu_split_capable()) ? 1 : 0; }
    return on > 0;
}
// Register-write journal: header reg | n << 16, then the n values. A plain buffer instead of std::vector: ~16k appends a
// frame in a heavy level went through push_back + insert (episode 6 level 3, 2026-12-26: 5 % of the CP thread + its memcpy calls).
struct JrnBuf {
    uint32_t* d = nullptr; size_t n = 0, cap = 0;
    size_t size() const { return n; }
    size_t capacity() const { return cap; }
    uint32_t& operator[](size_t i) { return d[i]; }
    void set_capacity(size_t c) {   // keeps the content; c >= n
        uint32_t* p = static_cast<uint32_t*>(malloc(c * 4));
        if (!p) { printf("[CPSPLIT] no memory for a %zu KB register journal\n", c * 4 / 1024); fflush(stdout); throw std::bad_alloc(); }
        if (n) memcpy(p, d, n * 4);
        free(d); d = p; cap = c;
    }
    uint32_t* grow(size_t k) {      // k more dwords, uninitialised
        if (__builtin_expect(n + k > cap, 0)) set_capacity(std::max<size_t>(cap * 2, std::max<size_t>(n + k, 1u << 16)));
        uint32_t* p = d + n; n += k; return p;
    }
    void drop_front(size_t k) { if (k) { memmove(d, d + k, (n - k) * 4); n -= k; } }
};
static JrnBuf g_jr;
// n register values; the runs are mostly 4-40 dwords, so no call.
static inline void reg_copy(uint32_t* dst, const uint32_t* src, uint32_t n) {
    uint32_t i = 0;
#ifdef __SWITCH__
    for (; i + 4 <= n; i += 4) vst1q_u32(dst + i, vld1q_u32(src + i));
#endif
    for (; i < n; ++i) dst[i] = src[i];
}
static size_t g_jr_head = 0;              // replayed up to here
// Tile skipping: while the walk captures a tiled IB, the draw index at which it first writes each register (tile_skip_begin).
static uint16_t* g_tskip_fw = nullptr; static uint32_t g_tskip_pos = 0;   // 0xFFFF = not written; draw packets of this IB so far
static inline void bswap_copy(uint32_t* dst, const uint32_t* src, uint32_t n) {
    uint32_t i = 0;
#ifdef __SWITCH__
    for (; i + 4 <= n; i += 4) vst1q_u8(reinterpret_cast<uint8_t*>(dst + i), vrev32q_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(src + i))));
#endif
    for (; i < n; ++i) dst[i] = __builtin_bswap32(src[i]);
}
static inline void tskip_wrote(uint32_t reg, uint32_t n) {
    if (!g_tskip_fw) return;
    const uint16_t at = uint16_t(std::min<uint32_t>(g_tskip_pos, 0xFFFE));
    uint32_t i = reg; const uint32_t end = std::min(reg + n, 0x6004u);
#ifdef __SWITCH__
    const uint16x8_t v = vdupq_n_u16(at);     // positions only grow: "first" is the minimum
    for (; i + 8 <= end; i += 8) vst1q_u16(g_tskip_fw + i, vminq_u16(vld1q_u16(g_tskip_fw + i), v));
#endif
    for (; i < end; ++i) if (g_tskip_fw[i] == 0xFFFF) g_tskip_fw[i] = at;
}
static inline void jrn(uint32_t reg, uint32_t n) {
    if (reg < 0x6000u) tskip_wrote(reg, std::min(n, 0x6000u - reg));
    if (!cpsplit_on() || reg >= 0x6000u) return;
    if (reg + n > 0x6000u) n = 0x6000u - reg;
    if (!n) return;
    uint32_t* p = g_jr.grow(n + 1);
    p[0] = reg | (n << 16);
    reg_copy(p + 1, g_xe_regs + reg, n);
}
static inline void jrn1(uint32_t reg) { if (reg < 0x6000u) tskip_wrote(reg, 1); if (cpsplit_on() && reg < 0x6000u) { uint32_t* p = g_jr.grow(2); p[0] = reg | (1u << 16); p[1] = g_xe_regs[reg]; } }
static uint32_t g_im_gen[2] = {1, 1};         // microcode loads so far (VS, PS): cp_draw_pass1 keeps the resolved shader until the next
static inline void jrn_shader(int pixel) {   // pseudo registers 0x6000 (VS) / 0x6002 (PS): microcode address, size
    ++g_im_gen[pixel ? 1 : 0];
    tskip_wrote(0x6000u + (pixel ? 2u : 0u), 2);
    if (!cpsplit_on()) return;
    uint32_t* p = g_jr.grow(3);
    p[0] = (0x6000u + (pixel ? 2u : 0u)) | (2u << 16);
    p[1] = pixel ? g_ps_addr : g_vs_addr; p[2] = pixel ? g_ps_size : g_vs_size;
}
struct TileIbRec;
struct CpSplitEv {
    uint8_t kind;                 // 0 draw, 1 resolve, 2 swap, 3 tiled-IB repeat begins, 4 tiled-IB repeat ends
    uint8_t tskip;                // draw: 0 plain, 1 first run of a tiled IB (noted), 2 repeat (copy of tile 0's record), 3 repeat, recorded normally
    uint8_t edram_mode, rec1;     // rec1: pass 1 accepted the draw (a noted draw keeps its slot even when not); swap: frame advanced
    uint8_t ib_shm;               // the index buffer went through shared-memory residency at pass 1 (else: copied to g_side)
    uint32_t jend;                // journal position: replayed up to here before the event
    uint32_t initiator, dma_base, dma_size;
    uint32_t side_off, side_len;  // index bytes / resolve rectangle copied by pass 1 (g_side, 4-byte aligned)
    uint32_t first_range, range_count;   // the frame's ranges pass 1 snapshotted for the draw
    void* vs; void* ps;           // resolved shaders
    TileIbRec* trec;
    uint32_t swap_fb;
};
static std::vector<CpSplitEv> g_ev; static size_t g_ev_head = 0;
static std::vector<uint8_t> g_side;
static inline void side_align() { while (g_side.size() & 3) g_side.push_back(0); }
static uint32_t g_cp_walk_draws = 0;          // draw events queued in the frame the walk is in
// [FRAMEWATCH]: names what the walk is reading when one frame explodes. 2026-12-24: >32k draws and a 325 MB journal within
// 2 s, no SWAP published, bad_alloc on the CP thread (HANDOFF_2026-12-22_evening.md 2k). Logging only, nothing is dropped.
// Thresholds sit above the heaviest real frames (4-12k draws) and double after each report; no allocation in here.
struct FwIb { uint32_t addr, len, pos, wptr, draws, jr_kb; uint8_t depth, swap; };
static FwIb g_fw[512]; static uint64_t g_fw_n = 0, g_fw_frame0 = 0;   // the last 512 IBs / SWAPs; g_fw_frame0: first of this frame
static uint32_t g_fw_pos = 0, g_fw_w = 0, g_fw_steps = 0, g_fw_draw_next = 16000; static size_t g_fw_jr_next = size_t(16) << 20;
static inline void fw_note(uint32_t addr, uint32_t len, int depth, bool swap) {
    g_fw[g_fw_n++ & 511] = FwIb{addr, len, g_fw_pos, g_fw_w, g_cp_walk_draws, uint32_t(g_jr.size() >> 8), uint8_t(depth), uint8_t(swap)};
}
static void fw_report() {
    static int shown = 0;
    if (g_cp_walk_draws >= g_fw_draw_next) g_fw_draw_next *= 2;
    if (g_jr.size() >= g_fw_jr_next) g_fw_jr_next *= 2;
    if (++shown > 12) return;
    uint8_t* base = g_base;
    const uint64_t in_frame = g_fw_n - g_fw_frame0, have = std::min<uint64_t>(g_fw_n, 512), mine = std::min(in_frame, have);
    printf("[FRAMEWATCH] #%d: %u draws in one frame, journal %zu MB (%zu MB pending), events %zu pending | walk ring pos %u of %u, wptr at entry %u now %u, steps %u, rptr %u | %llu IBs since the SWAP\n",
           shown, g_cp_walk_draws, g_jr.size() >> 18, (g_jr.size() - std::min(g_jr_head, g_jr.size())) >> 18, g_ev.size() - g_ev_head,
           g_fw_pos, g_rb_size >> 2, g_fw_w, PPC_LOAD_U32(0x7FC80714u), g_fw_steps, g_rb_rptr_dwords, (unsigned long long)in_frame);
    static uint8_t seen[512]; memset(seen, 0, sizeof seen);   // the frame's IBs by address: a repeated one stands out
    int lines = 0;
    for (uint64_t i = g_fw_n - mine; i < g_fw_n && lines < 24; ++i) {
        const FwIb& a = g_fw[i & 511]; if (seen[i & 511] || a.swap) continue;
        uint32_t c = 0; for (uint64_t k = i; k < g_fw_n; ++k) { const FwIb& b = g_fw[k & 511]; if (!b.swap && b.addr == a.addr && b.len == a.len) { seen[k & 511] = 1; ++c; } }
        printf("[FRAMEWATCH]   IB %08X/%u depth %u: x%u of the last %llu\n", a.addr, a.len, a.depth, c, (unsigned long long)mine); ++lines;
    }
    for (uint64_t i = g_fw_n - std::min<uint64_t>(have, 40); i < g_fw_n; ++i) {
        const FwIb& a = g_fw[i & 511];
        printf("[FRAMEWATCH]   last: %s %08X/%u depth %u ring %u wptr %u draws %u journal %u KB\n", a.swap ? "SWAP" : "IB", a.addr, a.len, a.depth, a.pos, a.wptr, a.draws, a.jr_kb);
    }
    fflush(stdout);
}
static inline void fw_check() { if (__builtin_expect(g_cp_walk_draws >= g_fw_draw_next || g_jr.size() >= g_fw_jr_next, 0)) fw_report(); }
static std::atomic<bool> g_cp_req_flag{false};   // a guest thread asked the CP thread for something (pass 2 yields to the walk)
static std::atomic<uint64_t> g_cp_kick_hooks{0};   // ring kicks seen by the recompiled-code hook (ppc_cp_kick_hook)
static bool g_cp_kick_flag = false;                  // set by the hook under g_cp_mtx: ends the CP loop's timed wait (a bare notify would not: its predicate re-arms it)
static std::atomic<uint64_t> g_cp_late_wakes{0};     // CP loop: timed waits that returned > 300 us past their timeout (the core was taken)
static std::atomic<uint64_t> g_cp_late_locks{0};     // CP loop: re-taking g_cp_mtx after the idle sleep took > 300 us (a guest thread held it)
// LSWTCS_CPIDLE=cv: the idle wait is a condition-variable timed wait (until 2026-12-22). Default: a plain sleep poll
// outside the mutex. CPTRACE 2026-12-22: 250 us condvar waits returned 1-4 ms late ~1.3x a frame even at priority 0x2A.
static bool cp_idle_cv() { static const bool cv = [] { const char* e = getenv("LSWTCS_CPIDLE"); return e && e[0] == 'c'; }(); return cv; }
extern "C" __attribute__((weak)) void lsw_heapchk(const char*) {}   // gl_backend.cpp: driver list stray-write watch
static void cp_pass2_run(int mode);           // 0: until the ring moves / a request; 1: through the next SWAP event; 2: everything
static void cp_ev_tile(uint8_t kind, TileIbRec* r, uint32_t addr, uint32_t len) {
    CpSplitEv ev{}; ev.kind = kind; ev.trec = r; ev.dma_base = addr; ev.dma_size = len; ev.jend = uint32_t(g_jr.size());
    g_ev.push_back(ev);
}
// For the bridge (lsw_gpu_prepare): 1 = the VS float block need not be packed again, 2 = the PS float block.
extern "C" uint32_t lsw_cb_skip_mask() {
    static const bool on = [] { const char* e = getenv("LSWTCS_CBDIRTY"); return !(e && e[0] == '0'); }();   // =0: never skip pack_floats
    return !on ? 0u : (!(g_cb_dirty & 0x11u) ? 1u : 0u) | (!(g_cb_dirty & 0x22u) ? 2u : 0u);
}
// DIAG: file "imlog_now" in the working dir -> log the next 400 VS loads ([IMLOG] packet, address,
// ucode hash, stride field of the first vfetch_full) plus each draw's index count.
static int g_imlog_left = 0;
static int g_imlog_left_fwd() { return g_imlog_left; }
static void imlog_poll() {
    if (LSW_TRIGGER_DUE() && LSW_TRIGGER_FILE("imlog_now")) { DeleteFileA("imlog_now"); g_imlog_left = 400; }
}
// DIAG LSWTCS_UCWATCH=1: write-watch on vertex-shader microcode. Every VS IM_LOAD range gets its host
// pages (physical views 0x80/0xA0/0xC0) made read-only; a vectored handler lets each write through via
// single-step and logs writes that land inside a known VS ucode range ([UCW] phys, dword index, old->new,
// writer RVA). Finds the code that patches shaders in place (e.g. vfetch strides).
struct UcwRange { uint32_t phys, bytes; };
static std::vector<UcwRange> g_ucw_ranges;
static std::vector<uintptr_t> g_ucw_pages;            // host page addresses currently protected
static thread_local uintptr_t g_ucw_pend_page = 0, g_ucw_pend_fa = 0, g_ucw_pend_rip = 0;
static thread_local uint32_t g_ucw_pend_old = 0;
static thread_local void* g_ucw_pend_bt[24]; static thread_local USHORT g_ucw_pend_nbt = 0;
static int g_ucw_logged = 0;
static int ucw_on() { static int v = -1; if (v < 0) { const char* e = getenv("LSWTCS_UCWATCH"); v = (e && e[0] == '1') ? 1 : 0; } return v; }
static bool ucw_page_watched(uintptr_t pg) { for (uintptr_t p : g_ucw_pages) if (p == pg) return true; return false; }
static LONG CALLBACK ucw_handler(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        uintptr_t fa = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t pg = fa & ~(uintptr_t)0xFFF;
        if (!g_base || !ucw_page_watched(pg)) return EXCEPTION_CONTINUE_SEARCH;
        DWORD o; VirtualProtect((void*)pg, 0x1000, PAGE_READWRITE, &o);
        g_ucw_pend_page = pg; g_ucw_pend_fa = fa; g_ucw_pend_rip = ep->ContextRecord->Rip;
        g_ucw_pend_old = *(volatile uint32_t*)(fa & ~(uintptr_t)3);
        g_ucw_pend_nbt = RtlCaptureStackBackTrace(0, 24, g_ucw_pend_bt, nullptr);
        ep->ContextRecord->EFlags |= 0x100;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && g_ucw_pend_page) {
        uintptr_t pg = g_ucw_pend_page, fa = g_ucw_pend_fa; g_ucw_pend_page = 0;
        uint32_t g = (uint32_t)(fa - (uintptr_t)g_base);
        uint32_t phys = g & 0x1FFFFFFFu;
        uint32_t nv = *(volatile uint32_t*)(fa & ~(uintptr_t)3);
        // Only small in-place edits of live microcode (stride-style patches): old and new non-zero and
        // differing in a few bits; at most 6 lines per writer RVA.
        uint32_t ob = __builtin_bswap32(g_ucw_pend_old), nb = __builtin_bswap32(nv);
        bool patchlike = ob && nb && ob != nb && __builtin_popcount(ob ^ nb) <= 12;
        static std::unordered_map<uintptr_t, int> per_rva;
        for (const UcwRange& r : g_ucw_ranges) {
            if (patchlike && phys >= r.phys && phys < r.phys + r.bytes && g_ucw_logged < 400 && per_rva[g_ucw_pend_rip]++ < 6) {
                ++g_ucw_logged;
                printf("[UCW] write g=0x%08X ucode@0x%08X dw%u  %08X -> %08X  RVA=0x%08llX tid=%lu\n", g & ~3u, r.phys,
                       (phys - r.phys) / 4, __builtin_bswap32(g_ucw_pend_old), __builtin_bswap32(nv),
                       (unsigned long long)(g_ucw_pend_rip - (uintptr_t)GetModuleHandle(NULL)), (unsigned long)GetCurrentThreadId());
                { uintptr_t ib = (uintptr_t)GetModuleHandle(NULL); printf("[UCW]   bt:");
                  for (USHORT i = 0; i < g_ucw_pend_nbt; ++i) { uintptr_t a = (uintptr_t)g_ucw_pend_bt[i];
                      if (a >= ib && a < ib + 0x10000000) printf(" 0x%llX", (unsigned long long)(a - ib + 0x140000000ull)); }
                  printf("\n"); }
                fflush(stdout);
                break;
            }
        }
        DWORD o; VirtualProtect((void*)pg, 0x1000, PAGE_READONLY, &o);
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void ucw_add(uint32_t gaddr, uint32_t dwords) {
    if (!ucw_on() || !g_base) return;
    uint32_t phys = gaddr & 0x1FFFFFFFu, bytes = dwords * 4;
    static uint32_t minp = 0xFFFFFFFFu; if (minp == 0xFFFFFFFFu) { const char* e = getenv("LSWTCS_UCWATCH_MIN"); minp = e ? (uint32_t)strtoul(e, nullptr, 0) : 0x0F000000u; }
    if (phys < minp) return;   // keep clear of image/heap pages that kernel-mode I/O writes into
    for (const UcwRange& r : g_ucw_ranges) if (r.phys == phys) return;
    if (g_ucw_ranges.size() >= 256) return;
    static bool reg = false; if (!reg) { reg = true; AddVectoredExceptionHandler(1, ucw_handler); printf("[UCW] armed\n"); }
    g_ucw_ranges.push_back({phys, bytes});
    static const uint32_t kViews[3] = {0x80000000u, 0xA0000000u, 0xC0000000u};
    for (uint32_t v : kViews)
        for (uintptr_t pg = ((uintptr_t)g_base + v + phys) & ~(uintptr_t)0xFFF; pg < (uintptr_t)g_base + v + phys + bytes; pg += 0x1000) {
            if (ucw_page_watched(pg)) continue;
            DWORD o; if (VirtualProtect((void*)pg, 0x1000, PAGE_READONLY, &o)) g_ucw_pages.push_back(pg);
        }
}
// DIAG: D3D vertex-shader slot reuse check (hook in sub_822B64D0, ppc_recomp.342.cpp). Logged while the
// imlog_now window is open: slot fence vs D3D PUT [dev+10908], GET mirror *[dev+10896], our walk
// position and the kicked CP_RB_WPTR.
extern "C" void lswtcs_slotchk(uint8_t* base, uint32_t dev, uint32_t slot, uint32_t fence, uint32_t idx, uint32_t shader) {
    if (g_imlog_left <= 0) return;
    uint32_t mirror = PPC_LOAD_U32(dev + 10896), put = PPC_LOAD_U32(dev + 10908);
    uint32_t get = mirror >= 0x80000000u ? PPC_LOAD_U32(mirror) : 0xFFFFFFFFu;
    bool busy = fence && (uint32_t)(put - fence) < (uint32_t)(put - get);
    printf("[SLOTCHK] shader=0x%08X slot#%u @0x%08X fence=0x%X put=0x%X get=0x%X walk=0x%X wptr=0x%X -> %s\n", shader, idx, slot,
           fence, put, get, g_rb_rptr_dwords, PPC_LOAD_U32(0x7FC80714u), fence ? (busy ? "BUSY (new slot)" : "reuse") : "no fence (reuse)");
    fflush(stdout);
}
// DIAG: entry of D3D's draw-time shader flush sub_822B6610 (hook in ppc_recomp.342.cpp), logged while the
// imlog_now window is open: dirty flags (r4; bit 0x00100000 = emit VS IM_LOAD), current VS object
// [dev+12688] and PS object [dev+12684], caller.
extern "C" void lswtcs_vsflush(uint8_t* base, uint32_t dev, uint64_t flags, uint32_t lr) {
    if (g_imlog_left <= 0) return;
    printf("[VSFLUSH] flags=0x%016llX vs=0x%08X ps=0x%08X lr=0x%08X\n", (unsigned long long)flags,
           PPC_LOAD_U32(dev + 12688), PPC_LOAD_U32(dev + 12684), lr);
    fflush(stdout);
}
// DIAG: D3D SetPixelShader (kind 0, sub_822BC780 -> dev+12684) / SetVertexShader (kind 1, sub_822BCA80 ->
// dev+12688) entries (hooks in ppc_recomp.344.cpp), logged while the imlog_now window is open.
extern "C" void lswtcs_setshader(uint8_t* base, int kind, uint32_t dev, uint32_t shader, uint32_t lr) {
    if (g_imlog_left <= 0) return;
    printf("[SETSH] %s=0x%08X lr=0x%08X\n", kind ? "VS" : "PS", shader, lr);
    fflush(stdout);
}
// DIAG: file "ucfind_now" -> scan guest physical memory for the microcode of shaders Xenia uses on the
// title but we never translate (dumped from Xenia: 2D sprite VS/PS etc.). Prints every address found.
struct UcfSig { const char* name; uint32_t n; uint32_t w[40]; };
static const UcfSig kUcfSigs[] = {
    {"VS_sprite", 30, {0x70153003u, 0x00001200u, 0xC2000000u, 0x00001006u, 0x00001200u, 0xC4000000u, 0x00002007u, 0x00002200u, 0x00000000u, 0x2DF82000u, 0x00393A88u, 0x00000006u, 0x05F81000u, 0x4006060Au, 0x00000306u, 0x05F80000u, 0x40253FC8u, 0x00000406u, 0xC80F803Eu, 0x00000000u, 0xC2020200u, 0xC8038000u, 0x00B0B000u, 0x80003500u, 0xC90F8001u, 0x00000000u, 0x81012800u, 0x00000000u, 0x00000000u, 0x00000000u}},
    {"PS_sprite", 27, {0x00011002u, 0x00001200u, 0xC4000000u, 0x00005003u, 0x00002200u, 0x00000000u, 0x10080001u, 0x1F1FF443u, 0x00004000u, 0xC8010102u, 0x001B6C00u, 0x01272C00u, 0xC80F0101u, 0x00FFFF00u, 0xC0010100u, 0xC8010100u, 0x006C6C00u, 0xC1020000u, 0xC8078000u, 0x00151500u, 0xC1010000u, 0xC8088000u, 0x006C6C00u, 0xC1000100u, 0x00000000u, 0x00000000u, 0x00000000u}},
    {"PS_textmrt", 33, {0x00011002u, 0x00001200u, 0xC4000000u, 0x00006003u, 0x10091200u, 0x22000000u, 0x10080001u, 0x1F1FF688u, 0x00004000u, 0xC8020201u, 0x001B6C00u, 0x01272C00u, 0xC80F0202u, 0x00000000u, 0xC0020200u, 0xC88FC001u, 0x006C6C00u, 0x02FFFF00u, 0xC8070202u, 0x01C0C0C0u, 0xCB02002Fu, 0xC8010200u, 0x00B11B00u, 0xC1010000u, 0xC8088000u, 0x006C1B00u, 0xC1000200u, 0xC8078000u, 0x00C06CC0u, 0xCB02012Fu, 0x00000000u, 0x00000000u, 0x00000000u}},
    {"VS_quad2d", 24, {0x30052003u, 0x00001200u, 0xC2000000u, 0x00001005u, 0x00001200u, 0xC4000000u, 0x00001006u, 0x00002200u, 0x00000000u, 0x1DF81000u, 0x00393A88u, 0x00000006u, 0x05F80000u, 0x4006060Au, 0x00000306u, 0xC80F803Eu, 0x00000000u, 0xC2010100u, 0xC90F8000u, 0x00000000u, 0x81002800u, 0x00000000u, 0x00000000u, 0x00000000u}},
};
static void ucfind_poll() {
    if (!LSW_TRIGGER_DUE() || !LSW_TRIGGER_FILE("ucfind_now")) return;
    DeleteFileA("ucfind_now");
    for (const UcfSig& s : kUcfSigs) {
        int hits = 0;
        for (uint32_t a = 0; a + s.n * 4 <= 0x20000000u && hits < 16; a += 4) {
            const uint8_t* p = g_base + 0x80000000ull + a;
            if (__builtin_bswap32(*(const uint32_t*)p) != s.w[0]) continue;
            bool ok = true;
            for (uint32_t i = 1; i < s.n && ok; ++i) ok = __builtin_bswap32(*(const uint32_t*)(p + i * 4)) == s.w[i];
            if (ok) { ++hits; printf("[UCFIND] %s found at guest 0x%08X\n", s.name, 0x80000000u + a); }
        }
        printf("[UCFIND] %s: %d hit(s)\n", s.name, hits);
    }
    fflush(stdout);
}
// DIAG (PC only): file "memscan_now" -> list the guest 1 MB blocks that hold touched (resident) pages,
// read from the OS working set, so nothing is read and no page gets committed by the scan. Blocks
// outside the Switch build's backed ranges (switch/source/platform_switch.cpp) are flagged
// "NOT BACKED ON SWITCH": Eden returns zeros there instead of faulting.
static void memscan_poll() {
#ifdef _WIN32
    if (!LSW_TRIGGER_DUE() || !LSW_TRIGGER_FILE("memscan_now")) return;
    DeleteFileA("memscan_now");
    typedef union { struct { uint64_t Valid : 1; uint64_t rest : 63; }; uint64_t Flags; } WsBlock;
    typedef struct { void* VirtualAddress; WsBlock VirtualAttributes; } WsInfo;
    typedef BOOL (WINAPI *PFN_QWSE)(HANDLE, void*, DWORD);
    static PFN_QWSE qwse = (PFN_QWSE)GetProcAddress(GetModuleHandleA("kernel32.dll"), "K32QueryWorkingSetEx");
    if (!qwse) { printf("[MEMSCAN] K32QueryWorkingSetEx unavailable\n"); return; }
    const uint64_t kWin = PPC_FUNC_TABLE_BASE + 0x4000000ull, kPages = kWin >> 12, kBatch = 65536;
    std::vector<WsInfo> buf(kBatch);
    std::vector<uint32_t> per_mb((size_t)(kWin >> 20), 0);
    for (uint64_t p0 = 0; p0 < kPages; p0 += kBatch) {
        uint64_t n = std::min<uint64_t>(kBatch, kPages - p0);
        for (uint64_t i = 0; i < n; ++i) { buf[i].VirtualAddress = g_base + ((p0 + i) << 12); buf[i].VirtualAttributes.Flags = 0; }
        if (!qwse(GetCurrentProcess(), buf.data(), (DWORD)(n * sizeof(WsInfo)))) continue;
        for (uint64_t i = 0; i < n; ++i) if (buf[i].VirtualAttributes.Valid) ++per_mb[(size_t)((p0 + i) >> 8)];
    }
    auto backed = [](uint64_t mb) {
        uint64_t a = mb << 20;
        return (a >= 0x7F000000ull && a < 0xA0000000ull) || (a >= 0xE0000000ull && a < 0xF0000000ull) ||
               (a >= 0x100000000ull && a < 0x104000000ull);
    };
    printf("[MEMSCAN] touched guest ranges (1 MB blocks, resident pages):\n");
    for (size_t mb = 0; mb < per_mb.size();) {
        if (!per_mb[mb]) { ++mb; continue; }
        size_t e = mb; uint64_t pages = 0; bool all_backed = true;
        while (e < per_mb.size() && per_mb[e]) { pages += per_mb[e]; all_backed &= backed(e); ++e; }
        printf("[MEMSCAN]   0x%09llX-0x%09llX %6llu KB touched%s\n", (unsigned long long)mb << 20,
               (unsigned long long)e << 20, (unsigned long long)pages * 4, all_backed ? "" : "  NOT BACKED ON SWITCH");
        mb = e;
    }
    fflush(stdout);
#endif
}
static void imlog_vs(const char* kind, uint32_t addr, uint32_t size) {
    imlog_poll();
    ucfind_poll();
    memscan_poll();
    if (g_imlog_left <= 0 || addr < 0x80000000u || addr >= 0xA0000000u || !size || size >= 0x4000) return;
    --g_imlog_left;
    const uint8_t* p = g_base + addr; uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < size * 4; ++i) h = (h ^ p[i]) * 1099511628211ull;
    printf("[IMLOG] %s VS addr=0x%08X size=%u hash=%016llX\n", kind, addr, size, (unsigned long long)h); fflush(stdout);
}
static uint32_t g_imload27 = 0, g_imload28 = 0;   // counts of IM_LOAD / IM_LOAD_IMMEDIATE
static int      g_draws_captured = 0;

// ── Geometry executor (LSWTCS_GEOM) ────────────────────────────────────────────
// Collect mode-4 rect-list UI quads as clip-space triangles for the D3D12 side to
// draw. The UI VS is a passthrough (decoded from Xenia disasm): POSITION float3 @off0,
// COLOR float4 @off3dw, stride 7 dwords; oPos = screen-space position (no matrix).
// Each emitted vertex = {x,y,z, r,g,b,a} (7 floats, clip space). Double-buffered:
// filled during the ring walk, consumed by gpu_d3d12_present (same VdSwap).
static constexpr uint32_t GEOM_MAX_VERTS = 300000;   // ~50k quads/frame cap
float    g_geom_verts[GEOM_MAX_VERTS * 7];
uint32_t g_geom_vert_count = 0;                       // verts staged this frame (build)
uint32_t g_geom_vert_ready = 0;                       // verts ready for present (snapshot)
float    g_geom_present_verts[GEOM_MAX_VERTS * 7];    // published frame (what gpu_geom_replay draws)
// Per-draw depth state as batches over the vertex stream: {first vertex, RB_DEPTHCONTROL bits}
// (z_enable 0x2, z_write 0x4, zfunc 0x70). The replay draws each batch with a matching PSO.
struct GeomBatch { uint32_t first; uint32_t dctl; };
static constexpr uint32_t GEOM_MAX_BATCHES = 8192;
static GeomBatch g_geom_batches[GEOM_MAX_BATCHES];
static uint32_t  g_geom_batch_count = 0;
GeomBatch g_geom_present_batches[GEOM_MAX_BATCHES];
uint32_t  g_geom_present_batch_count = 0;
uint32_t  g_geom_present_depth_clear = 0;           // RB_DEPTH_CLEAR at publish
// Frame-boundary publish. The game's draw IBs are NOT aligned with VdSwap calls, so a
// per-VdSwap window usually holds no (or half a) scene -> ships freeze between the rare
// windows that caught a full frame. Instead publish exactly when the command stream
// reaches the PM4_XE_SWAP packet (signature 'SWAP') that VdSwap itself wrote: everything
// drawn since the previous swap packet IS one game frame. LSWTCS_GEOMSWAPSYNC=0 reverts.
static uint64_t g_geom_swaps = 0;
static int      g_geom_swapsync = -1;
static void geom_set_dctl(uint32_t dctl) {
    if (g_geom_batch_count && g_geom_batches[g_geom_batch_count - 1].dctl == dctl) return;
    if (g_geom_batch_count && g_geom_batches[g_geom_batch_count - 1].first == g_geom_vert_count) {
        g_geom_batches[g_geom_batch_count - 1].dctl = dctl; return; }
    if (g_geom_batch_count < GEOM_MAX_BATCHES) g_geom_batches[g_geom_batch_count++] = { g_geom_vert_count, dctl };
}
static void geom_reset_build() { g_geom_vert_count = 0; g_geom_batch_count = 0; }
std::mutex g_geom_present_mtx;   // published GEOM batches: written here, drawn by the render thread
static void geom_publish() {
    std::lock_guard<std::mutex> lk(g_geom_present_mtx);
    memcpy(g_geom_present_batches, g_geom_batches, g_geom_batch_count * sizeof(GeomBatch));
    g_geom_present_batch_count = g_geom_batch_count;
    g_geom_present_depth_clear = g_xe_regs[0x231D];
    g_geom_vert_ready = g_geom_vert_count;
    memcpy(g_geom_present_verts, g_geom_verts, (size_t)g_geom_vert_count * 7u * sizeof(float));
}
#include "lsw_gpu_frame.h"
#define XXH_INLINE_ALL
#include "xxhash.h"
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#define LSW_HAVE_CRC32 1
// Page change check with the CRC32C instructions (armv8 +crc): four independent lanes so the 3-cycle CRC latency
// overlaps, i.e. memory speed. Two CRC32 pairs combined into 64 bits: this compares a page with its own previous
// content (change detection), not pages with each other, so a 2^-64-ish miss per change is fine. XXH3 (NEON) ran at
// 1.5 GB/s on the CP thread here (1,159 pages = 3.1 ms a hub frame, 2026-12-21), which cost 3 fps once every page
// was hashed every frame again (LSWTCS_VHASH_PERIOD=1, see gpu_shm_track).
// Measured: CRC32C alone changed nothing (2.8 vs 3.1 ms) -> the read of ~4.5 MB of cold guest memory per frame is the
// floor, DRAM latency-bound with the GPU saturating memory bandwidth at the same time (1.6 GB/s from one core). The
// streaming prefetch (PRFM PLDL1STRM, LSWTCS_VHASH_PF = bytes ahead, default 1024, 0 = off) raises the number of
// outstanding misses beyond what the hardware prefetcher does across 4 KB page boundaries, and keeps the page out of L2
// (the main thread on core 0 shares that L2).
static inline uint64_t lsw_hash_page_crc(const uint8_t* p, uint32_t n) {
    static const uint32_t pf = [] { const char* e = getenv("LSWTCS_VHASH_PF"); return e ? uint32_t(atoi(e)) & ~63u : 1024u; }();
    uint32_t a = 0xFFFFFFFFu, b = 0x12345678u, c = 0x9E3779B9u, d = 0x7F4A7C15u;
    uint32_t i = 0;
    if (pf) for (uint32_t k = 0; k < pf && k < n; k += 64) __builtin_prefetch(p + k, 0, 0);
    for (; i + 32 <= n; i += 32) {
        if (pf && (i & 63u) == 0) __builtin_prefetch(p + i + pf, 0, 0);
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        a = __crc32cd(a, w0); b = __crc32cd(b, w1); c = __crc32cd(c, w2); d = __crc32cd(d, w3);
    }
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, p + i, 8); a = __crc32cd(a, w); }
    for (; i < n; ++i) a = __crc32cb(a, p[i]);
    return ((uint64_t(a) << 32) | b) + ((uint64_t(c) << 32) | d) * 0x9E3779B97F4A7C15ull;
}
#else
#define LSW_HAVE_CRC32 0
#endif
static bool gpudraw_on();
static uint32_t g_shm_frame = 1;   // bumps per published frame (GPUPROF vertex re-hash counter)
// ── FRAMEMAP (LSWTCS_FRAMEMAP=1, diagnostic): structure of one guest frame every 600 swaps (max 8).
// Run-length list of draws by (EDRAM mode, RB_SURFACE_INFO, RB_COLOR_INFO, RB_DEPTH_INFO, which
// earlier resolve destinations any type-2 texture fetch constant points at); every resolve (mode 6)
// is its own entry with copy control / dest base / pitch / info / window scissor.
struct FmRun { uint32_t mode, surf, color, depth, samples, n; uint32_t x[8]; };
static std::vector<FmRun> g_fm_runs;
static std::vector<uint32_t> g_fm_dests;
static bool g_fm_active = false;
static uint32_t g_fm_logged = 0;
static uint64_t g_fm_swap = 0;
static bool framemap_on() { static int v = -1; if (v < 0) { const char* e = getenv("LSWTCS_FRAMEMAP"); v = (e && e[0] == '1') ? 1 : 0; } return v != 0; }
static void framemap_event(uint32_t mode) {
    if (!g_fm_active) return;
    FmRun r{mode, g_xe_regs[0x2000], g_xe_regs[0x2001], g_xe_regs[0x2002], 0, 1, {}};
    if (mode == 6) {
        r.x[0] = g_xe_regs[0x2318]; r.x[1] = g_xe_regs[0x2319]; r.x[2] = g_xe_regs[0x231A]; r.x[3] = g_xe_regs[0x231B];
        r.x[4] = g_xe_regs[0x2081]; r.x[5] = g_xe_regs[0x2082]; r.x[6] = g_xe_regs[0x2080]; r.x[7] = g_xe_regs[0x231E];
        g_fm_dests.push_back(g_xe_regs[0x2319] & 0x1FFFF000u);
        g_fm_runs.push_back(r);
        return;
    }
    for (uint32_t i = 0; i < 32; ++i) {
        uint32_t dw0 = g_xe_regs[0x4800 + i * 6], dw1 = g_xe_regs[0x4801 + i * 6];
        if ((dw0 & 3) != 2) continue;
        uint32_t b = dw1 & 0x1FFFF000u;
        for (size_t k = 0; k < g_fm_dests.size() && k < 32; ++k) if (b && b == g_fm_dests[k]) r.samples |= 1u << k;
    }
    if (!g_fm_runs.empty()) {
        FmRun& l = g_fm_runs.back();
        if (l.mode == r.mode && l.surf == r.surf && l.color == r.color && l.depth == r.depth && l.samples == r.samples) { ++l.n; return; }
    }
    g_fm_runs.push_back(r);
}
static void framemap_swap(uint32_t swap_fb) {
    if (!framemap_on()) return;
    ++g_fm_swap;
    if (g_fm_active) {
        g_fm_active = false;
        uint32_t ri = 0, total = 0;
        for (auto& r : g_fm_runs) total += r.n;
        dbg_ram("[FRAMEMAP] ==== frame at swap %llu (swap fb 0x%08X): %zu runs, %u events ====\n", (unsigned long long)g_fm_swap, swap_fb, g_fm_runs.size(), total);
        for (size_t i = 0; i < g_fm_runs.size() && i < 400; ++i) {
            const FmRun& r = g_fm_runs[i];
            if (r.mode == 6)
                dbg_ram("[FRAMEMAP]  R%-2u RESOLVE surf pitch=%u msaa=%u | col base=%u fmt=%u | dep base=%u | ctl=0x%08X dest=0x%08X dpitch=0x%08X dinfo=0x%08X wsc=0x%08X..0x%08X woff=0x%08X clr=0x%08X\n",
                        ri++, r.surf & 0x3FFF, (r.surf >> 16) & 3, r.color & 0xFFF, (r.color >> 16) & 0xF, r.depth & 0xFFF,
                        r.x[0], r.x[1], r.x[2], r.x[3], r.x[4], r.x[5], r.x[6], r.x[7]);
            else
                dbg_ram("[FRAMEMAP]  %4u x mode=%u surf pitch=%u msaa=%u | col base=%u fmt=%u | dep base=%u fmt=%u | samplesR=0x%X\n",
                        r.n, r.mode, r.surf & 0x3FFF, (r.surf >> 16) & 3, r.color & 0xFFF, (r.color >> 16) & 0xF,
                        r.depth & 0xFFF, (r.depth >> 16) & 1, r.samples);
        }
        ++g_fm_logged;
    }
    static uint64_t start = ~0ull; if (start == ~0ull) { const char* e = getenv("LSWTCS_FRAMEMAP_START"); start = e ? strtoull(e, nullptr, 10) : 0; }
    static uint64_t every = 0; if (!every) { const char* e = getenv("LSWTCS_FRAMEMAP_EVERY"); every = e ? std::max<uint64_t>(1, strtoull(e, nullptr, 10)) : 600; }
    if (g_fm_logged < 8 && g_fm_swap >= start && (g_fm_swap % every) == 0) { g_fm_active = true; g_fm_runs.clear(); g_fm_dests.clear(); }
}
// BUFWATCH (LSWTCS_BUFWATCH="0xA,0xB,..." physical addresses, diagnostic): every 120 swaps,
// fingerprint the first 64 KB of each buffer and log when it changes (who fills the hub's
// screen buffers: CPU writes show up as changes, GPU resolves we never execute do not).
static void bufwatch_swap() {
    static std::vector<uint32_t> addrs; static std::vector<uint64_t> last; static int init = 0; static uint64_t sw = 0;
    if (!init) {
        init = 1;
        if (const char* e = getenv("LSWTCS_BUFWATCH")) {
            const char* p = e;
            while (*p) { char* end; uint32_t a = (uint32_t)strtoul(p, &end, 0); if (end == p) break; addrs.push_back(a & 0x1FFFFFFFu); p = end; while (*p == ',') ++p; }
        }
        last.assign(addrs.size(), 0);
    }
    if (addrs.empty() || (++sw % 120) != 0) return;
    for (size_t i = 0; i < addrs.size(); ++i) {
        const uint8_t* p = g_base + 0x80000000ull + addrs[i];
        uint64_t h = 1469598103934665603ull, nz = 0;
        for (uint32_t o = 0; o < 65536; o += 8) { uint64_t v; memcpy(&v, p + o, 8); h = (h ^ v) * 1099511628211ull; nz += v != 0; }
        if (h != last[i]) {
            uint32_t w0, w1; memcpy(&w0, p, 4); memcpy(&w1, p + 4096, 4);
            dbg_ram("[BUFWATCH] swap %llu buf 0x%08X CHANGED hash=%016llX nonzero_qwords=%llu/8192 w0=%08X w4k=%08X\n",
                    (unsigned long long)sw, addrs[i], (unsigned long long)h, (unsigned long long)nz, __builtin_bswap32(w0), __builtin_bswap32(w1));
            last[i] = h;
        }
    }
}
extern "C" void lsw_scene_poll(uint8_t* base);   // gameplay_companions.cpp
uint64_t g_geom_swaps_pub = 0;   // swap packets seen (all walkers)
static void gpu_shm_carry_uploads(const LswGpuFrame& from, LswGpuFrame& to);
// CP thread present (gl_backend.cpp on the Switch): wait for the previous swap's replay, post this one. Weak default:
// the platform has no asynchronous present, and cp_start refuses the CP thread.
extern "C" __attribute__((weak)) int lsw_present_post_async(void) { return 0; }
extern "C" __attribute__((weak)) void lsw_frame_slot_wait(void) {}
static uint64_t g_null_draws_skipped = 0;   // draws dropped at record: no pixel shader, a VS that fetches / exports nothing, no depth write
// CPU time (ns) each thread of the frame chain has consumed (platform_switch.cpp lsw_self_cpu_ns; 0 off Switch): sampled by the
// thread itself; [GPUPROF] per frame prints the per-frame deltas next to the wall times (a wall >> cpu = the thread is descheduled).
#ifdef __SWITCH__
extern "C" uint64_t lsw_self_cpu_ns(void);
#else
static inline uint64_t lsw_self_cpu_ns(void) { return 0; }
#endif
static uint64_t g_cpu_ns_main = 0, g_cpu_ns_cp = 0;
#ifdef __SWITCH__
extern uint64_t g_cpu_ns_render;   // gl_backend.cpp frame_done
#else
static uint64_t g_cpu_ns_render = 0;
#endif
static uint64_t g_frame_overwrites = 0;     // published frames replaced before the renderer took them (LSWTCS_FRAMEQ > 1)
static LswGpuFrame g_gpu_frame_walk_slot;            // CP split: the walk's frame while the record is still on the previous one
static LswGpuFrame* g_cp_walk = &g_gpu_frame_build;  // where pass 1 puts its vertex / index snapshots
static bool geom_swap_packet_do(uint32_t swap_fb, bool bump_frame) {
    bool published = false;
    ++g_geom_swaps_pub;
    framemap_swap(swap_fb);
    bufwatch_swap();
    if (g_geom_swapsync < 0) { const char* e = getenv("LSWTCS_GEOMSWAPSYNC"); g_geom_swapsync = (e && e[0] == '0') ? 0 : 1; }
    if (!g_geom_swapsync) return false;
    g_geom_swaps++;
    { extern uint32_t g_gpu_offscreen_drops, g_gpu_offscreen_pitch; static uint64_t ns = 0;
      if ((++ns % 300) == 0) dbg_ram("[FRAMEDIAG] swap#%llu recorded=%zu offscreen_dropped=%u (last surf=0x%08X)\n",
                                     (unsigned long long)ns, g_gpu_frame_build.draws.size(), g_gpu_offscreen_drops, g_gpu_offscreen_pitch);
      g_gpu_offscreen_drops = 0; }
    if (gpudraw_on() && !g_gpu_frame_build.draws.empty()) {
        g_gpu_frame_build.swap_fb = swap_fb;
        { extern float g_ft_last_game, g_ft_last_real; static uint64_t serial = 0;
          g_gpu_frame_build.game_ft = g_ft_last_game; g_gpu_frame_build.swap_real = g_ft_last_real; g_gpu_frame_build.serial = ++serial; }
        if (t_cp_thread) { const uint64_t t0 = gp_now(); lsw_frame_slot_wait(); g_gpuprof[GP_RTWAIT] += gp_now() - t0; }
        std::lock_guard<std::mutex> lk(g_gpu_frame_mtx);   // the render thread takes present under it
        if (g_gpu_frame_ready) { ++g_frame_overwrites; gpu_shm_carry_uploads(g_gpu_frame_present, g_gpu_frame_build); }
        std::swap(g_gpu_frame_build, g_gpu_frame_present); g_gpu_frame_build.clear(); g_gpu_frame_ready = true; if (bump_frame) ++g_shm_frame; published = true; }
    if (t_cp_thread) {   // CP thread: post the frame here (VdSwap no longer waits for the walk), one frame in flight
        const uint64_t t0 = gp_now();
        cpev('S', swap_fb, 0, g_sched_id);
        g_cp_state.store(2, std::memory_order_relaxed);
        lsw_present_post_async();
        g_cp_state.store(1, std::memory_order_relaxed);
        cpev('s', swap_fb, 0, g_sched_id);
        g_gpuprof[GP_RTWAIT] += gp_now() - t0;
    }
    if (g_geom_vert_count == 0) return published;   // duplicate swap marker with nothing drawn: keep last frame
    geom_publish();
    geom_reset_build();
    return published;
}
static uint64_t g_p2_forced = 0;   // CP split: SWAPs at which the walk had to run pass 2 through the previous SWAP first
static void geom_swap_packet(uint32_t swap_fb) {
    if (!cpsplit_on()) { geom_swap_packet_do(swap_fb, true); return; }
    CpSplitEv ev{}; ev.kind = 2; ev.swap_fb = swap_fb;
    fw_note(swap_fb, 0, 0, true); g_fw_frame0 = g_fw_n; g_fw_draw_next = 16000; g_fw_jr_next = std::max(size_t(16) << 20, g_jr.size() * 2);
    if (g_cp_walk_draws) {   // draws queued: the record frame is published at this event and the walk moves to the other slot
        if (g_cp_walk != &g_gpu_frame_build) { ++g_p2_forced; cp_pass2_run(1); }   // pass 2 still on the frame before: through its SWAP first
        ev.rec1 = 1;
        ++g_shm_frame;   // the walk's frame number (page snapshots are per frame)
        g_cp_walk = &g_gpu_frame_walk_slot; g_cp_walk_draws = 0;
    }
    ev.jend = uint32_t(g_jr.size());
    g_ev.push_back(ev);
    if (!t_cp_thread) cp_pass2_run(2);   // walking on a guest thread (before the CP thread runs): nothing is deferred
}
static uint32_t g_geom_flat = 0, g_geom_tex = 0, g_geom_skip = 0;   // per-frame draw tallies
static int g_geom_on = -1;                            // env cache: LSWTCS_GEOM
static int g_geom_dbg = -1;                           // env cache: LSWTCS_GEOMDBG (force colors)

static inline float ib_readf(uint32_t vb, uint32_t i) {
    uint32_t u = ib_read(vb, i); float f; __builtin_memcpy(&f, &u, 4); return f;
}
// Emit one clip-space vertex into the geom buffer.
// The replay pipeline blends PREMULTIPLIED (ONE, INV_SRC_ALPHA) so opaque, alpha-blended and
// additive draws share one PSO: opaque=(rgb,1), alpha=(rgb*a,a), additive=(rgb,0).
static inline void geom_emit_pm(float x, float y, float z, float r, float g, float b, float a) {
    if (g_geom_vert_count >= GEOM_MAX_VERTS) return;
    float* v = &g_geom_verts[g_geom_vert_count * 7];
    v[0]=x; v[1]=y; v[2]=z; v[3]=r; v[4]=g; v[5]=b; v[6]=a;
    g_geom_vert_count++;
}
// Straight-alpha emit (UI quads etc.): premultiply here.
static inline void geom_emit(float x, float y, float z, float r, float g, float b, float a) {
    geom_emit_pm(x, y, z, r * a, g * a, b * a, a);
}
// Decoded vertex layout for a UI draw (from the VS's vfetch instructions).
struct VtxFmt { uint32_t stride; int pos_off; int col_off; int col_fmt; int uv_off; int uv_fmt; };

// Decode a UI VS's vertex layout by scanning its 3-dword fetch instructions.
// VertexFetchInstruction (xenia ucode.h): dword2 = stride:8 | offset:23 | pred:1;
// dword1 format @bit16 (6b); is_mini_fetch @bit30. Position = full fetch, fmt
// k_32_32_32_FLOAT(57), offset 0 → gives the stride; secondary attrs are mini fetches.
static bool geom_decode_vs(uint32_t vs, uint32_t vs_size, VtxFmt* o) {
    o->stride = 0; o->pos_off = 0; o->col_off = -1; o->col_fmt = -1; o->uv_off = -1; o->uv_fmt = -1;
    if (vs < 0x82000000u || vs >= 0xA0000000u || vs_size < 6) return false;
    uint32_t slots = vs_size / 3; bool found = false;
    for (uint32_t s = 0; s < slots; s++) {
        uint32_t d1 = ib_read(vs, s*3+1), d2 = ib_read(vs, s*3+2);
        uint32_t fmt = (d1 >> 16) & 0x3F, off = (d2 >> 8) & 0x7FFFFF, strd = d2 & 0xFF;
        bool mini = (d1 >> 30) & 1;
        if (!found) {                                  // looking for the position fetch
            if (!mini && fmt == 57 && off == 0 && strd >= 3 && strd <= 64) { o->stride = strd; found = true; }
            continue;
        }
        if (off >= o->stride) continue;                // attr offset must be within the vertex
        // color: 8_8_8_8(6) packed or 32_32_32_32_FLOAT(38)
        if (o->col_off < 0 && (fmt == 6 || fmt == 38)) { o->col_off = off; o->col_fmt = fmt; }
        // uv: 32_32_FLOAT(37) or 16_16_FLOAT(31)
        if (o->uv_off  < 0 && (fmt == 37 || fmt == 31)) { o->uv_off = off; o->uv_fmt = fmt; }
    }
    return found;
}

// Collect one mode-4 rect-list draw (3 verts) → 2 clip-space triangles, using the
// per-draw decoded vertex format. vs_addr/vs_size = the draw's bound VS microcode.
static void geom_collect_draw(uint32_t vb, uint32_t num_indices, uint32_t vs_addr, uint32_t vs_size) {
    geom_set_dctl(0);   // UI quads: no depth
    if (g_geom_on < 0) { g_geom_on  = getenv("LSWTCS_GEOM")    ? 1 : 0;
                         g_geom_dbg = getenv("LSWTCS_GEOMDBG") ? 1 : 0; }
    if (!g_geom_on || num_indices < 3) return;
    static int s_gd = -1; if (s_gd < 0) s_gd = getenv("LSWTCS_GEOMDIAG") ? 1 : 0;
    static int s_gdn = 0;
    if (vb < 0x82000000u || vb >= 0xA0000000u) {
        if (s_gd && s_gdn < 24) { s_gdn++; dbg_ram("[GEOMDIAG#%d] REJECT vb-range vb=0x%08X nidx=%u VS=0x%08X/%u\n", s_gdn, vb, num_indices, vs_addr, vs_size); }
        return;
    }
    VtxFmt vf;
    if (!geom_decode_vs(vs_addr, vs_size, &vf)) {
        if (s_gd && s_gdn < 24) { s_gdn++; dbg_ram("[GEOMDIAG#%d] REJECT vs-decode vb=0x%08X nidx=%u VS=0x%08X/%u vs[0..2]=%08X %08X %08X\n",
            s_gdn, vb, num_indices, vs_addr, vs_size, ib_read(vs_addr,0), ib_read(vs_addr,1), ib_read(vs_addr,2)); }
        g_geom_skip++; return;   // unknown VS shape
    }
    if (s_gd && s_gdn < 24) { s_gdn++; dbg_ram("[GEOMDIAG#%d] DECODE ok stride=%u pos_off=%u col_off=%d(fmt%d) uv_off=%d(fmt%d) vb=0x%08X p0=(%.1f,%.1f) p1=(%.1f,%.1f) p2=(%.1f,%.1f)\n",
        s_gdn, vf.stride, vf.pos_off, vf.col_off, vf.col_fmt, vf.uv_off, vf.uv_fmt, vb,
        ib_readf(vb, 0*vf.stride+vf.pos_off+0), ib_readf(vb, 0*vf.stride+vf.pos_off+1),
        ib_readf(vb, 1*vf.stride+vf.pos_off+0), ib_readf(vb, 1*vf.stride+vf.pos_off+1),
        ib_readf(vb, 2*vf.stride+vf.pos_off+0), ib_readf(vb, 2*vf.stride+vf.pos_off+1)); }
    if (vf.uv_off >= 0) g_geom_tex++; else g_geom_flat++;
    uint32_t st = vf.stride;
    float px[3], py[3], cr[3][4];
    // FRONTIER-2 DIAG: log the per-vertex color of the first few quads so we can tell whether the
    // menu is drawn in real flat colors (present dropping it) or genuinely black (no content).
    if (s_gd && s_gdn <= 24 && vf.col_fmt == 38) {
        dbg_ram("[GEOMCOL] vb=0x%08X col_off=%d v0_rgba=(%.2f,%.2f,%.2f,%.2f) v1=(%.2f,%.2f,%.2f,%.2f)\n",
            vb, vf.col_off,
            ib_readf(vb, vf.col_off+0), ib_readf(vb, vf.col_off+1), ib_readf(vb, vf.col_off+2), ib_readf(vb, vf.col_off+3),
            ib_readf(vb, st+vf.col_off+0), ib_readf(vb, st+vf.col_off+1), ib_readf(vb, st+vf.col_off+2), ib_readf(vb, st+vf.col_off+3));
    }
    for (int k = 0; k < 3; k++) {
        uint32_t base = (uint32_t)k * st;
        px[k] = ib_readf(vb, base + vf.pos_off + 0);
        py[k] = ib_readf(vb, base + vf.pos_off + 1);
        // color
        float r=1,g=1,b=1,a=1;
        if (vf.col_fmt == 38) {                          // 4x f32
            r = ib_readf(vb, base+vf.col_off+0); g = ib_readf(vb, base+vf.col_off+1);
            b = ib_readf(vb, base+vf.col_off+2); a = ib_readf(vb, base+vf.col_off+3);
        } else if (vf.col_fmt == 6) {                    // 8_8_8_8 packed (read raw bytes)
            const uint8_t* p = g_base + vb + (base + vf.col_off) * 4;  // 4 bytes, mem order
            // NU2 UI commonly stores ARGB (D3D9). bytes p[0..3] = B,G,R,A in LE → map to RGBA.
            b = p[0]/255.0f; g = p[1]/255.0f; r = p[2]/255.0f; a = p[3]/255.0f;
        }
        cr[k][0]=r; cr[k][1]=g; cr[k][2]=b; cr[k][3]=a;
    }
    // Reject misdecoded draws: window positions must be within a sane range. A wrong
    // stride sends vertices to huge/garbage coords → the diagonal/vertical line slivers.
    for (int k = 0; k < 3; k++)
        if (px[k] < -64.0f || px[k] > 2048.0f || py[k] < -64.0f || py[k] > 1152.0f) { g_geom_skip++; return; }
    float ar = (px[1]-px[0])*(py[2]-py[0]) - (px[2]-px[0])*(py[1]-py[0]);
    if (ar > -4.0f && ar < 4.0f) return;                 // degenerate (sliver)
    // Window→clip. The menu renders in a 640x360 coordinate space; map it to fill the
    // full output. (The PA_CL_VPORT regs read 1280x720 but belong to the output pass,
    // not these menu draws — empirically all menu geometry lives in 0..640 x 0..360.)
    const float VW = 640.0f, VH = 360.0f;
    auto cx = [&](float x){ return x / (VW*0.5f) - 1.0f; };
    auto cy = [&](float y){ return 1.0f - y / (VH*0.5f); };
    float p3x = px[0] + px[2] - px[1], p3y = py[0] + py[2] - py[1];
    static uint32_t qn = 0; qn++;
    bool textured = (vf.uv_off >= 0);   // shader samples a texture (we don't have it yet)
    auto col = [&](int k, int ch)->float {
        if (g_geom_dbg) { float h=(float)((qn*2654435761u)&0xFF)/255.0f;
            float t[4]={h,1.0f-h,0.5f+0.5f*h,1.0f}; return t[ch]; }
        if (textured) { const float ph[4]={0.55f,0.55f,0.60f,0.85f}; return ph[ch]; } // gray placeholder
        return cr[k][ch];
    };
    geom_emit(cx(px[0]),cy(py[0]),0, col(0,0),col(0,1),col(0,2),col(0,3));
    geom_emit(cx(px[1]),cy(py[1]),0, col(1,0),col(1,1),col(1,2),col(1,3));
    geom_emit(cx(px[2]),cy(py[2]),0, col(2,0),col(2,1),col(2,2),col(2,3));
    geom_emit(cx(px[0]),cy(py[0]),0, col(0,0),col(0,1),col(0,2),col(0,3));
    geom_emit(cx(px[2]),cy(py[2]),0, col(2,0),col(2,1),col(2,2),col(2,3));
    geom_emit(cx(p3x),  cy(p3y),  0, col(2,0),col(2,1),col(2,2),col(2,3));
}

// ── XVS: run the draw's real Xenos vertex shader on the CPU (vendored Xenia interpreter) ──
// Phase-3 first-pixels path (env LSWTCS_XVS=1). For DMA-indexed DRAW_INDX draws: execute the
// VS once per index with the real ALU/fetch constants, perspective-divide oPos, and assemble
// triangles by primitive type into the existing NDC triangle-list presenter. Colour = o0
// (usually vertex colour) when exported, else a per-draw debug tint (LSWTCS_XVS_TINT=1 forces
// tints, useful to see silhouettes). No pixel shader / textures / depth yet.
static int g_xvs_on = -1, g_xvs_tint = -1;
static uint64_t g_xvs_draws = 0, g_xvs_tris = 0, g_xvs_dropped = 0;
static void xvs_draw(uint32_t draw_initiator, uint32_t dma_base, uint32_t dma_size) {
    static LswXvsVertex buf[65536];
    if (g_vs_addr < 0x80000000u || g_vs_addr >= 0xA0000000u || g_vs_size == 0) return;
    // Per-vertex pixel shader (Gouraud approximation of the real PS lighting). LSWTCS_XPS=0 disables.
    { static int xps = -1; if (xps < 0) { const char* e = getenv("LSWTCS_XPS"); xps = (e && e[0] == '0') ? 0 : 1; }
      bool ok = xps && g_ps_addr >= 0x80000000u && g_ps_addr < 0xA0000000u && g_ps_size && g_ps_size < 0x4000;
      lswtcs_xvs_set_ps(ok ? reinterpret_cast<const uint32_t*>(lsw_host(g_ps_addr)) : nullptr, ok ? g_ps_size : 0); }
    uint32_t n = lswtcs_xvs_run_draw(g_xe_regs, g_base + 0x80000000u,
                                     reinterpret_cast<const uint32_t*>(lsw_host(g_vs_addr)), g_vs_size,
                                     draw_initiator, dma_base, dma_size, buf, 65536);
    g_xvs_draws++;
    if (g_xvs_draws <= 2) {   // input diagnostics for the first draws
        auto f = [](uint32_t u) { float x; memcpy(&x, &u, 4); return x; };
        dbg_ram("[XVSDIAG] VS c0=(%g %g %g %g) c1=(%g %g %g %g) c2=(%g %g %g %g) c3=(%g %g %g %g)\n",
                f(g_xe_regs[0x4000]), f(g_xe_regs[0x4001]), f(g_xe_regs[0x4002]), f(g_xe_regs[0x4003]),
                f(g_xe_regs[0x4004]), f(g_xe_regs[0x4005]), f(g_xe_regs[0x4006]), f(g_xe_regs[0x4007]),
                f(g_xe_regs[0x4008]), f(g_xe_regs[0x4009]), f(g_xe_regs[0x400A]), f(g_xe_regs[0x400B]),
                f(g_xe_regs[0x400C]), f(g_xe_regs[0x400D]), f(g_xe_regs[0x400E]), f(g_xe_regs[0x400F]));
        uint32_t a = g_xe_regs[0x48BE], b = g_xe_regs[0x48BF];
        uint32_t vbp = (a & ~3u) + 0x80000000u;
        dbg_ram("[XVSDIAG] fetch95=%08X %08X -> vb=0x%08X raw[0..5]=%08X %08X %08X %08X %08X %08X  VS ucode[0..5]=%08X %08X %08X %08X %08X %08X\n",
                a, b, vbp,
                ib_read(vbp, 0), ib_read(vbp, 1), ib_read(vbp, 2), ib_read(vbp, 3), ib_read(vbp, 4), ib_read(vbp, 5),
                ib_read(g_vs_addr, 0), ib_read(g_vs_addr, 1), ib_read(g_vs_addr, 2),
                ib_read(g_vs_addr, 3), ib_read(g_vs_addr, 4), ib_read(g_vs_addr, 5));
        dbg_ram("[XVSDIAG] c0 raw=%08X %08X %08X %08X c4 raw=%08X\n", g_xe_regs[0x4000], g_xe_regs[0x4001], g_xe_regs[0x4002], g_xe_regs[0x4003], g_xe_regs[0x4010]);
        { int nan_c = 0, zero_c = 0, val_c = 0; char lst[400]; int k = 0;
          for (int c = 0; c < 256; ++c) { uint32_t w0 = g_xe_regs[0x4000 + c*4];
            bool allz = !(g_xe_regs[0x4000+c*4]|g_xe_regs[0x4001+c*4]|g_xe_regs[0x4002+c*4]|g_xe_regs[0x4003+c*4]);
            if ((w0 & 0x7F800000u) == 0x7F800000u && (w0 & 0x7FFFFFu)) nan_c++; else if (allz) zero_c++; else { val_c++; if (k < 360) k += snprintf(lst+k, sizeof lst-k, " c%d", c); } }
          lst[k] = 0;
          dbg_ram("[XVSDIAG] VS consts: NaN=%d zero=%d valued=%d:%s\n", nan_c, zero_c, val_c, lst); }
        { static const int cs[] = {0,1,2,3,12,13,14,15,16,17,18,19,28,29,30,31,36,37,38,39,40,45,48,49,111,255};
          for (int c : cs) { auto f=[](uint32_t u){float x; memcpy(&x,&u,4); return x;};
            dbg_ram("[XVSDIAG]   c%-3d = %08X %08X %08X %08X  (%g %g %g %g)\n", c,
              g_xe_regs[0x4000+c*4],g_xe_regs[0x4001+c*4],g_xe_regs[0x4002+c*4],g_xe_regs[0x4003+c*4],
              f(g_xe_regs[0x4000+c*4]),f(g_xe_regs[0x4001+c*4]),f(g_xe_regs[0x4002+c*4]),f(g_xe_regs[0x4003+c*4])); } }
        if (g_xvs_draws == 1) {   // one-shot: find NaN-filled matrices in guest RAM (camera?)
            int found = 0; uint32_t run = 0, start = 0;
            for (uint32_t a = 0x82000000u; a < 0xA0000000u && found < 24; a += 4) {
                uint32_t w = ib_read(a, 0);
                bool nan = (w == 0xFFC00000u || w == 0x7FC00000u);
                if (nan) { if (!run) start = a; ++run; }
                else { if (run >= 9) { dbg_ram("[NANSCAN] run of %u NaN dwords at 0x%08X\n", run, start); ++found; } run = 0; }
            }
            dbg_ram("[NANSCAN] done, %d runs\n", found);
        }
        dbg_ram("[XVSDIAG] v0 pos=(%g %g %g %g) v1 pos=(%g %g %g %g) n=%u\n",
                buf[0].pos[0], buf[0].pos[1], buf[0].pos[2], buf[0].pos[3],
                buf[1].pos[0], buf[1].pos[1], buf[1].pos[2], buf[1].pos[3], n);
    }
    uint32_t prim = draw_initiator & 0x3F;
    uint32_t tint_seed = (g_vs_addr ^ (dma_base * 2654435761u)) * 2246822519u;
    float tint[4] = { 0.3f + ((tint_seed >> 8) & 0xFF) / 400.0f, 0.3f + ((tint_seed >> 16) & 0xFF) / 400.0f,
                      0.3f + ((tint_seed >> 24) & 0xFF) / 400.0f, 1.0f };
    // Xenos blend state for this draw -> premultiplied emit mode (see geom_emit_pm).
    // RB_BLENDCONTROL0 (0x2201): src[4:0], dst[12:8]; factors 0=ZERO 1=ONE 6=SRC_ALPHA
    // 7=ONE_MINUS_SRC_ALPHA. RB_COLOR_MASK (0x2104) low nibble = RT0 write mask.
    // Only replay draws aimed at the main 1280-wide framebuffer: RB_SURFACE_INFO (0x2000) pitch[13:0].
    // Offscreen passes (e.g. the 640-wide depth-clear / half-res targets) must not land on screen.
    // LSWTCS_XVS_ALLRT=1 replays everything.
    { static int allrt = -1; if (allrt < 0) { const char* e = getenv("LSWTCS_XVS_ALLRT"); allrt = (e && e[0] == '1') ? 1 : 0; }
      uint32_t pitch = g_xe_regs[0x2000] & 0x3FFF;
      if (!allrt && pitch != 1280) {
          static int nlog = 0; if (++nlog <= 8) dbg_ram("[XVSRT] skip draw to surface pitch %u (surf=0x%08X VS=0x%08X)\n", pitch, g_xe_regs[0x2000], g_vs_addr);
          return; } }
    enum { BM_OPAQUE, BM_ALPHA, BM_PREMUL, BM_ADD, BM_ADD_SA, BM_SKIP };
    int bm = BM_OPAQUE;
    { static int bl = -1; if (bl < 0) { const char* e = getenv("LSWTCS_XVS_BLEND"); bl = (e && e[0] == '0') ? 0 : 1; }
      if (bl) {
        uint32_t bc = g_xe_regs[0x2201], src = bc & 0x1F, dst = (bc >> 8) & 0x1F;
        if ((g_xe_regs[0x2104] & 0xF) == 0) bm = BM_SKIP;
        else if (src == 1 && dst == 0) bm = BM_OPAQUE;
        else if (src == 6 && dst == 7) bm = BM_ALPHA;
        else if (src == 1 && dst == 7) bm = BM_PREMUL;
        else if (src == 1 && dst == 1) bm = BM_ADD;
        else if (src == 6 && dst == 1) bm = BM_ADD_SA;
        else bm = BM_SKIP;
        static int nlog = 0;
        if (bm == BM_SKIP && ++nlog <= 20) dbg_ram("[XVSBLEND] skip draw: blend=0x%08X mask=0x%X (src=%u dst=%u)\n", bc, g_xe_regs[0x2104], src, dst);
        if (bm == BM_SKIP) return;
      } }
    // Xenos viewport transform (Xenia: PA_CL_VTE_CNTL 0x2206 + PA_CL_VPORT_* 0x210F..0x2114):
    // optional W-divide (VTX_XY_FMT/VTX_Z_FMT = already divided, VTX_W0_FMT = w holds 1/w), then
    // per-axis optional scale/offset -> SCREEN PIXELS; we map pixels to NDC for the replay. Draws
    // with the viewport transform disabled (full-screen backgrounds) output pixels directly.
    // LSWTCS_XVS_VTE=0 restores the old "output is clip space" assumption.
    static int vte_on = -1; if (vte_on < 0) { const char* e = getenv("LSWTCS_XVS_VTE"); vte_on = (e && e[0] == '0') ? 0 : 1; }
    const uint32_t vte = g_xe_regs[0x2206];
    auto regf = [](uint32_t r) { float f; uint32_t u = g_xe_regs[r]; memcpy(&f, &u, 4); return f; };
    const float vxs = regf(0x210F), vxo = regf(0x2110), vys = regf(0x2111), vyo = regf(0x2112), vzs = regf(0x2113), vzo = regf(0x2114);
    const float SW = 1280.0f, SH = 720.0f;
    auto emit = [&](const LswXvsVertex& v) {
        float w = v.pos[3];
        if (!(w > 1e-6f || w < -1e-6f)) w = 1.0f;
        float x, y, z;
        if (vte_on) {
            // VTX_W0_FMT=1: w output is the real W -> divide; =0: shader wrote 1/W -> multiply (Xenia).
            float rw = (vte & (1u << 10)) ? 1.0f / w : w;
            float px = v.pos[0], py = v.pos[1], pz = v.pos[2];
            if (!(vte & (1u << 8))) { px *= rw; py *= rw; }              // VTX_XY_FMT
            if (!(vte & (1u << 9))) pz *= rw;                           // VTX_Z_FMT
            float sx = ((vte & 1u) ? px * vxs : px) + ((vte & 2u) ? vxo : 0.f);
            float sy = ((vte & 4u) ? py * vys : py) + ((vte & 8u) ? vyo : 0.f);
            float sz = ((vte & 16u) ? pz * vzs : pz) + ((vte & 32u) ? vzo : 0.f);
            x = sx / (SW * 0.5f) - 1.0f;
            y = 1.0f - sy / (SH * 0.5f);
            z = sz;
        } else {
            x = v.pos[0] / w; y = v.pos[1] / w; z = 0.0f;
        }
        float c[4];
        // NU2 menu VS (xenia shdump 8870A45B4DED8DD5): o3 = vertex colour * c40, o0 = lit
        // normal, o1/o2 = fog terms. Prefer o3, fall back to o0.
        int ci = (v.interp_mask & 8) ? 3 : 0;
        if (!g_xvs_tint && v.has_color) {
            for (int i = 0; i < 4; ++i) c[i] = v.color[i] < 0.f ? 0.f : (v.color[i] > 1.f ? 1.f : v.color[i]);
        } else if (!g_xvs_tint && (v.interp_mask & (1u << ci))) {
            for (int i = 0; i < 4; ++i) c[i] = v.interp[ci][i] < 0.f ? 0.f : (v.interp[ci][i] > 1.f ? 1.f : v.interp[ci][i]);
        } else {
            for (int i = 0; i < 4; ++i) c[i] = tint[i];
        }
        switch (bm) {
            case BM_OPAQUE: geom_emit_pm(x, y, z, c[0], c[1], c[2], 1.0f); break;
            case BM_ALPHA:  geom_emit_pm(x, y, z, c[0] * c[3], c[1] * c[3], c[2] * c[3], c[3]); break;
            case BM_PREMUL: geom_emit_pm(x, y, z, c[0], c[1], c[2], c[3]); break;
            case BM_ADD:    geom_emit_pm(x, y, z, c[0], c[1], c[2], 0.0f); break;
            default:        geom_emit_pm(x, y, z, c[0] * c[3], c[1] * c[3], c[2] * c[3], 0.0f); break;  // ADD_SA
        }
    };
    auto tri = [&](uint32_t a, uint32_t b, uint32_t c) {
        if (a >= n || b >= n || c >= n) return;
        const LswXvsVertex &va = buf[a], &vb = buf[b], &vc = buf[c];
        if (!va.has_pos || !vb.has_pos || !vc.has_pos || va.killed || vb.killed || vc.killed) { g_xvs_dropped++; return; }
        emit(va); emit(vb); emit(vc); g_xvs_tris++;
    };
    switch (prim) {
        case 4:  for (uint32_t i = 0; i + 2 < n; i += 3) tri(i, i + 1, i + 2); break;           // triangle list
        case 5:  for (uint32_t i = 1; i + 1 < n; ++i) tri(0, i, i + 1); break;                   // triangle fan
        case 6:  for (uint32_t i = 0; i + 2 < n; ++i) (i & 1) ? tri(i + 1, i, i + 2) : tri(i, i + 1, i + 2); break; // strip
        case 8:  for (uint32_t i = 0; i + 2 < n; i += 3) {                                        // rectangle list
                     tri(i, i + 1, i + 2);
                     // 4th corner = v0 + v2 - v1, synthesised in a scratch slot
                     if (n + 1 <= 65535 && buf[i].has_pos && buf[i + 1].has_pos && buf[i + 2].has_pos) {
                         LswXvsVertex q = buf[i + 2];
                         for (int k = 0; k < 4; ++k) q.pos[k] = buf[i].pos[k] + buf[i + 2].pos[k] - buf[i + 1].pos[k];
                         emit(buf[i]); emit(buf[i + 2]); emit(q); g_xvs_tris++;
                     }
                 } break;
        case 13: for (uint32_t i = 0; i + 3 < n; i += 4) { tri(i, i + 1, i + 2); tri(i, i + 2, i + 3); } break; // quad list
        default: g_xvs_dropped++; break;
    }
    if ((g_xvs_draws % 2000) == 1) {
        const LswXvsVertex& v0 = buf[0];
        dbg_ram("[XVS] draw#%llu prim=%u n=%u tris=%llu dropped=%llu VS=0x%08X/%u v0.pos=(%.3f,%.3f,%.3f,%.3f) o0=(%.2f,%.2f,%.2f,%.2f) mask=0x%X\n",
                (unsigned long long)g_xvs_draws, prim, n, (unsigned long long)g_xvs_tris, (unsigned long long)g_xvs_dropped,
                g_vs_addr, g_vs_size, v0.pos[0], v0.pos[1], v0.pos[2], v0.pos[3],
                v0.interp[0][0], v0.interp[0][1], v0.interp[0][2], v0.interp[0][3], v0.interp_mask);
    }
}

// ── Translated-shader GPU path (LSWTCS_GPUDRAW=1): record draws for gpu_d3d12 replay ────────
// Each draw goes through the Xenia DXBC translator bridge (lsw_gpu_bridge.h); everything the
// draw reads is snapshotted into g_gpu_frame_build (lsw_gpu_frame.h), published at the swap.
#include "lsw_gpu_bridge.h"
#include "lsw_gpu_frame.h"
LswGpuFrame g_gpu_frame_build, g_gpu_frame_present, g_gpu_frame_render;
std::mutex g_gpu_frame_mtx;
// GPUPROF: host cost of each frame-pipeline stage in QPC ticks (GP_* indices), averaged per
// presented frame in the [PROF] line. Shared with gpu_d3d12.cpp (replay / present).
extern "C" { uint64_t g_gpuprof[GP_COUNT]; }
uint32_t g_gpu_offscreen_drops = 0, g_gpu_offscreen_pitch = 0;
bool g_gpu_frame_ready = false;
static int g_gpudraw_on = -1;
static bool gpudraw_on() {
    if (g_gpudraw_on < 0) { const char* e = getenv("LSWTCS_GPUDRAW"); g_gpudraw_on = (e && e[0] == '0') ? 0 : 1; }   // default ON
    return g_gpudraw_on == 1;
}
// EDRAM render targets on the GPU path (offscreen draws, depth-only draws, resolves).
// LSWTCS_GPURT=0: old behaviour (only 1280-pitch draws, straight to the backbuffer).
static bool gpurt_on() { static int v = -1; if (v < 0) { const char* e = getenv("LSWTCS_GPURT"); v = (e && e[0] == '0') ? 0 : 1; } return v == 1; }
// Records an EDRAM resolve (RB_MODECONTROL copy mode) into the draw stream, following Xenia
// draw_util::GetResolveInfo: rectangle from the 3 vertices in vertex fetch 0 (+ window offset),
// clamped to the window scissor, aligned to 8.
static void gpu_record_resolve(const uint32_t* rect_raw) {   // rect_raw: the 6 rectangle dwords as pass 1 of the CP split read them, or null
    if (!gpudraw_on() || !gpurt_on()) return;
    uint32_t ctl = g_xe_regs[0x2318];
    LswGpuDrawRec r{};
    r.kind = 1; r.edram_mode = 6;
    r.surf_info = g_xe_regs[0x2000]; r.depth_info = g_xe_regs[0x2002];
    r.rs_src = ctl & 7; r.rs_sample = (ctl >> 4) & 7; r.rs_copy_cmd = (ctl >> 20) & 3;
    static const uint32_t color_info_reg[4] = {0x2001, 0x2003, 0x2004, 0x2005};
    r.color_info = g_xe_regs[color_info_reg[r.rs_src < 4 ? r.rs_src : 0]];
    r.rs_clear_color = (ctl >> 8) & 1; r.rs_clear_depth = (ctl >> 9) & 1;
    r.rs_color_clear = g_xe_regs[0x231E]; r.rs_color_clear_lo = g_xe_regs[0x231F]; r.rs_depth_clear = g_xe_regs[0x231D];
    // Rectangle.
    uint32_t vf0 = g_xe_regs[0x4800], vf1 = g_xe_regs[0x4801];
    int32_t x0, y0, x1, y1;
    // Scissor as Xenia draw_util::GetScissor: window scissor + window offset (unless TL bit 31,
    // window_offset_disable), intersected with the screen scissor, clamped at 0. Predicated tiling
    // moves each tile into EDRAM space through the window offset.
    uint32_t tl = g_xe_regs[0x2081], br = g_xe_regs[0x2082], wo = g_xe_regs[0x2080];
    int32_t wox = int32_t(wo << 17) >> 17, woy = int32_t((wo >> 16) << 17) >> 17;
    int32_t sx0 = tl & 0x3FFF, sy0 = (tl >> 16) & 0x3FFF, sx1 = br & 0x3FFF, sy1 = (br >> 16) & 0x3FFF;
    if (!(tl & 0x80000000u)) { sx0 += wox; sx1 += wox; sy0 += woy; sy1 += woy; }
    { uint32_t stl = g_xe_regs[0x200E], sbr = g_xe_regs[0x200F];
      int32_t ssx0 = int32_t(stl << 17) >> 17, ssy0 = int32_t((stl >> 16) << 17) >> 17;
      int32_t ssx1 = int32_t(sbr << 17) >> 17, ssy1 = int32_t((sbr >> 16) << 17) >> 17;
      if (sbr) { sx0 = std::max(sx0, ssx0); sy0 = std::max(sy0, ssy0); sx1 = std::min(sx1, ssx1); sy1 = std::min(sy1, ssy1); } }
    sx0 = std::max(sx0, 0); sy0 = std::max(sy0, 0); sx1 = std::max(sx1, sx0); sy1 = std::max(sy1, sy0);
    { static int nl = 0; if (wo && ++nl <= 12) dbg_ram("[GPURES-SC] wo=%d,%d wsc=0x%08X..0x%08X screen=0x%08X..0x%08X vtxwo=%u -> scissor %d,%d..%d,%d\n",
                                                      wox, woy, tl, br, g_xe_regs[0x200E], g_xe_regs[0x200F], (g_xe_regs[0x2205] >> 16) & 1, sx0, sy0, sx1, sy1); }
    if ((vf0 & 3) == 3 && ((vf1 >> 2) & 0xFFFFFF) == 6) {
        uint32_t a = (vf0 & ~3u) & 0x1FFFFFFFu, endian = vf1 & 3;
        float half = (g_xe_regs[0x2302] & 1) ? 0.0f : 0.5f;   // PA_SU_VTX_CNTL pix_center kD3DZero
        int32_t fx[6];
        for (int i = 0; i < 6; ++i) {
            uint32_t raw = rect_raw ? rect_raw[i] : *(const uint32_t*)(g_base + 0x80000000ull + a + i * 4);   // guest bytes as stored
            uint32_t v;
            switch (endian) {
                case 1: v = ((raw & 0x00FF00FFu) << 8) | ((raw >> 8) & 0x00FF00FFu); break;   // k8in16
                case 2: v = __builtin_bswap32(raw); break;                                    // k8in32
                case 3: v = (raw << 16) | (raw >> 16); break;                                 // k16in32
                default: v = raw; break;
            }
            float f; memcpy(&f, &v, 4);
            fx[i] = int32_t((f + half) * 256.0f);
        }
        x0 = (std::min(std::min(fx[0], fx[2]), fx[4]) + 127) >> 8;
        y0 = (std::min(std::min(fx[1], fx[3]), fx[5]) + 127) >> 8;
        x1 = (std::max(std::max(fx[0], fx[2]), fx[4]) + 127) >> 8;
        y1 = (std::max(std::max(fx[1], fx[3]), fx[5]) + 127) >> 8;
        if (g_xe_regs[0x2205] & (1u << 16)) {                  // vtx_window_offset_enable
            x0 += wox; x1 += wox; y0 += woy; y1 += woy;
        }
        x0 = std::clamp(x0, sx0, sx1); x1 = std::clamp(x1, sx0, sx1);
        y0 = std::clamp(y0, sy0, sy1); y1 = std::clamp(y1, sy0, sy1);
    } else {
        x0 = sx0; y0 = sy0; x1 = sx1; y1 = sy1;
    }
    x0 &= ~7; y0 &= ~7; x1 = (x1 + 7) & ~7; y1 = (y1 + 7) & ~7;
    int32_t pitch = int32_t(r.surf_info & 0x3FFF) & ~7;
    if (x1 > pitch) { x1 = pitch; if (x0 > x1) x0 = x1; }
    r.rs_rect[0] = x0; r.rs_rect[1] = y0; r.rs_rect[2] = x1; r.rs_rect[3] = y1;
    // Destination.
    uint32_t dpitch = g_xe_regs[0x231A], dinfo = g_xe_regs[0x231B];
    r.rs_dest = g_xe_regs[0x2319] & 0x1FFFFFFFu;
    r.rs_dest_pitch = dpitch & 0x3FFF; r.rs_dest_height = (dpitch >> 16) & 0x3FFF;
    r.rs_dest_fmt = (dinfo >> 7) & 0x3F;
    // copy_dest_swap (bit 24): red/blue exchanged on colour resolves (depth: one component, never swapped; Xenia
    // draw_util GetResolveInfo). Ignored until 2026-10-10, when the repaired texture-format switch sub_8231B770 made the
    // game ask for real A8R8G8B8 resolve targets (with swap) instead of a garbage format: everything resolved turned blue.
    r.rs_dest_swap = r.rs_src < 4 ? (dinfo >> 24) & 1 : 0;
    r.rs_dest_x = x0; r.rs_dest_y = y0;                        // Xenia: the rectangle lands at (x0, y0) in the destination
    g_gpu_frame_build.draws.push_back(r);
    static std::unordered_map<uint32_t, int> per_dest; static int n = 0; ++n;
    if (++per_dest[r.rs_dest] <= 3)
        dbg_ram("[GPURES] #%d src=%u sample=%u cmd=%u rect=%d,%d..%d,%d surf=0x%08X col=0x%08X dep=0x%08X -> dest=0x%08X %ux%u fmt=%u clr(c=%u d=%u) vf0=%08X/%08X\n",
                n, r.rs_src, r.rs_sample, r.rs_copy_cmd, x0, y0, x1, y1, r.surf_info, r.color_info, r.depth_info,
                r.rs_dest, r.rs_dest_pitch, r.rs_dest_height, r.rs_dest_fmt, r.rs_clear_color, r.rs_clear_depth, vf0, vf1);
}
// ── Shared-memory residency, tracked at record time (4 KB pages) ─────────────────────────────
// GPU shared memory mirrors guest physical memory 1:1, so residency is tracked per page: the content
// hash last uploaded. A draw's vertex ranges are split into pages; changed pages are uploaded in
// coalesced runs, unchanged ones not at all. Deciding here, from guest memory, means unchanged vertex
// data is never copied into the frame arena nor hashed at replay. Pages are hashed once per walk
// epoch (guest memory cannot change inside one walk except through the hooks that bump the epoch:
// guest interrupt callbacks, tile-drain yields, CP memory writes). Earlier model (exact ranges keyed
// by start, overlap eviction) re-uploaded ~8 MB per hub frame: draws using overlapping slices of one
// buffer evicted each other every frame.
// A published frame that is replaced before it was replayed hands its uploads to the next frame
// (gpu_shm_carry_uploads). DIAG LSWTCS_SHMALWAYS=1: upload every page of every range every draw.
static constexpr uint32_t kShmPageShift = 12, kShmPageSize = 1u << kShmPageShift, kShmPages = 0x20000000u >> kShmPageShift;
struct GpuShmPage { uint64_t hash; uint32_t epoch; uint32_t valid; uint32_t frame; uint16_t stable; uint16_t faults; };   // stable: frames unchanged (saturates), faults: write-watch faults (pw_required backoff)
static std::vector<GpuShmPage> g_shm_pages;
static uint32_t g_shm_epoch = 1;
// Epoch sources (GPUPROF attribution of mid-frame page changes): 0 = walk start, 1 = after a guest
// interrupt callback, 2 = after a tile-drain yield.
static int g_shm_epoch_src = 0;
static inline void gpu_shm_new_epoch(int src) { ++g_shm_epoch; ++g_gpuprof[GP_N_EPOCH]; if (src == 1) ++g_gpuprof[GP_N_EPOCH_ISR]; g_shm_epoch_src = src; }
static void gpu_shm_invalidate(uint32_t phys) {   // a CP write landed here: rehash before trusting the page
    if (!g_shm_pages.empty() && phys < 0x20000000u) g_shm_pages[phys >> kShmPageShift].epoch = 0;
}
// ── Page write-watch (Switch, LSWTCS_PAGEWATCH=1) ──────────────────────────────────────────────────────────────
// Replaces the per-frame hash of long-static vertex/index pages with a write notification. A page the draws
// reference that has not changed for kShmStableFrames frames (doubled per earlier fault, pw_required) is made
// read-only (svcSetMemoryPermission on 4 KB); the first guest store into it raises a data abort, the exception entry
// in platform_switch.cpp (lsw_fault_handler -> lsw_pagewatch_fault, on the faulting thread) marks the page dirty,
// makes it writable again and resumes the store. The CP thread sees PW_DIRTY at the page's next reference, copies
// it (one hash, to seed change detection) and the page is back to per-frame hashing until it is stable again.
// Hashing the ~1,050 pages a hub frame references cost 2.4 ms of the CP thread (cold DRAM reads while the GPU
// saturates memory, 2026-12-21); the watch reads nothing. Age alone is never trusted (the LSWTCS_VHASH_PERIOD
// lesson): a page counts as unchanged only while it is read-only, and every write to it is a fault we see.
// Needs the 512 MB guest range mapped as AliasCodeData (svcMapProcessCodeMemory + svcSetProcessMemoryPermission in
// lsw_switch_guest_window): the code-memory mapping (state GeneratedCode) refuses svcSetMemoryPermission. The first
// protected page runs a self-test (a store into it from the CP thread must fault and resume); no fault = watch off.
// States: PW_OFF (writable, hashed), PW_CLEAN (read-only, unchanged since protected), PW_DIRTY (a fault made it
// writable: copy at the next reference), PW_CLEAN_UPLOAD (read-only and unchanged, but the render side lost its
// copy, gpu_shm_reset: upload once, stay watched). LSWTCS_PAGEWATCH_MAX (default 4096 pages = 16 MB) caps the
// read-only pages: each isolated one splits kernel memory blocks (an application has ~20,000). Watched pages no draw
// referenced for 600 frames are released (pw_sweep).
enum : uint8_t { PW_OFF = 0, PW_CLEAN = 1, PW_DIRTY = 2, PW_CLEAN_UPLOAD = 3 };
static constexpr uint32_t kShmStableFrames = 8;
static std::atomic<uint8_t> g_pw_state[kShmPages];
static std::atomic<uint32_t> g_pw_watched{0};
static std::atomic<uint64_t> g_pw_faults{0}, g_pw_fault_ns{0}, g_pw_stale{0};
static bool g_pw_on = false, g_pw_exhausted = false, g_pw_tested = false;
static uint32_t g_pw_max = 4096;
static std::vector<uint32_t> g_pw_list;   // CP thread: pages protected so far (consumed entries dropped by pw_sweep)
#ifdef __SWITCH__
extern "C" int lsw_switch_guest_reprotectable(void);                            // platform_switch.cpp
extern "C" uint32_t lsw_switch_page_protect(void* p, size_t n, int writable);   // svcSetMemoryPermission, returns rc
extern "C" int lsw_switch_page_writable(const void* p);                         // svcQueryMemory: permission has W
#endif
static inline uint8_t* pw_page_ptr(uint32_t p) { return g_base + 0x80000000ull + (size_t(p) << kShmPageShift); }
static inline uint32_t pw_required(uint16_t faults) { return kShmStableFrames << (faults < 7 ? faults : 7); }   // 8..1024 frames
// On the faulting thread, from the exception entry (platform_switch.cpp), for a write permission fault at far.
// Returns 1 = resume the store (the page is writable now), 0 = not ours. No allocation, no printf here.
extern "C" int lsw_pagewatch_fault(uint64_t far) {
    const uint64_t base = (uint64_t)g_base + 0x80000000ull;
    if (!g_pw_on || far < base || far >= base + 0x20000000ull) return 0;
    const uint64_t t0 = gp_now();
    const uint32_t p = uint32_t((far - base) >> kShmPageShift);
    const uint8_t prev = g_pw_state[p].exchange(PW_DIRTY);
    if (prev == PW_CLEAN || prev == PW_CLEAN_UPLOAD) {
#ifdef __SWITCH__
        lsw_switch_page_protect(pw_page_ptr(p), kShmPageSize, 1);
#endif
        g_pw_watched.fetch_sub(1);
    } else if (prev == PW_OFF) {
        // Raised while the page was read-only, delivered after another thread's fault had already released it (the
        // kernel runs one user exception at a time) and the CP thread consumed the dirty mark, or after pw_sweep's
        // release: make sure the page is writable, the extra copy is harmless.
        ++g_pw_stale;
#ifdef __SWITCH__
        if (!lsw_switch_page_writable(pw_page_ptr(p))) lsw_switch_page_protect(pw_page_ptr(p), kShmPageSize, 1);
#endif
    }
    ++g_pw_faults; g_pw_fault_ns += gp_now() - t0;
    return 1;
}
static bool pw_enabled() {
    static int v = -1;
    if (v < 0) {
        const char* e = getenv("LSWTCS_PAGEWATCH");
        v = (e && e[0] == '1') ? 1 : 0;
#ifdef __SWITCH__
        if (v && !lsw_switch_guest_reprotectable()) { dbg_ram("[PAGEWATCH] off: the 512 MB guest range is code memory, not reprotectable (see [NX] guest window)\n"); v = 0; }
#else
        v = 0;
#endif
        if (const char* m = getenv("LSWTCS_PAGEWATCH_MAX")) { int n = atoi(m); if (n > 0) g_pw_max = uint32_t(n); }
        g_pw_on = v != 0;
        if (g_pw_on) dbg_ram("[PAGEWATCH] on: vertex/index pages unchanged for %u+ frames become read-only instead of hashed (max %u pages)\n", kShmStableFrames, g_pw_max);
    }
    return g_pw_on;
}
static void pw_release_all() {
#ifdef __SWITCH__
    for (uint32_t q : g_pw_list) { uint8_t e = PW_CLEAN; if (g_pw_state[q].compare_exchange_strong(e, PW_OFF)) lsw_switch_page_protect(pw_page_ptr(q), kShmPageSize, 1);
                                   e = PW_CLEAN_UPLOAD; if (g_pw_state[q].compare_exchange_strong(e, PW_OFF)) lsw_switch_page_protect(pw_page_ptr(q), kShmPageSize, 1); }
#endif
    g_pw_list.clear(); g_pw_watched.store(0);
}
static bool pw_protect(uint32_t p) {   // CP thread; the page is PW_OFF and has been stable long enough
#ifdef __SWITCH__
    if (!g_pw_on) return false;
    uint8_t exp = PW_OFF;
    if (!g_pw_state[p].compare_exchange_strong(exp, PW_CLEAN)) return false;
    const uint32_t rc = lsw_switch_page_protect(pw_page_ptr(p), kShmPageSize, 0);
    if (rc != 0) {   // the page is still writable, so no fault can have raced this
        g_pw_state[p].store(PW_OFF);
        if (!g_pw_exhausted) { g_pw_exhausted = true; dbg_ram("[PAGEWATCH] svcSetMemoryPermission(R) failed rc=0x%X with %u pages read-only: no more pages protected\n", rc, g_pw_watched.load()); }
        return false;
    }
    g_pw_watched.fetch_add(1); g_pw_list.push_back(p); ++g_gpuprof[GP_N_PWPROT];
    return true;
#else
    (void)p; return false;
#endif
}
static void pw_selftest(uint32_t p) {   // right after the first pw_protect: a store from this thread must fault and resume
    g_pw_tested = true;
    volatile uint8_t* q = pw_page_ptr(p);
    const uint8_t v = *q;
    *q = v;   // read-only page: data abort -> lsw_pagewatch_fault makes it writable -> the store is re-executed
    const uint8_t s = g_pw_state[p].load();
    if (s == PW_DIRTY && g_pw_faults.load() >= 1) {
        dbg_ram("[PAGEWATCH] self-test passed: the store faulted, was resumed, page writable again (%llu ns in the handler)\n", (unsigned long long)g_pw_fault_ns.load());
    } else {
        dbg_ram("[PAGEWATCH] self-test FAILED: a store into a read-only page raised no fault (state %u, faults %llu): watch off, hashing kept\n", s, (unsigned long long)g_pw_faults.load());
        g_pw_on = false;
        pw_release_all();
    }
}
static void pw_sweep() {   // CP thread, every 600 frames: drop consumed entries, release pages no draw referenced lately
    static uint32_t last = 0;
    if (g_shm_frame - last < 600) return;
    last = g_shm_frame;
    size_t w = 0; uint32_t released = 0;
    for (size_t i = 0; i < g_pw_list.size(); ++i) {
        const uint32_t p = g_pw_list[i];
        const uint8_t s = g_pw_state[p].load();
        if (s == PW_OFF || s == PW_DIRTY) continue;
        if (s == PW_CLEAN && g_shm_frame - g_shm_pages[p].frame > 600) {
            uint8_t e = PW_CLEAN;
            if (g_pw_state[p].compare_exchange_strong(e, PW_OFF)) {
#ifdef __SWITCH__
                lsw_switch_page_protect(pw_page_ptr(p), kShmPageSize, 1);
#endif
                g_pw_watched.fetch_sub(1); ++released; continue;
            }
        }
        g_pw_list[w++] = p;
    }
    g_pw_list.resize(w);
    if (released) dbg_ram("[PAGEWATCH] released %u read-only pages no draw referenced for 600 frames, %u still watched\n", released, g_pw_watched.load());
}
static void pw_reset_all() {   // gpu_shm_reset: the render side lost every page; watched ones upload once, stay watched
    if (!g_pw_on) return;
    for (uint32_t p : g_pw_list) { uint8_t e = PW_CLEAN; g_pw_state[p].compare_exchange_strong(e, PW_CLEAN_UPLOAD); }
}
// LSWTCS_PAGEHASH: 2 = CRC32C instructions (default where available: Switch), 1 = XXH3 (SIMD: AVX2 on PC, NEON on
// Switch; the PC default), 0 = the scalar lsw_hash_bytes (A/B).
static inline uint64_t shm_hash_page(const uint8_t* src) {
    static int hm = -1; if (hm < 0) { const char* e = getenv("LSWTCS_PAGEHASH"); hm = e ? atoi(e) : (LSW_HAVE_CRC32 ? 2 : 1); if (hm == 2 && !LSW_HAVE_CRC32) hm = 1; }
#if LSW_HAVE_CRC32
    return hm == 2 ? lsw_hash_page_crc(src, kShmPageSize) : hm ? XXH3_64bits(src, kShmPageSize) : lsw_hash_bytes(src, kShmPageSize);
#else
    return hm ? XXH3_64bits(src, kShmPageSize) : lsw_hash_bytes(src, kShmPageSize);
#endif
}
static void gpu_shm_reset() { for (GpuShmPage& p : g_shm_pages) p.valid = 0; pw_reset_all(); }
// LSWTCS_SHMLATE=1 (opt-in): a vertex page that changes mid-frame reaches every draw of the frame. The walk
// reads guest memory when it records a draw, the 360's GPU reads it later: the game rewrites dynamic vertex pages after
// the IB that uses them was walked (0.5-1.8 pages per frame at Kashyyyk, [GPUPROF] "changed mid-frame"), so the draws
// recorded before the change may draw older bytes than the 360 would. On a mid-frame change the new bytes are written over this frame's
// earlier arena copies of the page and uploaded in the frame's prelude, before any draw. Written for the Yoda spike
// (2026-10-12), which turned out to be out-of-bounds vertex fetches (LSWTCS_VFETCHCLAMP, xenia-canary *_fetch.cc), not
// this: unmeasured on hardware, so off by default.
static std::unordered_map<uint32_t, std::vector<uint32_t>> g_shm_copies;   // page -> arena offsets of its copies this frame
static uint32_t g_shm_copies_frame = 0;
static bool shm_late_on() { static const bool on = [] { const char* e = getenv("LSWTCS_SHMLATE"); return e && e[0] == '1'; }(); return on; }
// Appends upload runs for the guest physical range [a, a + sz) to f.ranges.
static void gpu_shm_track(LswGpuFrame& f, uint32_t a, uint32_t sz) {
    static int always = -1; if (always < 0) { const char* e = getenv("LSWTCS_SHMALWAYS"); always = (e && e[0] == '1') ? 1 : 0; }
    if (g_shm_pages.empty()) g_shm_pages.assign(kShmPages, GpuShmPage{0, 0, 0, 0});
    const bool pw = pw_enabled();   // page write-watch (above): long-static pages are read-only instead of hashed
    if (pw) pw_sweep();
    const uint8_t* phys = g_base + 0x80000000ull;
    uint32_t p0 = a >> kShmPageShift, p1 = (a + sz - 1) >> kShmPageShift, run = UINT32_MAX;
    const bool late = shm_late_on();
    if (late && g_shm_copies_frame != g_shm_frame) { g_shm_copies.clear(); g_shm_copies_frame = g_shm_frame; }
    auto flush = [&](uint32_t pend) {
        uint32_t start = run << kShmPageShift, bytes = (pend - run) << kShmPageShift;
        LswGpuRange rg{start, bytes, f.alloc_uninit(bytes, 16)};
        memcpy(f.arena.data() + rg.arena_off, phys + start, bytes);
        f.ranges.push_back(rg);
        if (late) for (uint32_t q = run; q < pend; ++q) g_shm_copies[q].push_back(rg.arena_off + ((q - run) << kShmPageShift));
        g_gpuprof[GP_VBYTES] += bytes;
        run = UINT32_MAX;
    };
    // LSWTCS_SHMONCE (default on): a page is hashed at most once per frame. The world is drawn in tiles
    // and every tile-drain yield starts a new epoch (~75 per hub frame), so the same static vertex and
    // index pages were hashed up to 3 times a frame: 1146 of 2179 page hashes per hub frame were such
    // re-hashes and none ever found a mid-frame change (Eden, 2026-10-08). A page a CP write landed on
    // (gpu_shm_invalidate: epoch 0) is still re-hashed. Only pages unchanged for kShmStableFrames
    // frames are skipped: CPU-written dynamic vertex pages (dust/footstep particles while a character
    // runs) ARE rewritten mid-frame, and skipping them replayed stale vertices (stretched default-texture
    // shards in hub/levels, 2026-10-08). =0: per epoch, as before (the GPUPROF "changed mid-frame"
    // counter needs it).
    static int once = -1; if (once < 0) { const char* e = getenv("LSWTCS_SHMONCE"); once = (e && e[0] == '0') ? 0 : 1; }
    // LSWTCS_VHASH_PERIOD (default 1 = every frame): with N > 1 a page unchanged for kShmStableFrames frames is
    // re-hashed only every N-th frame (staggered by page number). Hashing the ~1,060 pages (4.3 MB) a hub frame
    // references cost ~2.1 ms of core 0 per frame on the Switch (sampling profile 2026-12-20) although almost none of
    // them ever change, so N=4 was the default for a day. WRONG for ring-allocated dynamic vertex data: the game's
    // particle pool rewrites a page only when the ring wraps, the page counts as long-static in between, and a wrap
    // that lands on an off-turn frame replays the previous lap's particles for up to N-1 frames (force sparkles
    // cycling between two particle sets, hub, 2026-12-21; bisected with CP thread / constant reuse / sub-resolve
    // off, fixed by N=1). With the CP thread (LSWTCS_CPTHREAD=1) the hashing runs on core 2, off the frame's critical
    // path, so every-frame hashing costs nothing visible. Pages a CP write landed on (epoch 0) and pages that changed
    // recently are hashed every frame in any mode, and every page in the 3 frames after a burst of file reads.
    static int period = -1; if (period < 0) { const char* e = getenv("LSWTCS_VHASH_PERIOD"); period = e ? atoi(e) : 1; if (period < 1) period = 1; }
    static uint32_t io_frame = 0, burst_until = 0; static uint64_t io_last = 0;
    if (io_frame != g_shm_frame) {
        io_frame = g_shm_frame;
        const uint64_t io = g_file_bytes_read.load();
        if (io - io_last > (256u << 10)) burst_until = g_shm_frame + 3;
        io_last = io;
    }
    const bool stagger = period > 1 && g_shm_frame >= burst_until;
    for (uint32_t p = p0; p <= p1; ++p) {
        GpuShmPage& pg = g_shm_pages[p];
        bool dirty = always != 0;
        const uint8_t ws = pw ? g_pw_state[p].load(std::memory_order_acquire) : uint8_t(PW_OFF);
        if (ws == PW_CLEAN) {   // read-only and no store since: unchanged, nothing read
            pg.frame = g_shm_frame; pg.epoch = g_shm_epoch; ++g_gpuprof[GP_N_PWHIT];
        } else if (ws == PW_CLEAN_UPLOAD) {   // unchanged, but the render side lost its copy (gpu_shm_reset): upload once
            pg.frame = g_shm_frame; pg.epoch = g_shm_epoch; dirty = true; ++g_gpuprof[GP_N_PWUPLOAD];
            uint8_t e = PW_CLEAN_UPLOAD; g_pw_state[p].compare_exchange_strong(e, PW_CLEAN);
        } else if (ws == PW_DIRTY) {   // a store faulted since the page was protected: copy, hash once, per-frame hashing again
            pg.hash = shm_hash_page(phys + (size_t(p) << kShmPageShift)); pg.valid = 1; pg.stable = 0; if (pg.faults < 0xFFFF) ++pg.faults;
            pg.frame = g_shm_frame; pg.epoch = g_shm_epoch; dirty = true; ++g_gpuprof[GP_N_PWDIRTY];
            g_pw_state[p].store(PW_OFF);   // the page is writable (the fault handler saw to it)
        } else if (stagger && pg.frame != g_shm_frame && pg.epoch != 0 && pg.valid && pg.stable >= kShmStableFrames &&
            ((g_shm_frame + p) % uint32_t(period)) != 0) {
            pg.frame = g_shm_frame; pg.epoch = g_shm_epoch;   // long-static page, not its turn: taken as unchanged
            ++g_gpuprof[GP_N_PAGESKIP];
        } else if (pg.epoch != g_shm_epoch &&
            !(once && pg.frame == g_shm_frame && pg.epoch != 0 && pg.valid && pg.stable >= kShmStableFrames)) {
            const uint8_t* src = phys + (size_t(p) << kShmPageShift);
            uint64_t h = shm_hash_page(src);
            ++g_gpuprof[GP_N_PAGEHASH];
            if (pg.frame == g_shm_frame) { ++g_gpuprof[GP_N_REHASH]; if (pg.valid && pg.hash != h) { ++g_gpuprof[GP_N_MIDCHANGE]; ++g_gpuprof[GP_N_MID_WALK + g_shm_epoch_src];
                if (late) {   // LSWTCS_SHMLATE: the earlier draws of this frame get the new bytes too
                    std::vector<uint32_t>& copies = g_shm_copies[p];
                    for (uint32_t off : copies) memcpy(f.arena.data() + off, src, kShmPageSize);
                    LswGpuRange rg{p << kShmPageShift, kShmPageSize, f.alloc_uninit(kShmPageSize, 16)};
                    memcpy(f.arena.data() + rg.arena_off, src, kShmPageSize);
                    f.prelude.push_back(rg);
                    copies.push_back(rg.arena_off);
                    static int nl = 0; if (++nl <= 40)
                        dbg_ram("[SHMLATE] page %08X changed mid-frame (epoch source %d): %zu earlier copies patched + prelude upload\n",
                                p << kShmPageShift, g_shm_epoch_src, copies.size() - 1);
                } } }
            const bool changed = !pg.valid || pg.hash != h;
            if (changed) pg.stable = 0;
            else if (pg.frame != g_shm_frame && pg.stable < 0xFFFF) ++pg.stable;
            pg.frame = g_shm_frame;
            if (changed) dirty = true;
            pg.hash = h; pg.valid = 1; pg.epoch = g_shm_epoch;
            // Write-watch: a page unchanged long enough (longer after each fault) becomes read-only instead of hashed.
            if (pw && !changed && !g_pw_exhausted && pg.stable >= pw_required(pg.faults) &&
                g_pw_watched.load(std::memory_order_relaxed) < g_pw_max && pw_protect(p) && !g_pw_tested)
                pw_selftest(p);
        }
        if (dirty) { if (run == UINT32_MAX) run = p; }
        else if (run != UINT32_MAX) flush(p);
    }
    if (run != UINT32_MAX) flush(p1 + 1);
}
static void gpu_shm_carry_uploads(const LswGpuFrame& from, LswGpuFrame& to) {
    std::vector<LswGpuRange> carried;
    uint64_t bytes = 0;
    for (const LswGpuRange& rg : from.prelude) bytes += rg.size;
    if (bytes > (256u << 20)) {   // replay is not running at all: stop carrying, start over
        dbg_ram("[SHMRES] %llu MB of unreplayed uploads: residency reset\n", (unsigned long long)(bytes >> 20));
        gpu_shm_reset();
        return;
    }
    auto carry = [&](const LswGpuRange& rg) {
        if (rg.arena_off == kLswRangeResident) return;
        LswGpuRange c = rg;
        c.arena_off = to.alloc_uninit(rg.size, 16);
        memcpy(to.arena.data() + c.arena_off, from.arena.data() + rg.arena_off, rg.size);
        carried.push_back(c);
    };
    for (const LswGpuRange& rg : from.prelude) carry(rg);
    for (const LswGpuRange& rg : from.ranges) carry(rg);
    carried.insert(carried.end(), to.prelude.begin(), to.prelude.end());
    to.prelude.swap(carried);
    static uint64_t n = 0; if (++n <= 10 || (n % 1000) == 0)
        dbg_ram("[SHMRES] published frame replaced before replay (#%llu): %zu uploads carried over\n", (unsigned long long)n, to.prelude.size());
}
// Returns true if the draw was recorded (caller then skips the CPU XVS path).
static bool gpu_record_draw_impl(uint32_t initiator, uint32_t dma_base, uint32_t dma_size,
                                 const uint8_t* inline_idx, uint32_t inline_words, uint32_t edram_mode, const CpSplitEv* ev);
static bool draw_admit(uint32_t initiator, uint32_t& topo, uint32_t& gs_type, bool& fan);
static bool cp_draw_pass1(CpSplitEv& ev, const uint8_t* inline_idx, uint32_t inline_words);
// DIAG wrapper: while the imlog_now window is open, log EVERY draw packet that reaches the recorder
// ([DRAWIN] prim, count, VS/PS address, mode) and whether it was recorded (rec=0 -> dropped/CPU path).
// ── Walk-time tile skipping (LSWTCS_TILESKIP, Switch; default on unless LSWTCS_GLUNTILE=0) ──────────────────
// Predicated tiling makes the ring run the same IB once per EDRAM tile (Eden hub 2026-10-09, [TILEIB]: one 41,883-dword
// IB, 222 draws + 3 resolves, three times with bin select 0x80000003 / 0x0C / 0x30; between the runs a small IB sets
// the window offset 0x2080, window scissor 0x2081/0x2082 and resolve destination 0x2319). The Switch replay draws
// only tile 0 of such a group (gl_backend.cpp plan_untile), so recording the later tiles' draws (shader lookup,
// constant copies, vertex hashing: ~2/3 of the GPU-command thread's record time) was wasted work. A later run of
// an IB already walked this frame under another bin select is recognised when every register the IB does not set
// before its first draw equals tile 0's entry value, the four per-tile registers apart; its draws are then recorded
// as copies of tile 0's records (tile_repeat) with this tile's viewport and scissor, which is all plan_untile reads
// from them (content keys come out equal because the copies point at the same arena data). Resolves are recorded as
// before. Register writes, resolves and the rest of the walk are unchanged.
static uint64_t g_bin_mask = 0xFFFFFFFFull, g_bin_select = 0xFFFFFFFFull;   // bin predication state (pm4_bin_packet)
#ifdef __SWITCH__
struct TileFfOp { uint32_t pos; uint16_t reg, n; uint8_t kind, mask; };   // kind: 0 register write (reg, n), 1 keep, 2 draw, 3 keep + every register must be right; mask: index in ff_masks, 0xFF not predicated
struct TileIbRec {
    std::vector<TileFfOp> ops;         // the IB's packets (tile_ff_note), for the short walk of the repeats
    std::vector<uint64_t> ff_masks;    // the distinct bin masks predicated packets were tested with
    std::vector<uint32_t> ff_list;     // built per repeat: positions to execute
    uint64_t ff_mask0 = 0, ff_mask1 = 0;         // bin mask at entry / at the end
    uint64_t ff_run = 0; uint32_t ff_from = ~0u;   // what ff_list was built for: masks executed, first copied draw
    bool ff_ok = false;
    std::vector<uint32_t> entry;       // register file at tile 0's IB entry, then VS / PS address and size
    std::vector<uint16_t> first_write; // per register: tile 0's draw index at the IB's first write of it (0xFFFF: never)
    std::vector<uint64_t> pkts;        // per draw packet of tile 0, as the walk saw it: initiator and index address
    std::vector<uint32_t> draws;       // per draw packet of tile 0: its record index, or UINT32_MAX if not recorded
    uint64_t bin_select = 0;
};
enum : uint32_t { kTskipRegs = 0x6000 + 4 };
static std::unordered_map<uint64_t, TileIbRec> g_tskip_ibs[2];   // by frame parity: pass 2 of the CP split may still hold the previous frame's records
static uint32_t g_tskip_frame = ~0u;
static TileIbRec* g_tskip_capture = nullptr;   // walking a first run: draws recorded normally and noted
static TileIbRec* g_tskip_repeat = nullptr;    // walking a repeat: draws become copies of tile 0's
static uint32_t g_tskip_q = 0;                 // draw packets of the current repeat so far (pass 2)
static uint32_t g_tskip_from = 0;              // current repeat: draws before this index are recorded normally
static bool g_tskip_broken = false;            // current repeat: its packets stopped matching tile 0's, the rest is recorded normally
static uint64_t g_tskip_plain = 0;             // repeat draws recorded normally
static uint64_t g_tskip_states = 0;              // copies whose viewport and system constants had to be computed
static uint64_t g_tskip_ibs_repeated = 0, g_tskip_ibs_rejected = 0, g_tskip_copies = 0, g_tskip_mismatch = 0;
// The capture (a 96 KB register-file snapshot per ring IB, a 24k-register compare at its first draw) is armed only
// while the scene tiles: a ring IB walked twice in one frame with another bin select arms it for 120 frames; the
// first tiled frame walks its repeats the old way. The hub never tiles (0 repeats) and paid ~1.5 ms a frame for the
// snapshots (CP thread profile 2026-12-22: memset + copy loop + compare loop). LSWTCS_TILESKIP_ALWAYS=1 keeps it armed.
static uint32_t g_tskip_armed_until = 0;       // frame until which the capture runs
static uint32_t g_tskip_suppress_until = 0;    // after a trial without an accepted repeat: no re-arming until this frame
static uint32_t g_tskip_backoff = 120;         // length of that suppression; doubles per failed trial, up to a minute
static bool g_tskip_trial_hit = false;         // an accepted repeat in the current armed period
static uint64_t g_tskip_arm_events = 0;
static bool tskip_armed() {
    static const bool always = [] { const char* e = getenv("LSWTCS_TILESKIP_ALWAYS"); return e && e[0] == '1'; }();
    if (always) return true;
    if (int32_t(g_tskip_armed_until - g_shm_frame) > 0) return true;
    if (g_tskip_armed_until && !g_tskip_trial_hit) {   // the armed period just ended without a hit: back off
        g_tskip_suppress_until = g_shm_frame + g_tskip_backoff; g_tskip_backoff = std::min<uint32_t>(g_tskip_backoff * 2, 3600);
    }
    g_tskip_armed_until = 0;
    return false;
}
static void tskip_arm(const char* why, uint32_t addr, uint32_t len) {
    if (int32_t(g_tskip_suppress_until - g_shm_frame) > 0) return;
    if (int32_t(g_tskip_armed_until - g_shm_frame) <= 0) g_tskip_trial_hit = false;
    g_tskip_armed_until = g_shm_frame + 120; ++g_tskip_arm_events;
    static int nl = 0; if (++nl <= 10) dbg_ram("[TILESKIP] frame %u: IB %08X/%u %s: capture armed\n", g_shm_frame, addr, len, why);
}
static bool tskip_on() {
    static const bool on = [] {
        const char* a = getenv("LSWTCS_TILESKIP"); const char* b = getenv("LSWTCS_GLUNTILE");
        return !(a && a[0] == '0') && !(b && b[0] == '0');
    }();
    return on;
}
static inline uint32_t tskip_state(uint32_t i) {
    if (i < 0x6000) return g_xe_regs[i];
    switch (i - 0x6000) { case 0: return g_vs_addr; case 1: return g_vs_size; case 2: return g_ps_addr; default: return g_ps_size; }
}
// Registers a repeat may differ in: the per-tile window (PA_SC_WINDOW_OFFSET/SCISSOR 0x2080-0x2082, 0x2319) and the
// cache-coherency range COHER_SIZE/BASE/STATUS_HOST 0x0A2F-0x0A31 (MakeCoherent before resolves; no effect on draws).
// The hub's main scene IB (41803 dwords, 2 tiles) was rejected ~every frame on COHER_SIZE_HOST alone (2026-12-22).
// RB_ALPHA_REF 0x210E: lsw_gpu_tile_state patches the copy's alpha_test_reference from this tile's registers.
static inline bool tskip_per_tile(uint32_t i) { return (i >= 0x2080 && i <= 0x2082) || i == 0x2319 || (i >= 0x0A2F && i <= 0x0A31) || i == 0x210E; }
static void tile_ff_begin(TileIbRec& r, uint32_t addr, uint32_t len, uint32_t from);
static bool g_tskip_memo = false;   // tile_skip_copy's previous result may be reused (cleared at every repeat's start)
static int tile_ff_mode();
// Ring-level IB about to be walked.
static void tile_skip_begin(uint32_t addr, uint32_t len) {
    g_tskip_capture = g_tskip_repeat = nullptr; g_tskip_fw = nullptr;
    if (!tskip_on() || len < 64) return;
    std::unordered_map<uint64_t, TileIbRec>& ibs = g_tskip_ibs[g_shm_frame & 1];
    static std::vector<TileIbRec> spare;         // records with their buffers (~400 KB each in a heavy level), reused
    if (g_tskip_frame != g_shm_frame) {
        for (auto& kv : ibs) if (!kv.second.entry.empty() && spare.size() < 12) spare.push_back(std::move(kv.second));
        ibs.clear(); g_tskip_frame = g_shm_frame;
    }
    const uint64_t key = (uint64_t(addr) << 32) | len;
    auto it = ibs.find(key);
    if (it == ibs.end()) {
        TileIbRec& r = ibs[key];
        r.bin_select = g_bin_select;
        if (!tskip_armed()) return;              // light record: only to notice a repeat
        if (!spare.empty()) {
            r = std::move(spare.back()); spare.pop_back(); r.bin_select = g_bin_select;
            r.ops.clear(); r.ff_masks.clear(); r.ff_list.clear(); r.pkts.clear(); r.draws.clear(); r.ff_ok = false; r.ff_from = ~0u;
        }
        r.entry.resize(kTskipRegs);
        memcpy(r.entry.data(), g_xe_regs, 0x6000 * 4);
        for (uint32_t i = 0x6000; i < kTskipRegs; ++i) r.entry[i] = tskip_state(i);
        r.first_write.assign(kTskipRegs, 0xFFFF);
        r.first_write[0x21FC] = 0;               // VGT_DRAW_INITIATOR: set by every draw itself
        g_tskip_fw = r.first_write.data(); g_tskip_pos = 0;
        g_tskip_capture = &r;
        if (tile_ff_mode()) { r.ff_ok = true; r.ff_mask0 = g_bin_mask; r.ops.reserve(len / 6); }
        return;
    }
    TileIbRec& r = it->second;
    if (r.entry.empty()) {                       // a repeat of a light record: arm the capture for the coming frames
        if (r.bin_select != g_bin_select) tskip_arm("repeated with another bin select", addr, len);
        return;
    }
    if (r.pkts.empty() || r.bin_select == g_bin_select) return;   // no draws to reuse / not another tile
    // Where the repeat starts to be the same: a register that differs now is harmless from the draw on before which the IB
    // writes it. All of this is known to the walk alone. Until 2026-12-26 it was one test (written before the FIRST draw,
    // found by comparing values) made from state that pass 2 filled in: in a heavy level pass 2 is still behind when the
    // next tile starts, so nothing was ever skipped (episode 6 level 3: 6,800 draws recorded for ~2,300).
    // Shader, fetch and bool constants the IB never writes: whatever tile 0 used is right for the repeat too.
    uint32_t from = 0, at = 0;
    for (uint32_t i = 0; i < kTskipRegs; ++i) {
        if (!(i & 63) && i < 0x6000 && !memcmp(g_xe_regs + i, r.entry.data() + i, 256)) { i += 63; continue; }
        if (tskip_state(i) == r.entry[i] || tskip_per_tile(i)) continue;
        const uint32_t fw = r.first_write[i];
        if (fw == 0xFFFF && i >= 0x4000 && i < 0x4A00) continue;
        if (fw > from) { from = fw; at = i; }
    }
    if (from >= r.pkts.size()) {
        ++g_tskip_ibs_rejected;
        static int nl = 0; if (++nl <= 12)
            printf("[TILESKIP] IB %08X/%u (%zu draws) not skipped: register 0x%04X is %08X, tile 0 had %08X, first written at draw %u\n",
                   addr, len, r.pkts.size(), at, tskip_state(at), r.entry[at], from);
        return;
    }
    g_tskip_from = from; g_tskip_pos = 0; g_tskip_broken = false;
    g_tskip_repeat = &r;
    tile_ff_begin(r, addr, len, from);
    if (cpsplit_on()) cp_ev_tile(3, &r, addr, len); else { g_tskip_q = 0; g_tskip_memo = false; }
    ++g_tskip_ibs_repeated;
    g_tskip_trial_hit = true; g_tskip_backoff = 120; g_tskip_armed_until = g_shm_frame + 120;   // an accepted repeat keeps the capture armed
}
// End of a repeat: every draw packet of it must have had a tile-0 record to copy (pass 2 of the CP split).
static void tile_skip_check(TileIbRec& r, uint32_t addr, uint32_t len) {
    if (g_tskip_q == r.draws.size()) return;
    ++g_tskip_mismatch;
    static int nl = 0; if (++nl <= 20)
        dbg_ram("[TILESKIP] IB %08X/%u: repeat had %u draw packets, tile 0 had %zu (the replay cannot untile this group)\n",
                addr, len, g_tskip_q, r.draws.size());
}
static void tile_skip_end(uint32_t addr, uint32_t len) {
    if (g_tskip_capture) g_tskip_capture->ff_mask1 = g_bin_mask;
    if (g_tskip_repeat) { if (cpsplit_on()) cp_ev_tile(4, g_tskip_repeat, addr, len); else tile_skip_check(*g_tskip_repeat, addr, len); }
    g_tskip_capture = g_tskip_repeat = nullptr; g_tskip_fw = nullptr;
    static uint64_t n = 0; if ((++n % 20000) == 0)
        dbg_ram("[TILESKIP] IBs repeated %llu, rejected %llu; draws copied %llu; count mismatches %llu; capture armed %s (%llu arm events)\n", (unsigned long long)g_tskip_ibs_repeated,
                (unsigned long long)g_tskip_ibs_rejected, (unsigned long long)g_tskip_copies, (unsigned long long)g_tskip_mismatch,
                tskip_armed() ? "yes" : "no", (unsigned long long)g_tskip_arm_events);
}
// ── Short walk of a repeat (LSWTCS_TILEFF, default 1) ──────────────────────────────────────────────────────────────────
// A repeat's draws are copies of tile 0's records, so most of its command stream has no reader: episode 6 level 3 sends
// three IBs of ~87,000 dwords per tile, > 60,000 of them shader constants the copies never look at, and walking plus
// journalling them for tiles 1 and 2 was most of the CP thread's frame (2026-12-26). While tile 0 is walked its packets are
// noted; at the first repeat a backward pass keeps, of the register writes, only those something still reads: a copied
// draw reads the 0x2000-0x23FF state except blend and index offset (lsw_gpu_tile_state), a resolve or an unusual packet
// everything, and the end of the IB everything (so the register file ends up exactly as after the full walk). Memory
// writes, fences, interrupts and resolves are all still executed, in order. The repeat is walked in full up to its first
// copied draw, then from the list. The list is built for the repeat's own bin select (some packets are for one tile only: its
// window offset, its clear quads), so the bin mask packets go too. LSWTCS_TILEFF=0: off. =2: full walk, checking the list against it.
static int tile_ff_mode() { static const int m = [] { const char* e = getenv("LSWTCS_TILEFF"); return e ? atoi(e) : 1; }(); return m; }
static uint32_t g_ff_start_pos = ~0u, g_ff_start = 0;   // current repeat: IB position where the list takes over, and its index there
static uint64_t g_ff_used = 0, g_ff_ops_all = 0, g_ff_ops_kept = 0, g_ff_bad = 0;
static inline bool ff_unread_by_copy(uint32_t reg) { return reg >= 0x4000u || reg == 0x2102u || (reg >= 0x2209u && reg <= 0x220Bu) || reg == 0x2201u; }
static uint32_t ff_const_base(uint32_t t) { return t == 0 ? 0x4000u : t == 1 ? 0x4800u : t == 2 ? 0x4900u : t == 3 ? 0x4908u : t == 4 ? 0x2000u : 0u; }
template <typename RD> static void tile_ff_note(TileIbRec& r, uint32_t pos, uint32_t hdr, RD rd) {
    const uint32_t type = hdr >> 30, n = ((hdr >> 16) & 0x3FFF) + 1;
    uint32_t mask = 0xFF;
    auto add = [&](uint32_t kind, uint32_t reg = 0, uint32_t cnt = 0) {
        if (kind == 0 && (reg < 0x2000u || !cnt || reg + cnt > 0x6004u)) kind = reg + cnt > 0x6004u ? 3 : 1;
        r.ops.push_back(TileFfOp{pos, uint16_t(reg), uint16_t(cnt), uint8_t(kind), uint8_t(mask)});
    };
    if (type == 2) return;
    if (type == 1) { add(3); return; }
    if (type == 0) { if (hdr & 0x8000u) add(1); else add(0, hdr & 0x7FFFu, n); return; }
    const uint32_t op = (hdr >> 8) & 0x7F;
    if (op == 0x60 || op == 0x61 || op == 0x50) return;                      // bin mask: end value restored
    if (op == 0x62 || op == 0x63 || op == 0x51) { r.ff_ok = false; return; }   // the select changes inside the IB
    if (hdr & 1u) {
        if (op == 0x64) return;                                              // never executed (pm4_bin_packet)
        for (mask = 0; mask < r.ff_masks.size() && r.ff_masks[mask] != g_bin_mask;) ++mask;
        if (mask == r.ff_masks.size()) { if (mask >= 64) { r.ff_ok = false; return; } r.ff_masks.push_back(g_bin_mask); }
    }
    switch (op) {
        case 0x10: case 0x46: return;                                        // NOP, EVENT_WRITE: nothing done by the walk
        case 0x58: case 0x3D: case 0x5A: add(1); return;                     // memory writes
        case 0x2D: { const uint32_t d = rd(1), b = ff_const_base((d >> 16) & 0xFF); if (b) add(0, b + (d & 0x7FF), n - 1); else add(1); return; }
        case 0x2F: { if (n < 3) { add(1); return; } const uint32_t d = rd(2), b = ff_const_base((d >> 16) & 0xFF); if (b) add(0, b + (d & 0x7FF), rd(3) & 0xFFF); else add(1); return; }
        case 0x55: case 0x56: add(0, rd(1) & 0xFFFF, n - 1); return;
        case 0x27: case 0x2B: add(0, (rd(1) & 3u) ? 0x6002u : 0x6000u, 2); return;
        case 0x22: case 0x36: { const uint32_t mode = g_xe_regs[0x2208] & 7; add(mode == 4 || mode == 5 ? 2 : 3); return; }
        case 0x3F: case 0x37: r.ff_ok = false; return;                       // nested IB: not followed
        default: add(3); return;
    }
}
static const char* tile_ff_build(TileIbRec& r, uint32_t from) {   // null, or why the repeat has to be walked in full
    bool run[256]; uint32_t draws0 = 0, draws = 0;                      // per mask: executed under this select
    bool run0[256]; for (uint32_t m = 0; m < 256; ++m) run[m] = run0[m] = true;
    for (size_t m = 0; m < r.ff_masks.size(); ++m) { run[m] = (r.ff_masks[m] & g_bin_select) != 0; run0[m] = (r.ff_masks[m] & r.bin_select) != 0; }
    g_ff_start_pos = ~0u;
    for (const TileFfOp& o : r.ops) if (o.kind == 2) { draws0 += run0[o.mask]; if (run[o.mask] && draws++ == from) g_ff_start_pos = o.pos; }
    if (draws0 != r.pkts.size()) { g_ff_start_pos = ~0u; return "draws outside the IB's own packets"; }
    if (draws != draws0) { g_ff_start_pos = ~0u; return "another number of draws"; }
    uint64_t bits = 0; for (size_t m = 0; m < r.ff_masks.size(); ++m) bits |= uint64_t(run[m]) << m;
    if (r.ff_from == from && r.ff_run == bits) return nullptr;             // the same packets as for the previous repeat
    r.ff_from = from; r.ff_run = bits;
    // One bit per register. (As bytes, a copied draw set 1 KB and a full reset 24 KB: the list was 10 % of the CP thread.)
    static uint64_t need[(0x6004 + 63) / 64 + 1];
    memset(need, 0xFF, sizeof need);
    // Any bit of [reg, reg + n) set? Clears them.
    auto take = [&](uint32_t reg, uint32_t n) {
        uint32_t w = reg >> 6, b = reg & 63; uint64_t any = 0;
        while (n) {
            const uint32_t k = std::min(64u - b, n);
            const uint64_t m = (k == 64 ? ~0ull : ((1ull << k) - 1)) << b;
            any |= need[w] & m; need[w] &= ~m;
            n -= k; b = 0; ++w;
        }
        return any != 0;
    };
    // State a copied draw reads: 0x2000-0x23FF but for the registers ff_unread_by_copy names (they keep their bit).
    constexpr uint32_t kSt = 0x2000u >> 6, kW1 = (0x2102u >> 6) - kSt, kW2 = (0x2200u >> 6) - kSt;
    constexpr uint64_t kKeep1 = 1ull << (0x2102u & 63), kKeep2 = (1ull << (0x2201u & 63)) | (7ull << (0x2209u & 63));
    static_assert((0x220Bu >> 6) == (0x2200u >> 6), "0x2201 and 0x2209-0x220B in one word");
    r.ff_list.clear();
    for (size_t i = r.ops.size(); i-- > 0;) {
        const TileFfOp& o = r.ops[i];
        if (!run[o.mask]) continue;
        switch (o.kind) {
            case 0:
                if (!take(o.reg, o.n)) continue;
                break;
            case 2: {   // a copied draw: the state registers but those tile_state does not read
                for (uint32_t w = 0; w < 16; ++w) need[kSt + w] |= w == kW1 ? ~kKeep1 : w == kW2 ? ~kKeep2 : ~0ull;
                break;
            }
            case 3: memset(need, 0xFF, sizeof need); break;
            default: break;
        }
        r.ff_list.push_back(o.pos);
        if (o.pos == g_ff_start_pos) break;                             // earlier packets are walked normally
    }
    std::reverse(r.ff_list.begin(), r.ff_list.end());
    return nullptr;
}
// An accepted repeat: can the list replace the walk from draw `from` on?
static void tile_ff_begin(TileIbRec& r, uint32_t addr, uint32_t len, uint32_t from) {
    g_ff_start_pos = ~0u; g_ff_start = 0;
    if (!tile_ff_mode() || !r.ff_ok) return;
    const char* why = r.ff_mask0 != g_bin_mask ? "bin mask at entry" : tile_ff_build(r, from);
    if (why) {
        static int nl = 0; if (++nl <= 12) printf("[TILEFF] IB %08X/%u walked in full: %s (mask %llX, select %llX, tile 0 %llX)\n", addr, len, why,
                                                  (unsigned long long)g_bin_mask, (unsigned long long)g_bin_select, (unsigned long long)r.bin_select);
        return;
    }
    static int nl = 0; if (++nl <= 6) printf("[TILEFF] IB %08X/%u: %zu packets, %zu kept for a repeat, from draw %u of %zu\n", addr, len, r.ops.size(), r.ff_list.size(), from, r.pkts.size());
}
// LSWTCS_TILEFF=2: a second register file driven by the list alone, compared with the full walk's at every copied draw,
// resolve and at the end of the IB.
static uint32_t* g_ffv = nullptr; static uint32_t g_ffv_i = 0; static bool g_ffv_on = false; static uint32_t g_ffv_ib = 0, g_ffv_len = 0;
static uint64_t g_ffv_checks = 0;
static void ffv_apply(uint32_t pos) {
    const uint32_t a = g_ffv_ib + 0x80000000u; auto rd = [&](uint32_t i) { return ib_read(a, pos + i); };
    const uint32_t hdr = rd(0), type = hdr >> 30, n = ((hdr >> 16) & 0x3FFF) + 1, op = (hdr >> 8) & 0x7F;
    auto put = [&](uint32_t reg, uint32_t v) { if (reg < 0x6004u) g_ffv[reg] = v; };
    if (type == 0) { for (uint32_t i = 0; i < n; ++i) put((hdr & 0x8000u) ? (hdr & 0x7FFFu) : (hdr & 0x7FFFu) + i, rd(1 + i)); return; }
    if (type != 3) return;
    if (op == 0x2D) { const uint32_t d = rd(1), b = ff_const_base((d >> 16) & 0xFF); if (b) for (uint32_t i = 0; i + 1 < n; ++i) put(b + (d & 0x7FF) + i, rd(2 + i)); }
    else if (op == 0x2F) { const uint32_t d = rd(2), b = ff_const_base((d >> 16) & 0xFF), src = (rd(1) & 0x3FFFFFFFu) + 0x80000000u; if (b && src < 0xA0000000u) for (uint32_t i = 0; i < (rd(3) & 0xFFF); ++i) put(b + (d & 0x7FF) + i, ib_read(src, i)); }
    else if (op == 0x55 || op == 0x56) { for (uint32_t i = 0; i + 1 < n; ++i) put((rd(1) & 0xFFFF) + i, rd(2 + i)); }
    else if (op == 0x27) { const uint32_t k = (rd(1) & 3u) ? 0x6002u : 0x6000u; put(k, (rd(1) & ~0xFu) + 0x80000000u); put(k + 1, rd(2) & 0xFFFF); }
    else if (op == 0x2B) { const uint32_t k = (rd(1) & 3u) ? 0x6002u : 0x6000u; put(k, a + (pos + 3) * 4); put(k + 1, rd(2) & 0xFFFF); }
}
// The full walk is about to execute the packet at `pos` (or has reached the end: ~0).
static void ffv_step(uint32_t pos) {
    TileIbRec& r = *g_tskip_repeat;
    if (!g_ffv_on) {
        if (pos != g_ff_start_pos) return;
        if (!g_ffv) g_ffv = new uint32_t[kTskipRegs];
        for (uint32_t i = 0; i < kTskipRegs; ++i) g_ffv[i] = tskip_state(i);
        g_ffv_i = g_ff_start; g_ffv_on = true;
    }
    if (pos != ~0u && (g_ffv_i >= r.ff_list.size() || r.ff_list[g_ffv_i] != pos)) return;   // a packet the list leaves out
    int kind = 1; if (pos == ~0u) kind = 3; else {
        auto it = std::lower_bound(r.ops.begin(), r.ops.end(), pos, [](const TileFfOp& o, uint32_t p) { return o.pos < p; });
        kind = it->kind;
    }
    if (kind >= 2) {
        ++g_ffv_checks;
        for (uint32_t i = kind == 3 ? 0 : 0x2000; i < (kind == 3 ? kTskipRegs : 0x2400u); ++i) {
            if (i == 0x21FC || i == 0x21F9 || (kind == 2 && ff_unread_by_copy(i))) continue;   // set by the draw / event itself
            if (i >= 0x578 && i < 0x580) continue;
            if (g_ffv[i] == tskip_state(i)) continue;
            if (++g_ff_bad <= 20) printf("[TILEFF] CHECK FAILED IB %08X pos %d kind %d: reg 0x%04X list %08X walk %08X\n", g_ffv_ib, int(pos), kind, i, g_ffv[i], tskip_state(i));
            break;
        }
    }
    if (pos != ~0u) { ffv_apply(pos); ++g_ffv_i; }
    else if (g_ffv_i != r.ff_list.size() && ++g_ff_bad <= 20) printf("[TILEFF] CHECK FAILED IB %08X: %u of %zu list packets met\n", g_ffv_ib, g_ffv_i, r.ff_list.size());
}
// The walk, at every draw packet of a tiled IB: 0 = not in one, 1 = first run, 2 = repeat to copy, 3 = repeat to record normally.
static int tile_skip_draw(uint32_t initiator, uint32_t dma_base) {
    const uint64_t pkt = (uint64_t(initiator) << 32) | dma_base;
    if (g_tskip_capture) { g_tskip_capture->pkts.push_back(pkt); ++g_tskip_pos; return 1; }
    if (!g_tskip_repeat) return 0;
    const uint32_t i = g_tskip_pos++;
    if (i >= g_tskip_repeat->pkts.size() || g_tskip_repeat->pkts[i] != pkt) g_tskip_broken = true;   // bin predication took another path
    if (i >= g_tskip_from && !g_tskip_broken) return 2;
    ++g_tskip_plain;
    return 3;
}
// A draw packet of a first run: note the record it produced.
static void tile_skip_note(TileIbRec& r, bool rec, size_t before) {
    r.draws.push_back(rec && g_gpu_frame_build.draws.size() > before ? uint32_t(g_gpu_frame_build.draws.size() - 1) : UINT32_MAX);
}
// A draw packet of a repeat: copy tile 0's record with this tile's viewport and scissor. Returns whether recorded.
static bool tile_skip_copy(uint32_t initiator, TileIbRec& r) {
    if (g_tskip_q >= r.draws.size()) { ++g_tskip_q; return false; }   // counted as a mismatch at the end
    const uint32_t idx = r.draws[g_tskip_q++];
    if (idx == UINT32_MAX) return false;   // tile 0 did not record this draw either
    LswGpuFrame& f = g_gpu_frame_build;
    if (f.draws.size() == f.draws.capacity()) f.draws.reserve(f.draws.size() * 2 + 64);
    f.draws.push_back(f.draws[idx]);        // the capacity is there: the source stays valid
    LswGpuDrawRec& c = f.draws.back();
    g_xe_regs[0x21FC] = initiator;          // as gpu_record_draw_impl, for the viewport calculation
    // This tile's viewport and scissor, and its own system constants (tile 0's with the viewport-derived fields
    // patched), so the copy also draws correctly when the replay does not untile its group: it used to be dropped
    // there, and whatever only this tile showed was never drawn (Switch 2026-10-11, Episode I palace: characters cut
    // off at row 320, tile 0's bottom; 388k copies dropped in one session).
    // Both depend on these registers alone (draw_util GetHostViewportInfo / GetNormalizedDepthControl / GetScissor, and
    // lsw_gpu_tile_state): a copy whose registers and source constants equal the previous copy's takes its results.
    static uint32_t m_regs[24], m_src = ~0u, m_sys = 0; static float m_vp[6]; static uint32_t m_sc[4];
    uint32_t k[24] = {g_xe_regs[0x2000], g_xe_regs[0x2002], g_xe_regs[0x200E], g_xe_regs[0x200F], g_xe_regs[0x2080], g_xe_regs[0x2081],
                      g_xe_regs[0x2082], g_xe_regs[0x210E], g_xe_regs[0x210F], g_xe_regs[0x2110], g_xe_regs[0x2111], g_xe_regs[0x2112],
                      g_xe_regs[0x2113], g_xe_regs[0x2114], g_xe_regs[0x2200], g_xe_regs[0x2204], g_xe_regs[0x2205], g_xe_regs[0x2206],
                      g_xe_regs[0x2208], g_xe_regs[0x2302], initiator & 0x3Fu, c.ps_writes_depth, c.cb_sys_size, 0};
    const bool same = g_tskip_memo && !memcmp(k, m_regs, sizeof k);
    if (same && m_src == c.cb_sys_off) {
        memcpy(c.viewport, m_vp, sizeof m_vp); memcpy(c.scissor, m_sc, sizeof m_sc); c.cb_sys_off = m_sys;
    } else {
        m_src = c.cb_sys_off;
        alignas(16) uint8_t sys[2048];
        if (c.cb_sys_size && c.cb_sys_size <= sizeof sys && size_t(c.cb_sys_off) + c.cb_sys_size <= f.arena.size()) {
            memcpy(sys, f.arena.data() + c.cb_sys_off, c.cb_sys_size);
            lsw_gpu_tile_state(g_xe_regs, c.ps_writes_depth, c.viewport, c.scissor, sys);
            c.cb_sys_off = f.put_block(0, c.cb_sys_size, sys, c.cb_sys_size, nullptr, 0, true);
        } else {
            lsw_gpu_viewport_scissor(g_xe_regs, c.ps_writes_depth, c.viewport, c.scissor);
        }
        memcpy(m_regs, k, sizeof k); memcpy(m_vp, c.viewport, sizeof m_vp); memcpy(m_sc, c.scissor, sizeof m_sc); m_sys = c.cb_sys_off;
        g_tskip_memo = true; ++g_tskip_states;
    }
    c.tile_repeat = idx + 1;
    ++g_tskip_copies;
    return true;
}
#else
static inline void tile_skip_begin(uint32_t, uint32_t) {}
static inline void tile_skip_end(uint32_t, uint32_t) {}
#endif

static bool gpu_record_draw(uint32_t initiator, uint32_t dma_base, uint32_t dma_size,
                            const uint8_t* inline_idx, uint32_t inline_words, uint32_t edram_mode = 4) {
    uint64_t gp0 = gp_now();
    if (cpsplit_on()) {   // pass 1: admit, resolve the shaders, snapshot vertex / index data, queue the draw event
        CpSplitEv ev{}; ev.kind = 0; ev.edram_mode = uint8_t(edram_mode);
        ev.initiator = initiator; ev.dma_base = dma_base; ev.dma_size = dma_size;
        bool rec;
#ifdef __SWITCH__
        ev.tskip = uint8_t(tile_skip_draw(initiator, dma_base));
        if (ev.tskip == 2) {    // a repeat of a tiled IB: pass 2 copies tile 0's record (the snapshots are tile 0's)
            uint32_t topo, gs; bool fan;
            rec = draw_admit(initiator, topo, gs, fan);
            if (rec) g_xe_regs[0x21FC] = initiator;
            ev.trec = g_tskip_repeat;
        } else {
            rec = cp_draw_pass1(ev, inline_idx, inline_words);
            ev.trec = ev.tskip == 1 ? g_tskip_capture : g_tskip_repeat;
        }
#else
        rec = cp_draw_pass1(ev, inline_idx, inline_words);
#endif
        ev.rec1 = rec ? 1 : 0;
#ifdef __SWITCH__
        if (ev.tskip == 1 && !rec) g_tskip_capture->ff_ok = false;   // refused draws take the CPU path, which reads the constants
#endif
        if (rec || ev.tskip) {
            ev.jend = uint32_t(g_jr.size()); g_ev.push_back(ev); ++g_cp_walk_draws; fw_check();
            if (!t_cp_thread) cp_pass2_run(2);
        }
        return rec;
    }
#ifdef __SWITCH__
    bool rec;
    const int tskip = tile_skip_draw(initiator, dma_base);
    if (tskip == 2) {
        rec = tile_skip_copy(initiator, *g_tskip_repeat);
    } else {
        const size_t before = g_gpu_frame_build.draws.size();
        rec = gpu_record_draw_impl(initiator, dma_base, dma_size, inline_idx, inline_words, edram_mode, nullptr);
        if (tskip == 1) tile_skip_note(*g_tskip_capture, rec, before);
        else if (tskip == 3) ++g_tskip_q;
        if (tskip == 1 && !rec) g_tskip_capture->ff_ok = false;
    }
#else
    bool rec = gpu_record_draw_impl(initiator, dma_base, dma_size, inline_idx, inline_words, edram_mode, nullptr);
#endif
    g_gpuprof[GP_RECORD] += gp_now() - gp0; g_gpuprof[GP_DRAWS] += rec;
    // Window: from a D3D clear (rect list, depth mode) to the next quad list. Printed only when that quad
    // list has 40 vertices (the title's "Press START" text); armed by file "pktwin_now".
    if (LSW_TRIGGER_DUE() && LSW_TRIGGER_FILE("pktwin_now")) { DeleteFileA("pktwin_now"); g_pktwin_arm = 3; }
    if (g_pktwin_arm > 0 && (initiator & 0x3F) == 8 && edram_mode == 5) { g_pktwin = 600; g_pktwin_buf.clear(); }
    else if ((initiator & 0x3F) == 13 && g_pktwin > 0) {
        if ((initiator >> 16) == 40) {
            printf("%s[PKTWIN] -- 40-vertex quad-list draw reached (vs=0x%08X ps=0x%08X)\n", g_pktwin_buf.c_str(), g_vs_addr, g_ps_addr); fflush(stdout);
            --g_pktwin_arm;
        }
        g_pktwin = 0; g_pktwin_buf.clear();
    }
    if (g_imlog_left > 0) { printf("[DRAWIN] prim=%u n=%u src=%u mode=%u vs=0x%08X/%u ps=0x%08X/%u rec=%d\n", initiator & 0x3F, initiator >> 16, (initiator >> 6) & 3,
                                   edram_mode, g_vs_addr, g_vs_size, g_ps_addr, g_ps_size, rec ? 1 : 0); fflush(stdout); }
    return rec;
}
// CP split, pass 1 of a resolve: the rectangle's 6 vertex dwords now (the record reads everything else from registers).
static void cp_ev_resolve() {
    if (!gpudraw_on() || !gpurt_on()) return;
    CpSplitEv ev{}; ev.kind = 1;
    const uint32_t vf0 = g_xe_regs[0x4800], vf1 = g_xe_regs[0x4801];
    if ((vf0 & 3) == 3 && ((vf1 >> 2) & 0xFFFFFF) == 6) {
        const uint32_t a = (vf0 & ~3u) & 0x1FFFFFFFu;
        if (a + 24 <= 0x20000000u) {
            side_align(); ev.side_off = uint32_t(g_side.size()); ev.side_len = 24;
            const uint8_t* p = g_base + 0x80000000ull + a;
            g_side.insert(g_side.end(), p, p + 24);
        }
    }
    ev.jend = uint32_t(g_jr.size()); g_ev.push_back(ev);
    if (!t_cp_thread) cp_pass2_run(2);
}
// ── CP split, pass 2: the record from the replayed register file ──────────────────────────────────────────────────────
static uint32_t g_p2_vs_addr = 0, g_p2_vs_size = 0, g_p2_ps_addr = 0, g_p2_ps_size = 0, g_p2_dirty = 0xFFu;
static bool swapped_log_due(uint64_t swaps) { static uint64_t last = 0; if (swaps == last) return false; last = swaps; return true; }
static uint64_t g_p2_ns = 0, g_p2_events = 0, g_p2_swaps = 0, g_p2_runs = 0, g_p2_maxq = 0, g_p2_yields = 0;
static void cp_pass2_journal(uint32_t jend) {
    while (g_jr_head < jend && g_jr_head < g_jr.size()) {
        const uint32_t hdr = g_jr[g_jr_head++], reg = hdr & 0xFFFFu, n = hdr >> 16;
        if (reg >= 0x6000u) {
            if (reg == 0x6000u) { g_vs_addr = g_jr[g_jr_head]; g_vs_size = g_jr[g_jr_head + 1]; g_cb_dirty |= 16u; }
            else                { g_ps_addr = g_jr[g_jr_head]; g_ps_size = g_jr[g_jr_head + 1]; g_cb_dirty |= 32u; }
        } else {
            reg_copy(&g_xe_regs[reg], &g_jr[g_jr_head], n);
            cb_mark_range(reg, n);
        }
        g_jr_head += n;
    }
}
extern "C" __attribute__((weak)) void lsw_cp_thread_prio(int) {}   // Switch: platform_switch.cpp (svcSetThreadPriority)
static std::atomic<int> g_cp_waiters{0};   // guest threads inside cp_wait_until / cp_kick_and_wait: the CP polls the ring faster
static void cp_pass2_run(int mode) {
    if (g_ev_head >= g_ev.size()) return;
    // LSWTCS_CPSPLIT_PRIO2=<prio>: pass 2 between kicks runs at this priority (e.g. 0x2D, below the glthread worker), so the
    // record does not take core 2 from the render thread's driver work; the walk keeps the CP thread's own priority.
    static const int prio2 = [] { const char* e = getenv("LSWTCS_CPSPLIT_PRIO2"); return e ? int(strtol(e, nullptr, 0)) : -1; }();
    static const int prio1 = [] { const char* e = getenv("LSWTCS_CPTHREAD_PRIO"); return e ? int(strtol(e, nullptr, 0)) : 0x2B; }();
    const bool lower = mode == 0 && prio2 >= 0 && t_cp_thread;
    if (lower) lsw_cp_thread_prio(prio2);
    const uint64_t t0 = gp_now();
    ++g_p2_runs; g_p2_maxq = std::max<uint64_t>(g_p2_maxq, g_ev.size() - g_ev_head);
    // The record's register file, microcode addresses and dirty bits stand in for the walk's while pass 2 runs (same thread).
    uint32_t* const w_regs = g_xe_regs;
    const uint32_t w_vs = g_vs_addr, w_vss = g_vs_size, w_ps = g_ps_addr, w_pss = g_ps_size, w_dirty = g_cb_dirty;
    g_xe_regs = g_xe_regs_rec; g_vs_addr = g_p2_vs_addr; g_vs_size = g_p2_vs_size; g_ps_addr = g_p2_ps_addr; g_ps_size = g_p2_ps_size; g_cb_dirty = g_p2_dirty;
    cpev('P', uint32_t(g_ev.size() - g_ev_head), uint32_t(mode), g_sched_id);
    uint8_t* base = g_base;
    const uint32_t w0 = (g_rb_base && g_rb_size) ? PPC_LOAD_U32(0x7FC80714u) : 0u;
    uint32_t n = 0;
    while (g_ev_head < g_ev.size()) {
        const CpSplitEv& ev = g_ev[g_ev_head];   // nothing is appended while pass 2 runs (same thread, the walk is not running)
        cp_pass2_journal(ev.jend);
        bool swapped = false;
        switch (ev.kind) {
            case 0: {
                const uint64_t gp0 = gp_now();
                bool rec = false;
#ifdef __SWITCH__
                if (ev.tskip == 2) rec = tile_skip_copy(ev.initiator, *ev.trec);
                else {
                    const size_t before = g_gpu_frame_build.draws.size();
                    if (ev.rec1) rec = gpu_record_draw_impl(ev.initiator, ev.dma_base, ev.dma_size, nullptr, 0, ev.edram_mode, &ev);
                    if (ev.tskip == 1) tile_skip_note(*ev.trec, rec, before);
                    else if (ev.tskip == 3) ++g_tskip_q;
                }
#else
                if (ev.rec1) rec = gpu_record_draw_impl(ev.initiator, ev.dma_base, ev.dma_size, nullptr, 0, ev.edram_mode, &ev);
#endif
                g_gpuprof[GP_RECORD] += gp_now() - gp0; g_gpuprof[GP_DRAWS] += rec;
                break;
            }
            case 1: gpu_record_resolve(ev.side_len ? reinterpret_cast<const uint32_t*>(g_side.data() + ev.side_off) : nullptr); break;
            case 2: {
                const bool published = geom_swap_packet_do(ev.swap_fb, false);
                if (ev.rec1) {   // the walk moved to the other slot at this SWAP: its frame becomes the record frame
                    if (!published) gpu_shm_carry_uploads(g_gpu_frame_build, g_gpu_frame_walk_slot);   // nothing drawn: keep the snapshots
                    std::swap(g_gpu_frame_build, g_gpu_frame_walk_slot); g_gpu_frame_walk_slot.clear();
                    g_cp_walk = &g_gpu_frame_build;
                }
                ++g_p2_swaps; swapped = true;
                break;
            }
#ifdef __SWITCH__
            case 3: g_tskip_q = 0; g_tskip_memo = false; break;
            case 4: tile_skip_check(*ev.trec, ev.dma_base, ev.dma_size); break;
#endif
            default: break;
        }
        ++g_ev_head; ++n;
        if (mode == 1 && swapped) break;
        if (mode == 0 && (n & 7) == 0) {   // back to the walk as soon as the guest kicked or asked for something
            std::atomic_thread_fence(std::memory_order_acquire);
            if (g_cp_req_flag.load(std::memory_order_relaxed) || (w0 && PPC_LOAD_U32(0x7FC80714u) != w0)) { ++g_p2_yields; break; }
        }
    }
    g_p2_vs_addr = g_vs_addr; g_p2_vs_size = g_vs_size; g_p2_ps_addr = g_ps_addr; g_p2_ps_size = g_ps_size; g_p2_dirty = g_cb_dirty;
    g_xe_regs = w_regs; g_vs_addr = w_vs; g_vs_size = w_vss; g_ps_addr = w_ps; g_ps_size = w_pss; g_cb_dirty = w_dirty;
    // Give the journal's buffer back once it is far too big: erase() keeps the capacity, and one bad frame left a 148 MB
    // journal for the rest of a 2 h session (2026-12-22, part of the bad_alloc at the memory ceiling).
    auto shrink_jr = [] {
        if (g_jr.capacity() > (1u << 20) && g_jr.capacity() > 4 * g_jr.size() + (1u << 18)) {
            static int shown = 0;
            const size_t before = g_jr.capacity();
            g_jr.set_capacity(std::max<size_t>(2 * g_jr.size(), 1u << 16));
            if (shown++ < 8) printf("[CPSPLIT] register journal shrunk %zu KB -> %zu KB (%zu KB live)\n", before * 4 / 1024, g_jr.capacity() * 4 / 1024, g_jr.size() * 4 / 1024);
        }
    };
    if (g_ev_head >= g_ev.size()) {   // drained: the journal keeps what was written after the last event
        g_ev.clear(); g_ev_head = 0; g_side.clear();
        g_jr.drop_front(std::min(g_jr_head, g_jr.size())); g_jr_head = 0;
        shrink_jr();
    } else if (g_ev_head && (g_jr_head > (1u << 20) || g_ev_head > 4096)) {
        // Not drained, and it may stay that way for seconds in a level (two frames in flight keep the queue non-empty):
        // drop the consumed prefix anyway, rebasing the pending events' journal and side-buffer offsets. 2026-12-23: the
        // journal reached 127 MB this way and its doubling asked newlib for 254 MB -> std::bad_alloc on the CP thread.
        const size_t jcut = std::min(g_jr_head, g_jr.size());
        size_t scut = g_side.size();
        for (size_t i = g_ev_head; i < g_ev.size(); ++i) if (g_ev[i].side_len) scut = std::min<size_t>(scut, g_ev[i].side_off);
        for (size_t i = g_ev_head; i < g_ev.size(); ++i) {
            CpSplitEv& e = g_ev[i];
            e.jend = e.jend > jcut ? uint32_t(e.jend - jcut) : 0u;
            if (e.side_len) e.side_off -= uint32_t(scut);
        }
        g_jr.drop_front(jcut); g_jr_head -= jcut;
        g_side.erase(g_side.begin(), g_side.begin() + scut);
        g_ev.erase(g_ev.begin(), g_ev.begin() + g_ev_head); g_ev_head = 0;
        static int shown = 0;
        if (shown++ < 4) printf("[CPSPLIT] journal compacted while %zu event(s) pending: dropped %zu KB of journal, %zu KB of side data\n", g_ev.size(), jcut * 4 / 1024, scut / 1024);
        shrink_jr();
    }
    cpev('p', n, uint32_t(g_ev.size() - g_ev_head), g_sched_id);
    if (lower) lsw_cp_thread_prio(prio1);
    g_p2_ns += gp_now() - t0; g_p2_events += n;
#ifdef __SWITCH__
    {   // [CPSTAT] every 300 swaps: the CP thread's two passes, and what the tile skipping saved
        static uint64_t ns = 0, sw0 = 0, walk0 = 0, copies0 = 0, plain0 = 0, rep0 = 0, rej0 = 0, mis0 = 0, draws0 = 0, ff0 = 0, ffk0 = 0, ffa0 = 0, st0 = 0;
        ns += gp_now() - t0;
        static uint64_t swaps = 0, last = 0;
        if (g_p2_swaps < last) last = 0;   // the counter below restarts every 1200 swaps
        swaps += g_p2_swaps - last; last = g_p2_swaps;
        if (swaps - sw0 >= 300) {
            const double k = double(swaps - sw0);
            printf("[CPSTAT] per frame: walk %.1f ms + record %.1f ms | %.0f draws, %.0f of them tile copies, %.0f repeats recorded normally | "
                   "repeated IBs %.1f, rejected %.1f, count mismatches %llu | copy states %.0f | short walks %.1f (%.0f of %.0f packets), checks %llu, failed %llu\n",
                   (g_gpuprof[GP_WALK] - walk0) / 1e6 / k, ns / 1e6 / k, (g_gpuprof[GP_DRAWS] - draws0) / k, (g_tskip_copies - copies0) / k,
                   (g_tskip_plain - plain0) / k, (g_tskip_ibs_repeated - rep0) / k, (g_tskip_ibs_rejected - rej0) / k,
                   (unsigned long long)(g_tskip_mismatch - mis0), (g_tskip_states - st0) / k, (g_ff_used - ff0) / k, (g_ff_ops_kept - ffk0) / k, (g_ff_ops_all - ffa0) / k,
                   (unsigned long long)g_ffv_checks, (unsigned long long)g_ff_bad);
            st0 = g_tskip_states; ff0 = g_ff_used; ffk0 = g_ff_ops_kept; ffa0 = g_ff_ops_all;
            ns = 0; sw0 = swaps; walk0 = g_gpuprof[GP_WALK]; copies0 = g_tskip_copies; plain0 = g_tskip_plain; draws0 = g_gpuprof[GP_DRAWS];
            rep0 = g_tskip_ibs_repeated; rej0 = g_tskip_ibs_rejected; mis0 = g_tskip_mismatch;
        }
    }
#endif
    if (g_p2_swaps && (g_p2_swaps % 1200) == 0 && swapped_log_due(g_p2_swaps)) {
        dbg_ram("[CPSPLIT] %llu frames: pass 2 %.2f ms/frame in %.1f runs/frame (%.0f events/frame), deepest queue %llu, yields to the walk %llu, SWAPs that waited for pass 2 %llu, journal %zu KB, kick hooks %llu, late CP wakes %llu (late locks %llu)\n",
                (unsigned long long)g_p2_swaps, g_p2_ns / 1e6 / 1200.0, g_p2_runs / 1200.0, g_p2_events / 1200.0,
                (unsigned long long)g_p2_maxq, (unsigned long long)g_p2_yields, (unsigned long long)g_p2_forced, g_jr.capacity() * 4 / 1024, (unsigned long long)g_cp_kick_hooks.load(), (unsigned long long)g_cp_late_wakes.load(), (unsigned long long)g_cp_late_locks.load());
        g_p2_ns = 0; g_p2_runs = 0; g_p2_events = 0; g_p2_maxq = 0; g_p2_yields = 0; g_p2_forced = 0;
    }
}
extern "C" __attribute__((weak)) int lsw_gpu_prepare_resolved(const uint32_t*, void*, void*, uint32_t, LswGpuDraw*) { return 0; }
// Xenos primitive type -> D3D topology (+ Xenia geometry shader kind for the types D3D12 lacks); false: not drawn.
static bool draw_prim_decode(uint32_t initiator, uint32_t& topo, uint32_t& gs_type, bool& fan) {
    const uint32_t prim = initiator & 0x3F;
    gs_type = 0; fan = false;
    switch (prim) {
        case 1: topo = 1; gs_type = 1; break;   // point list -> point sprites (GS)
        case 2: topo = 2; break;                // line list
        case 3: topo = 3; break;                // line strip
        case 4: topo = 4; break;                // triangle list
        case 5: topo = 4; fan = true; break;    // triangle fan -> list (indices rewritten)
        case 6: topo = 5; break;                // triangle strip
        case 8: topo = 4; gs_type = 2; break;   // rectangle list: triangles in, GS emits quads
        case 13: topo = 10; gs_type = 3; break; // quad list: LINELIST_ADJ in, GS emits quads
        default: {                              // line loops / polygons / patches: not drawn
            static uint32_t seen = 0; static uint64_t n = 0; ++n;
            if (!(seen & (1u << (prim & 31))) || (n % 6000) == 0) {
                seen |= 1u << (prim & 31);
                dbg_ram("[GPUDRAW] dropped prim type %u (n=%u, %llu dropped so far)\n", prim, initiator >> 16, (unsigned long long)n);
            }
            return false;
        }
    }
    { static int gsoff = -1; if (gsoff < 0) { const char* e = getenv("LSWTCS_GPUDRAW_NOGS"); gsoff = (e && e[0] == '1') ? 1 : 0; }
      if (gsoff && (gs_type || fan)) return false; }
    return true;
}
// The checks every draw passes before anything is spent on it (both passes of the CP split make them).
static bool draw_admit(uint32_t initiator, uint32_t& topo, uint32_t& gs_type, bool& fan) {
    if (!gpudraw_on()) return false;
    if (g_vs_addr < 0x80000000u || g_vs_addr >= 0xA0000000u || !g_vs_size) return false;
    return draw_prim_decode(initiator, topo, gs_type, fan);
}
static bool ibshm_on() {
#ifdef __SWITCH__
    static int ibshm = -1; if (ibshm < 0) { const char* e = getenv("LSWTCS_IBSHM"); ibshm = (e && e[0] == '0') ? 0 : 1; }
    return ibshm != 0;
#else
    return false;
#endif
}
// RB_DEPTHCONTROL as the hardware applies it: with the depth test off (bit 1) the write bit (bit 2) does nothing, as in
// D3D and Xenia. The game draws its sky and backdrops first with test off and write left on; writing their depth hid the
// scenery behind them (episode 6 level 3 cutscene, capture 2026-12-26). LSWTCS_ZWRITENOTEST=1 = the old behaviour (A/B).
static uint32_t xe_depthcontrol() {
    static const bool old = [] { const char* e = getenv("LSWTCS_ZWRITENOTEST"); return e && e[0] == '1'; }();
    const uint32_t dc = g_xe_regs[0x2200];
    return (dc & 2u) || old ? dc : dc & ~4u;
}
// CP split, pass 1 of a draw packet: the shaders as loaded now, the vertex pages and the indices into the walk's frame.
static bool cp_draw_pass1(CpSplitEv& ev, const uint8_t* inline_idx, uint32_t inline_words) {
    uint32_t topo, gs_type; bool fan;
    if (!draw_admit(ev.initiator, topo, gs_type, fan)) return false;
    g_xe_regs[0x21FC] = ev.initiator;   // VGT_DRAW_INITIATOR, as the record sets it (tile-skip register comparisons)
    const uint64_t ts0 = gp_now();
    // The hardware reads the microcode when IM_LOAD executes, not at the draw: the resolved shader stays until the next load
    // (the compare against guest memory at every draw was ~3 % of the CP thread).
    static struct { uint32_t gen = 0, addr = 0, size = 0; void* sh = nullptr; } keep[2];
    auto resolve = [&](int px, uint32_t addr, uint32_t size) {
        auto& k = keep[px];
        if (k.sh && k.gen == g_im_gen[px] && k.addr == addr && k.size == size) return k.sh;
        k.sh = lsw_gpu_resolve_shader(px, reinterpret_cast<const uint32_t*>(lsw_host(addr)), size);
        k.gen = g_im_gen[px]; k.addr = addr; k.size = size;
        return k.sh;
    };
    ev.vs = resolve(0, g_vs_addr, g_vs_size);
    if (!ev.vs) {
        static int nfail = 0; if (++nfail <= 10) dbg_ram("[GPUDRAW] pass 1: VS 0x%08X/%u not translatable\n", g_vs_addr, g_vs_size);
        return false;
    }
    const bool ps_ok = g_ps_addr >= 0x80000000u && g_ps_addr < 0xA0000000u && g_ps_size && g_ps_size < 0x4000;
    ev.ps = ps_ok ? resolve(1, g_ps_addr, g_ps_size) : nullptr;
    LswGpuFrame& f = *g_cp_walk;
    const uint64_t t0 = gp_now();
    g_gpuprof[GP_P1_SHADERS] += t0 - ts0;
    ev.first_range = uint32_t(f.ranges.size());
    uint32_t va[LSW_GPU_MAX_VFETCH], vsz[LSW_GPU_MAX_VFETCH];
    const uint32_t nv = lsw_gpu_vfetch_ranges(g_xe_regs, ev.vs, va, vsz, LSW_GPU_MAX_VFETCH);
    for (uint32_t i = 0; i < nv; ++i) {
        const uint32_t a = va[i] & 0x1FFFFFFFu, sz = vsz[i];
        if (!sz || sz > 0x1000000u || a + sz > 0x20000000u) continue;
        gpu_shm_track(f, a, sz);
    }
    const uint64_t t1 = gp_now();
    g_gpuprof[GP_VCOPY] += t1 - t0;
    // Indices, as the record takes them (gpu_record_draw_impl): residency for DMA index buffers, else a copy now.
    const uint32_t src = (ev.initiator >> 6) & 3;
    if (src == 0 || src == 1) {
        const bool idx32 = (ev.initiator >> 11) & 1;
        const uint32_t esz = idx32 ? 4u : 2u;
        uint32_t bytes = (ev.initiator >> 16) * esz;
        const uint8_t* srcp = (src == 0) ? (g_base + 0x80000000u + ((ev.dma_base & 0x1FFFFFFFu) & ~(esz - 1))) : inline_idx;
        if (src == 1 && bytes > inline_words * 4) bytes = inline_words * 4;
        const uint32_t ib_phys = (ev.dma_base & 0x1FFFFFFFu) & ~(esz - 1);
        if (ibshm_on() && src == 0 && !fan && bytes && bytes <= 0x1000000u && ib_phys + bytes <= 0x20000000u) {
            gpu_shm_track(f, ib_phys, bytes); ev.ib_shm = 1;
        } else {
            side_align(); ev.side_off = uint32_t(g_side.size()); ev.side_len = bytes;
            if (bytes && srcp) g_side.insert(g_side.end(), srcp, srcp + bytes);
            else ev.side_len = 0;
        }
    }
    ev.range_count = uint32_t(f.ranges.size()) - ev.first_range;
    g_gpuprof[GP_P1_IDX] += gp_now() - t1;
    return true;
}
// Returns true if the draw was recorded (caller then skips the CPU XVS path). ev: CP split pass 2 (shaders, snapshots
// and indices from pass 1); null: everything here, as before.
static bool gpu_record_draw_impl(uint32_t initiator, uint32_t dma_base, uint32_t dma_size,
                                 const uint8_t* inline_idx, uint32_t inline_words, uint32_t edram_mode, const CpSplitEv* ev) {
    uint32_t topo, gs_type; bool fan;
    if (!draw_admit(initiator, topo, gs_type, fan)) return false;
    if (!gpurt_on() && (g_xe_regs[0x2000] & 0x3FFF) != 1280) {        // offscreen target: drop (as XVS)
        extern uint32_t g_gpu_offscreen_drops, g_gpu_offscreen_pitch;
        ++g_gpu_offscreen_drops; g_gpu_offscreen_pitch = g_xe_regs[0x2000];
        return true;
    }
    uint32_t prim = initiator & 0x3F, src = (initiator >> 6) & 3;
    g_xe_regs[0x21FC] = initiator;  // VGT_DRAW_INITIATOR (the bridge reads prim type from it)
    bool idx32 = (initiator >> 11) & 1;
    uint32_t endian = (src == 0 || src == 1) ? (dma_size >> 30) : 0;
    if (src == 1) endian = idx32 ? 2u : 1u;
    bool ps_ok = g_ps_addr >= 0x80000000u && g_ps_addr < 0xA0000000u && g_ps_size && g_ps_size < 0x4000;
    LswGpuDraw d;
    uint64_t gp0 = gp_now();
    int prepared = ev ? lsw_gpu_prepare_resolved(g_xe_regs, ev->vs, ev->ps, endian, &d)
                      : lsw_gpu_prepare(g_xe_regs, reinterpret_cast<const uint32_t*>(lsw_host(g_vs_addr)), g_vs_size,
                                        ps_ok ? reinterpret_cast<const uint32_t*>(lsw_host(g_ps_addr)) : nullptr,
                                        ps_ok ? g_ps_size : 0, endian, 1280, 720, &d);
    g_gpuprof[GP_PREPARE] += gp_now() - gp0;
    if (!prepared) {
        static int nfail = 0; if (++nfail <= 10) dbg_ram("[GPUDRAW] prepare failed VS=0x%08X/%u PS=0x%08X/%u\n", g_vs_addr, g_vs_size, g_ps_addr, g_ps_size);
        return false;
    }
    // Null draws (LSWTCS_NULLDRAW=0 keeps them): no pixel shader, a vertex shader that fetches and exports nothing
    // (gl_bridge vs_null: a constant position) and no depth or stencil write: nothing can reach memory. The hub issues
    // 72 one-vertex point draws a frame of this kind (GPU 0.5 ms as [GLGPU] points, plus their record and replay, 2026-12-22).
    if (d.vs_null && !d.ps_dxbc && !(xe_depthcontrol() & 0x5u)) {   // RB_DEPTHCONTROL: stencil_enable | z_write_enable
        static const bool skip = [] { const char* e = getenv("LSWTCS_NULLDRAW"); return !(e && e[0] == '0'); }();
        if (skip) { ++g_null_draws_skipped; return true; }
    }
    // DIAG (LSWTCS_CAMFIND=<swap #>): where the game keeps its camera. At that swap the first world draw's view
    // matrix rows (vertex constants c4-c6, translation in w; Eden hub dump 2026-10-09) are searched in guest memory
    // [0x80000000, 0xA0000000) as rows (3 consecutive floats) and as columns (16-byte stride), big-endian, to 1e-4.
    // For the "show the goal" camera that swings to a random stud: the hits lead (Ghidra) to the camera code.
    {
        static const uint64_t at = [] { const char* e = getenv("LSWTCS_CAMFIND"); return e ? strtoull(e, nullptr, 10) : 0ull; }();
        static bool done = false;
        if (at && !done && g_geom_swaps_pub >= at && edram_mode == 4 && d.vs_float_count >= 7) {
            done = true;
            const float* v = d.vs_float + 4 * 4;   // c4
            dbg_ram("[CAMFIND] swap %llu view rows c4 %.5f %.5f %.5f %.4f | c5 %.5f %.5f %.5f %.4f | c6 %.5f %.5f %.5f %.4f\n",
                    (unsigned long long)g_geom_swaps_pub, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11]);
            auto rd = [](uint32_t va) { uint32_t b = __builtin_bswap32(*reinterpret_cast<const uint32_t*>(g_base + va)); float x; memcpy(&x, &b, 4); return x; };
            auto close_to = [](float a, float b) { return std::fabs(a - b) <= 1e-4f * std::max(1.0f, std::fabs(b)); };   // not "near": a Windows macro
            uint32_t hits = 0, low = 0;
            for (uint32_t va = 0x80000000u; va < 0xA0000000u - 64; va += 4) {
                const float x = rd(va);
                for (int row = 0; row < 3; ++row) {
                    const float* rr = v + row * 4;
                    if (!close_to(x, rr[0]) || std::fabs(rr[0]) < 1e-3f) continue;
                    const bool as_row = close_to(rd(va + 4), rr[1]) && close_to(rd(va + 8), rr[2]);
                    const bool as_col = row == 0 && close_to(rd(va + 16), v[4]) && close_to(rd(va + 32), v[8]);
                    if (!as_row && !as_col) continue;
                    if (va < 0x82000000u) { ++low; continue; }   // GPU constant uploads in low physical memory
                    if (++hits <= 60) {
                        dbg_ram("[CAMFIND] hit %u at 0x%08X: %s of c%d\n", hits, va, as_row ? "row" : "column 0", 4 + row);
                        if (hits <= 16) {
                            const uint32_t b0 = (va - 32) & ~15u;
                            for (uint32_t q = 0; q < 96; q += 16)
                                dbg_ram("[CAMFIND]     %08X: %10.4f %10.4f %10.4f %10.4f\n", b0 + q, rd(b0 + q), rd(b0 + q + 4), rd(b0 + q + 8), rd(b0 + q + 12));
                        }
                    }
                }
            }
            dbg_ram("[CAMFIND] %u hits from 0x82000000 up, %u below (GPU uploads, not listed)\n", hits, low);
        }
    }
    LswGpuFrame& f = g_gpu_frame_build;
    // DIAG (LSWTCS_PREPPROF=1, with gl_bridge.cc [PREPPROF]): record time after prepare, [RECPROF] every 20000 draws.
    static const bool recprof = [] { const char* e = getenv("LSWTCS_PREPPROF"); return e && e[0] == '1'; }();
    static uint64_t rp_consts = 0, rp_tail = 0, rp_n = 0;
    uint64_t rp0 = recprof ? gp_now() : 0;
    {   // DIAG LSWTCS_CWLOG=<index count> (see cw_note): every draw with that many indices goes into a ring (the last
        // ~3 s: all 256 VS float constants with the packet that wrote each, the vertex fetch constant, a hash of the vertex
        // stream); F12 (RenderDoc's capture key, PC) writes the ring to cwdump_<n>.txt: the first record in full, then
        // per record only the registers that changed since the previous record of the same draw slot.
        static const uint32_t cw_n = [] { const char* e = getenv("LSWTCS_CWLOG"); return e ? uint32_t(atoi(e)) : 0u; }();
        g_cw_on = cw_n != 0;
        if (cw_n && (initiator >> 16) == cw_n) {
            struct CwRec { uint32_t frame, draw, vs, slot; uint64_t t, vh; uint32_t fetch[4]; uint32_t regs[1024]; CwInfo w[1024]; };
            static std::vector<CwRec> ring(1600);   // ~25 KB each: ~40 MB, about 3 s of Yoda draws
            static size_t head = 0, filled = 0;
            static uint32_t slot_frame = ~0u, slot = 0;
            if (slot_frame != g_shm_frame) { slot_frame = g_shm_frame; slot = 0; } else ++slot;
            CwRec& c = ring[head]; head = (head + 1) % ring.size(); filled = std::min(filled + 1, ring.size());
            c.frame = g_shm_frame; c.draw = g_draw_total; c.vs = g_vs_addr; c.slot = slot; c.t = gp_now();
            memcpy(c.fetch, &g_xe_regs[0x48BC], sizeof c.fetch);
            memcpy(c.regs, &g_xe_regs[0x4000], sizeof c.regs);
            memcpy(c.w, g_cw_dw, sizeof c.w);
            const uint32_t va = c.fetch[2] & ~3u, vsz = std::min<uint32_t>(((c.fetch[3] >> 2) & 0xFFFFFFu) * 4u, 1u << 20);
            c.vh = (va && va < 0x1FF00000u && vsz) ? XXH3_64bits(g_base + 0x80000000ull + va, vsz) : 0;
#ifdef _WIN32
            static bool was_down = false; static uint32_t dumps = 0;
            const bool down = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
            if (down && !was_down && filled && dumps < 20) {
                char path[64]; snprintf(path, sizeof path, "cwdump_%u.txt", ++dumps);
                if (FILE* fp = fopen(path, "w")) {
                    auto fl = [](uint32_t u) { float x; memcpy(&x, &u, 4); return x; };
                    std::vector<const CwRec*> prev(64, nullptr);
                    for (size_t i = 0; i < filled; ++i) {
                        const CwRec& e = ring[(head + ring.size() - filled + i) % ring.size()];
                        fprintf(fp, "R frame %u slot %u draw %u t %.3f vs %08X fetch %08X %08X %08X %08X vhash %016llX\n", e.frame, e.slot, e.draw,
                                e.t / 1e9, e.vs, e.fetch[0], e.fetch[1], e.fetch[2], e.fetch[3], (unsigned long long)e.vh);
                        const CwRec* pr = e.slot < 64 ? prev[e.slot] : nullptr;
                        for (uint32_t cr = 0; cr < 256; ++cr) {
                            const uint32_t* v = &e.regs[cr * 4];
                            if (pr && !memcmp(v, &pr->regs[cr * 4], 16)) continue;
                            const CwInfo& wi = e.w[cr * 4];
                            fprintf(fp, "  c%03u %08X %08X %08X %08X (%g %g %g %g) w op %X src %08X base %X n %u\n", cr, v[0], v[1], v[2], v[3],
                                    fl(v[0]), fl(v[1]), fl(v[2]), fl(v[3]), wi.op, wi.src, wi.index, wi.size);
                        }
                        if (e.slot < 64) prev[e.slot] = &e;
                    }
                    fclose(fp);
                    printf("[CWLOG] F12: %zu records written to %s\n", filled, path); fflush(stdout);
                }
            }
            was_down = down;
#endif
        }
    }
    LswGpuDrawRec& r = f.draws.emplace_back();   // built in place (zeroed once): a local copied in was 2 x 1760 B per draw
    r.kind = 0; r.edram_mode = edram_mode;
    if (g_imlog_left > 0) { printf("[IMLOG]   draw mode=%u prim=%u n=%u vs=0x%08X key=%016llX ps=0x%08X/%u ps_ok=%d pskey=%016llX cmask=0x%X\n", edram_mode, initiator & 0x3F, initiator >> 16,
                                   g_vs_addr, (unsigned long long)d.vs_key, g_ps_addr, g_ps_size, ps_ok ? 1 : 0, (unsigned long long)d.ps_key, g_xe_regs[0x2104]); fflush(stdout); }
    r.surf_info = g_xe_regs[0x2000]; r.color_info = g_xe_regs[0x2001]; r.depth_info = g_xe_regs[0x2002];
    r.vs_dxbc = d.vs_dxbc; r.vs_size = uint32_t(d.vs_dxbc_size); r.vs_key = d.vs_key;
    r.ps_dxbc = d.ps_dxbc; r.ps_size = uint32_t(d.ps_dxbc_size); r.ps_key = d.ps_key;
    auto put = [&](const void* src0, uint32_t size, uint32_t& off_out) {
        off_out = f.alloc(size ? size : 16); if (size) memcpy(f.arena.data() + off_out, src0, size); };
    // LSWTCS_CBDEDUP (default on): a constant block identical to the previous draw's reuses its arena copy.
    static int cbdedup = -1; if (cbdedup < 0) { const char* e = getenv("LSWTCS_CBDEDUP"); cbdedup = (e && e[0] == '0') ? 0 : 1; }
    auto put_cb = [&](int kind, const void* src0, uint32_t size, uint32_t& off_out, bool same = false) {
        off_out = f.put_block(kind, size ? size : 16, src0, size, nullptr, 0, cbdedup == 1, same); if (same) ++g_gpuprof[GP_N_CBSKIP]; };
    r.cb_sys_size = d.system_constants_size; put_cb(0, d.system_constants, d.system_constants_size, r.cb_sys_off);
    // Float constants are bound as root CBVs, which have no size: a relative read c[a0+N] past the
    // block would return the next draw's arena bytes (NaN / huge -> exploded shadow-pass vertices).
    // A full 256-entry block means dynamic addressing, so reserve 512 entries. Xenos has ONE 512-entry
    // ALU constant file (VS c0-255, PS c256-511): a VS read past c255 sees the PS constants. The game's
    // skinning relies on it (bone slot 255 has non-zero weight and reads c[112+255] = PS c111), so the
    // VS padding is the live PS constant registers; PS padding (past c511) is zero.
    // LSWTCS_CBPAD: 0 = off, 1 = PS constants (shared 512-entry file), 2 = zeros (Xenia's sized CBV, DEFAULT),
    // 3 = wrap within the VS's 256 (c[256+k] = c[k]). DIAG: file "cbpad" in the working dir cycles
    // 1 -> 2 -> 3 -> 0 live (checked every 4096 draws), logged as [CBPAD].
    static int cbpad = -1; if (cbpad < 0) { const char* e = getenv("LSWTCS_CBPAD"); cbpad = e ? atoi(e) : 2; }
    { if (LSW_TRIGGER_DUE() && LSW_TRIGGER_FILE("cbpad")) {
          DeleteFileA("cbpad"); cbpad = (cbpad + 1) & 3;
          static const char* const kNames[4] = {"OFF (no padding)", "PS constants", "zeros (Xenia)", "wrap mod 256"};
          printf("[CBPAD] mode %d: %s\n", cbpad, kNames[cbpad]); fflush(stdout);
      } }
    auto put_float = [&](int kind, const float* src0, uint32_t count, const uint32_t* tail, uint32_t& size_out, uint32_t& off_out, bool same) {
        size_out = count * 16;
        if (!cbpad || count < 256) { put_cb(kind, src0, size_out, off_out, same); return; }
        const void* b = (tail && cbpad == 1) ? (const void*)tail : (tail && cbpad == 3) ? (const void*)src0 : nullptr;
        if (b == tail && tail && (g_cb_dirty & 2u)) same = false;   // the padding is the live PS constants
        off_out = f.put_block(kind, 512 * 16, src0, size_out, b, b ? 512 * 16 - size_out : 0, cbdedup == 1, same);
        if (same) ++g_gpuprof[GP_N_CBSKIP];
    };
    // LSWTCS_CBDIRTY=0: no reuse without a compare (A/B for constant-tracking doubts: a register-write path cb_mark_range
    // does not cover would show as a draw with the previous draw's constants).
    static const bool cbd = [] { const char* e = getenv("LSWTCS_CBDIRTY"); return !(e && e[0] == '0'); }();
    put_float(1, d.vs_float, d.vs_float_count, &g_xe_regs[0x4400], r.cb_vsf_size, r.cb_vsf_off, cbd && !(g_cb_dirty & 0x11u));   // SHADER_CONSTANT_256_X
    put_float(2, d.ps_float, d.ps_float_count, nullptr, r.cb_psf_size, r.cb_psf_off, cbd && !(g_cb_dirty & 0x22u));
    put_cb(3, d.bool_loop, 40 * 4, r.cb_bool_off, cbd && !(g_cb_dirty & 8u));
    put_cb(4, d.fetch, 192 * 4, r.cb_fetch_off, cbd && !(g_cb_dirty & 4u));
    g_cb_dirty = 0;   // everything below this draw's registers is in the frame now
    static uint64_t rp_hit[5], rp_vsf_bytes = 0, rp_vsf_big = 0;
    if (recprof) {
        const uint64_t t = gp_now(); rp_consts += t - rp0; rp0 = t;
        static uint32_t prev[5] = {~0u, ~0u, ~0u, ~0u, ~0u};
        const uint32_t cur[5] = {r.cb_sys_off, r.cb_vsf_off, r.cb_psf_off, r.cb_bool_off, r.cb_fetch_off};
        for (int k = 0; k < 5; ++k) { rp_hit[k] += cur[k] == prev[k]; prev[k] = cur[k]; }
        rp_vsf_bytes += r.cb_vsf_size; rp_vsf_big += d.vs_float_count >= 256;
    }
    // Vertex data snapshot (guest physical ranges -> shared memory at replay).
    if (ev) { r.first_range = ev->first_range; r.range_count = ev->range_count; }   // taken by pass 1
    else {
        r.first_range = uint32_t(f.ranges.size());
        gp0 = gp_now();
        for (uint32_t i = 0; i < d.vfetch_count; ++i) {
            uint32_t a = d.vfetch_addr[i] & 0x1FFFFFFFu, sz = d.vfetch_size[i];
            if (!sz || sz > 0x1000000u || a + sz > 0x20000000u) continue;
            gpu_shm_track(f, a, sz);
        }
        g_gpuprof[GP_VCOPY] += gp_now() - gp0;
        r.range_count = uint32_t(f.ranges.size()) - r.first_range;
    }
    if (recprof) rp0 = gp_now();
    // DIAG: quad-list draws inside the imlog_now window -> vertex ranges and first guest dwords at record time.
    if (g_imlog_left > 0 && (initiator & 0x3F) == 13) {
        printf("[QUADVTX] n=%u vfetch_count=%u fetch0=%08X %08X %08X %08X %08X %08X\n", initiator >> 16, d.vfetch_count, g_xe_regs[0x4800], g_xe_regs[0x4801], g_xe_regs[0x4802], g_xe_regs[0x4803], g_xe_regs[0x4804], g_xe_regs[0x4805]);
        for (uint32_t i = 0; i < d.vfetch_count && i < 4; ++i) {
            uint32_t a = d.vfetch_addr[i] & 0x1FFFFFFFu;
            printf("[QUADVTX]   range 0x%08X +%u:", a, d.vfetch_size[i]);
            for (int k = 0; k < 8; ++k) printf(" %08X", __builtin_bswap32(*(const uint32_t*)(g_base + 0x80000000ull + a + k * 4)));
            printf("\n");
        }
        fflush(stdout);
    }
    // DIAG (LSWTCS_VCDUMP=1): first world draws (2x MSAA, 1280 pitch, 2 colour targets): raw vertex dwords.
    { static int vc = -1; if (vc < 0) { const char* e = getenv("LSWTCS_VCDUMP"); vc = (e && e[0] == '1') ? 1 : 0; }
      static int nd = 0;
      if (vc && nd < 6 && ((g_xe_regs[0x2000] >> 16) & 3) == 1 && (g_xe_regs[0x2000] & 0x3FFF) == 1280 && d.vfetch_count) {
          ++nd;
          uint32_t a = d.vfetch_addr[0] & 0x1FFFFFFFu;
          uint32_t vf0 = g_xe_regs[0x4800], vf1 = g_xe_regs[0x4801];
          dbg_ram("[VCDUMP] draw#%d vf0=%08X/%08X range=0x%08X+%u PS=0x%08X\n", nd, vf0, vf1, a, d.vfetch_size[0], g_ps_addr);
          for (int v = 0; v < 4; ++v) {
              char b[256]; int k = 0;
              for (int i = 0; i < 10; ++i) k += snprintf(b + k, sizeof b - k, " %08X", __builtin_bswap32(*(const uint32_t*)(g_base + 0x80000000ull + a + (v * 10 + i) * 4)));
              dbg_ram("[VCDUMP]   v%d:%s\n", v, b);
          }
          // PS float constants c40 (VS) and c47 (PS fog colour?) as the shader sees them.
          float c40[4], c47[4];
          memcpy(c40, &g_xe_regs[0x4000 + 40 * 4], 16); memcpy(c47, &g_xe_regs[0x4000 + (256 + 47) * 4], 16);
          dbg_ram("[VCDUMP]   VS c40=%g %g %g %g  PS c47=%g %g %g %g\n", c40[0], c40[1], c40[2], c40[3], c47[0], c47[1], c47[2], c47[3]);
      } }
    // Indices.
    uint32_t nidx = initiator >> 16;
    if (nidx == 2640) {   // DIAG: the repeated 2640-index post-process draws
        static int n2640 = 0;
        if (++n2640 <= 12) {
            char vb[400]; int k = 0;
            for (uint32_t i = 0; i < d.vfetch_count && k < 360; ++i) k += snprintf(vb + k, sizeof vb - k, " [%08X+%u]", d.vfetch_addr[i], d.vfetch_size[i]);
            dbg_ram("[D2640] #%d init=0x%08X prim=%u src=%u idx32=%u dma_base=0x%08X dma_size=0x%08X inline_words=%u VS=0x%08X/%u PS=0x%08X/%u surf=0x%08X vf:%s\n",
                    n2640, initiator, prim, src, idx32 ? 1 : 0, dma_base, dma_size, inline_words, g_vs_addr, g_vs_size, g_ps_addr, g_ps_size,
                    g_xe_regs[0x2000], k ? vb : " none");
        }
    }
    r.vertex_count = nidx; r.topology = topo; r.ib_32bit = idx32 ? 1 : 0;
    if (src == 0 || src == 1) {
        uint32_t bytes = nidx * (idx32 ? 4u : 2u);
        const uint8_t* srcp = ev ? (ev->ib_shm ? nullptr : g_side.data() + ev->side_off)
                                 : (src == 0) ? (g_base + 0x80000000u + ((dma_base & 0x1FFFFFFFu) & ~(idx32 ? 3u : 1u))) : inline_idx;
        if (ev && !ev->ib_shm) bytes = ev->side_len;
        else if (src == 1 && bytes > inline_words * 4) bytes = inline_words * 4;
        uint32_t esz = idx32 ? 4u : 2u, n = bytes / esz;
        // Switch (LSWTCS_IBSHM, default on there, off on PC whose replay reads indices from the arena):
        // guest index buffers go through shared-memory residency like vertex data, so unchanged index
        // pages are not copied every frame. Indices were ~1 MB of the ~2 MB hub arena, and every byte
        // written into GPU-visible memory is slow in Eden (2026-10-07, [GLARENA]/[GLUPLOAD]).
        const uint32_t ib_phys = (dma_base & 0x1FFFFFFFu) & ~(esz - 1);
        const bool shm_ib = ev ? ev->ib_shm != 0
                               : (ibshm_on() && src == 0 && !fan && bytes && bytes <= 0x1000000u && ib_phys + bytes <= 0x20000000u);
        if (shm_ib) {
            if (!ev) {
                const uint64_t t_ib = gp_now();
                gpu_shm_track(f, ib_phys, bytes);
                g_gpuprof[GP_VCOPY] += gp_now() - t_ib;
                r.range_count = uint32_t(f.ranges.size()) - r.first_range;
            }
            r.ib_off = ib_phys; r.ib_shm = 1; r.ib_count = n;
        } else if (fan) {
            // Rewrite as a list, copying RAW guest elements (the VS applies the endian swap).
            uint32_t tris = n >= 3 ? n - 2 : 0;
            r.ib_off = f.alloc(tris ? tris * 3 * esz : 4, 16);
            uint8_t* o = f.arena.data() + r.ib_off;
            for (uint32_t t = 0; t < tris; ++t) {
                memcpy(o, srcp, esz); memcpy(o + esz, srcp + (t + 1) * esz, esz); memcpy(o + 2 * esz, srcp + (t + 2) * esz, esz);
                o += 3 * esz;
            }
            r.ib_count = tris * 3;
        } else {
            r.ib_off = f.alloc(bytes ? bytes : 4, 16);
            if (bytes) memcpy(f.arena.data() + r.ib_off, srcp, bytes);
            r.ib_count = n;
        }
    } else if (fan) {
        // Auto-indexed fan: host-order 32-bit list (vertex_index_endian is 0 for auto draws).
        uint32_t tris = nidx >= 3 ? nidx - 2 : 0;
        r.ib_off = f.alloc(tris ? tris * 12 : 4, 16);
        uint32_t* o = reinterpret_cast<uint32_t*>(f.arena.data() + r.ib_off);
        for (uint32_t t = 0; t < tris; ++t) { o[3 * t] = 0; o[3 * t + 1] = t + 1; o[3 * t + 2] = t + 2; }
        r.ib_count = tris * 3; r.ib_32bit = 1;
    }
    if (gs_type) {
        size_t gsz = 0;
        r.gs_dxbc = lsw_gpu_geometry_shader(gs_type, d.gs_key_bits, &gsz);
        r.gs_size = uint32_t(gsz); r.gs_type = gs_type;
    }
    r.blendcontrol = g_xe_regs[0x2201]; r.color_mask = g_xe_regs[0x2104];
    { static const uint32_t ci[4] = {0x2001, 0x2003, 0x2004, 0x2005}, bc[4] = {0x2201, 0x2209, 0x220A, 0x220B};
      for (int i = 0; i < 4; ++i) { r.color_info_mrt[i] = g_xe_regs[ci[i]]; r.blend_mrt[i] = g_xe_regs[bc[i]]; }
      r.ps_rt_mask = d.ps_dxbc ? d.ps_color_targets : 0; }
    r.ps_writes_depth = d.ps_writes_depth;
    r.stencil_ref = g_xe_regs[0x210D]; r.stencil_ref_bf = g_xe_regs[0x210C];
    r.depthcontrol = xe_depthcontrol(); r.sc_mode_cntl = g_xe_regs[0x2205];
    memcpy(r.viewport, d.viewport, sizeof(r.viewport)); memcpy(r.scissor, d.scissor, sizeof(r.scissor));
    r.ps_tex_count = d.ps_tex_count; r.ps_smp_count = d.ps_smp_count;
    r.vs_tex_count = d.vs_tex_count; r.vs_smp_count = d.vs_smp_count;
#ifndef __SWITCH__
    for (uint32_t i = 0; i < d.ps_tex_count && i < 32; ++i) { r.ps_tex_fetch[i] = uint8_t(d.ps_tex[i].fetch_constant); r.ps_tex_dim[i] = uint8_t(d.ps_tex[i].dimension); }
    for (uint32_t i = 0; i < d.vs_tex_count && i < 32; ++i) { r.vs_tex_fetch[i] = uint8_t(d.vs_tex[i].fetch_constant); r.vs_tex_dim[i] = uint8_t(d.vs_tex[i].dimension); }
    for (uint32_t i = 0; i < d.ps_smp_count && i < 32; ++i) r.ps_smp[i] = d.ps_smp[i];
    for (uint32_t i = 0; i < d.vs_smp_count && i < 32; ++i) r.vs_smp[i] = d.vs_smp[i];
#endif
    // (r was built in place in f.draws)
    if (recprof) {
        rp_tail += gp_now() - rp0;
        if (++rp_n % 20000 == 0) {
            printf("[RECPROF] %llu draws, us per draw: consts %.3f, indices+record %.3f (record %zu B)\n", (unsigned long long)rp_n,
                   rp_consts / 1e3 / 20000, rp_tail / 1e3 / 20000, sizeof(LswGpuDrawRec));
            printf("[RECPROF]   reused from the previous draw (%%): sys %.0f vsf %.0f psf %.0f bool %.0f fetch %.0f; VS floats %.0f B avg, %.0f%% with 256 (8 KB block)\n",
                   rp_hit[0] / 200.0, rp_hit[1] / 200.0, rp_hit[2] / 200.0, rp_hit[3] / 200.0, rp_hit[4] / 200.0, rp_vsf_bytes / 20000.0, rp_vsf_big / 200.0);
            fflush(stdout); rp_consts = rp_tail = 0; for (auto& x : rp_hit) x = 0; rp_vsf_bytes = rp_vsf_big = 0;
        }
    }
    static uint64_t nrec = 0; if (++nrec <= 5 || (nrec % 5000) == 0)
        dbg_ram("[GPUDRAW] rec #%llu prim=%u n=%u ib=%u ranges=%u vsf=%u psf=%u tex=%u VS=%zuB PS=%zuB\n", (unsigned long long)nrec, prim, nidx, r.ib_count, r.range_count, d.vs_float_count, d.ps_float_count, d.ps_tex_count, d.vs_dxbc_size, d.ps_dxbc_size);
    return true;
}

// Key Xenos RB register dword-indices (xenia xenos.h).
enum {
    XE_RB_SURFACE_INFO   = 0x2000,  // pitch | msaa | (hi-z?)
    XE_RB_COLOR_INFO     = 0x2001,  // edram color base + color format
    XE_RB_DEPTH_INFO     = 0x2002,
    XE_SQ_PROGRAM_CNTL   = 0x2180,  // VS/PS GPR + size counts
    XE_SQ_CONTEXT_MISC   = 0x2181,
    XE_RB_MODECONTROL    = 0x2208,  // edram_mode bits[2:0]: 0=color+depth, 4=copy/resolve
    XE_RB_COPY_CONTROL   = 0x2318,
    XE_RB_COPY_DEST_BASE = 0x2319,  // resolve destination guest address (the framebuffer)
    XE_RB_COPY_DEST_PITCH= 0x231A,
    XE_RB_COPY_DEST_INFO = 0x231B,
    XE_RB_DEPTH_CLEAR    = 0x231D,
    XE_RB_COLOR_CLEAR    = 0x231E,  // clear color (packed per color format)
    XE_RB_COLOR_CLEAR_LO = 0x231F,
};

// ── PM4 command TRACE → RAM, dumped once (for offline review + Xenia compare) ────
// Env-gated (LSWTCS_PM4LOG=1), OFF by default. To keep per-packet cost CONSTANT
// (this laptop shares RAM between CPU/GPU; we mimic the GPU streaming commands and
// avoid file I/O that would perturb the timing-fragile async-load race), every
// command is appended to a preallocated RAM buffer. The whole buffer is written to
// pm4_trace.log in ONE pass when capture ends — triggered automatically at frame
// PM4_TRACE_DUMP_FRAME (a hard process kill skips atexit, so we cannot rely on it).
static char*           g_pm4_buf          = nullptr;   // preallocated RAM buffer
static size_t          g_pm4_buf_cap      = 0;
static size_t          g_pm4_buf_len      = 0;
static bool            g_pm4_trace_on     = false;
static bool            g_pm4_dumped       = false;
static uint32_t        g_pm4_trace_frame  = 0;
static uint32_t        g_pm4_dump_frame   = 300;        // dump after this many frames
static std::mutex      g_pm4_trace_mutex;

static void pm4_trace_open() {
    static bool init = false;
    if (init) return; init = true;
    if (!getenv("LSWTCS_PM4LOG")) return;
    if (const char* df = getenv("LSWTCS_PM4LOG_FRAMES")) { uint32_t v = (uint32_t)atoi(df); if (v) g_pm4_dump_frame = v; }
    g_pm4_buf_cap = 128u * 1024 * 1024;                 // 128 MB
    g_pm4_buf = (char*)malloc(g_pm4_buf_cap);
    if (g_pm4_buf) g_pm4_trace_on = true;
}

static void pm4_trace_dump() {
    if (!g_pm4_trace_on || g_pm4_dumped) return;
    g_pm4_dumped = true;                                 // stop logging (capture done)
    FILE* f = fopen("pm4_trace.log", "wb");
    if (f) { fwrite(g_pm4_buf, 1, g_pm4_buf_len, f); fclose(f); }
}

// Append one formatted command line (RAM only — constant cost, no file I/O).
static void pm4_trace(int depth, const char* fmt, ...) {
    if (!g_pm4_trace_on || g_pm4_dumped) return;
    std::lock_guard<std::mutex> lk(g_pm4_trace_mutex);
    if (g_pm4_buf_len + 320 >= g_pm4_buf_cap) { pm4_trace_dump(); return; }
    char* p = g_pm4_buf + g_pm4_buf_len;
    for (int i = 0; i < depth && i < 8; i++) { *p++ = ' '; *p++ = ' '; }
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(p, 256, fmt, ap); va_end(ap);
    if (n < 0) n = 0; if (n > 256) n = 256;
    p += n; *p++ = '\n';
    g_pm4_buf_len = (size_t)(p - g_pm4_buf);
}

// Per-frame marker (called from VdSwap). Triggers the one-shot dump at the limit.
static void pm4_trace_frame() {
    pm4_trace_open();
    if (!g_pm4_trace_on || g_pm4_dumped) return;
    pm4_trace(0, "==== FRAME %u ====", g_pm4_trace_frame);
    if (++g_pm4_trace_frame >= g_pm4_dump_frame) pm4_trace_dump();
}

// ── CP scratch-register writeback (Xenia command_processor.cc HandleSpecialRegisterWrite) ──
// The D3D runtime delivers deferred-callback (fn,arg) to the graphics ISR by writing
// SCRATCH_REG4/5 (0x57C/0x57D) in the command stream; the CP mirrors SCRATCH_REG0..7 to
// SCRATCH_ADDR (0x1DD) + 4*i for each bit set in SCRATCH_UMSK (0x1DC). Without it the ISR
// (sub_822ADA00) finds fn==0, the deferred-list worker (sub_822D2AB0) never wakes, and the
// game stops kicking the ring after boot ([dev+11000] stuck at 1). LSWTCS_SCRATCHWB=0 disables.
static int g_scratchwb = -1;
static uint64_t g_scratch_writes = 0;
static inline void pm4_reg_side_effect(uint32_t r, uint32_t v) {
    if (r < 0x578 || r > 0x57F) return;
    if (g_scratchwb < 0) { const char* e = getenv("LSWTCS_SCRATCHWB"); g_scratchwb = (e && e[0] == '0') ? 0 : 1; }
    if (!g_scratchwb || !g_gfx_interrupt_data) return;
    uint32_t i = r - 0x578;
    uint32_t umsk = g_xe_regs[0x1DC] ? g_xe_regs[0x1DC] : 0x33u;
    if (!(umsk & (1u << i))) return;
    uint8_t* base = g_base;
    uint32_t sa = PPC_LOAD_U32(g_gfx_interrupt_data + 10900);   // guest VA of scratch block
    if (sa < 0x82000000u || sa >= 0xC0000000u) return;
    PPC_STORE_U32(sa + i * 4, v);
    if (++g_scratch_writes <= 12 || (g_scratch_writes % 2000) == 0)
        dbg_ram("[SCRATCH] #%llu reg%u=0x%08X -> [0x%08X]\n", (unsigned long long)g_scratch_writes, i, v, sa + i * 4);
}
static uint64_t g_chain_depthcap = 0, g_chain_nested = 0;
// ── Bin predication (Xenia pm4_command_processor_implement.h ExecutePacketType3) ──────────────
// Type-3 packets with header bit 0 set are predicated: skipped when (bin_select & bin_mask) == 0.
// D3D's predicated tiling sets BIN_MASK/SELECT per tile, so per-tile packets (draws, resolves, and the
// tile-replay callback it records into the deferred stream) execute only for their tile.
// LSWTCS_PREDICATE=0 executes every packet (old behaviour).
// (g_bin_mask / g_bin_select are defined above, before the walk-time tile skipping that reads them.)
// Returns true if the packet must be skipped. `rd(i)` reads body dword i (1-based).
template <typename RD> static bool pm4_bin_packet(uint32_t hdr, uint32_t op, uint32_t body, RD rd) {
    switch (op) {
        case 0x60: if (body >= 1) g_bin_mask = (g_bin_mask & 0xFFFFFFFF00000000ull) | rd(1); return false;
        case 0x61: if (body >= 1) g_bin_mask = (g_bin_mask & 0xFFFFFFFFull) | (uint64_t(rd(1)) << 32); return false;
        case 0x62: if (body >= 1) g_bin_select = (g_bin_select & 0xFFFFFFFF00000000ull) | rd(1); return false;
        case 0x63: if (body >= 1) g_bin_select = (g_bin_select & 0xFFFFFFFFull) | (uint64_t(rd(1)) << 32); return false;
        case 0x50: if (body >= 2) g_bin_mask = (uint64_t(rd(1)) << 32) | rd(2); return false;
        case 0x51: if (body >= 2) g_bin_select = (uint64_t(rd(1)) << 32) | rd(2); return false;
        default: break;
    }
    static int on = -1; if (on < 0) { const char* e = getenv("LSWTCS_PREDICATE"); on = (e && e[0] == '0') ? 0 : 1; }
    if (on && (hdr & 1u) && ((g_bin_select & g_bin_mask) == 0 || op == 0x64)) {
        static uint64_t n = 0; if ((++n % 20000) == 1) dbg_ram("[PREDSKIP] #%llu op=0x%02X mask=%016llX select=%016llX\n", (unsigned long long)n, op,
                                                                 (unsigned long long)g_bin_mask, (unsigned long long)g_bin_select);
        return true;
    }
    return false;
}
static void pm4_extract_ib(uint32_t phys_addr, uint32_t dword_count, int depth) {
    // IB rejects are counted and the first few logged (IBREJ): a silently skipped IB loses every
    // draw and resolve in it. Xenia masks IB pointers to physical (CpuToGpu: & 0x1FFFFFFF);
    // LSWTCS_IBMASK=0 restores the old unmasked check (pointers with upper bits were dropped).
    static int ibmask = -1; if (ibmask < 0) { const char* e = getenv("LSWTCS_IBMASK"); ibmask = (e && e[0] == '0') ? 0 : 1; }
    static uint64_t rej[4]; static uint64_t seen = 0;
    auto reject = [&](int why) {
        ++rej[why];
        static int nl = 0; if (++nl <= 30) dbg_ram("[IBREJ] why=%s addr=0x%08X len=%u depth=%d\n", why == 0 ? "depth" : why == 1 ? "len" : why == 2 ? "addr" : "?", phys_addr, dword_count, depth);
    };
    if ((++seen % 20000) == 0) dbg_ram("[IBREJ] after %llu IBs: depth=%llu len=%llu addr=%llu\n", (unsigned long long)seen, (unsigned long long)rej[0], (unsigned long long)rej[1], (unsigned long long)rej[2]);
    if (depth >= 4) { g_chain_depthcap++; reject(0); return; }
    if (dword_count == 0) return;
    if (dword_count > 0x20000u) { reject(1); return; }
    if (phys_addr & 0xE0000000u) {
        static uint64_t nm = 0; ++nm;
        if (nm <= 30 || (nm % 5000) == 0) dbg_ram("[IBREJ] upper-bit IB pointer #%llu addr=0x%08X len=%u depth=%d (%s)\n",
                                                  (unsigned long long)nm, phys_addr, dword_count, depth, ibmask ? "masked, executed" : "DROPPED");
    }
    if (ibmask) phys_addr &= 0x1FFFFFFFu;
    uint32_t guest_base = phys_addr + 0x80000000u;
    if (guest_base < 0x80000000u || guest_base >= 0xA0000000u) { reject(2); return; }
    if (cpsplit_on()) { fw_note(phys_addr, dword_count, depth, false); fw_check(); }
    ++g_gpuprof[GP_N_IB]; g_gpuprof[GP_IB_DWORDS] += dword_count; if (g_tskip_repeat) ++g_gpuprof[GP_N_IB_REPEAT];
    // One host pointer per IB instead of a fold + host translation per dword (the walk re-reads the same
    // IBs ~75 times a frame for predicated tiling; per-dword ppc_fold/lsw_host/ib_read were ~25% of the
    // GPU-command thread's walker samples, 2026-10-08). [0x80000000, 0xA0000000) folds to itself, so an
    // IB that ends below 0xA0000000 is one contiguous host block; one that wraps past it uses ib_read.
    const uint32_t* ib_host = (uint64_t(guest_base) + uint64_t(dword_count) * 4u <= 0xA0000000ull)
                              ? reinterpret_cast<const uint32_t*>(lsw_host(guest_base)) : nullptr;
    auto ib_rd = [&](uint32_t off) -> uint32_t {
        return ib_host ? __builtin_bswap32(ib_host[off]) : ib_read(guest_base, off);
    };
    uint32_t pos = 0;
#ifdef __SWITCH__
    // Tile 0 of a tiled IB: note the packets. A repeat: from its first copied draw on, only the listed ones (tile_ff_note).
    TileIbRec* const ff_cap = depth == 0 && g_tskip_capture && g_tskip_capture->ff_ok ? g_tskip_capture : nullptr;
    TileIbRec* const ff_rep = depth == 0 && g_tskip_repeat && g_ff_start_pos != ~0u ? g_tskip_repeat : nullptr;
    const bool ff_check = ff_rep && tile_ff_mode() == 2;
    if (ff_check) { g_ffv_on = false; g_ffv_ib = phys_addr; g_ffv_len = dword_count; }
    bool ff = false; uint32_t ff_i = 0;
#else
    constexpr bool ff = false;
#endif
    while (pos < dword_count) {
#ifdef __SWITCH__
        if (ff) {
            if (ff_i >= ff_rep->ff_list.size()) break;
            pos = ff_rep->ff_list[ff_i++];
            if (ib_host && ff_i + 8 < ff_rep->ff_list.size()) __builtin_prefetch(ib_host + ff_rep->ff_list[ff_i + 8]);
        } else if (ff_rep && !ff_check && pos == g_ff_start_pos && !g_tskip_broken && g_tskip_pos == g_tskip_from) {
            ff = true; ff_i = g_ff_start; ++g_ff_used;
            g_ff_ops_all += ff_rep->ops.size(); g_ff_ops_kept += ff_rep->ff_list.size();
            continue;
        }
        if (ff_check) ffv_step(pos);
#endif
        if (ib_host && !ff) { __builtin_prefetch(ib_host + pos + 96); __builtin_prefetch(ib_host + pos + 112); }   // the header load was the walk's hottest line (cache misses)
        uint32_t hdr  = ib_rd(pos);
        uint32_t type = hdr >> 30;
#ifdef __SWITCH__
        if (ff_cap) tile_ff_note(*ff_cap, pos, hdr, [&](uint32_t i) { return ib_rd(pos + i); });
#endif
        if (g_pktwin > 0 && type != 2) {
            --g_pktwin;
            char b[256];
            snprintf(b, sizeof b, "[PKTWIN] ib=0x%08X pos=%u/%u depth=%d hdr=%08X type=%u op=0x%02X(%s) body=%u d1=%08X d2=%08X\n", guest_base, pos, dword_count, depth, hdr, type,
                     type == 3 ? (hdr >> 8) & 0x7F : 0, type == 3 ? pm4_op_name((hdr >> 8) & 0x7F) : "-", ((hdr >> 16) & 0x3FFF) + 1,
                     pos + 1 < dword_count ? ib_rd(pos + 1) : 0, pos + 2 < dword_count ? ib_rd(pos + 2) : 0);
            g_pktwin_buf += b;
        }
        if (type == 2) { pos++; continue; }
        if (type == 0) {
            uint32_t cnt = ((hdr >> 16) & 0x3FFF) + 1;
            uint32_t reg = hdr & 0x7FFF;
            if (g_pm4_trace_on) pm4_trace(depth, "T0 SET_REG base=0x%04X x%u  [first=%08X]",
                                          reg, cnt, cnt ? ib_rd(pos + 1) : 0);
            // Bit 15 = write_one_reg: every value goes to the SAME register (Xenia
            // WriteOneRegisterFromRing). It was ignored, smearing such writes across `cnt` regs.
            bool one_reg = (hdr >> 15) & 1u;
            const uint32_t n = std::min<uint32_t>(cnt, dword_count - pos - 1);
            if (!one_reg && ib_host && reg + n <= 0x6000) {
                // Fast path (shader constants: thousands of registers a frame): byte-swapped block copy, then the
                // per-register hooks only where they act (regset_note: 0x2000-0x23FF and 0x4800-0x4805;
                // pm4_reg_side_effect: 0x578-0x57F). Same result as the loop below, ~1/3 of the walker's samples.
                const uint32_t* src = ib_host + pos + 1;
                bswap_copy(g_xe_regs + reg, src, n);
                cb_mark_range(reg, n); jrn(reg, n);
                if (g_cw_on && reg < 0x4400 && reg + n > 0x4000)
                    for (uint32_t r = std::max(reg, 0x4000u); r < std::min(reg + n, 0x4400u); ++r)
                        cw_note(r, 0x100, phys_addr + (pos + 1 + (r - reg)) * 4, reg, n, pos);
                auto hooks = [&](uint32_t lo, uint32_t hi) {
                    for (uint32_t r = std::max(reg, lo); r < std::min(reg + n, hi); ++r) {
                        regset_note(r, g_xe_regs[r]); pm4_reg_side_effect(r, g_xe_regs[r]);
                    }
                };
                if (regs_need_hooks(reg, n)) { hooks(0x578, 0x580); hooks(0x2000, 0x2400); hooks(0x4800, 0x4806); }
            } else
            for (uint32_t i = 0; i < cnt && pos + 1 + i < dword_count; i++) {
                uint32_t r = one_reg ? reg : reg + i;
                if (r < 0x6000) { uint32_t v = ib_rd(pos + 1 + i); g_xe_regs[r] = v; cb_mark_range(r, 1); jrn1(r); regset_note(r, v); pm4_reg_side_effect(r, v); cw_note(r, 0, 0, r, 1, pos); }
            }
            if (reg < 0x4800 && reg + cnt > 0x4000 && LSW_ENV_SET("LSWTCS_XVS")) {
                static int m = 0;
                if (++m <= 12) dbg_ram("[T0-ALU] hdr=%08X oneReg=%u reg=0x%04X cnt=%u first=%08X %08X %08X %08X\n", hdr, (hdr >> 15) & 1u, reg, cnt,
                                       ib_rd(pos + 1), ib_rd(pos + 2), ib_rd(pos + 3), ib_rd(pos + 4));
            }
            pos += 1 + cnt; continue;
        }
        if (type == 3) {
            uint32_t body  = ((hdr >> 16) & 0x3FFF) + 1;
            uint32_t op    = (hdr >> 8) & 0x7F;
            uint32_t total = 1 + body;
            if (pos + total > dword_count) break;
            if (!ff && pm4_bin_packet(hdr, op, body, [&](uint32_t i) { return ib_rd(pos + i); })) { pos += total; continue; }
            if (op == 0x64 && body >= 1 && ib_rd(pos + 1) == 0x53574150u) geom_swap_packet(ib_rd(pos + 2));
            if (op == 0x54 && body >= 1) {   // INTERRUPT inside a draw IB
                // LSWTCS_IBINT: 0 = never fire (default), 1 = fire all (hangs the title load),
                // 2 = fire only D3D's predicated-tiling replay callback 0x822D2BA0 (EndTiling hands the
                //     recorded tile list to the per-CPU worker sub_822D2AB0, which replays it per tile).
                static int on = -1; if (on < 0) { const char* e = getenv("LSWTCS_IBINT"); on = e ? atoi(e) : 2; }   // default 2: tiling replay callback
                static uint64_t n = 0, nt = 0; ++n;
                // LSWTCS_IBINT_AFTER=<swap#>: only from that swap on (the loading screen stalls with it).
                static long after = -2; if (after == -2) { const char* e = getenv("LSWTCS_IBINT_AFTER"); after = e ? atol(e) : 0; }
                extern uint64_t g_geom_swaps_pub;
                bool armed = g_geom_swaps_pub >= uint64_t(after);
                bool fire = on == 1 && armed;
                if (on == 2 && armed && g_gfx_interrupt_data) {
                    uint8_t* base = g_base;
                    uint32_t sa = PPC_LOAD_U32(g_gfx_interrupt_data + 10900);
                    if (sa >= 0x82000000u && sa < 0xC0000000u && PPC_LOAD_U32(sa + 16) == 0x822D2BA0u) {
                        fire = true;
                        if (++nt <= 10 || (nt % 500) == 0) dbg_ram("[IBINT] tiling replay #%llu arg=0x%08X\n", (unsigned long long)nt, PPC_LOAD_U32(sa + 20));
                    }
                }
                if (n <= 5 || (n % 1000) == 0) dbg_ram("[IBINT] #%llu mask=0x%02X mode=%d fired=%d\n", (unsigned long long)n, ib_rd(pos + 1), on, (int)fire);
                if (fire) pm4_fire_interrupt(ib_rd(pos + 1));
            }
            if (g_pm4_trace_on) pm4_trace(depth, "T3 %-20s op=0x%02X x%u", pm4_op_name(op), op, body);
            // OPHIST (env LSWTCS_OPHIST, removable): histogram of type-3 opcodes reaching the
            // executor, to find constant-upload packets we drop (LOAD_ALU_CONSTANT 0x2F,
            // SET_CONSTANT2 0x55, SET_SHADER_CONSTANTS 0x56) and SET_CONSTANT sub-types.
            {
                static int on = -1; if (on < 0) on = getenv("LSWTCS_OPHIST") ? 1 : 0;
                if (on) {
                    static uint64_t cnt[128], sc_type[8], total = 0;
                    cnt[op & 0x7F]++;
                    if (op == 0x2D && body >= 1) sc_type[(ib_rd(pos + 1) >> 16) & 7]++;
                    if ((++total % 400000) == 0) {
                        char b[1024]; int k = snprintf(b, sizeof b, "[OPHIST] after %llu pkts:", (unsigned long long)total);
                        for (int o = 0; o < 128 && k < 900; ++o) if (cnt[o]) k += snprintf(b + k, sizeof b - k, " %s(0x%02X)=%llu", pm4_op_name((uint32_t)o), o, (unsigned long long)cnt[o]);
                        k += snprintf(b + k, sizeof b - k, " | SET_CONSTANT types:");
                        for (int t = 0; t < 8 && k < 1000; ++t) if (sc_type[t]) k += snprintf(b + k, sizeof b - k, " t%d=%llu", t, (unsigned long long)sc_type[t]);
                        dbg_ram("%s\n", b);
                    }
                }
            }
            // GPU->memory writes inside IBs (fences / completion markers the CPU polls). Xenia performs
            // them in order with the stream; LSWTCS_IBFENCE=0 skips them (old behaviour).
            { static int ibf = -1; if (ibf < 0) { const char* e = getenv("LSWTCS_IBFENCE"); ibf = (e && e[0] == '0') ? 0 : 1; }
              if (ibf && op == 0x58 && body >= 3) {                       // EVENT_WRITE_SHD
                  uint32_t init = ib_rd(pos + 1), a = ib_rd(pos + 2), v = ib_rd(pos + 3);
                  g_xe_regs[0x21F9] = init & 0x3F; jrn1(0x21F9);              // VGT_EVENT_INITIATOR
                  if ((init >> 31) & 1) { static uint32_t ctr = 0; v = ++ctr; }
                  pm4_gpu_write(a, v);
                  static int nl = 0; if (++nl <= 16) dbg_ram("[IBFENCE] EVENT_WRITE_SHD init=0x%08X addr=0x%08X value=0x%08X\n", init, a, v);
              } else if (ibf && op == 0x3D && body >= 2) {                 // MEM_WRITE
                  uint32_t a = ib_rd(pos + 1);
                  for (uint32_t i = 0; i + 1 < body; ++i) pm4_gpu_write(a + i * 4, ib_rd(pos + 2 + i));
                  static int nl = 0; if (++nl <= 16) dbg_ram("[IBFENCE] MEM_WRITE addr=0x%08X n=%u first=0x%08X\n", a, body - 1, ib_rd(pos + 2));
              } else if (op == 0x3C && body >= 5) {                        // WAIT_REG_MEM (Xenia semantics)
                  // Waits until (reg or memory & mask) <cmp> ref. The CP stalls here on hardware; we hand
                  // the turn to the CPU side (e.g. the tile worker that writes the acknowledgement) and
                  // re-check, bounded so a never-satisfied wait cannot deadlock. Default OFF since 2026-10-05 (froze the game after the hub); LSWTCS_WAITREG=1 enables.
                  static int wr = -1; if (wr < 0) { const char* e = getenv("LSWTCS_WAITREG"); wr = (e && e[0] == '1') ? 1 : 0; }
                  if (wr) {
                      uint32_t wi = ib_rd(pos + 1), addr = ib_rd(pos + 2), ref = ib_rd(pos + 3),
                               mask = ib_rd(pos + 4);
                      bool is_mem = (wi & 0x10) != 0;
                      auto value = [&]() -> uint32_t {
                          if (is_mem) {
                              uint32_t a = (addr & ~3u) & 0x1FFFFFFFu, v;
                              memcpy(&v, g_base + 0x80000000ull + a, 4);   // host load of the guest bytes
                              switch (addr & 3) {
                                  case 1: v = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu); break;
                                  case 2: v = __builtin_bswap32(v); break;
                                  case 3: v = (v << 16) | (v >> 16); break;
                                  default: break;
                              }
                              return v;
                          }
                          uint32_t r = addr & 0x7FFF;
                          if (r == 0x0A31) { g_xe_regs[r] &= 0x7FFFFFFFu; jrn1(r); }   // COHER_STATUS_HOST: MakeCoherent clears busy
                          return r < 0x6000 ? g_xe_regs[r] : 0;
                      };
                      auto match = [&](uint32_t v) -> bool {
                          v &= mask;
                          uint32_t bits = (uint32_t(v < ref) << 1) | (uint32_t(v <= ref) << 2) | (uint32_t(v == ref) << 3) |
                                          (uint32_t(v != ref) << 4) | (uint32_t(v >= ref) << 5) | (uint32_t(v > ref) << 6) | (1u << 7);
                          return ((bits >> (wi & 7)) & 1) != 0;
                      };
                      int it = 0;
                      if (!match(value())) { if (t_cp_thread) { while (!match(value()) && it < 4000) { walk_pause_for_guest(); ++it; } }
                                             else { WalkNeedsTurn nt; while (!match(value()) && it < 4000) { sched_yield_turn(); ++it; } } }
                      static uint64_t nw = 0, nfail = 0; ++nw;
                      bool ok = match(value()); if (!ok) ++nfail;
                      if (nw <= 12 || (it && nw <= 200) || (!ok && nfail <= 20) || (nw % 50000) == 0)
                          dbg_ram("[WAITREG] #%llu %s addr=0x%08X ref=0x%08X mask=0x%08X fn=%u value=0x%08X yields=%d %s (fails %llu)\n",
                                  (unsigned long long)nw, is_mem ? "mem" : "reg", addr, ref, mask, wi & 7, value(), it, ok ? "ok" : "GAVE UP", (unsigned long long)nfail);
                  }
              } else if (op == 0x5A && body >= 2) {                        // EVENT_WRITE_EXT: screen extents
                  // D3D's predicated tiling derives each draw's bin mask from the screen extent the GPU
                  // reports here. Xenia fakes 'whole screen' (draw lands in every tile): min x/y 0,
                  // max x/y 8192>>3, z 0..1, as big-endian u16 (LSWTCS_EXTENT=0 skips).
                  static int ext = -1; if (ext < 0) { const char* e = getenv("LSWTCS_EXTENT"); ext = (e && e[0] == '0') ? 0 : 1; }
                  g_xe_regs[0x21F9] = ib_rd(pos + 1) & 0x3F; jrn1(0x21F9);
                  uint32_t a = ib_rd(pos + 2) & ~3u;
                  if (ext && a < 0x20000000u) {
                      const uint16_t v[6] = {0, 8192 >> 3, 0, 8192 >> 3, 0, 1};
                      uint8_t* d = g_base + 0x80000000ull + a;
                      for (int i = 0; i < 6; ++i) { d[i * 2] = uint8_t(v[i] >> 8); d[i * 2 + 1] = uint8_t(v[i]); }
                  }
                  static uint64_t nl = 0; if (++nl <= 4 || (nl % 100000) == 0) dbg_ram("[EXTENT] #%llu addr=0x%08X\n", (unsigned long long)nl, a);
              } else if (op == 0x46 && body >= 1) {
                  static int nl = 0; if (++nl <= 16) dbg_ram("[IBFENCE] EVENT_WRITE init=0x%08X body=%u w1=0x%08X w2=0x%08X\n", ib_rd(pos + 1), body,
                                                             body >= 2 ? ib_rd(pos + 2) : 0, body >= 3 ? ib_rd(pos + 3) : 0);
              } }
            if (op == 0x2D && body >= 1) {                 // SET_CONSTANT
                uint32_t d1    = ib_rd(pos + 1);
                uint32_t ctype = (d1 >> 16) & 0xFF;
                uint32_t coff  = d1 & 0x7FF;
                uint32_t base  = (ctype==0)?0x4000 : (ctype==1)?0x4800 :
                                 (ctype==2)?0x4900 : (ctype==3)?0x4908 : (ctype==4)?0x2000 : 0;
                if (base) cb_mark_range(base + coff, body - 1);
                if (base && ib_host && !g_cw_on && base + coff + body - 1 <= 0x6000 && !regs_need_hooks(base + coff, body - 1))
                    bswap_copy(g_xe_regs + base + coff, ib_host + pos + 2, body - 1);   // body fits the IB (checked above)
                else if (base) for (uint32_t i = 0; i < body - 1 && pos + 2 + i < dword_count; i++)
                    if (base + coff + i < 0x6000) { uint32_t v = ib_rd(pos + 2 + i); g_xe_regs[base + coff + i] = v; regset_note(base + coff + i, v);
                        cw_note(base + coff + i, 0x2D, 0, coff, body - 1, pos); }
                if (base) jrn(base + coff, body - 1);
            } else if (op == 0x2F && body >= 3) {          // LOAD_ALU_CONSTANT (from memory)
                // Matches Xenia ExecutePacketType3_LOAD_ALU_CONSTANT. This is how the game
                // uploads its matrices/fetch constants (15k packets per run, OPHIST); it was
                // previously DROPPED, so the register file never held the real constants.
                // LSWTCS_LOADALU=0 restores the old behaviour.
                static int on = -1; if (on < 0) { const char* e = getenv("LSWTCS_LOADALU"); on = (e && e[0] == '0') ? 0 : 1; }
                if (on) {
                    uint32_t addr  = ib_rd(pos + 1) & 0x3FFFFFFFu;
                    uint32_t ot    = ib_rd(pos + 2);
                    uint32_t size  = ib_rd(pos + 3) & 0xFFFu;
                    uint32_t index = ot & 0x7FFu, ctype = (ot >> 16) & 0xFFu;
                    uint32_t rbase = (ctype == 0) ? 0x4000u : (ctype == 1) ? 0x4800u : (ctype == 2) ? 0x4900u :
                                     (ctype == 3) ? 0x4908u : (ctype == 4) ? 0x2000u : 0u;
                    uint32_t src = addr + 0x80000000u;
                    if (rbase && src >= 0x80000000u && src < 0xA0000000u) {
                        if (size && !g_cw_on && rbase + index + size <= 0x6000 && uint64_t(src) + size * 4ull <= 0xA0000000ull &&
                            !(src & 3) && !regs_need_hooks(rbase + index, size)) {
                            bswap_copy(g_xe_regs + rbase + index, reinterpret_cast<const uint32_t*>(lsw_host(src)), size);
                            cb_mark_range(rbase + index, size);
                        } else
                        for (uint32_t i = 0; i < size; ++i) {
                            uint32_t r = rbase + index + i;
                            if (r >= 0x6000) break;
                            uint32_t v = ib_read(src, i);
                            g_xe_regs[r] = v; cb_mark_range(r, 1); regset_note(r, v);
                            cw_note(r, 0x2F, src + i * 4, index, size, pos);
                        }
                        jrn(rbase + index, size);
                    }
                    // XVS diag: every load that covers VS c0..c3 (dwords 0..15) — the matrix.
                    if (ctype == 0 && index < 16 && LSW_ENV_SET("LSWTCS_XVS")) {
                        static int m = 0;
                        if (++m <= 10 && src >= 0x80000000u && src < 0xA0000000u)
                            dbg_ram("[LOADALU-C0] index=%u size=%u src=0x%08X words=%08X %08X %08X %08X %08X %08X %08X %08X\n", index, size, src,
                                    ib_read(src,0), ib_read(src,1), ib_read(src,2), ib_read(src,3), ib_read(src,4), ib_read(src,5), ib_read(src,6), ib_read(src,7));
                    }
                    static int n = 0;
                    if (LSW_ENV_SET("LSWTCS_OPHIST") && ++n <= 12)
                        dbg_ram("[LOADALU#%d] type=%u index=%u size=%u src=0x%08X first=%08X\n", n, ctype, index, size, src,
                                (src >= 0x80000000u && src < 0xA0000000u && size) ? ib_read(src, 0) : 0);
                }
            } else if ((op == 0x55 || op == 0x56) && body >= 2) {   // SET_CONSTANT2 / SET_SHADER_CONSTANTS
                uint32_t index = ib_rd(pos + 1) & 0xFFFFu;   // absolute register index
                if (ib_host && !g_cw_on && index + body - 1 <= 0x6000 && !regs_need_hooks(index, body - 1)) {
                    bswap_copy(g_xe_regs + index, ib_host + pos + 2, body - 1);
                    cb_mark_range(index, body - 1);
                } else
                for (uint32_t i = 0; i + 1 < body && pos + 2 + i < dword_count; ++i) {
                    uint32_t r = index + i; if (r >= 0x6000) break;
                    uint32_t v = ib_rd(pos + 2 + i); g_xe_regs[r] = v; cb_mark_range(r, 1); regset_note(r, v); cw_note(r, op, 0, index, body - 1, pos);
                }
                jrn(index, body - 1);
            } else if (op == 0x27 && body >= 2) {          // IM_LOAD (microcode by addr)
                g_imload27++;
                uint32_t d1 = ib_rd(pos + 1);
                uint32_t d2 = ib_rd(pos + 2);
                uint32_t stype = d1 & 0x3;                  // 0=VS, 1=PS
                uint32_t gaddr = (d1 & ~0xFu) + 0x80000000u;
                uint32_t ssize = d2 & 0xFFFF;
                if (g_pm4_trace_on) pm4_trace(depth, "   IM_LOAD %s addr=0x%08X size=%u dw",
                                              stype ? "PS" : "VS", gaddr, ssize);
                { static uint32_t nst = 0; uint32_t start = d2 >> 16;   // DIAG: instruction-memory start offset
                  if (start && nst < 60) { ++nst; printf("[IMSTART] IM_LOAD %s addr=0x%08X start=%u size=%u SQ_PROGRAM_CNTL=%08X SQ_VS_PROGRAM=%08X SQ_PS_PROGRAM=%08X\n",
                      stype ? "PS" : "VS", gaddr, start, ssize, g_xe_regs[0x2180], g_xe_regs[0x21F7], g_xe_regs[0x21F6]); fflush(stdout); } }
                if (stype == 0) { g_vs_addr = gaddr; g_vs_size = ssize; g_cb_dirty |= 16u; jrn_shader(0); imlog_vs("IM_LOAD", gaddr, ssize); ucw_add(gaddr, ssize); }
                else            { g_ps_addr = gaddr; g_ps_size = ssize; g_cb_dirty |= 32u; jrn_shader(1); if (g_imlog_left > 0) { printf("[IMLOG] IM_LOAD PS addr=0x%08X size=%u\n", gaddr, ssize); fflush(stdout); } }
                // DIAG (LSWTCS_UCODELOG=1; was always on, and its byte-wise hash of every VS load was the
                // hottest line of the walk): the same VS address loaded with different microcode
                // (runtime shader patching, e.g. vfetch stride) -> [UCODE] line.
                if (LSW_ENV_SET("LSWTCS_UCODELOG") && stype == 0 && gaddr >= 0x80000000u && gaddr < 0xA0000000u && ssize && ssize < 0x4000) {
                    static std::unordered_map<uint32_t, uint64_t> seen; static uint32_t nlog = 0;
                    const uint8_t* p = g_base + gaddr; uint64_t h = 1469598103934665603ull;
                    for (uint32_t i = 0; i < ssize * 4; ++i) h = (h ^ p[i]) * 1099511628211ull;
                    auto it = seen.find(gaddr);
                    if (it != seen.end() && it->second != h && nlog < 200) {
                        ++nlog; printf("[UCODE] VS 0x%08X (%u dw) changed %016llX -> %016llX\n", gaddr, ssize,
                                       (unsigned long long)it->second, (unsigned long long)h); fflush(stdout);
                    }
                    seen[gaddr] = h;
                }
            } else if (op == 0x2B && body >= 2) {          // IM_LOAD_IMMEDIATE (inline microcode)
                // Xenos PM4_IM_LOAD_IMMEDIATE = 0x2B (NOT 0x28 — earlier code had the wrong
                // opcode, so this never fired and looked like "no shaders loaded"). Packet:
                // d0=shader_type(0=VS,1=PS), d1=start<<16|size_dwords, then inline microcode.
                g_imload28++;
                uint32_t d1 = ib_rd(pos + 1);  // shader_type | start
                uint32_t d2 = ib_rd(pos + 2);  // start<<16 | size_dwords
                uint32_t stype = d1 & 0x3;
                uint32_t gaddr = guest_base + (pos + 3) * 4;  // inline microcode location
                uint32_t ssize = d2 & 0xFFFF;
                { static uint32_t nst = 0; uint32_t start = d2 >> 16;   // DIAG: instruction-memory start offset
                  if (start && nst < 60) { ++nst; printf("[IMSTART] IM_LOAD_IMMEDIATE %s start=%u size=%u SQ_VS_PROGRAM=%08X SQ_PS_PROGRAM=%08X\n",
                      stype ? "PS" : "VS", start, ssize, g_xe_regs[0x21F7], g_xe_regs[0x21F6]); fflush(stdout); } }
                if (stype == 0) { g_vs_addr = gaddr; g_vs_size = ssize; g_cb_dirty |= 16u; jrn_shader(0); imlog_vs("IM_LOAD_IMM", gaddr, ssize); }
                else            { g_ps_addr = gaddr; g_ps_size = ssize; g_cb_dirty |= 32u; jrn_shader(1); if (g_imlog_left > 0) { printf("[IMLOG] IM_LOAD_IMM PS addr=0x%08X size=%u\n", gaddr, ssize); fflush(stdout); } }
            } else if (op == 0x21 && body >= 3) {            // REG_RMW (NOT a draw)
                // Register read-modify-write. Xenia semantics: reg = rmw_info & 0x1FFF;
                // value = regfile[reg]; if(bit31) value &= regfile[and_mask&0x1FFF] else value &= and_mask;
                // if(bit30) value |= regfile[or_mask&0x1FFF] else value |= or_mask; writeReg(reg,value).
                uint32_t rmw_info = ib_rd(pos + 1);
                uint32_t and_mask = ib_rd(pos + 2);
                uint32_t or_mask  = ib_rd(pos + 3);
                uint32_t reg = rmw_info & 0x1FFF;
                uint32_t v = g_xe_regs[reg];
                v &= (rmw_info & 0x80000000u) ? g_xe_regs[and_mask & 0x1FFF] : and_mask;
                v |= (rmw_info & 0x40000000u) ? g_xe_regs[or_mask & 0x1FFF]  : or_mask;
                g_xe_regs[reg] = v; cb_mark_range(reg, 1); jrn1(reg);
                regset_note(reg, v);
            } else if (op == 0x22 || op == 0x36) {           // DRAW_INDX / DRAW_INDX_2
                g_draw_total++;
                uint32_t mode = g_xe_regs[XE_RB_MODECONTROL] & 0x7;
                extern uint32_t g_draw_mode_hist[8]; g_draw_mode_hist[mode & 7]++;
                framemap_event(mode);
                // DIAG (2026-06-16): unconditionally log the first 16 DRAW packets so we can tell
                // whether these are REAL draws (sane prim/num_indices/VS addr) or misparsed dwords,
                // and at what IB depth they sit.
                if (LSW_ENV_SET("LSWTCS_DRAWLOG")) {
                    static int s_drawlog = 0;
                    if (s_drawlog < 16) { s_drawlog++;
                        uint32_t di = ib_rd(pos + (op == 0x22 ? 2 : 1));
                        dbg_ram("[DRAWLOG#%d] op=0x%02X depth=%d body=%u prim=%u num_indices=%u mode=%u "
                                "VS=0x%08X/%u PS=0x%08X/%u IB=0x%08X@%u\n",
                                s_drawlog, op, depth, body, di & 0x3F, (di >> 16) & 0xFFFF, mode,
                                g_vs_addr, g_vs_size, g_ps_addr, g_ps_size, guest_base, pos);
                    }
                }
                // DRAWLOG2 (env LSWTCS_DRAWLOG2, removable): the first 24 draws whose VS is NOT the
                // 27-dword system/fade shader — i.e. real menu geometry after the titles load. Dumps
                // the raw packet body (DRAW_INDX 0x22: [0]viz [1]initiator [2]index base [3]index
                // size/type; DRAW_INDX_2 0x36: [0]initiator then inline indices) plus the first
                // vertex fetch constant, to design general indexed-draw support (Phase 3).
                if (LSW_ENV_SET("LSWTCS_DRAWLOG2") && g_vs_size > 40 && mode == 4) {
                    static int s_d2 = 0;
                    if (s_d2 < 24) { s_d2++;
                        uint32_t w[6]; for (int i = 0; i < 6; ++i) w[i] = (uint32_t)i < body ? ib_rd(pos + 1 + i) : 0;
                        dbg_ram("[DRAWLOG2#%d] op=0x%02X body=%u mode=%u VS=0x%08X/%u PS=0x%08X/%u pkt=%08X %08X %08X %08X %08X %08X vfc0=%08X %08X vfc1=%08X %08X\n",
                                s_d2, op, body, mode, g_vs_addr, g_vs_size, g_ps_addr, g_ps_size,
                                w[0], w[1], w[2], w[3], w[4], w[5],
                                g_xe_regs[0x4800], g_xe_regs[0x4801], g_xe_regs[0x4802], g_xe_regs[0x4803]);
                        // Vertex fetch constants are 2-dword pairs with type (dw0 & 3) == 3:
                        // base = dw0 & ~3 (physical bytes), size = (dw1 >> 2) & 0xFFFFFF dwords,
                        // endian = dw1 & 3. List every type-3 pair across the 96 pair slots.
                        char vb[600]; int k = 0;
                        for (uint32_t pi = 48; pi < 96 && k < 560; ++pi) {
                            uint32_t a = g_xe_regs[0x4800 + pi * 2], b = g_xe_regs[0x4801 + pi * 2];
                            if ((a & 3u) == 3u)
                                k += snprintf(vb + k, sizeof vb - k, " [%u]base=0x%08X sz=%u end=%u", pi, a & ~3u, (b >> 2) & 0xFFFFFFu, b & 3u);
                        }
                        vb[k] = 0;
                        dbg_ram("[DRAWLOG2#%d]   vfetch-type3:%s\n", s_d2, k ? vb : " (none)");
                    }
                }
                if (g_pm4_trace_on) {
                    uint32_t di = ib_rd(pos + (op == 0x22 ? 2 : 1));
                    pm4_trace(depth, "   DRAW %s prim=%u num_indices=%u mode=%u VS=0x%08X/%u PS=0x%08X/%u",
                              pm4_op_name(op), di & 0x3F, (di >> 16) & 0xFFFF, mode,
                              g_vs_addr, g_vs_size, g_ps_addr, g_ps_size);
                }
                if (mode == 5 && g_vs_addr && gpurt_on()) {  // kDepth: depth-only pass (GPU path only)
                    uint32_t init5 = ib_rd(pos + (op == 0x22 ? 2 : 1));
                    uint32_t src5 = (init5 >> 6) & 3;
                    if (op == 0x22 && body >= 4)
                        gpu_record_draw(ib_rd(pos + 2), ib_rd(pos + 3), ib_rd(pos + 4), nullptr, 0, 5);
                    else if (src5 == 2)
                        gpu_record_draw(init5, 0, 0, nullptr, 0, 5);
                    else if (op == 0x36 && src5 == 1 && body >= 2)
                        gpu_record_draw(init5, 0, 0, reinterpret_cast<const uint8_t*>(lsw_host(guest_base + (pos + 2) * 4)), body - 1, 5);
                }
                if (mode == 4 && g_vs_addr) {               // kColorDepth geometry → collect
                    uint32_t init = ib_rd(pos + (op == 0x22 ? 2 : 1));
                    uint32_t nidx = (init >> 16) & 0xFFFF;
                    uint32_t vb = (g_xe_regs[0x4800] & ~0x3u) + 0x80000000u;
                    // DIAG: log each DISTINCT (VS first-dword,size) menu shader once, with its PS
                    // and bound texture fetch const (0x4900 = SET_CONSTANT type2). Identifies what
                    // the menu draws are (match VS bytes to xenia/shdump) + whether textures bind.
                    if (LSW_ENV_SET("LSWTCS_SHADERID")) {
                        static uint32_t seen[32]; static int nseen=0;
                        uint32_t vd0 = (g_vs_addr>=0x82000000u&&g_vs_addr<0xA0000000u)?ib_read(g_vs_addr,0):0;
                        uint32_t key = vd0 ^ (g_vs_size<<24);
                        bool nw=true; for(int i=0;i<nseen;i++) if(seen[i]==key) nw=false;
                        if (nw && nseen<32) { seen[nseen++]=key;
                            uint32_t pd0=(g_ps_addr>=0x82000000u&&g_ps_addr<0xA0000000u)?ib_read(g_ps_addr,0):0;
                            VtxFmt vf; bool dec = geom_decode_vs(g_vs_addr, g_vs_size, &vf);
                            dbg_ram("[SHADERID#%d] VSd0=%08X sz=%u PSd0=%08X sz=%u nidx=%u | DECODE=%d stride=%u pos@%d col@%d(fmt%d) uv@%d(fmt%d)\n",
                                    nseen, vd0, g_vs_size, pd0, g_ps_size, nidx,
                                    dec?1:0, vf.stride, vf.pos_off, vf.col_off, vf.col_fmt, vf.uv_off, vf.uv_fmt);
                            // Full 6-dword texture fetch const 0 (0x4900): [0]type/sign/clamp, [1]base/pitch,
                            // [2]w/h, [3]format/swizzle, [4]filter, [5]mip — for texture decode.
                            dbg_ram("[TEXCONST#%d] fc0= %08X %08X %08X %08X %08X %08X\n", nseen,
                                    g_xe_regs[0x4900],g_xe_regs[0x4901],g_xe_regs[0x4902],
                                    g_xe_regs[0x4903],g_xe_regs[0x4904],g_xe_regs[0x4905]);
                        }
                    }
                    if (g_xvs_on < 0) {
                        { const char* e = getenv("LSWTCS_XVS"); g_xvs_on = (e && e[0] == '0') ? 0 : 1; }   // default ON (GPU-path fallback)
                        const char* t = getenv("LSWTCS_XVS_TINT"); g_xvs_tint = (t && t[0] == '1') ? 1 : 0;
                    }
                    // Route every draw through the real VS on the CPU. LSWTCS_XVS_ALLDRAWS=0 keeps the
                    // old behaviour (only DMA-indexed DRAW_INDX; the rest went to the UI-only path,
                    // which assumes a pass-through VS -- backgrounds/starfields vanished there).
                    static int alld = -1; if (alld < 0) { const char* e = getenv("LSWTCS_XVS_ALLDRAWS"); alld = (e && e[0] == '0') ? 0 : 1; }
                    uint32_t init0 = ib_rd(pos + (op == 0x22 ? 2 : 1));
                    uint32_t srcsel = (init0 >> 6) & 3;   // 0 = DMA indices, 1 = immediate, 2 = auto
                    bool gpu_done = false;
                    if (op == 0x22 && body >= 4)
                        gpu_done = gpu_record_draw(ib_rd(pos + 2), ib_rd(pos + 3), ib_rd(pos + 4), nullptr, 0);
                    else if (srcsel == 2)
                        gpu_done = gpu_record_draw(init0, 0, 0, nullptr, 0);
                    else if (op == 0x36 && srcsel == 1 && body >= 2)
                        gpu_done = gpu_record_draw(init0, 0, 0, reinterpret_cast<const uint8_t*>(lsw_host(guest_base + (pos + 2) * 4)), body - 1);
                    if (!gpu_done) {   // census of draws the GPU path did not take
                        static uint32_t miss[64]; static uint32_t nmiss = 0;
                        uint32_t key = ((op == 0x36) ? 32u : 0u) | (srcsel << 3) | ((init0 & 0x3F) < 8 ? (init0 & 7) : 7);
                        miss[key & 63]++;
                        if ((++nmiss % 20000) == 0) {
                            char b[512]; int k = snprintf(b, sizeof b, "[GPUMISS] after %u:", nmiss);
                            for (int i = 0; i < 64 && k < 480; ++i) if (miss[i]) k += snprintf(b + k, sizeof b - k, " op%s/src%u/prim%u=%u", (i & 32) ? "36" : "22", (i >> 3) & 3, i & 7, miss[i]);
                            dbg_ram("%s\n", b);
                        }
                    }
                    if (gpu_done) {
                    } else
                    if (g_xvs_on && op == 0x22 && body >= 4) {
                        // Real VS on the CPU for DMA-indexed draws (the menu geometry).
                        xvs_draw(ib_rd(pos + 2), ib_rd(pos + 3),
                                 ib_rd(pos + 4));
                    } else if (g_xvs_on && alld && srcsel == 2) {
                        xvs_draw(init0, 0, 0);                                    // auto-indexed
                    } else if (g_xvs_on && alld && op == 0x36 && srcsel == 1 && body >= 2) {
                        // Inline indices follow the initiator inside the packet: present them as a
                        // DMA index buffer at the packet's physical address.
                        bool i32 = (init0 >> 11) & 1;
                        uint32_t phys = (guest_base + (pos + 2) * 4) - 0x80000000u;
                        uint32_t endian = i32 ? 2u : 1u;                          // k8in32 / k8in16
                        xvs_draw(init0 & ~0xC0u, phys, ((body - 1) * (i32 ? 1u : 2u)) | (endian << 30));
                    } else {
                        geom_collect_draw(vb, nidx, g_vs_addr, g_vs_size);
                    }
                }
                if (mode == 6) {                            // kCopy = EDRAM resolve
                    g_resolve_total++;
                    if (cpsplit_on()) cp_ev_resolve(); else gpu_record_resolve(nullptr);
                    uint32_t dest = g_xe_regs[XE_RB_COPY_DEST_BASE];
                    if (dest) {
                        g_resolve_dest.store(dest, std::memory_order_relaxed);
                        g_resolve_clear.store(g_xe_regs[XE_RB_COLOR_CLEAR], std::memory_order_relaxed);
                        g_resolve_pending.store(true, std::memory_order_relaxed);
                    }
                } else if (g_draws_captured < 6 && mode == 4 && g_vs_addr) {   // DIAG: capture first SHADED mode-4 draws
                    dbg_ram("[DRAWANY#%d] mode=%u MODECONTROL=0x%08X\n", g_draws_captured+1, mode, g_xe_regs[XE_RB_MODECONTROL]);
                    // Capture the first few steady-state GEOMETRY draws to scope the
                    // shader translator: draw params + shader/vertex state + microcode.
                    g_draws_captured++;
                    if (g_draws_captured == 1)
                        dbg_ram("[DRAWCAP] first geometry draw at ~%llu ms\n", _kstub_start_ms());
                    uint32_t init = ib_rd(pos + (op == 0x22 ? 2 : 1));
                    dbg_ram("[DRAWCAP#%d] op=0x%02X prim=%u num_indices=%u init=0x%08X imload27=%u imload28=%u\n",
                           g_draws_captured, op, init & 0x3F, (init >> 16) & 0xFFFF, init,
                           g_imload27, g_imload28);
                    dbg_ram("[DRAWCAP#%d] SQ_PROGRAM_CNTL=0x%08X SURFACE_INFO=0x%08X COLOR_INFO=0x%08X VS=0x%08X/%u PS=0x%08X/%u\n",
                           g_draws_captured, g_xe_regs[XE_SQ_PROGRAM_CNTL],
                           g_xe_regs[XE_RB_SURFACE_INFO], g_xe_regs[XE_RB_COLOR_INFO],
                           g_vs_addr, g_vs_size, g_ps_addr, g_ps_size);
                    for (uint32_t i = 0; i < 8; i += 2)
                        if (g_xe_regs[0x4800 + i] | g_xe_regs[0x4800 + i + 1])
                            dbg_ram("[DRAWCAP#%d]   vf[%u] %08X %08X\n", g_draws_captured, i/2,
                                   g_xe_regs[0x4800 + i], g_xe_regs[0x4800 + i + 1]);
                    // Dump the vertex buffer content (fetch const 0 base) to see the format.
                    // Include the GPU/ring region (0x9F2xxxxx) where UI vertex buffers live.
                    { uint32_t vb = (g_xe_regs[0x4800] & ~0x3u) + 0x80000000u;
                      uint32_t vsz = g_xe_regs[0x4801];   // fetch const dword1 (size/stride bits)
                      if (vb >= 0x82000000u && vb < 0xA0000000u) {
                        dbg_ram("[DRAWCAP#%d]   VB @0x%08X sizecst=0x%08X:\n", g_draws_captured, vb, vsz);
                        for (uint32_t i = 0; i < 24; i += 4)
                            dbg_ram("[DRAWCAP#%d]     %08X %08X %08X %08X\n", g_draws_captured,
                                   ib_read(vb,i), ib_read(vb,i+1), ib_read(vb,i+2), ib_read(vb,i+3));
                      } }
                    auto dump_shader = [&](const char* tag, uint32_t g, uint32_t sz){
                        if (g < 0x82000000u || g >= 0xA0000000u) return;  // incl GPU region 0x9F2xxxxx
                        uint32_t n = sz ? (sz < 30 ? sz : 30) : 30;
                        dbg_ram("[DRAWCAP#%d] %s @0x%08X (%u dw):\n", g_draws_captured, tag, g, n);
                        for (uint32_t i = 0; i + 2 < n; i += 3)
                            dbg_ram("[DRAWCAP#%d]   %08X %08X %08X\n", g_draws_captured,
                                   ib_read(g, i), ib_read(g, i+1), ib_read(g, i+2));
                    };
                    if (g_vs_addr) dump_shader("VS", g_vs_addr, g_vs_size);
                    if (g_ps_addr) dump_shader("PS", g_ps_addr, g_ps_size);

                }
            } else if (op == 0x3F || op == 0x37) {         // nested IB
                uint32_t na = ib_rd(pos + 1);
                uint32_t nl = ib_rd(pos + 2) & 0xFFFFF;
                if (g_pm4_trace_on) pm4_trace(depth, "   -> nested IB addr=0x%08X len=%u dw", na, nl);
                g_chain_nested++;
                pm4_extract_ib(na, nl, depth + 1);
            }
            pos += total; continue;
        }
        if (type == 1) {
            // Type-1 packet: header + two register writes (Xenia ExecutePacketType1).
            // Previously fell through to pos++, so the two DATA words were parsed as packet
            // headers — misparsing whatever followed. LSWTCS_PM4T1=0 restores the old skip.
            static int t1 = -1; if (t1 < 0) { const char* e = getenv("LSWTCS_PM4T1"); t1 = (e && e[0] == '0') ? 0 : 1; }
            if (t1 && pos + 2 < dword_count) {
                uint32_t r1 = hdr & 0x7FF, r2 = (hdr >> 11) & 0x7FF;
                uint32_t d1 = ib_rd(pos + 1), d2 = ib_rd(pos + 2);
                g_xe_regs[r1] = d1; jrn1(r1); regset_note(r1, d1); pm4_reg_side_effect(r1, d1);
                g_xe_regs[r2] = d2; jrn1(r2); regset_note(r2, d2); pm4_reg_side_effect(r2, d2);
                pos += 3; continue;
            }
        }
        pos++;
    }
#ifdef __SWITCH__
    if (ff) g_bin_mask = ff_rep->ff_mask1;
    if (ff_check && g_ffv_on) ffv_step(~0u);
#endif
}

// Dump the captured RB render-state once we've seen some draws (recon).
static void pm4_dump_state() {
    dbg_ram("[RBSTATE] draws=%u resolves=%u\n", g_draw_total, g_resolve_total);
    dbg_ram("[RBSTATE]  SURFACE_INFO=0x%08X COLOR_INFO=0x%08X DEPTH_INFO=0x%08X MODECONTROL=0x%08X\n",
           g_xe_regs[XE_RB_SURFACE_INFO], g_xe_regs[XE_RB_COLOR_INFO],
           g_xe_regs[XE_RB_DEPTH_INFO], g_xe_regs[XE_RB_MODECONTROL]);
    dbg_ram("[RBSTATE]  COPY_CONTROL=0x%08X COPY_DEST_BASE=0x%08X PITCH=0x%08X INFO=0x%08X\n",
           g_xe_regs[XE_RB_COPY_CONTROL], g_xe_regs[XE_RB_COPY_DEST_BASE],
           g_xe_regs[XE_RB_COPY_DEST_PITCH], g_xe_regs[XE_RB_COPY_DEST_INFO]);
    dbg_ram("[RBSTATE]  COLOR_CLEAR=0x%08X COLOR_CLEAR_LO=0x%08X DEPTH_CLEAR=0x%08X\n",
           g_xe_regs[XE_RB_COLOR_CLEAR], g_xe_regs[XE_RB_COLOR_CLEAR_LO],
           g_xe_regs[XE_RB_DEPTH_CLEAR]);

}

// Fire graphics interrupt for each set bit in cpu_mask.
// g_interrupt_ctx must be set by the caller (VdSwap sets it around pm4_process_ring).
static void pm4_fire_interrupt(uint32_t cpu_mask) {
    if (!g_interrupt_ctx || !g_gfx_interrupt_callback) return;
    WalkNeedsTurn need_turn;   // runs the guest ISR (and may drain tile lists)
    PPCFunc* fn = PPC_LOOKUP_FUNC(g_base, g_gfx_interrupt_callback);
    if (!fn) return;
    uint32_t fired_cb = 0;
    if (g_gfx_interrupt_data) { uint8_t* base = g_base; uint32_t sa = PPC_LOAD_U32(g_gfx_interrupt_data + 10900);
        if (sa >= 0x82000000u && sa < 0xC0000000u) fired_cb = PPC_LOAD_U32(sa + 16); }
    // Guard: the D3D ISR traps (twi) when scratch4 holds the 0x0BADF00D poison the
    // runtime writes AFTER a serviced interrupt. Only a stale/replayed INTERRUPT can see it.
    if (g_gfx_interrupt_data) {
        uint8_t* base = g_base;
        uint32_t sa = PPC_LOAD_U32(g_gfx_interrupt_data + 10900);
        if (sa >= 0x82000000u && sa < 0xC0000000u) {
            uint32_t cb = PPC_LOAD_U32(sa + 16);
            static uint64_t n_ok = 0, n_poison = 0;
            if (cb == 0x0BADF00Du) { if (++n_poison <= 5 || (n_poison % 1000) == 0) dbg_ram("[IRQ] skip: scratch4=BADF00D (stale INTERRUPT) #%llu\n", (unsigned long long)n_poison); return; }
            if (++n_ok <= 10 || (n_ok % 500) == 0) dbg_ram("[IRQ] #%llu mask=0x%02X cb=0x%08X arg=0x%08X\n", (unsigned long long)n_ok, cpu_mask, cb, PPC_LOAD_U32(sa + 20));
        }
    }
    for (int n = 0; n < 6; n++) {
        if (!(cpu_mask & (1u << n))) continue;
        PPCContext icb = *g_interrupt_ctx;
        icb.r1.u32 -= 0x200;
        icb.r3.u32  = 1;
        icb.r4.u32  = g_gfx_interrupt_data;
        // Xenia EmulateCPInterruptDPC: SetActiveCpu(n) — the ISR and the deferred callback
        // read the CPU id at PCR+268 (worker slot dev+11316+cpu*80, ack bit 1<<cpu).
        uint8_t* base = g_base;
        uint32_t pcr = icb.r13.u32;
        uint8_t saved = (pcr >= 0x80000000u) ? PPC_LOAD_U8(pcr + 268) : 0;
        if (pcr >= 0x80000000u) PPC_STORE_U8(pcr + 268, (uint8_t)n);
        uint64_t gp0 = gp_now();
        cpev('I', cpu_mask, n, g_sched_id);
        fn(icb, g_base);
        g_gpuprof[GP_IRQ] += gp_now() - gp0; ++g_gpuprof[GP_N_IRQ];
        gpu_shm_new_epoch(1);
        if (pcr >= 0x80000000u) PPC_STORE_U8(pcr + 268, saved);
    }
    if (g_gfx_interrupt_data) {
        uint8_t* base = g_base;
        uint32_t mp = PPC_LOAD_U32(g_gfx_interrupt_data + 10900);
        if (mp >= 0x82000000u && mp < 0x94000000u)
            PPC_STORE_U32(mp, 0);
    }
    // TILEDRAIN (LSWTCS_TILEDRAIN, default on): the predicated-tiling callback 0x822D2BA0 only
    // queues the tile list (4-slot ring per CPU at dev+11316+cpu*80) and wakes worker sub_822D2AB0.
    // On hardware the worker runs at once; under our scheduler it lagged, the ring wrapped and it read
    // command-buffer chunks the producer had already recycled (garbage records -> null handler).
    // Interpret the queued lists right here, as the CP: sub_822D2798(slot) takes the slot lock, walks
    // each list (sub_822D2338 kicks its 0x81 segments into the ring) and pops the queue.
    if (fired_cb == 0x822D2BA0u && g_gfx_interrupt_data) {
        // LSWTCS_TILEDRAIN: 1 (default) = hand the turn to the real worker until every queue is empty
        // (exactly one list processor: running sub_822D2798 here as well corrupts its barrier);
        // 2 = interpret on this thread (only safe if the worker never runs); 0 = off.
        static int on = -1; if (on < 0) { const char* e = getenv("LSWTCS_TILEDRAIN"); on = e ? atoi(e) : 1; }
        if (on == 1) { extern bool g_tile_drain_pending; g_tile_drain_pending = true; }
        if (on == 3) {
            uint8_t* base = g_base;
            auto backlog = [&]() -> uint32_t {
                uint32_t b = 0;
                for (uint32_t c = 0; c < 6; ++c) { uint32_t slot = g_gfx_interrupt_data + 11316 + c * 80;
                    if (PPC_LOAD_U32(slot)) b += PPC_LOAD_U32(slot + 56) - PPC_LOAD_U32(slot + 60); }
                return b;
            };
            int spins = 0;
            while (backlog() && spins < 20000) { sched_yield_turn(); ++spins; }
            static uint64_t nd = 0; uint32_t left = backlog();
            if (++nd <= 12 || (nd % 1000) == 0 || left)
                { static int nl = 0; if (nl++ < 200) dbg_ram("[TILEDRAIN] #%llu yields=%d left=%u\n", (unsigned long long)nd, spins, left); }
        }
        PPCFunc* drain = on == 2 ? PPC_LOOKUP_FUNC(g_base, 0x822D2798u) : nullptr;
        if (drain) {
            uint8_t* base = g_base;
            for (uint32_t c = 0; c < 6; ++c) {
                uint32_t slot = g_gfx_interrupt_data + 11316 + c * 80;
                for (int it = 0; it < 8 && PPC_LOAD_U32(slot) != 0 && PPC_LOAD_U32(slot + 56) != PPC_LOAD_U32(slot + 60); ++it) {
                    uint32_t backlog = PPC_LOAD_U32(slot + 56) - PPC_LOAD_U32(slot + 60);
                    uint32_t q = PPC_LOAD_U32(slot + 64 + 4 * (PPC_LOAD_U32(slot + 60) & 3));
                    static uint64_t nd = 0;
                    if (++nd <= 12 || (nd % 1000) == 0)
                        dbg_ram("[TILEDRAIN] #%llu cpu=%u backlog=%u list=0x%08X first=0x%08X\n", (unsigned long long)nd, c, backlog, q,
                                (q >= 0x80000000u) ? PPC_LOAD_U32(q + 4) : 0);
                    PPCContext dc = *g_interrupt_ctx;
                    dc.r1.u32 -= 0x400;
                    dc.r3.u32 = slot;
                    uint32_t pcr = dc.r13.u32;
                    uint8_t saved = (pcr >= 0x80000000u) ? PPC_LOAD_U8(pcr + 268) : 0;
                    if (pcr >= 0x80000000u) PPC_STORE_U8(pcr + 268, (uint8_t)c);
                    drain(dc, g_base);
                    if (pcr >= 0x80000000u) PPC_STORE_U8(pcr + 268, saved);
                }
            }
        }
    }
}

// Walk the ring buffer from g_rb_rptr_dwords up to wptr_dwords, executing
// side-effects for fence/memory-write PM4 packets and stopping at PM4_XE_SWAP.
//
// Handled opcodes (Xenos — see xenia-canary/src/xenia/gpu/xenos.h):
//   0x46 PM4_EVENT_WRITE     — fence: write value to memory when event fires
//   0x58 PM4_EVENT_WRITE_SHD — VS|PS done fence: initiator|addr|value
//   0x3d PM4_MEM_WRITE       — write N dwords to guest memory
//   0x54 PM4_INTERRUPT       — fire graphics interrupt per cpu_mask bits
//   0x3f PM4_INDIRECT_BUFFER / 0x37 PM4_INDIRECT_BUFFER_PFD — recurse into IB
//   0x64 PM4_XE_SWAP         — Xenia end-of-frame marker; stop processing
//
// Type-0 (register writes) and Type-2 (NOPs) are silently skipped.
// g_interrupt_ctx is set by VdSwap so PM4_INTERRUPT can fire the callback inline.
static void pm4_process_ring(uint32_t wptr_dwords) {
    if (!g_rb_base || !g_rb_size) return;
    const uint32_t rb_dwords = g_rb_size >> 2;
    if (!rb_dwords) return;

    wptr_dwords %= rb_dwords;
    uint32_t pos = g_rb_rptr_dwords % rb_dwords;

    uint32_t dist = (wptr_dwords >= pos)
                  ? wptr_dwords - pos
                  : rb_dwords - pos + wptr_dwords;

    static uint32_t s_ev_logged = 0;
    uint32_t steps = 0;

    while (steps < dist) {
        uint32_t hdr  = rb_read(pos);
        uint32_t type = hdr >> 30;

        if (type == 2) {
            // Type-2: single NOP header
            pos = (pos + 1) % rb_dwords;
            steps++;
        } else if (type == 0) {
            // Type-0: register write header + body dwords — skip
            uint32_t body  = (hdr & 0x3FFF) + 1;
            uint32_t total = 1 + body;
            if (steps + total > dist) break;
            pos    = (pos + total) % rb_dwords;
            steps += total;
        } else if (type == 3) {
            uint32_t body  = ((hdr >> 16) & 0x3FFF) + 1;
            uint32_t op    = (hdr >> 8) & 0xFF;
            uint32_t total = 1 + body;
            if (steps + total > dist) break;

            if (op == 0x64) {
                // PM4_XE_SWAP — end of frame command stream
                pos    = (pos + total) % rb_dwords;
                steps += total;
                break;

            } else if (op == 0x46 && body >= 3) {
                // PM4_EVENT_WRITE — EOS fence write
                // Packet: header | initiator | write_addr | write_val
                uint32_t write_addr = rb_read((pos + 2) % rb_dwords);
                uint32_t write_val  = rb_read((pos + 3) % rb_dwords);
                if (pm4_write_addr_ok(write_addr)) {
                    pm4_store32(pm4_write_ga(write_addr), write_val);
                    if (s_ev_logged < 32) {
                        uint32_t ev = rb_read((pos + 1) % rb_dwords) & 0x3F;
                        dbg_ram("[PM4] EVENT_WRITE ev=%u [0x%08X]=0x%08X\n",
                               ev, write_addr, write_val);

                        s_ev_logged++;
                    }
                }

            } else if (op == 0x58 && body >= 3) {
                // PM4_EVENT_WRITE_SHD — VS|PS done fence: header|initiator|addr|val
                uint32_t write_addr = rb_read((pos + 2) % rb_dwords);
                uint32_t write_val  = rb_read((pos + 3) % rb_dwords);
                if (pm4_write_addr_ok(write_addr)) {
                    pm4_store32(pm4_write_ga(write_addr), write_val);
                    if (s_ev_logged < 32) {
                        dbg_ram("[PM4] EVENT_WRITE_SHD [0x%08X]=0x%08X\n",
                               write_addr, write_val);
 s_ev_logged++;
                    }
                }

            } else if (op == 0x3d && body >= 1) {
                // PM4_MEM_WRITE — write N dwords to guest memory
                // header | write_addr(bits[1:0]=endian) | data[0..N-1]
                uint32_t write_addr = rb_read((pos + 1) % rb_dwords) & ~3u;
                uint32_t data_cnt   = body - 1;
                if (pm4_write_addr_ok(write_addr)) {
                    write_addr = pm4_write_ga(write_addr);
                    for (uint32_t i = 0; i < data_cnt; i++) {
                        uint32_t val = rb_read((pos + 2 + i) % rb_dwords);
                        pm4_store32(write_addr + i * 4, val);
                    }
                    if (s_ev_logged < 32) {
                        dbg_ram("[PM4] MEM_WRITE [0x%08X] x%u dwords first=0x%08X\n",
                               write_addr, data_cnt,
                               rb_read((pos + 2) % rb_dwords));
 s_ev_logged++;
                    }
                }

            } else if (op == 0x54 && body >= 1) {
                // PM4_INTERRUPT — fire graphics interrupt per cpu_mask bits
                uint32_t cpu_mask = rb_read((pos + 1) % rb_dwords);
                if (s_ev_logged < 32) {
                    dbg_ram("[PM4] INTERRUPT cpu_mask=0x%02X\n", cpu_mask);
 s_ev_logged++;
                }
                pm4_fire_interrupt(cpu_mask);

            } else if ((op == 0x3f || op == 0x37) && body >= 2) {
                // PM4_INDIRECT_BUFFER / PM4_INDIRECT_BUFFER_PFD
                // IBs in this game contain only draw commands (no fence/interrupt
                // events), so parsing them provides no benefit yet and changes
                // OS thread scheduling enough to destabilise the audio thread.
                // Re-enable pm4_process_ib here once GPU draw emulation exists.
                uint32_t ib_addr = rb_read((pos + 1) % rb_dwords);
                uint32_t ib_len  = rb_read((pos + 2) % rb_dwords) & 0xFFFFF;
                // Reconnaissance: dump the IB command structure for the first few
                // frames so we can see what draw/state commands the game emits.
                static int s_dump_frames = 0;
                if (s_dump_frames < 3) {
                    s_dump_frames++;
                    g_pm4_dump_budget = 200;
                    g_pm4_draw_count  = 0;
                    dbg_ram("[IBDUMP] === frame IB addr=0x%08X len=%u ===\n", ib_addr, ib_len);
                    pm4_dump_ib(ib_addr, ib_len, 0);
                    dbg_ram("[IBDUMP] === end: %u draw packets ===\n", g_pm4_draw_count);

                } else if (s_ev_logged < 32) {
                    dbg_ram("[PM4] IB%s addr=0x%08X len=%u (skipped)\n",
                           op == 0x37 ? "_PFD" : "", ib_addr, ib_len);
 s_ev_logged++;
                }
                (void)ib_addr; (void)ib_len;
            }

            pos    = (pos + total) % rb_dwords;
            steps += total;
        } else {
            // Type-1 or unrecognised — skip one dword
            pos = (pos + 1) % rb_dwords;
            steps++;
        }
    }

    g_rb_rptr_dwords = pos;
}

// Walk the ring (the small g_rb_size buffer) modulo from our tracked read pointer,
// stopping at the NOP/zero write frontier. buffer_ptr is NOT a usable ring wptr
// (it's a non-monotonic IB-pool allocator head), so we self-pace off the frontier
// instead. Follows INDIRECT_BUFFER into draw IBs (pm4_extract_ib = read-only state
// capture; pm4_process_ib = fence servicing, gated off). Bounded to one ring lap.
static uint32_t s_rbflat_logged = 0;
static bool     g_pm4_exec_ibs  = false;   // service draw-IB fences? off (it crashes the game)
bool g_tile_drain_pending = false;

// DIAG (LSWTCS_TILEIBLOG=<swap #>): the ring-level IBs of four sampled frames (that swap, +1, +600, +1200) as [TILEIB] lines: address/length, bin
// select, window offset and scissor, draws recorded, and the registers that differ from the entry state of the
// previous run of the same IB in that frame. Shows how predicated tiling reaches the walker (same IB once per tile?)
// and what differs between the tiles, before skipping repeated tiles in the walk.
struct TileIbSnap { std::vector<uint32_t> regs; uint32_t vs, ps; };
static std::unordered_map<uint64_t, TileIbSnap> g_tile_ib_snaps;
static uint64_t g_tile_ib_frame = ~0ull;
static bool tile_ib_log_frame() {
    static const uint64_t first = [] { const char* e = getenv("LSWTCS_TILEIBLOG"); return e ? strtoull(e, nullptr, 10) : 0ull; }();
    if (!first) return false;
    const uint64_t s = g_geom_swaps_pub;
    return s == first || s == first + 1 || s == first + 600 || s == first + 1200;
}
static size_t tile_ib_log_begin(uint32_t addr, uint32_t len) {
    const size_t d0 = g_gpu_frame_build.draws.size();
    if (!tile_ib_log_frame()) return d0;
    if (g_tile_ib_frame != g_geom_swaps_pub) { g_tile_ib_snaps.clear(); g_tile_ib_frame = g_geom_swaps_pub; }
    TileIbSnap& s = g_tile_ib_snaps[(uint64_t(addr) << 32) | len];
    char diff[400]; int k = 0; uint32_t nd = 0;
    if (!s.regs.empty()) {
        for (uint32_t r = 0; r < 0x6000; ++r)
            if (s.regs[r] != g_xe_regs[r]) {
                if (k < 340) k += snprintf(diff + k, sizeof diff - k, " %04X:%08X>%08X", r, s.regs[r], g_xe_regs[r]);
                ++nd;
            }
        if (s.vs != g_vs_addr || s.ps != g_ps_addr) k += snprintf(diff + k, sizeof diff - k, " VS/PS %08X/%08X>%08X/%08X", s.vs, s.ps, g_vs_addr, g_ps_addr);
    }
    diff[k] = 0;
    dbg_ram("[TILEIB] f=%llu ib=%08X/%u sel=%016llX mask=%016llX wo=%08X wsc=%08X..%08X draws@%zu %s%u regs differ:%s\n",
            (unsigned long long)g_geom_swaps_pub, addr, len, (unsigned long long)g_bin_select, (unsigned long long)g_bin_mask,
            g_xe_regs[0x2080], g_xe_regs[0x2081], g_xe_regs[0x2082], d0, s.regs.empty() ? "FIRST " : "", nd, diff);
    s.regs.assign(g_xe_regs, g_xe_regs + 0x6000);
    s.vs = g_vs_addr; s.ps = g_ps_addr;
    return d0;
}
static void tile_ib_log_end(size_t d0) {
    if (!tile_ib_log_frame()) return;
    size_t nd = 0, nr = 0;
    for (size_t i = d0; i < g_gpu_frame_build.draws.size(); ++i) (g_gpu_frame_build.draws[i].kind ? nr : nd)++;
    dbg_ram("[TILEIB]   -> %zu draws, %zu resolves\n", nd, nr);
}
static bool g_pm4_walking = false;
static uint32_t pm4_tile_backlog() {
    if (!g_gfx_interrupt_data) return 0;
    uint8_t* base = g_base; uint32_t b = 0;
    for (uint32_t c = 0; c < 6; ++c) { uint32_t slot = g_gfx_interrupt_data + 11316 + c * 80;
        if (PPC_LOAD_U32(slot)) b += PPC_LOAD_U32(slot + 56) - PPC_LOAD_U32(slot + 60); }
    return b;
}
static void pm4_process_ring_flat_impl(bool allow_drain);
static void pm4_process_ring_flat() { pm4_process_ring_flat_impl(true); }
// Called from guest GPU-progress waits (ring space): act as the CP and consume the ring now.
// Re-entrant calls (the walker itself is running) fall back to the old "caught up" claim.
static void pm4_walk_now(void* ctxp) {
    static int on = -1; if (on < 0) { const char* e = getenv("LSWTCS_REALGET"); on = (e && e[0] == '0') ? 0 : 1; }
    if (on) walk_wait_other();
    if (on && cp_active() && g_rb_base && g_rb_size) { cp_kick_and_wait(); return; }
    if (!on || g_pm4_walking || !g_rb_base || !g_rb_size || !ctxp) return;
    PPCContext* saved = g_interrupt_ctx;
    if (!g_interrupt_ctx) g_interrupt_ctx = static_cast<PPCContext*>(ctxp);
    pm4_process_ring_flat_impl(false);
    g_interrupt_ctx = saved;
}
static void pm4_process_ring_flat_impl(bool allow_drain) {
    if (!g_rb_base || !g_rb_size) return;
    walk_wait_other();
    const uint32_t rbd = g_rb_size >> 2;        // 8192 dwords
    // ── Exact consumption up to the real write pointer (LSWTCS_RINGWPTR=1) ─────────────
    // Xenia ExecutePrimaryBuffer(read_ptr, write_ptr): every ring packet is executed exactly
    // once, in order. The NOP-frontier heuristic below re-walks stale ring entries (replaying
    // old IBs and their INTERRUPTs, whose deferred-list pointers are long recycled). The
    // kick (sub_822AE048) stores wptr (dwords) to CP_RB_WPTR = MMIO 0x7FC80714.
    { static int wm = -1; if (wm < 0) { const char* e = getenv("LSWTCS_RINGWPTR"); wm = (e && e[0] == '0') ? 0 : 1; }   // default ON (=0: old NOP-frontier walker)
      if (wm) {
        uint8_t* base = g_base;
        uint64_t gp_walk0 = gp_now();   // GPUPROF: drain-round yields (other threads' time) are excluded
        gpu_shm_new_epoch(0);
        g_pm4_walking = true;
        uint32_t w = PPC_LOAD_U32(0x7FC80714u) % rbd;
        std::atomic_thread_fence(std::memory_order_acquire);   // CP thread: the ring contents behind a kick from core 0
        uint32_t pos = g_rb_rptr_dwords % rbd, steps = 0, ibs = 0, ints = 0;
        for (int pass = 0; pass < 64; ++pass) {
        // Tile-list drain rounds (TILEDRAIN=1): after catching up, let the D3D tile worker interpret
        // the queued lists (it kicks their segments into the ring), then walk what it kicked.
        if (pass && pos == w && allow_drain && g_tile_drain_pending) {
            g_rb_rptr_dwords = pos;
            g_tile_drain_pending = false;
            g_pm4_walking = false;
            int spins = 0;
            g_gpuprof[GP_WALK] += gp_now() - gp_walk0;
            while (pm4_tile_backlog() && spins < 20000) { walk_pause_for_guest(); ++spins; }
            gp_walk0 = gp_now();
            gpu_shm_new_epoch(2);
            g_pm4_walking = true;
            pos = g_rb_rptr_dwords % rbd;   // the worker may have walked the ring itself (ring-space waits)
            static uint64_t nd = 0; if (++nd <= 12 || (nd % 1000) == 0 || pm4_tile_backlog())
                { static int nl = 0; if (nl++ < 200) dbg_ram("[TILEDRAIN] round #%llu yields=%d left=%u\n", (unsigned long long)nd, spins, pm4_tile_backlog()); }
            uint32_t w2 = PPC_LOAD_U32(0x7FC80714u) % rbd;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (w2 == pos) continue;
            w = w2;
        }
        else if (pass) { uint32_t w2 = PPC_LOAD_U32(0x7FC80714u) % rbd; std::atomic_thread_fence(std::memory_order_acquire); if (w2 == w || pos != w) break; w = w2; }
        while (pos != w && steps < rbd) {
            uint32_t hdr = rb_read(pos), type = hdr >> 30, adv = 1;
            g_fw_pos = pos; g_fw_w = w; g_fw_steps = steps;
            if (type == 0) {
                uint32_t cnt = ((hdr >> 16) & 0x3FFF) + 1, reg = hdr & 0x7FFF; bool one = (hdr >> 15) & 1u;
                for (uint32_t i = 0; i < cnt; ++i) { uint32_t r = one ? reg : reg + i, v = rb_read(pos + 1 + i);
                    if (r < 0x6000) { g_xe_regs[r] = v; cb_mark_range(r, 1); jrn1(r); pm4_reg_side_effect(r, v); } }
                adv = 1 + cnt;
            } else if (type == 1) {
                uint32_t r1 = hdr & 0x7FF, r2 = (hdr >> 11) & 0x7FF, d1 = rb_read(pos + 1), d2 = rb_read(pos + 2);
                g_xe_regs[r1] = d1; jrn1(r1); pm4_reg_side_effect(r1, d1); g_xe_regs[r2] = d2; jrn1(r2); pm4_reg_side_effect(r2, d2);
                adv = 3;
            } else if (type == 3) {
                uint32_t body = ((hdr >> 16) & 0x3FFF) + 1, op = (hdr >> 8) & 0x7F;
                adv = 1 + body;
                if (pm4_bin_packet(hdr, op, body, [&](uint32_t i) { return rb_read(pos + i); })) {}
                else if (op == 0x64 && rb_read(pos + 1) == 0x53574150u) geom_swap_packet(rb_read(pos + 2));
                else if ((op == 0x3F || op == 0x37) && body >= 2) {
                    const uint32_t iba = rb_read(pos + 1), ibl = rb_read(pos + 2) & 0xFFFFF;
                    const size_t tl_d0 = tile_ib_log_begin(iba, ibl);
                    tile_skip_begin(iba, ibl);
                    const bool off = walk_off_ib_begin(ibl);
                    pm4_extract_ib(iba, ibl, 0);
                    walk_off_ib_end(off);
                    tile_skip_end(iba, ibl);
                    if (g_pm4_exec_ibs) pm4_process_ib(iba, ibl, 0);
                    tile_ib_log_end(tl_d0);
                    ibs++;
                } else if (op == 0x54 && body >= 1) { pm4_fire_interrupt(rb_read(pos + 1)); ints++; }
                else if ((op == 0x46 || op == 0x58) && body >= 3 && g_pm4_exec_ibs) {
                    uint32_t wa = rb_read(pos + 2), wv = rb_read(pos + 3);
                    if (pm4_write_addr_ok(wa)) pm4_store32(pm4_write_ga(wa), wv);
                }
            }
            pos = (pos + adv) % rbd; steps += adv;
        }
        }   // pass
        g_rb_rptr_dwords = pos;
        g_pm4_walking = false;
        g_gpuprof[GP_WALK] += gp_now() - gp_walk0;
        static uint64_t calls = 0, tot_ibs = 0; ++calls; tot_ibs += ibs;
        if (calls <= 5 || (calls % 600) == 0)
            dbg_ram("[RINGW] #%llu wptr=%u rptr=%u steps=%u ibs=%u ints=%u avgibs=%.2f\n",
                    (unsigned long long)calls, w, pos, steps, ibs, ints, (double)tot_ibs / calls);
        return;
      } }
    uint32_t pos     = g_rb_rptr_dwords % rbd;
    uint32_t scanned = 0, nop_run = 0, ibs = 0, fences = 0;

    while (scanned < rbd && ibs < 256) {
        uint32_t hdr = rb_read(pos);            // modulo read

        if (hdr == 0x80000000u || hdr == 0u) {  // NOP / unwritten → frontier
            if (++nop_run >= 16) break;
            pos = (pos + 1) % rbd; scanned++; continue;
        }
        nop_run = 0;
        uint32_t type = hdr >> 30;

        if (type == 2) { pos = (pos + 1) % rbd; scanned++; continue; }
        if (type == 0) {
            uint32_t cnt = ((hdr >> 16) & 0x3FFF) + 1;
            pos = (pos + 1 + cnt) % rbd; scanned += 1 + cnt; continue;
        }
        if (type == 3) {
            uint32_t body  = ((hdr >> 16) & 0x3FFF) + 1;
            uint32_t op    = (hdr >> 8) & 0x7F;
            uint32_t total = 1 + body;
            if (op == 0x64 && body >= 1 && rb_read((pos + 1) % rbd) == 0x53574150u) geom_swap_packet(rb_read((pos + 2) % rbd));
            if (op == 0x3F || op == 0x37) {             // INDIRECT_BUFFER → draw IB
                if (body >= 2) {
                    uint32_t ib_addr = rb_read((pos + 1) % rbd);
                    uint32_t ib_len  = rb_read((pos + 2) % rbd) & 0xFFFFF;
                    if (g_pm4_trace_on) pm4_trace(0, "RING -> IB addr=0x%08X len=%u dw", ib_addr, ib_len);
                    pm4_extract_ib(ib_addr, ib_len, 0);          // read-only capture
                    if (g_pm4_exec_ibs) pm4_process_ib(ib_addr, ib_len, 0);
                    ibs++;
                }
            } else if ((op == 0x46 || op == 0x58) && body >= 3 && g_pm4_exec_ibs) {
                uint32_t wa = rb_read((pos + 2) % rbd);
                uint32_t wv = rb_read((pos + 3) % rbd);
                if (pm4_write_addr_ok(wa)) { pm4_store32(pm4_write_ga(wa), wv); fences++; }
            } else if (op == 0x54 && body >= 1) {                  // INTERRUPT
                pm4_fire_interrupt(rb_read((pos + 1) % rbd));
            }
            pos = (pos + total) % rbd; scanned += total; continue;
        }
        pos = (pos + 1) % rbd; scanned++;
    }

    g_rb_rptr_dwords = pos;

    if (s_rbflat_logged < 8 && ibs) {
        dbg_ram("[RBFLAT] scanned=%u ibs=%u fences=%u draws_total=%u\n",
               scanned, ibs, fences, g_draw_total);
 s_rbflat_logged++;
    }
    static uint32_t s_flatcalls = 0;
    static uint32_t s_last_dump_draws = 0xFFFFFFFFu;
    s_flatcalls++;
    // Dump RB state on the first few calls AND whenever the cumulative draw count changes
    // (each new plateau), so we capture MODECONTROL/COLOR_INFO at draws=13/24/35/46 — not
    // only the startup draws=2 snapshot.
    if (g_draw_total > 0 && ibs > 0 && (s_flatcalls <= 4 || g_draw_total != s_last_dump_draws)) {
        s_last_dump_draws = g_draw_total;
        pm4_dump_state();
    }
}

// ── Video ─────────────────────────────────────────────────────────────────────
//
// VdSwap (Xenia reference: src/xenia/kernel/xboxkrnl/xboxkrnl_video.cc)
//
// Parameters (PPC ABI — r3..r10 for args 1..8; args 9+ on stack):
//   r3  = buffer_ptr   — 64-dword region inside primary ring buffer to fill
//   r4  = fetch_ptr    — ptr to xe_gpu_texture_fetch_t (6 dwords, big-endian)
//   r5  = unk2         — system writeback ptr
//   r6  = unk3         — value from VdGetSystemCommandBuffer slot 0
//   r7  = unk4         — value from VdGetSystemCommandBuffer slot 1
//   r8  = frontbuffer_ptr   — ptr to guest uint32 holding frontbuffer phys addr
//   r9  = texture_format_ptr— ptr to guest uint32 holding TextureFormat enum
//   r10 = color_space_ptr   — ptr to guest uint32 (should be 0 = RGB)
//   (args 9,10 = width/height ptrs on stack — read from fetch constant instead)
//
// Writes the following PM4 commands into buffer_ptr:
//   [0]   MakePacketType0(0x4800, 6) — set shader fetch const registers
//   [1-6] The 6 dwords of the texture fetch constant
//   [7]   MakePacketType3(PM4_XE_SWAP=0x64, 4)
//   [8]   kSwapSignature = make_fourcc("SWAP") = 0x53574150
//   [9]   frontbuffer physical address
//   [10]  width
//   [11]  height
//   [12-63] NOP type-2 packets (0x80000000)
//
// Then calls gpu_d3d12_present() to blit the frontbuffer to the D3D12 window.
//
static std::mutex g_vdswap_mutex;  // serialize concurrent VdSwap calls from worker threads

// LSWTCS_FTFLOOR (default on): game frame time = real time at 60 fps; see the block in VdSwap.
static bool lsw_ftfloor_on() {
    static const bool on = [] { const char* e = getenv("LSWTCS_FTFLOOR"); return !(e && e[0] == '0'); }();
    return on;
}
static bool g_ftfloor_k_done = false;
// The minimum frame time at the game's two clamps (main loop sub_82215AA0, boot intro sub_82264AA8; edits
// marked LSW_FTFLOOR in the generated code): 1 ms instead of the game's [0x830AA980] (1/60 or 1/30).
extern "C" double lsw_ft_min(double floor) { return lsw_ftfloor_on() ? 0.001 : floor; }

// DIAG: the game's frame time [0x830AA97C] of the last 120 swaps with the real time between them, printed by
// lsw_ft_ring_dump() (the Switch capture combo) as [FTRING]. For the mid-level "show the goal" camera that shows its
// target and then swings off somewhere (Switch 2026-10-09): do long frames (the game caps its delta at 0.1 s,
// 0x82000B78) come right before the swing?
float g_ft_last_game = 0, g_ft_last_real = 0;   // the latest values, copied into the published frame (frames.log)
static float g_ft_ring[120];
static float g_ft_ring_real[120];
static uint64_t g_ft_ring_n = 0;
static void lsw_ft_ring_push(float ft) {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    g_ft_ring_real[g_ft_ring_n % 120] = std::chrono::duration<float>(now - last).count();
    last = now;
    g_ft_ring[g_ft_ring_n % 120] = ft;
    g_ft_last_game = ft;
    g_ft_last_real = g_ft_ring_real[g_ft_ring_n % 120];
    ++g_ft_ring_n;
}
extern "C" void lsw_ft_ring_dump() {
    const uint64_t n = g_ft_ring_n, k = n < 120 ? n : 120;
    printf("[FTRING] last %llu swaps up to #%llu, game frame time ms / real ms (oldest first):", (unsigned long long)k, (unsigned long long)n);
    for (uint64_t i = n - k; i < n; ++i) printf("%s%.0f/%.0f", (i - (n - k)) % 12 ? " " : "\n[FTRING]  ", g_ft_ring[i % 120] * 1000.0f, g_ft_ring_real[i % 120] * 1000.0f);
    printf("\n");
    fflush(stdout);
}

// ── CP thread (see the declaration block after walk_wait_other) ─────────────────────────────────────────────────────
static uint64_t lsw_turnwait_now() { return gp_now(); }
uint64_t lsw_cpev_now() { return gp_now(); }
extern "C" void lsw_cpev_ext(char k, uint32_t a, uint32_t b) { cpev(k, a, b, 254); }   // host threads (platform_switch.cpp): tid 254
int lsw_cpev_tid() { return g_sched_id; }
static void lsw_turnwait_add(uint64_t ns) { g_gpuprof[GP_CPTURN] += ns; }
static bool cpthread_on() { static const bool on = [] { const char* e = getenv("LSWTCS_CPTHREAD"); return e && e[0] == '1'; }(); return on; }
extern "C" __attribute__((weak)) void lsw_cp_thread_setup() {}   // Switch: core 2, priority below the glthread worker
static std::mutex g_cp_mtx;
static std::condition_variable g_cp_cv_req, g_cp_cv_done;
static uint64_t g_cp_req = 0, g_cp_done = 0;   // guarded by g_cp_mtx: requests from guest threads, walks completed
static std::atomic<bool> g_cp_started{false};
static int g_cp_sched_id = -1;
static PPCContext g_cp_ctx;                     // the graphics interrupt callback runs on this (CP stack + PCR)
static uint64_t g_cp_walks = 0, g_cp_waits = 0, g_cp_wait_ns = 0;   // DIAG ([CP] every 600 waits)
static bool cp_active() { return g_cp_started.load(std::memory_order_acquire); }
// Inside the walk on the CP thread: let the guest (on core 0) make progress instead of handing the turn around.
static void walk_pause_for_guest() {
    if (t_cp_thread) std::this_thread::sleep_for(std::chrono::microseconds(50));
    else sched_yield_turn();
}
static void cp_thread_main(uint32_t sp, uint32_t pcr, uint32_t toc) {
    t_cp_thread = true;
    g_sched_id = g_cp_sched_id;
    sched_register(g_cp_sched_id);          // joins the rotation (takes the turn once) ...
    lsw_cp_thread_setup();
    sched_leave_turn(g_cp_sched_id);        // ... and leaves it: the walk runs without the turn
    t_walk_off = true;                      // WalkNeedsTurn (guest callbacks inside the walk) takes the turn and gives it back
    g_cp_ctx = PPCContext{};
    g_cp_ctx.r1.u32 = sp; g_cp_ctx.r13.u32 = pcr; g_cp_ctx.fpscr.csr = 0x1F80u;
#ifndef PPC_CONFIG_NON_ARGUMENT_AS_LOCAL
    g_cp_ctx.r2.u32 = toc;
#else
    (void)toc;
#endif
    g_interrupt_ctx = &g_cp_ctx;
    dbg_ram("[CP] thread running: scheduler id %d, stack 0x%08X, pcr 0x%08X\n", g_cp_sched_id, sp, pcr);
    uint32_t last_w = ~0u;
    for (;;) {
        uint64_t req;
        {   // a request, or once a millisecond to look at the write pointer (the kick is a plain store, no hook)
            std::unique_lock<std::mutex> lk(g_cp_mtx);
            if (!(cpsplit_on() && g_ev_head < g_ev.size())) {   // deferred records waiting: no idle wait
                const int64_t to_us = g_cp_waiters.load(std::memory_order_relaxed) ? 40 : 250;
                const uint64_t tw0 = gp_now();
                if (cp_idle_cv()) {
                    g_cp_cv_req.wait_for(lk, std::chrono::microseconds(to_us),
                                         [] { return g_cp_req != g_cp_done || g_cp_kick_flag; });   // a guest blocked on a fence: look for its kick sooner
                    const int64_t took_us = int64_t((gp_now() - tw0) / 1000);
                    if (took_us > to_us + 300 && !g_cp_kick_flag && g_cp_req == g_cp_done) { ++g_cp_late_wakes; cpev('L', uint32_t(took_us), uint32_t(to_us), g_cp_sched_id); }
                } else if (g_cp_req == g_cp_done && !g_cp_kick_flag) {
                    lk.unlock();
                    g_cpu_ns_cp = lsw_self_cpu_ns();
                    std::this_thread::sleep_for(std::chrono::microseconds(to_us));   // nanosleep -> svcSleepThread on libnx
                    const uint64_t tw1 = gp_now();
                    lk.lock();
                    const int64_t took_us = int64_t((tw1 - tw0) / 1000), lock_us = int64_t((gp_now() - tw1) / 1000);
                    if (took_us > to_us + 300) { ++g_cp_late_wakes; cpev('L', uint32_t(took_us), uint32_t(to_us), g_cp_sched_id); }
                    if (lock_us > 300) { ++g_cp_late_locks; cpev('M', uint32_t(lock_us), 0, g_cp_sched_id); }
                }
            }
            g_cp_kick_flag = false;
            req = g_cp_req;
        }
        g_cp_req_flag.store(false, std::memory_order_relaxed);
        if (g_rb_base && g_rb_size) {
            uint8_t* base = g_base;
            const uint32_t w = PPC_LOAD_U32(0x7FC80714u);
            if (w != last_w) cpev('K', w, g_rb_rptr_dwords, g_cp_sched_id);
            if (w != last_w || req != g_cp_done) {
                cpev('B', g_rb_rptr_dwords, w, g_cp_sched_id);
                g_cp_state.store(1, std::memory_order_relaxed);
                pm4_process_ring_flat_impl(false);   // no drain rounds: the next poll walks what the tile worker kicks
                g_cp_state.store(0, std::memory_order_relaxed);
                last_w = PPC_LOAD_U32(0x7FC80714u);
                cpev('E', g_rb_rptr_dwords, last_w, g_cp_sched_id);
                ++g_cp_walks;
                if (g_rb_rptr_writeback) {   // ring GET for the guest's ring-space check: a physical address (0x0100003C = mirror+60)
                    // Xenia: the value is the read pointer in dwords (block_log2 is only how often it is written);
                    // sub_822AD778 compares it with its dword window directly.
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                    PPC_STORE_U32(0x80000000u | (g_rb_rptr_writeback & 0x1FFFFFFFu), g_rb_rptr_dwords % (g_rb_size >> 2));
                }
            }
        }
        { std::lock_guard<std::mutex> lk(g_cp_mtx); g_cp_done = req; }
        g_cp_cv_done.notify_all();
        if (cpsplit_on() && g_ev_head < g_ev.size()) {   // pass 2: the deferred records, until the guest kicks again
            g_cp_state.store(1, std::memory_order_relaxed);
            lsw_heapchk("CP: before record");
            cp_pass2_run(0);
            lsw_heapchk("CP: after record");
            g_cp_state.store(0, std::memory_order_relaxed);
        }
    }
}
extern "C" int lsw_cp_state() { return g_cp_state.load(std::memory_order_relaxed); }   // [HANG] / stat: 0 idle 1 walking 2 present wait 3 turn wait
static void cp_kick() {
    { std::lock_guard<std::mutex> lk(g_cp_mtx); ++g_cp_req; g_cp_req_flag.store(true, std::memory_order_release); }
    g_cp_cv_req.notify_one();
}
// The guest's ring kick (sub_822AE048 / the tile worker's kick: the store to CP_RB_WPTR, hooked in the recompiled code)
// wakes the CP thread at once instead of its 250 us write-pointer poll (CPTRACE 2026-12-22: kicks went unseen for
// 0.5-3 ms while a guest thread sat in its fence wait). LSWTCS_CPKICKHOOK=0 leaves the poll alone.
extern "C" void ppc_cp_kick_hook() {
    static const bool on = [] { const char* e = getenv("LSWTCS_CPKICKHOOK"); return !(e && e[0] == '0'); }();
    if (!on || !cp_active() || t_cp_thread) return;
    ++g_cp_kick_hooks;
    cpev('k', PPC_LOAD_U32(0x7FC80714u), 0, lsw_cpev_tid());
    { std::lock_guard<std::mutex> lk(g_cp_mtx); g_cp_kick_flag = true; }   // under the mutex: a flag set between the predicate check and the block would be a lost wake-up
    g_cp_cv_req.notify_one();
}
// Guest thread: everything kicked before this call is walked before it returns; waits off the rotation.
static void cp_kick_and_wait() {
    if (t_cp_thread) return;   // a fence wait inside a guest callback of the walk: caught up by definition
    uint64_t my;
    { std::lock_guard<std::mutex> lk(g_cp_mtx); my = ++g_cp_req; g_cp_req_flag.store(true, std::memory_order_release); }
    g_cp_cv_req.notify_one();
    const uint64_t t0 = gp_now();
    {
        GilYield y;
        g_cp_waiters.fetch_add(1, std::memory_order_relaxed);
        std::unique_lock<std::mutex> lk(g_cp_mtx);
        g_cp_cv_done.wait(lk, [my] { return g_cp_done >= my; });
        g_cp_waiters.fetch_sub(1, std::memory_order_relaxed);
    }
    g_cp_wait_ns += gp_now() - t0;
    g_gpuprof[GP_CPWAIT] += gp_now() - t0; ++g_gpuprof[GP_N_CPWAIT];
    if ((++g_cp_waits % 600) == 0) {
        char mh[200]; int k = 0;
        for (int i = 0; i < 16 && k < 180; ++i) if (g_cp_mirror_hits[i]) k += snprintf(mh + k, sizeof mh - k, " +%d:%llu", i * 4, (unsigned long long)g_cp_mirror_hits[i]);
        dbg_ram("[CP] %llu waits, %.2f ms each on average, %llu walks | hooks calls/free/forced: fence %llu/%llu/%llu ring-wrap %llu/%llu/%llu phase %llu/%llu/%llu | mirror 0x%08X writes%s\n",
                (unsigned long long)g_cp_waits, g_cp_wait_ns / 1e6 / 600.0, (unsigned long long)g_cp_walks,
                (unsigned long long)g_cp_hook_calls[0], (unsigned long long)g_cp_hook_free[0], (unsigned long long)g_cp_hook_forced[0],
                (unsigned long long)g_cp_hook_calls[1], (unsigned long long)g_cp_hook_free[1], (unsigned long long)g_cp_hook_forced[1],
                (unsigned long long)g_cp_hook_calls[2], (unsigned long long)g_cp_hook_free[2], (unsigned long long)g_cp_hook_forced[2],
                g_cp_mirror, k ? mh : " none");
        dbg_ram("[CP] ring GET write-back 0x%08X = %u dwords (ring %u dwords), walk at %u, wptr %u | fence lag (put-fence) of waits: 0:%llu 1:%llu 2:%llu 3:%llu 4:%llu 5:%llu 6:%llu 7+:%llu\n", g_rb_rptr_writeback,
                g_rb_rptr_writeback ? PPC_LOAD_U32(0x80000000u | (g_rb_rptr_writeback & 0x1FFFFFFFu)) : 0u, g_rb_size >> 2,
                g_rb_rptr_dwords, PPC_LOAD_U32(0x7FC80714u), (unsigned long long)g_cp_fence_lag[0], (unsigned long long)g_cp_fence_lag[1],
                (unsigned long long)g_cp_fence_lag[2], (unsigned long long)g_cp_fence_lag[3], (unsigned long long)g_cp_fence_lag[4],
                (unsigned long long)g_cp_fence_lag[5], (unsigned long long)g_cp_fence_lag[6], (unsigned long long)g_cp_fence_lag[7]);
        g_cp_wait_ns = 0;
    }
}
// Guest thread waiting for a GPU word (fence, phase, ring GET): kick the CP thread and poll the condition off the
// rotation every 50 us; true as soon as it holds. False once a whole walk round that started after the kick has
// completed without it (the word is not in the stream: the caller falls back to the old model), or after 100 ms.
static bool cp_wait_until(bool (*pred)(void*), void* arg) {
    if (t_cp_thread) return pred(arg);
    uint64_t my;
    { std::lock_guard<std::mutex> lk(g_cp_mtx); my = ++g_cp_req; g_cp_req_flag.store(true, std::memory_order_release); }
    g_cp_cv_req.notify_one();
    const uint64_t t0 = gp_now();
    bool ok = false;
    {
        GilYield y;
        g_cp_waiters.fetch_add(1, std::memory_order_relaxed);
        struct Dec { ~Dec() { g_cp_waiters.fetch_sub(1, std::memory_order_relaxed); } } dec;
        for (;;) {
            if (pred(arg)) { ok = true; break; }
            uint64_t done; { std::lock_guard<std::mutex> lk(g_cp_mtx); done = g_cp_done; }
            if (done >= my) { ok = pred(arg); break; }
            // No short timeout: while the CP thread is blocked (the render thread in a 5 s resolve dump, a shader
            // build, a GPU stall) the guest must keep waiting, as it did with the synchronous walk. A 100 ms cap here
            // (until build41) let the game run on "caught up" lies for the whole stall and left it swapping empty
            // frames for good afterwards (console 2026-12-21: ring at wptr, no kicks, 60 VdSwaps/s, picture frozen).
            // 10 s is only a deadlock tell-tale: logged, then the old store as before.
            if (gp_now() - t0 > 10000000000ull) {
                static int nl = 0; if (nl++ < 20) dbg_ram("[CP] guest wait gave up after 10 s (CP state %d, walks %llu)\n", g_cp_state.load(), (unsigned long long)g_cp_walks);
                ok = pred(arg); break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }
    g_cp_wait_ns += gp_now() - t0;
    g_gpuprof[GP_CPWAIT] += gp_now() - t0; ++g_gpuprof[GP_N_CPWAIT];
    if ((++g_cp_waits % 600) == 0) {
        char mh[200]; int k = 0;
        for (int i = 0; i < 16 && k < 180; ++i) if (g_cp_mirror_hits[i]) k += snprintf(mh + k, sizeof mh - k, " +%d:%llu", i * 4, (unsigned long long)g_cp_mirror_hits[i]);
        dbg_ram("[CP] %llu waits, %.2f ms each on average, %llu walks | hooks calls/free/forced: fence %llu/%llu/%llu ring-wrap %llu/%llu/%llu phase %llu/%llu/%llu | mirror 0x%08X writes%s\n",
                (unsigned long long)g_cp_waits, g_cp_wait_ns / 1e6 / 600.0, (unsigned long long)g_cp_walks,
                (unsigned long long)g_cp_hook_calls[0], (unsigned long long)g_cp_hook_free[0], (unsigned long long)g_cp_hook_forced[0],
                (unsigned long long)g_cp_hook_calls[1], (unsigned long long)g_cp_hook_free[1], (unsigned long long)g_cp_hook_forced[1],
                (unsigned long long)g_cp_hook_calls[2], (unsigned long long)g_cp_hook_free[2], (unsigned long long)g_cp_hook_forced[2],
                g_cp_mirror, k ? mh : " none");
        dbg_ram("[CP] ring GET write-back 0x%08X = %u dwords (ring %u dwords), walk at %u, wptr %u | fence lag (put-fence) of waits: 0:%llu 1:%llu 2:%llu 3:%llu 4:%llu 5:%llu 6:%llu 7+:%llu\n", g_rb_rptr_writeback,
                g_rb_rptr_writeback ? PPC_LOAD_U32(0x80000000u | (g_rb_rptr_writeback & 0x1FFFFFFFu)) : 0u, g_rb_size >> 2,
                g_rb_rptr_dwords, PPC_LOAD_U32(0x7FC80714u), (unsigned long long)g_cp_fence_lag[0], (unsigned long long)g_cp_fence_lag[1],
                (unsigned long long)g_cp_fence_lag[2], (unsigned long long)g_cp_fence_lag[3], (unsigned long long)g_cp_fence_lag[4],
                (unsigned long long)g_cp_fence_lag[5], (unsigned long long)g_cp_fence_lag[6], (unsigned long long)g_cp_fence_lag[7]);
        { char cb[400]; int k = 0;
          for (int i = 0; i < g_fence_caller_n && k < 360; ++i)
              k += snprintf(cb + k, sizeof cb - k, " lr %08X: %llu waits, %llu unsatisfied, %llu skipped;", g_fence_callers[i].lr,
                            (unsigned long long)g_fence_callers[i].waits, (unsigned long long)g_fence_callers[i].forced, (unsigned long long)g_fence_callers[i].skipped);
          dbg_ram("[CP] fence hook callers:%s\n", k ? cb : " none"); }
        g_cp_wait_ns = 0;
    }
    return ok;
}
// First VdSwap (a guest thread holding the turn): guest stack + PCR for the callbacks, a scheduler slot, the thread.
static void cp_start(uint32_t toc) {
    static bool tried = false;
    if (tried || !cpthread_on() || !gil_on()) return;
    tried = true;
    if (!lsw_present_post_async()) { printf("[CP] no asynchronous present on this platform: the walk stays on the guest threads\n"); fflush(stdout); return; }
    uint8_t* base = g_base;
    const uint32_t gs = 0x10000, stack = g_phys_alloc(gs);
    const uint32_t sp = stack ? ((stack + gs - 0x100u) & ~0xFu) : 0u;
    const uint32_t pcr = g_phys_alloc(0x1000);
    if (!sp || !pcr) { printf("[CP] no guest memory for the CP thread: the walk stays on the guest threads\n"); fflush(stdout); return; }
    memset(lsw_host(pcr), 0, 0x1000);
    PPC_STORE_U8(pcr + 268, 0);
    PPC_STORE_U32(pcr + 256, pcr + 0x200);
    PPC_STORE_U32(pcr + 0x200 + 88, (uint32_t)(lswtcs_now_ms() * 10000ULL));
    lswtcs_register_kprcb(pcr + 0x200);
    g_cp_sched_id = g_sched_next_id++;
    g_sampleprof_extra = g_cp_sched_id;
    std::thread(cp_thread_main, sp, pcr, toc).detach();
    sched_add_slot(g_cp_sched_id);
    g_cp_started.store(true, std::memory_order_release);
    printf("[CP] command-processor thread started (LSWTCS_CPTHREAD=1): scheduler id %d; ring walk and draw record off the guest threads\n", g_cp_sched_id);
    fflush(stdout);
}

PPC_FUNC(__imp__VdSwap) {
    PPC_FUNC_PROLOGUE();
    // DIAG (LSWTCS_SWAPCHAIN=1): the guest call chain of the presenting thread, logged as [SWAPCHAIN] whenever it
    // differs from the previous swap's (which game state is presenting, e.g. during a load's idle wait). Walks the
    // back chain: frame SP s -> caller SP [s], return address saved at [caller SP - 8] (stw r12,-8(r1) prologues).
    {
        static const bool on = [] { const char* e = getenv("LSWTCS_SWAPCHAIN"); return e && e[0] == '1'; }();
        if (on) {
            static uint32_t prev[16]; static int lines = 0; static uint64_t swaps = 0;
            uint32_t ch[16] = {uint32_t(ctx.lr)}; int n = 1;
            for (uint32_t s = ctx.r1.u32; n < 16; ++n) {
                const uint32_t c = (s >= 0x70000000u && s < 0xC0000000u) ? PPC_LOAD_U32(s) : 0;
                if (c <= s || c >= 0xC0000000u) break;
                ch[n] = PPC_LOAD_U32(c - 8); s = c;
            }
            ++swaps;
            if (swaps % 30 == 0 && lines < 3000) {   // loading-screen loop sub_8220D680: exit gate, timer, elapsed
                ++lines;
                auto f = [&](uint32_t a) { uint32_t v = PPC_LOAD_U32(a); float x; memcpy(&x, &v, 4); return x; };
                dbg_ram("[SWAPCHAIN] t=%llums swap %llu: gate[82E7E980]=%u timer[82FCC2F0]=%.3f start[82FCC1A0]=%.3f "
                        "elapsed[82FCC1FC]=%.3f\n", (unsigned long long)GetTickCount64(), (unsigned long long)swaps,
                        PPC_LOAD_U32(0x82E7E980u), f(0x82FCC2F0u), f(0x82FCC1A0u), f(0x82FCC1FCu));
            }
            if (memcmp(ch, prev, sizeof ch) != 0 && lines < 3000) {
                ++lines; memcpy(prev, ch, sizeof ch);
                char b[256]; int k = snprintf(b, sizeof b, "[SWAPCHAIN] t=%llums swap %llu:", (unsigned long long)GetTickCount64(), (unsigned long long)swaps);
                for (int i = 0; i < n && k < 230; ++i) k += snprintf(b + k, sizeof b - k, " %08X", ch[i]);
                dbg_ram("%s\n", b);
            }
        }
    }
    GilMutexGuard vdswap_lock(g_vdswap_mutex);   // GIL-cooperative (raw lock_guard deadlocks — see GilMutexGuard)

    uint32_t buffer_ptr = ctx.r3.u32;  // ring buffer write location
    uint32_t fetch_ptr  = ctx.r4.u32;  // xe_gpu_texture_fetch_t (6 dwords)
    // ctx.r8 = frontbuffer_ptr  (ptr to uint32 = frontbuffer virt/phys addr)
    // ctx.r9 = texture_format_ptr
    // ctx.r10 = color_space_ptr

    if (!buffer_ptr || !fetch_ptr) {
        dbg_ram("[VdSwap] null pointer (buffer=0x%08X fetch=0x%08X), skipping\n",
               buffer_ptr, fetch_ptr);

        return;
    }

    // Read the 6-dword texture fetch constant from guest memory (big-endian →
    // host LE via PPC_LOAD_U32).
    uint32_t d0 = PPC_LOAD_U32(fetch_ptr +  0);
    uint32_t d1 = PPC_LOAD_U32(fetch_ptr +  4);
    uint32_t d2 = PPC_LOAD_U32(fetch_ptr +  8);
    uint32_t d3 = PPC_LOAD_U32(fetch_ptr + 12);
    uint32_t d4 = PPC_LOAD_U32(fetch_ptr + 16);
    uint32_t d5 = PPC_LOAD_U32(fetch_ptr + 20);

    // xe_gpu_texture_fetch_t field extraction (host LE after PPC_LOAD_U32):
    //   dword_0 bits [30:22] = pitch (row_pitch_pixels >> 5)
    //   dword_0 bit  [31]    = tiled
    //   dword_1 bits [5:0]   = format (TextureFormat enum)
    //   dword_1 bits [31:12] = base_address (physical >> 12)
    //   dword_2 bits [12:0]  = size_2d.width  (stored as width-1)
    //   dword_2 bits [25:13] = size_2d.height (stored as height-1)
    uint32_t pitch_field     = (d0 >> 22) & 0x1FF;
    uint32_t tiled           = (d0 >> 31) & 1;
    uint32_t fmt             = d1 & 0x3F;
    uint32_t base_addr_field = (d1 >> 12) & 0xFFFFF;
    uint32_t frontbuffer_phys= base_addr_field << 12;
    uint32_t width           = (d2 & 0x1FFF) + 1;
    uint32_t height          = ((d2 >> 13) & 0x1FFF) + 1;
    // Row pitch: pitch field is row_pitch_pixels / 32, each pixel = 4 bytes
    uint32_t row_pitch       = (pitch_field > 0) ? (pitch_field * 32 * 4) : (width * 4);

    // r8 = frontbuffer_ptr (pointer to physical address).
    // If the texture fetch constant gave phys=0, fall back to dereferencing r8.
    if (frontbuffer_phys == 0 && ctx.r8.u32 >= 0x80000000u && ctx.r8.u32 < 0x94000000u) {
        uint32_t r8val = PPC_LOAD_U32(ctx.r8.u32);
        if (r8val >= 0x80000000u && r8val < 0x94000000u)
            frontbuffer_phys = r8val;
    }

    // GLOBWATCH: bracket the wild write that corrupts the device/fs globals
    // (dev table 0x83290B90 -> 0x830CB7E4 -> device; fs glob 0x82F211BC/0x82F211A0).
    // Values were good through frame ~240 then read 0x41B/garbage (runSYNC4).
    {
        static const uint32_t watch_addrs[4] = {0x83290B90u, 0x830CB7E4u, 0x82F211BCu, 0x82F211A0u};
        static uint32_t watch_prev[4];
        static bool watch_init = false, watch_dumped = false;
        for (int wi = 0; wi < 4; ++wi) {
            uint32_t v = PPC_LOAD_U32(watch_addrs[wi]);
            if (!watch_init) { watch_prev[wi] = v; continue; }
            if (v != watch_prev[wi]) {
                dbg_ram("[GLOBWATCH] present-tick: [0x%08X] 0x%08X -> 0x%08X\n", watch_addrs[wi], watch_prev[wi], v);
                if (!watch_dumped) {
                    watch_dumped = true;
                    for (uint32_t a = 0x830CB780u; a < 0x830CB880u; a += 16)
                        dbg_ram("[GLOBWATCH]   %08X: %08X %08X %08X %08X\n", a,
                               PPC_LOAD_U32(a), PPC_LOAD_U32(a+4), PPC_LOAD_U32(a+8), PPC_LOAD_U32(a+12));
                }
                watch_prev[wi] = v;
            }
        }
        watch_init = true;
    }
    static int count = 0;
    static bool first_nonzero_fb = false;
    bool is_first_nonzero = (frontbuffer_phys != 0 && !first_nonzero_fb);
    if (is_first_nonzero) first_nonzero_fb = true;
    if (count < 3 || count % 60 == 0 || is_first_nonzero) {
        uint32_t r8val = (ctx.r8.u32 >= 0x80000000u && ctx.r8.u32 < 0x94000000u)
                          ? PPC_LOAD_U32(ctx.r8.u32) : 0;
        dbg_ram("[FPS] present #%d at t=%llums\n", count, _kstub_start_ms());
        dbg_ram("[RGATE] enable[0x82E7EF5C]=0x%08X pause[0x82FCD16C]=0x%08X  (render needs enable!=0 && pause==0)\n",
               PPC_LOAD_U32(0x82E7EF5Cu), PPC_LOAD_U32(0x82FCD16Cu));
        { uint32_t glob   = PPC_LOAD_U32(0x82F211BCu);   // device ptr, expect 0x82F21190
          uint32_t m16    = (glob>=0x82000000u&&glob<0x94000000u) ? PPC_LOAD_U32(glob+16) : 0xDEAD;
          uint32_t direct = PPC_LOAD_U32(0x82F211A0u);   // static vtable[+16], expect 0x8213DBD0
          dbg_ram("[FSDEV] glob[0x82F211BC]=0x%08X *(glob+16)=0x%08X  *(0x82F211A0)=0x%08X (expect 0x8213DBD0)\n",
                 glob, m16, direct); }
        dbg_ram("[DRAWSTAT] #%d draws=%u resolves=%u imload27=%u imload28=%u geomCaptured=%u modes[0..7]=%u/%u/%u/%u/%u/%u/%u/%u\n",
               count, g_draw_total, g_resolve_total, g_imload27, g_imload28, g_draws_captured,
               g_draw_mode_hist[0],g_draw_mode_hist[1],g_draw_mode_hist[2],g_draw_mode_hist[3],
               g_draw_mode_hist[4],g_draw_mode_hist[5],g_draw_mode_hist[6],g_draw_mode_hist[7]);
        dbg_ram("[VdSwap] #%d fb=0x%08X %ux%u fmt=%u tiled=%u pitch=%u r8=0x%08X r8val=0x%08X fetch_ptr=0x%08X\n",
               count, frontbuffer_phys, width, height, fmt, tiled, pitch_field,
               ctx.r8.u32, r8val, ctx.r4.u32);
        if (frontbuffer_phys != 0 && frontbuffer_phys < 0x94000000u) {
            const uint8_t* fb = g_base + frontbuffer_phys;
            dbg_ram("[VdSwap]   px[0]=%02X%02X%02X%02X px[1]=%02X%02X%02X%02X px[640*360+0]=%02X%02X%02X%02X\n",
                   fb[0],fb[1],fb[2],fb[3], fb[4],fb[5],fb[6],fb[7],
                   fb[(640+360*1280)*4+0], fb[(640+360*1280)*4+1],
                   fb[(640+360*1280)*4+2], fb[(640+360*1280)*4+3]);
        }

    }
    ++count;

    // ── FLOWWATCH: per-present on-change log of known flow-state globals ──
    // 0x8327EA60 = app state (sub_824FC428/438), 0x82FD3968 = main-loop flag3,
    // 0x830C1EF0 = sub_8244E188 getter value, 0x82EF4DA4 = sub_8244E010 saved state.
    {
        static const uint32_t fw[4] = {0x8327EA60u, 0x82FD3968u, 0x830C1EF0u, 0x82EF4DA4u};
        static uint32_t fwprev[4];
        static bool fwinit = false;
        for (int i = 0; i < 4; ++i) {
            uint32_t v = PPC_LOAD_U32(fw[i]);
            if (fwinit && v != fwprev[i])
                dbg_ram("[FLOWWATCH] #%d [0x%08X] 0x%08X -> 0x%08X\n", count, fw[i], fwprev[i], v);
            fwprev[i] = v;
        }
        fwinit = true;
    }

    // ── FLOWSNAP: snapshot-diff to find the frontend-flow gate ────────────
    // Draws freeze deterministically between present ~#3420 and #4320 (boot fade
    // completes; the game then submits zero draws and never requests the menu
    // scene from the mounted archives). Snapshot the globals region at frames
    // A (before freeze), B (after), C (much later) and report u32 words that
    // CHANGED A->B but are FROZEN B->C — candidate flow-state latches the
    // kickoff polls. Contiguous candidate words collapse to one line (runs =
    // buffers/strings; a flow flag is an isolated word). LSWTCS_FLOWSNAP=A,B,C
    // (default 1800,6000,9600; 0 disables).
    {
        static int snapA = -2, snapB = 6000, snapC = 9600;
        if (snapA == -2) {
            snapA = 1800;
            if (const char* e = getenv("LSWTCS_FLOWSNAP")) {
                if (e[0] == '0' && !e[1]) snapA = -1;
                else sscanf(e, "%d,%d,%d", &snapA, &snapB, &snapC);
            }
        }
        constexpr uint32_t FS_LO = 0x82C00000u, FS_HI = 0x83400000u, FS_SZ = FS_HI - FS_LO;
        static uint8_t *bufA = nullptr, *bufB = nullptr;
        if (snapA > 0 && count == snapA && !bufA) {
            bufA = (uint8_t*)malloc(FS_SZ);
            if (bufA) memcpy(bufA, g_base + FS_LO, FS_SZ);
            dbg_ram("[FLOWSNAP] snapshot A at present #%d\n", count);
        }
        if (snapA > 0 && count == snapB && !bufB) {
            bufB = (uint8_t*)malloc(FS_SZ);
            if (bufB) memcpy(bufB, g_base + FS_LO, FS_SZ);
            dbg_ram("[FLOWSNAP] snapshot B at present #%d\n", count);
        }
        if (snapA > 0 && count == snapC && bufA && bufB) {
            int totalAB = 0, cand = 0, shown = 0, runlen = 0;
            uint32_t runstart = 0, runA = 0, runB = 0;
            for (uint32_t off = 0; off + 4 <= FS_SZ; off += 4) {
                uint32_t a = *(uint32_t*)(bufA + off);
                uint32_t b = *(uint32_t*)(bufB + off);
                bool isCand = false;
                if (a != b) {
                    ++totalAB;
                    uint32_t c = *(uint32_t*)(g_base + FS_LO + off);
                    if (b == c) { isCand = true; ++cand; }   // latched: changed then froze
                }
                if (isCand && runlen > 0 && FS_LO + off == runstart + 4u * runlen) {
                    ++runlen;                                 // extend contiguous run
                } else {
                    if (runlen > 0 && shown < 400) {
                        ++shown;
                        dbg_ram("[FLOWSNAP] cand [0x%08X] A=0x%08X -> B=C=0x%08X (run %d words)\n",
                                runstart, __builtin_bswap32(runA), __builtin_bswap32(runB), runlen);
                    }
                    runlen = 0;
                    if (isCand) { runstart = FS_LO + off; runA = a; runB = b; runlen = 1; }
                }
            }
            if (runlen > 0 && shown < 400) {
                ++shown;
                dbg_ram("[FLOWSNAP] cand [0x%08X] A=0x%08X -> B=C=0x%08X (run %d words)\n",
                        runstart, __builtin_bswap32(runA), __builtin_bswap32(runB), runlen);
            }
            dbg_ram("[FLOWSNAP] done: %d words changed A->B, %d latched, %d runs shown\n",
                    totalAB, cand, shown);
            free(bufA); free(bufB); bufA = bufB = nullptr;
        }
    }

    // ── Write PM4 commands into buffer_ptr ────────────────────────────────
    // MakePacketType0(reg=0x4800, count=6):
    //   (0<<30) | ((6-1)<<16) | 0x4800 = 0x00054800
    PPC_STORE_U32(buffer_ptr +  0*4, 0x00054800u);
    PPC_STORE_U32(buffer_ptr +  1*4, d0);
    PPC_STORE_U32(buffer_ptr +  2*4, d1);
    PPC_STORE_U32(buffer_ptr +  3*4, d2);
    PPC_STORE_U32(buffer_ptr +  4*4, d3);
    PPC_STORE_U32(buffer_ptr +  5*4, d4);
    PPC_STORE_U32(buffer_ptr +  6*4, d5);
    // MakePacketType3(PM4_XE_SWAP=0x64, count=4):
    //   (3<<30) | ((4-1)<<16) | (0x64<<8) = 0xC0036400
    PPC_STORE_U32(buffer_ptr +  7*4, 0xC0036400u);
    // kSwapSignature = make_fourcc("SWAP") = 'S'<<24|'W'<<16|'A'<<8|'P' = 0x53574150
    PPC_STORE_U32(buffer_ptr +  8*4, 0x53574150u);
    PPC_STORE_U32(buffer_ptr +  9*4, frontbuffer_phys);
    PPC_STORE_U32(buffer_ptr + 10*4, width);
    PPC_STORE_U32(buffer_ptr + 11*4, height);
    // Fill [12..63] with NOP type-2 packets (0x80000000)
    for (int i = 12; i < 64; i++)
        PPC_STORE_U32(buffer_ptr + i*4, 0x80000000u);

    // ── RECON: one-shot scan of the ring buffer + system command buffer ─────
    // buffer_ptr (system command buffer, ~0xA02xxxxx) is NOT the ring buffer
    // (g_rb_base ~0x9F2xxxxx). Find where the game's real draw IB references live.
    {
        static int s_scan = 0;
        // Pre-scan (only while still dumping): is there Type-3 content in the ring?
        bool has_t3 = false;
        if (s_scan < 4 && g_rb_base && g_rb_size) {
            uint32_t rbd0 = g_rb_size >> 2;
            for (uint32_t i = 0; i < rbd0; i++) { uint32_t h = rb_read(i); if ((h >> 30) == 3 && ((h>>8)&0xFF) != 0) { has_t3 = true; break; } }
        }
        if (s_scan < 4 && g_rb_base && g_rb_size && has_t3) {
            s_scan++;
            dbg_ram("[RBSCAN] buffer_ptr=0x%08X g_rb_base=0x%08X g_rb_size=0x%X rptr_dwords=%u\n",
                   buffer_ptr, g_rb_base, g_rb_size, g_rb_rptr_dwords);
            // Read the writeback RPTR the game thinks the GPU is at.
            if (g_rb_rptr_writeback) {
                uint32_t wbphys = g_rb_rptr_writeback;
                uint32_t wbg = (wbphys < 0x80000000u) ? (wbphys + 0x80000000u) : wbphys;
                if (wbg < 0x94000000u)
                    dbg_ram("[RBSCAN] rptr_writeback[0x%08X]=0x%08X (block_log2=%u)\n",
                           wbphys, PPC_LOAD_U32(wbg), g_rb_rptr_block_log2);
            }
            // Scan whole ring for Type-3 packets (esp. IB refs 0x3f/0x37 and draws).
            uint32_t rbd = g_rb_size >> 2;
            int shown = 0;
            for (uint32_t i = 0; i < rbd && shown < 40; i++) {
                uint32_t h = rb_read(i);
                if ((h >> 30) == 3) {
                    uint32_t op = (h >> 8) & 0xFF;
                    uint32_t bd = ((h >> 16) & 0x3FFF) + 1;
                    dbg_ram("[RBSCAN]  ring[%u] T3 op=0x%02X %s body=%u\n",
                           i, op, pm4_op_name(op), bd);
                    shown++;
                    // Follow INDIRECT_BUFFER references and dump the draw IB inside.
                    if ((op == 0x3F || op == 0x37) && bd >= 2) {
                        uint32_t ib_addr = rb_read(i + 1);
                        uint32_t ib_len  = rb_read(i + 2) & 0xFFFFF;
                        dbg_ram("[RBSCAN]   -> IB addr=0x%08X len=%u; decoded:\n", ib_addr, ib_len);
                        g_pm4_dump_budget = 120;
                        g_pm4_draw_count  = 0;
                        pm4_dump_ib(ib_addr, ib_len, 1);
                        dbg_ram("[RBSCAN]   -> IB draws=%u\n", g_pm4_draw_count);
                    }
                }
            }
            dbg_ram("[RBSCAN]  (%d type-3 packets found in ring)\n", shown);
            // Dump first 16 dwords of the system command buffer (where VdSwap wrote).
            for (int i = 0; i < 8; i++)
                dbg_ram("[RBSCAN]  sysbuf[%d]=0x%08X\n", i, PPC_LOAD_U32(buffer_ptr + i*4));

        }
    }

    // ── Process PM4 ring buffer (FLAT, deterministic) ──────────────────────
    // buffer_ptr is the game's ring write head. Walk the ring linearly from our
    // tracked read pointer up to it, following INDIRECT_BUFFER packets into draw
    // IBs and servicing GPU fences so the game's GPU-waits complete. This replaces
    // the old buffer_ptr-mod-ring_size scheme that processed a random slice/frame.
    auto _prof_t0 = std::chrono::high_resolution_clock::now();
    pm4_trace_frame();             // PM4 trace: per-frame marker + one-shot dump trigger
    const bool swap_synced = g_geom_swapsync == 1 && g_geom_swaps > 0;
    if (!swap_synced) geom_reset_build();   // GEOM: per-VdSwap window (fallback mode only)
    if (g_rb_base && g_rb_size) {
#ifndef PPC_CONFIG_NON_ARGUMENT_AS_LOCAL
        cp_start(ctx.r2.u32);
#else
        cp_start(0u);
#endif
        if (cp_active()) {
            t_vdswap_ns = lsw_cpev_now();
            cpev('V', count, PPC_LOAD_U32(0x7FC80714u), g_sched_id);
            cp_kick();   // LSWTCS_CPTHREAD=1: the CP thread walks and presents at the SWAP packet; no wait here
            if (!g_cpev_on.load() && LSW_TRIGGER_DUE() && LSW_TRIGGER_FILE("cptrace")) {
                DeleteFileA("cptrace"); g_cpev_n.store(0); g_cpev_t0 = gp_now(); g_cpev_on.store(true);
                printf("[CPTRACE] recording\n"); fflush(stdout);
            } else if (g_cpev_on.load() && gp_now() - g_cpev_t0 > 60000000ull) {
                g_cpev_on.store(false);
                const uint32_t n = std::min<uint32_t>(g_cpev_n.load(), 4096u);
                for (uint32_t i = 0; i < n; ++i)
                    dbg_ram("[CPTRACE] %8.3f ms  %c  tid %u  %u %u\n", (g_cpev[i].t - g_cpev_t0) / 1e6, g_cpev[i].k, g_cpev[i].tid, g_cpev[i].a, g_cpev[i].b);
                dbg_ram("[CPTRACE] %u events\n", n);
            }
        }
        else {
            g_interrupt_ctx = &ctx;
            pm4_process_ring_flat();   // self-paces off the ring NOP frontier; fills g_geom_verts
            g_interrupt_ctx = nullptr;
        }
    }
    // GEOM: snapshot for the present replay. The per-VdSwap ring walk only sometimes
    // overlaps a frame's draw IBs (draw submission isn't synced to VdSwap), so most frames
    // capture 0 quads → the UI flickers to empty. Persist the LAST non-empty capture so the
    // (mostly-static) menu geometry stays on screen. LSWTCS_GEOMNOPERSIST=1 reverts to strict
    // per-frame.
    { static int s_persist = -1; if (s_persist < 0) s_persist = getenv("LSWTCS_GEOMNOPERSIST") ? 0 : 1;
      if (!swap_synced && (!s_persist || g_geom_vert_count > 0)) geom_publish(); }
    { static int _gf=0; if (g_geom_on==1 && (_gf++ % 60)==0)
        dbg_ram("[GEOMFRAME] verts=%u quads=%u (flat=%u textured=%u skipped=%u)\n",
                g_geom_vert_ready, g_geom_vert_ready/6, g_geom_flat, g_geom_tex, g_geom_skip);
      g_geom_flat=g_geom_tex=g_geom_skip=0; }
    // Asset-load probe: bytes read from disk per ~2s window. Non-zero in steady state ⇒
    // still streaming assets; ~0 ⇒ load done/idle (gate is elsewhere, not disk).
    { static int _rf=0; static uint64_t _last=0;
      if ((_rf++ % 120)==0) { uint64_t now=g_file_bytes_read.load();
          dbg_ram("[IOPROBE] read +%llu KB this window (total %llu KB)\n",
                  (unsigned long long)((now-_last)/1024), (unsigned long long)(now/1024));
          _last=now; } }
    // DIAG (LSWTCS_SPIKEMS=N, default 0 = off): a guest frame (swap to swap) of N ms or more logs
    // [GSPIKE]: time each scheduler id ran in it (needs LSWTCS_SCHEDPROF=1), the wait for the render
    // thread, draw preparation (shader translation included), PM4 walk, and file bytes read. For lag
    // spikes on game actions (lightsaber, breaking objects; 2026-10-08) the render side cannot see.
    { static int spike_ms = -1;
      if (spike_ms < 0) { const char* e = getenv("LSWTCS_SPIKEMS"); spike_ms = e ? atoi(e) : 0; }
      if (spike_ms > 0) {
          static uint64_t t_last = 0, gp_prev[GP_COUNT], sp_prev[LSW_SCHED_MAX + 1], io_prev = 0, ions_prev = 0, ion_prev = 0;
          static LARGE_INTEGER qf{}; if (!qf.QuadPart) QueryPerformanceFrequency(&qf);
          const uint64_t t = gp_now(), io = g_file_bytes_read.load(), io_ns = g_file_read_ns.load(), io_n = g_file_reads.load();
          if (t_last && t - t_last >= uint64_t(spike_ms) * 1000000ull) {
              auto ms = [](uint64_t ns) { return ns / 1e6; };
              char b[1400];
              int k = snprintf(b, sizeof b, "[GSPIKE] swap #%d t=%llums frame=%.1fms | rtwait=%.1f prepare=%.1f walk=%.1f io=%lluKB io_ms=%.1f reads=%llu | ran:",
                               count, (unsigned long long)_kstub_start_ms(), ms(t - t_last), ms(g_gpuprof[GP_RTWAIT] - gp_prev[GP_RTWAIT]),
                               ms(g_gpuprof[GP_PREPARE] - gp_prev[GP_PREPARE]), ms(g_gpuprof[GP_WALK] - gp_prev[GP_WALK]),
                               (unsigned long long)((io - io_prev) / 1024), ms(io_ns - ions_prev),
                               (unsigned long long)(io_n - ion_prev));
              for (int i = 0; i <= LSW_SCHED_MAX && k < 1300; ++i) {
                  const double d = 1e3 * double(g_sp_run[i] - sp_prev[i]) / double(qf.QuadPart);
                  if (d < 1.0) continue;
                  if (i == LSW_SCHED_MAX) k += snprintf(b + k, sizeof b - k, " idle=%.1f", d);
                  else k += snprintf(b + k, sizeof b - k, " %d(%08X)=%.1f", i, g_sp_entry[i], d);
              }
              dbg_ram("%s\n", b);
          }
          t_last = t; io_prev = io; ions_prev = io_ns; ion_prev = io_n;
          memcpy(gp_prev, g_gpuprof, sizeof gp_prev);
          memcpy(sp_prev, g_sp_run, sizeof sp_prev);
      } }
    auto _prof_t1 = std::chrono::high_resolution_clock::now();

    // ── Emulate the EDRAM→framebuffer resolve (clear-color stage) ──────────────
    // The game renders into EDRAM then resolves to the framebuffer. We don't
    // translate the draw geometry yet, but we DO honor the color-buffer clear:
    // once the game is doing clear/resolve passes, fill the presented framebuffer
    // with RB_COLOR_CLEAR so the window shows the game's actual cleared screen.
    // (Writing the framebuffer is safe — the game never branches on its contents.)
    // Guest k_8_8_8_8 is [B,G,R,A]; RB_COLOR_CLEAR is packed 0xAARRGGBB.
    // With GPU draw (default) the window shows the replayed frame and nothing reads these guest bytes:
    // skipped (it wrote 3.7 MB of guest memory per frame). LSWTCS_FBFILL=1 restores it.
    uint32_t cc = g_xe_regs[XE_RB_COLOR_CLEAR];                        // 0xAARRGGBB
    uint64_t gp_fill0 = gp_now();
    const bool fbfill = !gpudraw_on() || LSW_ENV_SET("LSWTCS_FBFILL");
    if (fbfill && cc != 0 && frontbuffer_phys >= 0x02000000u) {
        uint32_t destg = frontbuffer_phys + ((frontbuffer_phys < 0x80000000u) ? 0x80000000u : 0u);
        uint8_t  cb = cc & 0xFF, cg = (cc >> 8) & 0xFF, cr = (cc >> 16) & 0xFF, ca = (cc >> 24) & 0xFF;
        uint32_t bgra = ((uint32_t)ca << 24) | ((uint32_t)cr << 16) | ((uint32_t)cg << 8) | cb;
        if (destg >= 0x82000000u && destg + (uint64_t)width * height * 4 <= 0x94000000u) {
            uint32_t* p = (uint32_t*)(g_base + destg);
            uint32_t  n = width * height;
            for (uint32_t i = 0; i < n; i++) p[i] = bgra;
            static int _rl = 0;
            if (_rl < 3) { dbg_ram("[RESOLVE] fill fb=0x%08X %ux%u clear=0x%08X bgra=0x%08X resolves=%u\n",
                                  destg, width, height, cc, bgra, g_resolve_total); _rl++; }
        }
    }

    g_gpuprof[GP_FBFILL] += gp_now() - gp_fill0;

    // Simulate GPU read-pointer writeback (Xenia: RPTR = read_ptr_dwords >> block_log2).
    // Write the end of our written region so the game sees the ring buffer as consumed.
    if (g_rb_rptr_writeback && g_rb_base && !cp_active()) {   // CP thread: written after each of its walks instead
        uint32_t end_dword = (buffer_ptr + 64*4 - g_rb_base) / 4;
        uint32_t rptr_val  = end_dword >> g_rb_rptr_block_log2;
        PPC_STORE_U32(g_rb_rptr_writeback, rptr_val);
    }

    // ── Present the framebuffer to the D3D12 window ───────────────────────
    // row_pitch must be 256-byte aligned for the D3D12 upload buffer.
    uint32_t aligned_pitch = (row_pitch + 255u) & ~255u;
    if (count == 47 || count == 48) { dbg_ram("[VdSwap#%d] entering gpu_d3d12_present phys=0x%X pitch=%u %ux%u\n", count, frontbuffer_phys, aligned_pitch, width, height); }
    auto _prof_t2 = std::chrono::high_resolution_clock::now();
    g_cpu_ns_main = lsw_self_cpu_ns();
    if (cp_active()) gpu_d3d12_poll();   // the CP thread presents at the SWAP packet; HOME / exit requests still polled here
    else gpu_d3d12_present(g_base, frontbuffer_phys, aligned_pitch, width, height);
    if (count == 47 || count == 48) { dbg_ram("[VdSwap#%d] gpu_d3d12_present returned\n", count); }
    {   // PROFILE: accumulate per-phase runtime cost, report every 60 presents
        auto _prof_t3 = std::chrono::high_resolution_clock::now();
        auto us = [](auto a, auto b){ return std::chrono::duration_cast<std::chrono::microseconds>(b-a).count(); };
        static long long s_pm4=0, s_present=0; static int s_n=0;
        s_pm4 += us(_prof_t0,_prof_t1); s_present += us(_prof_t2,_prof_t3); s_n++;
        if (s_n >= 60) {
            dbg_ram("[PROF] avg per frame: pm4_ring=%.2fms present=%.2fms (runtime-side total=%.2fms) over %d frames\n",
                   s_pm4/1000.0/s_n, s_present/1000.0/s_n, (s_pm4+s_present)/1000.0/s_n, s_n);
 s_pm4=0; s_present=0; s_n=0;
            // GPUPROF: every pipeline stage (walk excludes the draw recording nested in it).
            static uint64_t gp_last[GP_COUNT], gp_t_last = 0;
            uint64_t gp[GP_COUNT], t = gp_now();
            for (int i = 0; i < GP_COUNT; ++i) { gp[i] = g_gpuprof[i] - gp_last[i]; gp_last[i] = g_gpuprof[i]; }
            double wall = gp_t_last ? (t - gp_t_last) / 1e6 / 60.0 : 0; gp_t_last = t;
            auto ms = [](uint64_t ns) { return ns / 1e6 / 60.0; };
            dbg_ram("[GPUPROF] guest wait for render thread=%.2fms | vertex pages hashed=%.0f (static pages skipped=%.0f, re-hashed in same frame=%.0f, changed mid-frame=%.2f) epochs=%.1f (isr %.1f) per frame | mid-frame changes this window: walk=%llu isr=%llu drain=%llu\n",
                    ms(gp[GP_RTWAIT]), gp[GP_N_PAGEHASH] / 60.0, gp[GP_N_PAGESKIP] / 60.0, gp[GP_N_REHASH] / 60.0, gp[GP_N_MIDCHANGE] / 60.0, gp[GP_N_EPOCH] / 60.0,
                    gp[GP_N_EPOCH_ISR] / 60.0, (unsigned long long)gp[GP_N_MID_WALK], (unsigned long long)gp[GP_N_MID_ISR], (unsigned long long)gp[GP_N_MID_DRAIN]);
            if (g_pw_on || g_pw_faults.load()) {
                static uint64_t f_last = 0, ns_last = 0;
                const uint64_t f = g_pw_faults.load(), ns = g_pw_fault_ns.load();
                dbg_ram("[GPUPROF] write-watch: %u pages read-only | per frame: page checks answered without a read=%.0f, pages protected=%.1f, faults=%.2f (%.3fms in the handler), copies after a fault=%.2f, re-uploads after reset=%.1f | stale faults %llu\n",
                        g_pw_watched.load(), gp[GP_N_PWHIT] / 60.0, gp[GP_N_PWPROT] / 60.0, (f - f_last) / 60.0, (ns - ns_last) / 1e6 / 60.0,
                        gp[GP_N_PWDIRTY] / 60.0, gp[GP_N_PWUPLOAD] / 60.0, (unsigned long long)g_pw_stale.load());
                f_last = f; ns_last = ns;
            }
            dbg_ram("[GPUPROF] guest ISR inside walk=%.2fms | replay: arena->upload=%.2f diag=%.2f prepass=%.2f pso=%.2f bind=%.2f (texsrc=%.2f srv=%.2f smp=%.2f) rt=%.2f draw=%.2f\n",
                    ms(gp[GP_IRQ]), ms(gp[GP_RP_ARENA]), ms(gp[GP_RP_DIAG]), ms(gp[GP_RP_PREPASS]), ms(gp[GP_RP_PSO]), ms(gp[GP_RP_BIND]),
                    ms(gp[GP_RP_TEXSRC]), ms(gp[GP_RP_SRV]), ms(gp[GP_RP_SMP]), ms(gp[GP_RP_RT]), ms(gp[GP_RP_DRAW]));
            dbg_ram("[GPUPROF] per frame: wall=%.2fms busy=%.2f (limiter idle=%.2f) walk=%.2f record=%.2f (prepare=%.2f vhash+copy=%.2f) replay=%.2f "
                    "present=%.2f (fencewait=%.2f submit=%.2f) fbfill=%.2f | draws=%.0f vbytes=%.0fKB | cpwait=%.2f (%.1f per frame)\n",
                    wall, wall - ms(gp[GP_LIMIT]), ms(gp[GP_LIMIT]), ms(gp[GP_WALK] - (cpsplit_on() ? 0 : gp[GP_RECORD])), ms(gp[GP_RECORD]), ms(gp[GP_PREPARE]), ms(gp[GP_VCOPY]),
                    ms(gp[GP_REPLAY]), ms(gp[GP_PRESENT]), ms(gp[GP_FENCEWAIT]), ms(gp[GP_SUBMIT]),
                    ms(gp[GP_FBFILL]), gp[GP_DRAWS] / 60.0, gp[GP_VBYTES] / 1024.0 / 60.0, ms(gp[GP_CPWAIT]), gp[GP_N_CPWAIT] / 60.0);
            {   // CPU time per frame of the three threads of the chain (Switch: svcGetInfo ThreadTickCount), against the wall times above
                static uint64_t lm = 0, lc = 0, lr = 0;
                const uint64_t m = g_cpu_ns_main, c = g_cpu_ns_cp, r = g_cpu_ns_render;
                if (lm | lc | lr) dbg_ram("[GPUPROF] cpu per frame: main thread=%.2fms (guest code + fence waits are wall %.2f) CP thread=%.2f (walk+record wall %.2f) render thread=%.2f (replay wall %.2f)\n",
                                         ms(m - lm), wall, ms(c - lc), ms(gp[GP_WALK] - (cpsplit_on() ? 0 : gp[GP_RECORD])) + ms(gp[GP_RECORD]), ms(r - lr), ms(gp[GP_REPLAY]));
                lm = m; lc = c; lr = r;
            }
            if (cpsplit_on())
                dbg_ram("[GPUPROF] CP split: pass 1 (in the walk) shaders=%.2fms ranges=%.2f indices=%.2f | pass 2 (record)=%.2f | guest waits %.2f | null draws skipped %llu, frames replaced before take %llu\n",
                        ms(gp[GP_P1_SHADERS]), ms(gp[GP_VCOPY]), ms(gp[GP_P1_IDX]), ms(gp[GP_RECORD]), ms(gp[GP_CPWAIT]),
                        (unsigned long long)g_null_draws_skipped, (unsigned long long)g_frame_overwrites);
            dbg_ram("[GPUPROF] CP thread: turn waits for guest callbacks=%.2fms, %.1f interrupts per frame (ISR %.2fms) | IBs parsed %.1f per frame "
                    "(%.1f repeats for other tiles), %.0f dwords | constant blocks reused without compare %.0f per frame\n",
                    ms(gp[GP_CPTURN]), gp[GP_N_IRQ] / 60.0, ms(gp[GP_IRQ]), gp[GP_N_IB] / 60.0, gp[GP_N_IB_REPEAT] / 60.0, gp[GP_IB_DWORDS] / 60.0,
                    gp[GP_N_CBSKIP] / 60.0);
        }
    }

    // ── Game frame time = real time (cutscene A/V sync at 60 fps) ──
    // The game's frame time is rounded UP twice, both assuming vsync-quantized frames (16.7/33.3 ms):
    //  1. sub_82506A38 (frame timer): measured < K/fps -> exactly 1/fps, K = 1.03 at 0x8203679C (its
    //     only reader), so every frame under ~17.2 ms counts as 16.67 ms;
    //  2. the main loop (sub_82215AA0) clamps [0x830AA97C] to at least [0x830AA980] (1/60 from the
    //     image; sub_8229D8B8 sets 1/30, or 1/25 in PAL mode).
    // Under the GIL the game's own frame measurements jitter by a few ms around 16.7 even though the
    // limiter is exact, so rounding the short frames up (the long ones count in full) made game time
    // run ~10% fast at 60 fps (FTSTAT x1.10; x1.02 at 30 fps). Cutscenes (fpsec x frame time) then
    // drifted 1-2 s ahead of their real-time audio and were cut off at the end. Set K = 0 and lower the
    // minimum to 1 ms: game time becomes the sum of measured deltas = real time. LSWTCS_FTFLOOR=0 disables.
    // The minimum is lowered only where the game clamps with it (lsw_ft_min, called from the main loop and
    // the boot intro, tools/fix_ftfloor_sites.py), NOT by overwriting [0x830AA980] as before 2026-10-11: the
    // game also uses that word as its nominal frame length (the intro caps a frame at 3x it, which became 3 ms
    // and stretched the intro to ~55 s; sub_8242F728/FA28 convert frame counts to seconds with it).
    {
        if (lsw_ftfloor_on() && !g_ftfloor_k_done) {
            g_ftfloor_k_done = true;
            dbg_ram("[FTFLOOR] frame-timer snap K 0x%08X -> 0\n", PPC_LOAD_U32(0x8203679Cu));
            PPC_STORE_U32(0x8203679Cu, 0u);
        }
        // [FTSTAT] every ~5 s: game time advanced (sum of the frame time [0x830AA97C] seen at each swap,
        // and the game's own accumulator [0x82FEEAD4]) vs real time and the swap count.
        static LARGE_INTEGER qf{}, q0{}; static double ft_sum = 0; static uint32_t swaps = 0; static float acc0 = 0;
        if (!qf.QuadPart) { QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0); }
        uint32_t ftb = PPC_LOAD_U32(0x830AA97Cu), accb = PPC_LOAD_U32(0x82FEEAD4u);
        float ft, acc; memcpy(&ft, &ftb, 4); memcpy(&acc, &accb, 4);
        if (swaps == 0) acc0 = acc;
        ft_sum += ft; ++swaps;
        lsw_ft_ring_push(ft);
        LARGE_INTEGER qn; QueryPerformanceCounter(&qn);
        double real = double(qn.QuadPart - q0.QuadPart) / double(qf.QuadPart);
        if (real >= 5.0) {
            dbg_ram("[FTSTAT] real=%.2fs swaps=%u (%.1f/s) ft_sum=%.2fs (x%.3f) acc_delta=%.2fs (x%.3f) ft_now=%.5f floor=%08X\n",
                    real, swaps, swaps / real, ft_sum, ft_sum / real, double(acc - acc0), double(acc - acc0) / real,
                    ft, PPC_LOAD_U32(0x830AA980u));
            q0 = qn; ft_sum = 0; swaps = 0;
        }
    }

    lsw_scene_poll(g_base);   // gameplay_companions.cpp: which scene comes next
    // ── Frame-rate limiter — lock to the Nintendo Switch Lite's 60 Hz display ──
    // Paces every frame to exactly 1/target_fps using an accumulating deadline
    // (smooth pacing, no drift). Hybrid sleep: coarse sleep to ~1ms before the
    // deadline, then a short busy-spin for sub-millisecond accuracy. Independent
    // of the host monitor's refresh (present runs without host vsync). Override
    // the target with env LSWTCS_FPS_CAP (e.g. 30 for a 30 fps lock; 0 = uncapped).
    {
        using clock = std::chrono::high_resolution_clock;
        static double  s_target_fps = 60.0;
        static bool    s_init       = false;
        static clock::time_point s_deadline;
        static int      s_debt_ms = 16;
        static unsigned s_paced = 0, s_late = 0, s_clamped = 0;
        if (!s_init) {
            s_init = true;
            if (const char* e = getenv("LSWTCS_FPSCAP_DEBTMS")) { int d = atoi(e); s_debt_ms = d < 0 ? 0 : d > 50 ? 50 : d; }
            if (const char* e = getenv("LSWTCS_FPS_CAP")) { double v = atof(e); if (v >= 0) s_target_fps = v; }
#ifdef _WIN32
            // Raise the scheduler timer resolution to 1ms so sleep_until below is
            // accurate. Without this, Windows' default ~15.6ms tick makes the
            // coarse sleep overshoot the frame deadline (caps ~24fps instead of 60).
            timeBeginPeriod(1);
#endif
            s_deadline = clock::now();
            lsw_cv_selftest();
            dbg_ram("[FPSCAP] frame limiter active: target=%.0f fps (%s)\n",
                   s_target_fps, s_target_fps > 0 ? "locked" : "uncapped");
        }
        if (s_target_fps > 0.0) {
            GpScope gp_limit(GP_LIMIT);   // GPUPROF: idle time the limiter adds (busy = wall - limit)
            auto period = std::chrono::duration_cast<clock::duration>(
                              std::chrono::duration<double>(1.0 / s_target_fps));
            s_deadline += period;
            auto now = clock::now();
            if (now < s_deadline) {
                // Pace OFF the cooperative scheduler: sleeping here while holding the turn
                // stalled every other guest thread for the whole frame budget, so worker-thread
                // asset loading crawled (~128 KB per 50 s at 60 fps vs. seconds uncapped).
                // LSWTCS_FPSCAP_HOLDGIL=1 restores the old (turn-holding) behaviour for A/B.
                static int hold = -1;
                if (hold < 0) { const char* e = getenv("LSWTCS_FPSCAP_HOLDGIL"); hold = (e && e[0] == '1') ? 1 : 0; }
                if (hold) {
                    if (s_deadline - now > std::chrono::milliseconds(2))
                        std::this_thread::sleep_until(s_deadline - std::chrono::milliseconds(1));
                    while (clock::now() < s_deadline) { /* busy-wait the final sub-ms */ }
                } else {
                    GilYield y;
                    if (s_deadline - now > std::chrono::milliseconds(2))
                        std::this_thread::sleep_until(s_deadline - std::chrono::milliseconds(1));
                    while (clock::now() < s_deadline) { /* busy-wait the final sub-ms */ }
                }
            } else {
                // Ran long. Keep the lateness as debt, at most LSWTCS_FPSCAP_DEBTMS (default 16 ms = one frame), so
                // the next short frames make it up: starting the clock again at every late frame lost that time for
                // good, and frames of 12-21 ms averaged 57 fps in the hub with the GPU at 15.7 ms (2026-12-26). The
                // limit keeps a long stall from turning into a burst. 0 = the old resync; can be set live.
                ++s_late;
                const auto debt = std::chrono::milliseconds(s_debt_ms);
                if (now - s_deadline > debt) { s_deadline = now - debt; ++s_clamped; }
            }
            if (++s_paced >= 300) {
                const char* e = getenv("LSWTCS_FPSCAP_DEBTMS");
                const int d = e ? atoi(e) : 16;
                printf("[PACE] %u frames: %u late, %u of them beyond the %d ms debt limit\n", s_paced, s_late, s_clamped, s_debt_ms);
                s_debt_ms = d < 0 ? 0 : d > 50 ? 50 : d;
                s_paced = s_late = s_clamped = 0;
            }
        }
    }

    // ── Fire graphics interrupt callback (Xenia: DispatchInterruptCallback) ─
    // source=1 = CP swap-done interrupt (fires after PM4_XE_SWAP processed).
    // source=0 = VBlank (also needed so the game loop advances its frame timer).
    // We fire both so the game unblocks from any WaitForVBlank / fence polls.
    if (g_gfx_interrupt_callback) {
        PPCFunc* fn = PPC_LOOKUP_FUNC(g_base, g_gfx_interrupt_callback);
        if (fn) {
            // CP swap-done interrupt (source=1)
            PPCContext icb{};
            icb.r1.u32    = ctx.r1.u32 - 0x200;  // fresh stack frame below caller
#ifndef PPC_CONFIG_NON_ARGUMENT_AS_LOCAL  // r2 is a per-function local in locals mode (TOC unused)
            icb.r2.u32    = ctx.r2.u32;
#endif
            icb.r13.u32   = ctx.r13.u32;          // real PCR so r13+268 CPU_ID reads work
            icb.r3.u32    = 1;                    // source: CP interrupt
            icb.r4.u32    = g_gfx_interrupt_data;
            icb.fpscr.csr = ctx.fpscr.getcsr();
            // Xenia never fires a synthetic source=1 per frame; with real scratch writeback it
            // would re-run an already-consumed deferred callback. LSWTCS_SYNTHINT=1 restores it.
            { static int syn = -1; if (syn < 0) { const char* e = getenv("LSWTCS_SYNTHINT"); syn = (e && e[0] == '1') ? 1 : 0; }
              if (syn) fn(icb, g_base); }

            // Force CPU waiting mask to 0.
            // sub_822ADA00 (the callback) clears only 1 bit: (1 << CPU_ID) from
            // PPC_LOAD_U32(user_data+10900)[0]. With icb.r13=0, CPU_ID=0, so only
            // bit 0 is cleared, leaving the game spinning on the remaining 5 bits.
            // Zero the mask directly to unblock the per-frame spin-wait.
            if (g_gfx_interrupt_data) {
                uint32_t mp = PPC_LOAD_U32(g_gfx_interrupt_data + 10900);
                if (mp >= 0x82000000u && mp < 0x94000000u)
                    PPC_STORE_U32(mp, 0);
            }

            // VBlank interrupt (source=0) — drives sub_822B7898 which increments the
            // VBlank counter at user_data+16532.  The main game loop polls that counter
            // and spins forever if it never advances.
            //
            // sub_822ADA00 source=0 checks: PPC_LOAD_U32(0x7FC86544) & 1
            // 0x7FC80000 = Xbox 360 GPU MMIO base; offset 0x6544 = VBlank enable flag.
            // In our port this memory region is zeroed, so the check always fails and
            // sub_822B7898 is never called.  Write 1 here before every VBlank dispatch.
            PPC_STORE_U32(0x7FC86544, 1);

            icb.r3.u32    = 0;                    // source: VBlank
            icb.r4.u32    = g_gfx_interrupt_data;
            icb.r13.u32   = ctx.r13.u32;          // propagate real PCR so r13+268 CPU_ID reads work
            fn(icb, g_base);
        }
    }

    // Advance KPRCB tick counter for this thread (Xbox 360 10 MHz; 1ms = 10000 ticks).
    // sub_822AFB88 polls KPRCB+88 to detect elapsed time; without this update the
    // counter never changes and sub_822AE698's spin loop never exits.
    uint32_t kprcb = PPC_LOAD_U32(ctx.r13.u32 + 256);
    if (kprcb) PPC_STORE_U32(kprcb + 88, (uint32_t)(lswtcs_now_ms() * 10000ULL));
}

PPC_FUNC(__imp__VdRetrainEDRAMWorker)       { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }

// ── Ex R/W Locks ──────────────────────────────────────────────────────────────
PPC_FUNC(__imp__ExAcquireReadWriteLockExclusive) { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__ExAcquireReadWriteLockShared)    { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__ExReleaseReadWriteLock)          { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__ExInitializeReadWriteLock)       { PPC_FUNC_PROLOGUE(); }

// ── CRT ───────────────────────────────────────────────────────────────────────
PPC_FUNC(__imp___vsnprintf)                 { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp____C_specific_handler)       { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }

// ExGetXConfigSetting(category r3, setting r4, buffer r5, buffer_size r6, required_size* r7).
// Was: return success without touching the buffer -> the game read the user language etc. from
// uninitialised memory. Values follow Xenia's XConfig::SetDefaults (big-endian in guest memory):
// language English(1), country US(103), AV region NTSC-M(0x00400100); anything else is zero-filled.
// LSWTCS_XCONFIG=0 restores the old stub. Logs the first 64 calls as [XCONFIG].
PPC_FUNC(__imp__ExGetXConfigSetting) {
    PPC_FUNC_PROLOGUE();
    static int on = -1; if (on < 0) { const char* e = getenv("LSWTCS_XCONFIG"); on = (e && e[0] == '0') ? 0 : 1; }
    uint32_t cat = ctx.r3.u32 & 0xFFFF, set = ctx.r4.u32 & 0xFFFF, buf = ctx.r5.u32, size = ctx.r6.u32 & 0xFFFF, req = ctx.r7.u32;
    static int nlog = 0;
    if (nlog < 64) { ++nlog; printf("[XCONFIG] cat=0x%X setting=0x%X buf=0x%08X size=%u lr=0x%08X\n", cat, set, buf, size, (uint32_t)ctx.lr); fflush(stdout); }
    if (!on) { ctx.r3.u32 = 0; return; }
    uint32_t need = 0, v = 0;
    // XCONFIG_USER time zone (settings 1-7) from the host's zone: the Load Game screen converts the
    // save's UTC timestamp with it (zeros showed the save time in UTC). Dates are XCONFIG_TIMEZONE_DATE
    // {Month, Day (week of month), DayOfWeek, Hour}; biases are minutes (UTC = local + bias).
    if (cat == 0x03 && set >= 0x01 && set <= 0x07) {
        TIME_ZONE_INFORMATION tz{}; GetTimeZoneInformation(&tz);
        need = 4;
        if (buf && size >= 4) {
            auto name4 = [&](const wchar_t* w) { for (int i = 0; i < 4; ++i) PPC_STORE_U8(buf + i, uint8_t(i < 3 && w[i] ? w[i] : 0)); };
            auto date4 = [&](const SYSTEMTIME& d) { PPC_STORE_U8(buf, uint8_t(d.wMonth)); PPC_STORE_U8(buf + 1, uint8_t(d.wDay));
                                                    PPC_STORE_U8(buf + 2, uint8_t(d.wDayOfWeek)); PPC_STORE_U8(buf + 3, uint8_t(d.wHour)); };
            switch (set) {
                case 0x01: PPC_STORE_U32(buf, uint32_t(int32_t(tz.Bias))); break;
                case 0x02: name4(tz.StandardName); break;
                case 0x03: name4(tz.DaylightName); break;
                case 0x04: date4(tz.StandardDate); break;
                case 0x05: date4(tz.DaylightDate); break;
                case 0x06: PPC_STORE_U32(buf, uint32_t(int32_t(tz.StandardBias))); break;
                case 0x07: PPC_STORE_U32(buf, uint32_t(int32_t(tz.DaylightBias))); break;
            }
        }
        if (req) PPC_STORE_U16(req, uint16_t(need));
        ctx.r3.u32 = (buf && size < need) ? 0xC0000023u : 0u;
        return;
    }
    if (cat == 0x03 && set == 0x09) { need = 4; v = 1; }                 // XCONFIG_USER_LANGUAGE: English
    else if (cat == 0x03 && set == 0x0E) { need = 1; v = 103; }          // XCONFIG_USER_COUNTRY: United States
    else if (cat == 0x02 && set == 0x02) { need = 4; v = 0x00400100u; }  // XCONFIG_SECURED_AV_REGION: NTSC-M
    else need = size;                                                     // unknown: zero-filled
    if (buf && size) {
        if (size < need) { ctx.r3.u32 = 0xC0000023u; return; }          // STATUS_BUFFER_TOO_SMALL
        for (uint32_t i = 0; i < size; ++i) PPC_STORE_U8(buf + i, 0);
        if (need == 4 && v) PPC_STORE_U32(buf, v);
        else if (need == 1 && v) PPC_STORE_U8(buf, uint8_t(v));
    }
    if (req) PPC_STORE_U16(req, uint16_t(need));
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__ObDereferenceObject)      { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__ObReferenceObject)        { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
// ObReferenceObjectByHandle(r3 = handle, r4 = object type, r5 = void** out). Was a stub that never
// wrote *out. XAudio starts its worker thread (sub_827DB318, created CREATE_SUSPENDED) with
// ObReferenceObjectByHandle -> KeSetBasePriorityThread(obj) -> KeResumeThread(obj): with *out
// garbage the resume found no thread, the worker never ran, the render callback's voice processing
// never happened and all audio was silent. For guest-thread handles, hand back the handle itself as
// the "object" (our Ke*Thread functions resolve it through g_thread_map). Other handles: unchanged.
PPC_FUNC(__imp__ObReferenceObjectByHandle) {
    PPC_FUNC_PROLOGUE();
    uint32_t h = ctx.r3.u32, out = ctx.r5.u32;
    bool thread = false;
    { std::lock_guard<std::mutex> lk(g_thread_mutex); thread = g_thread_map.find(h) != g_thread_map.end(); }
    if (thread && out >= 0x80000000u && out < 0xA0000000u) PPC_STORE_U32(out, h);
    static int n = 0; if (n++ < 16) dbg_ram("[ObRef] handle=0x%08X type=0x%08X out=0x%08X thread=%d lr=0x%08X\n", h, ctx.r4.u32, out, thread ? 1 : 0, (uint32_t)ctx.lr);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__KeInitializeApc)          { PPC_FUNC_PROLOGUE(); }
// XMsgInProcessCall(app r3, message r4, param1 r5, param2 r6): synchronous; param1 is the buffer.
PPC_FUNC(__imp__XMsgInProcessCall) {
    PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG();
    uint32_t res;
    ctx.r3.u32 = lsw_net_xmsg(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, &res) ? res : 0u;
}
PPC_FUNC(__imp__XamGetSystemVersion)      { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
// XGetVideoMode(X_VIDEO_MODE* r3): old stub returned without filling the struct →
// the game read garbage/zero video mode (0x0, standard 0). Fill 1280x720 NTSC 60Hz
// widescreen hi-def (mirrors VdQueryVideoMode). Video standard selects NTSC vs PAL
// resource paths (Movies/NTSC vs Movies/PAL).
PPC_FUNC(__imp__XGetVideoMode) {
    PPC_FUNC_PROLOGUE();
    uint32_t p = ctx.r3.u32;
    if (p >= 0x80000000u && p < 0x94000000u) {
        for (int i = 0; i < 48; i += 4) PPC_STORE_U32(p + i, 0);
        PPC_STORE_U32(p + 0, 1280);         // display width
        PPC_STORE_U32(p + 4, 720);          // display height
        PPC_STORE_U32(p + 8, 0);            // interlaced = false
        PPC_STORE_U32(p + 12, 1);           // widescreen = true
        PPC_STORE_U32(p + 16, 1);           // hi-def = true
        PPC_STORE_U32(p + 20, 0x42700000u); // refresh = 60.0f
        PPC_STORE_U32(p + 24, 1);           // video standard = NTSC-M
    }
    static int n = 0; if (n < 4) { n++; dbg_ram("[XAM] XGetVideoMode(0x%08X) -> 1280x720 NTSC 60Hz\n", p); }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__DbgPrint)                 { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }

PPC_FUNC(__imp__XUsbcamSetCaptureMode)         { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XUsbcamReadFrame)              { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XUsbcamSnapshot)               { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeResetEvent) {
    PPC_FUNC_PROLOGUE();
    uint32_t ptr = ctx.r3.u32;
    if (ptr >= 0x80000000u && ptr < 0x94000000u)
        PPC_STORE_U32(ptr + 4, 0);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XeKeysGetKeyProperties)        { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XeKeysGetKey)                  { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XeCryptAesKey)                 { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__XeCryptAesEcb)                 { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__XeCryptBnQw_SwapDwQwLeBe)      { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__XeKeysQwNeRsaPrvCrypt)         { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__vsprintf)                      { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XeCryptRandom)                 { PPC_FUNC_PROLOGUE(); }

PPC_FUNC(__imp__XUsbcamCreate)              { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XUsbcamDestroy)             { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XUsbcamGetConfig)           { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XUsbcamGetState)            { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XUsbcamGetView)             { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XUsbcamReset)               { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XUsbcamSetConfig)           { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XUsbcamSetView)             { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XeCryptBnQwNeRsaKeyGen)     { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XeCryptBnQwNeRsaPrvCrypt)   { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XeCryptBnQwNeRsaPubCrypt)   { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XeCryptRc4Ecb)              { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__XeCryptRc4Key)              { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__XeCryptShaFinal)            { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__XeCryptShaInit)             { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__XeCryptShaUpdate)           { PPC_FUNC_PROLOGUE(); }
PPC_FUNC(__imp__XexGetModuleHandle)         { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XexGetProcedureAddress)     { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__ExRegisterTitleTerminateNotification) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeAcquireSpinLockAtRaisedIrql) { PPC_FUNC_PROLOGUE(); ++g_spin_dbg[2]; lswtcs_spin_enter(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeInitializeSemaphore) {
    PPC_FUNC_PROLOGUE();
    // r3=*KSEMAPHORE, r4=count, r5=limit. X_KSEMAPHORE = DISPATCHER_HEADER(16) + limit(+16).
    // Was a no-op, so in-memory semaphores kept garbage/zero state (Xenia: xboxkrnl_threading).
    uint32_t s = ctx.r3.u32;
    if (s >= 0x80000000u && s < 0x94000000u) {
        PPC_STORE_U8(s + 0, 5);                 // SemaphoreObject
        PPC_STORE_U8(s + 2, 5);                 // size in dwords (header 4 + limit 1)
        PPC_STORE_U32(s + 4, ctx.r4.u32);       // SignalState = initial count
        PPC_STORE_U32(s + 8, s + 8);            // empty wait list
        PPC_STORE_U32(s + 12, s + 8);
        PPC_STORE_U32(s + 16, ctx.r5.u32);      // limit
    }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__KeQueryPerformanceFrequency) {
    PPC_FUNC_PROLOGUE();
    // Guest timer rate: 50,000,000 Hz (Xenia's guest tick rate; mftb is scaled to match). Not the
    // 360's nominal 49.875 MHz: the game derives its frame-timer frequency as (this / 1000000) *
    // 1000000 in integer math (sub_8250E160), which turned 49875000 into 49000000 and made game
    // time run 1.8% fast against the 49.875 MHz timebase (cutscene A/V drift, 2026-10-07).
    // LARGE_INTEGER KeQueryPerformanceFrequency(void) RETURNS the value in r3 (Xenia:
    // return 50000000). It used to store through r3 as if it were an out-pointer, which
    // left r3 = garbage for callers (sub_822B7998 divides by freq/refresh -> host #DE) and
    // scribbled 8 bytes wherever r3 happened to point.
    ctx.r3.u64 = 50000000ull;
}
// LSWTCS_IRQLFIX (2026-10-11): KeRaiseIrqlToDpcLevel counted as a spinlock section, but the game lowers IRQL mostly
// without KfLowerIrql (Eden hub, main thread: 2137 raises, 1511 KfLowerIrql calls), so every thread that ever raised
// IRQL kept g_spinlock_depth > 0 for good (main: 626) and its quantum yielded only every 9th boundary (main and
// GPU-command threads: ~1.3 ms turns, 80 % of their quantum calls skipped). Spinlock sections proper are counted by
// the acquire/release pairs, which balance. Default 1: bare IRQL raises are not counted (Eden hub, back to back:
// p50/p90 24.9/31.2 -> 23.9/28.1 ms, audio underruns in the hub 744-1712 -> 0-6 per 10 s). =0: the old behaviour.
static bool irqlfix_on() { static const bool on = [] { const char* e = getenv("LSWTCS_IRQLFIX"); return !(e && e[0] == '0'); }(); return on; }
PPC_FUNC(__imp__KeRaiseIrqlToDpcLevel) { PPC_FUNC_PROLOGUE(); ++g_spin_dbg[3]; if (!irqlfix_on()) lswtcs_spin_enter(); ctx.r3.u32 = 0; }  // DPC level disables preemption
PPC_FUNC(__imp__KeReleaseSemaphore) {
    PPC_FUNC_PROLOGUE();
    // r3=*KSEMAPHORE, r4=increment (priority boost), r5=adjustment, r6=wait. Returns the
    // previous count (Xenia xeKeReleaseSemaphore). Was a no-op → releases were lost.
    uint32_t s = ctx.r3.u32, prev = 0;
    if (s >= 0x80000000u && s < 0x94000000u) {
        prev = PPC_LOAD_U32(s + 4);
        PPC_STORE_U32(s + 4, prev + ctx.r5.u32);
    }
    kw_notify();
    ctx.r3.u32 = prev;
}
PPC_FUNC(__imp__KeReleaseSpinLockFromRaisedIrql) { PPC_FUNC_PROLOGUE(); ++g_spin_dbg[4]; lswtcs_spin_leave(); }
PPC_FUNC(__imp__KeTryToAcquireSpinLockAtRaisedIrql) { PPC_FUNC_PROLOGUE(); ++g_spin_dbg[5]; lswtcs_spin_enter(); ctx.r3.u32 = 1; }  // always "acquires" under the GIL
PPC_FUNC(__imp__KfLowerIrql) { PPC_FUNC_PROLOGUE(); ++g_spin_dbg[6]; ctx.r3.u32 = 0; }  // not counted (see KeRaiseIrqlToDpcLevel)
PPC_FUNC(__imp__MmGetPhysicalAddress) { PPC_FUNC_PROLOGUE(); /* virt == phys in our port */ }
PPC_FUNC(__imp__XAudioGetVoiceCategoryVolume) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XAudioGetVoiceCategoryVolumeChangeMask) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XAudioQueryDriverPerformance) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
// ── XAudio render-driver clients (modeled on Xenia apu/audio_system.cc) ────────
// The game's statically-linked XAudio engine registers a render callback and expects the
// "audio hardware" to call it once per audio frame (256 samples @ 48 kHz ≈ 5.33 ms); each
// call mixes one frame and hands it back via XAudioSubmitRenderDriverFrame. With the old
// no-op stubs the engine never ticked, so voices never reported "stopped" and the main
// thread spun forever in NuSoundKillAllAudioWaitEx (sub_82357998) right after the titles
// load. Here: Register records {callback, arg}, writes handle 0x41550000|idx, and spawns a
// dedicated guest worker thread that calls the callback once per credit (seeded with 8 =
// Xenia's apu_max_queued_frames). Submit discards the samples (no host audio output yet)
// and grants the next credit on a real-time 5.33 ms cadence. While waiting for a credit the
// worker sits OFF the cooperative scheduler (GilYield), so it never starves other threads.
// LSWTCS_XAUDIO=0 restores the old no-op stubs.
namespace {
struct AudioClient {
    bool                  in_use = false;
    uint32_t              callback = 0;      // guest fn
    uint32_t              callback_arg = 0;  // value at [wrapped]
    uint32_t              wrapped = 0;       // guest cell holding callback_arg; passed as r3
    int                   sched_id = -1;
    std::atomic<int>      credits{0};        // frames the worker may render now
    std::atomic<int>      pending{0};        // frames submitted, not yet "played"
    std::atomic<bool>     stop{false};
    HANDLE                wake = nullptr;    // auto-reset: submit/unregister nudges the worker
    bool                  host_out = false;  // frames go to a host XAudio2 voice (host_audio.cpp)
    std::thread           host_thread;
    uint64_t              calls = 0;
};
constexpr int kAudioMaxClients = 8;
AudioClient g_audio_clients[kAudioMaxClients];
}
// Host output (host_audio.cpp). When a client has a host voice, a frame becomes a credit when the
// DEVICE finishes playing it (OnBufferEnd) instead of on the 5.33 ms timer.
bool host_audio_open(int idx, void (*on_end)(int idx));
void host_audio_submit(int idx, const uint8_t* frame_be);
void host_audio_close(int idx);
static void audio_frame_played(int idx) {
    AudioClient& c = g_audio_clients[idx];
    if (c.pending.load() > 0) c.pending--;
    c.credits++;
    if (c.wake) SetEvent(c.wake);
}
static int xaudio_on() { static int v = -1; if (v < 0) { const char* e = getenv("LSWTCS_XAUDIO"); v = (e && e[0] == '0') ? 0 : 1; } return v; }

static void audio_worker_body(int idx, uint32_t sp, uint32_t pcr, uint32_t toc) {
    AudioClient& c = g_audio_clients[idx];
    g_sched_id = c.sched_id;
    sched_register(c.sched_id);
    PPCFunc* fn = PPC_LOOKUP_FUNC(g_base, c.callback);
    dbg_ram("[XAUDIO] worker %d started: callback=0x%08X arg=0x%08X fn=%p sched=%d\n",
            idx, c.callback, c.callback_arg, (void*)fn, c.sched_id);
    using clk = std::chrono::steady_clock;
    const auto frame = std::chrono::microseconds(5333);
    auto next_due = clk::now();
    while (!c.stop.load()) {
        if (c.credits.load() > 0 && fn) {
            c.credits--;
            PPCContext t{};
            t.r1.u32 = sp; t.r13.u32 = pcr; t.fpscr.csr = 0x1F80u;
#ifndef PPC_CONFIG_NON_ARGUMENT_AS_LOCAL  // r2 is a per-function local in locals mode (TOC unused)
            t.r2.u32 = toc;
#else
            (void)toc;
#endif
            t.r3.u32 = c.wrapped;
            fn(t, g_base);
            if ((++c.calls % 2000) == 1)
                dbg_ram("[XAUDIO] client %d callback #%llu (pending=%d)\n", idx,
                        (unsigned long long)c.calls, c.pending.load());
            continue;
        }
        // Out of credits: turn one submitted frame into a credit once its 5.33 ms has elapsed.
        auto now = clk::now();
        if (!c.host_out && c.pending.load() > 0 && now >= next_due) {
            c.pending--; c.credits++;
            next_due = (now - next_due > frame * 8) ? now + frame : next_due + frame;
            continue;
        }
        GilYield y;   // wait off the scheduler
        DWORD ms = 1;
        if (c.host_out) {
            ms = 20;                                   // OnBufferEnd signals c.wake
        } else if (c.pending.load() > 0) {
            auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(next_due - now).count();
            ms = (DWORD)std::max<long long>(1, wait);
        } else {
            ms = 20;
        }
        WaitForSingleObject(c.wake, ms);
    }
    sched_leave(c.sched_id);
    dbg_ram("[XAUDIO] worker %d exiting after %llu callbacks\n", idx, (unsigned long long)c.calls);
}

PPC_FUNC(__imp__XAudioRegisterRenderDriverClient) {
    PPC_FUNC_PROLOGUE();
    // r3 = callback_ptr -> {callback, callback_arg}, r4 = driver handle out
    uint32_t cbp = ctx.r3.u32, outp = ctx.r4.u32;
    if (!xaudio_on()) { ctx.r3.u32 = 0; return; }
    if (cbp < 0x80000000u || cbp >= 0xA0000000u) { ctx.r3.u32 = 0x80070057u; return; }  // E_INVALIDARG
    uint32_t callback = PPC_LOAD_U32(cbp), callback_arg = PPC_LOAD_U32(cbp + 4);
    if (!callback) { ctx.r3.u32 = 0x80070057u; return; }
    int idx = -1;
    for (int i = 0; i < kAudioMaxClients; ++i) if (!g_audio_clients[i].in_use) { idx = i; break; }
    if (idx < 0) { ctx.r3.u32 = 0x8007000Eu; return; }   // E_OUTOFMEMORY
    AudioClient& c = g_audio_clients[idx];
    c.in_use = true; c.callback = callback; c.callback_arg = callback_arg;
    c.stop = false; c.calls = 0; c.pending = 0; c.credits = 8;   // Xenia apu_max_queued_frames
    c.wrapped = g_phys_alloc(16);
    if (c.wrapped) PPC_STORE_U32(c.wrapped, callback_arg);
    if (!c.wake) c.wake = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    uint32_t gs = 0x10000, stack = g_phys_alloc(gs);
    uint32_t sp = stack ? ((stack + gs - 0x100u) & ~0xFu) : 0u;
    uint32_t pcr = g_phys_alloc(0x1000);
    if (pcr) {
        memset(lsw_host(pcr), 0, 0x1000);
        PPC_STORE_U8(pcr + 268, 0);
        PPC_STORE_U32(pcr + 256, pcr + 0x200);
        PPC_STORE_U32(pcr + 0x200 + 88, (uint32_t)(lswtcs_now_ms() * 10000ULL));
        lswtcs_register_kprcb(pcr + 0x200);
    }
    c.sched_id = g_sched_next_id++;
    sched_mark_prio(c.sched_id);   // XAudio client worker: first link of the audio chain (LSWTCS_AUDIOPRIO)
    c.host_out = host_audio_open(idx, audio_frame_played);
    if (outp >= 0x80000000u && outp < 0xA0000000u) PPC_STORE_U32(outp, 0x41550000u | (uint32_t)idx);
    dbg_ram("[XAUDIO] RegisterRenderDriverClient idx=%d callback=0x%08X arg=0x%08X handle=0x%08X lr=0x%08X\n",
            idx, callback, callback_arg, 0x41550000u | (uint32_t)idx, (uint32_t)ctx.lr);
#ifndef PPC_CONFIG_NON_ARGUMENT_AS_LOCAL  // r2 is a per-function local in locals mode (TOC unused)
    c.host_thread = std::thread(audio_worker_body, idx, sp, pcr, ctx.r2.u32);
#else
    c.host_thread = std::thread(audio_worker_body, idx, sp, pcr, 0u);
#endif
    c.host_thread.detach();
    sched_add_slot(c.sched_id);   // join the rotation at THIS guest point (deterministic)
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XAudioSubmitRenderDriverFrame) {
    PPC_FUNC_PROLOGUE();
    // r3 = driver handle (0x41550000|idx), r4 = samples (discarded: no host audio output yet)
    uint32_t h = ctx.r3.u32;
    if (xaudio_on() && (h & 0xFFFF0000u) == 0x41550000u && (h & 0xFFFFu) < (uint32_t)kAudioMaxClients) {
        AudioClient& c = g_audio_clients[h & 0xFFFFu];
        if (c.in_use) {
            c.pending++;
            uint32_t s = ctx.r4.u32;
            if (c.host_out && s >= 0x10000u && s < 0xFFFF0000u) host_audio_submit(h & 0xFFFFu, lsw_host(s));
            else if (c.host_out) audio_frame_played(h & 0xFFFFu);   // bad pointer: keep the credit chain alive
            if (c.wake) SetEvent(c.wake);
        }
    }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XAudioUnregisterRenderDriverClient) {
    PPC_FUNC_PROLOGUE();
    uint32_t h = ctx.r3.u32;
    if (xaudio_on() && (h & 0xFFFF0000u) == 0x41550000u && (h & 0xFFFFu) < (uint32_t)kAudioMaxClients) {
        AudioClient& c = g_audio_clients[h & 0xFFFFu];
        dbg_ram("[XAUDIO] UnregisterRenderDriverClient idx=%u after %llu callbacks\n", h & 0xFFFFu, (unsigned long long)c.calls);
        c.stop = true; c.in_use = false; if (c.wake) SetEvent(c.wake);
        if (c.host_out) { host_audio_close(h & 0xFFFFu); c.host_out = false; }
    }
    ctx.r3.u32 = 0;
}
// XMA hardware decoder (xma/lsw_xma.cc). XMACreateContext(r3 = DWORD* out) hands out one of 320
// 64-byte hardware contexts in physical memory (Xenia XmaDecoder::AllocateContext); the game then
// drives them through the MMIO kick/lock/clear registers. LSWTCS_XMA=0 restores the old stubs.
extern "C" int lswtcs_xma_init(uint8_t* base, uint32_t ctx_va);
extern "C" uint32_t lswtcs_xma_alloc();
extern "C" void lswtcs_xma_release(uint32_t ptr);
static int xma_on() {
    static int v = -1;
    if (v < 0) { const char* e = getenv("LSWTCS_XMA"); v = (e && e[0] == '0') ? 0 : 1;
                 if (v) { uint32_t blk = g_phys_alloc(320 * 64 + 256);
                          if (!blk) { v = 0; dbg_ram("[XMA] context array alloc FAILED -> stubs\n"); }
                          else lswtcs_xma_init(g_base, (blk + 255) & ~255u); } }
    return v;
}
// Called from the game's XMA init (sub_827DBCD8, ppc_recomp.492.cpp) right before it reads the
// ContextArrayAddress register and caches it (used to compute every context's hardware index).
extern "C" void lswtcs_xma_boot() { xma_on(); }
PPC_FUNC(__imp__XMACreateContext) {
    PPC_FUNC_PROLOGUE();
    static int n = 0;
    uint32_t out = ctx.r3.u32, c = xma_on() ? lswtcs_xma_alloc() : 0;
    if (++n <= 16) dbg_ram("[XMA] XMACreateContext #%d out=0x%08X -> ctx 0x%08X lr=0x%08X\n", n, out, c, (uint32_t)ctx.lr);
    if (!xma_on()) { ctx.r3.u32 = 0; return; }
    if (out) PPC_STORE_U32(out, c);
    ctx.r3.u32 = c ? 0 : 0xC0000017u;   // X_STATUS_NO_MEMORY
}
PPC_FUNC(__imp__XMAReleaseContext) {
    PPC_FUNC_PROLOGUE();
    static int n = 0;
    if (++n <= 16) dbg_ram("[XMA] XMAReleaseContext #%d ctx=0x%08X lr=0x%08X\n", n, ctx.r3.u32, (uint32_t)ctx.lr);
    if (xma_on()) lswtcs_xma_release(ctx.r3.u32);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__KeBugCheck) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeEnableFpuExceptions) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeRestoreFloatingPointState) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeSaveFloatingPointState) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__NtSetInformationFile) {
    PPC_FUNC_PROLOGUE();
    // r3=handle, r4=IoStatus, r5=FileInformation, r6=Length, r7=FileInformationClass.
    // The old stub returned success WITHOUT performing the seek, so after the first read
    // the file pointer never moved → subsequent reads got the wrong data and the asset
    // load stalled. Class 14 (XFilePositionInformation) = seek to an absolute offset.
    uint32_t handle = ctx.r3.u32, iosb = ctx.r4.u32, info = ctx.r5.u32, len = ctx.r6.u32, cls = ctx.r7.u32;
    static std::atomic<uint32_t> _sn{0}; uint32_t c=++_sn;
    if (c <= 20) dbg_ram("[NtSetInfoFile] call#%u handle=0x%08X class=%u len=%u\n", c, handle, cls, len);
    if (cls == 14 && info && len >= 8) {
        uint64_t pos = ((uint64_t)PPC_LOAD_U32(info) << 32) | (uint64_t)PPC_LOAD_U32(info + 4);
        uint64_t out = 0; host_xfile_seek(handle, (int64_t)pos, 0u, &out);
    } else if (cls == 20 && info && len >= 8) {   // FileEndOfFileInformation (save files set their size)
        uint64_t eof = ((uint64_t)PPC_LOAD_U32(info) << 32) | (uint64_t)PPC_LOAD_U32(info + 4);
        std::lock_guard<std::mutex> lk(g_rah_mutex);
        FileRAH* const e = rah_get(handle);
        if (HANDLE h = e ? kobj_get(handle) : nullptr) {
            LARGE_INTEGER li; li.QuadPart = (LONGLONG)eof;
            if (SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) SetEndOfFile(h);
            e->cache_len = 0;
            dbg_ram("[SAVE] set EOF handle=0x%X -> %llu\n", handle, (unsigned long long)eof);
        }
    }
    ctx.r3.u32 = 0;
    if (iosb) { PPC_STORE_U32(iosb, 0); PPC_STORE_U32(iosb + 4, len); }
}
PPC_FUNC(__imp__RtlCaptureContext) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
// XGetLanguage: 0 is NOT a valid XC_LANGUAGE value (1=English..). Resource/path
// selection keyed off language can go wrong on 0. Return English + log.
PPC_FUNC(__imp__XGetLanguage) {
    PPC_FUNC_PROLOGUE();
    static int n = 0; if (n < 4) { n++; dbg_ram("[XAM] XGetLanguage -> 1 (English)\n"); }
    ctx.r3.u32 = 1;
}
PPC_FUNC(__imp__XMsgStartIORequestEx) {
    PPC_FUNC_PROLOGUE();
    static int n = 0; if (n < 12) { n++;
        dbg_ram("[XAM] XMsgStartIORequestEx app=0x%X msg=0x%08X ovl=0x%08X buf=0x%08X len=%u\n",
                ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32); }
    if (ctx.r3.u32 == 0xFB && ctx.r5.u32 >= 0x80000000u && ctx.r5.u32 < 0xE0000000u) {   // DIAG: XOVERLAPPED of session calls
        static int m = 0; if (m++ < 32) { printf("[XMSGOVL] Ex msg=%08X ovl=%08X event=%08X routine=%08X context=%08X lr=%08X\n",
            ctx.r4.u32, ctx.r5.u32, PPC_LOAD_U32(ctx.r5.u32 + 12), PPC_LOAD_U32(ctx.r5.u32 + 16), PPC_LOAD_U32(ctx.r5.u32 + 20), (uint32_t)ctx.lr); fflush(stdout); }
    }
    uint32_t res;
    if (lsw_net_xmsg(ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, ctx.r7.u32, &res)) {
        if (res == 0x001510F0u) res = 0;   // S_LOGON_CONNECTION_ESTABLISHED is a success
        if (!ctx.r5.u32) guest_set_last_error(ctx, base, res);
        ctx.r3.u32 = xam_ovl_return(base, ctx.r5.u32, res, 0); return;
    }
    if (!ctx.r5.u32) guest_set_last_error(ctx, base, 0);
    xmsg_complete_overlapped(base, ctx.r5.u32, "XMsgStartIORequestEx");
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XMsgSystemProcessCall) {
    PPC_FUNC_PROLOGUE();
    static int n = 0; if (n < 12) { n++;
        dbg_ram("[XAM] XMsgSystemProcessCall app=0x%X msg=0x%08X buf=0x%08X len=%u\n",
                ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32); }
    uint32_t res;
    ctx.r3.u32 = lsw_net_xmsg(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, &res) ? res : 0u;
}
// XamAlloc(flags r3, size r4, void** out r5) / XamFree(p r3) — Xenia xam_info.cc; same pool as ExAllocatePool.
PPC_FUNC(__imp__XamAlloc) {
    PPC_FUNC_PROLOGUE();
    uint32_t a = expool_alloc(ctx.r4.u32);
    if (ctx.r5.u32 >= 0x80000000u && ctx.r5.u32 < 0xE0000000u) PPC_STORE_U32(ctx.r5.u32, a);
    ctx.r3.u32 = a ? 0u : 0x8007000Eu;
}
PPC_FUNC(__imp__XamCreateEnumeratorHandle) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamFree) {
    PPC_FUNC_PROLOGUE();
    bool mine;
    { std::lock_guard<std::mutex> lk(g_expool_mtx); mine = g_expool_blocks.erase(ctx.r3.u32) != 0; }
    if (mine) g_phys_free_block(ctx.r3.u32);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XamGetPrivateEnumStructureFromHandle) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamUserWriteProfileSettings) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XexCheckExecutablePrivilege) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__NtResumeThread) {
    PPC_FUNC_PROLOGUE();
    GuestThread* gt = nullptr;
    { std::lock_guard<std::mutex> lk(g_thread_mutex); auto it = g_thread_map.find(ctx.r3.u32); if (it != g_thread_map.end()) gt = it->second; }
    if (gt) { SetEvent(gt->resume_ev); sched_add_slot(gt->sched_id); }
    ctx.r3.u32 = 0;
}
// ── Saved-game content (Xenia xam_content.cc semantics; storage layout above content_translate) ──
static const uint32_t kXContentDataSize = 0x134;   // XCONTENT_DATA: device u32, type u32, display_name u16[128], file_name char[42], pad
static std::string content_base_dir() {
    static const std::string d = [] {
        const char* e = getenv("LSWTCS_SAVEDIR"); std::string r = e ? e : "saves/";
        if (!r.empty() && r.back() != '/' && r.back() != '\\') r += '/';
        return r;
    }();
    return d;
}
// Package file name -> safe host folder name (the name is a short ASCII id chosen by the game).
static std::string content_name(uint8_t* base, uint32_t data) {
    std::string s;
    for (uint32_t i = 0; i < 42; ++i) {
        char c = (char)PPC_LOAD_U8(data + 0x108 + i);
        if (!c) break;
        s += (isalnum((unsigned char)c) || c == '.' || c == '-' || c == '_') ? c : '_';
    }
    return s;
}
static std::string content_type_dir(uint32_t type) { char t[16]; snprintf(t, sizeof t, "%08X/", type); return content_base_dir() + t; }
static void content_mkdirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); ++i)
        if (i == path.size() || path[i] == '/' || path[i] == '\\') CreateDirectoryA(path.substr(0, i).c_str(), nullptr);
}
static void content_rmtree(const std::string& dir) {   // dir without trailing '/'
    WIN32_FIND_DATAA fd; HANDLE f = FindFirstFileA((dir + "/*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            std::string n = fd.cFileName; if (n == "." || n == "..") continue;
            std::string p = dir + "/" + n;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) content_rmtree(p); else DeleteFileA(p.c_str());
        } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    RemoveDirectoryA(dir.c_str());
}
static bool content_exists(const std::string& pkg_dir) {
    DWORD a = GetFileAttributesA(pkg_dir.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
// Completes an XOVERLAPPED like Xenia CompleteOverlappedImmediateEx: result, length, extended error, event.
static void xam_ovl_complete(uint8_t* base, uint32_t ovl, uint32_t result, uint32_t length) {
    if (ovl < 0x80000000u || ovl >= 0x94000000u) return;
    PPC_STORE_U32(ovl + 0, result);
    PPC_STORE_U32(ovl + 4, length);
    PPC_STORE_U32(ovl + 24, result ? (0x80070000u | (result & 0xFFFFu)) : 0u);   // X_HRESULT_FROM_WIN32
    uint32_t ev = PPC_LOAD_U32(ovl + 12);
    if (ev) { HANDLE h = kobj_get(ev); if (h) SetEvent(h); }
}
// Synchronous result, or IO_PENDING with the result in the overlapped (failures read FUNCTION_FAILED).
static uint32_t xam_ovl_return(uint8_t* base, uint32_t ovl, uint32_t result, uint32_t length) {
    if (ovl < 0x80000000u || ovl >= 0x94000000u) return result;
    xam_ovl_complete(base, ovl, result, length);
    if (result) PPC_STORE_U32(ovl + 0, 0x0000065Bu);   // X_ERROR_FUNCTION_FAILED; extended error keeps the cause
    return 0x000003E5u;                                 // X_ERROR_IO_PENDING
}
static std::string guest_cstr(uint8_t* base, uint32_t p, uint32_t max = 64) {
    std::string s; if (p < 0x80000000u || p >= 0x94000000u) return s;
    for (uint32_t i = 0; i < max; ++i) { char c = (char)PPC_LOAD_U8(p + i); if (!c) break; s += c; }
    return s;
}
// XamContentClose(root_name r3, overlapped r4): unmount.
PPC_FUNC(__imp__XamContentClose) {
    PPC_FUNC_PROLOGUE();
    std::string root = content_lower(guest_cstr(base, ctx.r3.u32));
    while (!root.empty() && root.back() == ':') root.pop_back();
    uint32_t result;
    { std::lock_guard<std::mutex> lk(g_content_mtx); result = g_content_mounts.erase(root) ? 0u : 2u; }   // X_ERROR_FILE_NOT_FOUND
    dbg_ram("[SAVE] XamContentClose '%s' -> %u\n", root.c_str(), result);
    ctx.r3.u32 = xam_ovl_return(base, ctx.r4.u32, result, 0);
}
PPC_FUNC(__imp__XamContentCreateDeviceEnumerator) {
    PPC_FUNC_PROLOGUE();
    static int n = 0; if (n < 8) { n++;
        dbg_ram("[XAM] XamContentCreateDeviceEnumerator r3=0x%X r4=0x%X r5=0x%X r6=0x%08X r7=0x%08X\n",
                ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32); }
    ctx.r3.u32 = 0;
}
// XamContentCreateEnumerator(r3 user, r4 device_id, r5 content_type, r6 content_flags,
//   r7 items_per_enumerate, r8 buffer_size_ptr, r9 handle_out)  [Xenia xam_content.cc]
// Lists the packages of that type found in the save folder (their .xcd headers); XamEnumerate
// hands them out items_per_enumerate at a time, then ERROR_NO_MORE_FILES.
struct XContentEnum { std::vector<std::vector<uint8_t>> items; size_t pos = 0; uint32_t per = 1; };
static std::unordered_map<uint32_t, XContentEnum> g_content_enums;
static uint32_t g_content_enum_next = 0xE7E70001u;
PPC_FUNC(__imp__XamContentCreateEnumerator) {
    PPC_FUNC_PROLOGUE();
    uint32_t dev = ctx.r4.u32, type = ctx.r5.u32, items = ctx.r7.u32 ? ctx.r7.u32 : 1;
    if (dev != 0 && !(dev == 1 || dev == 2)) {   // unknown device (Xenia: X_E_INVALIDARG)
        if (ctx.r8.u32 >= 0x80000000u && ctx.r8.u32 < 0x94000000u) PPC_STORE_U32(ctx.r8.u32, 0);
        ctx.r3.u32 = 0x80070057u; return;
    }
    XContentEnum e; e.per = items;
    if (dev != 2) {   // saves live on the HDD
        WIN32_FIND_DATAA fd; HANDLE f = FindFirstFileA((content_type_dir(type) + "*.xcd").c_str(), &fd);
        if (f != INVALID_HANDLE_VALUE) {
            do {
                std::string name(fd.cFileName); name.resize(name.size() - 4);
                if (!content_exists(content_type_dir(type) + name)) continue;   // header without package
                std::vector<uint8_t> d(kXContentDataSize, 0);
                FILE* fp = fopen((content_type_dir(type) + fd.cFileName).c_str(), "rb");
                if (!fp) continue;
                size_t got = fread(d.data(), 1, d.size(), fp); fclose(fp);
                if (got != d.size()) continue;
                d[0] = 0; d[1] = 0; d[2] = 0; d[3] = 1;   // device_id = HDD (big-endian)
                e.items.push_back(std::move(d));
            } while (FindNextFileA(f, &fd));
            FindClose(f);
        }
    }
    uint32_t h = g_content_enum_next++;
    dbg_ram("[SAVE] XamContentCreateEnumerator dev=%u type=0x%X items/call=%u -> %zu packages, handle 0x%08X\n", dev, type, items, e.items.size(), h);
    g_content_enums[h] = std::move(e);
    if (ctx.r8.u32 >= 0x80000000u && ctx.r8.u32 < 0x94000000u) PPC_STORE_U32(ctx.r8.u32, items * kXContentDataSize);
    if (ctx.r9.u32 >= 0x80000000u && ctx.r9.u32 < 0x94000000u) PPC_STORE_U32(ctx.r9.u32, h);
    ctx.r3.u32 = 0;
}
// XamContentCreateEx(r3 user, r4 root_name, r5 XCONTENT_DATA*, r6 flags, r7 disposition*, r8 license*,
//   r9 cache_size, r10 content_size, [r1+0x54] overlapped). Mounts root_name: on the package folder.
PPC_FUNC(__imp__XamContentCreateEx) {
    PPC_FUNC_PROLOGUE();
    uint32_t data = ctx.r5.u32, flags = ctx.r6.u32, disp_p = ctx.r7.u32, lic_p = ctx.r8.u32;
    uint32_t ovl = PPC_LOAD_U32(ctx.r1.u32 + 0x54);
    std::string root = content_lower(guest_cstr(base, ctx.r4.u32));
    while (!root.empty() && root.back() == ':') root.pop_back();
    if (data < 0x80000000u || data >= 0x94000000u) { ctx.r3.u32 = 0x57u; return; }
    uint32_t type = PPC_LOAD_U32(data + 4);
    std::string name = content_name(base, data);
    if (root.empty() || name.empty()) { ctx.r3.u32 = 0x7Bu; return; }   // X_ERROR_INVALID_NAME
    { std::lock_guard<std::mutex> lk(g_content_mtx); if (g_content_mounts.count(root)) { ctx.r3.u32 = 0x57u; return; } }
    const std::string pkg = content_type_dir(type) + name, hdr = pkg + ".xcd";
    bool exists = content_exists(pkg);
    uint32_t result = 0, disposition = 0;   // 1 = created, 2 = opened
    switch (flags & 0xF) {
        case 1: if (exists) result = 0xB7u; else disposition = 1; break;                     // CREATE_NEW (ALREADY_EXISTS)
        case 2: if (exists) content_rmtree(pkg); disposition = 1; break;                       // CREATE_ALWAYS
        case 3: if (!exists) result = 3u; else disposition = 2; break;                         // OPEN_EXISTING (PATH_NOT_FOUND)
        case 4: disposition = exists ? 2 : 1; break;                                           // OPEN_ALWAYS
        case 5: if (!exists) result = 3u; else { content_rmtree(pkg); disposition = 1; } break; // TRUNCATE_EXISTING
        default: result = 0x57u; break;
    }
    if (disposition == 1) {
        content_mkdirs(pkg);
        if (FILE* fp = fopen(hdr.c_str(), "wb")) { fwrite(lsw_host(data), 1, kXContentDataSize, fp); fclose(fp); }   // guest layout as-is
        if (!content_exists(pkg)) result = 0x65Bu;
    }
    if (!result && disposition) {
        std::lock_guard<std::mutex> lk(g_content_mtx);
        g_content_mounts[root] = pkg + "/";
    }
    if (disp_p >= 0x80000000u && disp_p < 0x94000000u) PPC_STORE_U32(disp_p, disposition);
    if (!result && lic_p >= 0x80000000u && lic_p < 0x94000000u) PPC_STORE_U32(lic_p, 0);
    dbg_ram("[SAVE] XamContentCreateEx root='%s' type=0x%X name='%s' flags=0x%X ovl=0x%08X -> result=0x%X disposition=%u (%s)\n",
            root.c_str(), type, name.c_str(), flags, ovl, result, disposition, pkg.c_str());
    ctx.r3.u32 = xam_ovl_return(base, ovl, result, disposition);
}
// XamContentDelete(r3 user, r4 XCONTENT_DATA*, r5 overlapped)
PPC_FUNC(__imp__XamContentDelete) {
    PPC_FUNC_PROLOGUE();
    uint32_t data = ctx.r4.u32, result = 0x57u;
    if (data >= 0x80000000u && data < 0x94000000u) {
        std::string pkg = content_type_dir(PPC_LOAD_U32(data + 4)) + content_name(base, data);
        if (content_exists(pkg)) { content_rmtree(pkg); DeleteFileA((pkg + ".xcd").c_str()); DeleteFileA((pkg + ".png").c_str()); result = 0; }
        else result = 2u;   // X_ERROR_FILE_NOT_FOUND
        dbg_ram("[SAVE] XamContentDelete '%s' -> %u\n", pkg.c_str(), result);
    }
    ctx.r3.u32 = xam_ovl_return(base, ctx.r5.u32, result, 0);
}
// XamContentFlush(r3 root_name, r4 overlapped): writes go straight to host files.
PPC_FUNC(__imp__XamContentFlush) {
    PPC_FUNC_PROLOGUE();
    dbg_ram("[SAVE] XamContentFlush '%s'\n", guest_cstr(base, ctx.r3.u32).c_str());
    ctx.r3.u32 = xam_ovl_return(base, ctx.r4.u32, 0, 0);
}
// XamContentGetCreator(r3 user, r4 XCONTENT_DATA*, r5 is_creator*, r6 creator_xuid*, r7 overlapped)
PPC_FUNC(__imp__XamContentGetCreator) {
    PPC_FUNC_PROLOGUE();
    uint32_t data = ctx.r4.u32, is_p = ctx.r5.u32, xuid_p = ctx.r6.u32, result = 0;
    if (is_p < 0x80000000u || is_p >= 0x94000000u || data < 0x80000000u || data >= 0x94000000u) { ctx.r3.u32 = 0x57u; return; }
    uint32_t type = PPC_LOAD_U32(data + 4);
    if (!content_exists(content_type_dir(type) + content_name(base, data))) result = 3u;   // PATH_NOT_FOUND
    else {
        bool save = type == 1;   // saved games are always the user's own
        PPC_STORE_U32(is_p, save ? 1u : 0u);
        if (xuid_p >= 0x80000000u && xuid_p < 0x94000000u) PPC_STORE_U64(xuid_p, save ? lsw_net_user_xuid(0) : 0ull);
    }
    ctx.r3.u32 = xam_ovl_return(base, ctx.r7.u32, result, 0);
}
// Content devices as in Xenia xam_content_device.cc: id 1 = "Dummy HDD" (20 GB, 10 GB free),
// id 2 = read-only ODD; anything else is DEVICE_NOT_CONNECTED (0x48F).
static bool xam_device_known(uint32_t id) { return id == 1 || id == 2; }
// XamContentGetDeviceData(device_id r3, X_CONTENT_DEVICE_DATA* r4): 0x50 bytes —
// id, type, total_bytes u64, free_bytes u64, name u16[28].
PPC_FUNC(__imp__XamContentGetDeviceData) {
    PPC_FUNC_PROLOGUE();
    uint32_t dev = ctx.r3.u32, p = ctx.r4.u32;
    static int n = 0; if (n < 8) { n++; dbg_ram("[XAM] XamContentGetDeviceData dev=0x%X out=0x%08X lr=0x%08X\n", dev, p, (uint32_t)ctx.lr); }
    if (!xam_device_known(dev)) { ctx.r3.u32 = 0x0000048Fu; return; }
    if (p >= 0x80000000u && p < 0x94000000u) {
        const uint64_t GB = 1024ull * 1024ull * 1024ull;
        bool hdd = dev == 1;
        for (uint32_t i = 0; i < 0x50; i += 4) PPC_STORE_U32(p + i, 0);
        PPC_STORE_U32(p + 0, dev);
        PPC_STORE_U32(p + 4, dev);                           // DeviceType HDD = 1, ODD = 2
        PPC_STORE_U64(p + 8, hdd ? 20 * GB : 7 * GB);
        PPC_STORE_U64(p + 16, hdd ? 10 * GB : 0);
        const char* name = hdd ? "Dummy HDD" : "Dummy ODD";
        for (uint32_t i = 0; name[i] && i < 27; ++i) PPC_STORE_U16(p + 24 + i * 2, (uint16_t)name[i]);
    }
    ctx.r3.u32 = 0;
}
// XamContentGetDeviceState(device_id r3, overlapped r4)
PPC_FUNC(__imp__XamContentGetDeviceState) {
    PPC_FUNC_PROLOGUE();
    uint32_t dev = ctx.r3.u32, ovl = ctx.r4.u32;
    static int n = 0; if (n < 8) { n++; dbg_ram("[XAM] XamContentGetDeviceState dev=0x%X ovl=0x%08X lr=0x%08X\n", dev, ovl, (uint32_t)ctx.lr); }
    uint32_t result = xam_device_known(dev) ? 0u : 0x0000048Fu;
    if (ovl >= 0x80000000u && ovl < 0x94000000u) {
        xmsg_complete_overlapped(base, ovl, "XamContentGetDeviceState");
        if (result) { PPC_STORE_U32(ovl + 0, 0x0000065Bu); PPC_STORE_U32(ovl + 24, result); }   // FUNCTION_FAILED + ext error
        ctx.r3.u32 = 0x000003E5u;
        return;
    }
    ctx.r3.u32 = result;
}
PPC_FUNC(__imp__XamContentGetLicenseMask) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
// XamContentGetThumbnail(r3 user, r4 XCONTENT_DATA*, r5 buffer, r6 buffer_size*, r7 overlapped):
// the image stored by XamContentSetThumbnail (<package>.png), size reported even if the buffer is short.
PPC_FUNC(__imp__XamContentGetThumbnail) {
    PPC_FUNC_PROLOGUE();
    uint32_t data = ctx.r4.u32, buf = ctx.r5.u32, size_p = ctx.r6.u32, result = 0;
    if (data < 0x80000000u || data >= 0x94000000u || size_p < 0x80000000u || size_p >= 0x94000000u) { ctx.r3.u32 = 0x57u; return; }
    std::string png = content_type_dir(PPC_LOAD_U32(data + 4)) + content_name(base, data) + ".png";
    std::vector<uint8_t> img;
    if (FILE* fp = fopen(png.c_str(), "rb")) {
        fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
        if (n > 0 && n < (1 << 20)) { img.resize(size_t(n)); if (fread(img.data(), 1, img.size(), fp) != img.size()) img.clear(); }
        fclose(fp);
    }
    if (img.empty()) result = 2u;   // X_ERROR_FILE_NOT_FOUND
    else {
        uint32_t cap = PPC_LOAD_U32(size_p);
        PPC_STORE_U32(size_p, uint32_t(img.size()));
        if (buf >= 0x80000000u && buf < 0x94000000u && cap >= img.size()) memcpy(base + buf, img.data(), img.size());
        else if (buf) result = 0x7Au;   // ERROR_INSUFFICIENT_BUFFER
    }
    ctx.r3.u32 = xam_ovl_return(base, ctx.r7.u32, result, 0);
}
PPC_FUNC(__imp__XamContentInstall) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
// XamContentSetThumbnail(r3 user, r4 XCONTENT_DATA*, r5 image, r6 image_size, r7 overlapped)
PPC_FUNC(__imp__XamContentSetThumbnail) {
    PPC_FUNC_PROLOGUE();
    uint32_t data = ctx.r4.u32, img = ctx.r5.u32, n = ctx.r6.u32, result = 0x57u;
    if (data >= 0x80000000u && data < 0x94000000u && img >= 0x80000000u && img < 0x94000000u && n && n < (1u << 20)) {
        std::string pkg = content_type_dir(PPC_LOAD_U32(data + 4)) + content_name(base, data);
        if (!content_exists(pkg)) result = 3u;
        else if (FILE* fp = fopen((pkg + ".png").c_str(), "wb")) { fwrite(lsw_host(img), 1, n, fp); fclose(fp); result = 0; }
    }
    ctx.r3.u32 = xam_ovl_return(base, ctx.r7.u32, result, 0);
}
PPC_FUNC(__imp__XamParseGamerTileKey) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamReadTileToTexture) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamUserCreateAchievementEnumerator) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamUserCreateStatsEnumerator) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamWriteGamerTile) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__DbgBreakPoint) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__FscGetCacheElementCount) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__FscSetCacheElementCount) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeDelayExecutionThread) {
    PPC_FUNC_PROLOGUE();
    // Cooperative delay: hand the turn to other guest threads (deterministic) instead of a host
    // yield/Sleep (host-timed → build-fragile non-determinism). The guest uses this to let workers
    // make progress; the round-robin already gives them turns. (Switch: real sleep on real cores.)
    // DIAG (LSWTCS_DELAYLOG=1): guest sleeps per caller (lr) every 5 s as [DELAY]: count, requested ms, real ms.
    static const bool delaylog = [] { const char* e = getenv("LSWTCS_DELAYLOG"); return e && e[0] == '1'; }();
    const auto d0 = delaylog ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    uint32_t want_ms = 0;
    if (gil_on() && blockwait_on()) {
        uint32_t ms = guest_timeout_ms(base, ctx.r5.u32, 1u);
        want_ms = ms;
        if (ms == 0) sched_yield_turn();
        else { GilYield y; Sleep(std::min<uint32_t>(ms, 1000u)); }
    } else if (gil_on()) sched_yield_turn();
    else { GilYield y; std::this_thread::yield(); }
    if (delaylog) {
        struct Acc { uint64_t n = 0, want = 0; double real = 0; };
        static std::mutex m;
        static std::unordered_map<uint32_t, Acc> acc;
        static auto t0 = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lk(m);
        // Through the Sleep wrapper sub_82538950 (frame 112, lr saved at +104) key by the wrapper's caller.
        uint32_t lr = uint32_t(ctx.lr);
        if (lr >= 0x82538950u && lr < 0x82538A00u) lr = PPC_LOAD_U32(ctx.r1.u32 + 104);
        Acc& a = acc[lr];
        ++a.n; a.want += want_ms; a.real += std::chrono::duration<double, std::milli>(now - d0).count();
        if (now - t0 > std::chrono::seconds(5)) {
            t0 = now;
            char b[1024]; int k = snprintf(b, sizeof b, "[DELAY] 5 s:");
            for (auto& [l, x] : acc)
                if (k < 960) k += snprintf(b + k, sizeof b - k, " lr=%08X n=%llu want=%llums real=%.0fms;", l,
                                           (unsigned long long)x.n, (unsigned long long)x.want, x.real);
            dbg_ram("%s\n", b);
            acc.clear();
        }
    }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__MmQueryAllocationSize) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__MmSetAddressProtect) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__NtFlushBuffersFile) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__NtPulseEvent) {
    PPC_FUNC_PROLOGUE();
    HANDLE h = kobj_get(ctx.r3.u32);
    if (h) PulseEvent(h);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__NtSignalAndWaitForSingleObjectEx) {
    PPC_FUNC_PROLOGUE();
    // r3=signal_handle, r4=wait_handle, r7=*timeout
    // Switch: atomically signal + wait is nn::os::SignalEvent + WaitEvent
    HANDLE sh = kobj_get(ctx.r3.u32);
    HANDLE wh = kobj_get(ctx.r4.u32);
    if (sh) SetEvent(sh);
    if (wh) {
        DWORD ms = INFINITE;
        if (ctx.r7.u32 >= 0x80000000u && ctx.r7.u32 < 0x94000000u) {
            int64_t t = (int64_t)PPC_LOAD_U64(ctx.r7.u32);
            if (t == 0) ms = 0;
            else if (t < 0) { uint64_t rel = (uint64_t)(-t); ms = (DWORD)(rel / 10000u); if (!ms) ms = 1; }
        }
        WaitForSingleObject(wh, ms);
    }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__ObOpenObjectByName) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__RtlRaiseException) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
// XGetGameRegion: 0 is not a real region. XC_GAME_REGION_NA = 0x00FF ("region free"
// per Xenia default is 0xFFFF; NA disc = 0x00FF). Region can select NTSC/PAL assets.
PPC_FUNC(__imp__XGetGameRegion) {
    PPC_FUNC_PROLOGUE();
    static int n = 0; if (n < 4) { n++; dbg_ram("[XAM] XGetGameRegion -> 0x00FF (NA)\n"); }
    ctx.r3.u32 = 0x00FFu;
}
// XamContentGetDeviceName(device_id r3, wchar buffer r4, capacity in chars r5)
PPC_FUNC(__imp__XamContentGetDeviceName) {
    PPC_FUNC_PROLOGUE();
    uint32_t dev = ctx.r3.u32, p = ctx.r4.u32, cap = ctx.r5.u32;
    static int n = 0; if (n < 8) { n++; dbg_ram("[XAM] XamContentGetDeviceName dev=0x%X buf=0x%08X cap=%u lr=0x%08X\n", dev, p, cap, (uint32_t)ctx.lr); }
    if (!xam_device_known(dev)) { ctx.r3.u32 = 0x0000048Fu; return; }
    const char* name = dev == 1 ? "Dummy HDD" : "Dummy ODD";
    uint32_t len = (uint32_t)strlen(name);
    if (cap < len + 1) { ctx.r3.u32 = 0x0000007Au; return; }   // ERROR_INSUFFICIENT_BUFFER
    if (p >= 0x80000000u && p < 0x94000000u)
        for (uint32_t i = 0; i <= len; ++i) PPC_STORE_U16(p + i * 2, (uint16_t)name[i]);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XamContentLaunchImage) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamContentResolve) {
    PPC_FUNC_PROLOGUE();
    // Return ERROR_PATH_NOT_FOUND so callers fall through to direct disc-path logic.
    // Returning 0 (success) with an unfilled buffer causes stale stack data to be
    // used as the resolved path, which breaks subsequent NtOpenFile calls.
    ctx.r3.u32 = 0x80070003u;  // HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)
}
// XamEnumerate(hEnum r3, flags r4, buffer r5, cbBuffer r6, pcItems r7, ovl r8).
// Old stub returned 0 (success) with NOTHING written — the caller reads a garbage item
// count / item data. Report "no more files" properly: *pcItems=0, ret ERROR_NO_MORE_FILES.
PPC_FUNC(__imp__XamEnumerate) {
    PPC_FUNC_PROLOGUE();
    static int n = 0; if (n < 12) { n++;
        dbg_ram("[XAM] XamEnumerate hEnum=0x%X flags=0x%X buf=0x%08X cb=%u pcItems=0x%08X ovl=0x%08X\n",
                ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32); }
    { static uint64_t calls = 0; if ((++calls % 600) == 0) dbg_ram("[XAM] XamEnumerate call #%llu hEnum=0x%X\n", (unsigned long long)calls, ctx.r3.u32); }
    // Content enumerators (XamContentCreateEnumerator): next batch of XCONTENT_DATA records.
    auto ce = g_content_enums.find(ctx.r3.u32);
    if (ce != g_content_enums.end()) {
        XContentEnum& e = ce->second;
        uint32_t buf = ctx.r5.u32, cb = ctx.r6.u32, n = 0;
        if (buf >= 0x80000000u && buf < 0x94000000u)
            while (e.pos < e.items.size() && n < e.per && (n + 1) * kXContentDataSize <= cb) {
                memcpy(lsw_host(buf + n * kXContentDataSize), e.items[e.pos].data(), kXContentDataSize);
                ++n; ++e.pos;
            }
        uint32_t result = n ? 0u : 0x12u;   // ERROR_NO_MORE_FILES
        dbg_ram("[SAVE] XamEnumerate content handle=0x%08X -> %u items (result %u)\n", ctx.r3.u32, n, result);
        if (ctx.r7.u32 >= 0x80000000u && ctx.r7.u32 < 0x94000000u) PPC_STORE_U32(ctx.r7.u32, n);
        if (ctx.r8.u32 >= 0x80000000u && ctx.r8.u32 < 0x94000000u) {
            xam_ovl_complete(base, ctx.r8.u32, result, n);
            ctx.r3.u32 = 0x000003E5u;   // IO_PENDING (result in the overlapped, as before)
            return;
        }
        ctx.r3.u32 = result;
        return;
    }
    if (ctx.r7.u32 >= 0x80000000u && ctx.r7.u32 < 0x94000000u) PPC_STORE_U32(ctx.r7.u32, 0);
    if (ctx.r8.u32 >= 0x80000000u && ctx.r8.u32 < 0x94000000u) {
        // Async: the result goes in the overlapped (InternalLow), the call returns IO_PENDING.
        xmsg_complete_overlapped(base, ctx.r8.u32, "XamEnumerate");
        PPC_STORE_U32(ctx.r8.u32 + 0, 0x00000012u);   // ERROR_NO_MORE_FILES
        ctx.r3.u32 = 0x000003E5u;                      // ERROR_IO_PENDING
        return;
    }
    ctx.r3.u32 = 0x00000012u;  // ERROR_NO_MORE_FILES
}
PPC_FUNC(__imp__XamInputGetCapabilities) {
    PPC_FUNC_PROLOGUE();
    // r3=user_index, r4=flags, r5=X_INPUT_CAPABILITIES*. Report a connected gamepad
    // for user 0 (so the game treats the pad as present) and zero the struct.
    if (ctx.r3.u32 != 0) { ctx.r3.u32 = 0x0000048Fu; return; }   // DEVICE_NOT_CONNECTED
    uint32_t p = ctx.r5.u32;
    if (p) { for (int i = 0; i < 20; i += 4) PPC_STORE_U32(p + i, 0);
             PPC_STORE_U8(p + 0, 1);   // type = XINPUT_DEVTYPE_GAMEPAD
             PPC_STORE_U8(p + 1, 1); } // sub_type = XINPUT_DEVSUBTYPE_GAMEPAD
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XamInputGetKeystrokeEx) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0x000010DDu; } // ERROR_EMPTY (no key)
// ── Host input -> guest XamInputGetState ─────────────────────────────────────────────────────
// X_INPUT_STATE on the 360 has the same layout and button bits as PC XINPUT_STATE
// (packet u32, buttons u16, LT/RT u8, LX/LY/RX/RY s16), stored big-endian. Sources, OR'd together:
//   1. a real XInput controller (xinput1_4.dll, loaded dynamically; LSWTCS_NOPAD=1 ignores it)
//   2. keyboard while the game window has focus: Enter=Start, Esc=Back, Space/Z=A, X=B, C=X,
//      V=Y, arrows=D-pad, WASD=left stick, Q/E=shoulders, R/F=triggers
//   3. LSWTCS_AUTOSTART=1: periodic Start/A pulses (unattended runs)
//   4. DIAG: file "press_now" in the working dir -> whitespace-separated button names
//      (start back a b x y up down left right lb rb, or "wait"), each held 8 polls then released 8
struct LswPad { uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; };
extern "C" void lsw_capture_request(const char* why);   // main.cpp: screenshot + RT dump + ft ring + guest memory snapshot
static bool lsw_host_pad(LswPad& out) {
    typedef DWORD (WINAPI *PFN_XIGS)(DWORD, void*);
    static PFN_XIGS xigs = nullptr; static int tried = 0;
    static int nopad = -1; if (nopad < 0) { const char* e = getenv("LSWTCS_NOPAD"); nopad = (e && e[0] == '1') ? 1 : 0; }
    if (nopad) return false;
    if (!tried) { tried = 1;
        HMODULE m = LoadLibraryA("xinput1_4.dll"); if (!m) m = LoadLibraryA("xinput9_1_0.dll");
        if (m) xigs = (PFN_XIGS)GetProcAddress(m, "XInputGetState"); }
    if (!xigs) return false;
    struct { DWORD packet; WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; } st{};
    // Poll the connected slot only; empty slots are re-probed once a second (XInputGetState on a
    // disconnected slot is a slow driver call: four of them per input poll showed in the profile).
    static int slot = -1; static uint64_t next_probe = 0;
    if (slot >= 0) {
        if (xigs(DWORD(slot), &st) == 0) { out = {st.buttons, st.lt, st.rt, st.lx, st.ly, st.rx, st.ry}; return true; }
        slot = -1;
    }
    uint64_t now = GetTickCount64();
    if (now < next_probe) return false;
    next_probe = now + 1000;
    for (DWORD i = 0; i < 4; ++i)
        if (xigs(i, &st) == 0) { slot = int(i); out = {st.buttons, st.lt, st.rt, st.lx, st.ly, st.rx, st.ry}; return true; }
    return false;
}
static void lsw_keyboard_pad(LswPad& p) {
    HWND fg = GetForegroundWindow(); DWORD pid = 0;
    if (!fg) return;
    GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) return;
    auto k = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    if (k(VK_UP)) p.buttons |= 0x0001;   if (k(VK_DOWN)) p.buttons |= 0x0002;
    if (k(VK_LEFT)) p.buttons |= 0x0004; if (k(VK_RIGHT)) p.buttons |= 0x0008;
    if (k(VK_RETURN)) p.buttons |= 0x0010; if (k(VK_ESCAPE)) p.buttons |= 0x0020;
    if (k('Q')) p.buttons |= 0x0100; if (k('E')) p.buttons |= 0x0200;
    if (k(VK_SPACE) || k('Z')) p.buttons |= 0x1000; if (k('X')) p.buttons |= 0x2000;
    if (k('C')) p.buttons |= 0x4000; if (k('V')) p.buttons |= 0x8000;
    if (k('R')) p.lt = 255; if (k('F')) p.rt = 255;
    if (k('A')) p.lx = -32767; if (k('D')) p.lx = 32767;
    if (k('W')) p.ly = 32767;  if (k('S')) p.ly = -32767;
}
PPC_FUNC(__imp__XamInputGetState) {
    PPC_FUNC_PROLOGUE();
    static std::atomic<uint32_t> calls{0};
    uint32_t n = ++calls;
    if (ctx.r3.u32 != 0) { ctx.r3.u32 = 0x0000048Fu; return; }   // only player 0 connected
    uint32_t p = ctx.r5.u32;
    LswPad pad{};
    lsw_host_pad(pad);
    lsw_keyboard_pad(pad);
    { static int at = -1; if (at < 0) { const char* e = getenv("LSWTCS_AUTOSTART_AT"); at = e ? atoi(e) : 0; }
      if (at > 0 && n >= (uint32_t)at && n < (uint32_t)at + 6) pad.buttons |= 0x0010; }   // one Start press
    {   // DIAG: press_now script. Tokens: buttons (above) or left-stick directions n s e w ne nw se sw,
        // each optionally ":N" = held for N input polls (default 8), then released for 8.
        struct Press { uint16_t buttons; int16_t lx, ly; uint32_t hold; };
        static std::vector<Press> q; static uint32_t qpos = 0, qtick = 0;
        if (q.empty() && LSW_TRIGGER_DUE() && LSW_TRIGGER_FILE("press_now")) {
            FILE* f = fopen("press_now", "rb"); char w[32];
            static const struct { const char* name; uint16_t bit; int16_t lx, ly; } kB[] = {
                {"up",0x0001,0,0},{"down",0x0002,0,0},{"left",0x0004,0,0},{"right",0x0008,0,0},{"start",0x0010,0,0},{"back",0x0020,0,0},
                {"lb",0x0100,0,0},{"rb",0x0200,0,0},{"a",0x1000,0,0},{"b",0x2000,0,0},{"x",0x4000,0,0},{"y",0x8000,0,0},{"wait",0,0,0},
                {"n",0,0,32767},{"s",0,0,-32767},{"e",0,32767,0},{"w",0,-32767,0},
                {"ne",0,23170,23170},{"nw",0,-23170,23170},{"se",0,23170,-23170},{"sw",0,-23170,-23170}};
            if (f) {
                while (fscanf(f, "%31s", w) == 1) {
                    uint32_t hold = 8; if (char* c = strchr(w, ':')) { *c = 0; hold = (uint32_t)std::max(1, atoi(c + 1)); }
                    if (!_stricmp(w, "capture")) { lsw_capture_request("press_now"); continue; }   // = the Switch ZL+ZR+R-stick combo
                    for (auto& b : kB) if (!_stricmp(w, b.name)) q.push_back({b.bit, b.lx, b.ly, hold});
                }
                fclose(f);
            }
            DeleteFileA("press_now"); qpos = 0; qtick = 0;
            dbg_ram("[PRESS] queued %u presses\n", (unsigned)q.size()); printf("[PRESS] queued %u presses\n", (unsigned)q.size()); fflush(stdout);
        }
        if (!q.empty()) {
            const Press& pr = q[qpos];
            if (qtick < pr.hold) { pad.buttons |= pr.buttons; if (pr.lx || pr.ly) { pad.lx = pr.lx; pad.ly = pr.ly; } }
            if (++qtick >= pr.hold + 8) { qtick = 0; if (++qpos >= q.size()) { q.clear(); qpos = 0; } }
        }
    }
    static int s_auto = -1; if (s_auto < 0) s_auto = getenv("LSWTCS_AUTOSTART") ? 1 : 0;
    if (s_auto) {
        const uint32_t WARM = 300, PERIOD = 120, WIDTH = 6;
        if (n > WARM) { uint32_t ph = (n - WARM) % PERIOD;
            if (ph < WIDTH) pad.buttons |= ((n - WARM) / PERIOD) & 1 ? 0x1000 : 0x0010; }
    }
    // Packet number must change when the state changes; bump it whenever anything differs.
    static LswPad last{}; static uint32_t packet = 1;
    if (memcmp(&pad, &last, sizeof(pad)) != 0) { ++packet; last = pad; }
    if (p) {
        PPC_STORE_U32(p + 0, packet);
        PPC_STORE_U32(p + 4, ((uint32_t)pad.buttons << 16) | ((uint32_t)pad.lt << 8) | pad.rt);
        PPC_STORE_U32(p + 8, ((uint32_t)(uint16_t)pad.lx << 16) | (uint16_t)pad.ly);
        PPC_STORE_U32(p + 12, ((uint32_t)(uint16_t)pad.rx << 16) | (uint16_t)pad.ry);
    }
    static uint16_t lastb = 0;
    if (pad.buttons != lastb) { static int bl = 0; if (bl++ < 200) dbg_ram("[XInput] buttons=0x%04X call#%u\n", pad.buttons, n); lastb = pad.buttons; }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XamInputSetState) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
// RtlTimeFieldsToTime(PTIME_FIELDS r3, PLARGE_INTEGER out r4) -> BOOLEAN (inverse of the above).
PPC_FUNC(__imp__RtlTimeFieldsToTime) {
    PPC_FUNC_PROLOGUE();
    uint32_t in = ctx.r3.u32, out = ctx.r4.u32;
    ctx.r3.u32 = 0;
    if (in < 0x80000000u || in >= 0xC0000000u || out < 0x80000000u || out >= 0xC0000000u) return;
    SYSTEMTIME st{};
    st.wYear = PPC_LOAD_U16(in + 0); st.wMonth = PPC_LOAD_U16(in + 2); st.wDay = PPC_LOAD_U16(in + 4);
    st.wHour = PPC_LOAD_U16(in + 6); st.wMinute = PPC_LOAD_U16(in + 8); st.wSecond = PPC_LOAD_U16(in + 10);
    st.wMilliseconds = PPC_LOAD_U16(in + 12);
    FILETIME ft;
    if (!SystemTimeToFileTime(&st, &ft)) return;
    PPC_STORE_U64(out, (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
    ctx.r3.u32 = 1;
}
PPC_FUNC(__imp__XamGetExecutionId) {
    PPC_FUNC_PROLOGUE();
    static int n = 0; if (n < 4) { n++; dbg_ram("[XAM] XamGetExecutionId out*=0x%08X (null-filled)\n", ctx.r3.u32); }
    if (ctx.r3.u32 >= 0x80000000u && ctx.r3.u32 < 0x94000000u) PPC_STORE_U32(ctx.r3.u32, 0);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XamShowAchievementsUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
// XamShowDeviceSelectorUI(user r3, contentType r4, flags r5, bytesRequested r6,
// pDeviceID r7, pOverlapped r8). The storage-device blade: titles call this at boot
// (save-game check) and WAIT on the overlapped. Write device id 1 + complete the ovl.
// Xenia xeXamDispatchHeadless: XN_SYS_UI 1, run, complete the overlapped with the result,
// XN_SYS_UI 0 after 100 ms. Returns ERROR_IO_PENDING when an overlapped was given.
static uint32_t xam_dispatch_headless(uint8_t* base, uint32_t ovl, uint32_t result, const char* who) {
    if (notify_old()) { xmsg_complete_overlapped(base, ovl, who); return 0; }
    notify_broadcast(0x00000009u, 1);
    xmsg_complete_overlapped(base, ovl, who);
    if (ovl >= 0x80000000u && ovl < 0x94000000u) PPC_STORE_U32(ovl + 0, result);
    notify_broadcast(0x00000009u, 0, 100);
    return (ovl >= 0x80000000u && ovl < 0x94000000u) ? 0x000003E5u : result;   // ERROR_IO_PENDING
}
PPC_FUNC(__imp__XamShowDeviceSelectorUI) {
    PPC_FUNC_PROLOGUE();
    static int n = 0; if (n < 8) { n++;
        dbg_ram("[XAM] XamShowDeviceSelectorUI user=0x%X type=0x%X flags=0x%X bytes=0x%llX dev*=0x%08X ovl=0x%08X lr=0x%08X\n",
                ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u64, ctx.r7.u32, ctx.r8.u32, (uint32_t)ctx.lr); }
    if (ctx.r7.u32 >= 0x80000000u && ctx.r7.u32 < 0x94000000u) PPC_STORE_U32(ctx.r7.u32, 1);   // HDD
    ctx.r3.u32 = xam_dispatch_headless(base, ctx.r8.u32, 0, "XamShowDeviceSelectorUI");
}
PPC_FUNC(__imp__XamShowFriendsUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowGamerCardUIForXUID) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowKeyboardUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowMarketplaceUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowMessageBoxUI) {
    PPC_FUNC_PROLOGUE();
    static int n = 0; if (n < 8) { n++;
        dbg_ram("[XAM] XamShowMessageBoxUI r3=0x%X r4=0x%08X r5=0x%08X r6=0x%X r7=0x%08X r8=0x%X r9=0x%X r10=0x%08X\n",
                ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, ctx.r9.u32, ctx.r10.u32); }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__XamShowMessagesUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowPlayerReviewUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowPlayersUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowQuickChatUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowSigninUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowSigninUIp) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowVoiceMailUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XexGetModuleSection) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XexLoadImage) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XexUnloadImage) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XexUnloadImageAndExitThread) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeBugCheckEx) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeQueryBasePriorityThread) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__NtQueueApcThread) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__NtSuspendThread) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__ObLookupThreadByThreadId) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__ObOpenObjectByPointer) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__Refresh) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__RtlCompareMemory) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__RtlCompareMemoryUlong) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__RtlFillMemoryUlong) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__VdQuerySystemCommandBuffer) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__VdSetSystemCommandBuffer) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XGetAVPack) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamLoaderLaunchTitle) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowDirtyDiscErrorUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowFriendRequestUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowGameInviteUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowMessageBoxUIEx) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__XamShowMessageComposeUI) { PPC_FUNC_PROLOGUE(); LSW_XSTUB_LOG(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__sprintf) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeEnterCriticalRegion) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KiApcNormalRoutineNop) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__VdCallGraphicsNotificationRoutines) {
    PPC_FUNC_PROLOGUE();
    dbg_ram("[Vd] VdCallGraphicsNotificationRoutines r3=0x%08X r4=0x%08X\n", ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__VdEnableDisableClockGating) {
    PPC_FUNC_PROLOGUE();
    dbg_ram("[Vd] VdEnableDisableClockGating r3=0x%08X\n", ctx.r3.u32);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__VdEnableRingBufferRPtrWriteBack) {
    PPC_FUNC_PROLOGUE();
    // r3 = writeback ptr (game polls this address for GPU read-pointer updates)
    // r4 = log2(block_size), usually 6 → block_size = 64 dwords
    g_rb_rptr_writeback   = ctx.r3.u32;
    g_rb_rptr_block_log2  = ctx.r4.u32;
    dbg_ram("[Vd] VdEnableRingBufferRPtrWriteBack wb_ptr=0x%08X block_log2=%u\n",
           ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__VdGetCurrentDisplayGamma) {
    PPC_FUNC_PROLOGUE();
    // r3 = *type_ptr  (1=sRGB, 2=BT.709/HDTV, 3=power)
    // r4 = *power_ptr (float, only used for type 3)
    // Xenia: type=2 (BT.709), power=2.22222233f
    if (ctx.r3.u32) PPC_STORE_U32(ctx.r3.u32, 2);
    if (ctx.r4.u32) {
        float pwr = 2.22222233f;
        uint32_t pwr_bits; memcpy(&pwr_bits, &pwr, 4);
        PPC_STORE_U32(ctx.r4.u32, pwr_bits);
    }
    dbg_ram("[Vd] VdGetCurrentDisplayGamma -> type=2 power=2.222\n");
}
PPC_FUNC(__imp__VdGetCurrentDisplayInformation) {
    PPC_FUNC_PROLOGUE();
    // r3 = pointer to X_DISPLAY_INFO (0x58 bytes, mixed big-endian)
    // Layout matches Xenia's xboxkrnl_video.cc VdGetCurrentDisplayInformation_entry
    uint32_t ptr = ctx.r3.u32;
    if (!ptr) return;
    memset(lsw_host(ptr), 0, 0x58);
    // front_buffer_width/height (be<uint16_t> at +0, +2)
    PPC_STORE_U16(ptr + 0x00, 1280);
    PPC_STORE_U16(ptr + 0x02, 720);
    // scaler_parameters at +8: X_D3DPRIVATE_SCALER_PARAMETERS (0x38 bytes)
    //   scaler_source_rect (X_D3DPRIVATE_RECT, 4x uint32 be): x1,y1,x2,y2
    PPC_STORE_U32(ptr + 0x08 +  0, 0);     // x1
    PPC_STORE_U32(ptr + 0x08 +  4, 0);     // y1
    PPC_STORE_U32(ptr + 0x08 +  8, 1280);  // x2
    PPC_STORE_U32(ptr + 0x08 + 12, 720);   // y2
    //   scaled_output_width/height at +0x10, +0x14
    PPC_STORE_U32(ptr + 0x18, 1280);
    PPC_STORE_U32(ptr + 0x1C, 720);
    //   vertical_filter_type at +0x20, horizontal_filter_type at +0x30
    PPC_STORE_U32(ptr + 0x20, 1);
    PPC_STORE_U32(ptr + 0x30, 1);
    // overscan (be<uint16_t> at +0x40..+0x46)
    PPC_STORE_U16(ptr + 0x40, 320);   // overscan_left
    PPC_STORE_U16(ptr + 0x42, 180);   // overscan_top
    PPC_STORE_U16(ptr + 0x44, 320);   // overscan_right
    PPC_STORE_U16(ptr + 0x46, 180);   // overscan_bottom
    PPC_STORE_U16(ptr + 0x48, 1280);  // display_width
    PPC_STORE_U16(ptr + 0x4A, 720);   // display_height
    { float rf = 60.0f; uint32_t b; memcpy(&b, &rf, 4); PPC_STORE_U32(ptr + 0x4C, b); }  // refresh_rate
    PPC_STORE_U32(ptr + 0x50, 0);     // display_interlaced = false
    PPC_STORE_U16(ptr + 0x56, 1280);  // actual_display_width
    dbg_ram("[Vd] VdGetCurrentDisplayInformation -> 1280x720\n");
}
PPC_FUNC(__imp__VdGetSystemCommandBuffer) {
    PPC_FUNC_PROLOGUE();
    // r3 = ptr to be filled with system command buffer base (slot 0)
    // r4 = ptr to be filled with system command buffer token (slot 1)
    // Xenia writes 0xBEEF0000 / 0xBEEF0001 as sentinel values.
    // These are passed through to VdSwap as unk3/unk4 (r6/r7) — we don't use them.
    static bool logged = false;
    if (!logged) {
        dbg_ram("[Vd] VdGetSystemCommandBuffer r3=0x%08X r4=0x%08X\n",
               ctx.r3.u32, ctx.r4.u32);
        logged = true;
    }
    if (ctx.r3.u32 >= 0x80000000u && ctx.r3.u32 < 0x94000000u) {
        memset(lsw_host(ctx.r3.u32), 0, 0x94);        // zero 0x94 bytes like Xenia
        PPC_STORE_U32(ctx.r3.u32, 0xBEEF0000u);
    }
    if (ctx.r4.u32 >= 0x80000000u && ctx.r4.u32 < 0x94000000u)
        PPC_STORE_U32(ctx.r4.u32, 0xBEEF0001u);
}
PPC_FUNC(__imp__VdInitializeEngines) {
    PPC_FUNC_PROLOGUE();
    dbg_ram("[Vd] VdInitializeEngines r3=0x%08X r4=0x%08X r5=0x%08X r6=0x%08X\n",
           ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
    ctx.r3.u32 = 1;  // Xenia returns 1
}
PPC_FUNC(__imp__VdInitializeRingBuffer) {
    PPC_FUNC_PROLOGUE();
    // r3 = ring buffer physical base address (from MmAllocatePhysicalMemory)
    // r4 = log2(size_in_dwords), so size = (1<<r4)*4 bytes
    g_rb_base = ctx.r3.u32;
    g_rb_size = 1u << (ctx.r4.u32 + 3);   // Xenia InitializeRingBuffer: size_bytes = 1 << (size_log2 + 3) (was <<2: half the ring)
    dbg_ram("[Vd] VdInitializeRingBuffer base=0x%08X log2=%u size=0x%X bytes\n",
           g_rb_base, ctx.r4.u32, g_rb_size);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__VdInitializeScalerCommandBuffer) {
    PPC_FUNC_PROLOGUE();
    // r3-r10 = args 1-8; args 9-12 passed on stack at SP+84,92,100,108 (observed in recomp.346)
    //   SP+100 = dest_ptr  (buffer to fill with NOP PM4 packets)
    //   SP+108 = dest_count (number of dwords to fill)
    // Xenia: fill dest[0..dest_count-1] with 0x80000000 (TYPE-2 NOP), return dest_count.
    uint32_t dest_ptr   = PPC_LOAD_U32(ctx.r1.u32 + 100);
    uint32_t dest_count = PPC_LOAD_U32(ctx.r1.u32 + 108);
    if (dest_ptr && dest_count && dest_count < 0x10000) {
        for (uint32_t i = 0; i < dest_count; i++)
            PPC_STORE_U32(dest_ptr + i * 4, 0x80000000u);
    }
    dbg_ram("[Vd] VdInitializeScalerCommandBuffer dest=0x%08X count=%u\n",
           dest_ptr, dest_count);
    ctx.r3.u32 = dest_count;
}
PPC_FUNC(__imp__VdIsHSIOTrainingSucceeded) {
    PPC_FUNC_PROLOGUE();
    // Return 0 (training NOT done) so the init code sets *(0x82FE0E00)=1,
    // which unblocks AEEB0's ring buffer submission path.
    // Returning 1 (done) sets the flag to 0 and permanently blocks AEEB0.
    dbg_ram("[Vd] VdIsHSIOTrainingSucceeded -> 0\n");
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__VdPersistDisplay) {
    PPC_FUNC_PROLOGUE();
    // r3 = unk0, r4 = *unk1_ptr (output: physical memory addr for MmFreePhysicalMemory)
    // Xenia: allocs 64 bytes of physical memory, writes address to *r4, returns 1
    if (ctx.r4.u32) {
        uint32_t phys = g_phys_alloc(64);
        if (phys) PPC_STORE_U32(ctx.r4.u32, phys);
    }
    dbg_ram("[Vd] VdPersistDisplay -> 1\n");
    ctx.r3.u32 = 1;
}
PPC_FUNC(__imp__VdQueryVideoFlags) {
    PPC_FUNC_PROLOGUE();
    // bit 0: is_widescreen, bit 1: hidef (>= 1280), bit 2: full-hidef (>= 1920)
    // 1280x720 widescreen => bits 0+1 = 3
    ctx.r3.u32 = 3;
}
PPC_FUNC(__imp__VdQueryVideoMode) {
    PPC_FUNC_PROLOGUE();
    // r3 = pointer to X_VIDEO_MODE (48 bytes, all big-endian)
    uint32_t ptr = ctx.r3.u32;
    if (!ptr) return;
    memset(lsw_host(ptr), 0, 48);
    PPC_STORE_U32(ptr +  0, 1280);   // display_width
    PPC_STORE_U32(ptr +  4, 720);    // display_height
    PPC_STORE_U32(ptr +  8, 0);      // is_interlaced
    PPC_STORE_U32(ptr + 12, 1);      // is_widescreen
    PPC_STORE_U32(ptr + 16, 1);      // is_hi_def (width >= 0x500)
    { float rf = 60.0f; uint32_t b; memcpy(&b, &rf, 4); PPC_STORE_U32(ptr + 20, b); }  // refresh_rate
    PPC_STORE_U32(ptr + 24, 1);      // video_standard = NTSCM
    PPC_STORE_U32(ptr + 28, 0x8A);   // pixel_rate
    PPC_STORE_U32(ptr + 32, 1);      // widescreen_flag
    dbg_ram("[Vd] VdQueryVideoMode -> 1280x720 widescreen 60Hz\n");
}
PPC_FUNC(__imp__VdRetrainEDRAM) {
    PPC_FUNC_PROLOGUE();
    static bool logged = false;
    if (!logged) { dbg_ram("[Vd] VdRetrainEDRAM (first call)\n"); logged = true; }
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__VdSetDisplayMode) {
    PPC_FUNC_PROLOGUE();
    dbg_ram("[Vd] VdSetDisplayMode r3=0x%08X r4=0x%08X r5=0x%08X r6=0x%08X r7=0x%08X\n",
           ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__VdSetGraphicsInterruptCallback) {
    PPC_FUNC_PROLOGUE();
    // r3 = callback function address (PPC code), r4 = user_data
    g_gfx_interrupt_callback = ctx.r3.u32;
    g_gfx_interrupt_data     = ctx.r4.u32;
    dbg_ram("[Vd] VdSetGraphicsInterruptCallback callback=0x%08X data=0x%08X\n",
           ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__VdSetSystemCommandBufferGpuIdentifierAddress) {
    PPC_FUNC_PROLOGUE();
    dbg_ram("[Vd] VdSetSystemCommandBufferGpuIdentifierAddress r3=0x%08X\n", ctx.r3.u32);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__VdShutdownEngines) {
    PPC_FUNC_PROLOGUE();
    dbg_ram("[Vd] VdShutdownEngines\n");
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__KeLeaveCriticalRegion) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeLockL2) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__KeUnlockL2) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__NtQueryDirectoryFile) {
    PPC_FUNC_PROLOGUE();
    // STATUS_NO_MORE_FILES = 0x80000006: tells caller there are no directory entries.
    // Returning STATUS_SUCCESS (0) causes an infinite loop since the caller re-queries
    // expecting more entries; STATUS_NO_MORE_FILES terminates the enumeration.
    ctx.r3.u32 = 0x80000006u;
}
PPC_FUNC(__imp__NtReadFileScatter) {
    PPC_FUNC_PROLOGUE();
    // NtReadFileScatter(FileHandle r3, Event r4, ApcRoutine r5, ApcContext r6, IoStatus r7,
    //   SegmentArray r8, Length r9, ByteOffset r10, Key). If the game streams GAME.DAT through
    // this and we return 0 without filling segments, NO asset data loads → no menu content.
    static std::atomic<uint32_t> n{0}; uint32_t c = ++n;
    if (c <= 24) dbg_ram("[NtReadFileScatter] call#%u handle=0x%08X seg=0x%08X len=%u iosb=0x%08X\n",
                          c, ctx.r3.u32, ctx.r8.u32, ctx.r9.u32, ctx.r7.u32);
    ctx.r3.u32 = 0;
}
PPC_FUNC(__imp__ObCreateSymbolicLink) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }
PPC_FUNC(__imp__ObDeleteSymbolicLink) { PPC_FUNC_PROLOGUE(); ctx.r3.u32 = 0; }

// ── Network multiplayer + Switch-account identity (LSWTCS_NET, LSWTCS_SWITCHID) ──
#include "lsw_net.inc"
