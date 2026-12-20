#!/usr/bin/env python3
"""The validation benches' one judge of validation-layer messages (docs/SANITIZE.md section 4.1).

Reads one run's validation-layer output, the layer's logs and the run's call trace from VK_LAYER_WDB_sync_trace
(scripts/sanitize/sync_trace_layer.cpp), and sorts every message into
  - exception:<id>  a message of scripts/sanitize/vvl-exceptions.tsv whose every condition holds for this message in this
                    run (the list names the evidence for each exception), or
  - unexplained     everything else: the caller fails it (afr bench) or hands it to the oracle comparison (sanitizer bench).

Conditions (the third column of the list; all must hold):
  deferred_present   the run's layer log shows a swapchain with WDB_AFR_DEPTH >= 1 (AFR_SWAPCHAIN depth=) and at least one
                     deferred present (AFR_STATS presents_deferred_a + presents_deferred_b > 0).
  chain_clean        every traced use of a swapchain image (below) is ordered after its acquire: a run with any VVL_CHAIN_FAIL
                     excepts nothing (added 2026-11-18: the negative control copyin_no_wait showed VX1 excepted in a run whose
                     chain check failed; acquire_waited alone looks only at the acquire semaphore's waits).
  acquire_waited     (MissingAcquireWait) in the trace, every present of every swapchain image comes after a submitted wait on
                     the semaphore of the acquire that gave the application that image, and the message's image and semaphore
                     are such a traced image and acquire semaphore: the acquire WAS waited, whatever the semaphore's state is
                     at the moment of the (deferred) present.
  use_after_acquire  (WRITE_AFTER_PRESENT) in the trace, every present and every write of a swapchain image (a layout
                     transition of vkCmdPipelineBarrier or vkCmdPipelineBarrier2, or a render-pass / dynamic-rendering attachment)
                     is ordered after the acquire that returned the image after its previous present (the use comes after
                     that acquire, no present of the image lies in between, and the use's batch reaches the acquire's
                     semaphore signal through submitted semaphore waits), and the message's write (the present, or the named
                     command buffer on the named image) is one of the checked uses.
                     "Reaches" follows semaphore waits and, since 2026-11-18, host waits: a submit or present made by a
                     thread after that thread saw a fence signalled (WAITFENCES with all=1 or a single fence, FENCESTATUS)
                     or waited its queue / device idle is ordered after every batch that fence / queue / device covered
                     (Vulkan's host synchronisation; the Stage 2a inline handover's copy-in relies on it).
  write_before_present  (PRESENT_AFTER_WRITE, added 2026-11-19) in the trace, every present of the message's swapchain image is
                     reached, through submitted semaphore waits and host waits, from every traced write of that image since
                     the acquire that returned it (the writes happen-before the present as Vulkan defines it), and the image
                     has at least one such present.
  overlap_gpu        the run's layer log shows ruling 57's overlapped copy in use (AFR_DEP_SYNC_TOTAL wait=gpu overlapped > 0):
                     a batch waiting for a timeline value the layer signals from the CPU was queued ahead of later batches.

Usage:
  vvl_check.py --vvl <validation output> --trace <trace or -> --layer-logs <dir> --exceptions <tsv> [--label L]
               [--unexplained-ids <file>] [--expect-fault <message ID>[,<message ID>...]]
Prints VVL_MSG lines (one per message kind and class), the chain check's failures, and one VVL_CHECK summary line; exits 1
when a message is unexplained, the chain check failed (VVL_CHAIN_FAIL: a use of a swapchain image not ordered after its
acquire through submitted semaphore waits, whether or not the validation layer reported anything), or an input is missing;
else 0.

--expect-fault turns the run into a negative control (docs/SANITIZE.md section 4.2: the layer made one real ordering fault on
purpose, WDB_TEST_AFR_BREAK). It prints one more line, VVL_FAULT label=L want=<ids> rejected=<n> excepted=<n>
verdict=<rejected|absorbed|absent>, and the exit status is the control's: 0 only when at least one message with a wanted ID
is unexplained and no message of the run is excepted (rejected); 1 when any message was excepted (absorbed: the checker hid
part of a run with a real fault) or no wanted message was reported (absent: the control proves nothing). The pseudo-ID
VVL_CHAIN_FAIL in the list counts the chain check's failures as rejected messages (a fault the validation layer may not
report, but the trace shows).
"""
import argparse
import glob
import os
import re
import sys
from collections import Counter, defaultdict

ALL_COMMANDS = 0x10000
HX = r'0x[0-9a-f]+'
NAME = r'(?:\[[^\]]*\])?'  # VVL prints a debug name after a handle: 0x2400000024[xfer_swapchain]


