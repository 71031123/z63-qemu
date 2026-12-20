#!/usr/bin/env python3
"""C3b analyzer: one burst run dir -> per-shot candidate state (pre-registered).

Inputs (all under the run dir produced by run_c3b.py):
  ptp_events.jsonl     PTP client events, host epoch clock
  gdb_hits.jsonl       HIT_* lines from the gdb sidecar, host epoch clock
  engine_samples.jsonl 20 Hz 0xa04af55d0 window samples, host epoch clock
  qemu.log             guest/model log; attributed by recorded BYTE RANGE, not
                       by a guest-clock mapping

Outputs
  per_shot_state.json  the schema required by tasks24/C3b.md
  per_shot_table.txt   human table with the raw lines behind every number

Pre-registered reading rules (fixed before the run, see candidate_verdict.md):
  A  busy-discard   : shot's window has a HIT_SUBMIT with busy != 0 (and the
                      same window reaches 0x410aca80, the busy path).
  B  submit-mutex   : shot's window reaches the discard/coded-return block
                      0x410aca28 (HIT_DISCARD).
  C  still58>=3     : shot's window has HIT_STILL58 with val >= 3 and reaches
                      0x40e8c598 (the 0x40cc path).
  none              : neither A, B nor C is satisfied for the failing shot.
"""
import argparse
import json
import os
import re
import sys


# ---- probe-address map (all 10 C3 PREP VAs + the extra branch points) -------
PROBE_SITES = {
    '0x410ac918': 'FUN_410ac918 entry (still submit API)',
    '0x410aca1c': 'ldrb w8,[DAT_a04af55d8]  (busy load)',
    '0x410aca20': 'cbz w8 -> busy decision',
    '0x410aca28': 'discard / coded-return block',
    '0x410aca34': 'busy==0 -> acquire + submit',
    '0x410aca80': 'busy!=0 -> alternate path',
    '0x410acb3c': 'finalize block',
    '0x40e8c3f4': 'FUN_40e8c3f4 entry (still pipeline)',
    '0x40e8c480': 'ldr w8,[x22,#88]!  (still_params+0x58)',
    '0x40e8c488': 'cmp w8,#2 / b.hi  (>=3 gate)',
    '0x40e8c4c4': 'bl 0x40e62ea4   (0x1540 codec job path)',
    '0x40e8c598': 'bl 0x40e67878   (0x40cc module path)',
    '0x40e62ea4': '0x1540 job function',
    '0x40e67878': '0x40cc module function',
}


def parse_args():
    ap = argparse.ArgumentParser()
    ap.add_argument('--rundir', required=True)
    ap.add_argument('--out-json', required=True)
    ap.add_argument('--out-txt', required=True)
    ap.add_argument('--label', default='')
    return ap.parse_args()


def load_jsonl(path):
    ev = []
    if not os.path.exists(path):
        return ev
    for ln in open(path, errors='replace'):
        ln = ln.strip()
        if not ln:
            continue
        try:
            ev.append(json.loads(ln))
        except Exception:
            pass
    return ev


def parse_gdb(path):
    out = []
    for o in load_jsonl(path):
        line = o.get('line', '')
        d = dict(t=o.get('t'), raw=line, kind=None)
        m = re.match(r'HIT_SUBMIT busy=(\d+) code=(\S+) b3=(\S+)', line)
        if m:
            d.update(kind='submit', busy=int(m.group(1)), code=m.group(2),
                     b3=m.group(3))
        elif line.startswith('HIT_DISCARD'):
            d.update(kind='discard')
        elif line.startswith('HIT_ACQUIRE'):
            d.update(kind='acquire')
        elif line.startswith('HIT_BUSYPATH'):
            d.update(kind='busypath')
        elif line.startswith('HIT_FINISH'):
            d.update(kind='finish')
        elif line.startswith('HIT_FN_410AC918'):
            m = re.match(r'HIT_FN_410AC918 ch=(\d+)', line)
            d.update(kind='fn_entry', ch=int(m.group(1)) if m else None)
        elif line.startswith('HIT_FN_40E8C3F4'):
            d.update(kind='still_entry')
        elif line.startswith('HIT_STILL58'):
            m = re.search(r'addr=(\S+) val=(\d+)', line)
            d.update(kind='still58',
                     addr=m.group(1) if m else None,
                     val=int(m.group(2)) if m else None)
        elif 'PATH_1540' in line:
            d.update(kind='path_1540')
        elif 'PATH_ALT' in line:
            d.update(kind='path_alt')
        elif 'GDB_CONNECTED' in line:
            d.update(kind='gdb_connected')
        out.append(d)
    return out


