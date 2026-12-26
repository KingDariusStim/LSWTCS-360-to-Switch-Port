#!/usr/bin/env python3
"""Live link to the LSWTCS Switch runtime over the USB cable (switch/source/usb_link.cpp).

Setup once: pip install pyusb libusb-package; with the game running and the cable in the PC, bind the WinUSB driver
to the "libnx usbComms" device (057E:3000) with Zadig (Options > List All Devices). DBI must not be running.

  usblink.py                      interactive: live log + a stats line each second, type commands, Ctrl-C to quit
  usblink.py tail [--once] [--no-stats]    live log only (and stats unless --no-stats)
  usblink.py stats                stats lines only
  usblink.py cmd <words...>       one command, print the reply   (hello, ping, shot, resdump, report 1, threads,
                                                                  set NAME=VALUE, env, ls [dir], flush)
  usblink.py put <local> [name]   push a file to sdmc:/lswtcs/<name> (default: the local file's name); an existing
                                  file is renamed to <name>_prev_usb<time><ext> on the console; CRC-32 verified
  usblink.py get <name> [local]   pull sdmc:/lswtcs/<name>
  usblink.py restart              relaunch the title through the system (runs the lswtcs.nro now on the SD), wait
                                  for the console to come back, then stream the new session's log
  usblink.py deploy <nro> [name]  put as lswtcs.nro (or [name]) + restart + stream: a build goes from the PC to running without touching the console
  usblink.py pad <buttons> <ms> [--l x y] [--r x y]
                                  inject input: Switch buttons joined with + (A B X Y L R ZL ZR PLUS MINUS UP DOWN LEFT
                                  RIGHT LSTICK RSTICK, or none), held for ms; sticks -1..1, y up
  usblink.py macro <file>         run a script of press/stick/wait/mark lines (see macro_help below)
  usblink.py bench <file> [--csv out.csv]
                                  reset the frame-time histogram, run the macro, print fps percentiles; the per-second
                                  stats go to the CSV
Add --quiet to any command to hide the log stream while it runs.
"""
import os
import struct
import sys
import threading
import time
import zlib

import usb.core
import usb.util

try:
    import libusb_package
    _BACKEND = libusb_package.get_libusb1_backend()
except Exception:   # pyusb finds a libusb DLL on its own, or fails below with a clear message
    _BACKEND = None

VID, PID = 0x057E, 0x3000
BUTTONS = {"A": 1 << 0, "B": 1 << 1, "X": 1 << 2, "Y": 1 << 3, "LSTICK": 1 << 4, "RSTICK": 1 << 5, "L": 1 << 6, "R": 1 << 7,
           "ZL": 1 << 8, "ZR": 1 << 9, "PLUS": 1 << 10, "MINUS": 1 << 11, "LEFT": 1 << 12, "UP": 1 << 13, "RIGHT": 1 << 14,
           "DOWN": 1 << 15, "START": 1 << 10, "SELECT": 1 << 11, "NONE": 0}
MACRO_HELP = """macro file: one step per line, # comments
  press <buttons> <ms>              hold the buttons (A+B, PLUS, none ...) for ms, then continue
  stick <L|R> <x> <y> <ms> [buttons] hold a stick (-1..1, y up) for ms, optionally with buttons
  wait <ms>
  waitlog <timeout ms> <text>       wait until the text has appeared in the console's log (cmd grep)
  state <buttonsHex> <lx> <ly> <rx> <ry> <ms>   the whole pad for ms (what padmacro writes; timed from the first state)
  mark <text>                       printed (and written to the bench CSV) with the current time"""
MAGIC = 0x5557534C
T_CMD, T_DATA = 1, 2
T_LOG, T_STAT, T_RESP, T_FILE_INFO, T_FILE_DATA, T_FILE_END = 10, 11, 12, 13, 14, 15
CHUNK = 1 << 20   # the device accepts frames up to 1 MB (usb_link.cpp kRxCap); 64 KB chunks ran at 3.2 MB/s