# ---- the call trace -------------------------------------------------------------------------------------------------
class Trace:
    def __init__(self, path):
        self.ev = []
        for line in open(path, errors='replace'):
            p = line.split(None, 4)
            if len(p) < 4:
                continue
            self.ev.append((p[2], p[3], p[4].strip() if len(p) > 4 else ''))
        self.img_of = {}        # image handle -> (swapchain, index)
        self.uses = []          # (kind, pos, key, cb, img, ok, why)
        self.presents = []      # (pos, key, acquire semaphore, waited, resignalled)
        self.present_writes = []  # (pos, key, ok, why): every write of the image since its acquire reaches the present
        self.cb_submits = defaultdict(list)  # cb -> positions of the submits that carry it
        self._analyse()

    def _analyse(self):
        last_acq = {}           # key -> position
        acq_sem = {}            # position -> semaphore
        prev_present = {}       # key -> position
        sig_by = {}             # semaphore -> position of its latest signal (submit or acquire)
        waits_of = {}           # position -> [(semaphore, signal position)]
        waited_sem_at = defaultdict(list)  # semaphore -> positions of submits waiting it
        cb_barriers = defaultdict(list)    # cb -> [img] since its BEGIN
        fence_subs = {}                    # fence -> positions of the batches of its latest vkQueueSubmit
        queue_subs = defaultdict(list)     # queue -> positions of its batches
        all_subs = []
        host_pt = {}                       # thread -> position of its latest host wait (a node whose edges are the
                                           # batches it covered and the thread's previous host wait)
        self._waits_of = waits_of

        def reaches(pos, target, seen):
            if pos == target:
                return True
            if pos in seen:
                return False
            seen.add(pos)
            return any(sp is not None and reaches(sp, target, seen) for _, sp in waits_of.get(pos, []))

        writes_since_acq = defaultdict(list)  # key -> submit positions writing the image since its last acquire

        def check(kind, pos, key, cb, img):
            if kind == 'write':
                writes_since_acq[key].append(pos)
            a = last_acq.get(key)
            pp = prev_present.get(key)
            why = []
            if a is None:
                why.append('no acquire of the image before it')
            else:
                if pp is not None and pp > a:
                    why.append(f'a present of the image (#{pp}) lies between its acquire (#{a}) and this use')
                if not reaches(pos, a, set()):
                    why.append(f'the acquire (#{a}) does not happen-before it through submitted semaphore waits or host waits')
            self.uses.append((kind, pos, key, cb, img, not why, '; '.join(why)))
        self._check = check

        def host_wait(pos, tid, batches):
            waits_of[pos] = [(0, b) for b in batches] + [(0, host_pt.get(tid))]
            host_pt[tid] = pos

        for pos, (tid, kind, rest) in enumerate(self.ev):
            if kind == 'IMAGES':
                m = re.search(rf'sc=({HX}) images=(\S*)', rest)
                if m:
                    for i, h in enumerate(re.findall(HX, m.group(2))):
                        self.img_of[int(h, 16)] = (int(m.group(1), 16), i)
            elif kind == 'ACQUIRE':
                m = re.search(rf'sc=({HX}) .*sem=({HX}) .*r=(-?\d+) idx=(\d+)', rest)
                if not m:
                    continue
                key = (int(m.group(1), 16), int(m.group(4)))
                sem = int(m.group(2), 16)
                last_acq[key] = pos
                writes_since_acq[key] = []
                acq_sem[pos] = sem
                waits_of[pos] = []
                if sem:
                    sig_by[sem] = pos
            elif kind == 'BEGIN':
                m = re.search(rf'cb=({HX})', rest)
                if m:
                    cb_barriers.pop(int(m.group(1), 16), None)
            elif kind in ('BARRIER', 'ATTACH'):  # a layout transition, or a render-pass / rendering attachment: both write
                m = re.search(rf'cb=({HX}) .*img=({HX})', rest)
                if m:
                    cb_barriers[int(m.group(1), 16)].append(int(m.group(2), 16))
            elif kind == 'SUBMIT':
                m = re.search(r'wait=(\S*) cbs=(\S*) signal=(\S*)', rest)
                if not m:
                    continue
                waits = [(int(s, 16), int(st, 16)) for s, st in re.findall(rf'({HX})@([0-9a-f]+)', m.group(1))]
                waits_of[pos] = [(s, sig_by.get(s)) for s, _ in waits] + [(0, host_pt.get(tid))]
                mq = re.search(rf'q=({HX}) fence=({HX}) batch=(\d+)', rest)
                if mq:
                    f = int(mq.group(2), 16)
                    if f:
                        fence_subs[f] = ([] if mq.group(3) == '0' else fence_subs.get(f, [])) + [pos]
                    queue_subs[int(mq.group(1), 16)].append(pos)
                all_subs.append(pos)
                for s, _ in waits:
                    waited_sem_at[s].append(pos)
                for cb in (int(h, 16) for h in re.findall(HX, m.group(2))):
                    self.cb_submits[cb].append(pos)
                    for img in sorted(set(cb_barriers.pop(cb, []))):
                        if img in self.img_of:
                            check('write', pos, self.img_of[img], cb, img)
                for s in re.findall(HX, m.group(3)):
                    sig_by[int(s, 16)] = pos
            elif kind in ('WAITFENCES', 'FENCESTATUS') and rest.startswith('ok'):
                fs = [int(h, 16) for h in re.findall(HX, rest)]
                if len(fs) == 1 or ' all=1' in rest:
                    host_wait(pos, tid, [b for f in fs for b in fence_subs.get(f, [])])
            elif kind == 'QUEUEWAITIDLE':
                host_wait(pos, tid, [b for h in re.findall(HX, rest) for b in queue_subs[int(h, 16)]])
            elif kind == 'DEVICEWAITIDLE':
                host_wait(pos, tid, list(all_subs))
            elif kind == 'PRESENT':
                m = re.search(r'wait=(\S*)', rest)
                waits_of[pos] = [(int(s, 16), sig_by.get(int(s, 16))) for s in re.findall(HX, m.group(1) if m else '')] + \
                    [(0, host_pt.get(tid))]
                for scs, idx in re.findall(rf'sc=({HX}) idx=(\d+)', rest):
                    key = (int(scs, 16), int(idx))
                    img = next((h for h, k in self.img_of.items() if k == key), None)
                    check('present', pos, key, None, img)
                    late = [w for w in writes_since_acq[key] if not reaches(pos, w, set())]
                    self.present_writes.append((pos, key, not late, f'write #{late[0]} does not happen-before it' if late else ''))
                    a = last_acq.get(key)
                    sem = acq_sem.get(a)
                    waited = resig = False
                    if a is not None and sem:
                        waited = any(a < w < pos and sig_by_at(waits_of, w, sem) == a for w in waited_sem_at[sem])
                        resig = any(a < p2 < pos and acq_sem.get(p2) == sem for p2 in acq_sem)
                    self.presents.append((pos, key, sem, waited, resig))
                    prev_present[key] = pos
        self._last_acq_final = last_acq

    def check_cb_on_image(self, cb, img):
        """For a command buffer that records no barrier on the image (a draw, say): every submit of it is checked as a use."""
        key = self.img_of.get(img)
        if key is None or cb not in self.cb_submits:
            return False
        # Re-run the ordering check at each submit position, against the acquire of the image current there.
        ok = True
        for pos in self.cb_submits[cb]:
            a = max((p for p, (t, k, r) in enumerate(self.ev[:pos]) if k == 'ACQUIRE' and _acq_key(r) == key), default=None)
            pp = max((p for p, (t, k, r) in enumerate(self.ev[:pos]) if k == 'PRESENT' and key in _present_keys(r)), default=None)
            if a is None or (pp is not None and pp > a) or not _reaches(self._waits_of, pos, a):
                ok = False
        return ok


