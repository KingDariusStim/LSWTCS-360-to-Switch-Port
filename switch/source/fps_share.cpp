// Current fps for Status Monitor (Ultrahand / Tesla overlay).
//
// The overlay reads fps from a block in SaltyNX's shared memory. SaltyNX fills it by hooking retail games' graphics
// calls, which a homebrew NRO does not have, so the game writes the block itself: same layout as SaltyNX's
// NX-FPS-Common.hpp, with a shorter average. Needs the SaltyNX sysmodule running; without it nothing happens.
// LSWTCS_FPSSHARE=0: off.
#include <switch.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
constexpr uint32_t kMagic = 0x465053;   // "FPS"
constexpr size_t kShmemSize = 0x1000;
struct Calls { uint16_t width, height, calls; };
struct __attribute__((packed)) Block {  // NxFpsSharedBlock
    uint32_t magic;
    uint8_t fps;
    float fps_avg;
    uint8_t active;                     // set every frame; the overlay clears it to see who is alive
    uint8_t locked, mode, zero_sync, patch_applied;
    uint8_t api;                        // 1 NVN, 2 EGL, 3 Vulkan
    uint32_t ticks[10];                 // length of the last ten frames, system ticks
    uint8_t buffers, set_buffers, active_buffers, set_active_buffers, display_sync;
    Calls render[8], viewport[8];
    uint8_t force_original_rate, dont_force_60_docked, force_suspend, current_rate;
    float read_speed;
    uint8_t locked_docked;
    uint64_t frame_number;
    int8_t expected_set_buffers;
    uint8_t counters[136];
};
static_assert(offsetof(Block, ticks) == 15 && offsetof(Block, render) == 60 && offsetof(Block, frame_number) == 165);
static_assert(sizeof(Block) == 310);

Block* g_block = nullptr;   // set once at startup, before any other thread exists
SharedMemory g_shmem;

// An application may hold ONE session it opened itself through a named port (pm's resource limit SessionCountMax = 1), and
// libnx keeps it for "sm:". Connecting to SaltyNX on top of that fails with 0x10801 LimitReached (Switch 2026-12-28).
// So sm: is hung up, SaltyNX asked, and sm: connected again, at startup while this is the only thread that uses sm.
// A closed session counts until its server has let go of it too: LimitReached is retried for a while.
Result connect_port(Handle* h, const char* name, int tries) {
    Result rc = 0;
    for (int i = 0; i < tries; ++i) {
        rc = svcConnectToNamedPort(h, name);
        if (R_SUCCEEDED(rc) || rc == KERNELRESULT(NotFound)) break;
        svcSleepThread(10000000ll);
    }
    return rc;
}
Result sm_reconnect() {
    Handle h;
    Result rc = connect_port(&h, "sm:", 1000);
    if (R_FAILED(rc)) return rc;
    serviceCreate(smGetServiceSession(), h);
    const u64 pid_placeholder = 0;
    return serviceDispatchIn(smGetServiceSession(), 0, pid_placeholder, .in_send_pid = true);   // RegisterClient, as smInitialize
}

// SaltyNX: CMIF messages, command 7 = shared memory handle, 6 = reserve bytes in it, 0 = goodbye.
Result ask_salty(Block** out, bool* reused) {
    Service s = {};
    Result rc = connect_port(&s.session, "SaltySD", 150);
    if (R_FAILED(rc)) return rc;
    Handle h = INVALID_HANDLE;
    rc = serviceDispatch(&s, 7, .in_send_pid = true, .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &h);
    if (R_SUCCEEDED(rc)) { shmemLoadRemote(&g_shmem, h, kShmemSize, Perm_Rw); rc = shmemMap(&g_shmem); }
    if (R_SUCCEEDED(rc)) {
        uint8_t* mem = static_cast<uint8_t*>(shmemGetAddr(&g_shmem));
        // Only one application runs at a time: a block that is already there was left by an earlier one. Used again, or
        // every launch would reserve another one until the 4 KB are full.
        for (size_t o = 0; o + sizeof(Block) <= kShmemSize && !*out; o += 4) {
            uint32_t m; memcpy(&m, mem + o, 4);
            if (m == kMagic) { *out = reinterpret_cast<Block*>(mem + o); *reused = true; }
        }
        if (!*out) {
            const uint64_t size = sizeof(Block); uint64_t off = 0;
            rc = serviceDispatchInOut(&s, 6, size, off, .in_send_pid = true);
            if (R_SUCCEEDED(rc) && !(off & 3) && off + sizeof(Block) <= kShmemSize) *out = reinterpret_cast<Block*>(mem + off);
        }
    }
    serviceDispatch(&s, 0, .in_send_pid = true);
    svcCloseHandle(s.session);
    return rc;
}
char marker(char set) {   // fps_share.state: '1' while talking to SaltyNX, '0' when it went well
    char c = '0';
    if (set) { if (FILE* f = fopen("fps_share.state", "wb")) { fputc(set, f); fclose(f); } }
    else if (FILE* f = fopen("fps_share.state", "rb")) { const int r = fgetc(f); if (r > 0) c = char(r); fclose(f); }
    return c;
}
}  // namespace

