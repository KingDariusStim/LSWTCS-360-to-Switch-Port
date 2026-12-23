# Playbook: taking a recompiled NU2 (TT Games) Xbox 360 title to 60 fps on Switch hardware

Written 2026-12-22 from the LEGO Star Wars: The Complete Saga (LSWTCS) port, for whoever ports a sibling title (LEGO
Star Wars II, III, Indiana Jones, Batman: same NU2 engine, same D3D/PM4 habits). It is the performance chapter only:
the state the LSWTCS console build is in, every change that moved the frame time and by how much, the method and tools
that made each measurement, and the order to do it in. The general port (recompiler defects, kernel HLE, boot gates,
shader pipeline) is `PORTING_MASTER.md`; the detailed engineering of each performance change is
`PORTING_60FPS_AND_TOOLS.md`; dated measurements are in `HANDOFF_2026-12-2*.md`. This file cites them and does not
repeat their code-level detail.

All numbers: Switch Lite / handheld clocks CPU 1581, GPU 768, EMC 1331 MHz (clkrst), Mos Eisley cantina hub, 45 s idle
at the spawn point or a 30 s walk, unless named otherwise. "Main thread" = the guest's main thread as the runtime runs
it on core 0.

---

## 0. Where LSWTCS stands and how it got there

| date | state | hub idle fps | frame p50 / p99 ms | limiter |
|---|---|---|---|---|
| 2026-10-07 | first hardware runs, D24S8 fix, glthread | ~20-30 (levels 34 ms) | | everything |
| 2026-10-11 | nouveau constant-cache flush fix, untiling, register locals | level 27.9 ms; hub ~40 | | GPU + core 0 |
| 2026-12-20 | sync PM4 walk on core 0 | 45.3 | 22 / 25 | core 0 |
| 2026-12-21 | CP thread (PM4 walk + record on core 2), honest fences | 50-52 | 19 / 21-25 | core 0 + GPU |
| 2026-12-21 | tile resolves into the parent target, dead-resolve skip | 53-55 | 17-18 / 22-23 | GPU 17.8 ms |
| 2026-12-21 | page write-watch replaces per-frame vertex hashing | 54.0 (from 48.7 same env) | | GPU, CP chain |
| 2026-12-22 | CP split, glthread off (core isolation), kick hook | 56.7-57.0 | 17 / 22 | GPU 16.8-17.2 |
| 2026-12-22 | two frames in flight (FRAMEQ=2), null draws skipped, direct present | 59.3-59.7 (vsync-capped when settled) | 16 / 21 | GPU 15 ms and core 0 16 ms, both at the budget |
| 2026-12-22 | -O3 game code, native handle-table lookup | fresh load 57.3-58.9 (walk 58-59); settled hub 60.0 | 16-17 / 21-22 | same; main thread 13.1 ms CPU |

Per-frame cost of the chain today (hub, fresh load): guest main thread 13.1 ms CPU on core 0 plus ~3 ms of other guest
threads serialised behind it; CP thread 5-6 ms on core 2; render thread ~10 ms wall on core 1 (half of it waiting on
the driver); GPU 14.8-15.3 ms p50, bandwidth-bound. The frame is the maximum of those plus vsync, so the hub is at
or just under 60 and every further millisecond has to come off **both** core 0 and the GPU.

