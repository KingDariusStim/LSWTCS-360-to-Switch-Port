#!/usr/bin/env python3
"""Read a Switch stdout.log with [NXMEM]/[RPM] lines (rpmalloc_switch.c, gl_backend.cpp lsw_nxmem_report) and show
where the heap went: per-sample trend, the allocator breakdown (live / caches / slack), each large-allocation call
site's bytes over time, and the bad_alloc dump, with every offset resolved by ONE addr2line call.

  python switch/tools/nxmem_report.py switch/hwlogs/run_X/stdout.log [--elf switch/build/lswtcs.elf] [--top 12]
                                      [--no-resolve] [--csv trend.csv]

Reading: "in use" (newlib) ~= "rp mapped". If "thread cache + global cache + slack" grows with "in use" while
"spans in use + huge + small/med live" stays flat, the allocator is holding freed memory (bound rpmalloc's caches /
span_map_count). If "spans in use" or "huge" grows, the call-site table names the leak: the site whose MB climbs
sample after sample and never drops at a level change.
"""
import argparse, os, re, subprocess, sys, csv

RE_PRESENT = re.compile(r'\[NX\] present #(\d+)')
RE_NXMEM = re.compile(r'\[NXMEM\] (\w+): heap arena (\d+) MB, in use (\d+) MB \(([-+]\d+)\), free (\d+) MB \| process (\d+) of (\d+) MB '
                      r'\(([-+]\d+)\) \| threads (\d+) \| textures (\d+) \((\d+) MB, (\d+) created, (\d+) evicted\) RTs (\d+) \((\d+) MB\) '
                      r'resolved (\d+) views (\d+) composed (\d+) \| fbos (\d+)\+(\d+) programs (\d+) stages (\d+) samplers (\d+)')
RE_NXMEM_OLD = re.compile(r'\[NXMEM\] heap arena (\d+) MB, in use (\d+) MB, free (\d+) MB \| threads (\d+) \| textures (\d+) \((\d+) MB\)')
RE_BADALLOC = re.compile(r'\[NXMEM\] at bad_alloc: heap arena (\d+) MB, in use (\d+) MB')
RE_RPM = re.compile(r'\[RPM\] newlib-mapped (\d+) MB \((\d+) maps, (\d+) releases, (\d+) failed\) \| rp mapped (\d+) MB \(peak (\d+)\) = '
                    r'spans in use (\d+) MB \(small/med live (\d+) MB\) \+ huge (\d+) MB \(peak (\d+)\) \+ thread cache (\d+) MB \+ '
                    r'global cache (\d+) MB \+ reserved (\d+) MB \+ slack (-?\d+) MB \| masters (\d+), deferred spans (\d+), heaps (\d+) '
                    r'\| big live (\d+) \((\d+) MB, (\d+) drops, (\d+) misses\)')
RE_SITE = re.compile(r'\[RPM\]\s+(\d+) MB x (\d+)\s+((?:\+0x[0-9A-Fa-f]+\s*){4,8})')
RE_SITE_HDR = re.compile(r'\[RPM\] large live by call site \((\d+) sites')
RE_SMALL = re.compile(r'\[RPM\]\s+(\d+) blk\s+(\d+) KB\s+((?:\+0x[0-9A-Fa-f]+\s*){4,8})')
RE_SMALL_HDR = re.compile(r'\[RPM\] small live sampled 1/(\d+) \((\d+)\.\.(\d+) B, (\d+) sites, ~(\d+) blocks ~(\d+) MB')
RE_SPANS = re.compile(r'\[RPM\] span classes \(k x 64 KB: use/tcache/gcache spans, MB\):(.*)')
RE_SIZES = re.compile(r'\[RPM\] size classes live \(block size: count = MB\):(.*)')
RE_HEAPS = re.compile(r'\[RPM\] heaps \(id@owner: spans-in-use MB, small/med live MB, thread cache MB\):(.*)')
RE_THREAD = re.compile(r'\[NX\] thread #(\d+) fn=\+0x([0-9A-Fa-f]+)(?: by((?:\s+\+0x[0-9A-Fa-f]+)+))? rp heap (-?\d+)')
RE_FRAME = re.compile(r'\[NX\] (throw|abort) frame\s+(\d+) ret=\+0x([0-9A-Fa-f]+)')
RE_GLSTALL = re.compile(r'\[GLSTALL\] replay (\d+) took (\d+) ms.*?built (\d+) programs, (\d+) textures')
RE_OFF = re.compile(r'\+0x([0-9A-Fa-f]+)')


