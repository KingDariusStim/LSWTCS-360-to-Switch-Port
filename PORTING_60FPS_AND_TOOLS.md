# Getting a recompiled 360 title to a steady 60 fps on Switch hardware: method, changes, tools

Written 2026-12-21 for whoever ports the next NU2 (TT Games) Xbox 360 title with this runtime. It covers three
things in one place: how the LSWTCS Switch build went from 45 fps to the GPU limit in the hub and what still stands
between it and a locked 60; the USB live link and the input-injection / macro / benchmark tooling that made the
measure-change-measure loop take four minutes instead of a card swap; and the controller mapping. The general port
(recompiler defects, kernel HLE, the shader pipeline) is in `PORTING_MASTER.md`; this document is the performance and
tooling chapter and assumes that one.

Everything below was measured on the console (handheld, CPU 1581 / GPU 768 / EMC 1331 MHz as reported by clkrst),
standing at the Cantina hub spawn point for 45 s, unless a different place is named. Builds are numbered as in the
2026-12-20/21 session logs (`build24` .. `build41`).

---

## 0. Result and where it stands

| Hub, 45 s idle at the spawn point | frame p50 / p99 | avg fps | GPU per frame | limiter |
|---|---|---|---|---|
| start of the work (sync PM4 walk on core 0) | 22 / 25 ms | 45.3 | 19.4 ms (not measured then) | core 0 |
| async CP thread, honest fences (build26-30) | 19 / 21-25 ms | 50-52 | 19.4 ms | core 0 + GPU |
| tile resolves into their parent target (build40) | 17 / 23 ms | 55.6 | 17.8 ms | GPU |
| same with the honest present-throttle wait (build41, correct picture) | 18 / 22 ms | 53.3 | 17.8 ms | GPU and the main-thread chain, both ~18 ms |
| every vertex page hashed every frame, XXH3 (build44: particles correct) | 19 / 25 ms | 50.5 | 18.3 ms + 3 ms idle | CP thread (hash 3.1 ms of a 4.5 MB cold read) |
| same with CRC32C + streaming prefetch (build46) | 18 / 22 ms | 52.9 | 17.9 ms + 2 ms idle | CPU chain ~19.5 ms |

The CPU side is no longer over budget: guest main thread ~13 ms of core 0 per frame, CP thread ~9-13 ms of core 2,
render thread ~9 ms of core 1. The GPU is: 17.8 ms of a 16.7 ms budget, and almost all of it is memory bandwidth
(copies and full-screen passes run at 1.5-2 Gpx/s). The remaining levers are in §4; the single largest is the memory
clock (EMC 1331 -> 1600 MHz is +20 % bandwidth), which is the user's call.

Freeze status: the 10-35 s freeze of 2026-12-20 was a priority-inversion deadlock in rpmalloc's spinlocks (fixed by
yielding in `_rpmalloc_spin`); no freeze since. A freeze right after a resolve dump (`resdump_now`, 5 s of PNG writes on
the render thread) was the guest's 100 ms wait cap on the CP thread: it ran on "caught up" lies for 5 s and came out
swapping empty frames for good (§2.3; fixed in build43, the cap is now a 10 s logged tell-tale). A rarer freeze right
after a large USB `get` is still open (`switch/hwlogs`, memory note `freeze_usb_get_2026_12_20`).

---

## 1. Method: find the limiter before touching anything

A frame on this port is a chain of four stages on three cores plus the GPU, and the frame time is the slowest stage
plus whatever coupling the stages impose on each other:

```
guest main thread (core 0, holds the GIL turn)  --kick-->  CP thread (core 2): PM4 walk + draw record
      ^                                                               |
      | fence / ring-space waits                                      v  swap packet: post frame
      +-------- honest GET/fence words <---------------------- render thread (core 1): GL replay --> GPU --> vsync
```

Measure all four every time; each has a line in the logs (all opt-in in `env.txt`, see §7):

- `fstat` over the USB link: frame-time histogram since the last reset (p50/p90/p99/max). The number that matters.
- `[GPUPROF] per frame` (LSWTCS_TRACE=1): `walk=` and `record=` are the CP thread's time per frame, `replay=` the render
  thread's, `cpwait=` how long the guest waited for the CP per frame and how often.
- `[SCHEDPROF]` (LSWTCS_SCHEDPROF=1): per guest thread, the share of time it holds the scheduler turn and its real CPU
  time; `IDLE=` is time with no runnable guest thread. Main at 66 % of a 19.5 ms frame = 13 ms of CPU per frame.
- `[GLSPAN]` (LSWTCS_GLGPUSPAN=1): GPU timestamps around every replay. `swap-to-swap` = the GPU's frame; `idle gap 0`
  means the GPU never waits for the CPU: GPU-bound.
