#!/usr/bin/env python3
"""Pull the game code's PGO profiles from the console into the build tree.

Instrumented builds (switch/CMakeLists.txt LSW_GAME_PGO=generate) write one game_N.gcda per unity unit flat
into sdmc:/lswtcs/ on `usblink.py cmd pgodump` (libgcov on aarch64-none-elf has no mkdir, so the data dir is the
only place it can write without a directory being made first; GCOV_PREFIX/GCOV_PREFIX_STRIP=3 are set in
platform_switch.cpp before env.txt loads). The use build
(LSW_GAME_PGO=use) reads them from <build>/CMakeFiles/GameCode.dir/unity/game_N.gcda, next to the objects.

    python switch/tools/pgo_pull.py [--build switch/build] [--keep switch/pgo]

One USB-link process at a time: run this with the game idle (title screen or hub) and nothing else on the link.
--keep also copies the files to a directory that can be committed or archived.
"""
import argparse, os, re, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
USBLINK = os.path.join(HERE, "usblink.py")
REMOTE_DIR = ""  # flat in the data dir

def link(*args):
    r = subprocess.run([sys.executable, USBLINK, "--quiet", *args], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"usblink {' '.join(args)} failed:\n{r.stdout}\n{r.stderr}")
    return r.stdout

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default=os.path.join(HERE, "..", "build"))
    ap.add_argument("--keep", default=None)
    a = ap.parse_args()
    dest = os.path.join(a.build, "CMakeFiles", "GameCode.dir", "unity")
    os.makedirs(dest, exist_ok=True)
    listing = link("cmd", f"ls {REMOTE_DIR}" if REMOTE_DIR else "ls")
    names = sorted(w for w in listing.replace("\n", " ").split() if re.fullmatch(r"game_\d+\.gcda", w))
    if not names:
        sys.exit(f"no game_N.gcda in the data dir:\n{listing}")
    total = 0
    for n in names:
        local = os.path.join(dest, n)
        link("get", f"{REMOTE_DIR}/{n}" if REMOTE_DIR else n, local)
        total += os.path.getsize(local)
        if a.keep:
            os.makedirs(a.keep, exist_ok=True)
            shutil.copy2(local, os.path.join(a.keep, n))
    print(f"{len(names)} profiles, {total / 1e6:.1f} MB -> {dest}")

if __name__ == "__main__":
    main()
