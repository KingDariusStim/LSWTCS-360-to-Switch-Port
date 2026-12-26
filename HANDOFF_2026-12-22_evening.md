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

## 2b. The run died of std::bad_alloc at the memory ceiling (found 22:10 from the SD log over MTP)

The 19:58 build's run (play env, level entered ~20:0x) ended after 413 208 guest swaps (~1 h 55 min, about 21:53)
with `[NX] C++ throw of St9bad_alloc` during a level cutscene (`Minicut 7`, `CANNON4` objects). Not a code fault:
the heap could not grow. Log: `switch/hwlogs/mtp_20261222_wrap/stdout.log` (pulled over MTP, 1.9 MB; the
`[NX] throw` backtrace never reached the card).

- **At the throw:** heap arena 2888 MB, in use 2844 MB, free 44 MB; process 3281 of 3285 MB (that figure is fixed
  from boot: the arena is the only thing that grows, and its last map failed: `newlib-mapped 2844 MB (344 maps, 15
  releases, 1 failed)`). rpmalloc mapped 2823 MB = spans in use 804 (small/med live 201) + huge 1753 + **thread
  cache 212** + reserved 38 + slack 14.
- **Arena steps over the run:** 2278 MB (title/hub) -> 2370/2431 -> 2533 (level load) -> 2740 -> 2888 (second area)
  -> flat for an hour (in use 2770 -> 2810 -> 2822 as textures rose 656 -> 839) -> 2844 at the throw.
