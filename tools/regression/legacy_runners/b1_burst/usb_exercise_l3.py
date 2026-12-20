#!/usr/bin/env python3
"""C3b USB/PTP exercise: 3-shot RAW burst + runtime probes for the three
remaining NEF-burst candidates (A busy-discard / B mutex-or-rejected-call /
C still_params+0x58 >= 3).

Inherited from lanes24/C3/scripts/usb_exercise_c3.py (sha256 8a63ae63...);
the PTP flow is unchanged.  Additive differences in this copy:

  1. Breakpoints are **hardware-assisted** (`hbreak` -> gdbstub Z1).  In this
     QEMU the TCG accel implements Z0 and Z1 identically via
     cpu_breakpoint_insert(BP_GDB) (accel/tcg/tcg-accel-ops.c:134-147), so no
     guest memory is ever patched -- the observation cannot alter the code it
     measures.
  2. The gdbserver is started only after the menu plan and the PTP session are
     up (`post_open`), never at boot, so the firmware image is already loaded.
  3. All QMP access goes through a process-wide lock; a 20 Hz sampler of
     0xa04af55d0..0x5ef (busy byte / job-or / last kind) runs alongside.
  4. Each capture records the qemu.log byte offset at request and at end, so
     guest-side log lines (Z9_1540_*, Z9_D980_INPUT) are attributed to a shot
     by byte range, not by an approximate guest-clock mapping.

STATUS: compiled but not yet executed anywhere; this lane's RUN phase is the
first execution and must treat the result as runtime evidence only.
"""
import os
import sys
import time
import json
import socket
import subprocess
import threading
import hashlib
import traceback
import re
from pathlib import Path

PTP_SRC = os.path.join(os.environ.get('Z63_QDIR') or str(Path(__file__).resolve().parents[4]), 'z63-tools')
if PTP_SRC not in sys.path:
    sys.path.insert(0, PTP_SRC)
import ptp  # noqa: E402

CAPS = int(os.environ.get('S13_CAPS', '3'))
ATTEMPTS = int(os.environ.get('S13_ATTEMPTS', '1'))
REOPEN = os.environ.get('S13_REOPEN', '1') == '1'
EXPECT = os.environ.get('S13_EXPECT', 'raw')
WAIT_NEW_S = float(os.environ.get('S13_WAIT_NEW_S', '60'))
MARK = ('stall', '150c', '1508', '15e2', 'nvme', 'usb', 'dwc3', 'capture',
        'initiate', 'shutter', 'setstall', 'ep0', 'endpoint', 'z63_z9lab_miss',
        'unmapped', 'pixel work', 'run bit', 'upload')

ADDR_LVSTATE = 0xA03D8221C   # live-view state: 4 = upload priority, 2 = live view
ADDR_GROUPH  = 0xA03D81618   # CapStCcc event *handle* cell (value 0x6c)
ADDR_LATCH   = 0xA03D816D6   # case 0x98 latch
ADDR_CTX     = 0xA03D81980   # release dispatcher request ctx (16 words)
ADDR_BUSY    = 0xA04AF55D8   # DAT_a04af55d8: still/vf codec engine busy byte
ADDR_KIND    = 0xA04AF55EC   # _DAT_a04af55ec: last submitted job kind
ADDR_JOBOR   = 0xA04AF55DC   # _DAT_a04af55dc: OR of submitted job words
ADDR_WIN     = 0xA04AF55D0   # one 32-byte window covering all three above
# 0x40cc alternate-path trace.  FUN_40e67878 (the branch taken when
# still_params+0x58 >= 3) unconditionally stores 3000 (0xbb8) into
# [0xa2938128 + 0x1d4] at 0x40e678c0 and never clears it, so this word is a
# sticky, non-perturbing witness that the 0x40cc path executed.  The 1540 path
# (FUN_40e62ea4) uses a different base (0xa3d1f938 + channel*0xf0) and does not
# touch it.  Addresses from the disassembly of the two functions.
ADDR_40CC_FLAG = 0xA02938128  # byte set to 1 on entry, cleared on exit
ADDR_40CC_TMO  = 0xA029382FC  # [base+0x1d4] = 3000 (0xbb8) once the path ran
# 1540 path witness.  FUN_40e62ea4(ch, ...) works on
# 0xa3d1f938 + ch*0xf0 and unconditionally stores 1 at +8 and the descriptor
# type at +0x18 on entry.  Reading that block validates that these QMP reads do
# observe firmware stores at all (positive control for the 0x40cc witness).
# C3b FIX (2026-12-03): C3 transcribed this as 0xA3D1F938 (8 hex digits), but
# the firmware assembles it as 0xA03D1F938 (movk #0xa, lsl #32 + #0x3d1, lsl
# #16 + #0xf938). 0xA3D1F938 is below the model's 1 GiB DRAM window at
# 0xA00000000, so an xp there hits z63_unmapped_read -> guest panic rc=3:
# that is exactly how r10 died before any capture. See
# evidence/address_check_r10.txt.
ADDR_1540_BASE = 0xA03D1F938


