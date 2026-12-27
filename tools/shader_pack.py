#!/usr/bin/env python3
"""Pack what tools/shader_tour.py collected into the read-only files the Switch build looks for (switch/source: xlate_store.cpp,
nv_cache.cpp, gl_backend.cpp level_preload).

Usage: shader_pack.py <emulated sd lswtcs dir> <out dir> <log> [<log> ...]
xlate_pre.bin, nvcache_pre.bin: copies of the emulator's stores. progs_pre.bin: the programs of every level, from the logs' [SCPROG]
lines (LSWTCS_SCENEPROGS=1) and glprogs2/*.glsl3. A level is a run of the game's level table up to its _status record ([TOUR] level
lines), so the cutscenes before the first area belong to it. The files are derived from the game: personal use, never commit them.
progs_pre.bin: "LSPP", version, scenes, levels, programs, 0 | scenes {name[40], level} | levels {first, count} | program numbers
(u32 each, total in the last level) | programs {key u64, offset, packed, vs, ps, gs, 0} | deflated sources.
"""
import os, re, shutil, struct, sys, zlib
sd, out, logs = sys.argv[1], sys.argv[2], sys.argv[3:]
table, used = [], {}
for f in logs:
    for l in open(f, encoding='latin-1'):
        m = re.match(r'\[TOUR\] level (\d+) (\w+)', l)
        if m and int(m[1]) == len(table): table.append(m[2])
        m = re.match(r'\[SCPROG\] (\w+)((?: [0-9A-F]{16})+)', l)
        if m: used.setdefault(m[1], set()).update(m[2].split())
level, n = {}, 0
for s in table:
    if s in ('titles', 'nb', 'map'): continue
    level[s] = n
    if s.endswith('_status'): n += 1
progs, index, missing = [], {}, set()
if level and max(level.values()) == n: n += 1   # the table's last scenes have no _status behind them
sets = [[] for _ in range(n)]
for s, keys in sorted(used.items()):
    if s not in level: continue
    for k in sorted(keys):
        p = os.path.join(sd, 'glprogs2', k + '.glsl3')
        if k not in index:
            if not os.path.exists(p): missing.add(k); continue
            b = open(p, 'rb').read(); magic, v, q, g = struct.unpack_from('<4I', b)
            if len(b) != 16 + v + q + g: missing.add(k); continue
            index[k] = len(progs); progs.append((int(k, 16), zlib.compress(b[16:], 9), v, q, g))
        if index[k] not in sets[level[s]]: sets[level[s]].append(index[k])
os.makedirs(out, exist_ok=True)
head = struct.pack('<4sIIIII', b'LSPP', 1, len(level), n, len(progs), 0)
scenes = b''.join(struct.pack('<40sI', s.encode(), i) for s, i in level.items())
lv, flat = b'', []
for x in sets: lv += struct.pack('<II', len(flat), len(x)); flat += x
off = len(head) + len(scenes) + len(lv) + 4 * len(flat) + 32 * len(progs)
pt, data = b'', b''
for k, z, v, q, g in progs: pt += struct.pack('<QIIIIII', k, off + len(data), len(z), v, q, g, 0); data += z
open(os.path.join(out, 'progs_pre.bin'), 'wb').write(head + scenes + lv + struct.pack('<%dI' % len(flat), *flat) + pt + data)
for f in ('xlate.bin', 'nvcache.bin'): shutil.copyfile(os.path.join(sd, f), os.path.join(out, f.replace('.bin', '_pre.bin')))
print('%d scenes in %d levels, %d programs (%d without a source file), per level: most %d, levels with none %d' % (len(level), n, len(progs), len(missing), max(map(len, sets)), sum(not x for x in sets)))
for f in sorted(os.listdir(out)): print('  %s %d KB' % (f, os.path.getsize(os.path.join(out, f)) // 1024))