- **Large live sites at the throw** (`[RPM] large live by call site`, progsave.elf): guest window maps 595 MB (6
  maps, by design); nouveau buffers 534 MB x 4 (`st_bufferobj_data`: the 512 MB shared-memory SSBO mirror
  `gl_backend.cpp:196` plus three small ones); mesa textures 341 MB over 394 miptrees (`[NXMEM]` counts 159 MB of
  texel data: mesa's padding/tiling doubles it; 0 evicted all run); **the CP-split register journal `g_jr` 148 MB
  x 1** (`kernel_stubs.cpp:3389`, a `std::vector<uint32_t>` that only `erase()`s at drain, so its capacity stays at
  the worst frame's size for ever); XMA: 138 MB in 277 `av_mallocz` codec contexts + 60 MB `av_buffer_alloc`;
  thread stacks 73 MB x 9; `_mesa_ShaderSource` copies 17 MB x 279.
- **Thread caches (212 MB idle while the map failed):** compile workers 47 + 45 MB (heaps 32/31), a guest-created
  thread 42 MB (heap 28), heap 11 37 MB. rpmalloc limits in `rpmalloc.c`: `MAX_THREAD_SPAN_CACHE 400` spans
  (25 MB of 64 KB spans per heap) + `MAX_THREAD_SPAN_LARGE_CACHE 100` per large class, `ENABLE_GLOBAL_CACHE 1`,
  32 heaps.
- **Levers, cheapest first:** (1) `rpmalloc_config_t::map_fail_callback` (already in rpmalloc.c, unset in
  `rpmalloc_switch.c lsw_rp_ensure`): on a failed map, `rpmalloc_thread_collect()` + drain the global cache and
  return 1 so `_rpmalloc_mmap` retries; and lower `MAX_THREAD_SPAN_CACHE` / the large-cache limits so 32 heaps
  cannot sit on 212 MB. (2) `g_jr.shrink_to_fit()` (or a swap with a right-sized vector) when the queue drains and
  capacity > 4x size: 148 MB. (3) Texture eviction by age at a budget (341 MB mesa-side, 0 evicted). (4) The 512 MB
  SSBO mirror and the XMA contexts are design costs; leave them.
- **Atmosphère report** `atmosphere/crash_reports/01791738615_054c535443530000.log` (pulled to the same folder):
  "Instruction Abort" at a page-aligned PC (0x423F0EE000) on a 20-thread lswtcs process, 11.5 h after the morning's
  report (01791697131, the NIR A/B crash). Consistent with `std::terminate` after the uncaught throw unwinding
  through recompiled frames without unwind tables; not verified (hbl is the only module the report lists, so the
  NRO base cannot be recovered from it). Console clock reads October 2026 (0179... names).
- **crash.log on the card is NOT this run:** new since 2026-11-28 (SHA differs) but its runtime frames match none
  of the four kept ELFs (1241 / o3 / pgo / progsave), and this stdout.log has no `[CRASH]` line. `hang.log` holds 23
  watchdog dumps from older runs (console uptime 84 022 s / 97 659 s, 116 116 and 55 981 swaps): also not this run.
- Related: memory `bad_alloc_long_session.md` (the 2026-11-05 ucode-memo leak was a different, fixed bad_alloc;
  this one is the level working set + caches against a 2.9 GB arena).

## 2c. Second bad_alloc, 2026-12-23 ~00:3x, with the thrower this time (fix built 01:5x)

The first fix build (22:59: rpmalloc caps 128/40 + cache drain on map failure, journal shrink at drain, backtrace
before the heap report) sat at the title for 2 h with the heap flat at 2271 MB, then the USB link dropped at 01:05
and the guest posted no swap for 247 s (hang.log t=21099: main guest thread in svcSleepThread via sub_824AAD80, the
rest in condvar waits; looks like sleep mode / a USB drop, no crash line); the user rebooted. The next run threw
std::bad_alloc ~5 min into a level (18 578 guest swaps). The backtrace now reached the card
(`switch/hwlogs/mtp_20261223_crash/stdout_prev.log`):

- **Thrower: `pm4_extract_ib` -> `jrn()` -> `std::vector<uint32_t>::insert` on the CP thread** (`kernel_stubs.cpp:5483`,
  `cp_thread_main`): the register journal `g_jr` was 127 MB live and its doubling asked newlib for ~254 MB. Arena 2884
  MB, in use 2750, free 134 MB; the cache drain freed 43 MB (this thread's + global) and the retry still failed:
  `1 failed, 1 retried after a cache drain: 0 ok, 43 MB freed`. Thread caches were still 122 MB (heaps 11/17/32/31
  at 26-29 MB each: the large-class caps, 40 x 576 KB = 23 MB in one class).
- **Why the journal grows:** `cp_pass2_run` erased the consumed prefix of `g_jr` / `g_ev` / `g_side` only when the
  event queue was fully drained. With two frames in flight the queue stays non-empty for seconds in a level, so the
  journal (~400 KB a frame) grows monotonically; the shrink at drain worked (8 x "16379 KB -> 256 KB" at the title)
  but never ran in the level.
- **Fix (build 2026-12-23 01:5x, `switch/builds_keep/lswtcs_memfix2.*`):** compaction in the non-drained case too:
  when more than 1 M dwords are consumed or more than 4096 events, erase the consumed prefix and rebase the pending
  events' `jend` / `side_off` (same thread as the walk, nothing appended meanwhile); prints `[CPSPLIT] journal
  compacted while N event(s) pending` (first 4). rpmalloc: `ENABLE_ADAPTIVE_THREAD_CACHE 1` (cache limit follows the
  heap's recent high-water mark) and the large cap 40 -> 32.
- **Verified 2026-12-23 evening (one full level, ~15 min, build lswtcs_memfix2 on the SD):** 0 throws / hangs; arena
  2613 MB after the load -> 2651 MB at the level's end (all textures: 752 -> 1013, 190 MB, no evictions yet); the
  journal compacted while 800-1210 events were pending (2-3 MB each time) instead of growing to 127 MB; fps median
  54.7, p10 41.7. The `[RPM]` thread-cache figure after the change is still to be read (`usblink.py cmd report 1` at
  a menu). The USB cable is flaky (four pipe errors in one evening): `usblink.py tail` now reconnects by itself.
- Texture eviction (`LSWTCS_GLTEXMB`, default 192 MB) will start in longer sessions: watch for stutter from re-decodes.

## 2d. Third build (2026-12-23 23:5x, `lswtcs_memfix3`, on the SD): allocator caches capped by bytes

The second level on memfix2 ran ~40 min at the ceiling with 0 throws and 0 failed maps (arena 2896 -> 2948 MB
through a new-area load), but `report 1` showed **thread caches 240 MB** (one heap 97 MB): rpmalloc's large-class
caps are span counts, so a class of 1 MB spans parks 30 MB per heap, and `ENABLE_ADAPTIVE_THREAD_CACHE` only keeps
statistics in this version. memfix3 caps each large class by bytes (rpmalloc.c `LSW_THREAD_LARGE_CACHE_BYTES` 1 MB per
heap, `LSW_GLOBAL_LARGE_CACHE_BYTES` 8 MB): same point of a level, **thread cache 84 MB** (compile workers 23 + 29 MB:
they touch many classes), global 15 MB. Journal compaction and the drain-and-retry unchanged.

The level's frame rate was poor (median 21.9 fps, p10 15.9) and is NOT the memory work: 3916 draws a frame on average,
12 089 peak, render thread 44.5 ms median (`replay=`), guest waits ~0, no compile-budget hits. Draw volume = the
tiled-IB repeats probably not skipped in this level (12k-draw frames) + texture churn at the 192 MB budget (717
evictions). Log: `switch/hwlogs/mtp_20261223_crash/` + the scratchpad recording `memfix2_tail.log` (copy it to hwlogs
at wrap-up). USB: the user's cable was flaky (five drops); `usblink.py tail` now re-execs itself after a drop.

## 2e. memfix3 CRASHED after ~90 min (2026-12-24 ~01:1x): my byte caps were inconsistent; fixed in `lswtcs_memfix4`

Not a bad_alloc this time: a data abort on the CP thread, `[CRASH] desc=0x101 pc=+0x14F40 far=0xD`, inside
`_rpmalloc_allocate_large` (rpmalloc.c:2282, `span->size_class = SIZE_CLASS_LARGE` with span == 0x1), reached from
`__wrap__memalign_r` <- `operator new` <- `std::vector<uint32_t>::_M_realloc_append` <- `jrn` (kernel_stubs.cpp:3395),
i.e. the register-journal push_back growing to ~2 MB (span_count 32). So `_rpmalloc_heap_extract_new_span` handed out a
garbage span pointer from a cache slot. The run: heap 2718-2726 MB (never at the ceiling), 4 journal compactions, the
[RPM] report at the crash says 0 failed maps and 0 cache drains, so `lsw_rp_release_caches` never ran. That leaves the
cap bookkeeping, and it is wrong in memfix3:

* `_rpmalloc_heap_global_cache_extract` refills an EMPTY thread cache with `THREAD_SPAN_LARGE_CACHE_TRANSFER` (4) spans,
  but my byte cap makes the per-class limit 2 for 1 MB+ spans. The next free then hits the insert path with count 5 >
  limit 2, which moves a fixed 2 spans to the global cache and sets count to the "remaining" 0: three spans vanish
  from the array (leak). NOT PROVEN to be what produced the 0x1 pointer (see §2f). Also the global-cache byte cap changed `insert_count` semantics against the extract side.

Fix (memfix4, built 2026-12-24 01:32, `switch/builds_keep/lswtcs_memfix4.*`):
* one helper `lsw_large_cache_limit(span_count)` (rpmalloc.c) used by BOTH the thread-cache insert and the global refill
  (`wanted_count = min(TRANSFER, limit)`), and the insert moves `count - remain_count` spans when the cache is over the
  limit instead of a fixed count: no span can be dropped from the array again.
* the global-cache byte cap is REMOVED (back to rpmalloc's own limit); the drain on a failed newlib map empties the
  global cache anyway.
* `lsw_rp_release_caches` no longer calls `_rpmalloc_heap_cache_adopt_deferred` (it runs inside an allocation).
* `ENABLE_ASSERTS 1` with `error_callback = lsw_rp_error` -> `[RPM] ASSERT: <message> (<expr>) at rpmalloc.c:<line>`
  then abort() (the [NX] abort hook prints the backtrace). Two new asserts: thread cache empty at a global refill,
  global cache within its limit under the lock. If this build dies, the log names the first inconsistent cache.

Fallback if memfix4 misbehaves: `lswtcs_memfix2` (journal compaction only, stock caches) survived 40 min AT the ceiling
with 0 throws. Verification wanted for memfix4: one long level + a level change with no `[RPM] ASSERT`, no `[CRASH]`,
no throw; the `[RPM]` report (`usblink.py --quiet cmd report 1`, then `get stdout.log`) should show thread caches well
under the 240 MB of memfix2.

Files: `switch/hwlogs/mtp_20261224_crash/` (crash.log, stdout.log of the crashed run, Atmosphère report
01791738615, `recording_memfix2_memfix3.log` = the full 12-23 live recording incl. the [CRASH] dump).

## 2f. memfix4 run 2026-12-24 (in progress) + three captures of the gas-cloud mirror-floor bug

**Run.** memfix4 deployed over the link, title restarted on it (console uptime t~13970 s; SD lswtcs.nro = 109 840 581 B).
At t=20141 the run is 103 min long: 0 asserts, crashes, throws. memfix3 died after ~90 min, so this is only just past
that point and NOT yet proof. Heap 2216 (title) -> 2529 (level load) -> 2831 -> 2863 MB. The compaction message prints
only its first 4 times, so "4 compactions" is a floor, not a count. A ~36 min link loss was the USB side (same process
afterwards, swap counter continuous). The [HANG] dumps at t=19463/19493/19553/19589/19981/20016 are captures: each one
pauses the game to write a 512 MB guest snapshot (40-47 s) and then the render targets.

**Crash cause, how sure:** the refill/limit mismatch in memfix3 (§2e) is a real bug, but by itself it LEAKS spans; it is
not shown to produce the span pointer 0x1. memfix4 removes the mismatch and has asserts on. If it dies, read the assert.

**Graphics bug (user):** R2-D2 inside a gas cloud: the gas is not drawn and the floor becomes a full mirror. Outside the
cloud it is fine. The player can switch the gas off; the floor is then fine at the same spot.
Local files: `switch/hwlogs/capture_20261224_gascloud/` (hwlogs is gitignored: they exist on this PC and the SD only).

| state | screenshot | draw log | render targets | guest RAM (on the SD only) |
|---|---|---|---|---|
| GLITCH, inside the gas | shot_297301.png | drawcap_297301.txt | LOST (overwritten) | guestmem_313244.bin |
| ok, gas visible | shot_298231.png | drawcap_298231.txt | res_*.png (25) | guestmem_314494.bin |
| ok, gas switched off | gas_off_314520/shot_314521.png | drawcap_314521.txt | gas_off_314520/res_*.png (25) | guestmem_335562.bin |

* Captures reuse the same `res_<addr>_<w>x<h>.png` names, so each one overwrites the last. Give each capture its own
  folder before the next session, then retake the glitch frame.
* The draw logs came over the USB link and skip ~410-430 of ~710-730 record indices per frame. Not checked whether
  those records are never logged or were dropped by the link: compare with stdout.log on the SD.
* No cause established. First step: diff drawcap_297301 against 298231 for the floor and gas draws.

## 2g. Heap at 2969 MB: my emergency drain strands ~250 MB, and captures trigger it (2026-12-24, overnight run)

Out of the level at ~117 min the arena was 2969 MB (highest on any build) and did not drop; it never shrinks by design.
Allocator report (`cmd report 1`): spans in use 809, huge 1596, thread caches 110, global cache 120, **slack 252 MB**
(5 MB in the memfix2 report), 3 failed maps, 3 retried after a drain, 0 ok, 257 MB "freed".

* The 3 failures match the 3 captures: each first tries a 512 MB heap snapshot (main.cpp ~388) and falls back to
  writing live memory when that fails. They were not game allocations (inferred from the count, not logged per call).
* Each failure ran `lsw_rp_release_caches`. `_rpmalloc_span_unmap` gives memory back to newlib only when EVERY span of a
  master is unmapped. Spans of a partly used master are neither cached nor returned: they become slack, unusable until
  the rest of that master is freed. Slack 252 MB ~ freed 257 MB. The caches then refilled from new maps, raising the arena.
* So this run is NOT a clean measure of memfix4's memory use, and a crash tonight may be caused by the captures.

Fix owed (not built): do not drain for requests the drain cannot satisfy (e.g. the 512 MB snapshot), and drain only
whole masters; or drop the drain, it has never made a retry succeed. Then rerun a long session WITHOUT captures.
The unattended run sits in one place, so it tests time, not area loads.

## 2h. memfix4 survived the night; drain fix written (2026-12-24 10:30)

memfix4: 531 min (8 h 51) in one process, 1.87 M swaps, 0 asserts / crashes / throws. The last ~6 h 45 were unattended in
one place outside the level: heap flat at 2969 MB, 0 of 24 249 samples below 50 fps. Proves long idle stability at the
highest arena seen; does NOT test further area loads. Recording: `switch/hwlogs/recording_memfix4_overnight_20261224.log`.

Fix for §2g: `lsw_span_map` drains only for requests <= 32 MB (`LSW_DRAIN_MAX_REQUEST`), so a capture's failed 512 MB
snapshot no longer strands ~250 MB. Smaller requests still drain and can still strand memory, but only when the
alternative is a failed allocation. Build = `switch/builds_keep/lswtcs_memfix5.*`; not run on hardware yet. Test wanted:
a long session across several area loads, without captures.

## 2i. Approved next task: stop rebuilding known shaders at every launch (2026-12-24)

memfix5 is on the SD (CRC 23ADFF29) and in its memory test. ORDER: finish that test first, then this.

Measured on this launch: 1411 saved programs queued, title at 10-24 fps while the queue drains (1177 left at 12 s, 161 at
60 s), 60 fps once it is empty. Competition for the core or for the driver is suspected, not proven.

User decision: saving BUILT shaders is a single exception to the no-cache rule, which otherwise stands.
1. Measure Mesa's own disk cache first (`MESA_GLSL_CACHE_DIR=sdmc:/lswtcs/mesacache`, already on, effect unmeasured):
   hit or miss for these programs, and what the remaining ~0.1 s each is spent on.
2. Only if that is not enough: the dormant program-binary path (`LSWTCS_GLCACHE=1`, gl_backend.cpp ~356-398). It gave
   ~2 s builds and a garbage title on 2026-10-08, cause unknown: find it before enabling. Contexts share one GPU channel
   without locking, so check whether glGetProgramBinary on a worker submits GPU work.
3. Fall back to a source build when an entry is missing, damaged or from another driver build. `g_driver_hash` exists:
   check that it is part of the key. `program_binary_load` calls remove() on a bad entry: the user's rule is never delete
   on the SD card, so overwrite instead. Consider one packed file instead of 1411 small ones.

## 2j. memfix5 run died during a USB `get` right after a capture (2026-12-24 11:42)

Atmosphere fatal screen, all registers zero (user; error code not known). NOT the memory test's verdict: interrupted.
* Timeline: ~49 min at the title, then a level; capture at t~50056; game back at 32 fps by t=50130; the assistant ran
  `usblink.py get` on 26 capture files from 11:42:06; the link died 11:42:11 after 10 files (~21 MB). The SD log ends
  at about the same moment: no [CRASH], assert, throw or abort, and only one capture request.
* Suspect: the file transfer while the game runs. Same family as the two 2026-12-20 freezes after a `get` (playbook
  §5.8), but that is timing, not proof; the capture just before it is also a candidate. Earlier today three such pulls
  on memfix4 (25-26 files each) were fine.
* No matching Atmosphere report on the SD. fatal_reports has two old lswtcs ones; 01767371062 is 2345-0008 with
  all-zero registers (older than the 2026-11-28 reports): do not mistake it for this crash.
* RULE until understood: no `get` from a running game. Pull captures over MTP with the game closed.
* Heap: 2586 MB arena before the capture, 2573 in use. The 512 MB snapshot fitted, so the arena went to 3110 with
  ~520 free afterwards. After any capture judge the IN-USE figure, not the arena. Snapshot succeeded = the memfix5
  drain gate was not exercised.
Files: `switch/hwlogs/mtp_20261224_memfix5_crash/`, capture (Endor cutscene) in `switch/hwlogs/capture_20261224_memfix5/`.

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
6. **bad_alloc (§2b, §2c):** fixes built (cache caps + drain, journal compaction, adaptive cache); verification in a
   level session owed. Texture eviction (341 MB mesa-side, 0 evicted) still untouched.
7. Relink with the unique-program `[GLWAIT]` count (see §2) before the next stutter recording.
8. GPU: zero-copy resolves, post-chain pass pricing, `LSWTCS_GLFLUSHN` A/B (playbook §4, §6).
9. Clocks (GPU 921 / EMC 1600) remain the user's decision; do not set `LSWTCS_CLK_*` without their go-ahead.

## 4. Standing rules (from the user)

Never delete on the SD card (rename or replace is fine). Ask before MTP copies; USB-link `put` runs on the standing
go-ahead, but nothing that may crash or stall the game while the user plays (no `deploy` restart while they are
launching; no `resdump_now`; no `get` over 1 MB mid-play). No autostart in playtests. Optimise for the hardware, not
Eden. The PC build is the perf baseline; no cache as the fix. Keep printf traces until replaced. Commit only when
asked. Keep a copy of every env you push (`get` + compare) since `env.txt` is read only at launch.

### 2k. memfix5 bad_alloc after 2 h 39: one runaway frame (2026-12-24 14:27, OPEN)

Log: `switch/hwlogs/recording_memfix5_oom_20261224.log` (local only). No capture and no USB `get` in this run.

- In-use heap was flat at 2349 MB from about t=6564 to t=9767.6 (console uptime, s). It then went 2349 -> 2529 -> 2911 MB in 2 s
  with no new guest swap, and `std::bad_alloc` was thrown on the CP thread (`gpu_record_draw_impl` <- `cp_pass2_run` <-
  `geom_swap_packet` <- `pm4_extract_ib` <- `cp_thread_main`), then `abort()`.
- Live at the throw, all CP-split / frame data: register journal `g_jr` 325 MB (one vector), `LswGpuDrawRec` list 111 MB
  (1760 B each: capacity 65,536, so more than 32,768 draws in ONE frame; the frames just before had ~800), frame arena 91 MB,
  event queue 18 MB. Not a slow leak, and not the case the compaction fixed: the walk queued all this before pass 2 ran.
- Cause of the runaway UNKNOWN. Candidate, not shown: `pm4_process_ring_flat_impl` stops only at `pos == w`, so a read
  position that steps past `w` re-walks stale ring entries for up to a lap (`steps < rbd`). Against it: a stale lap should
  also contain old SWAP packets. Other candidate: a bad or repeated indirect buffer.
- The `[RINGW]` lines go to the RAM trace, not to this log. Look on the SD for more before the next launch overwrites it.
- Next: log the ring positions and the IB list (address, length, draws) when a frame passes ~8,000 draws or the journal
  passes ~32 MB; fix the cause from that. (Heavy levels really do reach 4-12k draws, so 8,000 is a log threshold, not a cap.)
- memfix5's emergency drain did not run (0 retried): the failed request was above its 32 MB limit.

**2k update (2026-12-26):** the SD log of that run ends at the same abort and adds nothing; no matching Atmosphère report was found.
The console was unattended, idling in a level (~720-950 draws a replay in the last hour or so), so an idle run is a valid repro.
`lswtcs_framewatch` (sha256 901ee8e7..., on the SD as lswtcs.nro since 2026-12-26 00:18) = memfix5 + `[FRAMEWATCH]` logging:
at 16,000 draws in one frame or a 64 MB journal (doubling after each report, 12 reports at most) it prints the ring position,
write pointer, IBs since the SWAP grouped by address, and the last 40 IBs / SWAPs. Logging only: the crash is NOT fixed.

### 2l. Slow title, hub drawn piece by piece: ordering, scene hold, finished-shader store (2026-12-26)

- Cause of the piece-by-piece hub: `LSWTCS_GLWAITMS=40` (since 316277d, 12-22) sends frames out without the draws whose
  program is not built; the hub was entered with ~24 of its programs behind ~340 others. The boot queue followed folder order.
- Title at 10-20 fps until the queue is empty: the render thread is mostly IDLE there, so the background builds slow the
  guest / CP side. Mechanism not measured. Ordering alone will not cure it; less build work should.
- Mesa's own cache and GL program binaries stop at TGSI: `nv50_ir_generate_code` ran for every shader at every boot.

New in `lswtcs_shaderstore` (sha256 6b207d9f..., builds_keep; includes [FRAMEWATCH]):
- `glprogs_first.txt` (`LSWTCS_GLPROGFIRST`, on): programs in first-use order; queued first, workers start before the other
  sources are read.
- `LSWTCS_GLSCENEHOLD=4000` ms (on): a frame with 8+ programs and 25 % of its draws missing right after a load is held.
- `LSWTCS_GLWORKER1=0` (compile worker 1 back on core 0) and `LSWTCS_GLBGPAUSE=<%>`: A/B knobs, default off.
- Finished Maxwell code in `nvcache.bin` (`switch/source/nv_cache.cpp` + `switch/mesa/mesa_nvcache_edits.py`; user decision:
  quick shaders generated on demand, slow ones read from the SD if reading is faster). Stored if generating took >= 3 ms and
  >= 2x the average read. **`LSWTCS_NVCACHE=1` turns it on; default 0 = measure only.** Append-only, nothing deleted.
- The boot loader no longer remove()s unreadable program-list files (never delete on the SD).

Eden (216 programs, Mesa cache warm): worker time 17.6 s off -> 3.9 s with stored code; read avg 1.1-1.7 ms, ~31 ms saved
per read; ~2 MB for ~250 shaders; title frame 1741 pixel-identical on / off; hub reached, 59 first-needed programs, no
partial frames on the second run. NOT tested: the scene hold (never triggered), anything on the console (SD read speed,
title fps), NVCACHE over a level.
Next: after the memory test, one run with NVCACHE=0, then =1 twice (the first fills the file).

**2l console results (2026-12-26 00:53-00:58, stock launch to title, 1411 programs):**

| run | queue empty after | fps while building |
|---|---|---|
| framewatch build (no store) | ~70 s | 7-17 |
| store on, empty file (fills it) | ~60 s | 31-51 |
| store on, filled (1283 shaders, 11.6 MB) | 10-15 s, first picture included | 41 in the last 5 s of it, then 60 |

- Code generation was ~111 s of worker time per boot (~40 ms per shader); a read takes ~1.1 ms. 2725 reads, 1 slower than
  generating, 0 bad. The first store run was already faster: about half the shaders are generated twice in one boot.
- First version started the workers before the sources were read: 60 s of black screen (the reads crawled). Fixed in
  `lswtcs_shaderstore2` (CRC 8D12F8C2) = on the SD as lswtcs.nro, with `LSWTCS_NVCACHE=1` in env.txt.
- The framewatch memory test was stopped at ~33 min on the user's request (2399 MB flat, no reports); it restarts on this build.
- Still open: hub entry on the console, the scene hold, program 1FA9C7B4356C9ADB (saved without a pixel shader main).

## 2m. Two fixes from the 2026-12-26 01:01 capture: backdrop over the scenery, and the allocator stop at 01:02

Build: `switch/builds_keep/lswtcs_depthfix.*`. Capture: `switch/hwlogs/capture_20261226_wallpaper/` (gitignored; guest RAM included).

**Backdrop drawn over the scenery (episode 6 level 3 cutscene; user: older than the recent work).**
- In the depth buffer the forest backdrop is nearer than the trees and ground, so the scenery behind it failed the depth test.
- Draws #6-#8 (sky, backdrops) have RB_DEPTHCONTROL 00700734: test OFF (bit 1), write ON (bit 2). Our GL backend and the PC
  D3D12 path both treated that as "always pass and write". Xenia writes no depth when the test is off (pipeline_cache.cc,
  "always pass, and don't modify the stored depth"), as D3D does.
- Fix: `xe_depthcontrol()` in kernel_stubs.cpp clears the write bit when the test is off, at record time, so both renderers
  get it. `LSWTCS_ZWRITENOTEST=1` = old behaviour (A/B).
- In all saved captures this state appears only on sky / backdrop draws; depth clears have the test on.
- CONFIRMED on the console by the user, 2026-12-26: the cutscene is fixed.

**`[RPM] ASSERT: Thread cache not empty at global refill`, ~15 s after the capture.**
- Cause: `MAX_THREAD_SPAN_LARGE_CACHE 32` (memfix2, 46713b0) makes the thread-cache limit `32 - span_count / 2` = 1 for blocks
  of 62 and 63 spans (~4 MB). The insert always moves at least 2 spans, so `remain_count` wrapped to -1: the count field (0x1)
  went to the global cache as a span pointer and the count became SIZE_MAX.
- Any free of a ~3.9-4 MB block triggers it. Which block it was on the console is not known.
- Proof on the PC with the real rpmalloc.c and the same settings: old code crashes at 62 and at 63 spans, 2..61 fine;
  fixed code passes 2..63. Fix: the limit is never below 2.
- memfix3's span pointer 0x1 (2e) has the same signature, but it was requested at 32 spans: link not proven.
- The assert text now also prints heap, count, owner and thread.
- The runaway frame of 2k is a different problem and still open.

## 2n. Heavy level (episode 6 level 3): 48 ms a frame, two fixes (2026-12-26)

- Before: 21 fps, replay 47 ms. 2,118 of ~2,570 scene draws are foliage, one draw per plant; only the world matrix (VS c16-c19)
  differs between neighbours.
- **Instancing** (`LSWTCS_GLINST`, default on, 853410e): exact neighbours become one instanced draw; their VS constant blocks are
  already back to back in the arena. Console, same spot: ~1,930 draws in ~38 calls, replay 29 ms, 24 fps, plants look right (user).
  GPU 21.6 ms a frame with a 20 ms idle gap ([GLSPAN]): the limit moved to the CP thread / game side.
- **Tile skipping never ran there**: ~6,800 draws recorded for ~2,300. The walk (pass 1) tested `first_draw_seen`, which pass 2 set;
  in a heavy frame pass 2 is behind, so it silently gave up. The old test also needed every differing register written before the
  first draw. Now the walk tracks, per register, the draw at which the IB first writes it, copies from the draw where all differing
  registers are rewritten, and checks each packet against tile 0's. Eden hub: 436 of 442 repeats copied, 0 mismatches, picture ok.
  `[CPSTAT]` every 300 swaps: walk / record ms, copies, rejects. Console: 24 -> ~25 fps, 0 mismatches.

### Overnight 2026-12-26: 28.6 -> 43.0 fps in the steady part of the cutscene (stock clocks, same replayed route)

Unattended test loop: `usblink.py restart --macro switch/tools/macros/title_to_ep6l3.macro` goes from a cold start to the level
in ~80 s (the user's own inputs, `LSWTCS_PADLOG=1` + `usblink.py padmacro`). No input is needed after the load. The sampling
profiler slows the hub walk enough to miss the door: use `LSWTCS_SAMPLEPROF_HOLD=1` and release it from the macro (`cmd set ...=0`).
Profile through the log, no `get`: `LSWTCS_SAMPLEPROF=1 LSWTCS_SAMPLEPROF_LOG=1`, then `switch/tools/sproflog.py <log> <elf>`.

| step | fps (+40-70 s) | walk | record | replay |
|---|---|---|---|---|
| lswtcs_tileskip (start) | 28.6 | 30 ms | 18.8 ms | 27.6 ms |
| short walk of repeats + no hashes for known copies (ae69a40) | 29.3 | 29.6 | 16.9 | 17.0 |
| small records, copies in place, block compares (15ae1ea) | 42.0 | 16.4 | 8.6 | 19.0 |
| command-stream prefetch, one-pass dead-work search (2f5bc2d) | 43.0 | 12.8 | 8.1 | 17.1 |

- **The CP thread was busy for the whole frame, copying.** A draw record was 1,760 B, 1,408 of them texture / sampler tables only
  the D3D12 replay reads; ~6,500 records a frame, copied more than once. Left out on the Switch (`lsw_gpu_frame.h`).
- **Short walk** (`LSWTCS_TILEFF`, default 1): a repeat executes only the packets something still reads (~28 %). It did NOT move the
  walk time by itself: parsing was not the cost. `=2` walks in full and checks the list: 2.0 M checks in this level, 0 failed.
- **GPU is now the limit**: 20.3 ms busy + ~2 ms gap. `[GLGPU]`: scene draws 9.8, full-screen passes 5.7, 35 resolves 4.9 ms (two
  shadow maps and the scene's colour / depth bands are most of it). Clear quads ~1.1 ms: glClear would save at most ~0.5 ms.
- **OPEN: the console left the game at 02:40 on 12-26** (link gone, no log line, console back on plain USB PID 2000), on the first
  frame of the heavy scene, ~5 s after the sampling profiler was released (`SAMPLEPROF_HOLD=0`). Same build had run > 40 min in
  the level without the profiler; two earlier profiled runs (other builds) passed the same frame. Cause unknown. Suspect, unproven:
  the profiler pausing a thread that is inside a write-watch fault. Read `atmosphere/crash_reports` over MTP first. The SD env.txt
  is still the profiler one (`env_prof`): put `env_on` back.
- **The heavy level in the emulator**: `switch/tools/eden_route.py <nro> <env> <out> LSWTCS_SAVEDIR=saves_ep6test/ --macro
  switch/tools/macros/title_to_ep6l3_eden.macro` (inputs from the file `pad_now`, `LSWTCS_PADFILE=1`). `saves_ep6test` is a copy of
  the emulator's save with episodes 3-6 opened: 12-byte level records from offset 30764, last word = sum of the big-endian words
  + 0x5C0999. Code of 2f5bc2d there: cutscene, gameplay, walking and pause menu look right; `TILEFF=2` 4.16 M checks, 0 failed.
  Good for pictures and crashes, not for speed.

### 2n addendum: the 02:40 exit was a crash in our process (read over MTP, 2026-12-26 11:10)
- No new atmosphere report: the three newest-numbered 0176... files are old. `lswtcs/crash.log` is the right one: it equals the tail of
  that run's stdout.log. Copies: switch/hwlogs/crash_20261226 (local only). Build cpfast2, profiler env.
- Render thread, first heavy frame: replay (gl_backend.cpp:2731) -> glDrawElementsInstanced -> nvc0_vertprog_validate ->
  nvc0_program_upload -> nouveau_heap_alloc. Walking the driver's list of shader-code space, a node's `next` was 0x0002F8F4FFFFFFFF
  (not a pointer), read fault at next + 0x20. So the list memory was damaged earlier; the crash site is not the culprit.
- Writer UNKNOWN. That list has no lock, but by reading the code only the render thread uploads / frees code. The value matches neither
  a profiler key (thread id << 48 | pc) nor any record found in last night's CP changes. The compaction line just before the crash
  (5856 events) also appears in runs that survived. The profiler is not on the crashing stack; its part is unproven either way.
- Next: a build that checks this list at each upload and logs the damaged node (all 40 bytes) and its neighbours, then repeat the route.
- env.txt on the SD is back to the normal play env. mtp.ps1: set LSW_MTP_SERIAL when two consoles are connected.
- **Checker build (12-26, `builds_keep/lswtcs_heapwatch`, CRC E12C34EF, on the SD)**: `switch/mesa/mesa_heapcheck_edits.py` keeps a copy
  of every node of the shader-code list and compares at each upload / free and at 5 points a frame (`LSWTCS_HEAPCHK=0` drops the frame
  points). Damage: `[NVHEAP] DAMAGED` with the bytes, their surroundings and the last good check, then it is put back (the game goes on,
  so a quiet run does NOT prove the cause is gone: look for the line). It also adds a lock and logs changes from another thread.
  PC test: the 02:40 value is found and repaired, 200k random operations without a false alarm. Emulator, Ep 6 L3: 0 damaged. The
  second thread seen there is probably Mesa's glthread (on in the emulator, `LSWTCS_GLTHREAD=0` on the console).
  Driver libraries from before: `switch/mesa/build/install_before_heapcheck`.
- **Checker results on the console (12-26, 11:20-11:56)**: one 11 min run without the profiler (43 fps, walk 12.9 + record 8.2, GPU 20.5 ms,
  299k checks) and six counted runs with it (route + `SAMPLEPROF_HOLD=0`, ~50k checks each): 0 damaged, 0 changes from another thread.
  The 02:40 damage is NOT reproduced and NOT explained. The profiler is released ~1 s after the level loads, and the driver evicts and
  rebuilds the list (1023 -> 2047 KB) ~4 s before the heavy scene, i.e. at nearly the same moment, in the crash run too (its log
  does not show the rebuild itself). The build stays on the SD: watch for `[NVHEAP] DAMAGED` in normal play.
- The recorded hub walk misses the level door now and then (2 of 9 runs; the Plus press then opens the pause menu): count a run only if
  `SAMPLEPROF_HOLD=0` was sent and several `[CPSTAT]` lines show > 5000 draws. `No such device` after a macro timeout is only
  usblink closing.
- **Hub chairs vanishing / flickering = the EMULATOR, not the instanced draws (12-26, user report "chairs were flickering")**: Eden draws
  instance 0 at once and keeps instances 2..n until the next draw begins, then draws them with THAT draw's shader and constants
  (`DrawManager::DrawBegin` / `DrawDeferred`). Same program and constants with one ordinary draw per object (`LSWTCS_GLINST=2`, DIAG):
  all chairs there. Workaround `LSWTCS_GLINSTFLUSH=1` (a one-vertex draw after each group; set by eden_route.py, off on the console):
  all chairs there, standing and walking; Ep 6 L3 plants right. By the driver code the console draws every instance itself, but its hub was
  NOT looked at for this. If chairs flicker there too, compare with `LSWTCS_GLINST=0`.
  Emulator pictures of instanced groups from before this are not evidence.
- DIAG added: `[GLINSTC]` (constants per instance in a capture), `LSWTCS_GLNOCOPY` (live, bits 1 depth / 2 wide colour / 4 small colour: leave out
  resolve copies to price zero-copy), resolve items labelled in the GPU profile. Not yet run on the console.
- Chairs: the user confirmed they were seen in the emulator, so closed.
- **Price of the resolve copies, console, Ep 6 L3 (12-26 13:55, stock clocks, `lswtcs_instflush` CRC 5F632881, two 9 s rounds per setting with
  normal rounds between)**: GPU work 20.3 ms normal; all copies left out 17.2 (-3.1); depth 19.3 (-1.0); wide colour 18.8 (-1.5); small colour
  19.8-19.9 (-0.4). But the FRAME only goes from ~23.2 to ~22.2 ms (43 -> 45 fps): the GPU's idle gap grows from 2.8 to 4.9 ms, so something
  before the GPU is close behind. Likely the CP thread (walk 12.6 + record 7.8 = 20.4 ms; 4,218 of 6,484 draws are tile copies), not proven.
  Zero-copy resolves alone are therefore worth ~2 fps at most here; they pay fully only once the CPU side is shorter. 0 damaged, no crash.
- **CP thread, round 1 (12-26 14:30, `builds_keep/lswtcs_cpa`, on the SD)**: same drawing, cheaper bookkeeping: the repeat list keeps its "still read"
  marks as bits (was bytes, ~10 % of the thread); register journal in a plain buffer (was vector push_back + insert); block copies for
  SET_CONSTANT / LOAD_ALU_CONSTANT / SET_CONSTANT2 and no per-register hooks once a register was logged; a resolved shader is kept until
  the next IM_LOAD (was a full compare at every draw); memo before the GLSL hash table. Console, Ep 6 L3, stock clocks: walk 12.7 -> 10.5,
  record 8.3 -> 7.8 ms, 43.0 -> 44.4 fps; GPU idle gap 2.9 -> 2.0 ms. All copies left out: 46.8 fps (was 45.0), i.e. zero-copy is now
  worth ~2.4 fps. Then GPU 17.2, CP 18.4, replay 17.1 ms but the frame is 21.3: none of them alone explains it, NOT yet understood
  (guest thread, or stages waiting for each other). Emulator: `TILEFF=2` 1.22 M checks, 0 failed; pictures right. Console: 0 damaged.
  Hot lines of the CP thread: sum the [SPROF] PCs of thread 10 and run addr2line on them (it is the only way to see which memcpy).