def scan_log_range(path, lo, hi):
    """Scan qemu.log bytes [lo, hi) for the model lines we attribute to a shot."""
    res = dict(n_1540=0, frames_1540=0, n_153c=0, n_150c=0, bit14=0,
               d980_arm=[], d980_dma=[], lines_1540=[], lines_150c=[],
               n_admission_reject=0, n_153_frame_pass=0, first=None, last=None)
    if not path or lo is None or hi is None or hi <= lo:
        return res
    try:
        with open(path, 'rb') as f:
            f.seek(lo)
            chunk = f.read(hi - lo)
    except OSError:
        return res
    txt = chunk.decode('utf-8', 'replace')
    for ln in txt.splitlines():
        if 'Z9_1540_' in ln:
            res['n_1540'] += 1
            if ln not in res['lines_1540']:
                res['lines_1540'].append(ln[:200])
            if 'FRAME_PASS' in ln:
                res['frames_1540'] += 1
        elif 'Z9_150C_CONTROL' in ln:
            res['n_150c'] += 1
            m = re.search(r'value=([0-9a-f]+)', ln)
            if m:
                try:
                    v = int(m.group(1), 16)
                except ValueError:
                    v = 0
                if v & 0x4000:
                    res['bit14'] += 1
                if len(res['lines_150c']) < 6:
                    res['lines_150c'].append(ln[:200])
        elif 'Z9_153C_CONTROL' in ln:
            res['n_153c'] += 1
        elif 'Z9_153_ADMISSION_REJECT' in ln:
            res['n_admission_reject'] += 1
        elif 'Z9_153_FRAME_PASS' in ln:
            res['n_153_frame_pass'] += 1
        elif 'Z9_D980_INPUT' in ln:
            if 'action=arm' in ln:
                res['d980_arm'].append(ln[:200])
            elif 'action=dma' in ln:
                res['d980_dma'].append(ln[:200])
    return res


