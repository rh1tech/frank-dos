#!/usr/bin/env python3
"""xjit's translated blocks, from a -DXJ_DUMP run's XJB lines, disassembled
per guest instruction:  xjdump.py OUTPUT [LIN]"""
import subprocess, sys, tempfile, os

want = int(sys.argv[2], 16) if len(sys.argv) > 2 else None
for line in open(sys.argv[1], errors='replace'):
    line = line.strip().replace('\r', '')
    if not line.startswith('XJB '):
        continue
    _, lin, n, ehw, addr, code, meta = line.split()[:7]
    lin, n, ehw, addr = int(lin, 16), int(n), int(ehw), int(addr, 16)
    if want is not None and lin != want:
        continue
    hw = [int(code[i:i + 4], 16) for i in range(0, len(code), 4)]
    data = b''.join(h.to_bytes(2, 'little') for h in hw)
    starts = [ehw]
    for i in range(n):
        starts.append(starts[-1] + int(meta[4 * i:4 * i + 2], 16))
    with tempfile.NamedTemporaryFile(suffix='.bin', delete=False) as f:
        f.write(data)
    out = subprocess.run(['arm-none-eabi-objdump', '-D', '-b', 'binary', '-m', 'arm', '-M', 'force-thumb',
                          '--adjust-vma=0x%x' % addr, f.name], capture_output=True, text=True).stdout
    os.unlink(f.name)
    print('=== block %08x, %d instructions' % (lin, n))
    marks = {addr + 2 * s: i for i, s in enumerate(starts[:-1])}
    for l in out.splitlines():
        l2 = l.strip()
        if not l2 or ':' not in l2 or not l2.split(':')[0].strip().isalnum():
            continue
        try:
            a = int(l2.split(':')[0], 16)
        except ValueError:
            continue
        if a in marks:
            print('  -- insn %d' % marks[a])
        if a == addr + 2 * starts[-1]:
            print('  -- exits')
        print('   ', l2)