def jpeg_info(b):
    """Return {w,h,sof} by walking the JPEG marker segments (no dependencies)."""
    if len(b) < 4 or b[0] != 0xFF or b[1] != 0xD8:
        return None
    i = 2
    n = len(b)
    while i + 9 < n:
        if b[i] != 0xFF:
            i += 1
            continue
        m = b[i + 1]
        if m == 0xFF:            # fill byte
            i += 1
            continue
        if m in (0xD8, 0x01) or 0xD0 <= m <= 0xD7:
            i += 2
            continue
        if m == 0xD9:
            break
        if i + 4 > n:
            break
        seglen = (b[i + 2] << 8) | b[i + 3]
        if seglen < 2:
            break
        if m in (0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7,
                 0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF):
            h = (b[i + 5] << 8) | b[i + 6]
            w = (b[i + 7] << 8) | b[i + 8]
            return dict(w=w, h=h, sof='0x%02x' % m)
        i += 2 + seglen
    return None


def pixel_probe(b):
    """Decode to RGB8 and return (pixel_sha256, stats)."""
    try:
        from PIL import Image
        import io
        im = Image.open(io.BytesIO(b))
        rgb = im.convert('RGB')
        digest = hashlib.sha256(rgb.tobytes()).hexdigest()
        small = rgb.resize((64, 64))
        px = list(small.getdata())
        luma = [(r * 299 + g * 587 + bl * 114) // 1000 for r, g, bl in px]
        n = len(luma)
        mean = sum(luma) / float(n)
        var = sum((v - mean) ** 2 for v in luma) / float(n)
        stats = dict(mean=round(mean, 2), min=min(luma), max=max(luma),
                     std=round(var ** 0.5, 2),
                     colors=len(set(px)))
        return digest, stats
    except Exception as e:                  # noqa: BLE001
        return None, dict(error=repr(e))


def _last_hex(s):
    if not s:
        return None
    vals = [t for t in s.replace(',', ' ').split() if t.startswith('0x')]
    return int(vals[-1], 16) if vals else None


def _parse_xp_bytes(s, want=32):
    """Parse QEMU HMP `xp /Nb x` output into `want` bytes.

    The address prefix is dropped per line (split at ':') so a 0x-prefixed
    address can never be mistaken for a data byte.
    """
    if not s:
        return None
    vals = []
    for ln in str(s).splitlines():
        part = ln.split(':', 1)[-1] if ':' in ln else ln
        vals += re.findall(r'0x([0-9a-fA-F]{2})\b', part)
    if len(vals) < want:
        return None
    return bytes(int(v, 16) for v in vals[:want])


def _free_port(preferred):
    for cand in [preferred] + list(range(preferred + 1, preferred + 20)):
        s = socket.socket()
        try:
            s.bind(('0.0.0.0', cand))
            return cand
        except OSError:
            pass
        finally:
            s.close()
    return preferred


def exercise(r):
    R = Path(r.R)
    events = []
    pixel_shas = []

    def rec(_kind, **kw):
        # NOTE: the event-kind parameter is `_kind`, not `kind`, so callers may
        # still pass a *field* called `kind` (engine_state) without colliding.
        e = dict(t=round(time.time(), 3), t_run=round(r.now(), 3), kind=_kind,
                 arm=EXPECT, **kw)
        events.append(e)
        with (R / 'ptp_events.jsonl').open('a') as f:
            f.write(json.dumps(e) + '\n')
        print('PTPEV', json.dumps(e), flush=True)

    def rec_px(capture, handle, b):
        sha, stats = pixel_probe(b)
        if sha:
            pixel_shas.append((capture, handle, sha))
        rec('decoded_pixels', capture=capture, handle=handle,
            pixel_sha256=sha, stats=stats)
        return sha, stats

    def dup_report():
        out = []
        for i in range(len(pixel_shas)):
            for j in range(i + 1, len(pixel_shas)):
                if pixel_shas[i][2] == pixel_shas[j][2]:
                    out.append(dict(a=pixel_shas[i][0], b=pixel_shas[j][0],
                                    sha=pixel_shas[i][2]))
        rec('duplicate_scan', pairs=out, n=len(pixel_shas),
            unique=len(set(s for _c, _h, s in pixel_shas)))
        return out

    # ---- serialise every QMP call: the PTP thread and the sampler share one
    # QMP socket and Qmp.cmd is not re-entrant. --------------------------------
    qlock = threading.RLock()
    raw_hmp = r.qmp.hmp
    raw_qom = r.qmp.qom
    raw_qom_get = r.qmp.qom_get

    def hmp_locked(cmdline):
        with qlock:
            return raw_hmp(cmdline)

    def qom_locked(prop, value):
        with qlock:
            return raw_qom(prop, value)

    def qom_get_locked(path, prop):
        with qlock:
            return raw_qom_get(path, prop)

    r.qmp.hmp = hmp_locked
    r.qmp.qom = qom_locked
    r.qmp.qom_get = qom_get_locked

    stop = threading.Event()

    def monitor():
        off = 0
        with (R / 'phase_log.jsonl').open('w') as out:
            while not stop.wait(0.1):
                try:
                    with open(r.qlog, 'rb') as f:
                        f.seek(off)
                        b = f.read()
                        off = f.tell()
                    for l in b.decode(errors='replace').splitlines():
                        low = l.lower()
                        if any(x in low for x in MARK):
                            out.write(json.dumps(dict(t=round(time.time(), 3),
                                                      line=l)) + '\n')
                            out.flush()
                except Exception as e:      # noqa: BLE001
                    rec('monitor_error', error=repr(e))
                    break

    th = threading.Thread(target=monitor, daemon=True)
    th.start()
    p = None
    gdb_proc = None
    gdb_reader = None
    samp_stop = threading.Event()
    samp_th = None
    n_samples = [0]

    def sampler():
        """20 Hz engine-state window; never raises out of the thread."""
        fh = open(R / 'engine_samples.jsonl', 'w')
        while not samp_stop.is_set():
            try:
                res = r.qmp.hmp('xp /32bx 0x%x' % ADDR_WIN)
                b = _parse_xp_bytes(res, 32)
                t = round(time.time(), 3)
                if b is None:
                    row = dict(t=t, t_run=round(r.now(), 3), error='xp_unparsed',
                               raw=(res or '')[:200])
                else:
                    row = dict(t=t, t_run=round(r.now(), 3),
                               busy=b[8],
                               job_or=int.from_bytes(b[12:16], 'little'),
                               kind=int.from_bytes(b[28:32], 'little'),
                               win=b.hex())
                    n_samples[0] += 1
                fh.write(json.dumps(row) + '\n')
                fh.flush()
            except Exception as e:          # noqa: BLE001
                try:
                    fh.write(json.dumps(dict(t=round(time.time(), 3),
                                             error=repr(e))) + '\n')
                    fh.flush()
                except Exception:
                    pass
                break
            samp_stop.wait(0.05)
        fh.close()

    try:
        def xrawl(tag, addr, n, fmt='wx'):
            try:
                return r.qmp.hmp('xp /%d%s 0x%x' % (n, fmt, addr))
            except Exception as e:      # noqa: BLE001
                rec('xp_error', tag=tag, addr=hex(addr), error=repr(e))
                return None

        def xp(tag, addr, n, fmt='wx'):
            res = xrawl(tag, addr, n, fmt)
            if res is not None:
                rec('xp', tag=tag, addr=hex(addr), raw=res)
            return res

        def snap(tag):
            rec('snapshot', tag=tag)
            lv = _last_hex(xp(tag + '_lvstate', ADDR_LVSTATE, 1, 'wx'))
            hn = _last_hex(xp(tag + '_handle', ADDR_GROUPH, 1, 'wx'))
            busy = _last_hex(xp(tag + '_busy', ADDR_BUSY, 1, 'bx'))
            kind = _last_hex(xp(tag + '_kind', ADDR_KIND, 1, 'wx'))
            jobor = _last_hex(xp(tag + '_jobor', ADDR_JOBOR, 1, 'wx'))
            probe40cc(tag)
            rec('engine_state', tag=tag, busy=busy,
                job_kind=(hex(kind) if kind is not None else None),
                job_or=(hex(jobor) if jobor is not None else None))
            rec('state', tag=tag, lvstate=lv, handle=hn)
            return dict(lvstate=lv, handle=hn, busy=busy,
                        kind=(hex(kind) if kind is not None else None))

        def probe40cc(tag):
            """Sample the sticky 0x40cc-path witness (no guest stop involved).

            Also reads the 0x1540-path base block as a positive control: if the
            firmware stores there, the same QMP read mechanism demonstrably
            sees firmware writes, so a zero 0x40cc witness means "did not run".
            """
            flag = _last_hex(xp(tag + '_p40cc_flag', ADDR_40CC_FLAG, 1, 'bx'))
            tmo = _last_hex(xp(tag + '_p40cc_tmo', ADDR_40CC_TMO, 1, 'wx'))
            raw = xp(tag + '_p1540_base', ADDR_1540_BASE, 32, 'bx')
            b = _parse_xp_bytes(raw, 32)
            w8 = w16 = w24 = None
            if b is not None:
                w8 = int.from_bytes(b[8:12], 'little')
                w16 = int.from_bytes(b[16:20], 'little')
                w24 = int.from_bytes(b[24:28], 'little')
            rec('path40cc_probe', tag=tag, flag=flag,
                tmo=(hex(tmo) if tmo is not None else None),
                tmo_dec=tmo, ran=(tmo == 0xbb8),
                p1540_base=(hex(ADDR_1540_BASE) if b is not None else None),
                p1540_w8=w8, p1540_w16=w16, p1540_w24=w24,
                p1540_seen=(b.hex() if b is not None else None))
            return tmo

        def qt(tag):
            try:
                v = r.qmp.qom_get('/machine', 'usb-tether')
                rec('usb_tether', tag=tag, value=v)
                return v
            except Exception as e:      # noqa: BLE001
                rec('usb_tether_err', tag=tag, error=repr(e))
                return None

        def start_gdb():
            """Start HMP gdbserver, attach gdb-multiarch, arm Z1 breakpoints.

            Returns True when the readiness file appears (all `hbreak`s issued
            and the target resumed).  On any failure the VM is explicitly
            resumed with HMP `cont` so a dead gdb can never wedge the run.
            """
            nonlocal gdb_proc, gdb_reader
            if os.environ.get('C3_GDB', '1') != '1':
                rec('gdbserver_skipped', why='C3_GDB=0')
                return False
            port = _free_port(int(os.environ.get('C3_GDB_PORT', '43124')))
            ready = R / 'gdb_ready'
            if ready.exists():
                ready.unlink()
            gscript = R / 'probe.gdb'
            gset = GDB_TEMPLATE_STILL if os.environ.get('C3_GDB_SET', 'full') == 'still' else GDB_TEMPLATE
            gscript.write_text(gset.replace('__PORT__', str(port))
                               .replace('__READY__', str(ready)))
            hmp_out = None
            try:
                hmp_out = r.qmp.hmp('gdbserver tcp::%d' % port)
                rec('gdbserver_started', port=port, hmp=repr(hmp_out)[:300])
            except Exception as e:                       # noqa: BLE001
                rec('gdbserver_error', error=repr(e))
                return False
            gdbout = open(R / 'gdb_probe.raw', 'w')
            gdb_proc = subprocess.Popen(
                ['stdbuf', '-oL', 'gdb-multiarch', '-batch', '-x', str(gscript)],
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True, bufsize=1, stdin=subprocess.DEVNULL)
            (R / 'gdb_hits.jsonl').write_text('')

            def _reader():
                fh = open(R / 'gdb_hits.jsonl', 'a')
                for line in gdb_proc.stdout:
                    gdbout.write(line)
                    gdbout.flush()
                    line = line.rstrip('\n')
                    if line.startswith(('HIT_', 'GDB_')):
                        fh.write(json.dumps(dict(t=round(time.time(), 3),
                                                 line=line)) + '\n')
                        fh.flush()
                fh.close()

            gdb_reader = threading.Thread(target=_reader, daemon=True)
            gdb_reader.start()
            t_lim = time.monotonic() + float(os.environ.get('C3_GDB_READY_S', '30'))
            while time.monotonic() < t_lim and not ready.exists():
                time.sleep(0.2)
            ok = ready.exists()
            rec('gdb_ready', ok=ok, port=port)
            if not ok:
                try:
                    gdb_proc.terminate()
                except Exception:                        # noqa: BLE001
                    pass
                time.sleep(0.5)
                try:
                    rec('gdb_cont_rescue', raw=repr(r.qmp.hmp('cont'))[:200])
                except Exception as e:                   # noqa: BLE001
                    rec('gdb_cont_rescue_err', error=repr(e))
                return False
            try:
                rec('vm_status_after_arm',
                    raw=repr(r.qmp.hmp('info status'))[:200])
            except Exception as e:                       # noqa: BLE001
                rec('vm_status_err', error=repr(e))
            return True

        rec('arm_declared', expect=EXPECT, caps=CAPS, attempts=ATTEMPTS,
            reopen=REOPEN, wait_new_s=WAIT_NEW_S)
        rec('pre_state')
        qt('pre')
        snap('pre')
        xp('latch_pre', ADDR_LATCH, 1, 'wx')
        xp('ctx_pre', ADDR_CTX, 16, 'wx')

        rec('cable_on')
        r.qmp.qom('usb-cable', True)
        time.sleep(float(os.environ.get('S13_WARM_DELAY', '8')))
        snap('preconnect')
        p = ptp.Ptp(str(R / 'usb.sock'))
        rec('connected', vid=hex(p.vid), pid=hex(p.pid))
        snap('connected')
        qt('connected')
        orig = p.transaction

        def transaction(op, params=(), **kw):
            t = time.time()
            res = orig(op, params, **kw)
            rec('transaction', op=hex(op), params=[hex(x) for x in params],
                response=hex(res[0]), elapsed_s=round(time.time() - t, 4),
                data_bytes=len(res[2]))
            return res

        p.transaction = transaction
        p.open()
        rec('session_open')
        snap('post_open')

        # ---- gdb sidecar: start point chosen by C3_GDB_AFTER_CAP.
        # 0 -> arm right after the PTP session opens (all captures probed).
        # N -> arm only after capture N completes, so earlier captures run
        #      completely unprobed.  Needed because the first full-probe run
        #      showed the breakpoint stops themselves change the outcome.
        gdb_after = int(os.environ.get('C3_GDB_AFTER_CAP', '0'))
        samp_on = os.environ.get('C3_SAMPLER', '1') == '1'
        state = dict(gdb=False, sampler=False)

        def start_sampler_once():
            if not samp_on or state['sampler']:
                return
            state['sampler'] = True
            threading.Thread(target=sampler, daemon=True).start()
            rec('sampler_started', rate_hz=20, addr=hex(ADDR_WIN))

        def ensure_probes(where):
            if state['gdb']:
                return
            state['gdb'] = start_gdb()
            rec('probes_armed', where=where, gdb_ok=state['gdb'])
            start_sampler_once()

        if gdb_after == 0:
            ensure_probes('post_open')
            if not state['gdb']:
                start_sampler_once()
            settle = float(os.environ.get('C3_GDB_SETTLE', '0'))
            if settle > 0:
                # The gdb attach stops the VM for ~80-100 ms while the ten
                # breakpoints are inserted.  Capturing 20 ms after that resume
                # is avoidable, so give the live-view/capture state machine a
                # quiet window first.
                rec('probes_settle', seconds=settle)
                time.sleep(settle)
        else:
            rec('probes_deferred', until_capture=gdb_after)

        def handles():
            c, _, d = p.transaction(0x1007, (0xffffffff, 0, 0))
            if c != 0x2001:
                raise RuntimeError('handles ' + hex(c))
            return ptp.ptp_array(d, 0)[0]

        before = handles()
        rec('handles_before', n=len(before))
        caps = []
        for n in range(1, CAPS + 1):
            if REOPEN and n > 1:
                rec('reopen_begin', capture=n)
                try:
                    p.transaction(0x1003)               # CloseSession
                except Exception as e:                  # noqa: BLE001
                    rec('reopen_close_err', error=repr(e))
                time.sleep(1.0)
                snap('after_close_c%d' % n)
                try:
                    p.open()                            # OpenSession
                except Exception as e:                  # noqa: BLE001
                    rec('reopen_open_err', error=repr(e))
                time.sleep(1.0)
                snap('after_reopen_c%d' % n)
                qt('after_reopen_c%d' % n)
            # L3 Experiment A: optional pre-shot settle.  The sampler keeps
            # running through this wait, so engine_samples records the busy
            # byte during the wait -> we can tell "slow" (busy clears) from
            # "stuck" (busy never clears).
            _wb = float(os.environ.get('S13_WAIT_BUSY0_S', '0'))
            if _wb > 0:
                _t0 = time.time()
                _fb = None
                while time.time() - _t0 < _wb:
                    _rb = r.qmp.hmp('xp /1bx 0x%x' % ADDR_BUSY)
                    _bb = _parse_xp_bytes(_rb, 1)
                    _fb = _bb[0] if _bb is not None else None
                    if _fb == 0:
                        break
                    time.sleep(0.3)
                rec('wait_busy0', capture=n,
                    waited_s=round(time.time() - _t0, 2), final_busy=_fb,
                    timeout=_wb)
            _ew = float(os.environ.get('S13_EXTRA_WAIT_S', '0'))
            if _ew > 0:
                rec('extra_wait', capture=n, seconds=_ew)
                time.sleep(_ew)
            st_before = snap('cap%d_before' % n)
            qt('cap%d_pre' % n)
            log_off = r.log_size()
            code = None
            t_req = time.time()
            resp_s = None
            for attempt in range(1, ATTEMPTS + 1):
                t0 = time.time()
                rec('capture_request', capture=n, attempt=attempt,
                    log_off=log_off)
                snap('cap%d_att%d_pre' % (n, attempt))
                code, _, _ = p.transaction(0x9207, (0xffffffff, 0))
                resp_s = round(time.time() - t0, 4)
                rec('capture_response', capture=n, attempt=attempt,
                    response=hex(code) if code is not None else None,
                    request_to_response_s=resp_s,
                    log_off_at_response=r.log_size())
                snap('cap%d_att%d_post' % (n, attempt))
                if code == 0x2001:
                    break
                time.sleep(2)
            qt('cap%d_post' % n)
            # C3b FIX (2026-12-03): the v1 loop treated *any* new handle as
            # the burst object.  In r04 this stopped the wait on a zero-byte
            # pseudo object (format 0x3001, name 312NZ6_3), so the real NEF
            # that appeared seconds later was never collected.  Only a
            # non-empty NEF (format 0x3000) ends the wait; every other new
            # handle is recorded and then skipped, and `before` is advanced so
            # it cannot be re-processed on the next iteration.
            new = []
            dl = []
            skipped_objects = []
            seen = set(before)
            if code == 0x2001:
                deadline = time.monotonic() + WAIT_NEW_S
                while time.monotonic() < deadline:
                    time.sleep(1)
                    p.transaction(0x90c8)
                    after = handles()
                    for h in after:
                        if h in seen:
                            continue
                        seen.add(h)
                        c2, _, d = p.transaction(0x1008, (h,))
                        if c2 != 0x2001:
                            rec('object_info_fail', capture=n, handle=hex(h),
                                response=hex(c2))
                            continue
                        oi = ptp.object_info(d)
                        rec('object_listed', capture=n, handle=hex(h), info=oi)
                        fmt = int(oi.get('format') or 0)
                        size = int(oi.get('size') or 0)
                        if fmt != 0x3000 or size <= 0:
                            skipped_objects.append(dict(handle=hex(h), info=oi,
                                                        why='not a non-empty NEF'))
                            continue
                        c3, _, d = p.transaction(0x1009, (h,))
                        sha = hashlib.sha256(d).hexdigest()
                        ji = jpeg_info(d)
                        pxsha, pxstats = rec_px(n, hex(h), d)
                        rec('download', capture=n, handle=hex(h),
                            response=hex(c3), size=len(d), sha256=sha,
                            jpeg=ji, info=oi, pixel_sha256=pxsha,
                            pixel_stats=pxstats)
                        if c3 == 0x2001 and len(d) == size:
                            fn = 'usb_capture%d_%s' % (n, oi.get('name') or 'obj')
                            (R / fn).write_bytes(d)
                            dl.append(dict(file=fn, size=len(d), sha256=sha,
                                           jpeg=ji, pixel_sha256=pxsha,
                                           pixel_stats=pxstats, object_info=oi))
                            new.append(h)
                            if os.environ.get('S13_DELETE_OBJ', '0') == '1':
                                try:
                                    _dc, _, _dd = p.transaction(0x100b, (h,))
                                    rec('delete_object', capture=n,
                                        handle=hex(h), response=hex(_dc))
                                except Exception as _e:      # noqa: BLE001
                                    rec('delete_err', capture=n, error=repr(_e))
                        else:
                            rec('download_short', capture=n, handle=hex(h),
                                response=hex(c3), got=len(d), expected=size)
                    if new:
                        before = after
                        break
                    before = after
            qt('cap%d_end' % n)
            probe40cc('cap%d_end' % n)
            elapsed = round(time.time() - t_req, 3)
            rec('capture_end', capture=n, handles=[hex(h) for h in new],
                response=(hex(code) if code is not None else None),
                elapsed_s=elapsed, downloads=dl,
                skipped_objects=skipped_objects,
                log_off=log_off, log_off_end=r.log_size(),
                response_to_first_bytes_s=(round(elapsed - (resp_s or 0), 3)
                                           if dl else None))
            caps.append(dict(n=n,
                             response=(hex(code) if code is not None else None),
                             resp_s=resp_s, elapsed_s=elapsed,
                             new_handles=[hex(h) for h in new],
                             downloads=dl, state_before=st_before,
                             log_off=log_off, log_off_end=r.log_size()))
            if gdb_after and n >= gdb_after:
                ensure_probes('after_capture_%d' % n)
            time.sleep(1)
        dups = dup_report()
        ok = [c for c in caps if c['response'] == '0x2001' and c['downloads']]
        rec('captures_summary', captures=caps, duplicates=dups,
            shots_requested=CAPS, shots_ok=len(ok),
            gdb_ok=state['gdb'], n_engine_samples=n_samples[0],
            pixel_shas=[s for _c, _h, s in pixel_shas])
        rec('arm_verdict',
            all_2001=(len(ok) == CAPS),
            all_decoded=(all(s for _c, _h, s in pixel_shas)
                         and len(pixel_shas) == len(ok)),
            no_duplicates=(len(dups) == 0),
            no_black=(all((c['downloads'] and c['downloads'][0]['pixel_stats']
                           .get('std', 0) > 1.0) for c in ok) if ok else False))

        rec('post_state')
        snap('post')
        xp('latch_post', ADDR_LATCH, 1, 'wx')
        xp('ctx_post', ADDR_CTX, 16, 'wx')
        qt('post')
    except Exception as e:                  # noqa: BLE001
        rec('error', error=repr(e))
        traceback.print_exc()
    finally:
        samp_stop.set()
        if samp_th is not None:
            samp_th.join(3)
        if p is not None:
            try:
                p.close()
            except Exception as e:          # noqa: BLE001
                rec('close_error', error=repr(e))
            try:
                p.u.s.close()
            except Exception:
                pass
        stop.set()
        th.join(5)
        # The gdb sidecar is deliberately left running: the runner quits QEMU
        # right after this function returns, the remote connection closes, and
        # gdb exits on EOF.  Killing it here would leave the guest stopped at a
        # Z1 breakpoint with no owner.


# C3b breakpoint template.
#   * hbreak  => gdbstub Z1 => cpu_breakpoint_insert(BP_GDB) with NO guest
#     memory write (accel/tcg/tcg-accel-ops.c:134-147).  Verified instruction
#     identity for every address is in lanes24/C3/evidence/
#     firmware_image_identity.txt (256-byte SHA flash vs .bi, all MATCH).
#   * only registers are printed; no memory dereference, so a bad pointer can
#     never abort the command list and leave the VM stopped.
GDB_TEMPLATE = r"""set pagination off
set confirm off
set remotetimeout 30
set architecture aarch64
target remote :__PORT__
printf "GDB_CONNECTED\n"
hbreak *0x410ac918
commands
 silent
 printf "HIT_FN_410AC918 ch=%u code=%#lx b3=%#lx\n", (unsigned int)$x0, (unsigned long long)$x21, (unsigned long long)$x22
 continue
end
hbreak *0x410aca20
commands
 silent
 printf "HIT_SUBMIT busy=%u code=%#lx b3=%#lx\n", (unsigned int)$x8 & 0xff, (unsigned long long)$x21, (unsigned long long)$x22
 continue
end
hbreak *0x410aca28
commands
 silent
 printf "HIT_DISCARD busyfield=%#lx code=%#lx\n", (unsigned long long)$x8, (unsigned long long)$x21
 continue
end
hbreak *0x410aca34
commands
 silent
 printf "HIT_ACQUIRE code=%#lx\n", (unsigned long long)$x21
 continue
end
hbreak *0x410aca80
commands
 silent
 printf "HIT_BUSYPATH code=%#lx ctx=%#lx\n", (unsigned long long)$x21, (unsigned long long)$x19
 continue
end
hbreak *0x410acb3c
commands
 silent
 printf "HIT_FINISH b3=%#lx\n", (unsigned long long)$x22
 continue
end
hbreak *0x40e8c3f4
commands
 silent
 printf "HIT_FN_40E8C3F4 x0=%#lx x19=%#lx\n", (unsigned long long)$x0, (unsigned long long)$x19
 continue
end
hbreak *0x40e8c488
commands
 silent
 printf "HIT_STILL58 addr=%#lx val=%u\n", (unsigned long long)$x22, (unsigned int)$x8
 continue
end
hbreak *0x40e8c4c4
commands
 silent
 printf "HIT_PATH_1540\n"
 continue
end
hbreak *0x40e8c598
commands
 silent
 printf "HIT_PATH_ALT_40cc\n"
 continue
end
shell touch __READY__
continue
"""
# Reduced probe set: only the still-pipeline sites.  Used when the submit-site
# breakpoints are shown to perturb the capture (they stop the VM inside the
# 0x9207 handler).  Same Z1 semantics, same "registers only" rule.
GDB_TEMPLATE_STILL = r"""set pagination off
set confirm off
set remotetimeout 30
set architecture aarch64
target remote :__PORT__
printf "GDB_CONNECTED\n"
hbreak *0x40e8c3f4
commands
 silent
 printf "HIT_FN_40E8C3F4 x0=%#lx x19=%#lx\n", (unsigned long long)$x0, (unsigned long long)$x19
 continue
end
hbreak *0x40e8c488
commands
 silent
 printf "HIT_STILL58 addr=%#lx val=%u\n", (unsigned long long)$x22, (unsigned int)$x8
 continue
end
hbreak *0x40e8c4c4
commands
 silent
 printf "HIT_PATH_1540\n"
 continue
end
hbreak *0x40e8c598
commands
 silent
 printf "HIT_PATH_ALT_40cc\n"
 continue
end
shell touch __READY__
continue
"""