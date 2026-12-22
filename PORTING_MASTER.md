# Porting a TT Games (NU2 engine) Xbox 360 title to PC and Switch: master reference

Consolidated from the LEGO Star Wars: The Complete Saga (LSWTCS) port, May to November 2026. Every finding here
cost real sessions to establish. The port goes: Xbox 360 XEX → XenonRecomp static recompilation → C++ runtime with
HLE kernel stubs → PC (D3D12, the testbench) → Nintendo Switch (libnx + switch-mesa OpenGL, Eden emulator for
iteration, real hardware as the target).

Sibling titles of the same engine generation (LEGO Star Wars II, LEGO Indiana Jones 1 and 2, LEGO Batman, LEGO
Harry Potter 1 to 4, LEGO Rock Band era) share the NU2 engine ("NuTech"): the uber-shader template, the GSC
asset banks, GAME.DAT MkDat archives, LZ2K compression, the display-list renderer, the D3D-style predicated-tiling
GPU driver, the job system and the XAudio2/XMA audio stack. Expect the same bug classes at different addresses.

How to read this document:

- Guest addresses (`0x82xxxxxx`), function names (`sub_8220D680`) and recomp file numbers (`ppc_recomp.212.cpp`)
  are LSWTCS-specific. They are kept so you can see what a finding looked like, and because the same functions
  exist in sibling titles with the same strings nearby. Search for the strings, not the addresses.
- Environment flags (`LSWTCS_*`) name the runtime switches in this repo. Most default to the working value.
- "Xenia" means Xenia Canary, used as the execution oracle. Its logs, memory dumps and shader dumps settled more
  arguments than any amount of static reading.
- Sections 1 to 12 are organised by subsystem. Section 13 lists the red herrings that burned sessions.
  Section 14 is the recommended order of work for a new title.
- Performance on the console (the 60 fps work of 2026-12-20/21: the asynchronous CP thread and its honest fences, the
  GPU bandwidth findings, the USB live link, input injection and macros, the diagnostics cheat sheet) is its own
  chapter: `PORTING_60FPS_AND_TOOLS.md`. Read it before any frame-time work.

---

## 1. Toolchain and build facts

- XenonRecomp output: ~3,100 `ppc_recomp.NNN.cpp` files, compiled as unity chunks. Game code at `-O2`.
  **`-O3` miscompiles the recomp** (strict aliasing, reordering, vectorisation break the ctx semantics; 0 of 6
  runs rendered, deterministic). The runtime itself needs `-O2 -fno-strict-aliasing` because it type-puns
  byte-swapped guest memory.
- **Clean-rebuild when changing an optimisation flag.** An incremental flag change leaves stale objects; a
  part-O3 binary looked like "runtime non-determinism" for a day. Likewise, a "byte-identical revert" that
  behaved differently was a stale `.o` from an older source. Clang/lld codegen is fully deterministic
  (identical source differs only in two PE timestamps).
- Toolchains: Clang 19 MinGW (`C:/msys64/mingw64/bin`) for PC; devkitA64 for Switch. **Use the native
  mingw64 ninja**, never the devkitPro MSYS ninja (it spawns `/bin/sh` and mangles Windows paths). Configure
  the PC build with the native cmake; the Git-Bash `cmake` is devkitPro's and corrupts CMakeCache.
- Switch build: `switch/build.sh`, **`LSW_JOBS=4`**. GCC needs 2 to 2.5 GB per game-code unity unit; 24 jobs
  ran a 24 GB machine out of memory. Full game-code build about 1 hour. Output `lswtcs.nro` plus `lswtcs.elf`
  (crash offsets `+0x...` resolve against the ELF).
- PC runtime sources compile unchanged on Switch through a Win32-subset shim header
  (`switch/include/win32/windows.h`). Do not refactor PC code for Switch without reason.
- DWARF is embedded in the PC exe; `llvm-addr2line -e LSWTCSRuntime.exe -f -i -C 0x$((0x140000000+RVA))`.
  The `-i` flag matters (gives the inlined guest function). On the 100 MB Switch ELF run **one** addr2line call
  with all addresses; per-address calls take minutes.
- Git: own code only. Recomp edits are tracked as a patch (`diff -ruN output_ref output`) regenerated before
  each commit. Keep `output_ref/` (pristine recomp) for diffs. No absolute user paths in tracked files.

### 1.1 Register-model regeneration (performance)

XenonRecomp's `*_as_local` options were all off, so every guest function round-tripped registers through the
context struct. Turning them on (plus a live-in pass `tools/pass_livein_regs.py`, vector locals
`tools/pass_vec_locals.py`, argument/stack registers as locals `tools/pass_arg_locals.py`) gave about 19 % in
Eden and a 7 % main-thread cut on hardware. The passes run as build steps after the recomp patch is applied.
Hand edits in generated code must be re-ported after any regeneration (`tools/port_edits.py`,
`check_edit_anchors.py` verified 1862 of 1862 blocks placed).

---

## 2. CPU layer: recompiler defects and their fixes

These are bugs in or around the generated code. They are the most transferable findings in the document.

### 2.1 Guarded indirect dispatch (the first "non-determinism")

A corrupt guest function pointer (0xFFFFFFFF from an unpopulated vtable) indexed the dispatch table out of
bounds and crashed every run on the 9th VdSwap. Redefine `PPC_CALL_INDIRECT_FUNC` in `ppc_context.h` to
bounds-check the target against `[PPC_CODE_BASE, PPC_CODE_BASE+PPC_CODE_SIZE)` and null-check the resolved
host pointer; skip and log otherwise. This header is regenerated by a full recomp rerun; re-apply.

### 2.2 Dispatch table placement collides with guest memory

`PPC_LOOKUP_FUNC` placed the host dispatch table at `g_base + IMAGE_BASE + IMAGE_SIZE` (guest 0x83460000,
extent `CODE_SIZE*2`). That range held the main thread stack, the virtual-heap arena and the bump heap, so the
table build pre-seeded fresh allocations with host pointers and guest writes clobbered dispatch slots. Symptom
signature: 8-byte host pointers 0x20 apart inside guest objects. Fix: `PPC_FUNC_TABLE_BASE` in a free window
(0xC8000000 first, later 0x100000000 with the 4 GB guest reservation). Draws went from 2 to 3,967 the same run.

### 2.3 `switch (ctx.rN.u64)` → `.u32`

342 sites across 115 files. PPC32 registers are 32-bit; the u64 switch broke jump tables.

### 2.4 Switch cases that XenonRecomp turned into `// ERROR` + `return`

When a `bctr` jump-table case or a branch lands outside the function as XenonRecomp sized it, it emits
`// ERROR <target>` and `return;`. The function then returns whatever r3 held, usually a pointer, which reads as
"true". In LSWTCS, 53 functions with 1,322 such cases plus ~330 branches. One of them (an object-state query)
made every "is this object done?" true at hub load: disco ball already on, Force objects pre-built, a level
camera locked onto the origin. Tools: `tools/fix_switch_error_returns.py` (case target is a function → tail call
with live registers; target `li r3,K; blr` → `ctx.r3=K`), `tools/fix_switch_midjumps.py` (145 targets inside
other functions → inserted label + `lsw_entry_<T>` copy + register transfer struct). Both must be re-run after
a regen. A run-time gate per repair (`lsw_fixon`, `LSWTCS_FIXOFF="lo-hi"`) lets you bisect regressions: this is
how the "blue tint after the fix" was traced to a texture-format function that now worked (see 6.9).

### 2.5 A byte-table switch emitted as "indirect call and return"

In the netplay work, a function's event-type switch (byte table) had been emitted as an indirect call plus
return, which leaked the 0x90-byte stack frame and made the join handshake report a message that was not
there. Lesson: an `R1 MISMATCH` probe line (stack pointer not restored) points at a recompiler control-flow
bug, not game logic. Read the generated function first.

