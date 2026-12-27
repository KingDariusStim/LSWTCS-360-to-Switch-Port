#!/usr/bin/env python3
"""Fill the shader stores (xlate.bin, nvcache.bin) for level areas nobody has visited yet, in the Eden emulator.

Usage: shader_tour.py <nro> <env file> <out dir> <scenes file> [--secs N] [--minutes M] [--still 1] [--batch N] [--cutscenes 1] [K=V ...]
The env file must hold the console's shader settings, LSWTCS_EARLYZ=1 above all: it is part of the shader key. Sets collected without
it left about a quarter of the shaders to be converted on the console (2026-12-27).
--cutscenes 1: scenes without a player; ending in the hub is normal after those.
--batch N (default 8): scenes per emulator start. After ~50 areas in one session dogfight_a flashed pink and purple; alone it was fine.
--still 1: the character stays where it is, for areas it walked out of at once (their short times are in the output).
The runtime walks the scenes itself, straight from the title screen (LSWTCS_TOUR, gameplay_companions.cpp). No button is pressed
before the first scene and Start never: presses meant for the title once opened the pause menu of the first level and left it for
the hub. Found in the hub, the emulator is closed at once and started again; the third time in a row ends the tour. This script starts it, moves the character about
in every scene, takes one picture per scene, and starts again behind a scene that hangs or crashes. Finished scenes are kept in
<out dir>/done.txt, so a stopped tour goes on where it was. Only the emulator process this script started is closed.
"""
import os, re, shutil, subprocess, sys, time
ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..'))
SD = os.path.join(os.environ['APPDATA'], 'eden', 'sdmc', 'lswtcs')
MOVES = [(0, 0, 32767, 1500), (4, 0, 0, 150), (0, 32767, 0, 1500), (1, 0, 0, 150), (0, 0, -32767, 1200), (4, 0, 0, 150),
         (0, -32767, 0, 1500), (2, 0, 0, 150), (0, 23000, 23000, 1500), (4, 0, 0, 150), (0, -23000, 23000, 1500), (0, 0, 0, 200)]

def main():
    a = sys.argv[1:]
    def opt(n, d):
        if n in a:
            i = a.index(n); v = a[i + 1]; del a[i:i + 2]; return v
        return d
    secs = int(opt('--secs', 20)); end = time.time() + 60 * float(opt('--minutes', 90))
    still = opt('--still', '0') == '1'; batch = int(opt('--batch', 8)); cuts = opt('--cutscenes', '0') == '1'
    nro, envf, out, scenesf = a[:4]; extra = a[4:]
    os.makedirs(out, exist_ok=True)
    run = os.path.join(out, 'run.nro'); shutil.copyfile(nro, run)
    donef = os.path.join(out, 'done.txt')
    done = open(donef).read().split() if os.path.exists(donef) else []
    scenes = [s.split(':')[0].lower() for s in open(scenesf).read().split()]
    envp = os.path.join(SD, 'env.txt'); keep = open(envp, 'rb').read()
    log = os.path.join(SD, 'stdout.log')
    def say(m): print(time.strftime('%H:%M:%S ') + m, flush=True)
    def finish(s, how):
        done.append(s); open(donef, 'a').write(s + '\n'); say('%3d/%d %-24s %s' % (len(done), len(scenes), s, how))
    def pad(lines):
        tmp = os.path.join(SD, 'pad_now.tmp')
        with open(tmp, 'w', newline='\n') as f: f.write('\n'.join('state %x %d %d 0 0 %d' % l for l in lines).replace('state ', '') + '\n')
        for _ in range(50):   # the game may have the last one open
            try: os.replace(tmp, os.path.join(SD, 'pad_now')); break
            except PermissionError: time.sleep(0.02)
        time.sleep(sum(l[3] for l in lines) / 1000 + 0.1)
    proc = None
    try:
        n = 0; hub = 0; missed = 0
        while time.time() < end:
            left = [s for s in scenes if s not in done]
            if not left: say('all scenes done'); break
            total = len(left); left = left[:batch]
            n += 1; t0 = time.time()
            with open(envp, 'wb') as f:
                f.write(open(envf, 'rb').read() + ('\nLSWTCS_PADFILE=1\nLSWTCS_GLINSTFLUSH=1\nLSWTCS_TOUR=%s\nLSWTCS_TOURSECS=%d\n%s\n' % (','.join(left), secs, '\n'.join(extra))).encode())
            proc = subprocess.Popen([os.path.join(ROOT, 'Eden', 'eden-cli.exe'), run], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            say('run %d: %d scenes to go' % (n, total))
            pos = 0; buf = ''; cur = None; t_cur = time.time(); shot = True; ok = True; i = 0
            def text():
                try: return open(log, 'rb').read().decode('latin-1') if os.path.getmtime(log) >= t0 - 1 else ''
                except OSError: return ''
            while '[TOUR] going to' not in text():
                if proc.poll() is not None or time.time() - t0 > 150: ok = False; break
                time.sleep(0.5)
            while ok and time.time() < end:
                x = text(); marks = re.findall(r'\[TOUR\] going to (\w+)|\[TOUR\] (end)', x)
                now = (marks[-1][0] or 'end') if marks else None
                if now != cur:
                    names = [m[0] for m in marks if m[0]]
                    for s in names[:-1] if now != 'end' else names:
                        if s not in done: finish(s, 'not reached' if '[TOUR] %s was not reached' % s in x else 'ok, %d s' % (time.time() - t_cur))
                    cur = now; t_cur = time.time(); shot = False
                if cur == 'end': break
                at = re.findall(r"ALLY\] scene '(\w+)'", x)
                if at and at[-1] == 'map' and not cuts:
                    hub += 1; say('in the hub instead of %s after %d s: closed (%d in a row)' % (cur, time.time() - t_cur, hub))
                    if time.time() - t_cur > 15 and cur not in done: finish(cur, 'ended in the hub')
                    break
                if at and at[-1] == cur and time.time() - t_cur > 15: hub = 0
                if proc.poll() is not None or time.time() - t_cur > secs * 3 + 75:
                    say('emulator %s in %s' % ('exited' if proc.poll() is not None else 'stuck', cur))
                    if cur and cur not in done: finish(cur, 'HUNG')
                    break
                if not shot and "scene '%s'" % cur in x and time.time() - t_cur > 12: open(os.path.join(SD, 'shot_now'), 'w').close(); shot = True
                if still: time.sleep(1); continue
                pad([MOVES[i % len(MOVES)], MOVES[(i + 1) % len(MOVES)]]); i += 2
            if proc.poll() is None: proc.kill(); proc.wait()
            time.sleep(1)
            if os.path.exists(log): shutil.copy(log, os.path.join(out, 'stdout_%d.log' % n))
            for p in os.listdir(SD):
                if re.match(r'shot_\d+\.png$', p) and os.path.getmtime(os.path.join(SD, p)) >= t0: shutil.copy(os.path.join(SD, p), os.path.join(out, 'run%d_%s' % (n, p)))
            if not ok:
                missed += 1; say('the first scene never came')
            if hub >= 3 or missed >= 3: say('stopped: something is wrong'); break
    finally:
        if proc and proc.poll() is None: proc.kill(); proc.wait()
        with open(envp, 'wb') as f: f.write(keep)
    for nme in ('xlate.bin', 'nvcache.bin'):
        p = os.path.join(SD, nme)
        if os.path.exists(p): say('%s %d KB' % (nme, os.path.getsize(p) // 1024))
main()