def sig_by_at(waits_of, submit_pos, sem):
    for s, sp in waits_of.get(submit_pos, []):
        if s == sem:
            return sp
    return None


def _acq_key(rest):
    m = re.search(rf'sc=({HX}) .*idx=(\d+)', rest)
    return (int(m.group(1), 16), int(m.group(2))) if m else None


def _present_keys(rest):
    return [(int(s, 16), int(i)) for s, i in re.findall(rf'sc=({HX}) idx=(\d+)', rest)]


def _reaches(waits_of, pos, target, seen=None):
    seen = set() if seen is None else seen
    if pos == target:
        return True
    if pos in seen:
        return False
    seen.add(pos)
    return any(sp is not None and _reaches(waits_of, sp, target, seen) for _, sp in waits_of.get(pos, []))


# ---- the validation layer's messages -----------------------------------------------------------------------------------
START = re.compile(r'^Validation (Error|Warning|Performance Warning|Information): \[ (\S+) \]')


def parse_vvl(path):
    msgs, cur = [], None
    for line in open(path, errors='replace'):
        m = START.match(line)
        if m:
            cur = [m.group(2), []]
            msgs.append(cur)
        elif cur is not None:
            if not line.strip():
                cur = None
            else:
                cur[1].append(line.rstrip('\n'))
    return [(mid, '\n'.join(body)) for mid, body in msgs]