### 2.6 VMX128 instructions left as `__builtin_debugtrap()`

About 26 stub sites: `vpkd3d128`, `vupkd3d128` (FLOAT16 pack/unpack), `vcmpbfp`, one `blrl`. The first asset
through a vertex format converter hit `vpkd3d128` and crashed with int3. Implemented FLOAT16_2/FLOAT16_4 with
Xenia's half conversion in a separate header. **Lane convention: XenonRecomp reverses word lanes relative to
Xenia**: PPC element e ↔ `f32[3-e]`, halfword h ↔ `u16[7-h]` (derived from its own `vspltw` shuffle and its
NORMSHORT2 case). `vcmpbfp` is element-wise so order does not matter there.

### 2.7 `divwu` by zero

PPC `divwu` with a zero divisor is defined; x86 traps. The original code had `twllei` asserts that the recomp
stripped to comments. Guard the divides where divisors come from uninitialised stack.

### 2.8 A no-return assert handler that returns

The shader compiler's assert/fatal logger is noreturn in the original, so dozens of functions end with a call to
it and no epilogue. The recomp version returns, falls off the end without restoring callee-saved registers and
corrupts the caller. Fix pattern: `setjmp` around the compile entry, `longjmp` from the assert handler
(`lswtcs_compile_abort`). Returning "normally" from deep inside (success or E_FAIL) leaves the subsystem
wedged; only the longjmp unwinds cleanly.

### 2.9 Time base

`mftb` was compiled to raw `__rdtsc` (GHz). The game assumes 49.875 MHz (`KeQueryPerformanceFrequency`), so
animation ran too fast. `ppc_recomp_shared.h` now maps `__rdtsc()` to a QPC-scaled 49.875 MHz counter (real
time, not a faked old CPU). `KeQueryPerformanceFrequency` **returns** the value in r3; an early stub stored
through r3 and produced a divide-by-zero plus a memory scribble.

### 2.10 Floating-point control state

Seed `ctx.fpscr.csr` from the host MXCSR before `_xstart`, and seed worker threads' csr to 0x1F80. Otherwise
`enableFlushModeUnconditional()` clears the exception masks and the next FP op raises SIGFPE with no message.

### 2.11 Hand-decoding `lis/addi` pairs

Two off-by-0x20000 mistakes in one session, and one off-by-0x40 inherited from an analyst dossier that produced a
false "instancer is a no-op" conclusion. Always recompute from the generated code or Ghidra; never inherit an
address.

### 2.12 Blanket reverts do not work

Reverting all 135 edited recomp files to pristine (keeping only the lock fix and two hooks) regressed to a silent
spin before any kernel stub ran. The early-startup edits are load-bearing. Work surgically from the working
baseline and keep `output_ref/` for diffs. Conversely, diffing against pristine is how the single worst edit was
found (2.13).

### 2.13 A stubbed lock = concurrent heap corruption

An earlier session had replaced a pervasive lock-acquire wrapper (wait-on-handle) with `r3=0; return`. Every heap
allocator call then ran unserialised, corrupting the free list (links of 0x4E800020 = the `blr` opcode). Dozens of
free-list guards had been treating the symptom. Found by regenerating a pristine recomp and diffing. Rule: a
stub that skips a wait is never "safe".

---

## 3. The image is a memory dump, not a clean load

`image.bin` for LSWTCS was captured from a running Xenia instance. `.text/.rdata` were identical to the XEX, but
`.data` had 144,616 words (~565 KB) of baked runtime state. This single fact explains a long list of boot gates.

### 3.1 Build a pristine image from the XEX

`xexdump` (links XenonUtils; `Image::ParseImage` decrypts and decompresses `Default.xex`) → `pristine.bin`.
`LSWTCS_PRISTINE=1` overlays the pristine `.data` after loading. With it the game created exactly Xenia's first
nine threads in order (the audio threads had never existed before). **For a new title, start from the XEX image
and never from a dump.** Most of the patches below become unnecessary.

Confirmed dump artifacts (pristine value 0): streaming in-flight sequence, the job-system context (worker never
created because `[+64]` "initialised" was already 1), the NuSound object pointer, a critical section with
`LockCount = 'NXE\0'`, list sentinels pointing at Xenia heap nodes, the semantic-descriptor flag tables (lazily
computed, captured half-filled), the sine-LUT constant block.

### 3.2 The "broad scan" and its three casualties

Zeroing every data word that looks like a Xenia host pointer was the first stale-dump workaround. It destroyed:

1. **The HLSL uber-shader template** (four printable ASCII bytes form a word in the scanned range). The compiler
   was fed empty source for weeks. Fix: preserve words whose four bytes are printable/whitespace.
2. **Guest heap pointers** in `[0x84000000, 0x94000000)`, shredding the virtual-heap free list (E_OUTOFMEMORY
   from the shader compiler).
3. **Float constants** (1.0f = 0x3F800000, 2.2e8) in the `sinf` constant block → NaN sine table → NaN camera
   matrix → no menu geometry. Rule: any "constant reads as 0" bug in `.data` → suspect the scan first.

With the pristine overlay the scan is skipped for `.data`. Keep the tool only for a dump-based image.

### 3.3 Frontend-init flag with a second use

`[0x82E7EF5C]` ("game initialised") shipped as 1 in the dump, so frontend init was skipped for months (no titles
level object created). Zeroing it at boot fixed that, but the same flag gates the hub character streamer:
Cantina NPCs never spawned. Pristine value is 1 and normal boot clears it. The patch is now opt-in. Lesson: a
boot workaround for dump state can silently break gameplay later; compare globals against a Xenia snapshot when a
feature is missing.

### 3.4 Heap bypass was only ever a dump workaround

`LSWTCS_HEAPBYPASS` serviced small allocations from a private pool because the dumped free list was degenerate
(every alloc returned the same block; the size-class sentinel coincided with the returned block). With pristine
`.data` it must be **off**: about 40 kernel stubs validate guest pointers as `< 0x94000000`, so sync objects
allocated in the 0xE0000000 pool were silently ignored by `KeSetEvent`/`KeWait*` (audio stall). If a pool is ever
needed again, widen those checks.

---

## 4. Kernel HLE stubs: ABI and semantics that gated progress

Each item below blocked boot, loading or rendering at some point. Check all of them on day one of a new title.

### 4.1 Calling convention of the Nt create functions

`NtCreateSemaphore/Event/Mutant/Timer` take `(PHANDLE r3, POBJECT_ATTRIBUTES r4, args from r5)`. The stubs read
one register too high (initial count from r6), so semaphore creation failed, the handle was 0 and a streaming
worker's wait fell through instantly (completed counter at 111 million). Every event/mutant created before the fix
had the wrong manual/auto semantics.

### 4.2 Status codes the game branches on

- Missing file: return **`0xC000000F` (STATUS_NO_SUCH_FILE)**, not `0xC0000034`. With NAME_NOT_FOUND the game
  treated the load as fatal and idled; with NO_SUCH_FILE it falls back to the archive.
- `NtQueryDirectoryFile` → `0x80000006` (NO_MORE_FILES); returning 0 loops forever.
- `XamContentResolve` → `0x80070003`; returning 0 with an empty buffer made the game use stale stack as a path.
- Failed `NtCreateFile`/`NtOpenFile` must write handle `0xFFFFFFFF`, not 0 (the game tests `!= -1`).
- `RtlInitAnsiString` must actually fill Length/MaxLength/Buffer (a no-op gave empty paths).

### 4.3 File information classes (Xbox numbering)

`NtQueryInformationFile` class 34 = NetworkOpenInformation (sizes, 56 bytes), class 14 = PositionInformation.
`NtSetInformationFile` class 14 = seek. Unhandled classes made the game retry forever and **read zero bytes from
any file** for the whole project. Class 11 is Link information, not Position.

