#!/usr/bin/env python3
"""The guest's hot code, from a CPU_HOTMAP host run (src/hotmap.h).

    HOTMAP_OUT=hm.txt frankdos-host ...      (a host build with -DCPU_HOTMAP=1)
    tools/hotmap.py hm.txt

Prints how much distinct code covers 90/99/99.9% of the instructions run,
the blocks that code makes (a block: from an entry, straight on to a
transfer or the next entry), what the distinct code per window of the run
was, and the opcode, prefix and register histograms the JIT's first
opcode set and register mapping come from. Needs capstone.
"""
import sys
from collections import Counter, defaultdict

import capstone
from capstone import x86

TRANSFER = {'jmp', 'call', 'ret', 'retf', 'iret', 'iretd', 'int', 'into', 'int3', 'loop', 'loope',
            'loopne', 'jcxz', 'jecxz', 'ljmp', 'lcall', 'hlt'}


def load(path):
    head, wins, ins = None, [], []
    for line in open(path):
        if line.startswith('#'):
            head = line
        elif line.startswith('W '):
            wins.append(int(line.split()[2]))
        elif line.startswith('I '):
            f = line.split()
            small = {}
            for t in f[6:]:
                d, c = t.split(':')
                small[int(d)] = int(c)
            ins.append(dict(lin=int(f[1], 16), count=int(f[2]), entries=int(f[3]), mode=int(f[4]),
                            bytes=bytes.fromhex(f[5]), small=small))
    return head, wins, ins


def main():
    head, wins, ins = load(sys.argv[1])
    md16 = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_16)
    md32 = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    for md in (md16, md32):
        md.detail = True
    total = sum(i['count'] for i in ins)
    by_lin = {}
    for i in ins:
        md = md16 if i['mode'] & 1 else md32
        d = next(md.disasm(i['bytes'], i['lin']), None)
        i['d'] = d
        i['len'] = d.size if d else 1
        by_lin[i['lin']] = i
    # block entries: from far away, or 1..15 bytes on but not by falling through
    entries = Counter()
    for i in ins:
        entries[i['lin']] += i['entries']
        for dlt, c in i['small'].items():
            if dlt != i['len']:
                entries[i['lin'] + dlt] += c

    print(head.strip())
    print('instructions run %d, distinct %d' % (total, len(ins)))

    # distinct code for a share of the run
    hot = sorted(ins, key=lambda i: -i['count'])
    acc = nbytes = n = 0
    marks = [0.5, 0.9, 0.99, 0.999]
    for i in hot:
        acc += i['count']
        nbytes += i['len']
        n += 1
        while marks and acc >= marks[0] * total:
            print('%5.1f%% of the run: %6d instructions, %7d bytes of x86' % (marks[0] * 100, n, nbytes))
            marks.pop(0)

    # blocks: each entry, on to a transfer or the next entry
    blocks = []
    for lin, ec in entries.items():
        if lin not in by_lin or ec == 0:
            continue
        p, ni, nb, runs = lin, 0, 0, 0
        while p in by_lin:
            i = by_lin[p]
            ni += 1
            nb += i['len']
            runs = max(runs, i['count'])
            d = i['d']
            if d is None or d.mnemonic in TRANSFER or d.mnemonic.startswith('j') or ni >= 64:
                break
            p += i['len']
            if entries.get(p, 0):
                break
        blocks.append((ec, ni, nb, lin))
    blocks.sort(key=lambda b: -b[0] * b[1])
    bt = sum(b[0] * b[1] for b in blocks)
    acc = nb = 0
    marks = [0.5, 0.9, 0.99, 0.999]
    for k, b in enumerate(blocks):
        acc += b[0] * b[1]
        nb += b[2]
        while marks and acc >= marks[0] * bt:
            print('%5.1f%% of block time: %5d blocks, %7d bytes of x86' % (marks[0] * 100, k + 1, nb))
            marks.pop(0)
    runs = sum(b[0] for b in blocks)
    print('blocks %d; block runs %d; instructions a block run %.2f; x86 bytes a block (by runs) %.1f' % (
        len(blocks), runs, bt / max(runs, 1), sum(b[0] * b[2] for b in blocks) / max(runs, 1)))

    if wins:
        w = sorted(wins[1:-1] or wins)
        print('distinct instructions a window: median %d, 90%% %d, max %d' % (
            w[len(w) // 2], w[int(len(w) * 0.9)], w[-1]))

    # what runs
    ops, pfx, regs_r, regs_w, forms = Counter(), Counter(), Counter(), Counter(), Counter()
    for i in ins:
        d = i['d']
        if d is None:
            ops['?'] += i['count']
            continue
        c = i['count']
        ops[d.mnemonic] += c
        b = i['bytes']
        k = 0
        while k < 4 and b[k] in (0x66, 0x67, 0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65, 0xf2, 0xf3):
            pfx['%02x' % b[k]] += c
            k += 1
        kinds = ''.join('m' if o.type == x86.X86_OP_MEM else 'r' if o.type == x86.X86_OP_REG else 'i'
                        for o in d.operands)
        forms['%s %s' % (d.mnemonic, kinds)] += c
        try:
            rr, ww = d.regs_access()
        except capstone.CsError:
            rr, ww = [], []
        for r in rr:
            regs_r[d.reg_name(r)] += c
        for r in ww:
            regs_w[d.reg_name(r)] += c

    def top(title, cnt, n=40):
        t = sum(cnt.values())
        print('%s:' % title)
        acc = 0
        for k, (name, c) in enumerate(cnt.most_common(n)):
            acc += c
            print('  %-22s %5.2f%%  (cum %5.1f%%)' % (name, 100.0 * c / total, 100.0 * acc / max(t, 1)))

    top('mnemonics', ops)
    top('forms (r register, m memory, i immediate)', forms, 60)
    print('prefixes (share of instructions):', ', '.join('%s %.2f%%' % (k, 100.0 * v / total)
                                                         for k, v in pfx.most_common()))
    top('registers read', regs_r, 24)
    top('registers written', regs_w, 24)


if __name__ == '__main__':
    main()
