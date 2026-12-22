# USB link: live log, stats and file transfer while the game runs

Device side: `switch/source/usb_link.cpp` (libnx usbComms, the console enumerates as `057E:3000`). PC side:
`switch/tools/usblink.py` (pyusb + libusb-package, installed in the user's Python on 2026-12-20).

## One-time setup on the PC
1. Start the game with the USB cable in the PC (DBI must not be running: it owns the USB port otherwise).
2. Run Zadig (https://zadig.akeo.ie), Options > List All Devices, pick the `057E:3000` entry ("libnx usbComms" or
   "Nintendo Switch"), driver WinUSB, Install. This does not touch the MTP device DBI uses (`057E:201D`).
3. `python switch/tools/usblink.py` : the log streams live, a `[STAT]` line arrives every second.

## Everyday use
- `usblink.py` interactive: live log + stats, type commands (`shot`, `report 1`, `threads`, `set LSWTCS_X=1`, `ls`,
  `get shot_2401.png`, `put switch/build/lswtcs.nro`).
- `usblink.py deploy switch/build/lswtcs.nro` : push + restart + follow. The old NRO becomes `lswtcs_prev_usb<ms>.nro`
  (never deleted); the console relaunches the title through the system (appletRestartProgram: forwarder -> hbl -> the
  new NRO), the tool waits for it to come back and streams the new session. `put` alone just copies; `restart` alone
  relaunches whatever is on the SD. A 108 MB push takes ~10 s at 11 MB/s (1 MB chunks).
- `usblink.py get stdout.log` / `get shot_1234.png` : pull files while the game runs.
- `usblink.py cmd report 1` : a memory report into the log (and therefore onto the stream).
- `LSWTCS_USBLINK=0` in env.txt turns the link off; the stdout tee stays (it costs nothing).

## Input injection and benchmarks
- `usblink.py pad <buttons> <ms> [--l x y] [--r x y]` : hold Switch buttons (A B X Y L R ZL ZR PLUS MINUS UP DOWN LEFT
  RIGHT LSTICK RSTICK, joined with +) and/or sticks (-1..1, y up) for ms. Face buttons are mapped by position like the
  real pad: Switch B = the 360 pad's A (confirm), Switch A = 360 B (back).
- `usblink.py macro <file>` : press / stick / wait / mark lines. `switch/tools/macros/title_to_hub.macro` takes the game
  from the title screen into the Cantina hub (recorded 2026-12-20).
- `usblink.py bench <file> [--csv out.csv]` : resets the frame-time histogram, runs the macro, prints frames / avg fps /
  p50 p90 p99 / max from the console's 1 ms histogram (`fstat`), and writes the per-second stats lines to the CSV.
- Several tool processes in a row: the device drops off the bus for ~1 s after each one closes; keep a sequence in one
  macro (one process) rather than many `pad` calls.

## Protocol (for changes)
16-byte little-endian header `{magic 'LSWU', type, len, aux}` as one bulk transfer, then `len` payload bytes as a
second transfer; the receiver reads exact sizes. Device-side payloads are never a multiple of 512 bytes (split), so a
PC tool that starts mid-stream resynchronises on the next header. Commands: hello ping restart stat flush shot resdump report [n] threads set K=V env ls [dir] get <f> put <f> <size>
<crc>. Types: PC -> console `1 CMD` (text), `2 DATA`
(put payload); console -> PC `10 LOG`, `11 STAT`, `12 RESP`, `13 FILE_INFO`, `14 FILE_DATA`, `15 FILE_END` (crc hex;
aux 1 = open failed).

## Stats line
`t fps swaps posted replay(ms per frame) rtwait(guest wait per frame) progq inflight built tex rt heap(arena/used/free)
proc lockslept rt=<state>/<ms since the render thread last made progress>`.
