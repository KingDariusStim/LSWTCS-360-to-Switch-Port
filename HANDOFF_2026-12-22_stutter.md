# Handoff 2026-12-22 (afternoon): gameplay stutter fix, title-screen choppiness, the road to 10 ms

Read first: `PROPOSALS_2026-12-22_10ms.md` (findings + ranked proposals), then `HANDOFF_2026-12-22_60fps.md` §8
(profiles, the two walls), then `PORTING_60FPS_AND_TOOLS.md` (pipeline, tools). Memory index: the user's
`MEMORY.md` under `.claude/projects/...` is for Claude; this file is the project's record.

## 0. State at hand-over

- **On the SD:** `env.txt` = `switch/env_play/env.txt` in the repo (play env + PAGEWATCH + EARLYZ + CPSPLIT +
  GLTHREAD=0 + FRAMEQ=2 + **GLWAITMS=40**, network on, peer 192.168.0.10). `lswtcs.nro` = the **12:41 build** (elf:
  `switch/build/lswtcs.elf` until the next build; copy it before rebuilding, the sampler needs the matching elf).
- **Nothing is committed.** `git status` lists today's work: kernel_stubs.cpp, platform_switch.cpp, gl_backend.cpp,
  gl_bridge.cc, gl_rt.inc, usb_link.cpp, lsw_gpu_bridge.h, env_play/env.txt, usblink.py, hubnav.py, the two macros,
  this and the other 2026-12-22 documents. Commit only when the user asks.
- **Hub numbers (12:00, 11:21 build):** idle 59.3-59.7 fps (p50 16 / p99 21 ms), walking 56.8 fps. The 12:41 build
  changes nothing in the hub path; it was not re-benched (the user was playing). Bench with
  `python switch/tools/usblink.py --quiet bench switch/tools/macros/hub_idle45.macro` once the user is out of the game.
- **User rules that apply:** never delete on the SD (replacing is fine); ask before MTP copies, USB-link `put` is fine;
  no `restart`/`deploy` while the user has the game open (they asked for nothing that could crash or stall it);
  stock clocks unless the user decides otherwise; network stays on; PC build is the baseline, no caches as the fix.

## 1. What changed in the 12:41 build (gl_backend.cpp, CRLF file)

1. `wait_frame_programs()` (line ~618): `LSWTCS_GLWAITMS` = longest a replay waits for programs still compiling.
   Unset/0 = old behaviour (hold frame and audio until every program is built, render thread builds too). With a
   budget the render thread only waits on `g_prog_done_cv`; on timeout the frame proceeds and the draw loop skips
   draws whose `program()` returns 0 (`++no_prog`, line ~2350). Prints
   `[GLWAIT] replay N: 40 ms budget spent, K program(s) still building (Q queued): their draws skipped this frame`
   (first 20, then every 60th). Audio is not held in budget mode.
2. `compile_worker_main()` (line ~542): worker 1 now on **core 1 at 0x2E** (below render 0x2C, XMA/USB-link 0x2D);
   it was on core 0 at 0x3B, where the GIL-serialised guest left it no time during gameplay. Worker 0 unchanged
   (core 2, 0x2D, below the CP thread).
3. Boot log lines to expect: `[NX] shader-compile worker 1 on core 1, priority 0x2E`, `[NX] env LSWTCS_GLWAITMS=40`,
   `[GLPROG] 2 compile workers; 1289 saved programs queued`.

Verified: the title screen shows `[GLWAIT] … budget spent … skipped` instead of held frames. Not yet verified in
gameplay (the user had not reached a new area by hand-over): expect `[GLSTALL]` lines with `program=…` to disappear
and brief pop-in of objects whose shader is new. If the pop-in is too visible, 80-100 ms is the next value to try;
the point of the knob is that a 2-second freeze with silent audio is worse than a late object.

## 2. Open items, ranked

