// Gameplay change (2026-12-26, asked for by the user): companions that really fight, and larger enemy crowds to match.
//
// 1. Companion damage (LSWTCS_ALLYDMG, default 1). Every hit goes through sub_82185DA8 (attacker r3, target r4,
//    damage r5, flags r6). For a computer-controlled attacker the flags carry bit 2, and the function then sets the
//    damage to 0 when the target is not a player (outside the hub). A party member's hit on an enemy gets the player's
//    bit (4) instead, so it counts like a second player's. Bosses (SetBoss) stay the player's job.
//
// 2. Enemy numbers (LSWTCS_ENEMYMUL, default 1.5; 1 = off). Crowd enemies are multiplied by this fixed factor,
//    whoever the companions are and however many (user's rule; it first depended on armed non-droid companions). Enemies of one type
//    that become active together (less than a second apart) are a group, and a group's new size is rounded down (user's
//    rule): at 1.5x, 1 stays 1, 2 -> 3, 3 -> 4. The extras are created beside the others with the same type and script.
//    Extras belong to no AI set, so the level's own set counts do not see them, and they do not respawn by themselves.
//    Only in the scenes of kScenes: scenes whose scripts wait for enemies to be dead, count them exactly or count kills
//    are left out (survey of all .scp files, see HANDOFF_2026-12-26_companions.md), as are bonus, vehicle and boss
//    scenes, mission mode, challenge mode and network games.
//
// 3. Droid companions (LSWTCS_DROIDSWAP, default 1). In Free Play an unarmed droid (R2-D2, C-3PO...) that has been the
//    computer's character for 2 s steps through the Free Play characters with the game's own function (sub_823F39A8,
//    one step a frame, as the game's AI does when it needs another ability) until it is an armed non-droid. Story mode is
//    left alone: only the story's characters are loaded there and the droid is needed for its doors.
//
// LSWTCS_GOTOFREE=<character>,<character> makes the test jump a Free Play one with these two (the second is the computer's).
// LSWTCS_GOTOLEVEL=<scene> (test only): from the hub, go straight to that scene with the game's own GoToNewLevel command.
// LSWTCS_ENEMYSCENES=all ignores the scene list (test only). [ALLY] lines log scene changes, extras and first kills.
#include "../../Convert 360/LSWTCS/output/ppc_context.h"
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" void dbg_ram(const char* fmt, ...);
extern "C" PPC_FUNC(__imp__sub_82185DA8);   // hit
extern "C" PPC_FUNC(__imp__sub_82180C08);   // per-frame character update
extern PPC_FUNC(sub_8218FF78);          // create a character
extern PPC_FUNC(sub_823F39A8);          // Free Play: next / previous character (r3 character, r4 +1 / -1, r5 sound)
extern PPC_FUNC(sub_821AB820);          // script command GoToNewLevel (r6 argument strings, r7 count, r8 first call)
extern PPC_FUNC(sub_82131040);          // test jump: Free Play character list (two characters, area)
extern PPC_FUNC(sub_82429AD8);          // test jump: level record by name
extern PPC_FUNC(sub_82420F78);          // network game running? (as script condition NetworkGameOnGoing, 0x82196FE8)

