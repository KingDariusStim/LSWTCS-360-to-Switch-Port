# Handoff 2026-11-04: long-session std::bad_alloc on the Switch — one-crash diagnostics

## 0. State

Three hardware runs (Oct 17 / Oct 20 builds) ended with `St9bad_alloc` at a level load, always with newlib's arena at its
ceiling (3144 MB, <25 MB free). The Oct 20 log (`switch/hwlogs/run_20261103/stdout.log`, 62 `[NXMEM]` samples) showed every
tracked GL cache bounded (textures ≤190 MB, RTs 164 MB, views 0) while "in use" grew 2146 → 3126 MB in 140–150 MB steps at
the first level loads, then tapered. The failing allocation was a tiny hash node (get_shader memo map,
`switch/source/gl_bridge.cc:125`).

Key fact found this session: the build uses **rpmalloc** (`LSW_RPMALLOC=ON`, `switch/third_party/rpmalloc/rpmalloc_switch.c`).
rpmalloc maps 4 MB master spans from newlib's real malloc and returns one only when all its subspans are free, and
`lsw_heap_stats()` reads newlib `mallinfo`, so "in use" = everything rpmalloc has ever mapped **including its thread/global
caches**. Those caches are effectively unlimited next to a 3 GB heap (per span-count class k: 8 × (100 − k/2) spans global,
100 per thread, 21 threads). So the old telemetry could not tell "live leak" from "allocator holding freed memory".

`crash.log` on the SD is stale (Oct 16 data abort); bad_alloc runs only write to `stdout.log`.

## 1. What the new build logs (nro built 2026-11-04, `switch/build/lswtcs.nro`)

Diagnostics only — no behaviour change (caches, span_map_count untouched), so the next crash is interpretable.

* `[NXMEM] <why>: heap arena / in use (+delta) / free | process used of total (+delta) | threads | textures (MB, created,
  evicted) RTs resolved views composed | fbos programs stages samplers` — every 600 swaps (`why=swap`) **and right after
  every `[GLSTALL]` level load (`why=stall`)**, so each load's cost is bracketed. `process` is the kernel's view
  (InfoType_UsedMemorySize: heap + code + stacks + GPU/nvmap); in Eden it reads ~3281/3285 because the heap is pre-reserved.