def _is_timeout(e):
    return isinstance(e, getattr(usb.core, "USBTimeoutError", ())) or getattr(e, "errno", None) in (110, 60, 10060)


class Link:
    def __init__(self, show_log=True, show_stats=True):
        self.show_log, self.show_stats = show_log, show_stats
        self.stat_hook = None   # bench: called with each stats line
        # The device drops off the bus for about a second after a previous tool process closed it, sometimes only
        # after our open succeeded: open, probe with a ping, and start over on any USB error, for up to 8 s.
        deadline = time.time() + 8.0
        while True:
            self._open(deadline)
            self.silent_resp = True
            ok = self.cmd("ping", timeout=1.5) is not None
            self.silent_resp = False
            if ok:
                return
            if time.time() > deadline:
                sys.exit("the console does not answer over USB (is the game running with the link enabled?)")
            self.close()
            time.sleep(0.5)

    def _open(self, deadline):
        last_err = None
        while True:
            dev = usb.core.find(idVendor=VID, idProduct=PID, backend=_BACKEND)
            if dev is not None:
                try:
                    try:   # only configure when the OS has not: SET_CONFIGURATION on a configured device resets it
                        cfg = dev.get_active_configuration()
                    except usb.core.USBError:
                        dev.set_configuration()
                        cfg = dev.get_active_configuration()
                    intf = cfg[(0, 0)]
                    usb.util.claim_interface(dev, intf.bInterfaceNumber)
                    break
                except usb.core.USBError as e:
                    last_err = e
            if time.time() > deadline:
                if dev is None:
                    sys.exit("no libnx usbComms device (057E:3000): is the game running with the cable in the PC, and is "
                             "the WinUSB driver bound to it (Zadig)?")
                sys.exit(f"cannot open the USB interface ({last_err}): another usblink.py running, or the driver is not WinUSB")
            time.sleep(0.3)
        self.dev = dev
        self.ep_out = next(e for e in intf if usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_OUT)
        self.ep_in = next(e for e in intf if usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN)
        self.resp_event = threading.Event()
        self.resps = []
        self.file = None          # [fh, expected size, received, crc] while a get is in progress
        self.file_done = threading.Event()
        self.file_result = None
        self.get_target = None
        self.alive = True
        self.rx = threading.Thread(target=self._reader, daemon=True)
        self.rx.start()

    # ---- frames ----
    def send(self, typ, payload=b"", aux=0):
        self.ep_out.write(struct.pack("<IIII", MAGIC, typ, len(payload), aux), timeout=5000)
        if payload:
            self.ep_out.write(payload, timeout=20000)

    def cmd(self, line, wait=True, timeout=30.0):
        self.resp_event.clear()
        self.resps.clear()   # a reply that arrived after an earlier command timed out (the open-time ping while the
                             # console flushes a full log ring) must not be taken for this command's answer: that made
                             # `deploy` read "pong" as the put reply and give up (2026-12-21)
        try:
            self.send(T_CMD, line.encode())
        except usb.core.USBError as e:
            if self.alive:
                print(f"\n[usblink] USB error sending: {e}", file=sys.stderr)
            self.alive = False
            return None
        if not wait:
            return None
        if not self.resp_event.wait(timeout):
            return None
        return self.resps.pop(0) if self.resps else None

    def _read_exact(self, n, timeout):
        buf = bytearray()
        while len(buf) < n:
            buf += self.ep_in.read(n - len(buf), timeout=timeout).tobytes()
        return bytes(buf)

    def _reader(self):
        while self.alive:
            try:
                head = self.ep_in.read(1 << 20, timeout=1000).tobytes()   # oversized: resynchronises on a header
            except usb.core.USBError as e:
                if _is_timeout(e):
                    continue
                if self.alive:   # not our own close()
                    print(f"\n[usblink] USB error: {e}", file=sys.stderr)
                self.alive = False
                return
            if len(head) != 16:
                continue   # payload of a frame whose header we missed: skip to the next header
            magic, typ, ln, aux = struct.unpack("<IIII", head)
            if magic != MAGIC:
                continue
            try:
                payload = self._read_exact(ln, 20000) if ln else b""
            except usb.core.USBError as e:
                if self.alive:
                    print(f"\n[usblink] USB error reading payload: {e}", file=sys.stderr)
                continue
            self._dispatch(typ, payload, aux)

    def _dispatch(self, typ, payload, aux):
        if typ == T_LOG:
            text = payload.decode("utf-8", "replace").replace("\0", "")
            if self.show_log:
                sys.stdout.write(text)
                sys.stdout.flush()
            if getattr(self, "log_hook", None):
                self.log_hook(text)
        elif typ == T_STAT:
            text = payload.decode("utf-8", "replace")
            if self.show_stats:
                print("[STAT] " + text)
            if self.stat_hook:
                self.stat_hook(text)
        elif typ == T_RESP:
            text = payload.decode("utf-8", "replace")
            if not getattr(self, "silent_resp", False):
                print("[RESP] " + text.rstrip("\n"))
            self.resps.append(text)
            self.resp_event.set()
        elif typ == T_FILE_INFO:
            name, size = payload.decode().rsplit(" ", 1)
            fh = open(self.get_target, "wb") if self.get_target else None
            self.file = [fh, int(size), 0, 0]
            print(f"[usblink] receiving {name}: {size} bytes")
        elif typ == T_FILE_DATA:
            if self.file and self.file[0]:
                self.file[0].write(payload)
                self.file[2] += len(payload)
                self.file[3] = zlib.crc32(payload, self.file[3])
        elif typ == T_FILE_END:
            if self.file and self.file[0]:
                self.file[0].close()
                want = payload.decode() if payload else ""
                got = f"{self.file[3] & 0xFFFFFFFF:08X}"
                self.file_result = (self.file[2], got, want, aux)
            else:
                self.file_result = (0, "", payload.decode() if payload else "", aux)
            self.file = None
            self.file_done.set()

    # ---- files ----
    def get(self, name, local, _retry=2):
        self.get_target = local
        self.file_done.clear()
        self.send(T_CMD, f"get {name}".encode())
        while not self.file_done.wait(0.5):
            if not self.alive:   # the USB connection dropped mid-transfer: reconnect and start the pull again
                if _retry <= 0:
                    sys.exit("get: the USB connection kept dropping")
                print("[usblink] connection dropped during get, reconnecting", file=sys.stderr)
                time.sleep(1.0)
                self.__init__(self.show_log, self.show_stats)
                return self.get(name, local, _retry - 1)
        size, got, want, err = self.file_result
        if err:
            self.close()
            sys.exit(f"get {name}: the console could not open it")
        ok = got == want
        print(f"[usblink] {name} -> {local}: {size} bytes, CRC {got} {'ok' if ok else 'MISMATCH (want ' + want + ')'}")
        return ok

    def put(self, local, name):
        data = open(local, "rb").read()
        crc = zlib.crc32(data) & 0xFFFFFFFF
        r = self.cmd(f"put {name} {len(data)} {crc:08X}", timeout=30)
        if r is None or not r.startswith("ready"):
            sys.exit(f"put: console did not accept the transfer: {r}")
        t0 = time.time()
        sent = 0
        self.resp_event.clear()
        while sent < len(data):
            chunk = data[sent:sent + CHUNK]
            self.send(T_DATA, chunk)
            sent += len(chunk)
            if sent % (CHUNK * 4) == 0 or sent == len(data):
                dt = max(time.time() - t0, 1e-3)
                sys.stdout.write(f"\r[usblink] {sent / 1e6:7.1f} / {len(data) / 1e6:.1f} MB  {sent / 1e6 / dt:5.1f} MB/s")
                sys.stdout.flush()
        print()
        if not self.resp_event.wait(120):
            sys.exit("put: no final reply from the console (the SD write may still be running)")
        r = self.resps.pop(0) if self.resps else ""
        if ": ok" not in r:
            sys.exit(f"put failed: {r}")