# ---- the layer's logs ----------------------------------------------------------------------------------------------------
def deferred_present(layer_dir):
    for f in glob.glob(os.path.join(layer_dir, 'layer-*.log')):
        text = open(f, errors='replace').read()
        depths = [int(d) for d in re.findall(r'AFR_SWAPCHAIN .* depth=(\d+)', text)]
        stats = re.findall(r'AFR_STATS .*', text)
        if not depths or max(depths) < 1 or not stats:
            continue
        last = stats[-1]
        n = sum(int(x) for x in re.findall(r' presents_deferred_[ab]=(\d+)', last))
        if n > 0:
            return True, f'depth={max(depths)} deferred={n}'
    return False, 'no swapchain with depth >= 1 and a deferred present'


# ---- the conditions --------------------------------------------------------------------------------------------------------
def cond_acquire_waited(text, tr):
    if tr is None:
        return False, 'no trace'
    imgs = [int(h, 16) for h in re.findall(rf'VkImage ({HX})', text)]
    sems = [int(h, 16) for h in re.findall(rf'VkSemaphore ({HX})', text)]
    if not imgs or not sems:
        return False, 'the message names no image or semaphore'
    key = tr.img_of.get(imgs[0])
    if key is None:
        return False, f'image 0x{imgs[0]:x} is not a traced swapchain image'
    unwaited = [p for p in tr.presents if not p[3]]
    if unwaited:
        return False, f'{len(unwaited)} traced present(s) whose acquire semaphore was never waited (first #{unwaited[0][0]})'
    if not any(p[1] == key and p[2] == sems[0] for p in tr.presents):
        return False, f'no traced present of image {key[1]} acquired with semaphore 0x{sems[0]:x}'
    return True, 'acquire waited'


def cond_use_after_acquire(text, tr):
    if tr is None:
        return False, 'no trace'
    bad = [u for u in tr.uses if not u[5]]
    if bad:
        return False, f'{len(bad)} traced use(s) not ordered after their acquire (first #{bad[0][1]}: {bad[0][6]})'
    m = re.search(rf'presents swapchain image (\d+) \(VkImage ({HX}){NAME} from VkSwapchainKHR ({HX}){NAME}\)', text)
    if m:
        key = (int(m.group(3), 16), int(m.group(1)))
        if any(u[0] == 'present' and u[2] == key for u in tr.uses):
            return True, 'present ordered after its acquire'
        return False, f'no traced present of image {key[1]}'
    m = re.search(rf'from VkCommandBuffer ({HX}){NAME} .*? writes to VkImage ({HX})', text.replace('\n', ' '))
    if m:
        cb, img = int(m.group(1), 16), int(m.group(2), 16)
        if any(u[0] == 'write' and u[3] == cb and u[4] == img for u in tr.uses):
            return True, 'write ordered after its acquire'
        if tr.check_cb_on_image(cb, img):
            return True, 'every submit of the command buffer ordered after the image\'s acquire'
        return False, f'command buffer 0x{cb:x} on image 0x{img:x} is not a checked use'
    return False, 'the message names neither a present nor a command buffer write'


def cond_chain_clean(text, tr):
    if tr is None:
        return False, 'no trace'
    bad = [u for u in tr.uses if not u[5]]
    if bad:
        return False, f'{len(bad)} traced use(s) not ordered after their acquire (first #{bad[0][1]}: {bad[0][6]})'
    return True, 'chain clean'


def cond_write_before_present(text, tr):
    if tr is None:
        return False, 'no trace'
    m = re.search(rf'presents swapchain image (\d+) \(VkImage ({HX}){NAME} from VkSwapchainKHR ({HX}){NAME}\)', text)
    if not m:
        return False, 'the message names no presented swapchain image'
    key = (int(m.group(3), 16), int(m.group(1)))
    mine = [p for p in tr.present_writes if p[1] == key]
    if not mine:
        return False, f'no traced present of image {key[1]}'
    bad = [p for p in mine if not p[2]]
    if bad:
        return False, f'{len(bad)} present(s) of image {key[1]} not ordered after its writes (first #{bad[0][0]}: {bad[0][3]})'
    return True, f'{len(mine)} present(s) of image {key[1]}, each after every write since its acquire'


def overlap_gpu(layer_dir):
    for f in glob.glob(os.path.join(layer_dir, 'layer-*.log')):
        for line in open(f, errors='replace'):
            if 'AFR_DEP_SYNC_TOTAL ' in line and ' wait=gpu ' in line:
                m = re.search(r' overlapped=(\d+)', line)
                if m and int(m.group(1)) > 0:
                    return True, f'overlapped={m.group(1)}'
    return False, 'no device ran the overlapped copy'