### 4.4 Seeks past 2 GB

`GAME.DAT` is 2.5 GB; its TOC sits at an offset with bit 31 set. A host seek hook that sign-extended the low 32
bits produced a negative position, the mount driver saw "error" and retried forever. Use the full 64-bit
register. Signature: `NtReadFile` count stuck at 4, one thread spinning in the mount task.

### 4.5 Config files the engine reads first

`SMBPATH.TXT` is a path prefix (`D:\`, exactly three bytes, no newline). A shell-escaping slip wrote `D:\r\n`,
the game built `D:\R\nGAME.DAT`, and the archive never opened. `permTexture2d.dds` / `permGradTexture.dds` are
optional procedural noise textures; missing is fine (Xenia fails them too). `D:\SHADERS\0X<hash>` cache files are
read, and written if the path is writable (see 7.3).

### 4.6 Time

`HalGetTickCount` must return real elapsed ms; a 0 return froze all timers. `KeQuerySystemTime` writes a real
FILETIME. Later the guest clock became a **virtual clock** (`LSWTCS_VCLOCK`, advances per scheduler quantum) for
run-to-run determinism; see 5.4.

### 4.7 Threads

- `ExCreateThread` r6 is `XapiThreadStartup`. Running the entry directly skipped per-thread CRT/TLS init. Run the
  startup wrapper with `(r3=entry, r4=arg)`.
- `KeTls*` slots are per thread. A global array "worked" only because the init above was missing; making it
  `thread_local` without running the startup wrapper crashed. The main thread (started via `_xstart`) also needs the thread-attach half
  (`sub_8229F180(1)` in LSWTCS).
- Honour the affinity byte (`flags >> 24` → PCR+268 cpu id). XAudio's per-CPU barrier spun forever without it.
- `ObReferenceObjectByHandle` must return the object for guest-thread handles so `KeResumeThread(obj)` works.

### 4.8 Synchronisation objects

- `KeWaitForMultipleObjects`, `KeInitializeSemaphore`, `KeReleaseSemaphore` were no-ops: implement them
  (DISPATCHER_HEADER SignalState at +4, WaitAny/WaitAll, auto-reset types 1/9, semaphore types 2/5).
- Pointer validation ranges: the host audio thread's stack lives in the 0x9F physical view, so waits there
  returned STATUS_TIMEOUT instantly until the limit was raised from 0x94000000 to 0xC0000000.
- Infinite waits capped at 16 ms break XAudio's render callback handshake; retry or wait properly.
- `RtlEnterCriticalSection` must block (GilYield + real lock). Returning "unlocked" after 100k no-op yields let
  two D3D workers into the device swap at once → stale cursor write-back → negative segment lengths → dropped IBs.
- Spinlocks (`KfAcquireSpinLock`, raise/lower IRQL) are not no-ops: on the 360 they disable preemption. See 5.3.
- `KeRaiseIrqlToDpcLevel` depth leak (`LSWTCS_IRQLFIX`) made main/GPU threads hold 1.3 ms turns → audio underruns.

### 4.9 Live/Xam services

- `XNetGetTitleXnAddr`: return 1 (STATIC) with a filled XNADDR (192.168.1.100, non-zero MAC). 0 (PENDING) polls
  forever; 8 (NONE) hard-stalls boot in a rarely tested offline path.
- Real XNotify listeners (manual-reset event + queue per listener, mask area `(id>>25)&0x3F`), startup
  notifications per Xenia, and `XamShowDeviceSelectorUI` dispatched headless as `XN_SYS_UI 1` → complete →
  `XN_SYS_UI 0`. Without UI-closed notifications the title screen re-showed the device selector on every A press.
- `XamContentGetDeviceData/State/Name`, `XamUserGetXUID`, `XamUserGetName`, content enumerators with valid
  handles and NO_MORE_FILES, `ExGetXConfigSetting` (language, region) all needed real values.
- `XMsgStartIORequest` app 0xFB msg 0x000B0006 is rich presence, periodic and harmless; it was a false lead.

### 4.10 Host file write path (devkit)

The game writes its shader cache through a devkit host-file path that our stub dropped (0-byte files) and never
closed. Route the 0xF001xxxx handles' write and close directly. This is what finally made the game's own shader
compiler output persistent (7.3).

### 4.11 Audio stack

- XAudio2 render-driver clients: record `{callback, arg}`, a guest cell holding `arg` passed as r3, handle
  `0x41550000|idx`, a dedicated guest worker thread joined to the scheduler at register time, 8 initial credits,
  credits granted on a 5.33 ms cadence (device-paced from OnBufferEnd once a real host output exists).
- XMA: Xenia's `XmaContextNew` compiled unchanged against a shim, FFmpeg fork from the pinned submodule, 320
  contexts, the game's `stwbrx` kick/lock/clear MMIO sites redirected to `lswtcs_xma_mmio_store`.
- `MmGetPhysicalAddress` is the identity here, so XMA buffer pointers are full VAs. The Xenia-style
  `TranslatePhysical(p & 0x1FFFFFFF) + 0x80000000` sent heap buffers into the XEX image and decoded PCM overwrote
  the `.rdata` constant 1.0f → NaN → a float-wrap loop froze the main thread in levels.
- The reverb DSP (`sub_827E2208`, XAPO 5.1 reverb, ~200 KB state) took 39 % of the audio thread. It was
  re-generated natively from the recompiler's comments (`tools/gen_native_reverb.py`, shadow-state compare
  `LSWTCS_REVERBCHECK`, WAVs byte-identical). The win was moving it off the GIL and off core 0, not raw speed.

---

## 5. Threading: the cooperative scheduler and determinism

The port runs all guest threads on one host thread at a time (the "GIL"), a temporary measure that made the game
debuggable. The Switch Lite target has 3 usable cores and real multithreading remains future work; every fix
below was chosen to survive that.

### 5.1 Why host threads were the master blocker

Guest spinlocks were no-ops and sync objects did not serialise host `std::thread`s, so shared state (device table,
FS structures, heap) was corrupted at random points. Symptoms moved on every rebuild. `LSWTCS_NOTHREADS=1` (create
a handle, do not spawn) made everything deterministic and proved it, but with no workers the game loop never ran.

### 5.2 The scheduler

Deterministic round robin over guest threads: fixed ids (main = 0, workers in create order), one turn variable and
a condition variable; a worker joins at the guest's create/resume call, not when its host thread starts. Host
blocking points (`NtWait*`, `KeDelay`, contended critical sections) mark the thread not runnable (`GilYield`
RAII). A quantum in `PPC_FUNC_PROLOGUE` (every 1024th function entry) yields so pure guest spin-waits hand off.
Result: 7 to 8 of 8 runs bit-identical, no race crashes.

Three rules learned the hard way:

- **A thread blocked on an OS primitive must not hold the turn.** VdSwap's raw `std::lock_guard` deadlocked
  against the quantum (main yielded while holding the mutex, worker blocked on it while holding the turn).
  `GilMutexGuard` acquires like `RtlEnterCriticalSection`: try-lock, else yield-turn and retry.
- **Time must pass inside spins.** A 0.5 ms timed wait polled `[KPRCB+88]`, which only advanced from VdSwap; a
  spin reached before VdSwap livelocked. Register every KPRCB and advance all ticks from the quantum.
- **Blocking waits beat cooperative polling for throughput.** Polling every turn gave ~9 waiting threads 47 µs
  turns each; the loader got 12 %. `LSWTCS_BLOCKWAIT` (leave the rotation, sleep on a condition variable
  notified by `KeSetEvent`/`KeReleaseSemaphore`) cut hub load from 74 to 100 s to about 2 s.

### 5.3 Spinlocks under a cooperative scheduler

`SPINGUARD`: a per-thread depth incremented by acquire/raise-IRQL and decremented by release/lower; while > 0 the
quantum does not preempt. A global counter deadlocks (suppresses everyone). Plus spin-wait detection: a "lock" held
across more than 8 quantum calls is a spin-wait at raised IRQL (the GPU worker polling a fence) and must yield
periodically. This turned random crashes into a reproducible stall.

### 5.4 Determinism has layers

1. Run-to-run: fixed by the scheduler plus the virtual clock (guest time advances per quantum, so time-based
   logic cannot race the instruction stream). Only the cold first run differs (OS file cache).
2. Build-to-build ("layout lottery"): any code edit shifts the quantum alignment and the allocation sequence, so a
   stall could move or appear. Mitigations: `LSWTCS_NOQUANTUM` (switch only at guest sync points; deterministic
   but starves workers, debug only), `LSWTCS_NOTHREADS` for compiler debugging, atomic compile (no yield while the
   shader compiler runs), and the **host-hook pattern** (5.5). Fixing the underlying races (spinlocks,
   critical sections, stale state) is what ended the lottery, not pinning addresses.
3. `printf` in hot paths perturbs races. Replace with `dbg_ram` (RAM-buffered, dumped once, flushed on crash).
   Removing five `printf+fflush` from `NtReadFile` took init completion from 1 in 30 to 10 in 10.

### 5.5 The host-hook pattern (edit generated code without moving the layout)

Put fix logic in a host function in `kernel_stubs.cpp`; in the recomp file add one file-scope `extern "C"`
declaration (no code) and a one-line call at the site. Scalars declared mid-function must be split
declare/assign or other `goto`s fail to compile. Host-only edits still shift addresses slightly, but they do not
re-trigger the pre-menu stall that a large inline edit did.

### 5.6 Frame limiter and the GIL

The limiter slept in VdSwap while holding the turn; at 60 fps a 128 KB bank trickled in 50 s. Pace off the
rotation (sleep under GilYield), and pace once per guest frame, not per VdSwap caller (main plus two render
workers each paced against one deadline → 20 game ticks per 60 presents). On Windows call `timeBeginPeriod(1)`
or sleeps overshoot to ~24 fps. Present with `Present(0,0)` so the limiter is the only timing authority.

### 5.7 CPU profiling that worked

`LSWTCS_SCHEDPROF` (wall time each scheduler id holds the turn, idle %, per-thread CPU via the platform tick
counter). `LSWTCS_SAMPLEPROF` (sampling profiler, per-thread top functions; `=2` only while files are read).
Findings: the GPU submit worker held the GIL 56 % of wall time because the PM4 walk and replay ran inside the
guest's turn; the loader spent 64 % in the LZ2K bit reader; the audio thread 39 % in reverb.

---

## 6. GPU: Xenos command stream to a host renderer

### 6.1 Buffers and the ring

`VdInitializeRingBuffer base, log2` → size is `1 << (log2 + 3)` bytes (an early guess of half that size broke
walks). The ring holds INDIRECT_BUFFER packets (op 0x3F) into a linear command region; `buffer_ptr` passed to
VdSwap is the IB-region write head, **not** a ring offset (using it modulo ring size made ring processing
random). Physical IB addresses map to guest `phys + 0x80000000`; all dwords are big-endian. RPTR write-back is
enabled by `VdEnableRingBufferRPtrWriteBack`.

### 6.2 PM4 decode facts that were wrong at first

- Type-0: `count = ((hdr>>16)&0x3FFF)+1`, `reg = hdr & 0x7FFF`.
- Type-3: `op = (hdr>>8)&0x7F`. **0x21 is REG_RMW, not a draw.** Only 0x22 (DRAW_INDX) and 0x36 (DRAW_INDX_2)
  draw. Weeks of "46 draws" were REG_RMW miscounts.
- **IM_LOAD_IMMEDIATE is 0x2B** (not 0x28). The inline VS/PS microcode before every UI draw was invisible until
  this. Packet: d0 = shader type, d1 = start<<16 | size, then ucode.
- 0x2F LOAD_ALU_CONSTANT (15k packets were dropped; constants never reached the register file), 0x55
  SET_CONSTANT2, 0x56 SET_SHADER_CONSTANTS (absolute index), 0x2D SET_CONSTANT with loop type 3.
- 0x3B INVALIDATE_STATE, 0x3C WAIT_REG_MEM, 0x45 COND_WRITE, 0x50/0x51 bin mask, 0x60 to 0x63 bin mask/select,
  0x5A EVENT_WRITE_EXT (see 6.7).
- Register file bases: ALU constants 0x4000 (2048 dwords: VS c0 to c255 then PS), fetch constants 0x4800 (32
  slots × 6 dwords; a vertex fetch const is `0x4800 + 2*const_index` from the vfetch instruction; slot 0 was a
  **texture** fetch, not a vertex buffer), bool 0x4900 (not texture slot 0), loop 0x4908, RB regs 0x2000.
  Xenia's disassembly names vertex fetch constants reversed (`vfN` = constant 95−N).
- RB_MODECONTROL 0x2208 low 3 bits: 4 = colour+depth render, 5 = depth only, 6 = resolve (copy). Draws before
  any surface/mode setup read as mode 0 (ignore).

### 6.3 Read-only extraction first, then fences

Servicing IB-level EVENT_WRITE fences while the game was not ready crashed inside fence-completion code. The
first working renderer only captured register state and draws. Later the game's real flow control had to be
honoured (6.5).

### 6.4 Shaders are precompiled ucode in the assets

Menu and world draws use precompiled Xenos microcode loaded with IM_LOAD from GSC assets (sizes 141/183/132/30
dwords in LSWTCS matched Xenia's dumps). Only the few 2D/UI programs go through the runtime HLSL compiler (7).
Captured ucode was byte-identical to Xenia's `--dump_shaders` output, so matching by content works.

### 6.5 The D3D driver's predicated tiling and the worker interrupt

This is the part that made the hub world appear and is probably identical across NU2 titles on 360.

- After boot, D3D enters predicated tiling: EndTiling increments a deferral counter, segments are parked on a
  per-CPU list instead of being kicked, and per-CPU worker threads replay them after a GPU INTERRUPT whose ISR
  reads scratch registers 4/5 (callback + argument). Workers parse records: 0x80 header, 0x81|len segment
  (kick), 0x86/0x87 tile loop, 0x8C handler/ctx, 0x8D mask, 0xC0 link/terminator.
- Required emulation: scratch-register write-back (0x578 to 0x57F → `[[dev+10900] + 4i]`, including type-1
  packets); fire the in-IB INTERRUPT only for the tiling callback (`LSWTCS_IBINT=2`); keep the original deferral
  (`NODEFER=0`); after the ring walk catches up, yield to the worker until its per-CPU queues drain
  (`TILEDRAIN`); ring-space waits must run the walker before claiming "caught up" (`REALGET`); **bin
  predication**: skip type-3 packets with header bit 0 set when `(bin_select & bin_mask) == 0`, tracking
  0x50/0x51/0x60 to 0x63 (without it replayed segments re-fired the tile callback 13.7 M times).
- `EVENT_WRITE_EXT` (0x5A): fake full-screen extents like Xenia; the driver derives per-draw bin masks from
  them and garbage extents predicated the world off in tiles 2 and 3.
- Three horizontal tiles (EDRAM rows 0 to 320 / 32 to 320 / 32 to 128 in LSWTCS at 1280x720 4x MSAA) resolved to
  base, base+288 rows, base+576 rows. Composite sub-range resolves into fetch-sized textures.
- GPU WAIT_REG_MEM emulation (`LSWTCS_WAITREG`) caused a post-hub freeze; default off.
- MMIO: `PPC_MM_STORE_U32` to 0x7FC8xxxx is a plain store. The ring kick (wptr at 0x7FC80714) must be observed
  (`LSWTCS_RINGWPTR` exact rptr→wptr walk replaced a NOP-frontier heuristic that replayed stale IBs).
- Ring-wrap waits and "GPU caught up" hooks (`ppc_ringbuf_advance_get`, `lswtcs_ad778_get`,
  `lswtcs_ad6a0_phase`) must not report more progress than real. Setting GET = PUT unconditionally freed every
  D3D vertex-shader slot at once, so one mesh's patched shader was overwritten by the next before the deferred
  walk read it (per-character shadow lines). `LSWTCS_GETMODE=1`: GET = max(GET, awaited fence). Any "wrong shader
  variant / wrong vfetch stride" bug → suspect fence reporting first. The CP phase mirror lives in GPU physical
  space (0xA0214000); validate with `>= 0x80000000` and no upper bound.
- Physical aliasing: a 512 MB section mapped at 0x80000000, 0xA0000000 and 0xC0000000 (`LSWTCS_PHYSALIAS`); the
  physical bump allocator never straddles 0xA0000000.

### 6.6 Translator and backend (PC)

Option chosen: vendor Xenia's `DxbcShaderTranslator` as a library (separable, ~13k lines with xenia/base, fmt,
DXBCChecksum) with Xenia's bindful root signature (b0 system constants, b1 float constants, b2 bool/loop, b3 fetch
constants, t0/u0 shared memory, textures from t1, samplers). A 512 MB shared-memory buffer with content-hash
deduplicated uploads; PSO cache keyed by shader pair, modifications, blend, depth, primitive; CPU texture untile
via Xenia's `texture_util` (BCn kept compressed, swizzle to SRV mapping, sampler from the fetch constant).
Geometry shaders for rect lists, quad lists and point sprites are Xenia's `CreateDxbcGeometryShader` extracted
verbatim; fans are converted by copying raw guest index elements. Xenia's CPU `shader_interpreter.cc` was an
excellent oracle and stopgap (ran the real VS per vertex to find the NaN camera).

### 6.7 EDRAM render targets and resolves

Host RT per (EDRAM base, pitch×msaa, format), all 2048 rows; 4x MSAA as sample space so fast clears land right;
resolve = blit shader into a texture keyed by destination physical address; texture binds check resolved
destinations first with a guest-memory fingerprint for staleness; present blits the resolve at the swap
front-buffer taken from the PM4_XE_SWAP packet (the CPU-side VdSwap address is the other buffer of the pair).
Frame pattern: clear → resolve previous → draws → swap. Shadow pipeline: mode-5 shadow map → resolve → half-res
mask pass sampling scene depth and shadow map (both fetch format k_5_6_5 swizzle XXXX, border white) → packed mip
chain → composite. Depth resolves are stored as R32_FLOAT where hardware gives raw D24S8 bits; keep in mind if
masks look off.

`RB_COPY_DEST_INFO` bit 24 (copy_dest_swap) must be recorded per resolve and applied when the resolved texture
is sampled (exchange R/B in the swizzle), not in the resolve blit (that turned the HUD blue). The world colour RT
resolved with destination format k_8 and sampled as k_8 needs the source RT format kept (`LSWTCS_K8RGBA`).

### 6.8 Per-draw correctness bugs with memorable signatures

- **Floor streaks**: per-frame sampler heap overflow (2,000 bindings vs 1,024 slots). Content-keyed sampler cache.
- **Big head wedge**: float constants bound as unsized root CBVs; relative reads `c[a0+N]` past c255 read the
  next draw's bytes. Pad 256-entry blocks to 512 and declare the float CB as 512 when the translator reports
  dynamic addressing.
- **Stretched default-texture shards when a character runs**: CPU-written particle vertex pages change
  mid-frame; a "hash once" shortcut skipped the re-hash. Only skip pages unchanged for 8 frames.
- **Shared-memory residency overlap**: keying residency by start address alone left stale bytes behind a
  "matching" range (misaligned per-frame vertex data, black trapezoid). Key by range, evict overlaps; later moved
  to 4 KB page hashes at record time (8 MB/frame → 14 KB).
- **Yoda spike**: a skinning VS morph blend fetches a second stream past the fetch constant's size and read
  stale shared memory. Both translators now zero an element past `size` (`LSWTCS_VFETCHCLAMP`). Four plausible
  theories were built, pushed and disproved on the console before RenderDoc pixel history found it; see 12.5.
- **Pause menu showing a stale cutscene frame**: full-frame resolves were never dead-skipped.
- **Wrong viewport divide**: `PA_CL_VTE_CNTL` W0_FMT=1 means divide by w (inverted once → 2x zoom).
- **"Press START" text**: drawn with `DrawPrimitiveUP` quad lists using one of the five runtime-compiled UI
  programs; with the compile failing the program object had null VS/PS, so the text inherited the clear shader
  and was invisible. The game did submit it; a long "the game never submits text" theory was wrong (see 7.3).

### 6.9 Blue tint after the switch-return fix

Fixing the ERROR returns made an engine texture-format function work (type → D3DFORMAT), so render-to-texture
surfaces arrived as k_8_8_8_8 with a real swizzle instead of garbage format 2. The port then needed the
copy_dest_swap handling from 6.7. Found by bisecting repairs with the per-function gate.

### 6.10 Frame pipeline performance (PC, then Switch)

In order of payoff: stop holding the GIL during the present fence wait; never `getenv` in walker/record/replay
paths (18 to 21 ms → 1 ms); do not memcpy the 80 KB register file per draw; vertex residency at record time with
page hashes; bind cache on the render thread (replay 5.5 → 2.9 ms); constant-block dedup; a dedicated render
thread with one frame in flight (GIL work 9.7 → 5.3 ms/frame); `GpScope` timers cost 30 to 50 ns, so do not wrap
per-texture hot calls. Untiling (6.11) and dead-resolve skipping came next.

### 6.11 Untiling (Switch, also valid on PC)

Cutscenes submitted ~7,200 draws per frame: the same draws per tile with different scissors (515 of 810 hub draws
were repeats). `plan_untile` detects tile groups (equal draw counts and content keys, decreasing viewport
bottoms), draws tile 0 with the scissor extended to the full height, skips later tiles' draws, shifts their
resolves' rows, and replays later tiles' EDRAM clear quads after tile 0's (else rows below 320 never clear and old
frames stack as a staircase). Replay 9.4 → 4.8 ms in Eden. A walk-time variant (`LSWTCS_TILESKIP`) recognises the
same IB re-run under another bin select.

---

## 7. The NU2 shader pipeline

### 7.1 What the game actually does

The engine assembles HLSL at runtime: generated `#define`s (`USE_attribute_*`, `USE_varying_*`,
`RENDER_TARGET_COUNT`, `COLOR_FACTOR`) plus an **uber-shader template embedded in the executable** (`#pragma
nu2_use(...)`, `vertexProgram`/`fragmentProgram`, compiled twice under `BUILD_VERTEX_SHADER` /
`BUILD_PIXEL_SHADER`). It hashes the source, looks for `D:\SHADERS\0X<hash>` (pak lookup first, then file), and
on a miss compiles with the on-disc D3DX Xenos compiler (`sub_824A5D00` → `sub_82549080` parser → type-graph
passes → microcode emitter). The cache write then fails on a read-only disc, so Xenia and a retail console
recompile every boot. The PC port of the same game calls `D3DXCompileShader` with the same HLSL (confirmed in
Ghidra), so the HLSL is standard.