### 2.1 Title-screen choppiness (user: "stutters only on the title screen")
Data so far (`scratchpad/hub_glwaitms.txt`, the 12:41 build's boot): the title period had single big stalls, not a
compile wait: replay 1 `resolve=548 rt=26` (first render targets), replay 79 `resolve=252` with 2 draws, replay 229
`texup=624 decode=123`. Continuous pacing at the title is unknown because the per-second `[STAT]` lines travel only
over the USB link (`usblink.py tail`), they are not in `stdout.log`.
Suspect: the boot precompile. Two workers compile the 1289 saved programs back to back for the first ~2-3 minutes.
nouveau in this Mesa (20.1) gives every GL context the **same** push buffer
(`switch/mesa/build/src/mesa-20.1.0-rc3/src/gallium/drivers/nouveau/nvc0/nvc0_context.c:381`
`nvc0->base.pushbuf = screen->base.pushbuf`), and `glLinkProgram` in st/mesa precompiles a shader variant
(`st_precompile_shader_variant`, st_program.c ~2003) which reaches the driver, so a worker's link can block or
serialise with the render thread's GL calls. The GLSL compiler's own locks (`glsl_type::hash_mutex`, `builtins_lock`)
are short.
How to confirm: have the user sit at the title for 60 s while `python switch/tools/usblink.py tail --no-stats > file`
runs; the `[STAT]` lines give fps, `replay=`, `rtwait=`, `progq=`, `built=` per second. If fps dips track `built`
increments, the precompile is the cause. Fixes, cheapest first: (a) let the workers pause while a replay is in
progress (a flag set around the replay, checked between programs); (b) one worker only until the first level load;
(c) pace the boot queue (N programs per second). Do not drop the boot precompile: it is what keeps revisited areas
stall-free.

### 2.2 First-sight textures are not covered by the budget
The hub's first frame after loading took 3.2 s: `decode=893 texup=887` for 89 textures (`lsw_gpu_decode_texture` at
gl_backend.cpp ~1164, scopes RP_DECODE/RP_TEXUP). In gameplay bursts of 0.2-0.6 s of texture upload accompany new
scenes. Options: decode on the CP thread or a worker (the decode is pure CPU, the upload must stay on a GL context),
or a per-frame budget with the same skip-and-catch-up policy as programs (a draw whose texture is not resident yet is
skipped). The loading-screen case may be acceptable as is.

### 2.3 Console crashed to hekate during `usblink.py deploy` (12:5x)
The 108 MB push completed, the `restart` went out, the link died (normal) and the console rebooted into hekate
instead of relaunching. Earlier deploys today (11:21 build) worked. Difference: the user launched the game themselves
while the deploy was connecting, so the restart hit a process the user had just started. No Atmosphere report was
pulled (would need MTP: ask first). Until understood, push the NRO with `put` and let the user relaunch.

### 2.4 Diagnostics bugs
- `[GPUPROF] cpu per frame: … render thread=0.00`: `g_cpu_ns_render` is sampled in `frame_done` (gl_backend.cpp)
  but prints 0. Check that the sample runs on the render thread and that the extern binds to the definition in
  platform_switch.cpp (not a second, anonymous-namespace copy).
- `[STAT]` pacing lines should also go to `stdout.log` (or a ring) so a stutter report can be checked after the fact.

### 2.5 Validation still owed
- `LSWTCS_FRAMEQ=2` in menus and cutscenes (fallback `LSWTCS_FRAMEQ=1`).
- Hub bench of the 12:41 build (expect the 12:00 numbers).
- Picture check of `LSWTCS_NULLDRAW` (72 null draws skipped per frame; hub looked intact in `scratchpad/b1_hub_shot.png`).

### 2.6 Speed: see PROPOSALS_2026-12-22_10ms.md §3
Order at stock clocks: LTO/PGO/-O3 on the game code (CMakeLists.txt line ~56, currently -O2 -g1), zero-copy resolves,
post-chain pass pricing with `LSWTCS_GLGPUSPLIT=2`, native VMX routines.

## 3. Tools and gotchas (short)

- `switch/tools/usblink.py`: **one process at a time** on the link. `--quiet cmd stat|fstat|ls|shot|touch cptrace`,
  `--quiet get <remote> <local>`, `--quiet put <local> <remote>`, `tail --no-stats` (live `[STAT]` + log lines),
  `bench <macro>`, `restart`, `deploy <nro>` (put + restart; see 2.3). `fstat` = presented-frame histogram since the
  last call. `stat` `t=` is system uptime; use `swaps=` to detect a restart.
- `switch/tools/hubnav.py --restart` restarts and navigates to the hub spawn; macros in `switch/tools/macros/`.
- Build: `LSW_JOBS=4 bash switch/build.sh > switch/build_<tag>.log 2>&1` (~4 min). Output `switch/build/lswtcs.nro`
  and `lswtcs.elf`. Sampler: `LSWTCS_SAMPLEPROF=1`, `switch/tools/nxprof.py sampleprof.txt -n 40 --elf <that build's
  elf> --id <thread id>`; a wrong elf gives confident nonsense.
- Line endings: gl_backend.cpp, kernel_stubs.cpp, platform_switch.cpp, the headers are CRLF; gl_bridge.cc, gl_rt.inc,
  usb_link.cpp LF. Patch with scripts that normalise `\r\n` for matching and restore it on write.
- `trace.log` needs `LSWTCS_TRACE=1` (off in the play env); `stdout.log` is always on.
- Fatal `2349-0008` with all-zero registers = libnx binder NoInit from mesa's EGL on a torn-down window (fixed in the
  11:21 build by `applet_poll()`/`g_lsw_exiting`); a real guest crash prints registers.
