// Guest shaders translated to GLSL, kept in sdmc:/lswtcs/xlate.bin between launches (user decision 2026-12-26, extending the one
// exception to "make shader work cheaper, do not cache it"). The translation runs on the CP thread and holds the frame: 15-30 ms
// per shader, 90-120 ms for the batches of a new corner of the hub, again after every launch.
// The whole file (deflated, ~4 KB a shader) is read into memory once at start-up, so the CP thread never waits for the SD card;
// new translations are deflated and appended by the same background thread. Append-only: nothing is deleted or truncated, a
// record cut off by a crash ends the scan and is overwritten. Records carry a hash of the translator's sources and
// settings (gl_bridge.cc): others are skipped.
// xlate_pre.bin, same format, is only read: shaders converted on the PC (tools/shader_tour.py) for places not visited yet
// (user decision 2026-12-27).
#include <switch.h>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#include <zlib.h>
#include "lsw_xlate_store.h"
#define XXH_INLINE_ALL
#include "xxhash.h"

namespace {
constexpr char kPath[] = "xlate.bin", kPrePath[] = "xlate_pre.bin";
constexpr uint32_t kFileMagic = 0x4C58534Cu, kFileVersion = 1, kRecMagic = 0x5258534Cu;   // "LSXL", "LSXR"
constexpr long kMaxFile = 48l << 20;     // all of it is held in memory
constexpr uint32_t kMaxRaw = 8u << 20;
struct Rec { uint32_t magic, packed, raw, stage, units, tex_mask; uint64_t key, ucode, settings, hash; };
static_assert(sizeof(Rec) == 56);
static_assert(std::is_trivially_copyable_v<LswGlShaderUnit>);
struct Entry { size_t off; Rec r; bool pre = false; };
struct Job { uint64_t ucode; LswGlShader s; };

std::mutex g_mtx;
std::condition_variable g_cv;
bool g_loaded = false, g_started = false;           // under g_mtx
std::unordered_map<uint64_t, Entry> g_index;        // under g_mtx; by shader key
std::vector<uint8_t> g_data;                        // the file; constant once g_loaded
std::deque<Job> g_jobs;                             // under g_mtx
uint64_t g_settings = 0;
FILE* g_file = nullptr;                             // store thread
long g_end = 0;

uint64_t ms_now() { return armTicksToNs(armGetSystemTick()) / 1000000ull; }

// Records in g_data[p, end) into the index (the console's own come first and win over the PC's); returns the end of the last one.
size_t scan(size_t p, size_t end, bool pre, std::unordered_map<uint64_t, Entry>& index, size_t& skipped) {
    Rec r;
    while (p + sizeof r <= end) {
        memcpy(&r, &g_data[p], sizeof r);
        if (r.magic != kRecMagic || !r.packed || p + sizeof r + r.packed > end) break;
        if (r.settings != g_settings) ++skipped;
        else if (pre) index.emplace(r.key, Entry{p + sizeof r, r, true});
        else index[r.key] = Entry{p + sizeof r, r};
        p += sizeof r + r.packed;
    }
    return p;
}

void load() {
    const uint64_t t0 = ms_now();
    std::unordered_map<uint64_t, Entry> index;
    size_t skipped = 0;
    long size = 0;
    if ((g_file = fopen(kPath, "r+b"))) { fseek(g_file, 0, SEEK_END); size = ftell(g_file); fseek(g_file, 0, SEEK_SET); }
    else if (errno == ENOENT) g_file = fopen(kPath, "w+b");
    if (!g_file) { printf("[XLATE] cannot open %s (errno %d): nothing kept\n", kPath, errno); fflush(stdout); return; }
    uint32_t h[4] = {kFileMagic, kFileVersion, 0, 0};
    if (size < long(sizeof h)) {
        fseek(g_file, 0, SEEK_SET);
        if (fwrite(h, sizeof h, 1, g_file) != 1 || fflush(g_file)) { fclose(g_file); g_file = nullptr; return; }
        g_end = sizeof h;
    } else {
        g_data.resize(size_t(std::min(size, kMaxFile)));
        const size_t got = fread(g_data.data(), 1, g_data.size(), g_file);
        g_data.resize(got);
        if (got >= sizeof h) memcpy(h, g_data.data(), sizeof h);
        if (got < sizeof h || h[0] != kFileMagic || h[1] != kFileVersion) {
            printf("[XLATE] %s has another format: left alone, nothing kept\n", kPath); fflush(stdout);
            fclose(g_file); g_file = nullptr; g_data.clear(); return;
        }
        g_end = long(scan(sizeof h, got, false, index, skipped));
    }
    const size_t own = index.size();
    if (FILE* f = fopen(kPrePath, "rb")) {   // behind the first file's bytes in memory
        fseek(f, 0, SEEK_END); const long n = ftell(f); fseek(f, 0, SEEK_SET);
        const size_t at = g_data.size();
        if (n > long(sizeof h) && n <= kMaxFile) {
            g_data.resize(at + size_t(n));
            const size_t got = fread(&g_data[at], 1, size_t(n), f);
            g_data.resize(at + got);
            if (got >= sizeof h) memcpy(h, &g_data[at], sizeof h);
            if (got >= sizeof h && h[0] == kFileMagic && h[1] == kFileVersion) scan(at + sizeof h, at + got, true, index, skipped);
        }
        fclose(f);
        printf("[XLATE] %s: %zu more shaders, %ld KB\n", kPrePath, index.size() - own, n / 1024);
    }
    std::lock_guard<std::mutex> lk(g_mtx);
    g_index.swap(index);
    printf("[XLATE] %zu translated shaders in memory (%ld KB, %zu from other builds / settings skipped), read in %llu ms\n", g_index.size(),
           g_end / 1024, skipped, (unsigned long long)(ms_now() - t0));
    fflush(stdout);
}

bool store(const Job& j) {
    const LswGlShader& s = j.s;
    std::string raw(reinterpret_cast<const char*>(s.units.data()), s.units.size() * sizeof(LswGlShaderUnit));
    raw += s.glsl;
    uLongf n = compressBound(raw.size());
    std::vector<uint8_t> z(n);
    if (raw.size() > kMaxRaw || compress2(z.data(), &n, reinterpret_cast<const Bytef*>(raw.data()), raw.size(), 3) != Z_OK) return true;
    if (g_end + long(sizeof(Rec)) + long(n) > kMaxFile) return true;
    const Rec r{kRecMagic, uint32_t(n), uint32_t(raw.size()), s.stage, uint32_t(s.units.size()), s.tex_mask, s.key, j.ucode, g_settings,
                XXH3_64bits(raw.data(), raw.size())};
    if (fseek(g_file, g_end, SEEK_SET) || fwrite(&r, sizeof r, 1, g_file) != 1 || fwrite(z.data(), 1, n, g_file) != n) return false;
    g_end += long(sizeof r) + long(n);
    return true;
}

void store_main() {
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1u << 2);   // as the SD flusher (usb_link.cpp): below the CP thread
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2D);
    load();
    { std::lock_guard<std::mutex> lk(g_mtx); g_loaded = true; }
    g_cv.notify_all();
    size_t total = 0;
    while (g_file) {
        svcSleepThread(1000000000ll);
        std::deque<Job> jobs;
        { std::lock_guard<std::mutex> lk(g_mtx); jobs.swap(g_jobs); }
        if (jobs.empty()) continue;
        bool ok = true;
        for (const Job& j : jobs) if (!(ok = store(j))) break;
        ok = ok && !fflush(g_file) && !fsync(fileno(g_file));
        if (!ok) { printf("[XLATE] write failed (errno %d): no more shaders kept this session\n", errno); fflush(stdout); break; }
        total += jobs.size();
        printf("[XLATE] %zu new shader(s) kept, %zu this session, file %ld KB\n", jobs.size(), total, g_end / 1024);
        fflush(stdout);
    }
}
}  // namespace

