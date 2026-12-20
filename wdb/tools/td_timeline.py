#!/usr/bin/env python3
"""td_timeline.py <wdb.log> [first frame] [frames]: per-frame time line of an AFR run made with WDB_AFR_TRUE_DONE=1 and
WDB_LOG_LEVEL=debug (docs/AFR.md 19.4), every leg in microseconds, from AFR_TDONE, AFR_TDONE_IMG and AFR_LAT_FRAME. Times are
relative to the first listed frame's kick. Columns: kick; call (the present call); true done (the watcher's stamp: the frame's
work complete on the device that rendered it); seen done (the present thread's look: call + AFR_LAT render); img on A (B: its
copy-in seen complete on A, own queue only; A: = true done); release (call + AFR_LAT c2rel). Then the medians of every leg over
the frames from 20 on, and for each pair (B frame k, A frame k+1 under pattern ab) the gaps between the two. Python 3 standard
library only; reads the log, executes nothing."""
import re, sys, statistics
KV = re.compile(r"(\w+)=(\S*)")
fr = {}
for ln in open(sys.argv[1], errors='replace'):
    i = ln.find('AFR_')
    if i < 0: continue
    tag = ln[i:].split(' ', 1)[0]
    if tag not in ('AFR_TDONE', 'AFR_TDONE_IMG', 'AFR_LAT_FRAME', 'AFR_PRESENT'): continue
    d = dict(KV.findall(ln[i:]))
    if 'frame' not in d: continue
    k = int(d['frame']); e = fr.setdefault(k, {})
    if tag == 'AFR_TDONE':
        e.update(owner=d['owner'], kick=int(d['t_kick_us']), call=int(d['t_call_us']), tdone=int(d['t_done_us']))
    elif tag == 'AFR_TDONE_IMG':
        e['img'] = int(d['t_img_us'])
    elif tag == 'AFR_LAT_FRAME':
        e['lat'] = {x: int(d.get(x + '_us', 0)) for x in ('render', 'queue', 'xfer', 'hold', 'other', 'c2rel', 'present')}
    elif tag == 'AFR_PRESENT' and d.get('seq', '0') != '0':
        e['pres'] = {'present_us': int(d['present_us']), 'wait_b_us': int(d['wait_b_us'])}
first = int(sys.argv[2]) if len(sys.argv) > 2 else 200
n = int(sys.argv[3]) if len(sys.argv) > 3 else 8
def row(k):
    e = fr.get(k)
    if not e or 'call' not in e or 'lat' not in e: return None
    L = e['lat']; r = dict(e)
    r['seen'] = e['call'] + L['render']
    r['rel'] = e['call'] + L['c2rel']
    r['ret'] = r['rel'] + L['present']
    if e['owner'] == 'a': r['img'] = e['tdone']
    return r
base = None
print('| frame | own | kick | call | true done | seen done | img on A | release | k2d | c2d | look lag | img->rel | hold | render(seen) | xfer |')
print('|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|')
for k in range(first, first + n):
    r = row(k)
    if not r: continue
    if base is None: base = r['kick']
    f = lambda v: f"{v - base:,}" if v is not None else '-'
    L = r['lat']
    print(f"| {k} | {r['owner']} | {f(r['kick'])} | {f(r['call'])} | {f(r['tdone'])} | {f(r['seen'])} | {f(r.get('img'))} | {f(r['rel'])} | "
          f"{r['tdone']-r['kick']} | {r['tdone']-r['call']} | {r['seen']-r['tdone']} | {r['rel']-r['img'] if r.get('img') else '-'} | {L['hold']} | {L['render']} | {L['xfer']} |")
# medians over frames >= 20 for the pair (A k+1, B k): B k = odd frames under pattern ab (frame 0 = A)
agg = {}
def add(n, v): agg.setdefault(n, []).append(v)
for k in sorted(fr):
    r = row(k)
    if not r or k < 20: continue
    o = r['owner']
    add(f'{o}: kick->true done', r['tdone'] - r['kick']); add(f'{o}: call->true done', r['tdone'] - r['call'])
    add(f'{o}: call->seen done (AFR_LAT render)', r['seen'] - r['call']); add(f'{o}: true done->seen done', r['seen'] - r['tdone'])
    add(f'{o}: seen done->release (queue+xfer+hold+other)', r['rel'] - r['seen']); add(f'{o}: hold', r['lat']['hold'])
    if o == 'b' and r.get('img'): add('b: true done(B)->img on A (B host step + A copy-in + wakes)', r['img'] - r['tdone'])
    if o == 'a':
        b = row(k - 1); nb = row(k + 1)
        if b:
            add('A(k+1) true done - B(k) true done', r['tdone'] - b['tdone']); add('A(k+1) kick - B(k) kick', r['kick'] - b['kick'])
            add('A(k+1) seen done - B(k) img on A', r['seen'] - b.get('img', b['tdone'])); add('A(k+1) release - B(k) release', r['rel'] - b['rel'])
            add('A(k+1) call - B(k) call', r['call'] - b['call'])
print()
for name, v in agg.items():
    v = sorted(v)
    print(f"{name}: p10 {v[len(v)//10]} p50 {statistics.median(v):.0f} p90 {v[9*len(v)//10]} (n={len(v)})")