def button_mask(names):
    mask = 0
    for n in names.split("+"):
        n = n.strip().upper()
        if n not in BUTTONS:
            sys.exit(f"unknown button '{n}' (known: {' '.join(sorted(BUTTONS))})")
        mask |= BUTTONS[n]
    return mask


def pad(link, buttons, ms, l=(0.0, 0.0), r=(0.0, 0.0), wait=True):
    def ax(v):
        return max(-32767, min(32767, int(round(float(v) * 32767))))
    line = f"pad {button_mask(buttons):X} {ax(l[0])} {ax(l[1])} {ax(r[0])} {ax(r[1])} {int(ms) + 150}"
    return link.cmd(line, wait=wait, timeout=10)


def padmacro(log, out):
    """Turn the [PAD] lines (LSWTCS_PADLOG=1) of a recorded log into a macro of `state` lines with the player's timing."""
    import re
    pat = re.compile(r"\[PAD\] t=(\d+) b=([0-9A-Fa-f]+) l=(-?\d+),(-?\d+) r=(-?\d+),(-?\d+)")
    ev = [m.groups() for m in map(pat.search, open(log, encoding="utf-8", errors="replace")) if m]
    with open(out, "w", encoding="utf-8") as f:
        f.write(f"# {len(ev)} pad changes from {os.path.basename(log)}\n")
        for i, e in enumerate(ev):
            dur = int(ev[i + 1][0]) - int(e[0]) if i + 1 < len(ev) else 300
            names = "+".join(n for n, bit in BUTTONS.items() if bit and int(e[1], 16) & bit and n not in ("START", "SELECT")) or "-"
            ax = " ".join(str(max(-32767, min(32767, int(v)))) for v in e[2:6])   # full deflection logs 32768: over the axis range
            f.write(f"state {e[1]} {ax} {dur}   # t={e[0]} {names}\n")
        f.write("state 0 0 0 0 0 100\n")
    print(f"[padmacro] {len(ev)} pad changes -> {out}")


