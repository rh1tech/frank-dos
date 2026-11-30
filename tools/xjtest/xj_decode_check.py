#!/usr/bin/env python3
"""xj_decode_test's lengths against capstone's (the instructions both decode)."""
import sys
from collections import Counter
import capstone

md = {16: capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_16),
      32: capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)}
n = bad = known = 0
ops = Counter()
for line in open(sys.argv[1]):
    mode, hx, ln, unk, op = line.split()
    mode, ln, unk = int(mode), int(ln), int(unk)
    b = bytes.fromhex(hx)
    n += 1
    if unk:
        continue
    d = next(md[mode].disasm(b, 0), None)
    if d is None:
        continue
    known += 1
    if d.size != ln:
        bad += 1
        ops[op] += 1
        if bad <= 15:
            print('mode %d %s: ours %d capstone %d (%s %s)' % (mode, hx[:2 * max(ln, d.size)], ln, d.size, d.mnemonic, d.op_str))
print('%d instructions, %d decoded by both, %d lengths differ' % (n, known, bad))
if ops:
    print('by opcode:', ops.most_common(20))
sys.exit(1 if bad else 0)