// platform_switch.cpp, after env.txt and before the first other thread. LSWTCS_FPSSHARE=0: off, 2: also after a try that hung.
extern "C" void lsw_fps_share_connect() {
    const char* e = getenv("LSWTCS_FPSSHARE");
    const char mode = e && *e ? e[0] : '1';
    if (mode == '0') return;
    if (mode != '2' && marker(0) == '1') { printf("[FPSSHARE] skipped: the last try never finished (LSWTCS_FPSSHARE=2 tries again)\n"); return; }
    marker('1');
    const uint64_t t0 = armGetSystemTick();
    Block* b = nullptr; bool reused = false;
    serviceClose(smGetServiceSession());
    const Result rc = ask_salty(&b, &reused);
    const Result sm = sm_reconnect();
    marker('0');
    if (b) {
        memset(b, 0, sizeof *b);
        b->api = 2;
        b->expected_set_buffers = -1;
        for (int i = 0; i < 10; ++i) b->ticks[i] = uint32_t(armGetSystemTickFreq() / 60);
        b->magic = kMagic;
        g_block = b;
        printf("[FPSSHARE] fps shared with Status Monitor (offset %u%s)", unsigned(reinterpret_cast<uint8_t*>(b) - static_cast<uint8_t*>(shmemGetAddr(&g_shmem))), reused ? ", block of an earlier run" : "");
    } else {
        printf("[FPSSHARE] no fps for Status Monitor: 0x%X%s", rc, rc == KERNELRESULT(NotFound) ? " (SaltyNX is not running)" : "");
    }
    printf(", %llu ms, sm: again 0x%X\n", (unsigned long long)(armTicksToNs(armGetSystemTick() - t0) / 1000000), sm);
}

// Render thread, right after each eglSwapBuffers.
void lsw_fps_share_frame() {
    Block* const b = g_block;
    if (!b) return;
    static const uint64_t freq = armGetSystemTickFreq();
    // The overlay averages ticks[10] itself, so on its own it shows the last ten frames. LSWTCS_FPSWINDOW=<1..60> (live,
    // default 5): every slot gets the mean of the last that many frames instead, so a slow frame shows up sooner and larger.
    static uint64_t last = 0;
    static uint32_t len[60], n = 0, window = 5, poll = 0;
    const uint64_t now = armGetSystemTick();
    if (!last) { last = now; return; }
    len[n++ % 60] = uint32_t(now - last);
    last = now;
    if (poll++ % 60 == 0) {            // a value set over the USB link counts from here on
        const char* e = getenv("LSWTCS_FPSWINDOW");
        const int v = e && *e ? atoi(e) : 5;
        window = v < 1 ? 1 : v > 60 ? 60 : uint32_t(v);
    }
    const uint32_t k = n < window ? n : window;
    uint64_t sum = 0;
    for (uint32_t i = 1; i <= k; ++i) sum += len[(n - i) % 60];
    const uint32_t mean = uint32_t(sum / k);
    const float fps = mean ? float(freq) / float(mean) : 0.0f;
    b->magic = kMagic;                 // SaltyNX wipes the memory when another title starts or ends
    for (int i = 0; i < 10; ++i) b->ticks[i] = mean;
    b->fps = fps > 253.0f ? 253 : uint8_t(fps + 0.5f);
    b->fps_avg = fps;
    b->api = 2;
    b->render[0] = b->viewport[0] = Calls{1280, 720, 1};   // the RES line
    b->frame_number = b->frame_number + 1;
    b->active = 1;
}
