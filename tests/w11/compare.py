#!/usr/bin/env python3
"""Per-check comparison of two result files (results/win11.txt = reference, results/ntlayer.txt = ntlayer).
Rules (AGENTS.md): compare per check, not totals; a check Windows 11 fails is an expectation bug; checks with no Windows 11 baseline are UNVERIFIED."""
import re, sys, os
d = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'results')
def load(n):
    r = {}
    p = os.path.join(d, n)
    if not os.path.exists(p): return None
    for l in open(p, errors='replace'):
        m = re.match(r'CHECK (\S+) (PASS|FAIL) expect=(\S+) actual=(\S+)', l)
        if m: r[m.group(1)] = (m.group(2), m.group(3), m.group(4))
    return r
suite = sys.argv[1] + '_' if len(sys.argv) > 1 else ''   # e.g. `compare.py rawin` -> results/rawin_win11.txt vs results/rawin_ntlayer.txt
ref, nt = load(suite + 'win11.txt'), load(suite + 'ntlayer.txt')
if nt is None: sys.exit('no results/ntlayer.txt; run run_ntlayer.sh')
cats = {'both-pass': 0, 'ntlayer-only-fail': [], 'win11-only-fail (ntlayer matches the doc)': [], 'both-fail (expectation bug)': [], 'unverified (no win11 baseline)': []}
for k, (st, e, a) in nt.items():
    if ref is None or k not in ref:
        cats['unverified (no win11 baseline)'].append((k, st, e, a)); continue
    rs = ref[k][0]
    if st == 'PASS' and rs == 'PASS': cats['both-pass'] += 1
    elif st == 'FAIL' and rs == 'PASS': cats['ntlayer-only-fail'].append((k, e, a, ref[k][2]))
    elif st == 'PASS' and rs == 'FAIL': cats['win11-only-fail (ntlayer matches the doc)'].append((k, e, a, ref[k][2]))
    else: cats['both-fail (expectation bug)'].append((k, e, a, ref[k][2]))
print('win11 baseline:', 'present' if ref else 'MISSING (run tests/w11_api.exe on Windows 11, save stderr lines to results/win11.txt)')
for c, v in cats.items():
    n = v if isinstance(v, int) else len(v); print(f'{c}: {n}')
    if not isinstance(v, int):
        for x in v:
            if c.startswith('unverified'): print('   ', x[0], x[1], 'expect', x[2], 'actual', x[3]) if x[1] == 'FAIL' else None
            else: print('   ', x)
