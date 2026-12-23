# Handoff 2026-12-22 evening: read the playbook first, then finish the PGO run

Written for the next Claude session on LSWTCSPortMod (Xbox 360 LEGO Star Wars: The Complete Saga recompiled to
Nintendo Switch homebrew). Goal unchanged: the hub and gameplay locked at 60 fps on stock handheld clocks with
headroom, network on, no visible hitches.

## 0. Read these, in this order

1. **`c:\Users\Julian\Desktop\LSWTCSPortMod\PLAYBOOK_SWITCH_FPS.md`** - the performance playbook. §0 timeline and
   today's per-frame costs, §2 measurement kit and rules, §3 CPU levers with gains, §4 GPU, §5 stability (§5.5 title
   precompile, §5.6 reading `[GLSTALL]`, §5.7 exit path, §5.8 freeze signatures), §6 ranked remaining levers,
   §7 order of work, §8 red herrings, §9 files and knobs. Two agents wrote it on 2026-12-22; it supersedes the
   dated handoffs for method and state.
2. `c:\Users\Julian\Desktop\LSWTCSPortMod\PROPOSALS_2026-12-22_10ms.md` - the ranked proposals to a 10 ms frame.
3. `c:\Users\Julian\Desktop\LSWTCSPortMod\HANDOFF_2026-12-22_stutter.md` - gameplay stutters (first-sight shader
   compiles), the `LSWTCS_GLWAITMS=40` budget, the open periodic 100-150 ms hitch (§2.3b), diagnostics bugs.
4. `c:\Users\Julian\Desktop\LSWTCSPortMod\PORTING_60FPS_AND_TOOLS.md` - code-level detail per change (§2.5 =
   compiler work: -O3, LTO option, PGO plumbing, native handle-table lookup, `cpubench.py`).
5. `c:\Users\Julian\Desktop\LSWTCSPortMod\PORTING_MASTER.md` - the general port (recompiler, kernel HLE, shaders).

## 1. Where the frame stands (hub, stock clocks, fresh load)

| | value |
|---|---|
| idle fps | 57.3-58.9 fresh load; 60.0 once settled ~10 min (vsync cap) |
| walking fps | 56.8-59 |
| frame p50 / p90 / p99 | 16-17 / 19-20 / 21-23 ms |
| main thread (core 0) | 13.1 ms CPU per frame + ~3 ms other guest threads behind the GIL |
| CP thread (core 2) | 5-6 ms |
| render thread (core 1) | ~10 ms wall, half waiting on the driver |
| GPU | 14.8-15.3 ms p50, bandwidth-bound |

Both core 0 and the GPU sit at the budget; every further millisecond must come off both (playbook §6).

## 2. State of the tree and the console (wrap-up 2026-12-22 ~21:30)

- **Everything committed and pushed** at wrap-up (see `git log`; the two commits after 316277d are the -O3/PGO/
  native-lookup compiler work and the level-entry stutter work). `switch/hwlogs/`, `switch/builds_keep/`,
  `switch/pgo/`, `switch/build_pgo/` are gitignored: the recordings and reference builds live only on this PC.
- **Builds**: `switch/build/lswtcs.nro` = the 19:55 build (-O3 + native lookup + `LSWTCS_GLPROGSAVE` worker writes +
  always-on `[GLXLATE]` per-swap summary; 109.8 MB, CRC 8D46ED5B; kept as `switch/builds_keep/lswtcs_progsave.*`).
  **This build is on the SD and was running when we stopped.** Kept references: `lswtcs_1241.*` (-O2),
  `lswtcs_o3.*` (-O3 + native lookup, picture-checked), `lswtcs_pgo.*` (PGO use build, no gain). One source change
  is NOT in any build: `wait_frame_programs()` now counts unique programs in `[GLWAIT] ... still building` (was
  waiting draws). Runtime-only: `cd switch && LSW_JOBS=4 bash build.sh lswtcs_nro` relinks in ~4 min.