### 7.2 What broke the compiler in the port, in the order it was peeled

1. Empty source (broad scan zeroed the template, 3.2).
2. E_OUTOFMEMORY (broad scan shredded the heap free list, 3.2).
3. Per-thread compiler context aliased by temporaries (TLS and thread startup, 4.7).
4. Empty input semantics (`float4 position: ;`) and asserts 3523/3524/3543: the semantic-descriptor tables in
   `.data` were lazily computed caches captured half-filled in the dump; repaired from Xenia dumps
   (`lswtcs_fix_semtable`). A string-patch `SEMFIX` validated the diagnosis but could not drive a real compile.
5. Type-graph "corruption" (wild parents, cycles, sentinel 36 vs 0xFFFFFFFF, container_of −36 walks): a long
   chain of consumption-side guards (ROOTFIX, SELFGUARD, CYCLEGUARD, SENTGUARD, CHILDGUARD, NODEGUARD,
   CONTAINERGUARD, NULLITER, LISTGUARD, D070PROG), each advancing one phase. **All of these are now default-off
   and unneeded.** Once the stale-dump state, TLS, heap and cache write path were fixed (October 2026), the
   unmodified compiler produced all five UI shaders byte-identical to Xenia's cache files on PC and in Eden.
   The "wild parent pointer" was a freshly allocated, not-yet-filled node; assert 3528 was an artifact of a
   trivial stub shader whose symbol never entered the hash table.

