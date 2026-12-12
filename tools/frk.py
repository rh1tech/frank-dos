#!/usr/bin/env python3
"""FRANK DOS: make a program's .FRK sidecar on the Mac (src/frk.h).

The host runner boots the directory as C: (boot=sd), types the command
line, runs the program with the second core and records its blocks; when
the program ends (or after SECONDS) NAME.FRK is written next to NAME.EXE
in the directory. Copy it to the card beside the program; the board uses it
under jit=4 with frk=KB (a store, e.g. frk=1024) in frankdos.ini.

  tools/frk.py DIR 'cd doom286\\rd213{42+12}286 -timedemo demo1\\r' D213_286.EXE [SECONDS]
  tools/frk.py DIR ... --check     the sidecar read back and compared, as the board would

The command is typed as the host runner's -type takes it: \\r is Enter,
{N} a raw keycode, {M+N} N with M held ({42+12} is '_').
"""
import os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOST = os.path.join(ROOT, 'build-host-frk', 'frankdos-host')


def main():
    args = [a for a in sys.argv[1:] if a != '--check']
    check = '--check' in sys.argv
    if len(args) < 3:
        sys.exit(__doc__)
    sd, typed, exe = os.path.abspath(args[0]), args[1], args[2]
    secs = args[3] if len(args) > 3 else '600'
    if not os.path.exists(HOST):
        subprocess.check_call(['cmake', '-S', os.path.join(ROOT, 'host'), '-B', os.path.dirname(HOST)])
        subprocess.check_call(['make', '-C', os.path.dirname(HOST), '-j8'])
    # (the program's directory in DIR, found by its name)
    where = [os.path.join(d, f) for d, _, fs in os.walk(sd) for f in fs if f.upper() == exe.upper()]
    if len(where) != 1:
        sys.exit('frk: %s: %s in %s' % (exe, 'not found' if not where else 'more than one', sd))
    out = tempfile.mkdtemp(prefix='frk')
    cmd = [HOST, '-sd', sd, '-sdboot', '-headless', '-typeat', '5', '-type', typed, '-quitat', secs]
    cmd += ['-frkcheck'] if check else ['-frk', out, '-frkonly', exe]
    p = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True)
    for line in p.stdout.splitlines():
        if line.startswith('frk:'):
            print(line)
    if check:
        return
    made = [f for f in os.listdir(out) if f.upper().endswith('.FRK')]
    if not made:
        sys.exit('frk: nothing written (did the program start?)')
    dst = os.path.join(os.path.dirname(where[0]), made[0])
    shutil.move(os.path.join(out, made[0]), dst)
    os.rmdir(out)
    print('frk: %s' % dst)


if __name__ == '__main__':
    main()