int lsw_xlate_mode() {
    static const int m = [] { const char* e = getenv("LSWTCS_XLATE"); return e ? atoi(e) : 1; }();
    return m;
}

void lsw_xlate_start(uint64_t settings) {
    if (!lsw_xlate_mode()) return;
    g_settings = settings;
    { std::lock_guard<std::mutex> lk(g_mtx); if (g_started) return; g_started = true; }
    std::thread(store_main).detach();
}

bool lsw_xlate_get(uint64_t key, uint64_t ucode_hash, LswGlStage stage, LswGlShader& out) {
    Entry e;
    {
        std::unique_lock<std::mutex> lk(g_mtx);
        if (!g_started) return false;
        if (!g_loaded && !g_cv.wait_for(lk, std::chrono::seconds(3), [] { return g_loaded; })) return false;
        auto it = g_index.find(key);
        if (it == g_index.end()) return false;
        e = it->second;
    }
    const Rec& r = e.r;
    if (r.ucode != ucode_hash || r.stage != stage || r.raw > kMaxRaw || size_t(r.units) * sizeof(LswGlShaderUnit) >= r.raw) return false;
    std::string raw(r.raw, '\0');
    uLongf n = r.raw;
    if (uncompress(reinterpret_cast<Bytef*>(raw.data()), &n, &g_data[e.off], r.packed) != Z_OK || n != r.raw ||
        XXH3_64bits(raw.data(), raw.size()) != r.hash) return false;
    const size_t ub = size_t(r.units) * sizeof(LswGlShaderUnit);
    out.stage = stage;
    out.key = key;
    out.tex_mask = r.tex_mask;
    out.units.resize(r.units);
    if (ub) memcpy(out.units.data(), raw.data(), ub);
    out.glsl.assign(raw, ub, std::string::npos);
    if (e.pre) {
        static std::atomic<unsigned> used{0};
        const unsigned n_used = ++used;
        if (n_used == 1 || n_used % 20 == 0) { printf("[XLATE] %u shader(s) converted on the PC used\n", n_used); fflush(stdout); }
    }
    return true;
}

void lsw_xlate_put(uint64_t ucode_hash, const LswGlShader& s) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!g_started || g_jobs.size() > 4096) return;
    g_jobs.push_back(Job{ucode_hash, s});
}
