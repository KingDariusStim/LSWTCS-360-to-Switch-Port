#!/usr/bin/env python3
"""hubnav.py [--restart]: drive the game from boot (or the title screen) to the hub's spawn point, verified.

The title_to_hub macro pressed Start on a fixed timer after the string table loaded; a build that compiles more
programs at boot reaches the title later and the press is swallowed (2026-12-22, twice), after which fstat measures
the title screen. This waits for the title screen itself: the console's per-second [STAT] line (fps, live texture
count) shows ~56 textures for the title and the main menu, ~220 for the hub at its spawn (460 after a long session). Steps:
  1. (--restart) relaunch the title and wait for the link to come back
  2. (--from-prompt skips to step 4) wait until the string table has loaded (log grep) and the stats have been "light scene at ~60 fps" for 12 s
  3. press Start, then the menu path (Load Game, slot, confirm)
  4. confirm the first-boot autosave prompt (it comes before the load), wait for a heavy scene = the hub, settle
Exit 0 at the spawn point, 2 when a wait timed out (the last stats line is printed; take a `cmd shot`).
"""
import sys, time, threading, re
sys.path.insert(0, __file__.rsplit("/", 1)[0] if "/" in __file__ else ".")
import usblink

class Stats:
    def __init__(self):
        self.lock = threading.Lock(); self.rows = []
    def hook(self, text):
        m = re.search(r"fps=([\d.]+) swaps=(\d+) .*replay=([\d.]+)ms.*tex=(\d+)/", text)
        if m:
            with self.lock:
                self.rows.append((time.time(), float(m.group(1)), int(m.group(2)), float(m.group(3)), int(m.group(4))))
    def last(self, n):
        with self.lock:
            return list(self.rows[-n:])

def wait_state(st, name, pred, hold_s, timeout_s):
    t0 = time.time(); held_since = None
    while time.time() - t0 < timeout_s:
        rows = st.last(1)
        if rows and pred(rows[-1]):
            held_since = held_since or rows[-1][0]
            if rows[-1][0] - held_since >= hold_s:
                print(f"[hubnav] {name} after {time.time() - t0:.0f} s (fps {rows[-1][1]:.1f}, replay {rows[-1][3]:.1f} ms)", flush=True)
                return True
        else:
            held_since = None
        time.sleep(0.5)
    last = st.last(1)
    print(f"[hubnav] TIMEOUT waiting for {name}; last stats: {last}", flush=True)
    return False

def grep_count(link, text):
    prev = getattr(link, "silent_resp", False); link.silent_resp = True
    r = link.cmd(f"grep {text}", timeout=10); link.silent_resp = prev
    return int(r.split()[1]) if r and r.startswith("grep:") else 0

def press(link, b, ms=150, after=0.0):
    usblink.pad(link, b, ms, wait=False); time.sleep(ms / 1000.0 + after)

def main(argv):
    restart = "--restart" in argv
    cont = "--from-prompt" in argv   # the autosave prompt is on screen: confirm it and wait for the hub
    link = usblink.Link(show_log=False, show_stats=False)
    if restart:
        r = link.cmd("restart", timeout=15)
        if not r or not r.startswith("restarting"): sys.exit(f"restart refused: {r}")
        print("[hubnav] restarting, waiting for the console", flush=True)
        link.close(); time.sleep(20)
        usblink.wait_for_console(timeout=240)
        link = usblink.Link(show_log=False, show_stats=False)
    st = Stats(); link.stat_hook = st.hook
    # Scenes are told apart by live texture count (tex= in [STAT]): title/menus ~56, the hub ~220 at spawn. The replay time
    # was used before, but it includes the swap's vsync wait and read 11.5 ms at the title on 2026-12-22 (31 draws).
    light = lambda r: r[1] >= 50 and r[4] <= 150
    heavy = lambda r: r[1] >= 30 and r[4] >= 150
    if cont:
        return finish(link, st, heavy, True)
    # 1. string table, then a steady light scene = the title screen (the boot logos never hold 12 s at 60 fps)
    t0 = time.time()
    while grep_count(link, "CSV entry renamed") == 0:
        if time.time() - t0 > 240: sys.exit("[hubnav] TIMEOUT: string table never loaded")
        time.sleep(2)
    print("[hubnav] string table loaded", flush=True)
    if not wait_state(st, "title screen", light, 12, 240): sys.exit(2)
    # 2. Start -> main menu; Load Game (DOWN) ; slot ; confirm ; UP ; confirm ; confirm (title_to_hub.macro's path)
    press(link, "PLUS", after=3.0); print("[hubnav] pressed Start", flush=True)
    for b, w in (("DOWN", 1.5), ("B", 2.0), ("B", 2.0), ("UP", 1.5), ("B", 2.0), ("B", 0.5)):
        press(link, b, after=w)
    print("[hubnav] menu path sent", flush=True)
    return finish(link, st, heavy, False)

def finish(link, st, heavy, cont):
    # 3. "Autosave will now use Game 1" prompt comes BEFORE the hub load (screenshot 2026-12-22): confirm it, then wait
    if not cont: time.sleep(2.0)
    press(link, "B", after=1.0)
    print("[hubnav] autosave prompt confirmed, waiting for the hub to load", flush=True)
    if not wait_state(st, "hub (heavy scene)", heavy, 5, 120): sys.exit(2)
    time.sleep(10.0)   # settle: the load's last compiles and the camera
    print("[hubnav] HUB: at the spawn point", flush=True)
    link.close()

if __name__ == "__main__":
    main(sys.argv[1:])