namespace {
// To the RAM trace and to stdout (the USB link); play builds run without LSWTCS_TRACE.
void ally_log(const char* fmt, ...) {
    char s[256]; va_list ap; va_start(ap, fmt); vsnprintf(s, sizeof s, fmt, ap); va_end(ap);
    dbg_ram("%s", s); printf("%s", s);
}
constexpr uint32_t kObjCount = 0x8309DEB0, kObjBase = 0x8309DEB4, kObjSize = 4368, kMaxObj = 64;
constexpr uint32_t kParty = 0x8309E260;       // 8 pointers
constexpr uint32_t kLevelMgr = 0x82EF359C;    // -> +296 current level record, name at +0x40
constexpr uint32_t kCharTable = 0x83074438;   // -> +32 character records (76 bytes, name at +12)
constexpr uint32_t kChallenge = 0x82FA04C8, kMission = 0x830C0E10;
constexpr uint32_t kFreePlay = 0x8309BB7C;
constexpr int kKeepFree = 14, kMaxExtras = 16;

const char* const kScenes[] = {
    "cruiser_a", "cruiser_b", "cruiser_f", "cruiser_g", "deathstarescape_a", "deathstarescape_b",
    "deathstarrescue_c", "dooku_b", "endorbattle_a", "endorbattle_c", "factory_b", "factory_d", "factory_f",
    "factory_g", "gungan_a", "gungan_b", "gungan_c", "gungan_e", "hothbattle_d", "hothescape_a", "hothescape_d",
    "jabbaspalace_a", "jabbaspalace_b", "kashyyyk_b", "kashyyyk_d", "negotiations_a", "negotiations_b",
    "negotiations_c", "rescue_b", "rescue_c", "rescue_e", "retake_a", "retake_b", "retake_d", "retake_e",
    "retake_f", "tatooine_b", "tatooine_c", "tatooine_d", "tatooine_e", "temple_a", "temple_b", "temple_c",
};
// Crowd enemies by the start of the character name.
const char* const kCrowd[] = {
    "battledroid", "superbattledroid", "stormtrooper", "beachtrooper", "snowtrooper", "sandtrooper", "deathstartrooper",
    "imperialofficer", "tuskenraider", "geonosian", "clone", "disguisedclone", "gamorreanguard", "skiffguard",
    "imperialguard", "bespinguard",
};

float env_f(const char* n, float d) { const char* e = getenv(n); return e && *e ? float(atof(e)) : d; }

bool gptr(uint32_t a) { return a >= 0x80000000u; }
void gstr(uint8_t* base, uint32_t a, char* o, size_t n) {
    size_t k = 0;
    if (gptr(a)) for (; k + 1 < n; ++k) {
        const uint8_t c = PPC_LOAD_U8(a + uint32_t(k));
        if (c < 32 || c > 126) break;
        o[k] = char(c >= 'A' && c <= 'Z' ? c + 32 : c);
    }
    o[k] = 0;
}
// 508: bit 31 = slot used, bit 19 = active, bit 24 = under player control. 651: 0 = alive.
bool active(uint8_t* base, uint32_t o) {
    const uint32_t f = PPC_LOAD_U32(o + 508);
    return (f & 0x80000000u) && (f & 0x00080000u) && PPC_LOAD_U8(o + 651) == 0;
}
bool is_player(uint8_t* base, uint32_t o) { return PPC_LOAD_U32(o + 508) & 0x01000000u; }
bool in_party(uint8_t* base, uint32_t o) {
    if (PPC_LOAD_U8(o + 640) == 0xFF) return false;
    for (int i = 0; i < 8; ++i) if (PPC_LOAD_U32(kParty + 4 * i) == o) return true;
    return false;
}
uint32_t type_flags(uint8_t* base, uint32_t o) {
    const uint32_t t = PPC_LOAD_U32(o + 84);
    return gptr(t) ? PPC_LOAD_U32(t + 4) : 0;
}
// Hostile, not in the party, not a boss.
bool enemy(uint8_t* base, uint32_t o) {
    return PPC_LOAD_U8(o + 640) == 0xFF && (PPC_LOAD_U32(o + 504) & 0x10001u) && !(PPC_LOAD_U32(o + 3844) & 0x10u);
}
void type_name(uint8_t* base, uint32_t o, char* out, size_t n) {
    out[0] = 0;
    const uint32_t id = PPC_LOAD_U16(o + 4220), t = PPC_LOAD_U32(kCharTable);
    if (id > 339 || !gptr(t)) return;
    const uint32_t r = PPC_LOAD_U32(t + 32);
    if (gptr(r)) gstr(base, PPC_LOAD_U32(r + id * 76 + 12), out, n);
}
bool crowd(uint8_t* base, uint32_t o) {
    char s[48]; type_name(base, o, s, sizeof s);
    for (const char* c : kCrowd) if (!strncmp(s, c, strlen(c))) return true;
    return false;
}

struct Slot { bool on, extra; uint16_t type; };
Slot g_slot[kMaxObj];
uint32_t g_level; bool g_scene; int g_side; uint32_t g_made, g_frame;
struct Group { uint32_t last; int size, made; };           // the current group of each enemy type
Group g_group[340];

uint32_t make_extra(PPCContext& ctx, uint8_t* base, uint32_t o) {
    const uint32_t script = PPC_LOAD_U32(o + 712);             // the script it was created with; name at +8
    const uint32_t name = gptr(script) ? PPC_LOAD_U32(script + 8) : 0;
    if (!gptr(name)) return 0;
    PPCContext c = ctx;
    c.r1.u64 = (ctx.r1.u32 - 512) & ~15u;
    const uint32_t sp = c.r1.u32, pos = sp + 256;
    for (uint32_t i = 0; i < 128; i += 4) PPC_STORE_U32(sp + i, 0);   // stack arguments 84 / 92 / 100 = 0: no set
    PPCRegister x, z; x.u32 = PPC_LOAD_U32(o + 92); z.u32 = PPC_LOAD_U32(o + 100);
    const uint16_t yaw = PPC_LOAD_U16(o + 634);
    const float a = float(yaw) * (6.2831853f / 65536.0f), d = (g_side++ & 1) ? 0.22f : -0.22f;   // a body's width aside
    x.f32 += d * cosf(a); z.f32 -= d * sinf(a);
    PPC_STORE_U32(pos, x.u32); PPC_STORE_U32(pos + 4, PPC_LOAD_U32(o + 96)); PPC_STORE_U32(pos + 8, z.u32);
    c.r3.u64 = PPC_LOAD_U16(o + 4220); c.r4.u64 = pos; c.r5.u64 = yaw; c.r6.u64 = name;
    c.r7.u64 = o + 1056;                                       // level path position of the original
    c.r8.u64 = 0; c.r9.u64 = 1; c.r10.u64 = 0;                 // no formation, set on the ground
    sub_8218FF78(c, base);
    const uint32_t n = c.r3.u32;
    if (!gptr(n)) return 0;
    PPC_STORE_U32(n + 876, PPC_LOAD_U32(o + 876));             // "mylocator" / "myset" of its script
    PPC_STORE_U32(n + 880, PPC_LOAD_U32(o + 880));
    return n;
}

void goto_level(PPCContext& ctx, uint8_t* base) {
    static const char* const to = getenv("LSWTCS_GOTOLEVEL");
    static int frames = 0;
    if (!to || !*to || frames > 240) return;
    const uint32_t mgr = PPC_LOAD_U32(kLevelMgr), lvl = gptr(mgr) ? PPC_LOAD_U32(mgr + 296) : 0;
    char s[64]; gstr(base, lvl ? lvl + 0x40 : 0, s, sizeof s);
    if (strcmp(s, "map") || ++frames != 240) return;
    ++frames;
    PPCContext c = ctx;
    c.r1.u64 = (ctx.r1.u32 - 1024) & ~15u;
    const uint32_t args = c.r1.u32 + 512, str = args + 16;
    char a[80]; const int n = snprintf(a, sizeof a, "level=%s", to);
    for (int i = 0; i <= n && i < 80; ++i) PPC_STORE_U8(str + i, uint8_t(a[i]));
    PPC_STORE_U32(args, str);
    c.r3.u64 = c.r4.u64 = c.r5.u64 = 0; c.r6.u64 = args; c.r7.u64 = 1; c.r8.u64 = 1;
    ally_log("[ALLY] test jump to '%s'\n", to);
    if (const char* two = getenv("LSWTCS_GOTOFREE")) {         // what the Free Play menu does (sub_821F4868)
        int id[2] = {-1, -1}; const char* q = two;
        for (int k = 0; k < 2 && q; ++k) {
            const char* e = strchr(q, ','); const size_t len = e ? size_t(e - q) : strlen(q);
            const uint32_t rec = PPC_LOAD_U32(PPC_LOAD_U32(kCharTable) + 32);
            for (int i = 0; i < 340; ++i) {
                char n[48]; gstr(base, PPC_LOAD_U32(rec + i * 76 + 12), n, sizeof n);
                if (strlen(n) == len && !strncmp(n, q, len)) { id[k] = i; break; }
            }
            q = e ? e + 1 : nullptr;
        }
        PPCContext f = c;
        f.r3.u64 = str + 6; f.r4.u64 = 0;
        sub_82429AD8(f, base);                                 // level record by name
        const uint32_t rec = f.r3.u32;
        ally_log("[ALLY] free play with %d and %d, level record %08X\n", id[0], id[1], rec);
        if (gptr(rec) && id[0] >= 0 && id[1] >= 0) {
            f = c;
            f.r3.s64 = id[0]; f.r4.s64 = id[1]; f.r5.s64 = int8_t(PPC_LOAD_U8(rec + 163)); f.r6.s64 = -1; f.r7.u64 = 1;
            sub_82131040(f, base);                             // builds the list of Free Play characters
            PPC_STORE_U32(0x82F9FE38, 2); PPC_STORE_U32(kFreePlay, 1); PPC_STORE_U32(kFreePlay - 8, 1);
        }
    }
    sub_821AB820(c, base);
}

bool network_game(PPCContext& ctx, uint8_t* base) {
    PPCContext c = ctx; c.r1.u64 = (ctx.r1.u32 - 512) & ~15u; c.r3.u64 = 0x830B79C0; c.r4.u64 = 1;
    sub_82420F78(c, base);
    return c.r3.u32 & 0xFF;
}

struct Swap { uint32_t obj; int idle, steps, hold; uint16_t from; bool dup_ok; };
Swap g_swap[8];

void swap_frame(PPCContext& ctx, uint8_t* base) {
    static const bool on = env_f("LSWTCS_DROIDSWAP", 1.0f) != 0.0f;
    static const bool show = getenv("LSWTCS_GOTOFREE") != nullptr;
    static uint32_t tick = 0;
    if (show && ++tick % 240 == 0) {                           // test runs: who is in the party, which characters are loaded
        char n[48];
        ally_log("[ALLY] free play %u, party:", PPC_LOAD_U32(kFreePlay));
        for (int i = 0; i < 8; ++i) {
            const uint32_t q = PPC_LOAD_U32(kParty + 4 * i);
            if (!gptr(q)) continue;
            type_name(base, q, n, sizeof n);
            ally_log(" %d=%s(type %X, state %08X, alive %u, bench %02X)", i, n, type_flags(base, q), PPC_LOAD_U32(q + 508),
                     PPC_LOAD_U8(q + 651), PPC_LOAD_U32(q + 3848) & 0xFFu);
        }
        const uint32_t tb = PPC_LOAD_U32(kCharTable), cnt = gptr(tb) ? PPC_LOAD_U32(tb + 16) : 0, rec = gptr(tb) ? PPC_LOAD_U32(tb + 24) : 0;
        ally_log("\n[ALLY] loaded %u, party ones:", cnt);
        for (uint32_t i = 0; gptr(rec) && i < cnt && i < 340; ++i) {
            const uint32_t id = PPC_LOAD_U16(rec + i * 84);
            if (id < 340 && (PPC_LOAD_U8(rec + i * 84 + 2) | PPC_LOAD_U8(rec + i * 84 + 3)) & 1) {
                gstr(base, PPC_LOAD_U32(PPC_LOAD_U32(tb + 32) + id * 76 + 12), n, sizeof n); ally_log(" %s", n);
            }
        }
        ally_log("\n");
    }
    if (!on || !PPC_LOAD_U32(kFreePlay)) return;
    for (int i = 0; i < 8; ++i) {
        const uint32_t p = PPC_LOAD_U32(kParty + 4 * i); Swap& s = g_swap[i];
        if (s.obj != p) { s = Swap{}; s.obj = p; }
        if (!gptr(p) || !active(base, p) || is_player(base, p) || (PPC_LOAD_U32(p + 3848) & 0x80u)) {
            s.idle = s.steps = s.hold = 0; continue;           // a player had it: start over
        }
        if (s.hold > 0) { --s.hold; continue; }
        const uint32_t f = type_flags(base, p);
        const uint16_t type = PPC_LOAD_U16(p + 4220);
        const bool droid = (f & 0x10u) && !(f & 0x88u), armed = (f & 0x88u) && !(f & 0x10u);
        if (!s.steps && !droid) { s.idle = 0; continue; }
        if (++s.idle < 120) continue;
        char a[48], b[48];
        if (s.steps && armed) {
            bool dup = false;
            for (int j = 0; j < 8; ++j) {
                const uint32_t q = PPC_LOAD_U32(kParty + 4 * j);
                if (j != i && gptr(q) && active(base, q) && PPC_LOAD_U16(q + 4220) == type) dup = true;
            }
            if (!dup || s.dup_ok) {
                type_name(base, p, b, sizeof b);
                ally_log("[ALLY] droid companion swapped to %s after %d steps\n", b, s.steps);
                s.idle = s.steps = 0; s.dup_ok = false; s.hold = 600;   // if the game wants the droid back, leave it 10 s
                continue;
            }
        }
        if (!s.steps) {
            if (network_game(ctx, base)) return;
            s.from = type; type_name(base, p, a, sizeof a);
            ally_log("[ALLY] companion %s: looking for an armed character\n", a);
        }
        PPCContext c = ctx;
        c.r1.u64 = (ctx.r1.u32 - 512) & ~15u; c.r3.u64 = p; c.r4.u64 = 1; c.r5.u64 = 0;
        sub_823F39A8(c, base);
        ++s.steps;
        const uint16_t now = PPC_LOAD_U16(p + 4220);
        if (now == type || now == s.from || s.steps >= 64) {    // refused, or once round without a match
            ally_log("[ALLY] no match after %d steps%s\n", s.steps, now == type ? " (game refused)" : "");
            s.dup_ok = !s.dup_ok; s.idle = s.steps = 0; s.hold = 300;
        }
    }
}

void crowd_frame(PPCContext& ctx, uint8_t* base) {
    static const float mul = env_f("LSWTCS_ENEMYMUL", 1.5f);
    static const bool all = getenv("LSWTCS_ENEMYSCENES") && !strcmp(getenv("LSWTCS_ENEMYSCENES"), "all");
    if (!(mul > 1.0f)) return;
    ++g_frame;
    const uint32_t mgr = PPC_LOAD_U32(kLevelMgr), lvl = gptr(mgr) ? PPC_LOAD_U32(mgr + 296) : 0;
    if (lvl != g_level) {
        char s[64]; gstr(base, lvl ? lvl + 0x40 : 0, s, sizeof s);
        g_scene = all;
        for (const char* k : kScenes) if (!strcmp(k, s)) g_scene = true;
        g_level = lvl; memset(g_slot, 0, sizeof g_slot); memset(g_group, 0, sizeof g_group);
        ally_log("[ALLY] scene '%s': extra enemies %s\n", s, g_scene ? "allowed" : "off");
    }
    const uint32_t objs = PPC_LOAD_U32(kObjBase); const uint32_t cnt = PPC_LOAD_U32(kObjCount);
    if (!g_scene || !gptr(objs) || cnt > kMaxObj) return;
    int used = 0, extras = 0; bool any = false;
    uint32_t fresh[kMaxObj]; int nf = 0;
    for (uint32_t i = 0; i < kMaxObj; ++i) {
        const uint32_t o = objs + i * kObjSize; Slot& s = g_slot[i];
        if (i >= cnt) { s = Slot{}; continue; }
        if (PPC_LOAD_U32(o + 508) & 0x80000000u) ++used;
        const bool on = active(base, o) && enemy(base, o);
        const uint16_t type = PPC_LOAD_U16(o + 4220);
        if (!on || (s.on && s.type != type)) { s = Slot{}; if (!on) continue; }
        if (s.extra) ++extras;
        if (!s.on) { s.on = true; s.type = type; fresh[nf++] = i; any = true; }
    }
    if (!any) return;
    if (PPC_LOAD_U32(kChallenge)) return;
    const uint32_t mis = PPC_LOAD_U32(kMission);
    if (gptr(mis) && PPC_LOAD_U8(mis + 29) && PPC_LOAD_U32(mis + 4)) return;
    if (network_game(ctx, base)) return;
    const float extra = mul - 1.0f;
    constexpr uint32_t kGap = 60;                              // frames without a new one of the type: next group
    for (int k = 0; k < nf; ++k) {
        const uint32_t o = objs + fresh[k] * kObjSize;
        if (!crowd(base, o) || PPC_LOAD_U32(o + 3292)) continue;   // 3292: riding or ridden
        const uint32_t type = PPC_LOAD_U16(o + 4220);
        if (type >= 340) continue;
        Group& g = g_group[type];
        if (g_frame - g.last > kGap) g.size = g.made = 0;
        g.last = g_frame; ++g.size;
        const int want = int(float(g.size) * extra + 0.001f);  // rounded down
        while (g.made < want) {
            ++g.made;
            if (used >= int(kMaxObj) - kKeepFree || extras >= kMaxExtras) continue;   // no room: dropped
            const uint32_t n = make_extra(ctx, base, o);
            if (!n) continue;
            const uint32_t i = (n - objs) / kObjSize;
            if (i < kMaxObj) g_slot[i] = Slot{true, true, PPC_LOAD_U16(n + 4220)};
            ++used; ++extras; ++g_made;
            char s[48]; type_name(base, o, s, sizeof s);
            if (g_made <= 400) ally_log("[ALLY] extra %s #%u (group of %d, extras alive %d, slots %d/64)\n", s, g_made, g.size, extras, used);
        }
    }
}
}  // namespace

PPC_FUNC(sub_82185DA8) {
    static const bool on = env_f("LSWTCS_ALLYDMG", 1.0f) != 0.0f;
    const uint32_t a = ctx.r3.u32, t = ctx.r4.u32;
    bool ally = false;
    if (on && gptr(a) && gptr(t) && !is_player(base, a) && in_party(base, a) && enemy(base, t)) {
        uint32_t f = ctx.r6.u32 & 0xFFFF;
        f = f ? (f & 2 ? (f & ~2u) | 4u : f) : 12u;            // 0 = "work it out": 8 | 4 as for a player without side bits
        ctx.r6.u64 = f; ally = true;
    }
    const bool was = ally && active(base, t);
    __imp__sub_82185DA8(ctx, base);
    if (was && !active(base, t)) {
        static uint32_t kills = 0;
        if (++kills <= 200) {
            char s[48], v[48]; type_name(base, a, s, sizeof s); type_name(base, t, v, sizeof v);
            ally_log("[ALLY] kill #%u: %s -> %s\n", kills, s, v);
        }
    }
}

PPC_FUNC(sub_82180C08) {
    __imp__sub_82180C08(ctx, base);
    swap_frame(ctx, base);
    crowd_frame(ctx, base);
    goto_level(ctx, base);
}