Lesson: when a large subsystem seems "systemically broken", look for one upstream corruption (here: dump state and
thread init) before guarding its consumers.

### 7.3 Shipping the cache

Run Xenia with `--allow_game_relative_writes=true` and the game writes the cache files itself. Cache format: u32
→ program+20, u32 len + VS blob (flags 0x102A1101), u32 len + PS blob, u32 N parameter records. The port ships
`SHADERS/`. A cache miss now compiles and writes the file at runtime (needs 4.10). A compile failure used to mean
crash or invisible effect (an Episode 3 cutscene shader asserted 4801 and the longjmp skipped cleanup; the next
compile crashed in a symbol-table destructor). The abort now saves the HLSL for offline replay.

### 7.4 Dead ends worth not repeating

- "Path B" (compile the game's HLSL with the host compiler and bind DXBC at draw time) was proven to produce
  valid shaders but needed the game's shader-object format and a way to make the engine proceed; the engine
  gates asset loading and material setup on a *returned* shader object. Placeholder cache files (random real
  microcode under the requested hash names) did make the game progress, which proved the gate, but garbage
  shaders break everything downstream.
- Register stripping (`: register(cN)` removed so the host compiler could pack) is wrong: NU2 register numbers are
  Xenos ALU constant indices 1:1 and must map to a flat `c[N]`.
- A harvester that pairs SHAD opens with compile calls worked, but the real shaders were in the assets all along.

---

## 8. NU2 game-logic gates (boot to hub)

These are engine mechanisms, largely identical across TT Games titles of the period. Addresses are LSWTCS.

### 8.1 Boot sequence

18 init tasks run inline from one orchestrator, then a one-time post-init block registers callbacks and returns.
The shader manager runs during task 11, inline on the main thread. GAME.DAT is mounted in task 16 (header, seek
to TOC near EOF, read TOC). Xenia's open order (SMBPATH → perm textures → SHADERS hashes → GAME.DAT → GAME1.DAT →
SCRIPTS\AI.PAK → DOGGEDATTACK.SCP → LEVELS\LOSTTEMPLE\LOSTTEMPLE.TXT → LEVELS\TITLES\TITLES.* → Titles.xma →
MOVIES\NTSC\DEMOINTRO.WMV) is the reference. Missing loose files are normal; content comes from the archive.
Loose-file opens are served from the archive through an **async stream request path that logs no NtCreateFile**,
so "file never requested" conclusions drawn from the open log were wrong three times.

