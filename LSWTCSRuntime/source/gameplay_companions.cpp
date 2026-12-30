// Gameplay change (2026-12-26, asked for by the user): companions that really fight.
//
// 1. Companion damage (LSWTCS_ALLYDMG, default 1). Every hit goes through sub_82185DA8 (attacker r3, target r4,
//    damage r5, flags r6). For a computer-controlled attacker the flags carry bit 2, and the function then sets the
//    damage to 0 when the target is not a player (outside the hub). A party member's hit on an enemy gets the player's
//    bit (4) instead, so it counts like a second player's. Bosses (SetBoss) stay the player's job.
//
// 2. Droid companions (LSWTCS_DROIDSWAP, default 1). In Free Play an unarmed droid (R2-D2, C-3PO...) that has been the
//    computer's character for 2 s steps through the Free Play characters with the game's own function (sub_823F39A8,
//    one step a frame, as the game's AI does when it needs another ability) until it is an armed non-droid. Story mode is
//    left alone: only the story's characters are loaded there and the droid is needed for its doors.
//
// LSWTCS_GOTOFREE=<character>,<character> makes the test jump a Free Play one with these two (the second is the computer's).
// LSWTCS_GOTOLEVEL=<scene> (test only): from the hub, go straight to that scene with the game's own GoToNewLevel command.
// LSWTCS_GOTOPOS=<scene>:x,y,z[,x,y,z] (test only, also live: usblink.py cmd set): stand here in that scene (first and second
// party member; from a guest memory dump, character + 0x5C), once per new value, when the characters have been in the scene
// for a second. From another area of the same level the game's own GoToNewLevel goes there first; elsewhere it waits.
// LSWTCS_TOUR=<scene>,<scene>,... (test only, emulator): from the hub through all of them, LSWTCS_TOURSECS (default 20) game
// seconds in each; "list" only prints the names of the game's level table. Fills the shader stores (tools/shader_tour.py).
// [ALLY] lines log scene changes, swaps and companion kills.
// Larger enemy crowds (1.5x duplicates) were here too and were dropped by the user the same day: see git history, d909174.
#include "../../Convert 360/LSWTCS/output/ppc_context.h"
#include <initializer_list>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" void dbg_ram(const char* fmt, ...);
extern "C" void lsw_scene_changed(const char* name);   // Switch: gl_backend.cpp
extern "C" void lsw_level_soon(const char* scene);
extern "C" PPC_FUNC(__imp__sub_82185DA8);   // hit
extern "C" PPC_FUNC(__imp__sub_82180C08);   // per-frame character update
extern PPC_FUNC(sub_823F39A8);          // Free Play: next / previous character (r3 character, r4 +1 / -1, r5 sound)
extern PPC_FUNC(sub_82132CB0);          // (character, new type, old type, 1): what the Free Play change ends in
extern PPC_FUNC(sub_821AB820);          // script command GoToNewLevel (r6 argument strings, r7 count, r8 first call)
extern PPC_FUNC(sub_82131040);          // test jump: Free Play character list (two characters, area)
extern PPC_FUNC(sub_82429AD8);          // test jump: level record by name
extern PPC_FUNC(sub_82420F78);          // network game running? (as script condition NetworkGameOnGoing, 0x82196FE8)

extern uint64_t g_geom_swaps_pub;   // kernel_stubs.cpp: frames

