#!/usr/bin/env python3
"""Replay a recorded route (switch/tools/macros/*.macro) in the Eden emulator, take pictures, keep the log.

Usage: eden_route.py <nro> <env file> <out dir> [K=V ...] [--macro FILE] [--after SECONDS] [--shots N]
The runtime reads the inputs from the file pad_now (LSWTCS_PADFILE=1, win32_switch.cpp). The emulated SD's env.txt is
put back at the end. LSWTCS_GLINSTFLUSH=1 works around Eden losing instances 2..n of instanced draws. Only the emulator process this script started is closed.
"""
import os, re, shutil, subprocess, sys, time, glob
ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
SD = os.path.join(os.environ['APPDATA'], 'eden', 'sdmc', 'lswtcs')

def main():
    a = sys.argv[1:]
    def opt(n, d):
        if n in a:
            i = a.index(n); v = a[i + 1]; del a[i:i + 2]; return v
        return d
    macro = opt('--macro', os.path.join(ROOT, 'switch/tools/macros/title_to_ep6l3.macro'))
    after = float(opt('--after', 60)); shots = int(opt('--shots', 2))
    nro, envf, out = a[:3]; extra = a[3:]
    os.makedirs(out, exist_ok=True)
    run = os.path.join(out, 'run.nro'); shutil.copyfile(nro, run)   # the build tree stays free to link
    envp = os.path.join(SD, 'env.txt'); keep = open(envp, 'rb').read()
    logs = [os.path.join(SD, n) for n in ('stdout.log', 'trace.log')]
    t0 = time.time(); proc = None; result = 'ok'
    def say(m): print('[%5.0f s] %s' % (time.time() - t0, m), flush=True)
    def text():
        r = b''
        for p in logs:
            if os.path.exists(p) and os.path.getmtime(p) >= t0 - 1:
                with open(p, 'rb') as f: r += f.read()
        return r
    def alive(): return proc.poll() is None
    try:
        with open(envp, 'wb') as f:
            f.write(open(envf, 'rb').read() + b'\nLSWTCS_PADFILE=1\nLSWTCS_GLINSTFLUSH=1\n' + '\n'.join(extra).encode() + b'\n')
        proc = subprocess.Popen([os.path.join(ROOT, 'Eden', 'eden-cli.exe'), run], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        batch = []
        def flush():
            if not batch: return
            ms = sum(int(b.split()[-1]) for b in batch)
            tmp = os.path.join(SD, 'pad_now.tmp')
            with open(tmp, 'w', newline='\n') as f: f.write('\n'.join(batch) + '\n')
            os.replace(tmp, os.path.join(SD, 'pad_now')); batch.clear(); time.sleep(ms / 1000 + 0.2)
        for line in open(macro, encoding='utf-8'):
            line = line.split('#')[0].strip()
            if not line: continue
            op, _, rest = line.partition(' ')
            if op == 'state': batch.append(rest.strip()); continue
            flush()
            if not alive(): result = 'emulator exited'; break
            if op == 'wait': time.sleep(int(rest) / 1000)
            elif op == 'mark': say(rest)
            elif op == 'waitlog':
                ms, pat = rest.split(None, 1); pat = pat.strip("'\"").encode(); end = time.time() + int(ms) / 1000
                while time.time() < end and alive() and pat not in text(): time.sleep(0.5)
                if pat not in text(): result = 'route missed: no %r' % pat; break
        else:
            for i in range(shots):
                end = time.time() + after / shots
                while time.time() < end and alive(): time.sleep(0.5)   # closing the emulator ends the run
                if not alive(): result = 'emulator exited in the level'; break
                open(os.path.join(SD, 'shot_now'), 'w').close(); time.sleep(4)
        if result != 'ok' and alive():
            open(os.path.join(SD, 'shot_now'), 'w').close(); time.sleep(4)
    finally:
        if proc and proc.poll() is None: proc.kill(); proc.wait()
        with open(envp, 'wb') as f: f.write(keep)
        time.sleep(0.5)
        for p in logs:
            if os.path.exists(p) and os.path.getmtime(p) >= t0 - 1: shutil.copy(p, out)
        for p in glob.glob(os.path.join(SD, 'shot_*.png')):
            if os.path.getmtime(p) >= t0: shutil.copy(p, out)
    t = text().decode('latin-1')
    bad = [l for l in t.split('\n') if re.search(r'ASSERT|bad_alloc|\[CRASH|[1-9]\d* link failed|checks.*[1-9]\d* failed', l)]
    say('%s; %d bad lines' % (result, len(bad)))
    for l in bad[:5]: print('  ' + l[:200])
    for l in [l for l in t.split('\n') if '[STAT]' in l][-3:]: print('  ' + l[:150])
    print('  ' + ' '.join(sorted(os.listdir(out))))
main()
