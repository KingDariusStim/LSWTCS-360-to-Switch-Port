// Native replacement for the game's handle-table lookup (guest sub_8248D6A8), 2026-12-22.
//
// Why: the Switch sampler put this one function at 2.8 % of the main thread in the Mos Eisley hub
// (HANDOFF_2026-12-22_60fps.md §8). It is a linear search over a fixed table of 2048 records, so a hit for
// a record near the end costs ~2000 iterations of two byte-swapped loads each.
//
// Semantics (from the instructions kept as comments in ppc_recomp.401.cpp):
//   r3 = table, r4 = key. Records of 24 bytes start at table + 48; record i has a u16 in-use flag at +2 and
//   a u32 key at +12. For i in 0..2047: if (flag != 0 && key == r4) return table + 48 + 24 * i. Else return 0.
//   r4 == 0 returns 0 before the loop. The recompiled callers also read back r9 (the last value the loop
//   loaded) and r10 (the loop index); both are reproduced so the call is indistinguishable from the original.
//
// Method: the table itself is left alone. A small direct-mapped cache maps (table, key) to the index found
// last time; a cached index is trusted only after re-checking the record's flag and key, so a record that was
// freed or reused since costs one compare and falls back to the scan. The scan runs on host pointers. The
// first-match rule of the original holds because the insert path (sub_8248E858) searches before it inserts,
// which keeps in-use keys unique.
//
// LSWTCS_TBLFIND (default 1): 0 = always run the guest function. [TBLFIND] counters are printed a few times.
#include "../../Convert 360/LSWTCS/output/ppc_context.h"
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include <cstdio>
extern "C" PPC_FUNC(__imp__sub_8248D6A8);

namespace {
constexpr uint32_t kRegion = 0x20000000u;      // one guest view region (PPC_HOST table entry)
constexpr uint32_t kRecords = 2048, kRecSize = 24, kFirst = 48;
constexpr uint32_t kTableBytes = kRecords * kRecSize;
constexpr uint32_t kCacheBits = 12;
constexpr uint32_t kCacheSize = 1u << kCacheBits;

struct Slot { uint32_t table, key; uint32_t idx; };
Slot g_cache[kCacheSize];
std::atomic<uint64_t> g_calls{0}, g_hits{0}, g_scans{0}, g_notfound{0}, g_fallback{0};

bool enabled() {
    static const bool on = [] { const char* e = getenv("LSWTCS_TBLFIND"); return !(e && e[0] == '0'); }();
    return on;
}

inline uint32_t load16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return __builtin_bswap16(v); }
inline uint32_t load32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }
inline uint32_t slot_of(uint32_t table, uint32_t key) {
    return ((key ^ (table >> 3)) * 0x9E3779B1u) >> (32 - kCacheBits);
}

void report() {
    const uint64_t n = g_calls.load();
    if (n == (1u << 14) || n == (1u << 18) || (n & ((1u << 22) - 1)) == 0)
        printf("[TBLFIND] calls=%llu hits=%llu scans=%llu notfound=%llu guest=%llu\n",
                (unsigned long long)n, (unsigned long long)g_hits.load(), (unsigned long long)g_scans.load(),
                (unsigned long long)g_notfound.load(), (unsigned long long)g_fallback.load());
}
}  // namespace

// Strong definition: replaces the recompiled sub_8248D6A8, a weak alias of __imp__sub_8248D6A8. NOTE: C++ linkage on
// purpose. The recompiled callers and the weak alias use the mangled name (_Z12sub_8248D6A8R10PPCContextPh); only the
// __imp__ bodies are extern "C". An extern "C" definition here is never referenced and is dropped by --gc-sections.
PPC_FUNC(sub_8248D6A8) {
    if (!enabled()) { __imp__sub_8248D6A8(ctx, base); return; }
    const uint32_t table = ctx.r3.u32, key = ctx.r4.u32;
    ++g_calls;
    report();
    if (key == 0) { ctx.r3.u64 = 0; return; }          // the guest leaves r9/r10 untouched here too
    const uint32_t first = table + kFirst;
    if (first < table || kTableBytes > kRegion - (first & (kRegion - 1))) {   // crosses a view region
        ++g_fallback;
        __imp__sub_8248D6A8(ctx, base);
        return;
    }
    const uint8_t* recs = PPC_HOST(first);

    Slot& s = g_cache[slot_of(table, key)];
    if (s.table == table && s.key == key) {
        const uint8_t* r = recs + s.idx * kRecSize;
        if (load16(r + 2) != 0 && load32(r + 12) == key) {
            ++g_hits;
            ctx.r3.u64 = first + s.idx * kRecSize;
            ctx.r9.u64 = key;
            ctx.r10.u64 = s.idx;
            return;
        }
    }

    ++g_scans;
    uint32_t last = 0;
    const uint8_t* r = recs;
    for (uint32_t i = 0; i < kRecords; ++i, r += kRecSize) {
        last = load16(r + 2);
        if (last == 0) continue;
        last = load32(r + 12);
        if (last == key) {
            s.table = table; s.key = key; s.idx = i;
            ctx.r3.u64 = first + i * kRecSize;
            ctx.r9.u64 = last;
            ctx.r10.u64 = i;
            return;
        }
    }
    ++g_notfound;
    ctx.r3.u64 = 0;
    ctx.r9.u64 = last;
    ctx.r10.u64 = kRecords;
}