### 8.2 Streaming

Two workers: one reads 128 KB chunks into a ring and bumps a completed counter; the other parses 12-byte block
headers and delivers. The consumer spins until in-flight sequence equals completed (both zeroed by the streaming
init; the dump had the sequence at 0x8B). LZ2K (LHA-style, static Huffman, sliding dictionary; QuickBMS has
`unlz2k`) decompression is ~80 % of load time on the Switch; SD reads are 42 to 51 MB/s and only 15 to 20 %.
Loader polls a read-ahead flag with `Sleep(1)` per 32 KB block; an event-based wake (`lsw_io_wait`) fixed load
parity with the PC build.

### 8.3 The loading screen, the job system and the titles chain

- `sub_8220D680` (reached via a thunk from the screen state machine) is the **loading screen**, not the menu: a
  black 50 %-alpha fade quad, one exit test `gate != 0 && timer <= f31`. The gate is set by the frontend loader
  job `sub_82208570`, which D680 submits through the job dispatcher `sub_82509160(fn, doneCb, data, size)` as a
  function pointer (a raw image scan for the `addi` immediate found it; "one direct caller" analyses miss
  function-pointer uses).
- Job system context: work event, not-paused event, node pool, critical section, worker thread, "initialised"
  flag. The dump had it initialised, so no worker was created and the job sat in a stale pool forever. Zero it at
  boot (`LSWTCS_JOBINIT`) or use pristine data.
- The job runs the level-context double-buffer swapper → populator (the only writer of the context's name,
  level name and screen back-pointer) → the titles level loader `sub_8220EB58` → GSC banks (`titles_us_360.gsc`
  text, `pictures_360.gsc` images) → the GSC→scene instancer, which iterates **texture banks** registered by the
  same job, resolving 1,748 art requests into display-list entities.
- Level-context array is static (two contexts); current/pending pointers are globals; the titles screen is not a
  level in the level DB, so "requested level = −1" is correct there. The level table (69 entries, stride 156) and
  the screen slot table (stride 304, level index byte at +163) are both worth dumping early.
- The renderer is a display-list walker over per-scene item lists (item types GEOMCALL, GEOMCALL2D, TXTRLOAD,
  MTL, DLIST, FX SCREEN FILTER, ...; 8-byte item records `0x80 + typeIndex`; a 10 MiB double-buffered arena whose
  per-frame bytes-used global is the best "is anything being drawn" metric: 0x200 bytes/frame = only the fade
  filter, Xenia 11 to 15 KB).
- After the loading screen: NuSound kill-and-wait loops, the demo intro movie (XMV, a separate GPU command
  stream; skip with `LSWTCS_GAMEROOT=X:/none/` for menu work), then the title screen (fly-by, logo, banner),
  then A → device selector → save → hub (Mos Eisley Cantina).

### 8.4 Hub and gameplay

- Hub loading screen has a **9.0 s minimum by design** (`[0x8200A108]`).
- Hub NPC streamer needs the init flag (3.3).
- Map events firing without the player: ERROR returns (2.4).
- Cutscene A/V drift: game time is capped at 100 ms per frame, so 3 to 5 s load frames lose game time while audio
  plays in real time. Reduce load time (LZ2K, I/O wake); do not raise the cap.
- The hub character-select and level entry work; online co-op is QNet over Xbox Live sessions (VDP + UDP), not
  system link (11).

---

## 9. Timing and frame pacing

Target 60 fps (Switch display). Guest timebase 49.875 MHz; `KeQueryPerformanceFrequency` returns that; tick
counts real; the virtual clock for scheduler determinism. Present without host vsync; the limiter is authoritative.
Captures (shots, resolve dumps, GPU profiling windows) cost game time and distort A/V tests; turn them off when
measuring sync. A per-frame floor written into a global that the game also uses as the nominal frame length
(`FTFLOOR`) made the intro clock run at 0.18x; only clamp at the two minimum sites.

---

## 10. Switch port

### 10.1 Platform layer

- Guest memory window: reserve with `virtmemFindAslr` + reservation, back each used range with `aligned_alloc`
  turned into code memory and mapped RW with `svcControlCodeMemory(MapOwner)` at the window offset. Eden does
  **not** fault on unmapped memory (reads 0, drops writes); hardware does, so bugs are silent in Eden. The
  touched ranges were measured on PC with a trigger file (`memscan_now`); re-measure after new game areas.