def read_lines(path):
    data = open(path, 'rb').read().decode('latin-1')
    # printf output from several threads can interleave mid-line; a tag always starts a logical record
    data = re.sub(r'(?<!\n)(\[(?:NXMEM|RPM|NX|GLSTALL|GL)\] )', r'\n\1', data)
    return data.split('\n')


def parse(lines):
    samples, sites_by_sample, small_by_sample, threads, frames, stalls = [], [], [], [], [], []
    swap, cur, site_block, bad = 0, None, None, None
    for ln in lines:
        m = RE_PRESENT.search(ln)
        if m: swap = int(m.group(1)); continue
        m = RE_GLSTALL.search(ln)
        if m: stalls.append((int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4)))); continue
        m = RE_NXMEM.search(ln)
        if m:
            g = m.groups()
            cur = dict(why=g[0], swap=swap, arena=int(g[1]), used=int(g[2]), d_used=int(g[3]), free=int(g[4]), proc=int(g[5]),
                       proc_total=int(g[6]), d_proc=int(g[7]), threads=int(g[8]), tex=int(g[9]), tex_mb=int(g[10]),
                       tex_created=int(g[11]), tex_evicted=int(g[12]), rts=int(g[13]), rt_mb=int(g[14]), resolved=int(g[15]),
                       views=int(g[16]), composed=int(g[17]), fbos=int(g[18]) + int(g[19]), programs=int(g[20]),
                       stages=int(g[21]), samplers=int(g[22]), rpm=None, spans='', sizes='', heaps='')
            samples.append(cur); sites_by_sample.append({}); small_by_sample.append({}); site_block = None
            continue
        m = RE_NXMEM_OLD.search(ln)
        if m:
            g = m.groups()
            cur = dict(why='old', swap=swap, arena=int(g[0]), used=int(g[1]), d_used=0, free=int(g[2]), proc=0, proc_total=0,
                       d_proc=0, threads=int(g[3]), tex=int(g[4]), tex_mb=int(g[5]), tex_created=0, tex_evicted=0, rts=0,
                       rt_mb=0, resolved=0, views=0, composed=0, fbos=0, programs=0, stages=0, samplers=0, rpm=None,
                       spans='', sizes='', heaps='')
            samples.append(cur); sites_by_sample.append({}); small_by_sample.append({}); site_block = None
            continue
        m = RE_BADALLOC.search(ln)
        if m:
            bad = dict(why='bad_alloc', swap=swap, arena=int(m.group(1)), used=int(m.group(2)), d_used=0, free=0, proc=0,
                       proc_total=0, d_proc=0, threads=0, tex=0, tex_mb=0, tex_created=0, tex_evicted=0, rts=0, rt_mb=0,
                       resolved=0, views=0, composed=0, fbos=0, programs=0, stages=0, samplers=0, rpm=None, spans='',
                       sizes='', heaps='')
            cur = bad; samples.append(cur); sites_by_sample.append({}); small_by_sample.append({}); site_block = None
            continue
        m = RE_RPM.search(ln)
        if m and cur is not None:
            g = [int(x) for x in m.groups()]
            cur['rpm'] = dict(nl=g[0], maps=g[1], releases=g[2], failed=g[3], mapped=g[4], peak=g[5], use=g[6], live=g[7],
                              huge=g[8], huge_peak=g[9], tcache=g[10], gcache=g[11], reserved=g[12], slack=g[13],
                              masters=g[14], deferred=g[15], heaps=g[16], big_n=g[17], big_mb=g[18], drops=g[19], misses=g[20])
            continue
        for key, rx in (('spans', RE_SPANS), ('sizes', RE_SIZES), ('heaps', RE_HEAPS)):
            m = rx.search(ln)
            if m and cur is not None: cur[key] = m.group(1).strip(); break
        else:
            m = RE_SITE_HDR.search(ln)
            if m: site_block = True; continue
            m = RE_SITE.search(ln)
            if m and cur is not None:
                offs = tuple(int(x, 16) for x in RE_OFF.findall(m.group(3)))
                sites_by_sample[-1][offs] = (int(m.group(1)), int(m.group(2)))
                continue
            m = RE_SMALL_HDR.search(ln)
            if m and cur is not None:
                cur['small_blocks'] = int(m.group(5)); cur['small_mb'] = int(m.group(6)); continue
            m = RE_SMALL.search(ln)
            if m and cur is not None:
                offs = tuple(int(x, 16) for x in RE_OFF.findall(m.group(3)))
                small_by_sample[-1][offs] = (int(m.group(1)), int(m.group(2)))
                continue
            m = RE_THREAD.search(ln)
            if m:
                by = tuple(int(x, 16) for x in RE_OFF.findall(m.group(3) or ''))
                threads.append((int(m.group(1)), int(m.group(2), 16), int(m.group(4)), by)); continue
            m = RE_FRAME.search(ln)
            if m: frames.append((m.group(1), int(m.group(2)), int(m.group(3), 16))); continue
    return samples, sites_by_sample, small_by_sample, threads, frames, stalls


