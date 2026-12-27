# Compression of render targets + shader code buffer crash fix (2026-12-26)

Ported from the LSW3 port (its playbook: PLAYBOOK_NATIVE_GPU_2026-12-26.md, local file). Build `switch/builds_keep/lswtcs_chip2`
(CRC C1EDC274). **Checked in the emulator only: NOT yet run on the console, no speed measured.**

| Switch | Default | What |
|---|---|---|
| `LSWTCS_TEXTKEEP` | 1 | the driver's old shader code buffer is never freed (at most 7.5 MB): a draw could still list it. Log `[TEXTAREA]` |
| `LSWTCS_BOGUARD` | 1 | logs `[BOGUARD]` and skips a second free of a GPU buffer record; 0 off (compression needs it on) |
| `LSWTCS_GLZCOMP` | 0 | depth targets on 128 KB pages, so the chip really compresses them. Log `[ZCOMP]` |
| `LSWTCS_GLCOLORCOMP` | 0 | the same for 32-bit colour targets >= 256x128; only together with GLZCOMP |
| `LSWTCS_GLZCULL` | 0 | coarse hidden-area rejection; no gain in LSW3, not run here at all |
| `LSWTCS_ZCOMPTEST=N` | 0 | DIAG: N rounds of create / clear / read back / delete at start-up |

- Code: `switch/source/bo_guard.cpp`, `switch/mesa/mesa_zcull_edits.py` (called last in build_mesa.sh). Driver from before:
  `switch/mesa/build/install_before_zcull`.
- **Different from LSW3**: there compressed surfaces are never freed (64 at most). Here the allocator's own pointer goes back into the
  driver's record (+0x58, checked in the installed libdrm_nouveau's code) just before the last release. Emulator: 600 surfaces
  created and dropped, at most 3 live. If mapping such a surface fails, the driver frees the wrong pointer: not handled (out of
  GPU memory only).
- Emulator: negotiations_c with compression off / on, 0 bad lines, pictures sharp. 35 surfaces compressed. Depth reads back as 0 in
  ZCOMPTEST with compression off as well, so that part of the test says nothing in the emulator.
- Not ported: permanent texture views (playbook 5.6): WORTH A TRY, the battles here make 97-131 swizzle changes per replay (LSW3: 192, gain
  ~0.25 ms; the 1-4 seen in older logs was not gameplay). Tiled cache and bindless: later, if at all.
- The buffer resize is a CANDIDATE for the unexplained 02:40 crash (damaged shader-code list); not proven.

## Next, on the console
1. ZCOMPTEST=60 once with compression on: colour and depth read-backs, `[ZCOMP]` rc 0.
2. Ep 6 L3 by the recorded route, same build: off, on, on, off (depth only, then with colour). Compare GPU ms (`[GLSPAN]`), not only fps.
3. Pictures: share of identical 2x2 blocks (blocky = ~99 %, right = 4-10 %), see-through effects, then a one-hour soak before any default.
4. Idea: battery current in the log, to test the light-load power question. Nobody has measured it.

