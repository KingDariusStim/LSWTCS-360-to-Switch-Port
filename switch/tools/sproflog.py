#!/usr/bin/env python3
"""Function shares per thread from the [SPROF] lines of a log (LSWTCS_SAMPLEPROF=1, LSWTCS_SAMPLEPROF_LOG=1).

    python switch/tools/sproflog.py <log> <elf> [windows back from the end, default 1] [-n 25]
"""
import bisect, collections, os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nxprof

args = sys.argv[1:]
top = 25
if "-n" in args:
    i = args.index("-n"); top = int(args[i + 1]); del args[i:i + 2]
log, elf = args[:2]
want = int(args[2]) if len(args) > 2 else 1
wins, cur = [], None
for l in open(log, encoding="utf-8", errors="replace"):
    if not l.startswith("[SPROF]"):
        continue
    w = l.split()
    if w[1] == "P" and w[2] == "window":
        cur = {"P": collections.Counter(), "L": collections.Counter()}
    elif w[1] == "end":
        if cur: wins.append(cur)
        cur = None
    elif cur and w[2] != "window":
        for t in w[2:]:
            i, a, n = t.split(":")
            cur[w[1]][int(i), int(a, 16)] += int(n)
if len(wins) < want:
    sys.exit(f"{len(wins)} complete window(s) in the log")
addrs, names = nxprof.load_symbols(elf)
def name(a, bucket):
    j = bisect.bisect_right(addrs, a + bucket // 2) - 1
    return names[j] if j >= 0 else "?"
for kind, bucket, title in (("P", 64, "running in"), ("L", 0, "called from (lr)")):
    by = collections.defaultdict(collections.Counter)
    for (i, a), n in wins[-want][kind].items():
        by[i][name(a, bucket)] += n
    for i, c in sorted(by.items(), key=lambda k: -sum(k[1].values()))[:4]:
        tot = sum(c.values())
        print(f"--- thread id {i}, {title}: {tot} samples")
        for f, n in c.most_common(top if kind == "P" else top // 2):
            print(f"  {100 * n / tot:5.1f} %  {f[:110]}")
