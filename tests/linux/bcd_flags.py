#!/usr/bin/env python3
# Reads `tests/linux/compat bcd-table` (compat.c) on stdin and says, for DAA, DAS, AAA, AAS, AAM and
# AAD and each flag the SDM leaves undefined, how many of the 8192 inputs each candidate rule gets
# wrong ("intel" and "amd" are arch/x86_64/bcd.h's rules for each vendor; 0 is the rule), with
# samples where the best one is wrong: for working out another CPU's (refactor/37-ir.md, 11.6).
import sys
AHS = [0x00, 0x7F, 0x80, 0xFF]
F = {'CF': 0, 'PF': 2, 'AF': 4, 'ZF': 6, 'SF': 7, 'OF': 11}
def par(v): return int(bin(v & 0xFF).count('1') % 2 == 0)
def ovf_add(a, b, r): return int(((~(a ^ b)) & (a ^ r) & 0x80) != 0)
def ovf_sub(a, b, r): return int(((a ^ b) & (a ^ r) & 0x80) != 0)
def decode(i):
    return i & 0xFF, AHS[(i >> 11) & 3], (i >> 8) & 1, (i >> 9) & 1, (i >> 10) & 1
def model(op, i):
    al, ah, cf, af, oth = decode(i)
    c = {}  # name -> dict flag -> value ; plus 'mid' value
    if op in ('daa', 'das'):
        sub = op == 'das'; old = al; ncf = 0
        if (al & 15) > 9 or af:
            al = (al - 6) & 0xFF if sub else (al + 6) & 0xFF
            ncf = cf or (old < 6 if sub else old > 0xF9); af = 1; d1 = 6
        else:
            af = 0; d1 = 0
        mid = al
        if old > 0x99 or cf:
            al = (al - 0x60) & 0xFF if sub else (al + 0x60) & 0xFF; ncf = 1
        delta = (d1 + (0x60 if (old > 0x99 or cf) else 0)) & 0xFF
        ov = {'intel': 0, 'amd': ovf_sub(old, delta, al) if sub else ovf_add(old, delta, al), 'c1': 1, 'in': oth,
              'whole': ovf_sub(old, delta, al) if sub else ovf_add(old, delta, al),
              'last60': (ovf_sub(mid, 0x60, al) if sub else ovf_add(mid, 0x60, al)) if (old > 0x99 or cf) else 0,
              'first6': (ovf_sub(old, 6, mid) if sub else ovf_add(old, 6, mid)) if d1 else 0}
        return {'OF': ov}
    if op in ('aaa', 'aas'):
        sub = op == 'aas'; old = al
        if (al & 15) > 9 or af:
            mid = (al - 6) & 0xFF if sub else (al + 6) & 0xFF; adj = 1
        else:
            mid = al; adj = 0
        res = mid & 15
        ax = ah << 8 | al; d = 0x106 if adj else 0
        w = (ax - d) & 0xFFFF if sub else (ax + d) & 0xFFFF  # AMD: the 16-bit AX -/+ 0x106
        wov = int(((ax ^ d) & (ax ^ w) & 0x8000) != 0) if sub else int((~(ax ^ d) & (ax ^ w) & 0x8000) != 0)
        amd = {'SF': w >> 15, 'ZF': int(w == 0), 'PF': par(w)}
        out = {}
        for fl, fn in (('SF', lambda v: v >> 7 & 1), ('ZF', lambda v: int((v & 0xFF) == 0)), ('PF', par)):
            out[fl] = {'intel': fn(res), 'amd': amd[fl], 'mid': fn(mid), 'old': fn(old), 'in': oth, 'c0': 0, 'c1': 1}
        o = {'intel': 0, 'amd': wov, 'c1': 1, 'in': oth,
             'mid6': (ovf_sub(old, 6, mid) if sub else ovf_add(old, 6, mid)) if adj else 0}
        out['OF'] = o
        return out
    if op.startswith('aam'):
        base = 10 if op == 'aam' else 0xC8
        r = (al % base) & 0xFF
        out = {}
        for fl in ('OF', 'AF', 'CF'):
            out[fl] = {'intel': 0, 'amd': 0, 'c1': 1, 'in': {'OF': oth, 'AF': af, 'CF': cf}[fl]}
        return out
    if op.startswith('aad'):
        base = 10 if op == 'aad' else 0x12
        prod = (ah * base) & 0xFF; r = (al + prod) & 0xFF
        c = int(al + prod > 0xFF); a = int(((al ^ prod ^ r) & 0x10) != 0); v = ovf_add(al, prod, r)
        out = {'CF': {'intel': c, 'amd': c, 'c0': 0, 'in': cf},
               'AF': {'intel': a, 'amd': a, 'c0': 0, 'in': af},
               'OF': {'intel': v, 'amd': v, 'c0': 0, 'in': oth}}
        return out
for line in sys.stdin:
    parts = line.split()
    if len(parts) < 2: continue
    op, vals = parts[0], [int(x, 16) for x in parts[1:]]
    m0 = model(op, 0)
    for fl in m0:
        counts = {}
        for name in m0[fl]:
            counts[name] = sum(((v >> 16 >> F[fl]) & 1) != model(op, i)[fl][name] for i, v in enumerate(vals))
        best = min(counts, key=counts.get)
        print(op, fl, ' '.join('%s=%d' % kv for kv in counts.items()))
        if counts[best]:
            n = 0
            for i, v in enumerate(vals):
                got = (v >> 16 >> F[fl]) & 1
                if got != model(op, i)[fl][best]:
                    al, ah, cf, af, oth = decode(i)
                    print('   al=%02x ah=%02x cf=%d af=%d oth=%d -> ax=%04x flags=%03x' % (al, ah, cf, af, oth, v & 0xFFFF, v >> 16))
                    n += 1
                    if n == 12: break