## Hub hitches (same evening, build lswtcs_chip2 on the console)
- Hub, standing, 32 s: 1,941 frames, 59.8 fps, p99 19 ms, two hitches (67 and 74 ms). GPU ~14.5 ms.
- The SD card now and then takes 50-65 ms to answer (`[NXSVC]` worst). Harmless in the log flusher (thr#2), but the render thread (thr#7:
  shot_now / resdump_now, ~4 opens a second) and the CP thread (thr#22: cptrace, cbpad, ... every 2 s) also asked the card about
  trigger files; both hitches were in the same 5 s window as such a slow call. Strong match, two hitches only: not proven.
- Fix: `trigger_main` (usb_link.cpp) looks for the files once a second, the others read a flag. `LSWTCS_TRIGWATCH=0` = as before.
  Build `lswtcs_trig` (CRC 9C0DC095); emulator: screenshot and capture combo still work. Console: owed (count hitches with `cmd fstat`).
- The crash fix's buffer growth was seen on the console: `[TEXTAREA] ... 1024 KB (rc 0), old one kept`, no errors.

## Console results (12-26 23:09-23:33, build lswtcs_trig, stock settings otherwise)
- **Compression (GLZCOMP + GLCOLORCOMP), `LSWTCS_GOTOLEVEL=endorbattle_a`, same build, off / on / on / off, seconds 25-60 after the load: 55.3 / 59.4 /
  59.4 / 55.0 fps.** The "on" runs sit at the 60 fps cap, so the real gain may be larger. ~1,320 draws: NOT the 5,000+ draw part of the
  level (43-44 fps), which is still to be measured. Hub, standing at one spot (309 draws, 60 fps): GPU 12.2 off, 12.4 ms on, i.e. nothing in a light scene.
- ZCOMPTEST on the real chip: colour 0 and depth 0 wrong of 60. 36 surfaces, all rc 0, heap about +25-30 MB, 0 faults. Pictures not looked at
  yet; no soak yet. Default stays off.
- **`[GLSPAN]` reads too high when the GPU never idles**: it skips frames whose query is not ready, so spans cover more than one frame (27.2 ms
  shown at 55 fps = 18.1 ms real, factor 1.5). With an idle gap > 0 it agrees with the fps. Use fps / swaps there.
- The recorded walk to the Episode 6 door now misses every time (3 of 3): use GOTOLEVEL. title_to_hub.macro can miss too (8 s title wait).
- **Trigger watcher**: slow card calls (> 45 ms) on the render / CP threads 12 -> 0, but the user still sees hitches. As playbook 5.3 already said, the SD card is
  not the main cause.
- **Hitch cause seen while the user walked in the hub: first-sight shader translation on the CP thread** (`[SHADERNEW]` in 21 % of the slow seconds,
  1 % of the good ones; batches of 91-120 ms next to frames of 77-153 ms). It is redone after every launch: nvcache.bin and glprogs2 only
  hold what comes after it. SPIRV-Cross is 85 %; it makes 2 passes per shader (PC test, 77 shaders), so speeding it up gives < 2x. Options: a worker
  thread (objects appear a few frames late) or saving the translated text + unit list + used-texture masks (needs the user's OK: cache rule).

## Kept translations (build lswtcs_xlate, CRC E357AB61, on the Switch since 23:4x; user chose this 12-26)
- `switch/source/xlate_store.cpp`, `sdmc:/lswtcs/xlate.bin`: GLSL + texture units + used-texture mask per (ucode, modification), deflated (~5 KB each), read
  into memory once at start-up, appended by a background thread. `LSWTCS_XLATE` 1 default, 0 off, 2 translate anyway and compare.
  Records are tied to a hash of the translator's sources (LSW_XLATE_SRC, CMakeLists.txt) and settings; bump kXlateRev in gl_bridge.cc when
  get_glsl itself changes the text. File cap 48 MB.
- Emulator, negotiations_c: 101 checked, 0 different; second launch 0 shaders translated (before: 110, 2,985 ms, longest batch 803 ms),
  95 taken from the store in 25 ms (longest 13.8 ms), picture right. `[XLATE] swap N: ...` = taken from the store, `[GLXLATE]` = translated.
- Console: the first session fills the file and still hitches; judge from the second one. Owed: the user's verdict, hitches before / after.

## Frame limiter (9b46fbe) and shaders made on the PC (982412c), 12-27, build lswtcs_preload (CRC 16E3FD45) on the Switch
- **Limiter**: a late frame is made up (at most 16 ms, `LSWTCS_FPSCAP_DEBTMS`, 0 = old). Console: busy seconds 57.6 -> 58.8 fps average, seconds below
  58 fps 68 % -> 19 %. No live on/off comparison at one spot yet.
- **Sets**: `tools/shader_tour.py` walks the emulator through the level areas (`LSWTCS_TOUR`), `tools/shader_pack.py` packs xlate_pre.bin, nvcache_pre.bin
  and progs_pre.bin (22 MB; 945 conversions, 1,037 driver shaders, 1,015 programs in 61 levels). Read-only on the SD; the console's own stores win.
  Local copy: switch/builds_keep/shader_sets_20261227/ (derived from the game: never commit).
- **Preload**: at the first scene of a level its programs go to the compile workers (`[PRELOAD]`, `LSWTCS_PRELOAD=0` off; none above
  `LSWTCS_PRELOADMAXMB` = 2800 MB of heap in use). 2-7 s on the console for 9-30 programs.
- **Trap: the tour's env must have the console's shader settings.** The first sets were collected without `LSWTCS_EARLYZ=1` (part of the pixel shader's
  key): 62 shaders still converted live over six levels. Second sets, six other levels: 0. Six levels per run, no errors, heap at most 2839 MB.
- Emulator check (`LSWTCS_XLATE=2`): 138 compared, 0 different. One damaged record in xlate_pre.bin fails its hash and is converted live.
- The test jumps straight into a level, so temple_a began while its programs were still building: 20+ incomplete frames there ([GLWAIT] stops
  printing at 20). Whether the crawl hides this in normal play is to be confirmed by playing.
- `usblink.py put` cannot replace nvcache_pre.bin / progs_pre.bin while the game has them open ("cannot rename the old file"): start once with
  `LSWTCS_NVCACHE=0` + `LSWTCS_PRELOAD=0`, put, restart.
- Not covered: cutscenes toured one by one, Free Play characters, 8 levels without programs (bonus levels start without a player when jumped to).
- **Open**: (1) eight new areas in one emulator session, podraces included, ran out of memory (3,120 MB; textures, render targets, freshly
  compiled shaders; retake_a). Not seen on the console. (2) gungan_e hung once when jumped to from gungan_a: guest main thread looping
  in sub_8230D168 (frees graphics resources at a level change); fine on the retry and in the first tour.