Known remaining frame-time defects: one 100-160 ms frame per ~35 s in the hub (not the SD log, see §5.3); shader
compiles on first sight of a program (bounded by `LSWTCS_GLWAITMS=40`, draws appear a few frames late instead);
first-sight texture decode bursts (0.2-0.6 s on entering a new area; 3.2 s on the hub's first frame); title-screen
choppiness during the first 2-3 minutes while 1289 saved programs precompile.

---

## 1. Before any performance work

These are preconditions, not optimisations. Without them every measurement is noise and every change a lottery.

1. **A deterministic cooperative scheduler for the guest threads** (PORTING_MASTER §5): one guest thread runs at a
   time (the "GIL"), fixed ids, blocking waits off the rotation (`LSWTCS_BLOCKWAIT`), virtual clock, SPINGUARD. Aim
   for bit-identical runs. All the Switch performance work below was done on top of this; dropping the GIL for true
   guest multithreading is still future work and is the largest remaining CPU lever (§6).
2. **Recomp hygiene and the register-model regeneration** (PORTING_MASTER §2, §1.1): the `*_as_local` passes
   (`tools/pass_livein_regs.py`, `pass_vec_locals.py`, `pass_arg_locals.py`) are worth ~19 % in Eden and 7 % of the
   main thread on hardware. Run them before measuring anything else, and check that the output still carries their
   markers (`// LSW_ARGLOCAL_PASS`, `// LSW_VECLOCAL_PASS`) before every build.
3. **The platform layer facts that are not optional on hardware** (PORTING_MASTER §10.1-10.2): the guest window as
   mapped memory the kernel will let you protect (`AliasCodeData`, needed for the page write-watch), the IPC rule
   (never hand the kernel a buffer inside the guest window: 0.8 MB/s and freezes), rpmalloc with the right thread id
   register and a yielding spinlock (a priority-inversion deadlock froze the game 10-35 s into every run until the
   spin yielded), big buffers freed on the thread that allocated them.
4. **The shader pipeline shipping its programs** (PORTING_MASTER §7): the runtime compiles the game's own ucode; a
   saved program list precompiled at boot (1289 programs for LSWTCS) is what keeps revisited areas stall-free. Keep it;
   bound the first-sight compile wait instead of removing the precompile.

---

## 2. The measurement kit (build this first, it paid for itself within a day)

Everything in `switch/tools/` and `switch/source/usb_link.cpp`; details in `PORTING_60FPS_AND_TOOLS.md` §5-§7.

| need | tool | how |
|---|---|---|
| see the game's log while it runs, no card swap | USB live link (`usblink.py tail`) | libnx usbComms 057E:3000, WinUSB via Zadig; one `usblink.py` process at a time |
| frame-time distribution | `usblink.py --quiet cmd "fstat reset"` ... `cmd fstat` | presented-frame histogram: frames, avg fps, p50/p90/p99/max |
| per-second health | `[STAT]` line (fps, replay ms, rtwait, progq/built, tex, rt, heap/proc) | `tail`, `stats`, hooks in `bench`/`hubnav` |
| reproducible place | `hubnav.py --restart` + `macros/hub_idle45.macro`, `hub_walk30.macro` | restart, navigate to the hub spawn (scene detection by live texture count), 45 s still / 30 s walk |
| fps + histogram per macro | `usblink.py --quiet bench <macro> [csv]` | the standard A/B unit |
| CPU per frame per host thread | `cpubench.py <macro> [label]` | `threads` table before/after the macro, divided by frames: the metric once fps hits the vsync cap |
| where the main thread's time goes | `LSWTCS_SAMPLEPROF=1`, `touch sampleprof_reset`, `get sampleprof.txt`, `nxprof.py --id 0 --elf <that build's elf>` | guest functions by share; keep a copy of every build's elf (`switch/builds_keep/`) or the symbols lie |
| GPU time per frame and idle gap | `LSWTCS_GLGPUSPAN=1` → `[GLSPAN]` | timestamps are ticks x625/384, not ns |
| GPU cost per draw kind / program / copy | `LSWTCS_GLGPUPROF=120`, `LSWTCS_GLGPUSPLIT=2` → `[GLGPU]` | pixels-off / verts-off / UBO / tex / state variants price each part |
| CPU chain stages | `LSWTCS_TRACE=1` → `[GPUPROF] per frame`, `cpu per frame`, `[CPTRACE]` | walk, record, replay, cpwait, limiter idle, fence waits, 60 ms event timeline |
| kernel calls that stall a core | `[NXSVC]` every 5 s (always on) | per call kind: count, total, max, slow calls per core, and the worst call's thread # and caller offset (addr2line) |
| who is on which core/priority | `cmd threads` → `[THREADS]` | CPU % per host thread over the window |
| a frame's picture | `cmd shot`, `get shot_N.png` | never bench right after a shot (its capture stalls one replay ~2.8 s) |
| what a frame drew, with which shaders | `cmd shot` also writes `[GLDRAWCAP]` (one line per draw: program, prim, count, blend, textures) to `stdout.log` and the frame's GLSL to `sdmc:/lswtcs/capglsl/<key>.vert|frag|geom` | the visual-bug bisect unit: capture the bad and the good state and diff the lists (see the rules below) |

Rules that cost time when ignored:

- **Fresh load vs settled.** The hub idles at the 60 fps cap after ~10 minutes (main thread 11.9 ms) and at 56-59 fps
  right after loading (main thread 13-13.8 ms). Compare fresh loads with fresh loads (`hubnav.py --restart` before
  every run), or settled with settled, never across.
- **At the cap, measure CPU per thread per frame, not fps.** `cpubench.py` noise is 0.2-0.3 ms; anything smaller
  needs the sampler (a function's share before/after), as the native table lookup did (1.9 % → 0.2 %).
- **The sampler's dump stalls the game** 0.2-1.7 s every 20 s. Never in a frame-time run.
- **The `replay=` number in `[STAT]` includes the swap's vsync wait**: it reads 11.5 ms at a title screen with 31
  draws. Scenes are told apart by live texture count (`tex=`: title ~56, hub 170-250 at spawn, 460 after a long
  session), which is what `hubnav.py` uses.
- **One elf per build.** Symbolising a profile with another build's elf gives confident nonsense (a 67 % `decode_utf8`
  render thread once).
- **Boot-to-boot variance is ±1 fps**; a lever under 1 fps needs the CPU-per-frame or sampler method.
- The link tool segfaults in libusb now and then at exit (after a restart); the device is fine. Only one process may
  hold the interface. The console drops off the bus ~1 s after a tool exits.
- `usblink.py deploy`'s restart raced a launch the user had just started and rebooted the console to hekate once;
  push with `put` and restart separately, or let the user relaunch.
- **`[STAT]` lines exist only on the link.** A stutter the user reports after the fact cannot be reconstructed from
  `stdout.log` (only `[GLSTALL]` survives there, and only above the threshold). Run `tail` into a file during play
  sessions, or tee the per-second line into the log (owed for LSWTCS).
- **Sources mix CRLF and LF** (gl_backend.cpp, kernel_stubs.cpp, platform_switch.cpp and the headers are CRLF;
  gl_bridge.cc, gl_rt.inc, usb_link.cpp LF). A patch script must normalise line endings for matching and restore them
  on write, or its "found 0 times" is the endings, not the code.
- **Bisecting a visual bug the frame counters cannot see** (the force-particle cycling, 2026-12-21, four runs): one
  knob per run, the user's eye as the detector ("still cycles" / "looks correct" after the hub macro, ~2 min a run),
  and a `shot` of the bad and the good state. **Identical `[GLDRAWCAP]` lists for a wrong and a right frame mean the
  draws read different bytes, not that the draw stream differs**: then read the vertex shader in `capglsl/` to see
  where the attribute comes from. A colour from a constant points at the constant-block reuse path; a colour from a
  vertex stream (fetch constant) points at vertex residency (the stale-page replay of 3.2). That reading saved
  bisecting the CP thread and the resolves a second time.
- **`resdump_now` never during play.** Its PNG writes hold the render thread ~5 s; that stall is what exposed the
  wait-cap freeze (3.1). `shot` alone costs 1.6-2.8 s and is safe.
- **Large pulls while the user plays**: two freezes on 2026-12-20 followed a `get` of ~1.2 MB within seconds (guest
  `turn=-1`, link and SD log dead, RAM trace alive; open, see 5.8). Pull logs over 1 MB at the title or at the hub
  spawn with nobody playing, or accept a relaunch.
- **Where each line lands**: `[GPUPROF]`, `[SCHEDPROF]`, `[CP*]`, `[CPTRACE]` go to `trace.log`; `[GLGPU]`, `[GLSPAN]`,
  `[GLDRAWCAP]`, `[NX*]`, `[HANG]`, `[GLSTALL]` to `stdout.log`. The SD copy of `trace.log` lags the run by minutes
  (buffered), `stdout.log` is current. Pulled files carry NUL runs (`tr -d '\0'`), and `cmd ls` reports 0 bytes for a
  live log that `get` fetches whole.
- **`env.txt` is read at launch.** A pushed env takes effect at the next launch, never in the running instance; after
  a `put`, verify with `get` and a byte compare rather than trusting the device-side print (it hung once).

---

## 3. CPU side: the levers in the order they paid

Each item: what it was, the measured effect, the knob, the trap. The engine habits that make them necessary are the
same across NU2 titles; the addresses are LSWTCS's.

### 3.1 Get the GPU command work off the guest's core (45 → 52 fps)

The 360 had a GPU command processor beside the CPU; in the port the PM4 walk (ring + IBs → register state → draw
records with constant and vertex snapshots) is host code. Inside the guest's VdSwap/fence hooks it cost ~7 ms of a
22 ms frame on core 0. The **CP thread** (`LSWTCS_CPTHREAD=1`, kernel_stubs.cpp `cp_thread_main`) runs the walk on
core 2, polling the ring write pointer and woken by a one-line kick hook in the recompiled kick function. Frame posted
to the render thread from the SWAP packet. Priority 0x2B above the GL worker (0x2D → 0x2B was +1.6 fps).

The hard part is **honest fences** (PORTING_60FPS §2.3). A synchronous walk could "lie" (store "GPU caught up" after
walking); an asynchronous CP cannot, because the game then rewrites dynamic vertex buffers the CP has not recorded
yet: broken particle effects and black flashed frames on hardware. Rules: CP writes go to GPU-physical addresses as on
the console; the ring GET write-back is the read pointer modulo the ring; the three guest wait hooks (fence, ring
space, phase) check the game's own exit condition, then wait off the rotation until a full walk round has completed,
and only then store. The present throttle (D3D waits for a fence this very thread kicks only after the wait) ends
unsatisfied after one round: that round is what makes the store safe. Never put a short timeout on the guest's wait
for the CP (a 100 ms cap turned a 5 s render stall into a permanent freeze of empty frames). Verify with particles,
cloth, water on hardware, not a hub screenshot.

### 3.2 Stop reading guest memory to find out whether it changed (48.7 → 54.0 fps)

Vertex residency needs to know which guest pages changed since the last frame. Hashing every page every frame cost
3.1 ms of CP time, latency-bound (4.5 MB of cold reads at 1.6 GB/s while the GPU saturates DRAM; XXH3 → CRC32C changed
nothing, a 1 KB-ahead `PRFM PLDL1STRM` prefetch gave 2.4 ms). Hashing only every 4th frame was wrong and visibly so
(particle pools are rings; a page rewritten on an off frame replayed last lap's particles). **Rule: a shortcut that
trusts guest memory to be unchanged must be backed by a write notification, not by age.**

The fix is the **page write-watch** (`LSWTCS_PAGEWATCH=1`): a page stable for 8 frames is made read-only with
`svcSetMemoryPermission`; the guest's first store faults; our exception entry marks it dirty, restores write and
re-executes the store (4 µs). Needs the guest range mapped as AliasCodeData (`svcMapProcessCodeMemory` +
`svcSetProcessMemoryPermission`), an exception entry that resumes the faulting instruction, and a cap on protected
pages (`LSWTCS_PAGEWATCH_MAX`, default 4096: each one splits a kernel memory block). Self-test on the first page.
Record cost 7 → 4.5 ms; 0-0.2 faults per frame in the hub.

### 3.3 Split the walk and keep the CP thread's core free of driver waits (52.9 → 57 fps)

`LSWTCS_CPSPLIT=1`: pass 1 parses PM4 and journals register writes in the walk; pass 2 (record) runs between kicks.
By itself it did not shorten the guest's fence waits. The gain came from the **finding of the night**: `[CPTRACE]`
showed the CP's 250 µs sleeps returning 1-6 ms late whenever a GL thread shared its core, at any CP priority. While
one of our threads waits inside nvservices (GPU/vsync waits in the driver), its core is unusable for anything else of
ours. So the thread that does the driver waits must not share a core with the CP thread: `LSWTCS_GLTHREAD=0` (mesa
glthread off; the render thread on core 1 does the driver work itself, replay wall 8.7 → 13.7 ms, and the CP on core
2 is left alone). There is no spare core: core 0 is the guest, 1 the render thread, 2 the CP.

### 3.4 Two frames in flight (57 → 59.7 fps)

With one frame in flight the CP blocked ~4 ms per frame at the swap publish waiting for the renderer, kicks queued
behind it, the guest's fences waited on those, and the GPU idled 3-4 ms between frames. `LSWTCS_FRAMEQ=2`: the
renderer replays N+1 on the CPU while the GPU runs N; the publish never waits; guest fence waits 3.5 → 0.8 ms; the
chain is paced by vsync. One frame of extra latency; a frame published before the renderer took the previous one
replaces it (counted). Validate in menus and cutscenes too (still owed for LSWTCS; fallback `LSWTCS_FRAMEQ=1`).

### 3.5 Compiler and native code on the recompiled game (main thread 13.8 → 13.1 ms, then per function)

- **-O3 on the game code** (`-DLSW_GAME_OPT=-O3`, default since 2026-12-22): main thread 13.84 → 13.1-13.2 ms per
  frame idle, 13.08 → 12.5-13.0 walking; build +15 %, same 5.9 GB peak per unity unit. Note: `PORTING_MASTER.md` §1
  records that -O3 **miscompiled** the recompiled code under Clang 19 on PC (0 of 6 runs rendered); the devkitA64
  GCC 15 -O3 build ran the hub for an hour of benches. Keep an A/B binary and look at the picture after any flag
  change; clean-rebuild when changing optimisation flags (a part-O3 binary looked like non-determinism for a day).
- **LTO** is an option (`-DLSW_GAME_LTO=ON`), not the default: 21 MB of bytecode per unit, every link re-optimises the
  whole game (~25 min instead of 4 for a runtime-only change). Untested end to end.
- **PGO** plumbing exists (`-DLSW_GAME_PGO=generate|use`, `usblink.py cmd pgodump`, `tools/pgo_pull.py`). Two facts
  for the next title: `-fprofile-generate` made the game text 3.5x (342 MB) through value/indirect-call profiling and
  did not link (TLS relocation overflow); edge counters only (`-fprofile-arcs -fprofile-update=single`) on all 159
  units (+118 MB NRO, +31 MB bss) booted but **died loading the hub**: the process already uses all of its 3285 MB
  (heap 2.4 GB), so a bigger binary starves the guest heap and a failed allocation surfaces as a wild guest pointer.
  Instrument only the hot units (`-DLSW_GAME_PGO_UNITS="121;..."`): the sampler maps 72 % of the main thread's guest
  time to six of the 159 unity units; that binary (118 MB) fits and runs the hub at 54-56 fps. Trap: a weak reference
  to `__gcov_dump` does not pull its libgcov archive member, so the dump command reports "not instrumented"; the
  generate link names the symbols with `-Wl,--undefined=`. Second trap: the aarch64-none-elf libgcov has no mkdir
  (it only links fopen/fwrite), so a `GCOV_PREFIX` path whose directories do not exist is a **silent skip**: the dump
  reports success in 23 ms and writes nothing (the "Skip" message goes to a stderr nobody sees). Point `GCOV_PREFIX`
  at a directory that exists (the data dir) and `GCOV_PREFIX_STRIP=3` so the `game_N.gcda` files land flat; only `/`
  counts as a separator, so the whole Windows build path is one component. **Result (2026-12-22, 17:45): no gain.**
  Profile = hub idle 45 s + walk 30 s + idle 45 s on the six-unit instrumented build (its own cost was small: main
  thread 12.3-13.9 ms/frame, 54-60 fps); dump 8 s, six `.gcda` (1.5 MB); `-fprofile-use -fprofile-correction` build
  with no warnings. The profile was applied: 85-90 % of the functions in units 121-126 changed size (hot ones grew,
  `sub_8231ED30` 4.9 → 7.6 KB, cold ones shrank, net -1.1 MB), and the six units without a profile that
  `-fprofile-use` still compiles with guessed probabilities plus unroll/peel grew 0.3-0.75 MB each (127-132).
  Measured fresh-load hub (`cpubench.py`): main thread 13.16 ms idle / 12.59 ms walk against 13.14-13.20 / 12.49-12.99
  for plain -O3, 53.9-59.1 fps either way: inside the 0.3 ms noise. Edge-profile PGO cannot help code whose cost is
  guest-memory loads/stores and byte swaps rather than branch layout. Kept for reference only
  (`switch/builds_keep/lswtcs_pgo.{nro,elf}`, profiles in `switch/pgo/`); `switch/build` is back to plain -O3
  (the cache reset forces a full game-code rebuild at the next build). For the next title: do the sampler + native
  leaf work before spending a day on PGO.
- **Native replacements, chosen by the sampler**: the CRT (memset/memcpy/stricmp/strlen: memset was 5-10 % of the main
  thread during loads), LZ2K decompression (64 % of the loader thread; load times and cutscene A/V drift), the reverb
  DSP (39 % of the audio thread), and the 2048-record handle-table scan `sub_8248D6A8` (1.9 % → 0.2 % of the main
  thread with a verified index cache, `native_tblfind.cpp`). Pattern: a strong `PPC_FUNC(sub_X)` in a runtime .cpp
  overrides the recompiled weak alias; the callers use the C++-mangled name, so the override must have C++ linkage
  (an `extern "C"` version is unreferenced and dropped by `--gc-sections`). Keep `__imp__sub_X` callable for A/B and
  a check mode. Every native must reproduce the registers the recompiled callers read back (r9/r10 in the lookup).
  After those, the main-thread profile is flat (top 70 guest functions = 52 %, host share 6-8 %): the two VMX-heavy
  routines left (`sub_8231ED30` 3.5 %, `sub_8231D470` 1.9 %) are 1000-3300 recompiled lines each; with PGO measured
  at zero they are the next compiler-side candidates, if any.
- **Smaller items that each measured**: constant-block dirty tracking (reuse the previous arena block when no
  register of the block was written: ~1500 of 3400 blocks per frame); XMA decode off the guest audio thread; never
  `getenv` in walker/record/replay paths (18-21 ms → 1 ms on PC); no 80 KB register-file memcpy per draw; skip null
  draws (72 one-vertex no-PS draws per frame whose VS is a constant position, `LSWTCS_NULLDRAW`); GpScope timers cost
  30-50 ns, do not wrap per-texture calls.

### 3.6 What did not pay on the CPU side

Hashing vertex pages every 4th frame (wrong, see 3.2); `LSWTCS_GLPIPE` (frame-end pipeline on the GL worker: no gain
while GPU-bound, its fence spin starved the audio core); CP priority games against a GL thread on the same core (the
core is lost to nvservices regardless of priority); a 100 ms cap on the guest's CP wait (freeze); the CPU clock alone
while the GPU was the limiter (1683 MHz: +0.8 fps).

---

## 4. GPU side: bandwidth, not shading

The handheld's LPDDR4 at 1331 MHz gives ~21 GB/s peak, 10-16 achieved. Full-screen passes and copies run at
1.5-2 Gpx/s; a 1-tap blended 1280x704 pass costs 1.4 ms, a 1280x320 copy 0.2 ms. The costliest pixel shaders in the
hub are two texture reads and a few multiplies; only one program is ALU-heavy (810 lines, 1.75 ms). **Shader edits
will not move this GPU; fewer and smaller passes and fewer copies will.** Price it with `[GLGPU]` SPLIT=2 before
touching anything.

In order of effect:

1. **nouveau issued a MEM_BARRIER after every UBO bind.** Flushing the constant cache after buffer writes instead
   (`switch/tools/mesa_cbflush_edits.py`, default on) took a level from 34.2 to 27.9 ms (2026-10-11). Edit scripts
   over Mesa must leave each edit's result final or an "already applied" check duplicates code.
2. **Untiling.** The engine renders predicated tiles (EDRAM): the same draws per tile with different scissors (515 of
   810 hub draws were repeats; cutscenes 7200 draws a frame). `plan_untile` draws tile 0 with the scissor extended,
   skips the repeats, shifts the resolves, and replays later tiles' clears. Replay 9.4 → 4.8 ms. The walk-time variant
   (`LSWTCS_TILESKIP`) recognises an IB re-run under another bin select; its register-compare capture is armed only
   after a repeat sighting (1.5 ms a frame when it runs). Registers that differ harmlessly between tiles must be
   exempted one by one (COHER_SIZE_HOST, RB_ALPHA_REF patched into the copy's constants); SQ_INTERPOLATOR_CNTL cannot.
3. **Tile resolves straight into their parent target** (-1.6 ms GPU, -9 blits per frame): the lighting/depth buffers
   are resolved in three bands to sub-addresses of one buffer; give the bands one target and write at the row offset
   instead of stitching three targets with full-width blits every frame. Two traps: the dead-work rule must count a
   use of the parent as a use of every piece (else the lower rows go stale), and the CPU-reuse probe must hash the
   parent's base, not the piece's.
4. **Dead-resolve skip**: a destination nothing sampled for 120 replays stops being copied.
5. **Direct present** (`LSWTCS_DIRECTPRESENT`, default 1): the frame's final full-frame resolve blits straight into
   the window instead of a frontbuffer resolve plus a present blit (0.9 ms). Check it engages (`[GLRT] frontbuffer
   resolves N, presented directly M`).
6. **Fixed per-draw cost** is ~14 µs on hardware (7 µs with pixels off), so draw count is a lever where pixel cost is
   not; after the constant-cache fix the per-draw state cost is small.

What did not pay: `glCopyImageSubData` for resolves (slower than the shader blit on nouveau); `NV50_PROG_USE_NIR=1`
(never reached the title screen, replays of 7 s, then the link died: do not boot with it); shader-level edits of the
full-screen programs (bandwidth, not ALU); `GL_LINEAR` vs `GL_NEAREST` on the present blit.

Facts to carry over: GPU timestamps are ticks at 384/625 of real time (Eden too), sanity-check against the
vsync-locked pause menu; depth targets are D24S8 (4 B) and the D24S8 handling fix is needed on day one; 1x MSAA; the
translator's `gl_SampleMask` write in every pixel shader forces late depth (a variant without it for draws with
alpha-to-mask off would restore early-Z: untested).

What is left on the GPU for LSWTCS (PROPOSALS_2026-12-22_10ms.md): zero-copy resolves (hand the RT texture to the
resolved entry; blocked by render-target height 2048 vs 704-row destinations and the depth format; 1-1.5 ms, a day,
picture risk), half-resolution or merged post-chain passes (~0.5 ms each; price per pass first), the
publish→first-draw gap (`LSWTCS_GLFLUSHN=N` glFlush every Nth draw exists and was never benched), and the clocks
(GPU 921 / EMC 1600 ≈ -20-25 % of a bandwidth-bound frame; the user's decision).

---

## 5. Frame-time stability (the things that are not fps)

### 5.1 First-sight shader compiles
Before reading on: a "shader stutter" on entering a new area is three things in series, and the compile is the one
that is already bounded. Measured on a level entry (2026-12-22): (a) 1.5-2 s on the PM4-walk thread translating 31 new
guest shaders to GLSL (`fps=0 replay=0`, render idle); (b) 1.3-1.7 s on the render thread writing the new shader sets
to the on-card program list (stat/open/write/rename on a 1300-file FAT directory, ~100 ms each; moved to the compile
worker by `LSWTCS_GLPROGSAVE=1`, which took the entry frame from 2062 to 412 ms and the worst second from 0 to 17 fps;
SPIRV-Cross is 85 % of (a): 2.2 s of 2.6 s for 138 stages); (c) 0.3-0.45 s of first-sight texture decode/upload and
render-target creation. Only
after those does the bounded compile wait start. Split a hitch with `usblink.py tail` + `[GLSTALL]`'s `program=
decode= texup=` fields and the `fps=0 replay=0` signature before touching the compile path.
52 minutes of play: 21 stalls, 15.3 s total; 88 % were 57 GL programs the install had never shown, built synchronously
at ~235 ms each with frame and audio held. `LSWTCS_GLWAITMS=40` bounds the wait: past the budget the frame goes out
without the draws whose program is still building (they appear a few frames later). Compile worker placement
matters: a worker on core 0 at 0x3B got no time during gameplay (the GIL-serialised guest owns the core); it lives on
core 1 at 0x2E now, below the render, XMA and link threads. Gameplay verification of the budget in a never-visited
area is still owed. A knob of 80-100 ms is the next value if the pop-in is too visible.

### 5.2 First-sight textures
Decode 893 ms + upload 887 ms for 89 textures on the hub's first frame; 0.2-0.6 s bursts on new scenes. Not covered
by the budget yet; the decode is pure CPU and could move to the CP thread or a worker, the upload must stay on a GL
context, or a skip-and-catch-up policy like the programs'.

### 5.3 The periodic hitch (open)
One 100-160 ms frame every ~35 s in the hub, on every build. The `[NXSVC]` worst-call diagnostic named the only kernel
call of that size: `fsFileWrite` from the USB link's SD log flusher (64 KB every 100 ms; the card takes 55-68 ms once
per 30-40 s). Moving the flusher to core 1 (`LSWTCS_LINKSYNC_CORE=1`) or switching the SD copy of the log off
(`LSWTCS_SDLOG=0`, read from env.txt by the tee itself) removed the slow calls entirely (worst 2 ms) **and the hitch
stayed**. So it is not the SD log; the stall split of an 80 ms replay (`LSWTCS_GLSTALLMS=80`) is the next capture.
Side result: with the SD log off, the 4-11 ms IPCs that completed on the CP's core are gone too.

### 5.4 Horizon scheduling facts that shape all of the above
- Threads of unequal priority on one core are strictly preemptive; equal priorities are **not time-sliced**. Two busy
  threads at one priority on one core serialise (a spinning worker at 0x2C beside audio at 0x2C made audio choppy).
- A thread waiting inside nvservices makes its core unusable for your other threads, whatever their priority (3.3).
- libnx starts every thread on core 0. Pin everything through one trampoline that logs core, priority, function and
  creator (`pinned_start`); `cmd threads` shows the result.
- A spinlock shared across priorities must yield (rpmalloc `_rpmalloc_spin`), or the spinning high-priority thread
  never lets the lock holder run: a deadlock that looks like a random freeze.
- `svcSleepThread(0)` yields only to threads of the **same** priority; to let a lower-priority lock holder run, yield
  with `YieldType_ToAnyThread` (-2) and fall back to a real sleep (rpmalloc's spin does both). A spin that "yields"
  with 0 has not yielded to the thread it is waiting for.
- IPC from a buffer inside the guest window is refused and silently retried in small pieces at 0.8 MB/s; stage
  through the heap.
- SD writes are 4-15 ms IPCs with 55-68 ms outliers; keep them off the cores that run the frame, or off entirely
  while measuring.
- The process has ~3285 MB; this game's heap uses ~2.4 GB in the hub and the NRO 110 MB. There is no headroom for a
  bigger binary (see PGO) or a 256 MB RAM trace without taking it from the guest.

### 5.5 Title-screen choppiness during the boot precompile (open)
The user sees it only at the title, where two compile workers build the 1289 saved programs back to back for the first
2-3 minutes (the hub arrives after ~30 s and is smooth). What the log shows for that period is single stalls, not a
compile wait: the first frame's render-target creation (`resolve=548 rt=26`, 0.55 s), one 0.25 s `resolve=` on a
2-draw frame, one texture burst (`texup=624 decode=123`). The continuous pacing is not in `stdout.log` because the
per-second `[STAT]` line travels only over the link: capture it with `usblink.py tail --no-stats > file` while the
user sits at the title for a minute, and see whether fps dips track `built=` increments.
Why the precompile can touch the render thread at all: this Mesa (20.1) gives every GL context of the screen the
**same nouveau push buffer** (`gallium/drivers/nouveau/nvc0/nvc0_context.c`, `nvc0->base.pushbuf =
screen->base.pushbuf`), and `glLinkProgram` precompiles a shader variant in st/mesa (`st_precompile_shader_variant`)
that reaches the driver, so a worker's link and the render thread's draw serialise inside the driver. The GLSL
compiler's own locks (`glsl_type::hash_mutex`, `builtins_lock`) are short. Fixes in order of cost: pause the workers
while a replay is in progress (flag around the replay, checked between programs); one worker until the first level
load; pace the boot queue. Do not drop the precompile: it is what keeps revisited areas stall-free (§1.4).

### 5.6 Reading a `[GLSTALL]` line and the compile-wait machinery
`[GLSTALL] replay N took T ms, D draws, S skipped (program compiling), Q programs queued | built P programs, X textures
| upload= program= texsrc= decode= texup= sampler= rt= bind= draw= resolve= plan= …` prints for any replay over
`LSWTCS_GLSTALLMS` (default 250). The split is render-thread wall time per stage:
- `program=` is the wait for programs (the GLSL frontend compile + link, ~235 ms each on the A57 at 1581 MHz, on a
  worker or on the render thread). `S skipped` = 0 with a large `program=` means the frame was *held*, not skipped.
- `draw=` includes Mesa's validation, so nouveau's backend codegen (done at a program's first draw, not at link)
  lands here; a `draw=` spike with `built P > 0` is that.
- `decode=` / `texup=` are first-sight textures (CPU untile/convert, then upload); `rt=` render-target creation;
  `resolve=` a blocking GL call in the copy path (a fence or allocation stalling behind the driver).
- `[GLWAIT] … held by compile worker K for M ms … building it on the render thread` = the takeover: in unbounded mode
  the render thread builds programs itself and steals one a worker has held longer than 1 s (or at once from a worker
  that cannot run). `[GLWAIT] … budget spent … draws skipped this frame` = the bounded mode (`LSWTCS_GLWAITMS`).
  `[GLHOLD]` = the old `LSWTCS_GLWAIT=0` behaviour, the whole frame replaced by the last good one.
Policy choices that are easy to get wrong in a new port: skip *draws*, never frames (stale frames for minutes on a
cold start); under a budget the render thread must not build (one build is longer than any budget); do not pause the
audio feed under a budget (a 40 ms hold is an audible click, the pause is for multi-second holds only); keep the GL
binary cache off on nouveau (`GL_NUM_PROGRAM_BINARY_FORMATS` reports 1 but `glGetProgramBinary` made worker builds
~2 s each and the title garbage, 2026-10-08; `LSWTCS_GLCACHE=1` is opt-in); Mesa's own GLSL disk cache is on
(`MESA_GLSL_CACHE_DIR=sdmc:/lswtcs/mesacache`, populated) and its effect on the boot precompile is unmeasured. A
first-sight program is new by definition: no cache shortens it, only the bounded wait hides it.

### 5.7 Exit path: the HOME-menu close must be acted on
Fatal `2349-0008` with an all-zero register dump after pressing close in the HOME menu = libnx module 349 (binder),
description 8 (`NoInit`), thrown by mesa's Switch EGL (`src/egl/drivers/switch/egl_switch.c`) when
`nwindowDequeueBuffer/QueueBuffer` fail on a window the OS has already torn down. Cause: `appletMainLoop()` returning
false was ignored, the OS ended the process through `exit()`, static destructors ran under ~25 live threads and the
render thread swapped once more. Fix pattern (gl_backend.cpp `applet_poll()`, platform_switch.cpp `g_lsw_exiting`):
poll the applet on the present path, flush the log, park the render thread before any swap, `svcExitProcess()`.
An all-zero register dump means a result abort, not a CPU exception: look up the module/description, not a crash log.

### 5.8 Freeze signatures (three kinds seen on LSWTCS, told apart in a minute)
- **Nothing in the log, HOME menu still works, 10-35 s into a run**: a lock spun at a priority above its holder
  (rpmalloc before the yielding spin, 5.4). Fixed; no recurrence since 2026-12-20.
- **Picture frozen, link alive, `VdSwap` still counting, `[HANG]` line shows the CP state**: the guest ran on
  "caught up" lies past a wait cap while the render thread stalled, and came out swapping empty frames (3.1, the
  100 ms cap). Fixed: the cap is a 10 s logged tell-tale. The `[HANG]` watchdog line (gl_backend.cpp, polled by
  the audio thread) is what makes this kind diagnosable from `stdout.log`.
- **Link and SD log dead, guest `turn=-1`, every guest thread unrunnable, the RAM trace thread still logging,
  seconds after a >1 MB `get`**: open (two cases, 2026-12-20). The watchdog (core 2, 0x2A) dumps pc/lr of the render,
  link and guest threads to `sdmc:/lswtcs/hang.log` with no malloc; pull it after the next one and symbolise with
  `aarch64-none-elf-addr2line -fCe <that build's elf>`. The link's file sends and log sends no longer share a buffer.

---

## 6. The remaining walls for LSWTCS and the ranked levers (as of 2026-12-22 evening)

Core 0: main thread 13.1 ms CPU per frame + ~3 ms of other guest threads behind the GIL. Cores 1 and 2 idle ~10 ms a
frame each. GPU: 15 ms of bandwidth-bound passes.

| # | lever | stage | expected | status |
|---|---|---|---|---|
| 1 | -O3 / PGO on the game code | core 0 | 1.3-2 ms | -O3 done (0.7 ms); PGO done and measured: no gain (§3.5), not adopted |
| 2 | zero-copy resolves | GPU | 1-1.5 ms | not started; picture risk |
| 3 | price the post-chain full-screen passes, halve or merge | GPU | ~0.5 ms per pass | not started |
| 4 | native VMX routines (`sub_8231ED30`, `sub_8231D470`) | core 0 | 0.7-1 ms | open (PGO measured at zero, so this is the remaining compiler-side lever) |
| 5 | true guest multithreading (drop the GIL for render/streaming threads) | core 0 | up to 3 ms | multi-day, high risk |
| 6 | publish → first-draw gap (`LSWTCS_GLFLUSHN`) | GPU | ≤ 1 ms | knob exists, unbenched |
| — | clocks: CPU 1785 ≈ -13 % core 0; GPU 921 + EMC 1600 ≈ -20-25 % GPU | both | | the user's decision |

---

## 7. Order of work for the sibling title

1. Get the port deterministic and booting to its hub on the cooperative scheduler (PORTING_MASTER §14 steps 1-8).
   Apply the register-model passes. Build at -O2 first; try -O3 only with an A/B binary and a picture check.
2. Bring up the USB link and the measurement env before the first optimisation. Record `fstat`, `[GLSPAN]`,
   `[GPUPROF] cpu per frame` and the thread table at three places: hub, a level spot, a cutscene. Decide per place
   whether the GPU or core 0 is the limit (idle gap 0 = GPU-bound; main thread CPU ≈ frame = core 0).
3. Write the title's `hubnav`-style navigation and two macros (idle, walk) at the first place you optimise; every
   change is then one build, `put`, restart, navigate, bench, in ~6 minutes.
4. CPU first if core 0 is full: CP thread with honest fences (3.1), verified on dynamic effects; page write-watch
   (3.2); CP split and core isolation (3.3); two frames in flight (3.4). Expect roughly 45 → 57-60 in a hub-sized
   scene. Watch the `[CP]` wait-hook counters: a wait that is mostly "forced" is a fence the game never kicks.
5. GPU: `[GLGPU]` SPLIT=2 at the same place. Count copies first (resolves, texture-source blits, present): each is
   bandwidth at ~2 Gpx/s. Then untiling / tile skip, parent-target resolves, dead-resolve skip, direct present. The
   resolve rules are address-driven; a title's buffer layout decides which fire, so read the resolve log before
   assuming.
6. Then the game code: sampler on the main thread with the matching elf; native replacements for anything over ~2 %
   that is a leaf (CRT, decompressor, table scans); -O3; PGO on the hot units only.
7. Stability pass: bound the shader-compile wait, place the compile workers, look at first-sight texture bursts, run
   the `[NXSVC]` worst-call diagnostic over a walk to find periodic stalls.
8. Repeat 2 at the level and cutscene spots before claiming 60 anywhere but the hub (levels had their own GPU profile:
   34 ms at Negotiations before the constant-cache fix).

---

## 8. Red herrings to skip

- "Runtime non-determinism" after a flag change: stale objects. Clean-rebuild.
- A profile that names an impossible function: wrong elf.
- A high `replay=` at a light scene: it includes the vsync wait.
- Idle fps at exactly 60.0 with p90 = 16: the vsync cap, not a win; switch to CPU per frame.
- A CP thread that is "descheduled" at any priority: it shares a core with a thread waiting in nvservices.
- A 55-68 ms kernel call once per 30-40 s: the SD card, through whatever thread writes the log; it was not the hitch.
- Hashing less often, trusting age, skipping a fence round because it "always fails": each produced a visible
  artefact on hardware within minutes and none in a hub screenshot.
- A visual bug that survives bisecting the CP thread, constant reuse and the resolves: do not bisect further before
  diffing two `[GLDRAWCAP]` lists. Identical lists put the bug in the bytes the draws read (vertex residency), and
  the shader's GLSL says which path feeds the wrong attribute.
- "The hardware CRC instruction will make the hash cheap": a per-frame scan of cold guest memory is latency-bound
  (1.6 GB/s under a saturating GPU); CRC32C changed nothing, prefetch helped, not reading at all (3.2) was the fix.
- Shader micro-optimisation on this GPU: the passes are bandwidth-bound.
- A gameplay "stutter" with p50 16 / p99 32 ms: not the frame pipeline. Count `[GLSTALL]` lines and sum their
  `program=` and `texup=`+`decode=` before touching FRAMEQ or the CP chain (52 minutes of play: 88 % compiles).
- An all-zero register dump: a result abort (module/description code), not a crash in guest or host code.
- Eden for performance or memory faults: it reads unmapped memory as 0, drops writes, and its timers scale like the
  hardware's ticks only by coincidence. Measure on the console.

---

## 9. Files and knobs

Code: `LSWTCSRuntime/source/kernel_stubs.cpp` (scheduler, PM4 walk, CP thread, fences, record), `switch/source/
gl_backend.cpp` (replay, compile workers, GLWAITMS, GLSTALL, resolves via `gl_rt.inc`), `switch/source/gl_bridge.cc`
(translator bridge, constant packing), `switch/source/platform_switch.cpp` (memory window, threads, exception entry,
clocks, `[NXSVC]`), `switch/source/usb_link.cpp` (link, log tee, SD flusher), `LSWTCSRuntime/source/native_*.cpp`
(CRT, LZ2K, reverb, table lookup), `switch/CMakeLists.txt` (`LSW_GAME_OPT`, `LSW_GAME_LTO`, `LSW_GAME_PGO[_UNITS]`),
`switch/tools/` (usblink.py, hubnav.py, cpubench.py, nxprof.py, pgo_pull.py, macros/, mesa edit scripts).

Play env (`switch/env_play/env.txt`): `LSWTCS_CPTHREAD=1 LSWTCS_CPSPLIT=1 LSWTCS_PAGEWATCH=1 LSWTCS_EARLYZ=1
LSWTCS_GLTHREAD=0 LSWTCS_FRAMEQ=2 LSWTCS_GLWAITMS=40` plus the network lines. Diagnostics are all opt-in and listed
in `PORTING_60FPS_AND_TOOLS.md` §7.