void lsw_gizact_frame(PPCContext& ctx, uint8_t* base, const char* scene);   // main.cpp
namespace {
// To the RAM trace and to stdout (the USB link); play builds run without LSWTCS_TRACE.
void ally_log(const char* fmt, ...) {
    char s[256]; va_list ap; va_start(ap, fmt); vsnprintf(s, sizeof s, fmt, ap); va_end(ap);
    dbg_ram("%s", s); printf("%s", s);
}
constexpr uint32_t kParty = 0x8309E260;       // 8 pointers
constexpr uint32_t kLevelMgr = 0x82EF359C;    // -> +296 current level record, name at +0x40
constexpr uint32_t kCharTable = 0x83074438;   // -> +32 character records (76 bytes, name at +12)
constexpr uint32_t kFreePlay = 0x8309BB7C;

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
constexpr uint32_t kLevelTable = 0x830BD344, kLevelCount = 0x830BD350;   // records of 304 bytes, name at +64 (sub_82429AD8)
char g_tour_target[64] = "map";
bool g_tour_seen = false;   // the scene came, if only as a cutscene (no character is updated in those)
// c: a context with a free stack; str: guest address of "level=<name>".
void goto_free(const PPCContext& c, uint8_t* base, uint32_t str) {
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
}
void tour_jump(PPCContext& ctx, uint8_t* base, const char* to) {
    PPCContext c = ctx;
    c.r1.u64 = (ctx.r1.u32 - 1024) & ~15u;
    const uint32_t args = c.r1.u32 + 512, str = args + 16;
    char a[80]; const int n = snprintf(a, sizeof a, "level=%s", to);
    for (int i = 0; i <= n && i < 80; ++i) PPC_STORE_U8(str + i, uint8_t(a[i]));
    PPC_STORE_U32(args, str);
    c.r3.u64 = c.r4.u64 = c.r5.u64 = 0; c.r6.u64 = args; c.r7.u64 = 1; c.r8.u64 = 1;
    static bool once = false;                                  // tests: the first jump may start Free Play; later ones keep it
    if (!once) goto_free(c, base, str);
    once = true;
    sub_821AB820(c, base);
}
void tour(PPCContext& ctx, uint8_t* base) {
    static const char* next = getenv("LSWTCS_TOUR");
    static const uint32_t dwell = uint32_t(env_f("LSWTCS_TOURSECS", 20.0f) * 60.0f);
    char (&target)[64] = g_tour_target;
    static bool reached = true, listed = false, over = false;
    static uint32_t in_target = 0, elsewhere = 0, last_swap = ~0u;
    if (over || uint32_t(g_geom_swaps_pub) == last_swap) return;   // once a frame (called per character)
    last_swap = uint32_t(g_geom_swaps_pub);
    const uint32_t mgr = PPC_LOAD_U32(kLevelMgr), lvl = gptr(mgr) ? PPC_LOAD_U32(mgr + 296) : 0;
    char s[64]; gstr(base, lvl ? lvl + 0x40 : 0, s, sizeof s);
    if (!listed && int32_t(PPC_LOAD_U32(kLevelCount)) > 0) {
        listed = true;
        const uint32_t t = PPC_LOAD_U32(kLevelTable), n = PPC_LOAD_U32(kLevelCount);
        ally_log("[TOUR] %u level records\n", n);
        for (uint32_t i = 0; gptr(t) && i < n && i < 1000; ++i) {
            char q[64]; gstr(base, t + i * 304 + 64, q, sizeof q);
            ally_log("[TOUR] level %u %s\n", i, q);
        }
    }
    if (!strcmp(s, target)) { reached = true; elsewhere = 0; if (++in_target < dwell) return; }
    else if (++elsewhere < (reached || g_tour_seen ? 120u : 2400u)) return;       // the scene ended by itself, or never came
    if (!reached && !g_tour_seen) ally_log("[TOUR] %s was not reached (in %s)\n", target, s);
    if (!strcmp(next, "list") || !*next) { ally_log("[TOUR] end\n"); over = true; return; }
    const char* e = strchr(next, ','); const size_t len = e ? size_t(e - next) : strlen(next);
    snprintf(target, sizeof target, "%.*s", int(len), next);
    next += len + (e ? 1 : 0);
    in_target = elsewhere = 0; reached = g_tour_seen = false;
    ally_log("[TOUR] going to %s\n", target);
    tour_jump(ctx, base, target);
}
void goto_level(PPCContext& ctx, uint8_t* base) {
    static const char* const to = getenv("LSWTCS_GOTOLEVEL");
    static int frames = 0;
    if (getenv("LSWTCS_TOUR")) { tour(ctx, base); return; }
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
    goto_free(c, base, str);
    sub_821AB820(c, base);
}

void goto_pos(PPCContext& ctx, uint8_t* base) {
    static char now[128] = "", scene[64]; static float want[6]; static int n = 0, seen = 0, poll = 0; static bool asked = false; static int hold = -1;
    if (++poll % 30 == 0) {                                    // a value set over the USB link counts from here on
        const char* e = getenv("LSWTCS_GOTOPOS");
        if (e && strncmp(e, now, sizeof now - 1)) {
            snprintf(now, sizeof now, "%s", e);
            const char* c = strchr(now, ':');
            n = 0; seen = 0; asked = false; hold = -1;
            if (c && size_t(c - now) < sizeof scene) {
                memcpy(scene, now, size_t(c - now)); scene[c - now] = 0;
                n = sscanf(c + 1, "%f,%f,%f,%f,%f,%f", want, want + 1, want + 2, want + 3, want + 4, want + 5) / 3;
            }
            ally_log("[ALLY] position request '%s': %d character(s)\n", now, n); fflush(stdout);
        }
    }
    const uint32_t mgr = PPC_LOAD_U32(kLevelMgr), lvl = gptr(mgr) ? PPC_LOAD_U32(mgr + 296) : 0, first = PPC_LOAD_U32(kParty);
    char s[64]; gstr(base, lvl ? lvl + 0x40 : 0, s, sizeof s);
    if (gptr(first) && active(base, first)) lsw_gizact_frame(ctx, base, s);
    if (n <= 0) return;
    if (!gptr(first) || !active(base, first)) { seen = 0; return; }
    if (strcmp(s, scene)) {
        const char* us = strrchr(scene, '_');
        const bool same_level = us && !strncmp(s, scene, size_t(us - scene) + 1);
        seen = same_level && !asked ? seen + 1 : 0;
        if (seen >= 120) { asked = true; seen = 0; ally_log("[ALLY] going from %s to %s\n", s, scene); fflush(stdout); tour_jump(ctx, base, scene); }
        return;
    }
    if (++seen < 120) return;                                  // called once a frame
    // LSWTCS_GOTOHOLD=<frames>: kept there that long (a pickup in the air counts only once it has been on screen).
    const bool begin = hold < 0;
    if (begin) hold = int(env_f("LSWTCS_GOTOHOLD", 0.0f));
    auto rd = [&](uint32_t a) { const uint32_t v = PPC_LOAD_U32(a); float f; memcpy(&f, &v, 4); return f; };
    auto wr = [&](uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); PPC_STORE_U32(a, v); };
    for (int i = 0; i < n; ++i) {
        const uint32_t o = PPC_LOAD_U32(kParty + 4 * i);
        if (!gptr(o) || !active(base, o)) continue;
        const float was[3] = {rd(o + 0x5C), rd(o + 0x60), rd(o + 0x64)};
        // The position and what is kept next to it (last positions, centre, bounding box): all moved by the same distance.
        for (uint32_t at : {0x5Cu, 0x80u, 0x8Cu, 0x98u, 0x178u, 0x184u, 0x190u, 0x19Cu, 0x1A8u, 0x1B4u, 0x1C0u, 0x1CCu}) {
            const float v[3] = {rd(o + at), rd(o + at + 4), rd(o + at + 8)};
            bool near_it = true;
            for (int k = 0; k < 3; ++k) near_it &= v[k] - was[k] < 3.0f && was[k] - v[k] < 3.0f;
            if (near_it) for (int k = 0; k < 3; ++k) wr(o + at + 4 * k, v[k] + want[3 * i + k] - was[k]);
        }
        if (begin) ally_log("[ALLY] party %d moved from %.2f,%.2f,%.2f to %.2f,%.2f,%.2f\n", i, was[0], was[1], was[2], want[3 * i], want[3 * i + 1], want[3 * i + 2]);
    }
    if (hold-- > 0) return;
    n = 0; hold = -1;
    if (const char* ty = getenv("LSWTCS_GOTOTYPE")) {          // test only: the first one becomes this character (a vehicle on a pad)
        const uint32_t rec = PPC_LOAD_U32(PPC_LOAD_U32(kCharTable) + 32), o = PPC_LOAD_U32(kParty);
        for (int i = 0; i < 340; ++i) {
            char q[48]; gstr(base, PPC_LOAD_U32(rec + i * 76 + 12), q, sizeof q);
            if (strcmp(q, ty)) continue;
            PPCContext c = ctx; c.r1.u64 = (ctx.r1.u32 - 512) & ~15u;
            c.r3.u64 = o; c.r4.s64 = i; c.r5.u64 = PPC_LOAD_U16(o + 4220); c.r6.u64 = 1;
            sub_82132CB0(c, base);
            type_name(base, o, q, sizeof q);
            ally_log("[ALLY] party 0 is now %s, type flags %X\n", q, type_flags(base, o));
            break;
        }
    }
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

void scene_log(uint8_t* base) {
    static uint32_t last = 0;
    const uint32_t mgr = PPC_LOAD_U32(kLevelMgr), lvl = gptr(mgr) ? PPC_LOAD_U32(mgr + 296) : 0;
    if (lvl == last) return;
    last = lvl;
    char s[64]; gstr(base, lvl ? lvl + 0x40 : 0, s, sizeof s);
    ally_log("[ALLY] scene '%s'%s\n", s, PPC_LOAD_U32(kFreePlay) ? ", free play" : "");
}
}  // namespace

// At every swap (kernel_stubs.cpp): the level manager names the next scene before it is loaded, long before a character is updated.
extern "C" void lsw_scene_poll(uint8_t* base) {
#ifdef __SWITCH__
    static uint32_t last = 0;
    const uint32_t mgr = PPC_LOAD_U32(kLevelMgr), lvl = gptr(mgr) ? PPC_LOAD_U32(mgr + 296) : 0;
    if (lvl == last) return;
    last = lvl;
    char s[64]; gstr(base, lvl ? lvl + 0x40 : 0, s, sizeof s);
    printf("[SCENE] frame %llu: '%s'\n", (unsigned long long)g_geom_swaps_pub, s); fflush(stdout);
    lsw_level_soon(s);
    lsw_scene_changed(s);
    g_tour_seen |= !strcmp(s, g_tour_target);
#endif
}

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
    scene_log(base);
    goto_level(ctx, base);
    goto_pos(ctx, base);
}