- **Console / SD**: play env unchanged (`switch/env_play/env.txt`: CPTHREAD, CPSPLIT, PAGEWATCH, EARLYZ, GLTHREAD=0,
  FRAMEQ=2, GLWAITMS=40, NET lines). For the level-entry A/B the program-list files of one level were taken out of
  the list: 41 + 29 files in `sdmc:/lswtcs/glprogs2/` are now 0 bytes (the boot loader drops them) and the originals
  sit beside them as `<name>_prev_usb<N>.glsl3` (70 entries the loader also ignores). Backups:
  `switch/hwlogs/proglist_level_20261222/` (+ `run3/`, + `recordings/` = the full live tails of runs 2-4). The game
  re-saves the level's programs on its next first-sight visit, so nothing needs restoring; the junk entries stay
  (never delete on the SD; the user may tidy them). Recordings of the A/B: `recordings/run2.log` (original),
  `run3.log` (B: old path, files removed), `run4.log` (A: GLPROGSAVE=1 worker writes).
- **Hardware note**: the console's power-offs this evening were the 4.35 V LiHV battery mod (battery unseated after
  a drop -> fuel-gauge init failure in hekate); the user reseated it. Not software. Details: memory
  `crash_triage_switch.md`.
- One link process at a time: check `tasklist` for python before touching it, and read `[NX] clocks` and the
  `[STAT]` line before assuming which build and env are live. A second Switch (LSW3, USB 057E:3003) belongs to
  another session; our tools open 057E:3000 only.

## 3. Owed work, in order

1. ~~PGO~~ **done 17:45, no gain** (playbook §3.5, PORTING_60FPS §2.5): profile applied and verified, main thread
   13.16 / 12.59 ms vs 13.14-13.20 / 12.49-12.99 for -O3. Two traps fixed on the way: the weak `__gcov_dump`
   reference (`-Wl,--undefined=`) and the no-mkdir libgcov (flat `GCOV_PREFIX`, strip 3). Not adopted.
2. ~~Gameplay verification of `LSWTCS_GLWAITMS=40`~~ **done 20:xx** (stutter handoff §2.2b): in a never-visited
   level the budget itself behaves (0 waits over budget in the A run), but the level-entry hitch is three other
   things: CP-thread shader translation (138 stages, SPIRV-Cross 2.2 s of 2.6 s, in 0.4-0.6 s bursts), render-thread
   program-list SD writes (FIXED: `LSWTCS_GLPROGSAVE=1` default, entry frame 2062 -> 412 ms), first-sight textures
   0.3-0.45 s. The user still rated the entry "about the same": the translation bursts dominate what is felt.
3. **NEXT LEVER: translate on a worker, skip the draw until the GLSL exists** (same policy as the compile budget).
   `gl_bridge.cc get_glsl` runs on the CP thread inside the PM4 walk; SPIRV-Cross is 85 % of it. The translator
   object is per-bridge and the analysis structures are shared: one translator per worker + a publish step under a
   lock. Expect the 0.4-0.6 s holds to become a few frames of pop-in. About an evening + a full rebuild. Playbook §5.1.
4. **Title-screen choppiness** during the boot precompile (playbook §5.5): confirm with `usblink.py tail --no-stats`
   while the user sits at the title; fix order = pause workers during a replay, one worker until the first load.
5. **Periodic 100-150 ms hitch** every 30-40 s in the hub (stutter handoff §2.3b, playbook §5.3): not the SD log;
   next capture is the stall split at `LSWTCS_GLSTALLMS=80`.
6. Relink with the unique-program `[GLWAIT]` count (see §2) before the next stutter recording.
7. GPU: zero-copy resolves, post-chain pass pricing, `LSWTCS_GLFLUSHN` A/B (playbook §4, §6).
8. Clocks (GPU 921 / EMC 1600) remain the user's decision; do not set `LSWTCS_CLK_*` without their go-ahead.

## 4. Standing rules (from the user)

Never delete on the SD card (rename or replace is fine). Ask before MTP copies; USB-link `put` runs on the standing
go-ahead, but nothing that may crash or stall the game while the user plays (no `deploy` restart while they are
launching; no `resdump_now`; no `get` over 1 MB mid-play). No autostart in playtests. Optimise for the hardware, not
Eden. The PC build is the perf baseline; no cache as the fix. Keep printf traces until replaced. Commit only when
asked. Keep a copy of every env you push (`get` + compare) since `env.txt` is read only at launch.
