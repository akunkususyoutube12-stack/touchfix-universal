#!/usr/bin/env python3
"""Reads the serial output of the VM test (test/vm/run.sh) and checks every scenario step.

Lines produced inside the VM:
  IN <t_us> <command>        scenario command from uinj (mark/d/m/u/g/k/v/x)
  V <t_us> type code value   event read from the virtual screen "touchfix-ts"
  F <t_us> type code value   event read (without grab) from the fake real screen "fts_ts"
"""
import sys

lines = open(sys.argv[1], errors='replace').read().splitlines()
marks, ups, downs, V, F = [], [], [], [], []
for l in lines:
    p = l.split()
    if len(p) >= 4 and p[0] == 'IN' and p[2] == 'mark':
        marks.append((int(p[1]), p[3]))
    elif len(p) >= 4 and p[0] == 'IN' and p[2] == 'u':
        ups.append(int(p[1]))
    elif len(p) >= 4 and p[0] == 'IN' and p[2] == 'd':
        downs.append(int(p[1]))
    elif p and p[0] in ('V', 'F') and len(p) == 5:
        (V if p[0] == 'V' else F).append((int(p[1]), int(p[2]), int(p[3]), int(p[4])))
    elif p and p[0] == 'V' and len(p) >= 3 and p[2] in ('OPEN', 'GONE'):
        V.append((int(p[1]), -1, 0, 0 if p[2] == 'OPEN' else 1))


def contacts(evs):
    cur, act, out, keys = 0, {}, [], []
    for t, ty, co, va in evs:
        if ty == -1:
            act.clear(); cur = 0
        elif ty == 3 and co == 47:
            cur = va
        elif ty == 3 and co == 57:
            if va >= 0:
                c = {'t0': t, 't1': None, 'slot': cur}
                act[cur] = c
                out.append(c)
            else:
                c = act.pop(cur, None)
                if c:
                    c['t1'] = t
        elif ty == 1 and co != 330:
            keys.append((t, co, va))
    return out, keys


def release_ms(c):
    if not c['t1']:
        return None
    u = [x for x in ups if x <= c['t1']]
    return (c['t1'] - u[-1]) / 1000 if u else None


def down_ms(c):
    d = [x for x in downs if x <= c['t0']]
    return (c['t0'] - d[-1]) / 1000 if d else None


# expected behaviour per scenario step (see scenario.txt)
EXPECT = {
    'tap':          dict(n=1, leak=False, rel=(10, 45)),
    'drop30':       dict(n=1, leak=False, rel=(70, 110)),   # 30 ms drop stitched, long hold released after HOLD
    'drop150':      dict(n=2, leak=False),                  # 150 ms drop is longer than HOLD: two touches
    'two':          dict(n=2, leak=False),                  # finger B drops & returns in another slot: still 2
    'flick':        dict(n=1, leak=False, rel=(10, 45)),    # quick swipe released after TAP, not HOLD
    'key':          dict(n=0, leak=False, key=143),         # gesture key forwarded
    'casplug':      dict(n=0, leak=False),                  # charger plugged in (fake power_supply)
    'casghost':     dict(n=0, leak=False),                  # charging: 15 ms phantom removed
    'castap':       dict(n=1, leak=False, dl=(25, 60)),     # charging: real tap shown after ~30 ms check
    'casjump':      dict(n=0, leak=False),                  # charging: jumping phantom not taken as a swipe
    'casswipe':     dict(n=1, leak=False, dl=(0, 25)),      # charging: smooth swipe confirmed early
    'casspike':     dict(n=1, leak=False, xmax=800),        # charging: one-frame jump to x=900 never sent
    'casunplug':    dict(n=0, leak=False),
    'afterunplug':  dict(n=1, leak=False, dl=(0, 12)),      # unplugged: 15 ms tap passes at once again
    'kill9':        dict(leak=True, gone=True),             # kill -9: kernel releases the grab at once
    'afterrestart': dict(n=1, leak=False),                  # supervisor restarted the bridge
    'volkeys':      dict(n=1, leak=False, gone=False),      # Vol+ & Vol- held 4 s with a finger down: nothing happens
    'aftervol':     dict(n=1, leak=False, gone=False),      # touches still go through the virtual screen
}

marks.append((1 << 62, 'END'))
bad = 0
for i in range(len(marks) - 1):
    a, name = marks[i]
    b = marks[i + 1][0]
    seg_v = [e for e in V if a <= e[0] < b + 400000]
    cs, keys = contacts(seg_v)
    cs = [c for c in cs if c['t0'] < b]
    keys = [k for k in keys if a <= k[0] < b]
    leak = len([e for e in F if a <= e[0] < b and e[1] in (1, 3)])
    gone = any(e[1] == -1 and e[3] == 1 for e in V if a <= e[0] < b)
    rels = [release_ms(c) for c in cs]
    dls = [down_ms(c) for c in cs]
    xs = [e[3] for e in seg_v if e[1] == 3 and e[2] == 53]
    info = 'sentuhan=%d muncul=%s lepas=%s x-maks=%s bocor-ke-layar-asli=%d%s%s' % (
        len(cs), ['%.0fms' % d if d is not None else '-' for d in dls],
        ['%.0fms' % r if r is not None else '-' for r in rels], max(xs) if xs else '-', leak,
        ' tombol=%s' % sorted({k[1] for k in keys}) if keys else '', ' virtual-hilang' if gone else '')
    exp = EXPECT.get(name)
    ok = True
    if exp:
        if 'n' in exp and len(cs) != exp['n']: ok = False
        if 'leak' in exp and (leak > 0) != exp['leak']: ok = False
        if 'gone' in exp and gone != exp['gone']: ok = False
        if 'key' in exp and exp['key'] not in {k[1] for k in keys}: ok = False
        if 'rel' in exp:
            lo, hi = exp['rel']
            if not rels or any(r is None or not (lo <= r <= hi) for r in rels): ok = False
        if 'dl' in exp:
            lo, hi = exp['dl']
            if not dls or any(d is None or not (lo <= d <= hi) for d in dls): ok = False
        if 'xmax' in exp and xs and max(xs) >= exp['xmax']: ok = False
    if not ok:
        bad += 1
    print('%-5s %-13s %s' % ('OK' if ok else 'GAGAL', name, info))

for want in ('2 dibuang (2 saat dicas)', 'Loncatan    : 1 posisi meloncat diredam'):
    ok = any(want in l for l in lines)
    print('%-5s %-13s %s' % ('OK' if ok else 'GAGAL', 'statistik', want if ok else 'tidak ada: ' + want))
    bad += 0 if ok else 1

# status dibaca di dalam skenario (langkah x setelah aftervol), saat layar palsu masih ada
blk, on = [], False
for l in lines:
    if l.startswith('=== '):
        on = l.startswith('=== FILE statusvol')
    elif on:
        blk.append(l)
ok = any(l.startswith('Status') and 'AKTIF' in l for l in blk) and not any('arurat' in l for l in blk)
print('%-5s %-13s %s' % ('OK' if ok else 'GAGAL', 'status',
                         'masih AKTIF setelah Vol+ & Vol- ditahan' if ok else 'tidak AKTIF: ' + ' | '.join(blk[:3])))
bad += 0 if ok else 1

missing = [m for m in EXPECT if m not in [n for _, n in marks]]
for m in missing:
    print('GAGAL %-13s (tidak ada di output)' % m)
bad += len(missing)
print('\n%s' % ('SEMUA LULUS' if not bad else '%d langkah GAGAL' % bad))
sys.exit(1 if bad else 0)