def run_macro(link, path, mark_hook=None):
    clock = {}
    for raw in open(path, encoding="utf-8"):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        w = line.split()
        op = w[0].lower()
        if op == "press" and len(w) == 3:
            pad(link, w[1], w[2], wait=False)
            time.sleep(int(w[2]) / 1000.0)
        elif op == "stick" and len(w) >= 5:
            side = w[1].upper()
            axis = (float(w[2]), float(w[3]))
            ms = int(w[4])
            buttons = w[5] if len(w) > 5 else "none"
            pad(link, buttons, ms, l=axis if side == "L" else (0, 0), r=axis if side == "R" else (0, 0), wait=False)
            time.sleep(ms / 1000.0)
        elif op == "state" and len(w) == 7:
            # timed against the first state since the last wait / waitlog, so the errors do not add up
            ms = int(w[6])
            if not clock:
                clock["t0"], clock["at"] = time.time(), 0
            if int(w[1], 16) == 0 and not any(int(v) for v in w[2:6]):
                link.cmd("pad clear", wait=False)
            else:
                link.cmd(f"pad {w[1]} {w[2]} {w[3]} {w[4]} {w[5]} {ms + 300}", wait=False)
            clock["at"] += ms
            time.sleep(max(0.0, clock["t0"] + clock["at"] / 1000.0 - time.time()))
        elif op == "wait" and len(w) == 2:
            clock.clear()
            time.sleep(int(w[1]) / 1000.0)
        elif op == "waitlog" and len(w) >= 3:
            # waitlog <timeout ms> <text...>: poll the console's log ring until the text has appeared
            clock.clear()
            deadline = time.time() + int(w[1]) / 1000.0
            text = line.split(None, 2)[2]
            while True:
                prev = getattr(link, "silent_resp", False)
                link.silent_resp = True
                r = link.cmd(f"grep {text}")
                link.silent_resp = prev
                if r and r.startswith("grep:") and int(r.split()[1]) > 0:
                    break
                if time.time() > deadline:
                    sys.exit(f"macro: waitlog timed out after {w[1]} ms: {text}")
                time.sleep(0.5)
        elif op == "cmd" and len(w) >= 2:   # any console command, e.g. cmd set LSWTCS_SAMPLEPROF_HOLD=0
            link.cmd(line.split(None, 1)[1], wait=False)
        elif op == "mark":
            text = line[5:].strip()
            print(f"[macro] {time.strftime('%H:%M:%S')} {text}")
            if mark_hook:
                mark_hook(text)
        else:
            sys.exit(f"macro: bad line: {raw.rstrip()}\n{MACRO_HELP}")