def resolve(elf, addrs, addr2line='C:/devkitPro/devkitA64/bin/aarch64-none-elf-addr2line.exe'):
    """One addr2line call for every offset (per-address calls on the 400 MB ELF take minutes)."""
    addrs = sorted(set(a for a in addrs if a and a < (1 << 40)))
    if not addrs or not os.path.exists(elf): return {}
    exe = addr2line if os.path.exists(addr2line) else 'aarch64-none-elf-addr2line'
    out = subprocess.run([exe, '-e', elf, '-f', '-C', '-s'] + ['0x%X' % a for a in addrs], capture_output=True, text=True).stdout
    lines = out.split('\n')
    res = {}
    for i, a in enumerate(addrs):
        fn = lines[2 * i].strip() if 2 * i < len(lines) else '?'
        loc = lines[2 * i + 1].strip() if 2 * i + 1 < len(lines) else '?'
        fn = re.sub(r'\(.*$', '', fn)   # drop the parameter list
        res[a] = (fn[:48], loc)
    return res


def short(sym, a):
    if a in sym: return '%s %s' % (sym[a][0], sym[a][1] if sym[a][1] != '??:?' else '')
    return '+0x%X' % a


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('log')
    ap.add_argument('--elf', default=os.path.join(os.path.dirname(__file__), '..', 'build', 'lswtcs.elf'))
    ap.add_argument('--top', type=int, default=12)
    ap.add_argument('--no-resolve', action='store_true')
    ap.add_argument('--csv')
    a = ap.parse_args()
    samples, sites, smalls, threads, frames, stalls = parse(read_lines(a.log))
    if not samples: print('no [NXMEM] lines'); return 1

    print('== heap trend (MB). used = newlib in-use = rpmalloc mapped. use/live/huge = allocated; tc/gc/slack = held by the allocator')
    print('%4s %-9s %7s %6s %5s %6s | %5s %5s %5s %5s %5s %5s %5s | %5s %4s %5s %5s | %s' %
          ('#', 'why', 'swap', 'used', 'd', 'proc', 'mapped', 'use', 'live', 'huge', 'tc', 'gc', 'slack', 'bigMB', 'tex', 'texMB', 'prog', 'level loads since previous'))
    prev_swap = -1
    for i, s in enumerate(samples):
        r = s['rpm'] or {}
        loads = ' '.join('L@%d(%dms,%dtex)' % (st[0], st[1], st[3]) for st in stalls if prev_swap < st[0] <= s['swap']) if s['why'] != 'stall' else ''
        print('%4d %-9s %7d %6d %+5d %6d | %5s %5s %5s %5s %5s %5s %5s | %5s %4d %5d %5d | %s' %
              (i, s['why'], s['swap'], s['used'], s['d_used'], s['proc'], r.get('mapped', ''), r.get('use', ''), r.get('live', ''),
               r.get('huge', ''), r.get('tcache', ''), r.get('gcache', ''), r.get('slack', ''), r.get('big_mb', ''), s['tex'],
               s['tex_mb'], s['programs'], loads))
        prev_swap = s['swap']
    last = samples[-1]
    if last['rpm']:
        r = last['rpm']
        print('\n== final breakdown: mapped %d = spans in use %d (small/med live %d) + huge %d + thread cache %d + global cache %d + reserved %d + slack %d'
              ' | masters %d x 4 MB, %d heaps, big-table %d live (%d MB), %d drops, %d misses' %
              (r['mapped'], r['use'], r['live'], r['huge'], r['tcache'], r['gcache'], r['reserved'], r['slack'], r['masters'], r['heaps'],
               r['big_n'], r['big_mb'], r['drops'], r['misses']))
        print('   span classes:', last['spans'])
        print('   size classes:', last['sizes'])
        print('   heaps:', last['heaps'])

    # call sites: union over samples, ranked by final MB, with their MB per sample
    final = sites[-1] if sites[-1] else next((sb for sb in reversed(sites) if sb), {})
    allsites = {}
    for sb in sites:
        for k, v in sb.items(): allsites[k] = max(allsites.get(k, 0), v[0])
    ranked = sorted(allsites, key=lambda k: (final.get(k, (0, 0))[0], allsites[k]), reverse=True)[:a.top]
    # sampled small blocks: same ranking, by estimated live block count
    sfinal = smalls[-1] if smalls[-1] else next((sb for sb in reversed(smalls) if sb), {})
    sall = {}
    for sb in smalls:
        for k, v in sb.items(): sall[k] = max(sall.get(k, 0), v[0])
    sranked = sorted(sall, key=lambda k: (sfinal.get(k, (0, 0))[0], sall[k]), reverse=True)[:a.top]
    sym = {}
    if not a.no_resolve:
        addrs = [o for k in ranked for o in k] + [o for k in sranked for o in k] + [t[1] for t in threads] + \
                [o for t in threads for o in t[3]] + [f[2] for f in frames]
        sym = resolve(a.elf, addrs)
    print('\n== large live allocations by call site: final MB x count, then MB per sample (growth curve)')
    for k in ranked:
        mb, n = final.get(k, (0, 0))
        curve = ' '.join('%d' % sb.get(k, (0, 0))[0] if k in sb else '.' for sb in sites)
        print('  %6d MB x %-6d  [%s]' % (mb, n, curve))
        for depth, o in enumerate(k):
            if o: print('           %d: %s' % (depth, short(sym, o)))
    if sranked:
        print('\n== small blocks (48..256 B, sampled): est. live blocks x est. KB, then est. blocks per sample (growth curve)')
        tot = ' '.join('%d' % s.get('small_blocks', 0) for s in samples)
        print('  total est. blocks per sample: [%s]' % tot)
        for k in sranked:
            n, kb = sfinal.get(k, (0, 0))
            curve = ' '.join('%d' % sb.get(k, (0, 0))[0] if k in sb else '.' for sb in smalls)
            print('  %8d blk x %6d KB  [%s]' % (n, kb, curve))
            for depth, o in enumerate(k):
                if o: print('           %d: %s' % (depth, short(sym, o)))
    if threads:
        print('\n== threads (rp heap id -> thread function; created by)')
        for n, fn, hid, by in threads:
            print('  #%-3d heap %-3d %s' % (n, hid, short(sym, fn)))
            for o in by: print('               by %s' % short(sym, o))
    if frames:
        print('\n== %s frames' % frames[0][0])
        for tag, d, ret in frames: print('  %2d %s' % (d, short(sym, ret)))
    if a.csv:
        with open(a.csv, 'w', newline='') as f:
            w = csv.writer(f)
            keys = ['why', 'swap', 'used', 'd_used', 'proc', 'tex', 'tex_mb', 'programs']
            rkeys = ['mapped', 'use', 'live', 'huge', 'tcache', 'gcache', 'reserved', 'slack', 'big_mb', 'masters']
            w.writerow(keys + rkeys)
            for s in samples: w.writerow([s[k] for k in keys] + [(s['rpm'] or {}).get(k, '') for k in rkeys])
        print('\nwrote', a.csv)
    return 0


if __name__ == '__main__':
    sys.exit(main())
