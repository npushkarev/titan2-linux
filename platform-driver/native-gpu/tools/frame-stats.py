#!/usr/bin/env python3
"""Frame intervals and timing from a `weston-debug timeline` capture."""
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
for path in sys.argv[1:]:
    ev = load(path)
    posted = [t(e) for e in ev if e['N'] == 'core_repaint_posted']
    gaps = [b - a for a, b in zip(posted, posted[1:])]
    active = [g for g in gaps if g < 100]          # idle gaps between animations excluded
    period = 14.6
    n = len(active)
    one = sum(g < period * 1.5 for g in active); two = sum(period * 1.5 <= g < period * 2.5 for g in active)
    more = n - one - two
    active.sort()
    gpu = []
    beg = None
    for e in ev:
        if e['N'] == 'renderer_gpu_begin': beg = t(e)
        elif e['N'] == 'renderer_gpu_end' and beg is not None:
            gpu.append(t(e) - beg); beg = None
    gpu.sort()
    span = (posted[-1] - posted[0]) / 1000 if len(posted) > 1 else 0
    print('%s: frames %d in %.1f s; in motion n=%d one period %d%% two %d%% more %d%%; median %.1f p90 %.1f max %.1f; weston gpu median %.2f max %.2f ms' % (
        path.split('/')[-1], len(posted), span, n, 100 * one / max(n, 1), 100 * two / max(n, 1), 100 * more / max(n, 1),
        active[n // 2] if n else 0, active[n * 9 // 10] if n else 0, active[-1] if n else 0,
        gpu[len(gpu) // 2] if gpu else 0, gpu[-1] if gpu else 0))