def bench(link, macro_path, csv_path):
    import csv
    rows = []
    keys = []

    def on_stat(text):
        d = {"wall": f"{time.time():.3f}"}
        for kv in text.split():
            if "=" in kv:
                k, v = kv.split("=", 1)
                d[k] = v
        for k in d:
            if k not in keys:
                keys.append(k)
        rows.append(d)

    def on_mark(text):
        rows.append({"wall": f"{time.time():.3f}", "mark": text})
        if "mark" not in keys:
            keys.append("mark")

    link.stat_hook = on_stat
    link.cmd("fstat reset", timeout=10)
    t0 = time.time()
    run_macro(link, macro_path, on_mark)
    link.stat_hook = None
    summary = link.cmd("fstat", timeout=10) or ""
    print(f"[bench] {time.time() - t0:.1f} s wall")
    print("[bench] " + summary.split(" buckets")[0])
    if csv_path:
        with open(csv_path, "w", newline="", encoding="utf-8") as f:
            wr = csv.DictWriter(f, fieldnames=keys)
            wr.writeheader()
            for r in rows:
                wr.writerow(r)
        print(f"[bench] {len(rows)} stats rows -> {csv_path}")


def wait_for_console(timeout=180.0):
    """After a restart the device disappears and comes back once the new runtime has initialised USB."""
    t0 = time.time()
    time.sleep(3.0)   # the old process is still being torn down
    while time.time() - t0 < timeout:
        if usb.core.find(idVendor=VID, idProduct=PID, backend=_BACKEND) is not None:
            time.sleep(1.0)
            return True
        time.sleep(0.5)
    return False


def restart_and_follow(link, quiet):
    r = link.cmd("restart", timeout=15)
    link.close()
    if r is None or not r.startswith("restarting"):
        sys.exit(f"restart: console refused: {r}")
    print("[usblink] console restarting, waiting for it to come back...")
    if not wait_for_console():
        sys.exit("the console did not come back within 3 minutes")
    link = Link(show_log=not quiet, show_stats=True)
    print("[usblink] reconnected")
    link.cmd("hello", wait=False)
    return link