- `[GLGPU]` (LSWTCS_GLGPUPROF=120, LSWTCS_GLGPUSPLIT=2): every 120th replay is timestamped after every draw and resolve.
  Totals by kind, the ten costliest programs (with their `glprogs2/<key>.glsl3` file so the GLSL can be pulled over the
  link), every item over 0.2 ms with draw index / vertex count / scissor, and every resolve copy and texture-source
  blit with addresses and sizes. SPLIT=2 cycles the sampled replays through PIXELS OFF (1x1 scissor), +VERTS OFF,
  +UBO, +TEX, +STATE frozen: normal minus PIXELS OFF is the pixel cost, the rest the fixed per-draw cost.
- `[CPTRACE]` (`cmd touch cptrace`): 60 ms of CP-thread / fence / scheduler events with microsecond stamps (§3.2).

Two traps that cost time this session:

1. The sampling profiler (LSWTCS_SAMPLEPROF=1) dumps `sampleprof.txt` every 20 s and that dump stalls the game for
   0.2-1.7 s. Never leave it on for a frame-time measurement; p99 and max are meaningless with it.
2. Fix the CPU chain first and you will measure a GPU limit you did not know was there. The hub was both; after the CP
   thread the frame time stopped at 19.4 ms = the GPU's `swap-to-swap`, with zero idle gap.

Baseline before every change, A/B in the same session and place, 45 s each. The `title_to_hub.macro` + `fstat reset`
+ 45 s + `fstat` loop is four minutes per build including the 3.5 min runtime build.

---

## 2. CPU: the PM4 walk off the game's core

### 2.1 What the problem was

The 360's GPU command processor (CP) ran beside the CPU; in the port the PM4 walk (ring + indirect buffers -> register
state -> draw records with constant and vertex snapshots) is host code, and it ran on the guest's own core 0 inside
the game's VdSwap and fence-wait hooks, holding the scheduler turn. In the hub that was ~7 ms of a 22 ms frame on the
core that also runs all game logic. `[SCHEDPROF]` showed core 0 full (main 53 % + GPU command work 39 %, IDLE ~1 %).

### 2.2 The CP thread (LSWTCS_CPTHREAD=1)