* `[RPM] newlib-mapped X MB (maps, releases, failed) | rp mapped = spans in use (small/med live) + huge + thread cache +
  global cache + reserved + slack | masters, deferred spans, heaps | big live N (MB, drops, misses)` — the breakdown.
  Live memory = `spans in use` + `huge`; allocator-held = `thread cache` + `global cache` + `slack` (dead subspans pinning
  masters). `big live` = the large-allocation table (every block above rpmalloc's medium limit, ~32 KB).
* `[RPM] span classes` (k×64 KB: use/tcache/gcache spans), `[RPM] size classes live`, `[RPM] heaps` (id@owner: spans-in-use,
  small/med live, thread cache MB).
* `[RPM] large live by call site`: top 16 (40 at bad_alloc) sites, `MB x count` + 6 return addresses (`+0x…` = ELF offsets).
* `[NX] thread #n fn=+0x… by +0x… ×4 rp heap H` at every thread start: thread function, its creator's frames, and the rpmalloc
  heap id that the `[RPM] heaps` entries use.
* At `std::bad_alloc`: `[NXMEM] at bad_alloc …` + full `[RPM]` report level 2 (top 40 sites) + rpmalloc's own per-heap
  `rpmalloc_dump_statistics` + the throw frames.

Implementation: `rpmalloc_switch.c` (ENABLE_STATISTICS, newlib map/release counters, 32768-slot call-site table with a
frame-pointer walk, `lsw_rpmalloc_report(level)`, `lsw_rp_thread_heap_id()`), `platform_switch.cpp` (`lsw_process_mem`,
thread trampoline for every thread, bad_alloc hook), `gl_backend.cpp` (`lsw_nxmem_report(why, level)`),
`switch/CMakeLists.txt` (`-fno-omit-frame-pointer` for the rpmalloc object).

Eden boot (title screen) already reads: mapped 2235 = spans 394 (small/med 38) + huge 1681 + thread cache 105 + reserved 42
+ slack 11. The huge 1.65 GB is the fixed guest window (595 MB) + big static buffers; see the call-site table for the rest.

## 2. After the next crash (one pass)

```
switch/tools/mtp.ps1 pull lswtcs switch/hwlogs/run_<date> stdout.log stdout_prev.log crash.log env.txt
C:/Python313/python.exe switch/tools/nxmem_report.py switch/hwlogs/run_<date>/stdout.log --top 15 [--csv trend.csv]
```
(The script runs ONE addr2line over every offset — a few minutes on the 400 MB ELF; `--no-resolve` for a quick look. Keep
`switch/build/lswtcs.elf` matching the nro that produced the log.)

Reading the output:
1. **Trend table**: which column rises with `used`?
   * `tc`/`gc`/`slack` rise, `use`/`huge`/`live` flat → allocator cache/fragmentation. Fix in `rpmalloc_switch.c`:
     `cfg.span_map_count = 1` (each 64 KB span its own newlib block, released on cache overflow), and/or smaller
     `MAX_THREAD_SPAN_LARGE_CACHE` / `GLOBAL_CACHE_MULTIPLIER` (define before `#include "rpmalloc.c"`), or
     `ENABLE_GLOBAL_CACHE 0`; optionally `rpmalloc_thread_collect()` on the render/GPU-cmd threads after a `[GLSTALL]`.
   * `use` or `huge` rise → a real leak: the **call-site section** lists each site's MB per sample (growth curve); the one
     that climbs at every level load and never drops is it. Frames are resolved to function + file:line.
   * `bigMB` ≈ `use + huge` is expected; a gap = many medium (<32 KB) blocks — look at `size classes live`.
2. `heaps` names the thread holding cache/live memory (match `rp heap H` in the `[NX] thread` lines → creator frames).
3. `masters × 4 MB` vs `rp mapped`: masters pinned by one live subspan show up as `slack`.

## 2b. RESULT (2026-11-04 evening): leak found and fixed

Hardware run `switch/hwlogs/run_20261104/` (137 samples, ~68 000 swaps, ended 17 MB short of the ceiling when the user hit the
capture combo and the console stalled in the 512 MB guest-memory dump; `analysis.txt`, `trend.csv` there):
* Large blocks are flat (textures peak ~400 MB of nouveau bo and plateau; buffer pool 535 MB; XMA 219 MB; guest 595 MB).
* **Small/medium live grew 93 → 412 MB**: 80 / 128 / 192 / 224-byte blocks, 2 M of them, +37 per frame even with no level
  load, all on one heap. Thread caches 88 → 370 MB (the render thread's, bounded but fat).
* Eden hub run with the small-block sampler (`switch/hwlogs/eden_hub_20261104/`): every growing site is
  `get_shader()` called from `lsw_gpu_prepare` (gl_bridge.cc:373 VS / :378 PS) — the `std::unordered_map<uint64_t, UcodeMemo>`
  keyed by the guest ucode ADDRESS (hash node + ucode copy per entry). The game places shader ucode at ever-new addresses,
  so the memo never stops growing. It was also the allocation that failed in the Oct 20 crash.

Fix: direct-mapped 4096-slot memo (`g_ucode_memo`, key checked on hit) in `switch/source/gl_bridge.cc` and the PC bridge
`LSWTCSRuntime/xenos_dxbc/lsw_gpu_bridge.cc` (same bug, PC just had the RAM). Bounded at ~4 MB.

Still open / second order: the render thread's rpmalloc thread cache (~230–370 MB) — tune `MAX_THREAD_SPAN_LARGE_CACHE`
or call `rpmalloc_thread_collect()` after level loads if headroom is still tight.

Capture combo / guest memory dump (`LSWTCS_CAPMEM`, default ON again): the old `lsw_guest_dump()` fwrote the live 512 MB
from the guest main thread (under the GIL, whole game frozen) and stalled part-way three times on hardware (249/268/294 MB
files, nothing logged — the SD write apparently crawled; the progress lines will now say). Since the 19:27+ build it
spawns a writer thread that mallocs a 512 MB copy, memcpy's it while the guest thread waits (~0.25 s, consistent image),
then writes 4 MB pieces with a progress/rate line every 64 MB while the game runs, and frees the copy on the SAME thread.
Without heap for the copy it writes live memory from the guest thread with a 20 s/chunk, 90 s total deadline. The
`capture` token in `press_now` triggers the same capture in Eden / on the PC (scratch eden_capture_test.sh pattern).

**rpmalloc gotcha (cost an Eden round)**: a large/huge block freed on a thread other than the one that malloc'd it is only
DEFERRED (`_rpmalloc_deallocate_huge` → `_rpmalloc_deallocate_defer_free_span`) until the owning heap next adopts its
deferred spans — which may be never for a thread that rarely allocates spans. The 512 MB copy stayed mapped. Rule:
malloc and free big buffers on the same thread, or expect `deferred spans` in the `[RPM]` line to carry them.

Sampler cost: the diagnostics (usable-size check per malloc/free, frame walk per large or 1/64-sampled small block) stay in
the build for the verification run; drop them later by reverting rpmalloc_switch.c's tracking or gating on an env var.

## 2c. VERIFIED 2026-11-05 (hardware run `switch/hwlogs/run_20261105/`, 169 samples, 93 000 frames, 14 level loads, no crash)

* `in use` 1966 -> 2541 MB over the first 12 loads, then 2661 / 2704 MB flat for the last ~50 000 frames (previous
  builds: 3126 MB and bad_alloc by ~60 000). small/med live 167 MB, sampled small blocks ~360 k the whole run (was 2 M
  and climbing). `analysis_quick.txt` / `trend.csv` there. The leak is gone; steady state is 2.6-2.7 GB of the 3.1 GB
  arena (huge 1561 + spans 785-810 + render-thread cache 225-270 MB).
* Capture combo, background path: two dumps completed while playing, 512 MB in 29 / 35 s (18 -> 15 MB/s, the SD card).
* Capture combo, live fallback (taken three times once in use > ~2.6 GB, where a 512 MB copy no longer fits): 0.8 MB/s,
  gave up at 72 MB after 92 s each (game paused). CAUSE: the guest window is svcControlCodeMemory(MapOwner) memory; the
  kernel refuses it as an IPC buffer (fsFileWrite -> 0xD401) and libnx's fsdev_write retries through fsdev_write_safe
  (a few KB per request). Same crawl explains the Oct 20 build's stalls at 249/268/294 MB. Fix in main.cpp
  guest_dump_write_loop: live mode stages each 4 MB chunk through a heap buffer (expect ~30 s pause, complete file).
  Rule: nothing inside the guest window may be handed to an IPC call directly.
* Leftovers on the SD: guestmem_2164/27361.bin (512 MB, good), guestmem_49762/50009/55587.bin (72 MB, truncated).

## 3. Old logs

`switch/hwlogs/run_20261103/` = the Oct 20 crash (old `[NXMEM]` format; the script prints the trend only).
`switch/hwlogs/eden_nxmem_20261104/` = Eden boot of the new build (format check).
