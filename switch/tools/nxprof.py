#!/usr/bin/env python3
"""Symbolise a Switch sampling profile (sdmc:/lswtcs/sampleprof.txt, LSWTCS_SAMPLEPROF=1).

    python switch/tools/nxprof.py sampleprof.txt [-n 40] [--elf switch/build/lswtcs.elf] [--id 0]

The file holds "<scheduler id> <hex address> <samples>" lines (kernel_stubs.cpp sampleprof_loop); on the Switch the
address is <offset from _start> + 0x140000000 (win32_switch.cpp GetModuleHandleA). Symbols come from
aarch64-none-elf-nm over the ELF, cached next to it as <elf>.syms (rebuilt when the ELF is newer).
Guest functions are sub_XXXXXXXX (360 addresses); everything else is host code (runtime, Mesa, libnx, libc).
"""
import argparse, bisect, os, subprocess, sys
from collections import defaultdict

NM = os.environ.get("NM", "C:/devkitPro/devkitA64/bin/aarch64-none-elf-nm.exe")
REBASE = 0x140000000


def load_symbols(elf):
    cache = elf + ".syms"
    if not os.path.exists(cache) or os.path.getmtime(cache) < os.path.getmtime(elf):
        print(f"[nxprof] nm {elf} -> {cache} (once per build)", file=sys.stderr)
        out = subprocess.run([NM, "-n", "--defined-only", "-C", elf], capture_output=True, text=True, check=True).stdout
        with open(cache, "w", encoding="utf-8") as f:
            for line in out.splitlines():
                parts = line.split(None, 2)
                if len(parts) == 3 and parts[1] in "tTwW":
                    f.write(f"{parts[0]} {parts[2]}\n")
    addrs, names = [], []
    for line in open(cache, encoding="utf-8"):
        a, n = line.rstrip("\n").split(" ", 1)
        addrs.append(int(a, 16)); names.append(n)
    return addrs, names


def symbolise(addrs, names, a):
    i = bisect.bisect_right(addrs, a) - 1
    if i < 0:
        return "?"
    return names[i]


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("profile")
    ap.add_argument("-n", type=int, default=40)
    ap.add_argument("--elf", default=os.path.join(os.path.dirname(__file__), "..", "build", "lswtcs.elf"))
    ap.add_argument("--id", type=int, default=None, help="only this scheduler id (0 = main game thread)")
    a = ap.parse_args(argv)
    addrs, names = load_symbols(os.path.normpath(a.elf))
    per_id = defaultdict(int)
    per_fn = defaultdict(lambda: defaultdict(int))
    total = 0
    header = ""
    for line in open(a.profile, encoding="utf-8", errors="replace"):
        if line.startswith("#"):
            header = line.strip(); continue
        parts = line.split()
        if len(parts) != 3:
            continue
        sid, addr, cnt = int(parts[0]), parts[1], int(parts[2])
        if a.id is not None and sid != a.id:
            continue
        if "+" in addr:
            fn = addr
        else:
            fn = symbolise(addrs, names, int(addr, 16) - REBASE)
        per_id[sid] += cnt
        per_fn[sid][fn] += cnt
        total += cnt
    print(header)
    print(f"samples counted: {total}")
    for sid in sorted(per_id, key=lambda k: -per_id[k]):
        n = per_id[sid]
        guest = sum(c for f, c in per_fn[sid].items() if f.startswith("sub_"))
        print(f"\n== scheduler id {sid}: {n} samples ({100.0 * n / total:.1f} % of all), guest code {100.0 * guest / n:.1f} %, host {100.0 * (n - guest) / n:.1f} %")
        for fn, c in sorted(per_fn[sid].items(), key=lambda kv: -kv[1])[: a.n]:
            print(f"  {100.0 * c / n:5.1f} %  {c:7d}  {fn}")


if __name__ == "__main__":
    main(sys.argv[1:])
