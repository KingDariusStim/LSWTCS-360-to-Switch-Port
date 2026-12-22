# From 60 fps to 10 ms frames: findings and proposals (Switch port, 2026-12-22)

Scope: the Mos Eisley hub on real hardware at stock handheld clocks (CPU 1581 / GPU 768 / EMC 1331 MHz), network on
(`LSWTCS_NET=1`). Companion documents: `HANDOFF_2026-12-22_60fps.md` (the day's measurements, §8 has the profiles),
`PORTING_60FPS_AND_TOOLS.md` (the pipeline and the tools), `HANDOFF_2026-12-22_stutter.md` (what to do next).

## 1. Where the frame stands

Hub, 45 s idle macro and 30 s walk macro, 11:21 build, play env with `LSWTCS_FRAMEQ=2`:

| scene | fps | mean / p50 / p90 / p99 ms | limiter |
|---|---|---|---|
| hub idle | 59.3-59.7 | 16.8 / 16 / 19 / 21 | vsync (2.6-3.8 ms limiter idle per frame) |
| hub walking | 56.8 | 17.6 / 17 / 20 / 23 | GPU and core 0, alternating |

Per frame, the stages now run in parallel (guest main thread → CP thread → render thread → GPU, two frames in flight):

| stage | where | cost per frame | notes |
|---|---|---|---|
| guest main thread | core 0 | 12.4-13.3 ms CPU | 91.5 % guest code, flat profile |
| other guest threads | core 0 | ~3 ms CPU | serialised with the main thread by the GIL |
| CP thread (PM4 walk + record) | core 2 | 4.9-5.6 ms CPU ≈ wall | not descheduled any more |
| render thread (GL replay) | core 1 | ~10 ms wall | half of it waiting on the driver/GPU |
| GPU | | 14.8-15.3 ms p50, 16.0 p90 | bandwidth-bound |

The frame time is the maximum of the stages, so today it is the GPU (15 ms) with core 0 (16 ms of guest CPU in a
16.7 ms frame) right behind. A 10 ms frame needs **every** stage under 10 ms: roughly a quarter off the guest CPU and a
third off the GPU. Nothing in the chain between them (publish, take, upload, fences) is worth more than 1 ms any more.

## 2. Findings that bound the proposals

1. **Core 0 is saturated by the guest, not by the host.** Host share of the main thread is 8.5 %. The top 70 guest
   functions make 52 % of its time; the top 10 only 17 %. There is no single hot spot to rewrite. Known items:
   `sub_8231ED30` 3.4 % and `sub_8231D470` 1.8 % (VMX math), `sub_8248D6A8` 2.8 % (a 2048-entry linear table search).
2. **Cores 1 and 2 idle ~10 ms per frame each.** The CP and render threads are far from full. The capacity exists;
   the GIL keeps the guest from using it.
3. **The GPU frame is bandwidth, not ALU.** The costliest pixel shaders are trivial (two texture reads and a few
   multiplies) over full-screen quads: 1280x720 x 12 bytes ≈ 11 MB per pass ≈ 0.5 ms at the handheld's ~21 GB/s. The
   one ALU-heavy program (810 lines, 640x704 rects) is 1.75 ms. Resolve copies through a fragment-shader blit move
   ~27 MB per frame ≈ 2.1 ms (glCopyImageSubData was slower on nouveau).
4. **The recompiled game code is built at -O2 -g1 in hand-made unity batches of 20 files** (`switch/CMakeLists.txt`),
   without link-time optimisation or profile feedback. The register-as-locals passes already run on it.
5. **The CPU clock paid little while the GPU was the limiter** (1683 MHz: +0.8 fps), which means it will pay in full
   only together with GPU-side work or GPU/EMC clocks. Clocks are the user's decision; this document treats them as a
   separate column, not a proposal.

## 3. Proposals, ranked by expected ms per day of work

| # | proposal | stage | expected gain | effort | risk |
|---|---|---|---|---|---|
| 1 | LTO + PGO + -O3 on the recompiled game code | core 0 | 10-15 % of 13 ms = 1.3-2 ms | 1 day (build time, PGO run on hardware via the USB link) | low: same code, better scheduling; watch binary size (108 MB NRO) |
| 2 | Zero-copy resolves | GPU | 1-1.5 ms | 1 day | picture: needs per-size render targets (kRtH 2048 vs 704-row destinations) and a depth story (resolved depth R32F vs D24S8 RTs) |
| 3 | Post-chain review: which full-screen passes can run at half resolution or merge | GPU | unknown until measured; each pass ≈ 0.5 ms | half a day to price, then per pass | picture per pass; measure with `LSWTCS_GLGPUSPLIT=2` |
| 4 | Native `sub_8231ED30`, `sub_8231D470` (VMX) and a hash for `sub_8248D6A8` | core 0 | ~5-8 % of 13 ms = 0.7-1 ms | half a day each | low; verify against the 360 oracle |
| 5 | True guest multithreading (drop the GIL for the game's render/streaming threads) | core 0 | up to 3 ms (the side threads leave core 0); the main thread's 13 ms stay | multi-day; see memory `switch_multithreading_constraint` | high: guest data races the 360 never had |
| 6 | Shorter publish → first-draw turnaround (GPU idle gap 0.9-1.0 ms) | GPU | ≤ 1 ms | half a day | low |

Sum of 1-4 and 6: about 4-6 ms off the two walls, which lands the frame at 12-13 ms at stock clocks. Proposal 5 is the
only CPU-side item that scales further, and it is also the only one that could let the main thread shed work it does
on behalf of other threads. The clocks column: CPU 1785 ≈ -13 % on core 0 (13 → 11.4 ms); GPU 921 and EMC 1600 ≈
-20-25 % on a bandwidth-bound 15 ms frame (→ 11.5-12 ms).

Recommendation at stock clocks: 1, then 2, then 3. Measure each on the hub idle macro before starting the next
(`scratchpad/run_hub2.sh` in the session scratchpad, or `usblink.py bench switch/tools/macros/hub_idle45.macro`).

## 4. What was done today for frame-time stability (not speed)

- **Stutters in gameplay were first-sight shader compiles.** 52 minutes of play: 21 stalls, 15.3 s in total; 88 % was
  57 GL programs the install had never shown, built synchronously at ~235 ms each while frame and audio were held; the
  rest was first-sight texture decode/upload (540 textures, 1.4 s). Outside the stalls: p50 16 ms, p99 32 ms.
- **Fix (12:41 build, on the SD):** `LSWTCS_GLWAITMS=40` bounds the wait; past it the frame goes out without the draws
  whose program is still building (they appear a few frames later). Compile worker 1 moved from core 0 (prio 0x3B, no
  time during gameplay) to core 1 at 0x2E, below the render, XMA and USB-link threads. Verified at the title screen:
  `[GLWAIT] replay N: 40 ms budget spent … draws skipped this frame` lines replace held frames. Default (knob unset) is
  the old behaviour.
- **Not covered by the fix:** first-sight textures (the hub's first frame after loading was 3.2 s: decode 893 ms +
  upload 887 ms for 89 textures), and the boot precompile of the saved program list (1289 programs now), which is the
  suspect for the title-screen choppiness. See the handoff.