- **IPC rule**: the kernel refuses MapOwner code-memory pages as IPC buffers. `fsFileWrite` from the guest
  window returns 0xD401 and libnx silently retries through a few-KB-per-request safe path at 0.8 MB/s (vs 18 MB/s
  from a heap buffer). This "capture froze the console" bug cost three hardware sessions. Copy to the heap before
  any file, socket or audio IPC call whose source is in the window.
- Every thread goes through one trampoline (`pinned_start`) that pins core and priority when asked, logs the
  thread function, creator frames and allocator heap id. libnx starts all threads on the default core (0, where the
  guest threads live). Priorities: audio output 0x2B, glthread worker 0x2C, compile worker 0x2D; Horizon does not
  time-slice equal priorities, so a spinning worker at 0x2C next to audio at 0x2C made audio choppy.
- Off-core bursts for host work: `lsw_offcore_begin/end` move the current thread to core 2 at a chosen priority.

### 10.2 Memory allocator (rpmalloc)

- rpmalloc replaced newlib malloc for throughput (`LSW_RPMALLOC=ON`, `--wrap=_malloc_r` family). Its thread id
  read `tpidr_el0`, which libnx never sets, so every heap was "owned" by every thread and cross-thread frees
  corrupted span lists (crash under `XAudioSubmitRenderDriverFrame`). Use `tpidrro_el0`.
- mallinfo "in use" counts everything rpmalloc has mapped, including thread and global caches, so it cannot tell
  a leak from cache growth. The `[RPM]` breakdown (spans in use + huge + thread cache + global cache + reserved +
  slack), large-allocation call-site table (frame-pointer walk, `-fno-omit-frame-pointer` on the allocator) and a
  1/64 address-sampled small-block call-site table found a leak in one hardware run.
- A large or huge block freed on a thread other than the allocating one is **deferred** to the owner's heap and
  may never be released. malloc, use and free big buffers on the same thread.
- The long-session `std::bad_alloc`: a shader memo keyed by guest ucode *address* (unbounded map, ~37 entries per
  frame, ~400 MB/hour). Bounded 4096-slot direct-mapped memo in both bridges. Verified flat at 2.7 GB over 93,000
  frames. Steady state leaves ~450 MB of the 3.1 GB arena; the render thread's rpmalloc cache holds 225 to 270 MB.

### 10.3 Graphics on Switch (switch-mesa / nouveau GL)

- Depth: D24S8 handling fix (see HANDOFF_2026-10-07_switch.md); 1x MSAA; forward-jump shader rewrites and a GS
  early-return rewrite were needed for Eden correctness and are harmless on hardware.
- **GPU timestamps are ticks at 384/625 of real time**, not nanoseconds (Eden/yuzu use the same ratio). Unscaled
  values made the GPU look idle and sent work the wrong way. Sanity-check any GPU timer against the vsync-locked
  pause menu (16.67 ms).
- nouveau issued a MEM_BARRIER after every UBO bind; flushing the constant cache after buffer writes instead
  (`mesa_cbflush_edits.py`) took a level from 34.2 to 27.9 ms. `glCopyImageSubData` was slower than the blit path.
- Mesa glthread (driver work on core 2) is on by default after a hardware run showed render thread median 22.8 →
  15.1 ms. switch-mesa's EGL state tracker lacked `set_background_context` (worker jumped to 0 and died silently
  in Eden); add `thread_finish` before `eglSwapBuffers`/`eglMakeCurrent`; `__wrap_thrd_create` for newlib's
  `thrd_success`. The frame-end pipeline (`GLPIPE`, fences/upload/swap on the worker, +1 frame latency) helped
  only in Eden; on hardware it added latency and spun next to audio, so it is off.
- Compile-worker crash at level load: Mesa force-recompiled shared shaders on a cache miss while another worker
  linked them (`mesa_cache_race_edits.py`). Edit scripts must leave each edit's result final or the
  "already applied" check duplicates code.
- Per plain draw ~14 µs on hardware (~7 µs with pixels off) for every program: fixed per-draw cost, so draw count
  (untiling, dead-resolve skip) is the lever. At a GPU-bound spot, guest CPU wins do not change frame time.
- Program-binary caches on the SD card are allowed but the user's rule is pipeline optimisation over caching.

### 10.4 Test loop

- Eden: `switch/tools/eden_run.sh [secs]`, `eden_hub.sh` (boots to the hub via the `press_now` script file);
  `press_now` tokens include buttons and `capture`. Emulated SD lives under `%APPDATA%/eden/sdmc`; `SHADERS` and
  `Audio` there are junctions into the repo, so never move those folders.
- Hardware: the console is an MTP device while an MTP responder (DBI) runs. `switch/tools/mtp.ps1
  pull|push|ls|ren`; `.Size` reads 0 over MTP (use `System.Size`); `CopyHere` onto an existing file is silently
  skipped, so push renames the old file to `*_prev_<time>` first; always pull back and compare SHA-256; the
  console sleeping drops MTP. Read `stdout.log` with `strings` (binary junk). A forwarder NSP (title
  054C535443530000) launches `lswtcs.nro` from the Home menu.
- Console A/B method: park builds under descriptive names, stand ~30 s at one spot per build, compare the same
  draw-count spot and scheduler steady state, not different play routes.
- Capture combo (ZL+ZR+right stick): screenshot, resolve dump, frame-time ring and a 512 MB guest memory snapshot
  copied on a background writer thread; falls back to a paused, heap-staged write when the heap cannot hold the
  copy.
- Rules from the user: never delete on the SD card (replace is fine), ask before every SD copy, no autostart
  during playtests (`LSWTCS_AUTOSTART` pulsing Start opened the pause menu repeatedly and looked like a texture
  glitch), optimise for hardware not Eden, PC build is the baseline target, pipeline over cache.

---

## 11. Networking

The game uses QNet over Xbox Live sessions (VDP and UDP sockets), not system link. All stubs returning 0 without
writing outputs are the correct "offline" state (single player only sends rich-presence messages). The Switch
layer (`lsw_net.inc`, `lsw_net_host.cpp`, `LSWTCS_NET=1`, peers by IP) maps session and socket calls onto BSD
sockets with the Switch account nickname as gamertag and a derived XUID. Two consoles play over LAN. Keep
`XNetGetTitleXnAddr` STATIC. Never contact Microsoft services. The join stall was a recompiler control-flow bug
(2.5), not protocol.

---

## 12. Diagnostic toolkit and methods that paid for themselves

### 12.1 Logging

`dbg_ram(fmt, ...)`: 256 MB append buffer, dumped by a timer thread and by the crash handler. Zero perturbation
compared with printf. Exception: a fast abort path needs `printf+fflush` to a file (the timer never flushes).
Probes in recomp files must log via `dbg_ram`; `fprintf(stderr)` is not captured. A hard kill leaves only the
pre-stall chunk, so "frame N then frozen" is a real hang.

### 12.2 Debuggers

- cdb: attach to a spinning process, `~*k`, `qd` to detach. Under NOTHREADS use `~0`. Resolve
  `LSWTCSRuntime+0xRVA` with addr2line `-i` or a full `nm --numeric-sort` table (host functions too). The running
  thread is the one whose innermost frame is not the scheduler wait. Read guest memory live: `g_base` from the
  banner, `dd 0x<host>`. A write breakpoint on the PC build stays attached (detaching inside a bp handler crashed
  twice).
- Hardware watchpoint (`LSWTCS_WATCH`, DR0/DR7 via VEH) and the page-guard range watch (`LSWTCS_BUBBLE`,
  logs every access to a guest range with the host RVA, immune to layout shifts) each pinned a writer in one run.
- WinDbg TTD is installed; backwards data breakpoints answer "who wrote this" in minutes.
- RenderDoc: in-process capture (`LSWTCS_RDOC`, F12) on PC. Offline replay of resolve/composite pixels is
  unreliable (showed clean frames when live was broken); trust `resdump` PNGs and thumbnails. Its shader debugger
  mis-executes Xenia's `switch` (falls through), and post-VS readback of Xenia shaders is garbage even for clean
  draws. Pixel history and pixel bisection (`tools/rdoc/`) to the culprit draw, then its real constants and
  shared memory, is the method that found the Yoda spike. RenderDoc's crash handler hides our crashes
  (`LSWTCS_NORDOC=1` + `cdb -g -G`).