`LSWTCSRuntime/source/kernel_stubs.cpp`, `cp_thread_main`. A host thread with its own scheduler slot (guest stack +
PCR allocated with `g_phys_alloc`, `lswtcs_register_kprcb`, `sched_add_slot`, like the XAudio worker) that leaves the
turn right after registering. It polls `CP_RB_WPTR` (MMIO 0x7FC80714, a plain guest store in the kick function
`sub_822AE048`, so there is no hook) every 250 us or on `cp_kick()`, and runs `pm4_process_ring_flat_impl(false)` off
the rotation. Guest callbacks inside the walk (the ISR for INTERRUPT packets, 2 per frame) take the turn for their
duration through `WalkNeedsTurn` (measured 0.05-0.09 ms per frame). `VdSwap` only kicks and polls `appletMainLoop`;
the SWAP packet handler posts the frame to the render thread from the CP thread (`lsw_present_post_async`, one frame
in flight). Pinned to core 2 at priority 0x2B (above the glthread worker's 0x2C; 0x2D -> 0x2B was +1.6 fps because the
guest blocks on this thread's progress); `LSWTCS_CPTHREAD_CORE/PRIO` override.

### 2.3 Honest fences: the part that took three builds to get right

The old synchronous walk "lied" at every wait: it walked, then stored "GPU caught up" into the game's mirror words. With
an asynchronous CP that lie is a data hazard: the game takes it as leave to rewrite dynamic vertex buffers the CP has
not recorded yet. On hardware that showed as broken force-object particle effects and black flashed frames (build35-40,
where a "futile" wait had been skipped). The rules that hold:

- CP writes are GPU-physical addresses. `EVENT_WRITE`, `EVENT_WRITE_SHD` and `MEM_WRITE` target physical memory; with
  the CP thread active `pm4_write_addr_ok` accepts any physical address >= 0x1000 and `pm4_write_ga` maps it to
  guest 0x80000000|phys. D3D's GET mirror block is at physical 0x01000000 = guest 0xA1000000. The walker itself never
  writes the fence or phase words ("mirror writes none"): the guest ISR and the EVENT_WRITE packets do, exactly as on
  the console.
- Ring GET write-back (`VdEnableRingBufferRPtrWriteBack`, 0x0100003C = mirror+60): the value is the read pointer in
  dwords modulo the ring (16384 dwords); `block_log2` is only how often it is written (Xenia semantics). Written after
  every walk with a seq_cst fence.
- The three guest wait hooks check the game's own exit condition first, then wait off the rotation
  (`cp_wait_until`: poll every 50 us until the condition holds, or a full walk round has completed, or 100 ms), and
  only then fall back to the old store:
  - `ppc_ringbuf_advance_get` (sub_822AE698 BlockOnFence): done when `(put - fence) >= (put - get)` (the fence itself
    completed counts; a strict `>` cost 5 ms waits on `get == fence`). LSWTCS_AE698EXIT=1 makes the guest skip its own
    poll loop, so this hook is the whole wait.
  - `lswtcs_ad778_get` (sub_822AD778 ring-space wait): window [start, end) in dwords against GET[mirror+60].
  - `lswtcs_ad6a0_phase` (sub_822AD6A0 phase wait): `v = [mirror+4]`, reached when `((phase - v) & 3) == 0` or
    `(== 1 && r4 <= (v & ~3))`.
  Measured in the hub: phase waits 212k calls all already satisfied, ring-space 59k all satisfied, fence waits 34.6k
  of which 53 % satisfied on entry and 14 % not satisfied by a full walk round (those are the present throttle below).
- The present throttle. Right after VdSwap, D3D waits for fence `put - 2`, whose segment this very thread kicks only
  after the wait, so the CP can never satisfy it; the wait ends unsatisfied after one full walk round (2.3-3 ms) and
  the hook stores the caught-up value. That round is what makes the lie safe: everything kicked so far has been
  recorded (vertex data copied) before the guest may overwrite it. Skipping the round (build35: store at once when the
  wait follows this thread's VdSwap within 1.5 ms) gained 2 fps and broke the particles. Default since build41: wait
  the round; `LSWTCS_CPTHREAD_THROTTLE=0` restores the skip for A/B only.
- No short timeout on the guest's wait for the CP thread. Until build41 `cp_wait_until` gave up after 100 ms; during
  a 5 s render-thread stall (a resolve dump to the SD) every guest wait ran into that cap, the game ran five seconds
  on "caught up" lies and came out swapping empty frames for good (ring read pointer at the write pointer, 60 VdSwaps
  a second, picture frozen, controls apparently dead). The guest must keep waiting while the CP is legitimately
  blocked, as it did with the synchronous walk; since build43 the cap is 10 s and only a logged deadlock tell-tale.
  The `[HANG]` line now carries the CP thread's state (idle / walking / waiting to post / waiting for the turn).
- The second fence wait per frame (~10 ms after VdSwap) is honest: the main thread waits for the game's own render
  worker (guest thread 822D2AB0, which only runs while main yields) to kick a 6-dword segment, then for the CP to walk
  it. `[CPTRACE]` with `T` events (scheduler turn switches) shows the whole thing.

### 2.4 Smaller CPU items, each measured

- Constant-block dirty tracking (`g_cb_dirty`, `cb_mark_range` at every register-write site of the ring and IB
  parsers): a draw whose float / fetch / bool-loop registers were not written since the previous draw reuses the
  previous arena block without a memcmp (`put_block(..., known_same)`), and `gl_bridge.cc` skips `pack_floats` for
  it (`lsw_cb_skip_mask`). ~1500 of ~3400 blocks per hub frame.
- XMA decode off the guest audio thread (`lsw_xma.cc`: the worker decodes; `LSWTCS_XMA_SYNC=1` restores the old
  path), worker pinned to core 1 at 0x2D.
- Vertex page hashing every 4th frame for long-static pages (`LSWTCS_VHASH_PERIOD=4`) saved ~2 ms of core 0 and was
  REVERTED (default 1 since build44): the game's particle pool is a ring. A page is rewritten only when the ring wraps,
  looks static in between, and when the wrap lands on an off-turn frame the draw replays the previous lap's particles
  for up to 3 frames. On screen: force-object sparkles cycling between two particle sets (red/orange glows vs small
  cyan/white dots). Found by bisecting with the CP thread, constant reuse and sub-resolve each turned off (all still
  broken) and hashing every frame (fixed); the draw lists of a good and a bad frame were identical, which is what says
  "same draws, different vertex bytes". With the CP thread the hashing is on core 2, so the saving was not needed.
  Rule: any shortcut that trusts guest memory to be unchanged must be backed by a write notification, not by age.
  Recovering the cost: the hash was not compute-bound. Swapping XXH3 for the CRC32C instructions changed nothing
  (3.1 -> 2.8 ms): reading ~4.5 MB of cold guest memory from one core while the GPU saturates DRAM runs at 1.6 GB/s,
  latency-bound. A streaming software prefetch 1 KB ahead (`PRFM PLDL1STRM`, LSWTCS_VHASH_PF, default 1024) brought
  it to 2.4 ms and the hub back to 52.9 fps. The real fix is the page write-watch below, which reads nothing.
- Page write-watch (`LSWTCS_PAGEWATCH=1`, 2026-12-21, verified on hardware the same evening: hub idle 48.7 -> 54.0 fps
  in a same-env A/B, CP record 7 -> 4.5 ms, ~2,600-3,100 pages read-only, faults 0-0.2 per frame, 4 us in the
  handler, logs in `switch/hwlogs/run_20261221_pagewatch/`): a vertex/index page unchanged
  for 8 frames (16, 32, ... after each fault it caused) is made read-only with `svcSetMemoryPermission`; the guest's
  first store into it is a data abort, our exception entry marks the page dirty, makes it writable and re-executes
  the store; the CP thread copies the page at its next reference and hashes it per frame again until it is stable.
  Three facts from the kernel source made it possible (mesosphere `kern_k_memory_block.hpp`,
  `kern_k_page_table_base.cpp`, `kern_exception_handlers.cpp`): (1) only Normal, CodeData and AliasCodeData memory
  accept `svcSetMemoryPermission`, so the 512 MB guest range is now mapped with `svcMapProcessCodeMemory` +
  `svcSetProcessMemoryPermission(RW)` (-> AliasCodeData) instead of code memory (GeneratedCode refuses it;
  `LSWTCS_ALIASMAP=0` restores the old mapping; needs hbloader's process handle, `envGetOwnProcessHandle`); (2) the
  kernel writes the exception frame into the process-local region and `svcReturnFromException(0)` restores x0-x8,
  lr, sp, pc from there, so an entry that leaves the frame alone and preserves x9-x28/q0-q31 resumes the faulting
  store (libnx's weak `__libnx_exception_entry` is replaced in `platform_switch.cpp`; the libnx sequence is kept as
  the crash path); (3) one user exception runs at a time per process, so one exception stack is safe. The first
  protected page runs a self-test (`[PAGEWATCH] self-test passed/FAILED`); without a fault the watch turns itself
  off and hashing stays. `[GPUPROF] write-watch:` reports read-only pages, checks answered without a read, faults
  per frame and handler time. `LSWTCS_PAGEWATCH_MAX` (default 4096 pages) caps the read-only pages: every isolated
  one splits kernel memory blocks (an application has ~20,000). Expected: vhash+copy 2.4 -> ~0.3 ms on the CP
  thread; the price is one fault (measured 4 us, on the writing thread, usually core 0) per page that goes from
  static to written, which the per-page backoff keeps rare for ring-written particle pages (0-0.2 faults per frame
  in the hub, 2 per frame during the hub load).
- Argument/stack registers as locals in the recompiled code (`tools/pass_arg_locals.py`, earlier): main thread -7 %.
- rpmalloc: `_rpmalloc_spin` yields (`svcSleepThread(0)` class) instead of spinning. With a lower-priority compile
  worker on the same core holding the lock, the spinning guest thread never let it run: a priority-inversion deadlock
  that froze the game 10-35 s into a run. Any spinlock shared across priorities on Horizon needs this, because threads
  of unequal priority on one core are strictly preemptive and equal ones are not time-sliced.

What did not pay: `LSWTCS_GLPIPE` (frame-end pipeline on the glthread worker; no gain while GPU-bound, and its fence
spin starved the audio core), `glCopyImageSubData` for resolves (slower than the shader blit on nouveau), a 25 s
macro wait (user reverted).

---

### 2.5 Compiler-side work on the recompiled game code (2026-12-22, PROPOSALS_2026-12-22_10ms.md #1 and #4)

The game code is 3163 recompiled files built as 159 unity units of 20 (`switch/CMakeLists.txt`). Measured on the
heaviest unit (game_132, GCC 15.2): -O2 108 s and 5.85 GB peak, -O3 124 s and 5.86 GB (+6 % object), -O2 -flto 35 s
for 21 MB of bytecode. A full game-code rebuild is ~5500 CPU-seconds (~25 min at LSW_JOBS=4; four units of that size
at once need more than the 17 GB a 28 GB machine has free next to an editor, so watch the first build at a new level).

- `-DLSW_GAME_OPT=-O3` (now the default): the cheap half of proposal 1. Measured 2026-12-22 against the kept 12:41 -O2
  build, hub from a fresh load (`hubnav.py --restart`, then `cpubench.py` over the idle45 / walk30 macros):
  main-thread CPU per frame 13.84 -> 13.1-13.2 ms idle, 13.08 -> 12.5-13.0 ms walking; idle fps 56.4-57.6 -> 57.3-58.7
  (the frame is still GPU-bound next to core 0, so fps moves ~1). Hub idle sits at the 60 fps cap once the hub has
  settled for ~10 min (main thread 11.9 ms), so compare fresh loads only, and compare CPU per thread, not fps.
- `-DLSW_GAME_LTO=ON` (default OFF): left as an option, not the default. Every link would re-optimise 3.4 GB of bytecode,
  turning each runtime-only rebuild (4 min today) into a game-code rebuild (25 min). Try once with a result worth it.
- `-DLSW_GAME_PGO=generate|use`: profile-guided optimisation. The instrumented build (its own tree:
  `LSW_BUILD_DIR=build_pgo LSW_CMAKE_ARGS=-DLSW_GAME_PGO=generate switch/build.sh`) counts edges with plain, racy updates
  (`-fprofile-arcs -fprofile-update=single`; `-fprofile-correction` at use time tolerates the races, and the
  value/indirect-call profiling of `-fprofile-generate` made the text 3.5x and did not link) and
  writes one `game_N.gcda` per unit flat into `sdmc:/lswtcs/` on `usblink.py cmd pgodump` (`pgodump reset` also clears
  the counters). GCC embedded the PC build directory in each unit (backslashes, then `/GameCode.dir/unity/game_N.gcda`;
  only `/` separates, so that path is one component); `GCOV_PREFIX=<data dir>` and `GCOV_PREFIX_STRIP=3`, set at startup
  in platform_switch.cpp before env.txt, strip it. The layout is flat because this libgcov has no mkdir: with the
  first layout (`pgo/GameCode.dir/unity/`) the dump "succeeded" in 23 ms and wrote nothing, since a directory that
  does not exist is a silent skip. `switch/tools/pgo_pull.py` pulls the profiles over the link into `<build>/CMakeFiles/GameCode.dir/unity/`,
  which is where a `-DLSW_GAME_PGO=use` build of the normal tree reads them (`-fprofile-use` without a path = next to
  the object). Profile the hub idle and walk macros plus a level; a profile from the wrong build is rejected by GCC
  (`-Wno-missing-profile` keeps units without one quiet, `-fprofile-correction` tolerates the racy counters).
  **Result 2026-12-22**: hub idle+walk profile on the six hot units (121-126), use build clean, profile verified
  applied (85-90 % of those units' functions changed size; `sub_8231ED30` 4.9 → 7.6 KB; units 127-132 without a
  profile grew 0.3-0.75 MB each from `-fprofile-use`'s unroll/peel on guessed probabilities). Main thread 13.16 ms
  idle / 12.59 ms walk vs 13.14-13.20 / 12.49-12.99 for plain -O3: no gain, inside the noise. Not adopted;
  `switch/builds_keep/lswtcs_pgo.{nro,elf}` and `switch/pgo/*.gcda` kept, `switch/build` reset to plain -O3.
- Native `sub_8248D6A8` (LSWTCSRuntime/source/native_tblfind.cpp): the 2048-record handle-table scan that was 2.8 % of
  the main thread. The table is untouched; a 4096-slot direct-mapped cache remembers the record index per (table, key)
  and is trusted only after re-checking the record's flag and key, so a freed or reused record costs one compare and
  falls back to the original scan on host pointers. r9/r10 are reproduced because the recompiled callers read them
  back. `LSWTCS_TBLFIND=0` runs the guest function; `[TBLFIND] calls/hits/scans/notfound` lines report the hit rate.
  The first-match rule holds because the insert path (sub_8248E858) searches before inserting, so in-use keys are
  unique. Sampler check (`LSWTCS_SAMPLEPROF=1`, `touch sampleprof_reset`, idle45, `get sampleprof.txt`,
  `nxprof.py --id 0`): the guest function was 1.9 % of the main thread with `LSWTCS_TBLFIND=0`, the native one is 0.2 %
  with it on, i.e. ~0.2 ms per frame; the per-thread CPU timer cannot see a change that small (noise ~0.2-0.3 ms).
- `switch/tools/cpubench.py <macro> [label]`: CPU per frame per host thread (the link's `threads` table before and after
  the macro, divided by the frames `fstat` counted). `hubnav.py` tells the scenes apart by live texture count now
  (`tex=` in [STAT]: title ~51-56, hub 170-250 at spawn), because the replay time includes the vsync wait.

## 3. GPU: bandwidth, not shading

### 3.1 The numbers that decided it

`[GLGPU]` for a normal hub replay before the resolve change, GPU 19.4 ms:

| item | GPU ms | pixel share (PIXELS OFF delta) |
|---|---|---|
| 477 plain draws | 10.0 | ~8 |
| 12 full-screen "rect" passes + 47 quads | 4.1 | ~3.7 |
| 21 resolves (12 real copies) | 2.1 | n/a (copies) |
| 9 texture-source blits (stitched composites) | 2.1 | n/a |
| present blit | 0.9 | n/a |
| fixed per-draw (state, UBO, texture binds) | ~2 | |

Single items: a 1-tap full-screen blended pass at 1280x704 costs 1.4 ms (0.65 Gpx/s); a 1280x320 copy 0.2 ms
(2 Gpx/s); the half-resolution deferred-lighting pass (640x704, 880 rects through a geometry shader, 4 taps and a
loop) 1.3-1.8 ms. Those are LPDDR4-at-1331-MHz numbers (about 21 GB/s peak, ~10-16 GB/s achieved), not shader-core
numbers. The fixed per-draw cost is small since the nouveau constant-buffer flush fix (HANDOFF_2026-10-11_gpu.md).

### 3.2 Tile resolves straight into their parent target (build39/40, -1.6 ms GPU)

The game renders its lighting and depth buffers in three screen tiles (EDRAM) and resolves each tile to a sub-address
of one 1280x704 buffer (base, base + 288 rows, base + 576 rows). `gl_rt.inc` gave every sub-address a resolve target
of its own and `texture_source` stitched them into a composite with three more full-width blits per buffer per frame:
9 blits, 2.1 ms, every frame, for nothing. Now `resolved_parent` finds a target whose rows contain the destination
(same format, `(dest - base) % row_bytes == 0`, rows fit) and the resolve writes into it at the row offset; the fetch
then finds a 1280x704 target of exactly its size and samples it directly. `LSWTCS_GLSUBRESOLVE=0` restores the old
path. Two things the first version got wrong, both visible on the console within a minute of play:

- The dead-work rule (`dest_dead`: a destination nothing sampled for 120 replays stops being copied) saw the
  sub-addresses as never sampled, because only the parent's address is noted when a draw samples it. The lower rows of
  the lighting buffers then never refreshed (bottom half of the shadows stale / the top half's shadows repeated). Fix:
  the parent keeps the list of pieces written into it and a use of the parent is a use of each piece.
- The probe that detects CPU reuse of the memory under a target must hash the parent's base, not the piece's.

### 3.3 Present

The window swap is `eglSwapBuffers` with swap interval 1 and the render thread blocks in it; with one frame in flight
the vsync wait propagates back through the CP thread's post to the main thread's fence wait. `present_frame` is a
same-size flipped `glBlitFramebuffer` (0.9 ms of GPU, GL_LINEAR -> GL_NEAREST made no difference).

---

## 4. What is left between here and a locked 60 (ranked)

> 2026-12-22 update: see `HANDOFF_2026-12-22_60fps.md`. The CP split, the kick hook, the discovery that a thread
> waiting inside nvservices makes its core unusable for the CP thread (hence `LSWTCS_GLTHREAD=0`), the tile-skip
> register exemptions and the direct present moved the hub from 52.9 to 56.7-57.0 fps; the GPU (16.8-17.2 ms,
> ~8 ms of it full-screen pixel passes) is now the wall. Item 1 below (EMC clock) stays the user's decision.

1. Memory clock. EMC 1331 -> 1600 MHz (stock docked rate) is +20 % bandwidth on a bandwidth-bound frame; the console
   already runs CPU 1581 / GPU 768 (sys-clk or similar). `LSWTCS_CLK_EMC=1600` (also `_GPU`, `_CPU`, in MHz) asks
   clkrst for it at boot (opt-in, `platform_switch.cpp lsw_clocks_setup`; `[NX] clocks` lines report what the system
   granted, at boot and every 1800 replays). Heat and battery are the user's decision.
2. The remaining copies: three full-screen resolves of the main scene per frame (two colour, one depth, ~1.2 ms),
   nine tile copies (~1 ms) and the present blit (0.9 ms). The structural fix is render-target aliasing (draw straight
   into the resolve texture when the EDRAM surface's only consumer is that resolve); the cheap ones are presenting
   from the render target rows directly, or drawing the final composite into the window buffer.
3. Full-screen pixel passes (~3.7 ms): the deferred-lighting rects pass and the DOF/fog composite are compute-heavy
   (4 ns/px); try `NV50_PROG_USE_NIR=1` (runtime A/B, never measured for GPU time) and `spirv-opt` before spirv-cross.
   The alpha-to-mask `gl_SampleMask` write Xenia's translator emits in every pixel shader forces late depth on
   NVIDIA; a variant without it for draws whose RB_COLORCONTROL has alpha-to-mask off would restore early-Z.
4. CPU chain, once the GPU is under budget: main 13 ms + the honest present-throttle round (2.3-3 ms) + the render
   worker's kick latency. Levers: CP record cost after the page write-watch (§2.4, done: record ~4.5 ms, of which
   prepare 2.2), memcmp of 4 KB float blocks when dirty, memset of the 4 KB zero padding of 256-entry blocks,
   main-thread guest code (`LSWTCS_SAMPLEPROF=1` + `nxprof.py --id 0`).
5. Levels and cutscenes have their own GPU profile (Negotiations start was 34 ms of GPU in October); repeat §3.1 there
   with the bench macros before claiming 60 anywhere but the hub.

---

## 5. The USB live link

`switch/source/usb_link.cpp` on the console (libnx usbComms, enumerates as 057E:3000), `switch/tools/usblink.py` on the
PC (pyusb + libusb; one-time Zadig WinUSB driver on the 057E:3000 interface; details in `switch/tools/USBLINK.md`).
The game runs normally with the link up; the log streams live and files move both ways while it runs. DBI/MTP is not
needed any more (and must not run at the same time, it owns the USB port).

Commands (`usblink.py --quiet <mode> ...`; `--quiet` suppresses the live log for scripted use):

| mode | what it does | notes |
|---|---|---|
| `tail` / no args | live log + a `[STAT]` line per second | interactive: type commands |
| `cmd <text>` | one device command, prints the `[RESP]` | `fstat`, `fstat reset`, `stat`, `threads`, `shot`, `report 1`, `grep <text>`, `touch <trigger>`, `ls [dir]`, `set K=V`, `env`, `hello`, `restart` |
| `get <file> [local]` | pull a file from sdmc:/lswtcs while the game runs | `trace.log` (RAM trace), `stdout.log`, `shot_N.png`, `sampleprof.txt`, `hang.log`, `glprogs2/<key>.glsl3` |
| `put <local> [remote]` | push a file | `env.txt`, the NRO |
| `restart` | `appletRestartProgram`: forwarder -> hbl -> the NRO on the SD; the tool waits and reconnects | |
| `deploy <nro>` | put + restart + reconnect (~10 s push at 11 MB/s + ~25 s boot) | the old NRO is renamed, never deleted |
| `pad <buttons> <ms> [--l x y] [--r x y]` | hold buttons / sticks for ms | `pad PLUS 150`; names A B X Y L R ZL ZR PLUS MINUS UP DOWN LEFT RIGHT LSTICK RSTICK joined with `+` |
| `macro <file>` | `press`, `stick`, `wait`, `waitlog <ms> <text>`, `mark <text>` lines | `switch/tools/macros/title_to_hub.macro` |
| `bench <macro> [--csv out]` | `fstat reset`, run the macro, print frames / fps / p50 p90 p99 / max, per-second CSV | |

Triggers (`cmd touch <name>`): `shot_now` (screenshot + `[GLDRAWCAP]` per-draw log + resolve dump), `cptrace`
(60 ms CP timeline), `sampleprof_reset`, `cbpad`. The capture combo on the pad (ZL + ZR + click R) does `shot_now`
plus a guest memory snapshot.

Protocol: 16-byte little-endian header `{magic 'LSWU', type, len, aux}` then `len` payload bytes, each as one bulk
transfer. PC -> console: 1 CMD (text), 2 DATA (put payload). Console -> PC: 10 LOG, 11 STAT, 12 RESP, 13 FILE_INFO,
14 FILE_DATA, 15 FILE_END (crc hex; aux 1 = open failed). Device payloads are never a multiple of 512 bytes, so a tool
that starts mid-stream resynchronises on the next header. Console side: a reader thread, a writer thread and a sync
thread on core 1; the log ring is written through a separate buffer so a large `get` does not stall the game's log.

Operational facts learned the hard way:

- Only one `usblink.py` may hold the interface. A stuck one (an empty file name in `get ""` hung it once) gives every
  later call "Access denied": find and kill it (`Get-CimInstance Win32_Process | ? CommandLine -match usblink`).
- The tool occasionally segfaults in libusb right after a restart/reconnect; the device is fine, repeat the call.
- The device drops off the bus for ~1 s after each tool process closes; put a sequence in one macro.
- Since 2026-12-21 the macro's first PLUS at the title screen is often not registered (cause unknown). The scripted
  loop checks the last `[GPUPROF] draws=` (title ~30-70, hub ~800) and falls back to `pad PLUS 150`, 4 s, then the
  menu part of the macro.
- A ~1.2 MB `get` was followed by a full freeze twice (link and SD log both dead). Open; the `[HANG]` watchdog writes
  `sdmc:/lswtcs/hang.log` (thread dump) when the render thread stops making progress, pull it after a freeze.

The scripted measurement loop used all session (bash, from the repo root):

```
U="python switch/tools/usblink.py --quiet"
$U deploy switch/build/lswtcs.nro; sleep 10
$U macro switch/tools/macros/title_to_hub.macro          # fallback: $U pad PLUS 150; sleep 4; $U macro menu_to_hub.macro
$U cmd "fstat reset"; sleep 45; $U cmd fstat             # frames / avg fps / p50 p90 p99 / max
$U get trace.log out.log                                 # [GPUPROF] [SCHEDPROF] [CP] [CPTRACE] lines (strip NULs: tr -d '\0')
$U get stdout.log out_stdout.log                         # [GLGPU] [GLSPAN] [GLPROF] [GLDRAW] [NX] lines
```

---

## 6. Controller mapping and input injection

`switch/source/win32_switch.cpp nx_xinput_get_state`: the game reads an XInput pad; the shim fills it from libnx
`padGetButtons` / `padGetStickPos`, one player, standard npad style.

| Switch | 360 pad (XInput bit) | note |
|---|---|---|
| B (bottom) | A 0x1000 | face buttons by position (user's choice): confirm is the bottom button |
| A (right) | B 0x2000 | back |
| Y (left) | X 0x4000 | |
| X (top) | Y 0x8000 | |
| L / R | LB 0x0100 / RB 0x0200 | |
| ZL / ZR | left / right trigger (0 or 255) | digital |
| Plus / Minus | Start 0x0010 / Back 0x0020 | |
| L-stick / R-stick click | 0x0040 / 0x0080 | |
| d-pad | 0x0001 up, 0x0002 down, 0x0004 left, 0x0008 right | |
| left stick | lx, ly | as is |
| right stick | rx, -ry | pitch inverted (user's choice), clamped so -(-32768) cannot overflow |
| ZL + ZR + click R | capture combo | screenshot + per-draw log + resolve dump + memory snapshot, at most once per 3 s |

Injection (`lsw_pad_inject`, from the USB `pad` command and macros): the injected button bits are OR-ed into the real
pad's bits and the injected stick positions replace the real ones for `ms` milliseconds, inside the same
`nx_xinput_get_state` call, so the game cannot tell them from the pad and the real pad still works for the user. Macro
button names are Switch names; the position mapping applies, so `press B` is the 360's A (confirm).

---

## 7. Diagnostics cheat sheet (env.txt lines; all off in the play env)

| env | output | cost |
|---|---|---|
| LSWTCS_TRACE=1 | RAM trace `trace.log` (`get trace.log`): `[GPUPROF]`, `[SCHEDPROF]`, `[CP]`, `[CPTRACE]`, `[GSPIKE]` | none visible |
| LSWTCS_SCHEDPROF=1 | `[SCHEDPROF]` every 5 s: turn share / CPU share per guest thread, IDLE | none visible |
| LSWTCS_GLDIAG=1 | `[GLPROF]` per 60 replays (render-thread stages, state changes, blits), `[GLDRAW]` counts, `[CPULOAD]` | small |
| LSWTCS_GLGPUSPAN=1 | `[GLSPAN]` GPU frame p50/p90 per 60 frames | none visible |
| LSWTCS_GLGPUPROF=120 (+ LSWTCS_GLGPUSPLIT=2) | `[GLGPU]` per sampled replay: kinds, programs, items, resolves | a glFinish every 120th frame |
| LSWTCS_SAMPLEPROF=1 | `sampleprof.txt` every 20 s; `python switch/tools/nxprof.py sampleprof.txt -n 40 --id <sched id>` symbolises with `switch/build/lswtcs.elf` | 0.2-1.7 s stall per dump: never for frame-time runs |
| LSWTCS_SPIKEMS=30 | `[GSPIKE]` for every frame longer than 30 ms with the per-thread deltas | none |
| LSWTCS_HANGMS=400 | `[HANG]` render-watchdog stall dumps at 100 ms polling | none |
| LSWTCS_CPTHREAD=1 | the CP thread (§2.2); `LSWTCS_CPTHREAD_CORE/PRIO`, `LSWTCS_CPTHREAD_THROTTLE=0` (unsafe skip, A/B only) | |
| LSWTCS_FRAMELOG=0 / 1 | per-frame log to the SD | SD writes |
| LSWTCS_CLK_CPU/GPU/EMC=<MHz> | clkrst requests at boot, `[NX] clocks` reports | heat |
| LSWTCS_PAGEWATCH=1 | page write-watch instead of per-frame vertex hashing (§2.4): `[PAGEWATCH]` self-test, `[GPUPROF] write-watch:` | a fault per newly written static page |
| LSWTCS_PAGEWATCH_MAX=<pages> | cap on read-only pages (default 4096) | kernel memory blocks |
| LSWTCS_ALIASMAP=0 | 512 MB guest range as code memory again (no write-watch possible) | |

Sched ids: 0 main, 1 audio render (827DB318), 6 game render worker (822D2AB0); the CP thread's id is printed in
`[CP] thread running`. Core map: guest threads core 0; render thread, XMA worker, USB threads core 1; CP thread,
glthread worker, audio output, SD flusher, watchdog/sampler core 2. Horizon scheduling: a higher-priority thread
preempts at once, equal priorities are not time-sliced, so two busy threads at one priority on one core serialise.

---

## 8. Checklist for the next title

1. Build the measurement env first (§7 without SAMPLEPROF) and get `fstat` numbers at three places: a hub, a level
   spot, a cutscene. Record `[GLSPAN]` and `[SCHEDPROF]` there. Decide per place whether the GPU or core 0 is the limit.
2. If core 0: turn on the CP thread, then watch the three wait hooks' counters in the `[CP]` lines (`calls / free /
   forced`); a wait that is mostly "forced" is a fence the game never kicks, and the forced store must stay behind a
   full walk round. Verify correctness with dynamic effects (particles, cloth, water) on hardware, not only with a
   hub screenshot.
3. If GPU: `[GLGPU]` with SPLIT=2. Count copies first (resolves, texture-source blits, present): every one is
   bandwidth at ~2 Gpx/s. Look for stitched composites and sized views (the resolve rules in `gl_rt.inc` are
   address-driven and a title's buffer layout decides whether they fire). Then the full-screen passes by program.
4. Keep the sampler off during frame-time runs; keep `[GPUPROF]` on, it is free.
5. Every change: one build, deploy over the link, same macro, same 45 s, same place. Keep the screenshot.
