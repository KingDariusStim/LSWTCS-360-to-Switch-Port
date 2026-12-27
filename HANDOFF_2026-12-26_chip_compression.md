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