CONDITIONS = {'acquire_waited': cond_acquire_waited, 'use_after_acquire': cond_use_after_acquire, 'chain_clean': cond_chain_clean,
              'write_before_present': cond_write_before_present}


def load_exceptions(path):
    out = []
    for line in open(path):
        if not line.strip() or line.startswith('#'):
            continue
        cols = line.rstrip('\n').split('\t')
        if len(cols) < 4:
            raise SystemExit(f'vvl_check: bad line in {path}: {line!r}')
        out.append({'id': cols[0], 'msg': cols[1], 'conds': cols[2].split(','), 'evidence': cols[3]})
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vvl', required=True)
    ap.add_argument('--trace', default='-')
    ap.add_argument('--layer-logs', required=True)
    ap.add_argument('--exceptions', required=True)
    ap.add_argument('--label', default='-')
    ap.add_argument('--unexplained-ids', help='write the IDs of unexplained messages here, one per line')
    ap.add_argument('--expect-fault', help='negative control: these message IDs (comma-separated) must be rejected')
    a = ap.parse_args()
    excs = load_exceptions(a.exceptions)
    if not os.path.exists(a.vvl):
        print(f'VVL_CHECK label={a.label} error=no_validation_output path={a.vvl}')
        return 1
    msgs = parse_vvl(a.vvl)
    tr = Trace(a.trace) if a.trace != '-' and os.path.exists(a.trace) and os.path.getsize(a.trace) > 0 else None
    dp_ok, dp_why = deferred_present(a.layer_logs)
    ov_ok, ov_why = overlap_gpu(a.layer_logs)
    counts = Counter()
    unexplained = Counter()
    for mid, text in msgs:
        cls, why = 'unexplained', 'not in the list'
        for e in (e for e in excs if e['msg'] == mid):
            reasons = []
            ok = True
            for c in e['conds']:
                if c == 'deferred_present':
                    good, r = dp_ok, dp_why
                elif c == 'overlap_gpu':
                    good, r = ov_ok, ov_why
                else:
                    good, r = CONDITIONS[c](text, tr)
                reasons.append(f'{c}:{"ok" if good else r}')
                ok = ok and good
            if ok:
                cls, why = f'exception:{e["id"]}', e['evidence']
                break
            why = '; '.join(reasons)
        counts[(mid, cls, why)] += 1
        if cls == 'unexplained':
            unexplained[mid] += 1
    for (mid, cls, why), n in sorted(counts.items()):
        print(f'VVL_MSG label={a.label} id={mid} n={n} class={cls} why="{why}"')
    if tr is not None:
        for u in (u for u in tr.uses if not u[5]):
            print(f'VVL_CHAIN_FAIL label={a.label} kind={u[0]} at=#{u[1]} image={u[2][1]} cb={"0x%x" % u[3] if u[3] else "-"} why="{u[6]}"')
    if a.unexplained_ids:
        with open(a.unexplained_ids, 'w') as f:
            for mid in sorted(unexplained):
                f.write(mid + '\n')
    n_unw = sum(1 for p in tr.presents if not p[3]) if tr else 0
    n_res = sum(1 for p in tr.presents if p[4]) if tr else 0
    print(f'VVL_CHECK label={a.label} messages={len(msgs)} excepted={len(msgs) - sum(unexplained.values())} '
          f'unexplained={sum(unexplained.values())} trace={"yes" if tr else "no"} '
          f'uses={len(tr.uses) if tr else 0} use_fails={sum(1 for u in tr.uses if not u[5]) if tr else 0} '
          f'presents={len(tr.presents) if tr else 0} acquire_unwaited={n_unw} acquire_resignalled={n_res} '
          f'images={len(tr.img_of) if tr else 0} deferred="{dp_why}"')
    n_fail = sum(1 for u in tr.uses if not u[5]) if tr else 0
    if a.expect_fault:
        want = [w for w in a.expect_fault.split(',') if w]
        rej = sum(unexplained[w] for w in want) + (n_fail if 'VVL_CHAIN_FAIL' in want else 0)
        exc = sum(n for (mid, cls, _), n in counts.items() if cls != 'unexplained')
        verdict = 'absorbed' if exc else 'rejected' if rej else 'absent'
        print(f'VVL_FAULT label={a.label} want={",".join(want)} rejected={rej} excepted={exc} verdict={verdict}')
        return 0 if verdict == 'rejected' else 1
    return 1 if unexplained or n_fail else 0


if __name__ == '__main__':
    sys.exit(main())