- In-process PNG capture (`LSWTCS_SHOTS`, trigger file `shot_now`), resolve-target dumps (`resdump_now`),
  per-draw logs in a window (`xdlog_now`, `imlog_now`). PrintWindow returns black on a flip-model swapchain.

### 12.3 Oracles

- Xenia: `--log_level` for the boot order; `--dump_shaders` for ucode and translated DXBC; guest memory at
  `host = guest + 0x110000000` via `ReadProcessMemory` (`xdump.ps1`, `xdump_range.ps1`); RenderDoc on Xenia for
  the correct draw list; `--allow_game_relative_writes` for cache files. Xenia exits the title screen after about
  4 to 5 minutes; dump early. Static globals compare directly; heap objects do not (dump the heap region too,
  a 0x82000000 to 0x96000000 dump missed the screen object at 0xEEE8A480). A dump taken before the image was
  mapped is all zeros and is not evidence.
- Ghidra 360: raw import at 0x82000000, `PowerPC:BE:32:default`, **force-disassemble the whole code section**
  first (`LSW360Disasm.java`) or nothing is analysed; mark the `__savegprlr/__savefpr` ladders as returning
  (+773 CALL_TERMINATOR overrides otherwise). Headless `-noanalysis -postScript X.java` runs in a minute; `.py`
  post-scripts need PyGhidra. Negatives are not evidence (functions reached only indirectly are not created;
  `getFunctionContaining` may return nothing). Decompilation of VMX128 is unsupported; read the recomp C++.
- Ghidra PC: the GOG PC port (x86, D3D9, `d3dx9_35.dll`) is the same engine. It confirmed the HLSL compile flow
  and the node-init sentinel, but D3DX internals are in the DLL. Match by structure, not by offset.
- Image scans beat xref tables for function-pointer uses (`addi rX, rY, imm` of the target).

### 12.4 Memory telemetry (Switch)

`[NXMEM]` every 600 swaps and after every level-load stall: heap arena/in use/process memory, texture/RT/program
counts; `[RPM]` allocator breakdown and call-site tables; thread table with creator frames;
`switch/tools/nxmem_report.py <log>` resolves everything in one addr2line call and prints per-site growth curves.
`crash.log` is only written for data aborts; `bad_alloc` runs only write `stdout.log`.

### 12.5 Method lessons

- Measure before theorising. The vfetch clamp bug consumed four pushed builds of guesses; one capture settled it.
- One build per hypothesis is expensive on hardware; bundle all probes into one build and run once.
- Exit code 124 from `timeout` means still running (stable), not a crash. 139 is SIGSEGV.
- A launch inside a background task console dies when the task tree is reaped (CTRL_CLOSE, clean exit 0). Launch
  from a user terminal or a script.
- Automated code cleanup by brace matching removed a function wrapper and its body (blank screen). Diff call
  counts against a backup after any automated edit.
- Patch scripts: write `.py` files with the editor tool (heredocs mangle `\n`); sources may be CRLF.
- Keep backups per milestone (`backups/<date>_<label>`) and name them.

---

## 13. Red herrings and retracted theories (do not re-derive)

- "Script command #1213 / 12 veneer ladders / scripts never link": the "command registry" at 0x82101F50 is the
  PE `.pdata` RUNTIME_FUNCTION table; the 16-byte ladders are linker long-branch veneers; CMDLOG hits = 0 is
  expected. Three sessions.
- "The title screen is a Bink video": no `.bik` is opened; the title is geometry plus the XMV demo intro.
- "Perm textures gate init": optional.
- "Audio stub writes host pointers into the coin sound node": that corruption was the dispatch-table collision.
- "The wild type-graph parent pointer": a freshly allocated node. "Assert 3528": stub-shader artifact.
- "Game reads GAME.DAT one byte per NtReadFile" and the read-ahead cache built for it: the real reads are 128 KB.
- "Non-determinism is thermal throttling": it was printf perturbation, then host thread races.
- "Fence servicing crashes the game, so the CP must stay read-only": true early, false once the predicated tiling
  worker path was emulated.
- "GPU idle on the Switch, feed it faster": unscaled timestamps (10.3, ratio 384/625).
- "Menu material shaders are gated on the compiler": the engine never reached material setup; the gate was the
  job system.
- "Texture support is the next step" (June): no textured draws were submitted at all in the reachable state.
- "Stable == progress": a stable 60 fps loop with draws stuck at 2 was a frozen state machine.

---

## 14. Recommended order of work for a sibling title

1. **Image**: produce a pristine image from the XEX (3.1). Do not use a memory dump. Keep the broad scan only as
   a tool with text and float protection.
2. **Recomp hygiene**: apply 2.1 to 2.11 as a checklist (indirect guard, table base, switch u32, ERROR returns
   and mid-jumps scripts, VMX128 stubs, divide guards, noreturn asserts, timebase, FPSCR). Build at -O2.
3. **Kernel stubs**: 4.1 to 4.10 line by line. Verify with Xenia's boot log: same file open order, same status
   codes, NtReadFile sizes 8 then TOC.
4. **Scheduler**: start with the cooperative scheduler, SPINGUARD, blocking waits, virtual clock, GilMutexGuard,
   KPRCB ticks. Aim for bit-identical runs before any rendering work.
5. **Boot gates**: trace the 18 tasks, the loading-screen loop and its gate, the job system, the level-context
   populate-then-load chain, the texture-bank registration. The display-list arena bytes-used global is the
   progress metric.
6. **GPU**: PM4 extractor with the corrected opcode table and register bases; read-only first; then the
   predicated-tiling worker path (6.5) and EDRAM resolves (6.7); vendor Xenia's translator (6.6). Validate ucode
   against Xenia dumps by content.
7. **Shaders**: let the runtime compiler run once 1 to 4 are right; capture its cache via Xenia; ship `SHADERS/`.
8. **Audio**: XAudio clients, XMA via Xenia's decoder, affinity, wait ranges, reverb off the main core.
9. **PC performance**: 6.10 in order; render thread; untiling.
10. **Switch**: platform layer (10.1), rpmalloc fixes (10.2), Mesa edits and glthread (10.3), telemetry (12.4),
    then the capture and MTP workflow. Verify on hardware early; Eden hides memory faults and mis-scales timers.
11. **Gameplay regression sweep**: hub NPCs, map events, cutscene A/V, pause menu, level transitions; compare
    globals against a Xenia snapshot when anything is missing.

---

## 15. Key files in this repository

- `LSWTCSRuntime/source/kernel_stubs.cpp`: HLE stubs, scheduler, PM4 walker, record stage.
- `LSWTCSRuntime/source/main.cpp`: image load, boot patches, guest dump, capture, watchpoints.
- `LSWTCSRuntime/source/gpu_d3d12.cpp` + `gpu_xedraw.inc` + `xenos_dxbc/`: PC replay, translator bridge,
  textures, geometry shaders.
- `LSWTCSRuntime/xma/`: XMA decoder shim; `source/host_audio.cpp`, `native_reverb.cpp`.
- `Convert 360/LSWTCS/output/`: generated code (edits tracked in `patches/recomp_output_edits.patch`);
  `output_ref/` pristine.
- `tools/`: regen passes, switch-return fixers, RenderDoc scripts, symbolic PPC dissection.
- `switch/`: build, platform layer, GL backend/bridge, Mesa edit scripts, rpmalloc, tools (MTP, Eden, nxmem).
- `HANDOFF_*.md`: dated session handoffs with measurements; this document cites them where a section was
  condensed.
