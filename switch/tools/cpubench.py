#!/usr/bin/env python3
"""cpubench.py <macro> [label]: CPU time per frame of each host thread over a macro, plus the frame-time summary.

Hub idle runs sit at the 60 fps cap, so fps cannot show a CPU gain; this reads the `threads` table (CPU % of one core
per pinned thread over the window) before and after the macro and divides by the frames presented (`fstat`).
Main thread = the core-0 thread with the most CPU; CP thread = core 2; render thread = core 1 (play env).
"""
import os, re, sys, threading
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import usblink

def main():
    macro = sys.argv[1]
    label = sys.argv[2] if len(sys.argv) > 2 else os.path.basename(macro)
    link = usblink.Link(show_log=False, show_stats=False)
    link.silent_resp = True
    lines, lock = [], threading.Lock()
    def on_log(text):
        with lock:
            lines.extend(l for l in text.splitlines() if l.startswith("[THREADS]"))
    link.log_hook = on_log
    link.cmd("threads", timeout=10)           # opens the window
    link.cmd("fstat reset", timeout=10)
    import time; time.sleep(1.5)              # that table's log lines arrive asynchronously; drop them
    with lock:
        lines.clear()
    usblink.run_macro(link, macro)
    link.cmd("threads", timeout=10)
    fstat = (link.cmd("fstat", timeout=10) or "").split(" buckets")[0]
    link.cmd("flush", timeout=10)
    import time; time.sleep(1.0)
    link.log_hook = None
    frames = int(re.search(r"frames=(\d+)", fstat).group(1))
    with lock:
        rows = [re.search(r"#(\d+) core (-?\d+) fn=\+0x([0-9A-F]+) .*window ([\d.]+) %", l) for l in lines]
        head = [l for l in lines if "host threads" in l]
    win = float(re.search(r"window ([\d.]+) s", head[-1]).group(1)) if head else 0.0
    rows = {int(m.group(1)): (int(m.group(1)), int(m.group(2)), m.group(3), float(m.group(4))) for m in rows if m}
    rows = list(rows.values())                # last table wins if an earlier one leaked in
    print(f"[cpubench] {label}: {fstat}")
    print(f"[cpubench] window {win:.1f} s, {frames} frames; per thread: core, cpu % of one core, ms of CPU per frame")
    for idx, core, fn, pct in sorted(rows, key=lambda r: -r[3]):
        if pct < 1.0: continue
        ms = pct / 100.0 * win * 1000.0 / frames if frames else 0.0
        print(f"[cpubench]   #{idx:<3} core {core}  {pct:5.1f} %  {ms:5.2f} ms/frame  fn=+0x{fn}")

if __name__ == "__main__":
    main()
