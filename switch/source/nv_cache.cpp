// Finished shader programs (Maxwell code) on the SD card: the application side of switch/mesa/mesa_nvcache_edits.py.
// User decision 2026-12-24 / 2026-12-26 (the one exception to "make shader work cheaper, do not cache it"): shaders that
// are quick to generate are generated when needed; slow ones are read back, if reading is measurably faster.
//   LSWTCS_NVCACHE=1       use sdmc:/lswtcs/nvcache.bin. 0 (default until checked on hardware) = only measure.
//   LSWTCS_NVCACHE_MINUS   store a shader only if generating it took at least this many microseconds (default 3000) ...
//                          ... and at least twice the average read measured so far.
// One append-only file: a 16-byte header, then records {magic, size, generate_us, 0, key[20], pad, hash} + data. Nothing is
// deleted or truncated (nvcache_pre.bin, same format, is only read: programs made on the PC by tools/shader_tour.py for places
// not visited yet, user decision 2026-12-27); a record cut off by a crash ends the scan and is overwritten by the next one stored.
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sys/stat.h>
#include <unordered_map>

#define XXH_INLINE_ALL
#include "xxhash.h"

namespace {
constexpr char kPath[] = "nvcache.bin", kPrePath[] = "nvcache_pre.bin";
constexpr uint32_t kFileMagic = 0x434E534Cu, kFileVersion = 1, kRecMagic = 0x524E534Cu;   // "LSNC", "LSNR"
constexpr uint32_t kMaxBlob = 4u << 20;
constexpr long kMaxFile = 256l << 20;
struct Rec { uint32_t magic, size, generate_us, zero; uint8_t key[20]; uint32_t pad; uint64_t hash; };
static_assert(sizeof(Rec) == 48);
struct Key { uint64_t a, b; bool operator==(const Key& o) const { return a == o.a && b == o.b; } };
struct KeyHash { size_t operator()(const Key& k) const { return size_t(k.a); } };
struct Entry { long off; uint32_t size, generate_us; uint64_t hash; bool pre = false; };

std::mutex g_mtx;
std::unordered_map<Key, Entry, KeyHash> g_index;
FILE* g_file = nullptr;
FILE* g_pre = nullptr;   // nvcache_pre.bin
uint64_t g_pre_reads = 0;
long g_end = 0;
bool g_init = false, g_on = false;
uint32_t g_min_us = 3000;
uint64_t g_reads = 0, g_read_us = 0, g_saved_us = 0, g_bad = 0, g_gen = 0, g_gen_us = 0, g_stored = 0, g_stored_bytes = 0, g_quick = 0, g_slower = 0;
uint64_t g_hist[6] = {}, g_hist_us[6] = {};   // generate time: < 1, 3, 10, 30, 100 ms, more

uint64_t now_us() {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
Key short_key(const uint8_t* k) { Key r; memcpy(&r, k, 16); return r; }

// Records of an open file from its header on into the index (existing ones win); returns the end of the last whole one.
long scan(FILE* f, long file_size, bool pre) {
    long end = 16;
    Rec r;
    while (end + long(sizeof r) <= file_size && !fseek(f, end, SEEK_SET) && fread(&r, sizeof r, 1, f) == 1 &&
           r.magic == kRecMagic && r.size && r.size <= kMaxBlob && end + long(sizeof r) + long(r.size) <= file_size) {
        const Entry e{end + long(sizeof r), r.size, r.generate_us, r.hash, pre};
        if (pre) g_index.emplace(short_key(r.key), e); else g_index[short_key(r.key)] = e;
        end += long(sizeof r) + long(r.size);
    }
    return end;
}
void init_locked() {
    if (g_init) return;
    g_init = true;
    const char* e = getenv("LSWTCS_NVCACHE");
    g_on = e && e[0] == '1';
    if (const char* m = getenv("LSWTCS_NVCACHE_MINUS")) g_min_us = uint32_t(strtoul(m, nullptr, 0));
    if (!g_on) { printf("[NVCACHE] off (LSWTCS_NVCACHE=1 turns it on): measuring code generation only\n"); fflush(stdout); return; }
    const uint64_t t0 = now_us();
    struct stat st;
    const bool exists = stat(kPath, &st) == 0;
    g_file = fopen(kPath, exists ? "r+b" : "w+b");   // never "w" on an existing file: that would empty it
    if (!g_file) { printf("[NVCACHE] cannot open %s (errno %d): off\n", kPath, errno); fflush(stdout); g_on = false; return; }
    uint32_t h[4] = {kFileMagic, kFileVersion, 0, 0};
    if (!exists || st.st_size < long(sizeof h)) {
        if (fseek(g_file, 0, SEEK_SET) || fwrite(h, sizeof h, 1, g_file) != 1 || fflush(g_file)) { fclose(g_file); g_file = nullptr; g_on = false; return; }
        g_end = sizeof h;
    } else {
        if (fread(h, sizeof h, 1, g_file) != 1 || h[0] != kFileMagic || h[1] != kFileVersion) {
            printf("[NVCACHE] %s has another format: left alone, off\n", kPath); fflush(stdout);
            fclose(g_file); g_file = nullptr; g_on = false; return;
        }
        g_end = scan(g_file, st.st_size, false);
    }
    const size_t own = g_index.size();
    if (stat(kPrePath, &st) == 0 && (g_pre = fopen(kPrePath, "rb"))) {
        if (fread(h, sizeof h, 1, g_pre) == 1 && h[0] == kFileMagic && h[1] == kFileVersion) scan(g_pre, st.st_size, true);
        printf("[NVCACHE] %s: %zu more shaders, %ld KB\n", kPrePath, g_index.size() - own, long(st.st_size) / 1024); fflush(stdout);
    }
    printf("[NVCACHE] on: %zu shaders, %ld KB, scanned in %llu ms; stored when generating takes >= %u us\n", g_index.size(), g_end / 1024,
           (unsigned long long)((now_us() - t0) / 1000), g_min_us);
    fflush(stdout);
}
void report_locked() {
    if ((g_reads + g_gen) % 200) return;
    printf("[NVCACHE] read %llu (avg %llu us, saved %llu ms, %llu slower than generating, %llu bad) | generated %llu in %llu ms, %llu stored (%llu KB), %llu too quick to store"
           " | by time <1ms %llu/%llums <3 %llu/%llums <10 %llu/%llums <30 %llu/%llums <100 %llu/%llums more %llu/%llums\n",
           (unsigned long long)g_reads, (unsigned long long)(g_reads ? g_read_us / g_reads : 0), (unsigned long long)(g_saved_us / 1000),
           (unsigned long long)g_slower, (unsigned long long)g_bad, (unsigned long long)g_gen, (unsigned long long)(g_gen_us / 1000),
           (unsigned long long)g_stored, (unsigned long long)(g_stored_bytes / 1024), (unsigned long long)g_quick,
           (unsigned long long)g_hist[0], (unsigned long long)(g_hist_us[0] / 1000), (unsigned long long)g_hist[1], (unsigned long long)(g_hist_us[1] / 1000),
           (unsigned long long)g_hist[2], (unsigned long long)(g_hist_us[2] / 1000), (unsigned long long)g_hist[3], (unsigned long long)(g_hist_us[3] / 1000),
           (unsigned long long)g_hist[4], (unsigned long long)(g_hist_us[4] / 1000), (unsigned long long)g_hist[5], (unsigned long long)(g_hist_us[5] / 1000));
    fflush(stdout);
}
}  // namespace

extern "C" uint64_t lsw_nvcache_now_us(void) { return now_us(); }

extern "C" void* lsw_nvcache_get(const unsigned char key[20], unsigned* size) {
    std::lock_guard<std::mutex> lk(g_mtx);
    init_locked();
    if (!g_on) return nullptr;
    auto it = g_index.find(short_key(key));
    if (it == g_index.end()) return nullptr;
    const Entry e = it->second;
    const uint64_t t0 = now_us();
    void* p = malloc(e.size);
    if (!p) return nullptr;
    FILE* const f = e.pre ? g_pre : g_file;
    if (fseek(f, e.off, SEEK_SET) || fread(p, 1, e.size, f) != e.size || XXH3_64bits(p, e.size) != e.hash) {
        free(p);
        ++g_bad;
        clearerr(f);
        g_index.erase(it);   // generated again and appended as a new record
        return nullptr;
    }
    const uint64_t us = now_us() - t0;
    ++g_reads;
    if (e.pre && (++g_pre_reads == 1 || g_pre_reads % 20 == 0)) { printf("[NVCACHE] %llu shader(s) made on the PC used\n", (unsigned long long)g_pre_reads); fflush(stdout); }
    g_read_us += us;
    if (us < e.generate_us) g_saved_us += e.generate_us - us; else ++g_slower;
    *size = e.size;
    report_locked();
    return p;
}

extern "C" void lsw_nvcache_put(const unsigned char key[20], const void* blob, unsigned size, unsigned generate_us) {
    std::lock_guard<std::mutex> lk(g_mtx);
    ++g_gen;
    g_gen_us += generate_us;
    const int b = generate_us < 1000 ? 0 : generate_us < 3000 ? 1 : generate_us < 10000 ? 2 : generate_us < 30000 ? 3 : generate_us < 100000 ? 4 : 5;
    ++g_hist[b];
    g_hist_us[b] += generate_us;
    const uint64_t avg_read = g_reads >= 20 ? g_read_us / g_reads : 1500;
    if (generate_us < g_min_us || generate_us < 2 * avg_read) ++g_quick;
    else if (g_on && size && size <= kMaxBlob && g_end + long(sizeof(Rec)) + long(size) <= kMaxFile && !g_index.count(short_key(key))) {
        Rec r{kRecMagic, size, generate_us, 0, {}, 0, XXH3_64bits(blob, size)};
        memcpy(r.key, key, 20);
        if (!fseek(g_file, g_end, SEEK_SET) && fwrite(&r, sizeof r, 1, g_file) == 1 && fwrite(blob, 1, size, g_file) == size && !fflush(g_file)) {
            g_index[short_key(key)] = Entry{g_end + long(sizeof r), size, generate_us, r.hash};
            g_end += long(sizeof r) + long(size);
            ++g_stored;
            g_stored_bytes += size;
        } else {
            clearerr(g_file);
            printf("[NVCACHE] write failed (errno %d): no more shaders stored this session\n", errno); fflush(stdout);
            g_min_us = ~0u;
        }
    }
    report_locked();
}