def main(argv):
    try:
        sys.stdout.reconfigure(line_buffering=True)   # live output even when piped
    except Exception:
        pass
    quiet = "--quiet" in argv
    argv = [a for a in argv if a != "--quiet"]
    mode = argv[0] if argv else "interactive"
    if mode in ("put", "get"):
        link = Link(show_log=not quiet, show_stats=False)
        if mode == "put":
            local = argv[1]
            name = argv[2] if len(argv) > 2 else os.path.basename(local)
            link.put(local, name)
        else:
            name = argv[1]
            local = argv[2] if len(argv) > 2 else os.path.basename(name)
            ok = link.get(name, local)
            link.close()
            if not ok:
                sys.exit(1)
            return
        link.close()
        return
    if mode in ("restart", "deploy"):
        macro_file = None   # --macro <file>: replay it once the console is back, then keep streaming the log
        if "--macro" in argv:
            i = argv.index("--macro"); macro_file = argv[i + 1]; del argv[i:i + 2]
            open(macro_file).close()
        link = Link(show_log=not quiet, show_stats=False)
        if mode == "deploy":
            local = argv[1]
            # The title always loads lswtcs.nro: a build kept under another name (builds_keep/lswtcs_memfix.nro) must
            # still land there, or the restart runs the old binary (2026-12-22). A third argument overrides.
            link.put(local, argv[2] if len(argv) > 2 else "lswtcs.nro")
        link = restart_and_follow(link, quiet)
        if macro_file:
            run_macro(link, macro_file)
        try:
            while link.alive:
                time.sleep(0.5)
        except KeyboardInterrupt:
            pass
        link.close()
        return
    if mode == "padmacro":   # padmacro <recorded log> <macro file>: no console needed
        padmacro(argv[1], argv[2])
        return
    if mode == "pad":
        link = Link(show_log=not quiet, show_stats=False)
        l = r = (0.0, 0.0)
        rest = argv[1:]
        if "--l" in rest:
            i = rest.index("--l"); l = (float(rest[i + 1]), float(rest[i + 2])); del rest[i:i + 3]
        if "--r" in rest:
            i = rest.index("--r"); r = (float(rest[i + 1]), float(rest[i + 2])); del rest[i:i + 3]
        buttons = rest[0] if rest else "none"
        ms = int(rest[1]) if len(rest) > 1 else 200
        pad(link, buttons, ms, l, r)
        link.close()
        return
    if mode in ("macro", "bench"):
        if len(argv) < 2:
            sys.exit(MACRO_HELP)
        link = Link(show_log=not quiet, show_stats=False)
        if mode == "macro":
            run_macro(link, argv[1])
        else:
            csv_path = argv[argv.index("--csv") + 1] if "--csv" in argv else None
            bench(link, argv[1], csv_path)
        link.close()
        return
    if mode == "cmd":
        link = Link(show_log=not quiet, show_stats=argv[1:2] == ["stat"])
        r = link.cmd(" ".join(argv[1:]), timeout=60)
        link.close()
        if r is None:
            sys.exit("no reply")
        return
    if mode == "stats":
        link = Link(show_log=False, show_stats=True)
    elif mode == "tail":
        link = Link(show_log=True, show_stats="--no-stats" not in argv)
    else:
        link = Link(show_log=not quiet, show_stats=True)
        print("[usblink] type a command (hello, ping, shot, report 1, threads, set K=V, ls, get f, put local [name]); Ctrl-C quits")
        link.cmd("hello", wait=False)

        def stdin_loop():
            for line in sys.stdin:
                line = line.strip()
                if not line:
                    continue
                words = line.split()
                if words[0] in ("restart", "deploy"):
                    print("[usblink] use `usblink.py restart` or `usblink.py deploy <nro>` from the shell")
                elif words[0] == "put" and len(words) >= 2:
                    link.put(words[1], words[2] if len(words) > 2 else os.path.basename(words[1]))
                elif words[0] == "get" and len(words) >= 2:
                    link.get(words[1], words[2] if len(words) > 2 else os.path.basename(words[1]))
                else:
                    link.cmd(line, wait=False)
        threading.Thread(target=stdin_loop, daemon=True).start()
    try:
        while True:
            while link.alive:
                time.sleep(0.5)
            # tail: the link dies when the cable is pulled or the console re-enumerates; keep recording across it
            # (2026-12-23: two sessions lost their tail to a pipe error). --once restores the old exit.
            if mode != "tail" or "--once" in argv:
                break
            link.close()
            print("\n[usblink] link lost; reconnecting (Ctrl-C to stop)...", file=sys.stderr)
            # A fresh process: after a cable drop pyusb in this process kept reporting "no device" while Windows saw
            # it again and a new usblink.py connected at once (2026-12-23). execv keeps the same stdout/stderr.
            time.sleep(3.0)
            sys.stdout.flush(); sys.stderr.flush()
            os.execv(sys.executable, [sys.executable, "-u", os.path.abspath(__file__)] + sys.argv[1:])
    except KeyboardInterrupt:
        pass
    link.close()


def _close(self):
    self.alive = False
    try:
        usb.util.dispose_resources(self.dev)
    except Exception:
        pass


Link.close = _close


if __name__ == "__main__":
    main(sys.argv[1:])
