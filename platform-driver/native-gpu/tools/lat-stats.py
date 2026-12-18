#!/usr/bin/env python3
"""Key press to commit, flip and flip event, from a press list and a weston timeline."""
import json, sys
def load(path):
    raw = open(path).read(); dec = json.JSONDecoder(); i = 0; ev = []
    while True:
        while i < len(raw) and raw[i].isspace(): i += 1
        if i >= len(raw): break
        try: o, i = dec.raw_decode(raw, i)
        except Exception: break
        ev.append(o)
    return [e for e in ev if 'T' in e and 'N' in e]
def t(e): return e['T'][0] * 1000 + e['T'][1] / 1e6
for name in sys.argv[1:]:
    ev = load('tl-%s.json' % name); presses = json.load(open('lat-%s.json' % name))
    com = [t(e) for e in ev if e['N'] == 'core_commit_damage']
    post = [t(e) for e in ev if e['N'] == 'core_repaint_posted']
    fin = [t(e) for e in ev if e['N'] == 'core_repaint_finished']
    rows = []
    for p in presses:
        c = next((x for x in com if x >= p), None)
        if c is None or c - p > 200: continue
        q = next((x for x in post if x >= c), None)
        f = next((x for x in fin if q is not None and x >= q), None)
        if q is None or f is None: continue
        rows.append((c - p, q - p, f - p))
    def col(i):
        v = sorted(r[i] for r in rows)
        return 'median %.1f p90 %.1f max %.1f' % (v[len(v) // 2], v[len(v) * 9 // 10], v[-1]) if v else 'none'
    print('%s: %d of %d presses; to commit %s; to flip posted %s; to flip event %s' % (name, len(rows), len(presses), col(0), col(1), col(2)))