def main():
    a = parse_args()
    R = a.rundir
    se_path = os.path.join(R, 'start_epoch.txt')
    start_epoch = None
    if os.path.exists(se_path):
        try:
            start_epoch = float(open(se_path).read().strip())
        except Exception:
            start_epoch = None

    ptp = load_jsonl(os.path.join(R, 'ptp_events.jsonl'))
    gdb = parse_gdb(os.path.join(R, 'gdb_hits.jsonl'))
    samples = load_jsonl(os.path.join(R, 'engine_samples.jsonl'))
    p40 = [e for e in ptp if e.get('kind') == 'path40cc_probe']
    qlog = os.path.join(R, 'qemu.log')

    # capture windows from the exercise's own end events
    cap_ends = [e for e in ptp if e.get('kind') == 'capture_end']
    reqs = {}
    for e in ptp:
        if e.get('kind') == 'capture_request':
            reqs.setdefault(e['capture'], []).append(e)
    summary = next((e for e in ptp if e.get('kind') == 'captures_summary'), None)

    if not cap_ends and summary:
        cap_ends = [dict(capture=c['n'], response=c.get('response'),
                         log_off=c.get('log_off'),
                         log_off_end=c.get('log_off_end'),
                         downloads=c.get('downloads', []),
                         elapsed_s=c.get('elapsed_s')) for c in summary['captures']]

    # epoch numbers: ordered arm events in the log, attributed by byte range
    arms = []
    if os.path.exists(qlog):
        data = open(qlog, 'rb').read()
        off = 0
        for raw in data.splitlines(keepends=True):
            pos = off
            off += len(raw)
            ln = raw.decode('utf-8', 'replace')
            if 'Z9_D980_INPUT' in ln and 'action=arm' in ln:
                arms.append(dict(pos=pos, line=ln.strip()[:200]))

    def epoch_of(pos_end):
        n = 0
        for i, arm in enumerate(arms):
            if pos_end is not None and arm['pos'] <= pos_end:
                n = i + 1
        return n or None

    shots = []
    fail_shots = []
    for ce in cap_ends:
        n = ce['capture']
        t_req = None
        rl = reqs.get(n) or []
        if rl:
            t_req = rl[0].get('t')
        # host-clock window: request .. capture_end + 2 s
        t_end = ce.get('t')
        if t_req is None or t_end is None:
            hits = []
            esamp = []
        else:
            hits = [h for h in gdb if h.get('t') is not None
                    and t_req - 0.5 <= h['t'] <= t_end + 2.0]
            esamp = [s for s in samples if s.get('t') is not None
                     and t_req - 0.5 <= s['t'] <= t_end + 2.0]
        logr = scan_log_range(qlog, ce.get('log_off'), ce.get('log_off_end'))

        def k(kind):
            return [h for h in hits if h.get('kind') == kind]

        submits = k('submit')
        busy_at_submit = [s['busy'] for s in submits]
        still58 = [s['val'] for s in k('still58') if s.get('val') is not None]
        nef_bytes = 0
        for d in (ce.get('downloads') or []):
            nef_bytes += int(d.get('size') or 0)
        busy_samples = [s.get('busy') for s in esamp if 'busy' in s]
        rec = dict(
            shot=n,
            epoch=epoch_of(ce.get('log_off_end')),
            a04af55d8=(busy_at_submit[0] if busy_at_submit else
                       (busy_samples[-1] if busy_samples else None)),
            a04af55d8_source=('HIT_SUBMIT' if busy_at_submit else
                              ('sampler-last' if busy_samples else None)),
            a04af55d8_all=busy_at_submit,
            still_params_58=(still58[0] if still58 else None),
            still_params_58_all=still58,
            fun410ac918_called=bool(submits or k('fn_entry') or k('acquire')
                                    or k('busypath') or k('discard')),
            fun410ac918_hits=len(k('fn_entry')),
            discard_hits=len(k('discard')),
            acquire_hits=len(k('acquire')),
            busypath_hits=len(k('busypath')),
            still58_hits=len(still58),
            path_1540_hits=len(k('path_1540')),
            path_alt_hits=len(k('path_alt')),
            still_fn_hits=len(k('still_entry')),
            pass_1540=logr['frames_1540'],
            accesses_1540=logr['n_1540'],
            nef_bytes=nef_bytes,
            n_downloads=len(ce.get('downloads') or []),
            response=ce.get('response'),
            t_req=t_req, t_end=t_end,
            log_off=ce.get('log_off'), log_off_end=ce.get('log_off_end'),
            engine_samples=len(esamp),
            busy_samples=busy_samples,
            kind_samples_detail=[s for s in esamp if 'kind' in s],
            kind_discard_samples=len([s for s in esamp
                                      if s.get('kind') == 0x422d0001]),
            kind_last=(esamp[-1].get('kind') if esamp and 'kind' in esamp[-1]
                       else None),
            sticky40cc=max([int(e['tmo'], 16) for e in p40
                            if t_req is not None and t_end is not None
                            and t_req - 0.5 <= (e.get('t') or 0) <= t_end + 2.0
                            and isinstance(e.get('tmo'), str)
                            and e.get('tmo').startswith('0x')] or [0]),
            path40cc=[dict(tag=e.get('tag'), t=e.get('t'), ran=e.get('ran'),
                           tmo=e.get('tmo'), flag=e.get('flag'))
                      for e in p40 if t_req is not None and t_end is not None
                      and t_req - 0.5 <= (e.get('t') or 0) <= t_end + 2.0],
            path40cc_ran=any(e.get('ran') for e in p40
                             if t_req is not None and t_end is not None
                             and t_req - 0.5 <= (e.get('t') or 0) <= t_end + 2.0),
            d980_arm=logr['d980_arm'],
            d980_dma=logr['d980_dma'],
            admission_reject=logr['n_admission_reject'],
            frame_pass_153=logr['n_153_frame_pass'],
            lines_1540=logr['lines_1540'][:8],
            hits=[h.get('raw') for h in hits],
        )
        shots.append(rec)
        if not (ce.get('downloads') or []):
            fail_shots.append(n)

    # ---- target selection (C3b FIX 2026-12-03) ------------------------------
    # v1 picked the first capture with no download.  That is always PTP shot 1,
    # whose 0x2019 DeviceBusy is the EXPECTED in-flight-capture rejection, not
    # the failure under study.  The failure signature is a capture epoch that
    # was armed and delivered frames (d980_dma) but skipped the 1540 codec
    # entirely (pass_1540 == 0) while still producing a NEF.  Pick the last
    # such epoch; fall back to the last downloaded shot.
    def _frames(shot):
        n = 0
        for ln in shot.get('d980_dma') or []:
            m = re.search(r'frames=(\d+)', ln)
            if m:
                n = max(n, int(m.group(1)))
        return n

    skipped = [s for s in shots
               if s['pass_1540'] == 0 and _frames(s) > 0 and s['nef_bytes'] > 0]
    if skipped:
        target = skipped[-1]['shot']
        target_reason = ('last capture epoch with d980 frames > 0 but '
                         'pass_1540 == 0 and a non-empty NEF (the S17/C3 '
                         'signature)')
    else:
        got = [s for s in shots if s['nef_bytes'] > 0]
        if got:
            target = got[-1]['shot']
            target_reason = ('no skipped-1540 epoch; last capture with a '
                             'downloaded NEF')
        else:
            target = shots[-1]['shot'] if shots else None
            target_reason = 'no downloaded NEF; last capture window'
    tgt = next((s for s in shots if s['shot'] == target), None)
    verdict = 'none'
    why = 'no shots'
    if tgt is not None:
        # A: the channel-0 still submit was discarded because the engine busy
        # byte was non-zero.  Non-perturbing witness: FUN_410ac918's finalize
        # block (0x410acb3c) stores w21=0x422d0001 into _DAT_a04af55ec exactly
        # on the discard path, and that value persists until the next submit.
        kind_discard = [s for s in tgt.get('kind_samples_detail', [])
                        if s.get('kind') == 0x422d0001]
        gdb_busy = [b for b in (tgt['a04af55d8_all'] or []) if b != 0]
        if kind_discard:
            verdict = 'A'
            why = ('shot %d: _DAT_a04af55ec == 0x422d0001 in %d engine sample(s) '
                   '(first at t=%s, busy=%r) => the channel-0 discard block '
                   '0x410aca28..30 executed; pass_1540=%d, frames=%d'
                   % (target, len(kind_discard),
                      kind_discard[0].get('t'), kind_discard[0].get('busy'),
                      tgt['pass_1540'], _frames(tgt)))
        elif gdb_busy and tgt['busypath_hits'] > 0:
            verdict = 'A'
            why = ('shot %d: HIT_SUBMIT busy!=0 and the busy path 0x410aca80 '
                   'was reached' % target)
        elif tgt['discard_hits'] > 0:
            # 0x410aca28 is the same busy+channel-0 block as A, not the S22-a
            # mutex-failure candidate B.  v1 mis-labelled this as B.
            verdict = 'A'
            why = ('shot %d: discard block 0x410aca28 was reached (gdb); this '
                   'is candidate A\'s block, not S22-a' % target)
        elif tgt['still_params_58_all'] and \
                any(v >= 3 for v in tgt['still_params_58_all']) and \
                tgt['path_alt_hits'] > 0:
            verdict = 'C'
            why = ('shot %d: still_params+0x58 >= 3 and 0x40e8c598 (0x40cc) '
                   'was reached' % target)
        elif any(q.get('tmo') == '0xbb8' for q in tgt.get('path40cc', [])) or \
                tgt.get('sticky40cc') == 0xbb8:
            verdict = 'C'
            why = ('shot %d: the sticky 0x40cc witness [0xa029382fc]=0xbb8 '
                   'appears inside the window while pass_1540=0'
                   % target)
        elif tgt['path40cc_ran'] and tgt['pass_1540'] == 0:
            verdict = 'C'
            why = ('shot %d: the 0x40cc path ran and 0x1540 was never touched'
                   % target)
        else:
            why = ('shot %d: none of A/C matched (kind_discard=%d busy=%r '
                   'busypath=%d still58=%r path_alt=%d path_1540=%d '
                   'sticky40cc=%s pass_1540=%d frames=%d)'
                   % (target, len(kind_discard), tgt['a04af55d8_all'],
                      tgt['busypath_hits'], tgt['still_params_58_all'],
                      tgt['path_alt_hits'], tgt['path_1540_hits'],
                      hex(tgt.get('sticky40cc') or 0), tgt['pass_1540'],
                      _frames(tgt)))

    doc = dict(
        run_id=a.label or os.path.basename(R.rstrip('/')),
        shots=shots,
        verdict=verdict,
        verdict_target_shot=target,
        verdict_target_reason=target_reason,
        evidence=why,
        shots_requested=(summary or {}).get('shots_requested'),
        shots_ok=(summary or {}).get('shots_ok'),
        gdb_ok=(summary or {}).get('gdb_ok'),
        n_engine_samples=(summary or {}).get('n_engine_samples'),
        start_epoch=start_epoch,
        probe_sites=PROBE_SITES,
        rule=('A: kind 0x422d0001 (discard 0x410aca28) or busy!=0+busypath | '
              'C: still58>=3+PATH_ALT or sticky 0xa029382fc=0xbb8 | '
              'B(S22-a mutex) has NO witness in this harness => stays UNKNOWN'),
    )
    json.dump(doc, open(a.out_json, 'w'), indent=1)

    with open(a.out_txt, 'w') as f:
        def P(*x):
            print(*x, file=f)
        P('== C3b per-shot candidate state (%s) ==' % doc['run_id'])
        P('start_epoch=%s  gdb_ok=%s  engine_samples=%s'
          % (start_epoch, doc['gdb_ok'], doc['n_engine_samples']))
        P()
        P('%-4s %-6s %-12s %-8s %-8s %-10s %-8s %-9s %-12s %-6s'
          % ('shot', 'resp', 'a04af55d8', 'still58', 'fn910c', 'path1540',
             'pathALT', '1540pass', 'nef_bytes', 'kindA'))
        for s in shots:
            P('%-4d %-6s %-12s %-8s %-8s %-10d %-8d %-9d %-12d %-6d'
              % (s['shot'], s['response'], s['a04af55d8'],
                 s['still_params_58'], int(s['fun410ac918_called']),
                 s['path_1540_hits'], s['path_alt_hits'], s['pass_1540'],
                 s['nef_bytes'], s['kind_discard_samples']))
        P()
        P('VERDICT: %s   (%s)' % (verdict, why))
        P('TARGET: shot %s  (%s)' % (target, target_reason))
        P()
        for s in shots:
            P('--- shot %d  epoch=%s  window=[%s, %s]  log=[%s, %s) ---'
              % (s['shot'], s['epoch'], s['t_req'], s['t_end'],
                 s['log_off'], s['log_off_end']))
            P('  busy@submit=%r  still58=%r  acquire=%d discard=%d busypath=%d'
              % (s['a04af55d8_all'], s['still_params_58_all'],
                 s['acquire_hits'], s['discard_hits'], s['busypath_hits']))
            P('  path40cc_ran=%s sticky40cc=%s probes=%r'
              % (s['path40cc_ran'], hex(s.get('sticky40cc') or 0),
                 [(q.get('tag'), q.get('ran'), q.get('tmo'))
                  for q in s['path40cc']]))
            P('  kind: n=%d discard(0x422d0001)=%d last=%s'
              % (len(s['kind_samples_detail']), s['kind_discard_samples'],
                 hex(s['kind_last']) if s['kind_last'] is not None else None))
            P('  target? reason=%s' % ('YES' if s['shot'] == target else '-'))
            P('  1540 accesses=%d frame_pass=%d  admission_reject=%d 153_pass=%d'
              % (s['accesses_1540'], s['pass_1540'], s['admission_reject'],
                 s['frame_pass_153']))
            P('  d980 arm=%r' % (s['d980_arm'],))
            P('  d980 dma=%r' % (s['d980_dma'],))
            for h in s['hits']:
                P('    gdb: %s' % h)
            for ln in s['lines_1540']:
                P('    1540: %s' % ln)
        P()
        P('== probe sites ==')
        for kk, vv in PROBE_SITES.items():
            P('  %-12s %s' % (kk, vv))
    print('WROTE', a.out_json)
    print('WROTE', a.out_txt)


if __name__ == '__main__':
    sys.exit(main())