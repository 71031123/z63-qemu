#!/usr/bin/env python3
"""DSH-15 run_pb_v2: run_pb.py + cond=playback + 0x150c/QOM evidence + $Q no-modify proof.

继承关系（不重写已验证层）
  * Qmp / frame_body / quick_state / hl_bands / press / plan engine 来自
    `work/20261122-DSH10_回放退出与0009闭环/scripts/run_pb.py`（DSH-10），
    只在必要处扩展，旧 cond（menu/live/change/nonblack/stable）语义一字不改。
  * 新增 `untilsha` / `assertsha` / `menuget` / `probe` 四种步骤，来自
    `work/20261121-WSL菜单导航与黄金路径/scripts/run_shot.py`（用于制备测试卡）。

本轮新增（DSH-15 brief §目标 1 / 交付 1）
  1. `cond=playback`：判「静像真的上屏」，不是「LV 帧变了」。
     判据 = 回放页的**帧区域几何**（与照片内容无关，只由固件排版决定）：
       - x∈[0,286)∪[738,1024) 的未写入区是 Y=0/UV=0 转出来的绿边（gborder）
       - 静像板 x∈[286,738)（452 宽）内部不是绿边（gplate）
       - 两条边界列 x=280 / x=742 各自是绿边（c_left / c_right）
     阈值来自 DSH-10 全部 evidence PNG 的实测分布：回放 0.97/0.12/0.96/0.93，
     LV/菜单 0.00/0.31/0.00/0.00（见 out/pb_hold_and_cond_report.md §2）。
  2. `cond=playback_off`：退出判据。DSH-10 的 `cond=live` 判的是「没有黄色宽条」，
     回放页同样没有，故不能用来判退出；本 cond 要求回放几何消失 + 画面非黑 +
     帧哈希不等于进回放帧。
  3. 日志锚点（按字节偏移取增量，不改 $Q）：
       `Z9_150C_CONTROL ... value=.. latched=.. active=..`（0x150c 控制序列，
       `active=3f5f` 即 DSH-10 的成功签名 `3f00`|`5f`）
       `Z63_SCANOUT: direct input ... YUV 4:2:2 (the still source)` / `NV12 (live view)`
       `Z63_PLAYBACK resize job=` / `Z63_PB1518 transpose job=`（0x1518 回放渲染特征）
       `Z63_MCUKEYS: held:`（按键按下/释放）
  4. `qom-get` 读 `engine150c-state` / `primary-d980-state`（模型自带只读属性），
     收尾落 `model_state.json`。
  5. **`$Q` 零改动证明**：起跑前/收尾后各算一次 `HEAD` + `git diff` + 二进制 sha，
     与登记基线 `BL-20261123-F16-PLAYBACK-E2E` 比对；不一致直接拒跑。

基线：BL-20261123-F16-PLAYBACK-E2E（$Q 只读，HEAD a4c8f87f / diff 3f329dfb / bin fcecd304）。

【2026-11-30 主线实测轮的副本改动（只改参数，判据一字不动）】
  原件：work/20261123-DSH18_主线回放十连回归/scripts/run_dsh18.py
        SHA256 4B9D2CC0CFD320C78FE778C9D573821F75FF3914E27C9D936F0922EB075B830D（未改）
  本副本仅三处改动：
    1) EXPECTED_DIFF_SHA256  040a0a7a… -> 3f329dfb…（因 2026-11-24 `git add -N` 纳入
       pb1518.h/z63m4count.c 后基线 diff 已升版；见 docs/基线登记.md 当前生效节）
    2) BASE  LAB+'/tmp_runs/dsh18' -> LAB+'/run/20261130-MAINLINE-RECHECK'
       （按 AGENTS.md §16.5 一 run 一目录、独立 qmp.sock）
    3) CFREAD 允许用环境变量 Z63_CFREAD 覆盖（本副本放在 WSL 路径，dirname×4 不再是
       工作区根，原相对推导会指到不存在的 $L/tools/cfread.py，导致验卡被静默跳过）。
       不设该变量时行为与原版完全一致。
  判据/阈值/计划引擎/回放几何判据全部原样继承。plan 用 e2e_v9.json（未改）。
配方：keepalive=5、sio-sink=9:8:7 沿用 DSH-10 run_pb.py，但 **`-accel` 已改为
`tcg,thread=multi`**（DSH-18 brief 指定「主线默认多核模式」）。DSH-10/DSH-15 的历史局是
`thread=single`，故这是**预注册的配方偏离**，不是同一配方；multi/single 的混淆见
out/p01_analysis.md §4 的 H2 与 BLOCKED.md DSH18-B5。
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import time

_REPO_ROOT = os.environ.get('Z63_QDIR') or os.path.dirname(
    os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
LAB = os.environ.get('Z63_LAB') or _REPO_ROOT
_ASSETS = os.environ.get('Z63_REG_ASSETS_DIR') or os.path.join(LAB, 'stage-assets')
BASE = os.environ.get('Z63_REG_RUN_ROOT') or os.path.join(LAB, 'run')
FWIN = _ASSETS
Q = _REPO_ROOT
CLASSIFY = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'b1_burst', 'classify_stub.py')
BIOS = os.path.join(_ASSETS, 'bios.bi')
SNOR = os.path.join(_ASSETS, 'snor.bin')
NAND = os.path.join(_ASSETS, 'nand.img')
BARS = os.path.join(_ASSETS, 'bars.raw')
MASTER_CARD = os.environ.get('Z63_MASTER_CARD') or os.path.join(_ASSETS, 'cf.raw')
LOADER = os.environ.get('Z63_LOADER') or os.path.join(_ASSETS, 'loader.bin')
MCU = os.environ.get('Z63_MCU') or os.path.join(_ASSETS, 'mcu.bi')
CFREAD = os.environ.get('Z63_CFREAD') or os.path.join(_REPO_ROOT, 'tools', 'cfread.py')
QEMU = os.environ.get('Z63_QEMU') or os.path.join(Q, 'build', 'qemu-system-aarch64')
BASELINE_QEMU = QEMU
PERF_WRAP = os.environ.get('Z63_PERF_WRAP')   # L3A: optional perf-record wrapper
BASELINE_ID = 'BL-20261123-F16-PLAYBACK-E2E'

# 登记基线指纹（docs/基线登记.md，2026-11-23）
EXPECTED_HEAD = 'a4c8f87f740a670acd41562aeab61029f470648b'
EXPECTED_DIFF_SHA256 = '3f329dfb47dff7f2a0271496cf2ae200c38954a41f8fcd05da33a5acf8aedfe1'
EXPECTED_BINARY_SHA256 = 'fcecd304d3e6d899ba4b92a0f97660ae994f08a0d78b12101c18a5a916929064'

W, H = 1024, 682
FRAME_BYTES = 16 + W * H * 3
HL_RGB = (251, 214, 36)
HL_TOL = (26, 26, 40)
ROW0_CY = 135.0
ROW_PITCH = 82.5
TITLE_ROI = (100, 5, 780, 85)
TAB_XC = 48
TAB_Y0 = 47
TAB_PITCH = 101
TAB_N = 7

# 回放静像板：1024 宽画布上居中 452 宽（firmware 的 RSZ 输出 452x682）
PLATE_X0, PLATE_X1 = 286, 738
GREEN_R_MAX, GREEN_B_MAX, GREEN_G_MIN = 10, 10, 15


def log(*a):
    print(*a, flush=True)


def sha8(b):
    return hashlib.sha256(b).hexdigest()[:8]


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def git_bytes(args):
    return subprocess.run(['git', '-c', 'safe.directory=' + Q, '-C', Q] + args,
                          capture_output=True).stdout


def baseline_fingerprint():
    """$Q 当前指纹：HEAD + 已跟踪改动 diff + 二进制。只读，不写 $Q。"""
    diff = git_bytes(['diff'])
    return dict(head=git_bytes(['rev-parse', 'HEAD']).decode().strip(),
                diff_sha256=hashlib.sha256(diff).hexdigest(),
                binary_sha256=sha256_file(BASELINE_QEMU),
                binary_bytes=os.path.getsize(BASELINE_QEMU))


def check_baseline(fp):
    bad = []
    if fp['head'] != EXPECTED_HEAD:
        bad.append('HEAD %s != %s' % (fp['head'], EXPECTED_HEAD))
    if fp['diff_sha256'] != EXPECTED_DIFF_SHA256:
        bad.append('diff %s != %s' % (fp['diff_sha256'], EXPECTED_DIFF_SHA256))
    if fp['binary_sha256'] != EXPECTED_BINARY_SHA256:
        bad.append('binary %s != %s' % (fp['binary_sha256'], EXPECTED_BINARY_SHA256))
    return bad


def tab_index(buf):
    best, bestv = None, -1e9
    for i in range(TAB_N):
        y = TAB_Y0 + i * TAB_PITCH
        tot = 0
        n = 0
        for yy in range(max(0, y - 34), min(H, y + 35), 4):
            for xx in range(14, 86, 4):
                o = 16 + (yy * W + xx) * 3
                r = buf[o]
                g = buf[o + 1]
                b = buf[o + 2]
                tot += max(r, g, b) - min(r, g, b)
                n += 1
        sat = tot / float(n)
        if sat > bestv:
            bestv, best = sat, i
    return best if bestv > 25 else None


def frame_body(path):
    with open(path, 'rb') as f:
        data = f.read()
    if len(data) != FRAME_BYTES or data[:2] != b'P6':
        raise ValueError('bad ppm %s (%d bytes)' % (path, len(data)))
    return data


def crop_bytes(buf, box):
    x0, y0, x1, y1 = box
    out = bytearray()
    for y in range(y0, y1):
        o = 16 + (y * W + x0) * 3
        out += buf[o:o + (x1 - x0) * 3]
    return bytes(out)


def hl_bands(buf, step_y=3, step_x=6, need=50):
    bands, cur = [], None
    for y in range(80, H, step_y):
        o = 16 + (y * W) * 3
        n = 0
        xmin = None
        xmax = None
        for x in range(30, 1010, step_x):
            i = o + x * 3
            r, g, b = buf[i], buf[i + 1], buf[i + 2]
            if (abs(r - HL_RGB[0]) <= HL_TOL[0]
                    and abs(g - HL_RGB[1]) <= HL_TOL[1]
                    and abs(b - HL_RGB[2]) <= HL_TOL[2]):
                n += 1
                if xmin is None:
                    xmin = x
                xmax = x
        if n >= need:
            if cur is None:
                cur = [y, y, xmin, xmax]
            else:
                cur[1] = y
                cur[2] = min(cur[2], xmin)
                cur[3] = max(cur[3], xmax)
        elif cur is not None:
            bands.append(tuple(cur))
            cur = None
    if cur is not None:
        bands.append(tuple(cur))
    return bands


def quick_state(buf):
    bands = hl_bands(buf)
    wide = max(bands, key=lambda t: t[3] - t[2]) if bands else None
    row = None
    if wide:
        cy = (wide[0] + wide[1]) / 2.0
        row = int(round((cy - ROW0_CY) / ROW_PITCH))
    return dict(full_sha8=sha8(buf), hl=list(wide) if wide else None, row=row,
                title=sha8(crop_bytes(buf, TITLE_ROI)), tab=tab_index(buf))


def _is_green(buf, x, y):
    o = 16 + (y * W + x) * 3
    return (buf[o] < GREEN_R_MAX and buf[o + 2] < GREEN_B_MAX
            and buf[o + 1] > GREEN_G_MIN)


def still_plate(buf, step_y=4):
    """回放页几何判据（与照片内容无关）。

    绿边 = 固件没写过的 Y=0/UV=0 区域，转成 RGB 是 (0,G,0)（G 随行渐变）。
    照片本身可以是任何内容；只有 452 宽板以外的 286px 两条边是固定绿边。
    """
    ys = list(range(0, H, step_y))
    bx = list(range(0, PLATE_X0, 8)) + list(range(PLATE_X1, W, 8))
    tot = hit = 0
    for x in bx:
        for y in ys:
            if _is_green(buf, x, y):
                hit += 1
            tot += 1
    gborder = hit / float(tot) if tot else 0.0
    tot2 = hit2 = 0
    for x in range(PLATE_X0 + 14, PLATE_X1 - 14, 8):
        for y in ys:
            if _is_green(buf, x, y):
                hit2 += 1
            tot2 += 1
    gplate = hit2 / float(tot2) if tot2 else 1.0

    def col_green(x):
        n = t = 0
        for y in ys:
            if _is_green(buf, x, y):
                n += 1
            t += 1
        return n / float(t) if t else 0.0

    c_left = col_green(PLATE_X0 - 6)     # x=280
    c_right = col_green(PLATE_X1 + 4)    # x=742
    ok = (gborder >= 0.60 and gplate <= 0.35
          and c_left >= 0.50 and c_right >= 0.50)
    return dict(playback=bool(ok), gborder=round(gborder, 3),
                gplate=round(gplate, 3), c_left=round(c_left, 3),
                c_right=round(c_right, 3))


def photo_plate(buf, step_x=4, step_y=4):
    """DSH-18 新增判据（**不替代 cond=playback，也不改它的阈值**）。

    brief 的验收原文是「画面必须呈现真实照片（而非纯绿/纯黑）」。`cond=playback`
    判的是「两侧未写入区是绿边」，而现拍照片这条路径上固件把背景清成了黑(0,0,0)，
    绿边不存在（见 out/p01_analysis.md），所以该判据在本场景恒为 false。
    本函数改用**与背景填充色无关**的三条：
      C1 背景横向均匀：两侧 286px 内每列 luma 的列间标准差 <= BORDER_STD_MAX
         （绿底/黑底都满足；取景全幅时两侧是彩条内容，标准差很大 -> 不满足）
      C2 静像板边界是陡阶：x≈286 与 x≈738 两侧的列均值差 >= STEP_MIN
      C3 板内有真实照片：板内 luma 标准差 >= PLATE_STD_MIN、4bit 量化色数
         >= PLATE_COLORS_MIN、且纯绿占比 <= PLATE_GREEN_MAX、纯黑占比 <= PLATE_BLACK_MAX
     C3 直接否掉「纯绿」「纯黑」「中间一块灰板」三种人为构造图。
    """
    ys = list(range(8, 560, step_y))
    cols = list(range(0, W, step_x))

    def col_mean(x):
        s = 0
        for y in ys:
            o = 16 + (y * W + x) * 3
            s += (buf[o] * 299 + buf[o + 1] * 587 + buf[o + 2] * 114) // 1000
        return s / float(len(ys))

    cm = {x: col_mean(x) for x in cols}

    def region_mean(x0, x1):
        v = [cm[x] for x in cols if x0 <= x < x1]
        return sum(v) / float(len(v)) if v else 0.0

    border = [cm[x] for x in cols if x < 270 or x >= 752]
    bmean = sum(border) / float(len(border)) if border else 0.0
    bvar = sum((v - bmean) ** 2 for v in border) / float(len(border)) if border else 0.0
    border_std = bvar ** 0.5

    step_l = abs(region_mean(296, 308) - region_mean(272, 284))
    step_r = abs(region_mean(728, 740) - region_mean(752, 764))

    # C3：板内内容
    n = 0
    ss = 0.0
    sq = 0.0
    colors = set()
    ngreen = nblack = 0
    for x in range(PLATE_X0 + 14, PLATE_X1 - 14, step_x):
        for y in ys:
            o = 16 + (y * W + x) * 3
            r, g, b = buf[o], buf[o + 1], buf[o + 2]
            v = (r * 299 + g * 587 + b * 114) // 1000
            ss += v
            sq += v * v
            n += 1
            colors.add((r >> 4) << 8 | (g >> 4) << 4 | (b >> 4))
            if r < GREEN_R_MAX and b < GREEN_B_MAX and g > GREEN_G_MIN:
                ngreen += 1
            if r < 10 and g < 10 and b < 10:
                nblack += 1
    pmean = ss / n if n else 0.0
    pstd = max(0.0, sq / n - pmean * pmean) ** 0.5 if n else 0.0
    gfrac = ngreen / float(n) if n else 1.0
    bfrac = nblack / float(n) if n else 1.0

    ok = (border_std <= 6.0 and step_l >= 20.0 and step_r >= 20.0
          and pstd >= 25.0 and len(colors) >= 40
          and gfrac <= 0.60 and bfrac <= 0.60)
    return dict(photo=bool(ok), border_std=round(border_std, 2),
                border_mean=round(bmean, 1), plate_mean=round(pmean, 1),
                step_l=round(step_l, 1), step_r=round(step_r, 1),
                plate_std=round(pstd, 1), colors=len(colors),
                green_frac=round(gfrac, 3), black_frac=round(bfrac, 3))


def frame_mean(buf, stride=997):
    n = 0
    s = 0
    for i in range(16, len(buf), stride):
        s += buf[i]
        n += 1
    return s / n if n else 0.0


def ppm_to_png(src, dst):
    try:
        from PIL import Image
        Image.open(src).save(dst)
        return True
    except Exception as e:                    # noqa: BLE001
        log('PNG_FAIL %s %r' % (dst, e))
        return False


class Qmp:
    def __init__(self, path, timeout=25.0):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.settimeout(timeout)
        self.s.connect(path)
        self.buf = b''
        self.events = []
        self.last_error = None
        self._line()
        self.cmd({'execute': 'qmp_capabilities'})

    def _line(self):
        while b'\n' not in self.buf:
            c = self.s.recv(65536)
            if not c:
                raise RuntimeError('qmp closed')
            self.buf += c
        line, _, self.buf = self.buf.partition(b'\n')
        return json.loads(line.decode('utf-8', 'replace'))

    def cmd(self, obj):
        self.s.sendall((json.dumps(obj) + '\n').encode())
        while True:
            rep = self._line()
            if 'return' in rep or 'error' in rep:
                self.last_error = rep.get('error')
                return rep.get('return')
            self.events.append(rep)

    def take_events(self):
        self.cmd({'execute': 'query-status'})
        e, self.events = self.events, []
        return e

    def qom(self, prop, value):
        return self.cmd({'execute': 'qom-set',
                         'arguments': {'path': '/machine',
                                       'property': prop,
                                       'value': value}})

    def qom_get(self, path, prop):
        return self.cmd({'execute': 'qom-get',
                         'arguments': {'path': path, 'property': prop}})

    def hmp(self, cmdline):
        return self.cmd({'execute': 'human-monitor-command',
                         'arguments': {'command-line': cmdline}})

    def close(self):
        try:
            self.s.close()
        except Exception:                   # noqa: BLE001
            pass


class Runner:
    def __init__(self, a):
        self.a = a
        self.rid = a.run_id
        self.R = os.path.join(BASE, self.rid)
        self.scr = os.path.join(self.R, 'screens')
        self.frame = os.path.join(self.R, 'frame.ppm')
        self.qlog = os.path.join(self.R, 'qemu.log')
        self.t0 = 0.0
        self.qmp = None
        self.proc = None
        self.meta = []
        self.actions = []
        self.events = []
        self.notes = []
        self.waits = []
        self.probes = []
        self.first_ui_at = None
        self.state_by_tag = {}
        self.flags = set()
        self.fp_pre = None
        self.fp_post = None

    # ---------------- setup ----------------
    def prepare(self):
        if os.path.exists(self.R) and os.listdir(self.R):
            raise SystemExit('run dir exists and is not empty: %s' % self.R)
        os.makedirs(self.scr, exist_ok=True)
        for src, dst in ((SNOR, 'snor_user.bin'), (NAND, 'nand.img')):
            subprocess.run(['cp', '--sparse=always', src,
                            os.path.join(self.R, dst)], check=True)
        card = os.path.join(self.R, 'cf.raw')
        if self.a.card == 'blank':
            subprocess.run(['truncate', '-s', '8G', card], check=True)
        elif self.a.card == 'master':
            if not os.path.isfile(MASTER_CARD):
                raise SystemExit('母卡不存在：%s' % MASTER_CARD)
            subprocess.run(['cp', '--sparse=always', MASTER_CARD, card], check=True)
        elif self.a.card == 'file':
            if not self.a.card_file or not os.path.isfile(self.a.card_file):
                raise SystemExit('--card-file 不存在：%r' % (self.a.card_file,))
            subprocess.run(['cp', '--sparse=always', self.a.card_file, card],
                           check=True)
        elif self.a.card == 'none':
            pass
        else:
            raise SystemExit('未知 --card %r' % self.a.card)
        with open(os.path.join(self.R, 'inputs.sha256'), 'w') as f:
            for p in (SNOR, BIOS, BARS, QEMU, CLASSIFY):
                f.write(subprocess.run(['sha256sum', p], capture_output=True,
                                       text=True).stdout)
            if os.path.isfile(card):
                f.write(subprocess.run(['sha256sum', card], capture_output=True,
                                       text=True).stdout)

    def machine(self):
        R = self.R
        parts = ['nikon-z63',
                 'loader=%s' % LOADER,
                 'snor-user=%s/snor_user.bin' % R,
                 'nand=%s/nand.img' % R,
                 'mcu-image=%s' % MCU,
                 'mcu-f1r3-keepalive=%d' % self.a.keepalive,
                 'toplcd-live=%s/top.bin' % R,
                 'z9-capture=on',
                 'z9-capture-raw=%s' % BARS,
                 'gfx-skip-unmodelled=on', 'sio-sink=%s' % self.a.sio_sink,
                 'cfexpress=%s' % self.a.cfexpress,
                 'scanout-dump=%s/frame.ppm' % R, 'usbip=%s/usb.sock' % R, 'usb-cable=off']
        return ','.join(parts)

    def start(self):
        with open(os.path.join(self.R, 'loadavg_pre.txt'), 'w') as f:
            f.write(open('/proc/loadavg').read())
        self.t0 = time.time()
        with open(os.path.join(self.R, 'start_epoch.txt'), 'w') as f:
            f.write('%.3f\n' % self.t0)
        with open(os.path.join(self.R, 'run.meta'), 'w') as f:
            f.write('baseline_id=%s run=%s plan=%s keepalive=%s card=%s '
                    'cfexpress=%s max_wait=%s press_at=%s exit_hold=%s '
                    'accel_thread=%s note=%s\n'
                    % (BASELINE_ID, self.rid, self.a.plan, self.a.keepalive,
                       self.a.card, self.a.cfexpress, self.a.max_wait,
                       self.a.press_at, self.a.exit_hold,
                       self.a.accel_thread, self.a.note))
        cmd = [QEMU, '-name', 'z63', '-machine', self.machine(),
               '-accel', 'tcg,thread=%s' % self.a.accel_thread,
               '-cpu', 'cortex-a53', '-smp', '4,maxcpus=5', '-bios', BIOS,
               '-serial', 'file:%s/serial.log' % self.R,
               '-monitor', 'none', '-display', 'none',
               '-qmp', 'unix:%s/qmp.sock,server=on,wait=off' % self.R]
        if self.a.card != 'none':
            cmd += ['-drive', 'if=none,id=cf,file=%s/cf.raw,format=raw' % self.R,
                    '-device', 'nvme,drive=cf,serial=Z63CF0001,bus=dw-pcie,addr=0']
        cmd += ['-action', 'shutdown=poweroff']
        for pl in self.a.plugin or []:
            cmd += ['-plugin', pl]
        if self.a.trace:
            for i, pat in enumerate(self.a.trace.split(',')):
                pat = pat.strip()
                if not pat:
                    continue
                cmd += ['-trace', 'enable=%s,file=%s/trace_%02d.log'
                        % (pat, self.R, i)]
        # L3A: QEMU is exec'd by the perf wrapper, so the PID we know from
        # Popen is perf's. QEMU writes its own PID via -pidfile.
        cmd += ['-pidfile', os.path.join(self.R, 'qemu.pid')]
        if PERF_WRAP:
            cmd = [PERF_WRAP] + cmd
        with open(os.path.join(self.R, 'cmdline.txt'), 'w') as f:
            f.write(' '.join(cmd) + '\n')
        self.proc = subprocess.Popen(cmd, cwd=self.R,
                                     stdout=open(self.qlog, 'w'),
                                     stderr=subprocess.STDOUT)
        with open(os.path.join(self.R, 'perf.pid'), 'w') as f:
            f.write('%d\n' % self.proc.pid)
        with open(os.path.join(self.R, 'perf_clock_start.txt'), 'w') as f:
            f.write('%.6f\n' % time.clock_gettime(time.CLOCK_MONOTONIC))
        sock = os.path.join(self.R, 'qmp.sock')
        for _ in range(120):
            if os.path.exists(sock):
                break
            if self.proc.poll() is not None:
                try:
                    tail = open(self.qlog, errors='replace').read()[-800:]
                except OSError:
                    tail = '(no log)'
                raise RuntimeError('QEMU 提前退出 rc=%s\n%s'
                                   % (self.proc.returncode, tail))
            time.sleep(0.5)
        self.qmp = Qmp(sock)

    # ---------------- log helpers ----------------
    def log_size(self):
        try:
            return os.path.getsize(self.qlog)
        except OSError:
            return 0

    def log_since(self, off):
        try:
            with open(self.qlog, 'rb') as f:
                f.seek(max(0, off))
                return f.read().decode('utf-8', 'replace')
        except OSError:
            return ''

    def log_before(self, off, window=262144):
        try:
            with open(self.qlog, 'rb') as f:
                start = max(0, off - window)
                f.seek(start)
                return f.read(off - start).decode('utf-8', 'replace')
        except OSError:
            return ''

    # ---------------- frame helpers ----------------
    def now(self):
        return time.time() - self.t0

    def frame_ready(self):
        try:
            return (os.path.exists(self.frame)
                    and os.path.getsize(self.frame) == FRAME_BYTES)
        except OSError:
            return False

    def read_frame(self):
        for _ in range(6):
            try:
                return frame_body(self.frame)
            except (OSError, ValueError):
                time.sleep(0.05)
        return None

    def live(self):
        buf = self.read_frame()
        return quick_state(buf) if buf else None

    def note_events(self):
        for e in self.qmp.take_events():
            ev = e.get('event', '?')
            self.events.append(dict(event=ev, t=round(self.now(), 2)))
            log('EVENT t=%.2f %s' % (self.now(), ev))

    def wait_ui(self, deadline_s):
        while self.now() < deadline_s:
            if not self.frame_ready():
                time.sleep(0.3)
                continue
            buf = self.read_frame()
            if buf is None:
                continue
            mean = frame_mean(buf)
            log('SAMPLE t=%-3d mean=%.1f' % (int(self.now()), mean))
            if mean > 20:
                self.first_ui_at = int(self.now())
                log('UI_UP t=%ds mean=%.1f' % (self.first_ui_at, mean))
                while self.a.press_at and self.now() < self.a.press_at:
                    time.sleep(0.2)
                return True
            time.sleep(0.4)
        return False

    def shot(self, tag):
        dst = os.path.join(self.scr, tag + '.ppm')
        shutil.copyfile(self.frame, dst)
        buf = frame_body(dst)
        m = quick_state(buf)
        m['t'] = round(self.now(), 2)
        m['tag'] = tag
        m['mean'] = round(frame_mean(buf), 1)
        m['plate'] = still_plate(buf)
        self.meta.append(m)
        self.state_by_tag[tag] = m
        p = m['plate']
        log('SHOT %-22s t=%-6.2f row=%-4s tab=%-4s mean=%-6.1f full=%s '
            'pb=%d gb=%.2f gp=%.2f'
            % (tag, m['t'], m['row'], m['tab'], m['mean'], m['full_sha8'],
               1 if p['playback'] else 0, p['gborder'], p['gplate']))
        return m

    def eval_cond(self, cond, buf, st, ref, same):
        if cond == 'menu':
            return bool(st['hl']) and (st['hl'][3] - st['hl'][2]) > 700, None
        if cond == 'live':
            return not (bool(st['hl']) and (st['hl'][3] - st['hl'][2]) > 700), None
        if cond == 'change':
            return (st['full_sha8'] != ref), None
        if cond == 'nonblack':
            return st['mean'] > 20, None
        if cond == 'stable':
            return same >= 12, None
        if cond in ('playback', 'playback_off'):
            p = still_plate(buf)
            if cond == 'playback':
                return p['playback'], p
            return (not p['playback']) and st['mean'] > 20 and st['full_sha8'] != ref, p
        if cond in ('photo_plate', 'photo_plate_off'):
            p = photo_plate(buf)
            if cond == 'photo_plate':
                return p['photo'], p
            return (not p['photo']) and st['mean'] > 20 and st['full_sha8'] != ref, p
        raise SystemExit('unknown cond %r' % cond)

    def wait_cond(self, cond, timeout, what, ref=None):
        t_start = self.now()
        end = t_start + timeout
        last = None
        last_sha = None
        same = 0
        plate = None
        while self.now() < end:
            time.sleep(0.12)
            buf = self.read_frame()
            if buf is None:
                continue
            last = quick_state(buf)
            last['mean'] = frame_mean(buf)
            if last['full_sha8'] == last_sha:
                same += 1
            else:
                same = 0
                last_sha = last['full_sha8']
            ok, plate = self.eval_cond(cond, buf, last, ref, same)
            if ok:
                hit = self.now()
                log('WAIT %-22s hit t=%.2f (cond=%s%s)'
                    % (what, hit, cond, '' if not plate else ' ' + json.dumps(plate)))
                self.waits.append(dict(tag=what, cond=cond, ok=True,
                                       t_start=round(t_start, 2),
                                       t_hit=round(hit, 2),
                                       latency_s=round(hit - t_start, 2),
                                       sha8=last['full_sha8'], plate=plate))
                return True, last
        if last is None:
            last = self.live()
        hit = self.now()
        log('WAIT %-22s TIMEOUT t=%.2f (cond=%s%s)'
            % (what, hit, cond, '' if not plate else ' ' + json.dumps(plate)))
        self.waits.append(dict(tag=what, cond=cond, ok=False,
                               t_start=round(t_start, 2),
                               t_hit=round(hit, 2),
                               latency_s=round(hit - t_start, 2),
                               sha8=last['full_sha8'] if last else None,
                               plate=plate))
        if same >= 12:
            self.notes.append('content_frozen(%s)' % what)
        return False, last

    def probe(self, cond, tag):
        buf = self.read_frame()
        if buf is None:
            self.notes.append('probe_no_frame(%s)' % tag)
            return None
        st = quick_state(buf)
        st['mean'] = round(frame_mean(buf), 1)
        p = still_plate(buf)
        ok = None
        if cond in ('playback', 'playback_off'):
            ok = p['playback'] if cond == 'playback' else (not p['playback'])
        if cond in ('photo_plate', 'photo_plate_off'):
            p2 = photo_plate(buf)
            ok = p2['photo'] if cond == 'photo_plate' else (not p2['photo'])
            rec = dict(tag=tag, cond=cond, t=round(self.now(), 2), ok=ok,
                       sha8=st['full_sha8'], mean=st['mean'], plate=p2)
            self.probes.append(rec)
            log('PROBE %-20s cond=%-12s ok=%-5s sha=%s %s'
                % (tag, cond, ok, st['full_sha8'], json.dumps(p2)))
            return rec
        rec = dict(tag=tag, cond=cond, t=round(self.now(), 2), ok=ok,
                   sha8=st['full_sha8'], mean=st['mean'], plate=p)
        self.probes.append(rec)
        log('PROBE %-20s cond=%-12s ok=%-5s sha=%s %s'
            % (tag, cond, ok, st['full_sha8'], json.dumps(p)))
        return rec

    def wait_stable(self, stable_n=10, timeout=6.0):
        """等到帧哈希连续 stable_n 次不变（0.12 s 轮询 ≈ 1.2 s 静止）。

        菜单列表有平滑滚动动画，且在动画中途抓帧会得到一次性哈希——这是 p01/p02
        同一逻辑位置却哈希不同的根因（见 out/p03_analysis.md）。
        """
        end = self.now() + timeout
        last, same = None, 0
        while self.now() < end:
            time.sleep(0.12)
            buf = self.read_frame()
            if buf is None:
                continue
            h = sha8(buf)
            if h == last:
                same += 1
            else:
                last, same = h, 0
            if same >= stable_n:
                return last
        return last

    def crawl(self, targets, tag, key='down', max_press=40, stable_n=10,
              hold=0.12, stable_timeout=6.0, step_gap=0.05, max_lost=5):
        """闭环导航：只在**稳定帧**上比对目标哈希；按键没生效就重按。

        `untilsha` 的两个缺陷（本场景实测）：① 目标哈希可能在滚动动画中途被采到；
        ② 菜单会丢键（p03 的 dn_07==dn_08、dn_16==dn_17），按 N 次不等于走 N 格。
        """
        targets = [t.lower() for t in targets]
        cur = self.wait_stable(stable_n, stable_timeout)
        log('CRAWL %-18s start=%s want=%s' % (tag, cur, ','.join(targets)))
        presses = lost = consec_lost = 0
        if cur in targets:
            self.shot('sha_%s_ok' % tag)
            return True
        while presses < max_press:
            self.qmp.qom('mcu-keys', key)
            time.sleep(hold)
            self.qmp.qom('mcu-keys', '')
            time.sleep(step_gap)
            calls = self.qmp.last_error
            presses += 1
            new = self.wait_stable(stable_n, stable_timeout)
            if new is None:
                self.notes.append('crawl_no_frame(%s)' % tag)
                break
            if new == cur:
                lost += 1
                consec_lost += 1
                self.notes.append('press_lost(%s#%d)' % (tag, presses))
                log('CRAWL %-18s press %02d LOST  (still %s, err=%s)'
                    % (tag, presses, cur, calls))
                if consec_lost >= max_lost:
                    self.notes.append('crawl_lost_x%d(%s)' % (consec_lost, tag))
                    break
                continue
            consec_lost = 0
            cur = new
            log('CRAWL %-18s press %02d -> %s' % (tag, presses, cur))
            if cur in targets:
                self.shot('sha_%s_ok' % tag)
                log('CRAWL %-18s HIT after %d press(es), %d lost'
                    % (tag, presses, lost))
                return True
        m = self.shot('sha_%s_fail' % tag)
        self.notes.append('crawl_failed(%s->%s,lost=%d)' % (tag, m['full_sha8'], lost))
        log('CRAWL %-18s FAIL after %d press(es), %d lost, at %s'
            % (tag, presses, lost, m['full_sha8']))
        return False

    def advance_probe(self, n, target, tag, extra=2, stable_n=6, timeout=5.0,
                      hold=0.15, back='left'):
        """先按确定格数走 n 格，再最多 extra 次「OK 验 oracle / left 退回 / 再走一格」。

        为什么不是纯位置：入口偏移会漂（p06 d1 / r01 c1 / p08 另一变体），
        所以主力用实测确定性最高的入口（pencil_top -> advance 2 -> 3580479d），
        从该入口第 6 格是 d6（p11 已证：第 5 格 OK 得到 d5 选项页 95925b0f，
        left 退回再走一格 OK 得到 d6 选项页 e8f6ec19）。
        兜底只做 2 次，避免 p12 那种「反复 left 越陷越深」。
        """
        self.advance(n, '%s_pre%d' % (tag, n), key='down',
                     stable_n=stable_n, timeout=timeout)
        for j in range(extra + 1):
            if j:
                self.advance(1, '%s_adv%d' % (tag, j), key='down',
                             stable_n=stable_n, timeout=timeout)
            self.qmp.qom('mcu-keys', 'ok')
            time.sleep(hold)
            self.qmp.qom('mcu-keys', '')
            time.sleep(0.30)
            h = self.wait_stable(stable_n, timeout)
            log('PROBE  %-16s n=%d+j%d -> %s%s'
                % (tag, n, j, h, '  <== HIT' if h == target else ''))
            if h == target:
                self.shot('probe_%s_hit' % tag)
                self.notes.append('probe_hit:%s:n=%d+j%d' % (tag, n, j))
                return True
            if j < extra:
                self.qmp.qom('mcu-keys', back)
                time.sleep(hold)
                self.qmp.qom('mcu-keys', '')
                log('PROBE  %-16s back j%d -> %s'
                    % (tag, j, self.wait_stable(stable_n, timeout)))
        self.notes.append('probe_miss:%s:n=%d' % (tag, n))
        self.shot('probe_%s_miss' % tag)
        return False

    def seek_option(self, target, tag, max_probe=14, stable_n=6, timeout=5.0,
                    hold=0.15, back='left'):
        """用「选项页哈希」当 oracle 逐格试探，命中 target 即停在该选项页。

        为什么不能按位置/哈希导航：
          * 进入长列表的滚动偏移跨局漂移（p06 进 d1、r01/p09/p11 进 c1）；
          * 高亮带与列表内容在滚动中会**差一行**（p11 `row6` 画面显示 d5，
            但它的 OK 得到的是 d6 的选项页 e8f6ec19）；
          * 按键会丢（p03 2/20、p04 7/56）。
        唯一可信的是「按 OK 之后落到哪一页」——d6 快门类型的选项页
        （自动/机械快门/电子前帘快门/电子快门）稳态哈希 = e8f6ec19。
        试探失败的页用 `left` 退回（p11 已验证可退、且光标留在原行）。
        """
        log('SEEK   %-16s target=%s max=%d' % (tag, target, max_probe))
        for i in range(max_probe):
            if i:
                self.advance(1, '%s_adv%02d' % (tag, i), key='down',
                             stable_n=stable_n, timeout=timeout)
            self.qmp.qom('mcu-keys', 'ok')
            time.sleep(hold)
            self.qmp.qom('mcu-keys', '')
            time.sleep(0.30)
            h = self.wait_stable(stable_n, timeout)
            log('SEEK   %-16s probe %02d -> %s%s'
                % (tag, i, h, '  <== HIT' if h == target else ''))
            if h == target:
                self.shot('seek_%s_hit' % tag)
                self.notes.append('seek_hit:%s:i=%d' % (tag, i))
                return True
            self.qmp.qom('mcu-keys', back)
            time.sleep(hold)
            self.qmp.qom('mcu-keys', '')
            back_at = self.wait_stable(stable_n, timeout)
            log('SEEK   %-16s back  %02d -> %s' % (tag, i, back_at))
        self.notes.append('seek_miss:%s:max=%d' % (tag, max_probe))
        self.shot('seek_%s_miss' % tag)
        return False

    def clamp(self, tag, key='up', max_press=60, stable_n=6, timeout=5.0,
              hold=0.12, step_gap=0.05, need_same=3):
        """连按直到连续 need_same 次「帧不再变化」= 顶到列表头/尾。

        菜单长列表进入时的滚动偏移会随上一级菜单的按键历史变化（p06 入口高亮 d1、
        r01 入口高亮 c1，相差 3 行），所以固定格数不可靠；先钳位到一个端点，
        再数格数就与历史无关。
        """
        cur = self.wait_stable(stable_n, timeout)
        same = presses = 0
        while presses < max_press and same < need_same:
            self.qmp.qom('mcu-keys', key)
            time.sleep(hold)
            self.qmp.qom('mcu-keys', '')
            time.sleep(step_gap)
            presses += 1
            new = self.wait_stable(stable_n, timeout)
            if new is None:
                break
            if new == cur:
                same += 1
            else:
                same = 0
                cur = new
        self.notes.append('clamp:%s:%s:presses=%d:same=%d:at=%s'
                          % (tag, key, presses, same, cur))
        log('CLAMP  %-18s %s x%d same=%d at=%s'
            % (tag, key, presses, same, cur))
        return cur, same >= need_same

    def advance(self, n, tag, key='down', stable_n=6, hold=0.12, timeout=5.0,
                step_gap=0.05, max_extra=10):
        """数**有效**按键：走满 n 格，丢键就补按。

        菜单是一条连续长列表（铅笔页 = 自定义设定菜单，a/b/c/d/e/f 连排），
        每次有效 down 就走一格。实测 p02/p04/p05：稳定入口 = d1 高亮，d6 在其下
        第 5 格；而 DSH-15 的 e38c947a 是**滚动动画相位帧**（等稳定后永远不复现），
        所以这里按格数走，不按哈希走。
        """
        cur = self.wait_stable(stable_n, timeout)
        moved = tries = lost = 0
        log('ADVANCE %-16s start=%s n=%d' % (tag, cur, n))
        while moved < n and tries < n + max_extra:
            self.qmp.qom('mcu-keys', key)
            time.sleep(hold)
            self.qmp.qom('mcu-keys', '')
            time.sleep(step_gap)
            tries += 1
            new = self.wait_stable(stable_n, timeout)
            if new is None:
                self.notes.append('advance_no_frame(%s)' % tag)
                break
            if new == cur:
                lost += 1
                self.notes.append('press_lost(%s#%d)' % (tag, tries))
                log('ADVANCE %-16s try %02d LOST (still %s)' % (tag, tries, cur))
                continue
            cur = new
            moved += 1
            log('ADVANCE %-16s moved %d/%d -> %s' % (tag, moved, n, cur))
        self.notes.append('advance:%s:moved=%d:tries=%d:lost=%d:at=%s'
                          % (tag, moved, tries, lost, cur))
        log('ADVANCE %-16s DONE moved=%d tries=%d lost=%d at=%s'
            % (tag, moved, tries, lost, cur))
        return moved == n

    def press(self, key, tag, hold=0.15, settle=0.55, step_gap=0.20, retry=0):
        pre_sha = None
        if self.frame_ready():
            _b = self.read_frame()
            if _b is not None:
                pre_sha = sha8(_b)
        off = self.log_size()
        pre_active = None
        if 'play_out' in tag:
            ms = re.findall(r'active=([0-9a-f]+)', self.log_before(off))
            pre_active = ms[-1] if ms else None
        t = round(self.now(), 2)
        rep = self.qmp.qom('mcu-keys', key)
        err = self.qmp.last_error
        time.sleep(hold)
        self.qmp.qom('mcu-keys', '')
        time.sleep(settle)
        self.note_events()
        m = self.shot('post_' + tag)
        tries = 0
        while retry and pre_sha and m['full_sha8'] == pre_sha and tries < retry:
            tries += 1
            log('RETRY  %-22s no change, press again (%d/%d)' % (tag, tries, retry))
            self.qmp.qom('mcu-keys', key)
            time.sleep(hold)
            self.qmp.qom('mcu-keys', '')
            time.sleep(settle)
            m = self.shot('post_%s_r%d' % (tag, tries))
        act = dict(tag=tag, kind='key', key=key, at_s=t, hold=hold,
                   qom_ok=rep is not None, qom_err=err, retries=tries,
                   row=m['row'], full_sha8=m['full_sha8'],
                   log_off=off, log_post_off=self.log_size(),
                   active_pre=pre_active)
        self.actions.append(act)
        log('ACTION %-22s t=%-6.2f key=%-8s hold=%.2f qom=%s retry=%d '
            'active_pre=%s'
            % (tag, t, key, hold, 'ok' if rep is not None else 'ERR', tries,
               pre_active))
        if step_gap > 0:
            time.sleep(step_gap)
        return act

    def keys_raw(self, value, tag):
        t = round(self.now(), 2)
        rep = self.qmp.qom('mcu-keys', value)
        err = self.qmp.last_error
        self.note_events()
        act = dict(tag=tag, kind='keys', value=value, at_s=t,
                   qom_ok=rep is not None, qom_err=err)
        self.actions.append(act)
        log('KEYS   %-22s t=%-6.2f value=%-12r qom=%s'
            % (tag, t, value, 'ok' if rep is not None else 'ERR'))
        return act

    def touch(self, x, y, tag, hold=0.25, settle=1.5):
        t = round(self.now(), 2)
        r1 = self.qmp.qom('touch', '%d:%d' % (x, y))
        e1 = self.qmp.last_error
        time.sleep(hold)
        r2 = self.qmp.qom('touch', 'up')
        e2 = self.qmp.last_error
        time.sleep(settle)
        self.note_events()
        m = self.shot('post_' + tag)
        act = dict(tag=tag, kind='touch', at='%d:%d' % (x, y), at_s=t,
                   down_ok=r1 is not None, down_err=e1,
                   up_ok=r2 is not None, up_err=e2,
                   row=m['row'], full_sha8=m['full_sha8'])
        self.actions.append(act)
        log('TOUCH  %-22s t=%-6.2f at=%d:%d down=%s up=%s err=%s'
            % (tag, t, x, y, r1 is not None, r2 is not None, e1 or e2))
        return act

    # ---------------- plan helpers (from run_shot.py) ----------------
    def goto_row(self, want, tag, max_press=10, settle=0.95):
        for k in range(max_press):
            buf = self.read_frame()
            if buf is None:
                time.sleep(0.3)
                continue
            cur = quick_state(buf)['row']
            log('ROWSTEP %-18s now=%s want=%d' % (tag, cur, want))
            if cur == want:
                self.shot('row_%s_ok' % tag)
                return True
            if cur is None:
                self.notes.append('row_none(%s)' % tag)
                break
            key = 'down' if cur < want else 'up'
            self.qmp.qom('mcu-keys', key)
            time.sleep(0.12)
            self.qmp.qom('mcu-keys', '')
            time.sleep(settle)
        m = self.shot('row_%s_fail' % tag)
        self.notes.append('goto_row_failed(%s->%s)' % (tag, m['row']))
        return False

    def goto_tab(self, want, tag, max_press=10, settle=1.15):
        for k in range(max_press):
            buf = self.read_frame()
            if buf is None:
                time.sleep(0.3)
                continue
            cur = tab_index(buf)
            log('TABSTEP %-18s now=%s want=%d' % (tag, cur, want))
            if cur == want:
                m = self.shot('tab_%s_ok' % tag)
                return True
            if cur is None:
                self.notes.append('tab_index_none(%s)' % tag)
                if k < 2:
                    self.qmp.qom('mcu-keys', 'left')
                    time.sleep(0.12)
                    self.qmp.qom('mcu-keys', '')
                    time.sleep(settle)
                    continue
                break
            key = 'down' if cur < want else 'up'
            self.qmp.qom('mcu-keys', key)
            time.sleep(0.12)
            self.qmp.qom('mcu-keys', '')
            time.sleep(settle)
        m = self.shot('tab_%s_fail' % tag)
        self.notes.append('goto_tab_failed(%s->%s)' % (tag, m['tab']))
        return False

    def until_sha(self, tag, key, targets, max_press=12, settle=1.2):
        targets = [t.lower() for t in targets]
        for k in range(max_press + 1):
            buf = self.read_frame()
            if buf is None:
                time.sleep(0.3)
                continue
            cur = sha8(buf)
            log('SHASTEP %-16s now=%s want=%s' % (tag, cur, ','.join(targets)))
            if cur in targets:
                self.shot('sha_%s_ok' % tag)
                return True
            if k == max_press:
                break
            self.qmp.qom('mcu-keys', key)
            time.sleep(0.12)
            self.qmp.qom('mcu-keys', '')
            time.sleep(settle)
        m = self.shot('sha_%s_fail' % tag)
        self.notes.append('until_sha_failed(%s->%s)' % (tag, m['full_sha8']))
        return False

    def menu_get(self, tag, key='menu', hold=1.5, settle=1.5, timeout=20.0):
        pre_ok, pre = self.wait_cond('menu', 0.6, tag + '_pre')
        log('MENUGET %-16s open_before=%s' % (tag, pre_ok))
        if pre_ok:
            self.flags.add('menu_open')
            return True
        self.press(key, tag, hold=hold, settle=settle)
        ok, last = self.wait_cond('menu', float(timeout), tag + '_wait')
        self.shot('after_' + tag)
        log('MENUGET %-16s open=%s' % (tag, ok))
        if ok:
            self.flags.add('menu_open')
        return ok

    # ---------------- plan engine ----------------
    def exec_plan(self, plan):
        for i, st in enumerate(plan):
            k = st.get('k')
            tag = st.get('tag') or ('%02d_%s' % (i, k))
            if st.get('if_not') and st['if_not'] in self.flags:
                log('--- step %02d %s %s SKIP(if_not=%s)'
                    % (i, k, tag, st['if_not']))
                continue
            log('--- step %02d %s %s' % (i, k, json.dumps(st)[:150]))
            if k == 'key':
                hold = float(st.get('hold', 0.15))
                if self.a.exit_hold and 'play_out' in tag:
                    hold = float(self.a.exit_hold)
                n = int(st.get('repeat', 1))
                for j in range(n):
                    tg = tag if n == 1 else '%s_%02d' % (tag, j + 1)
                    self.press(st['name'], tg, hold=hold,
                               settle=st.get('settle', 0.55),
                               step_gap=st.get('step_gap', 0.20),
                               retry=int(st.get('retry', 0)))
            elif k == 'keys':
                self.keys_raw(st.get('value', ''), tag)
            elif k == 'touch':
                self.touch(int(st['x']), int(st['y']), tag,
                           hold=st.get('hold', 0.25),
                           settle=st.get('settle', 1.5))
            elif k == 'gotorow':
                ok = self.goto_row(int(st['n']), tag,
                                   max_press=int(st.get('max', 10)))
                if not ok and st.get('abort'):
                    raise RuntimeError('goto_row %s failed' % tag)
            elif k == 'gototab':
                self.press('left', tag + '_left', hold=0.12, settle=1.15,
                           step_gap=0.25)
                ok = self.goto_tab(int(st['n']), tag,
                                   max_press=int(st.get('max', 10)))
                if not ok and st.get('abort'):
                    raise RuntimeError('goto_tab %s failed' % tag)
            elif k == 'untilsha':
                ok = self.until_sha(tag, key=st['key'], targets=st['targets'],
                                    max_press=int(st.get('max', 12)),
                                    settle=float(st.get('settle', 1.2)))
                if not ok and st.get('abort'):
                    raise RuntimeError('untilsha %s failed' % tag)
            elif k == 'burst':
                n = int(st['n'])
                key = st.get('key', 'up')
                hold = float(st.get('hold', 0.10))
                gap = float(st.get('gap', 0.02))
                for _i in range(n):
                    self.qmp.qom('mcu-keys', key)
                    time.sleep(hold)
                    self.qmp.qom('mcu-keys', '')
                    time.sleep(gap)
                self.note_events()
                log('BURST  %-22s %s x %d (hold=%.2f gap=%.2f)'
                    % (tag, key, n, hold, gap))
            elif k == 'advance_probe':
                ok = self.advance_probe(int(st.get('n', 6)),
                                        st.get('target', 'e8f6ec19'), tag,
                                        extra=int(st.get('extra', 2)),
                                        stable_n=int(st.get('stable', 6)),
                                        timeout=float(st.get('timeout', 5.0)))
                if not ok and st.get('abort'):
                    raise RuntimeError('advance_probe %s failed' % tag)
            elif k == 'seek_option':
                ok = self.seek_option(st.get('target', 'e8f6ec19'), tag,
                                      max_probe=int(st.get('max', 14)),
                                      stable_n=int(st.get('stable', 6)),
                                      timeout=float(st.get('timeout', 5.0)))
                if not ok and st.get('abort'):
                    raise RuntimeError('seek_option %s failed' % tag)
            elif k == 'clamp':
                cur, ok = self.clamp(tag, key=st.get('key', 'up'),
                                     max_press=int(st.get('max', 60)),
                                     stable_n=int(st.get('stable', 6)),
                                     timeout=float(st.get('timeout', 5.0)),
                                     need_same=int(st.get('same', 3)))
                if not ok and st.get('abort'):
                    raise RuntimeError('clamp %s failed' % tag)
            elif k == 'advance':
                ok = self.advance(int(st['n']), tag,
                                  key=st.get('key', 'down'),
                                  stable_n=int(st.get('stable', 6)),
                                  timeout=float(st.get('timeout', 5.0)),
                                  max_extra=int(st.get('extra', 10)))
                if not ok and st.get('abort'):
                    raise RuntimeError('advance %s failed' % tag)
            elif k == 'crawl':
                ok = self.crawl(st['targets'], tag,
                                key=st.get('key', 'down'),
                                max_press=int(st.get('max', 40)),
                                stable_n=int(st.get('stable', 10)),
                                stable_timeout=float(st.get('timeout', 6.0)))
                if not ok and st.get('abort'):
                    raise RuntimeError('crawl %s failed' % tag)
            elif k == 'assertsha':
                if not self.meta:
                    raise RuntimeError('assertsha %s has no preceding frame' % tag)
                observed = self.meta[-1]['full_sha8'].lower()
                expected = [x.lower() for x in st['targets']]
                log('ASSERT_SHA %-18s observed=%s expected=%s'
                    % (tag, observed, ','.join(expected)))
                self.notes.append('assertsha:%s:%s' % (tag, observed))
                if observed not in expected:
                    raise RuntimeError('assertsha %s failed: %s not in %s'
                                       % (tag, observed, expected))
            elif k == 'menuget':
                ok = self.menu_get(tag, key=st.get('key', 'menu'),
                                   hold=float(st.get('hold', 1.5)),
                                   settle=float(st.get('settle', 1.5)),
                                   timeout=float(st.get('timeout', 20)))
                if not ok and st.get('abort'):
                    raise RuntimeError('menuget %s failed' % tag)
            elif k == 'probe':
                self.probe(st.get('cond', 'playback'), tag)
            elif k == 'shot':
                self.shot(tag)
            elif k == 'sleep':
                time.sleep(float(st['s']))
                log('SLEEP  %-22s %.1fs' % (tag, float(st['s'])))
            elif k == 'wait':
                ref = None
                if st.get('from'):
                    ref = self.state_by_tag[st['from']]['full_sha8']
                ok, _ = self.wait_cond(st['cond'], float(st.get('timeout', 8)),
                                       tag, ref=ref)
                self.shot('after_' + tag)
                if not ok and st.get('abort'):
                    self.notes.append('abort_at:%s' % tag)
                    raise RuntimeError('wait %s failed, aborting plan' % tag)
            elif k == 'mark':
                log('MARK   %-22s %s' % (tag, st.get('note', '')))
                self.notes.append('mark:%s' % tag)
            elif k == 'qom':
                r = self.qmp.qom(st['prop'], st['value'])
                log('QOM    %-22s %s=%r ok=%s err=%s'
                    % (tag, st['prop'], st['value'], r is not None,
                       self.qmp.last_error))
            else:
                raise SystemExit('unknown step kind %r' % k)

    # ---------------- report ----------------
    def read_model_state(self):
        out = {}
        for path in ('/machine/z9lab', '/machine'):
            for prop in ('engine150c-state', 'primary-d980-state',
                         'primary-capture-direct-stop-state'):
                try:
                    v = self.qmp.qom_get(path, prop)
                    if v is not None:
                        out['%s:%s' % (path, prop)] = v
                except Exception as e:      # noqa: BLE001
                    out.setdefault('errors', []).append('%s:%s %r' % (path, prop, e))
        return out

    def exit_diag(self, exit_tag='play_out'):
        acts = [a for a in self.actions if a['tag'] == exit_tag
                and a.get('kind') == 'key']
        if not acts:
            return dict(exit_tag=exit_tag, present=False)
        a = acts[-1]
        off = a.get('log_off', 0)
        txt = self.log_since(off)
        ctrl = []
        for m in re.finditer(r'Z9_150C_CONTROL addr=([0-9a-f]+) value=([0-9a-f]+) '
                             r'latched=([0-9a-f]+) active=([0-9a-f]+)', txt):
            ctrl.append(dict(addr=m.group(1), value=m.group(2),
                             latched=m.group(3), active=m.group(4)))
        actives = [c['active'] for c in ctrl]
        wait = next((w for w in self.waits if w['tag'] == 'back_lv'), None)
        return dict(exit_tag=exit_tag, present=True,
                    press_at_s=a.get('at_s'), hold=a.get('hold'),
                    log_off=off,
                    active_pre=a.get('active_pre'),
                    active_seq=actives,
                    active_last=actives[-1] if actives else None,
                    active_3f5f=('3f5f' in actives),
                    wrote_3f00=any(c['value'] == '3f00' for c in ctrl),
                    control_writes=ctrl,
                    still_source_lines=txt.count('the still source'),
                    nv12_lines=txt.count('NV12 (live view)'),
                    resize_jobs=len(re.findall(r'Z63_PLAYBACK resize job=', txt)),
                    transpose_jobs=len(re.findall(r'Z63_PB1518 transpose job=', txt)),
                    back_lv_hit=bool(wait and wait['ok']),
                    back_lv_at_s=(wait['t_hit'] if wait else None),
                    exit_latency_s=(round(wait['t_hit'] - a['at_s'], 2)
                                    if wait and wait['ok'] else None),
                    frame_changed=(self.state_by_tag.get('play', {}).get('full_sha8')
                                   != self.state_by_tag.get('return_lv', {}).get('full_sha8')))

    def finish(self, verdict):
        try:
            regs = self.qmp.hmp('info registers') or ''
            regs_all = self.qmp.hmp('info registers -a') or ''
            self.qmp.take_events()
        except Exception as e:              # noqa: BLE001
            regs = 'REGS_FAILED %r' % (e,)
            regs_all = regs
        with open(os.path.join(self.R, 'regs_end.txt'), 'w') as f:
            f.write(regs)
        with open(os.path.join(self.R, 'regs_all_end.txt'), 'w') as f:
            f.write(regs_all)
        model_state = {}
        try:
            model_state = self.read_model_state()
        except Exception as e:              # noqa: BLE001
            model_state = dict(errors=['read_model_state %r' % (e,)])
        with open(os.path.join(self.R, 'model_state.json'), 'w') as f:
            json.dump(model_state, f, indent=1)
        held = []
        if os.path.exists(self.qlog):
            with open(self.qlog, 'r', errors='replace') as f:
                for ln in f:
                    if 'held:' in ln:
                        held.append(ln.split('held:')[-1].strip())
        with open(os.path.join(self.R, 'held_sequence.txt'), 'w') as f:
            f.write('\n'.join(held) + '\n')
        for m in self.meta:
            src = os.path.join(self.scr, m['tag'] + '.ppm')
            if os.path.exists(src):
                ppm_to_png(src, os.path.join(self.scr, m['tag'] + '.png'))
        # L3A: stop QEMU by PID. QMP quit first so perf finalizes perf.data;
        # then reap the perf parent; finally make sure the QEMU PID is gone.
        try:
            self.qmp.cmd({'execute': 'quit'})
        except Exception:                   # noqa: BLE001
            pass
        try:
            self.qmp.close()
        except Exception:                   # noqa: BLE001
            pass
        try:
            rc = self.proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            self.proc.terminate()
            try:
                rc = self.proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                rc = self.proc.wait()
        qpid = None
        try:
            qpid = int(open(os.path.join(self.R, 'qemu.pid')).read().strip())
        except (OSError, ValueError):
            pass
        if qpid and os.path.exists('/proc/%d' % qpid):
            try:
                os.kill(qpid, 15)
            except OSError:
                pass
        with open(os.path.join(self.R, 'qemu_rc.txt'), 'w') as f:
            f.write('%d\n' % rc)
        with open(os.path.join(self.R, 'loadavg_post.txt'), 'w') as f:
            f.write(open('/proc/loadavg').read())
        with open(os.path.join(self.R, 'end_epoch.txt'), 'w') as f:
            f.write('%.3f\n' % time.time())
        grades = {}
        for m in self.meta:
            p = os.path.join(self.scr, m['tag'] + '.ppm')
            if not os.path.exists(p):
                continue
            r = subprocess.run([sys.executable, CLASSIFY, p],
                               capture_output=True, text=True)
            grades[m['tag']] = r.stdout.strip()
        with open(os.path.join(self.R, 'grades.txt'), 'w') as f:
            for k, v in grades.items():
                f.write('%s\t%s\n' % (k, v))
        # 读卡（在删 cf.raw 之前）
        card = os.path.join(self.R, 'cf.raw')
        card_info = dict(present=os.path.isfile(card), verify_rc=None,
                         ls_rc=None, files=[], exported=[])
        if card_info['present'] and os.path.isfile(CFREAD) and not self.a.no_card_read:
            r = subprocess.run([sys.executable, CFREAD, 'verify', card],
                               capture_output=True, text=True)
            card_info['verify_rc'] = r.returncode
            card_info['verify_stdout'] = r.stdout[-4000:]
            rl = subprocess.run([sys.executable, CFREAD, 'ls', card],
                                capture_output=True, text=True)
            card_info['ls_rc'] = rl.returncode
            card_info['ls_stdout'] = rl.stdout[-4000:]
            card_info['files'] = [ln.strip() for ln in rl.stdout.splitlines()
                                  if re.search(r'\.(JPG|NEF|MOV)$', ln.strip(), re.I)]
            with open(os.path.join(self.R, 'card_read.txt'), 'w') as f:
                f.write('=== cfread verify ===\n' + r.stdout + r.stderr
                        + '\n=== cfread ls ===\n' + rl.stdout + rl.stderr)
            if self.a.export_jpgs:
                exp = os.path.join(self.R, 'exported_jpgs')
                os.makedirs(exp, exist_ok=True)
                rg = subprocess.run([sys.executable, CFREAD, 'get', card,
                                     '--dest', exp, '--glob', '*.JPG'],
                                    capture_output=True, text=True)
                card_info['export_rc'] = rg.returncode
                card_info['export_stdout'] = rg.stdout[-4000:]
                for root, _dirs, fs in os.walk(exp):
                    for fn in fs:
                        p = os.path.join(root, fn)
                        card_info['exported'].append(
                            dict(name=fn, bytes=os.path.getsize(p),
                                 sha256=sha256_file(p)))
                log('CARD_EXPORT %s' % json.dumps(card_info['exported']))
        load = {}
        for nm in ('loadavg_pre.txt', 'loadavg_post.txt'):
            p = os.path.join(self.R, nm)
            load[nm] = ('/'.join(open(p).read().split()[:3])
                        if os.path.exists(p) else '-')
        post_hash = {}
        for nm in ('cf.raw', 'nand.img'):
            p = os.path.join(self.R, nm)
            if os.path.isfile(p):
                r = subprocess.run(['sha256sum', p], capture_output=True,
                                   text=True)
                post_hash[nm] = r.stdout.split()[0] if r.stdout else None
        pre_hash = {}
        ph = os.path.join(self.R, 'inputs.sha256')
        if os.path.isfile(ph):
            for ln in open(ph, errors='replace'):
                parts = ln.split()
                if len(parts) == 2:
                    pre_hash[os.path.basename(parts[1])] = parts[0]
        self.fp_post = baseline_fingerprint()
        diag = self.exit_diag()
        run = dict(run_id=self.rid, plan=self.a.plan, verdict=verdict,
                   baseline_id=BASELINE_ID, keepalive=self.a.keepalive,
                   card=self.a.card, card_file=self.a.card_file,
                   cfexpress=self.a.cfexpress, exit_hold=self.a.exit_hold,
                   note=self.a.note,
                   first_ui_at=self.first_ui_at, window_s=round(self.now(), 1),
                   host_load_pre=load['loadavg_pre.txt'],
                   host_load_post=load['loadavg_post.txt'],
                   reset_at_s=[e['t'] for e in self.events
                               if e['event'] in ('RESET', 'SHUTDOWN')],
                   events=self.events, qemu_rc=rc, notes=self.notes,
                   held_count=len(held), held_sequence=held,
                   sha_pre=pre_hash, sha_post=post_hash,
                   cf_written=(pre_hash.get('cf.raw') is not None
                               and post_hash.get('cf.raw') != pre_hash.get('cf.raw')),
                   nand_written=(pre_hash.get('nand.img') is not None
                                 and post_hash.get('nand.img') != pre_hash.get('nand.img')),
                   actions=self.actions, screens=self.meta,
                   waits=self.waits, probes=self.probes,
                   model_state=model_state, exit_diag=diag,
                   card_info=card_info,
                   baseline_pre=self.fp_pre, baseline_post=self.fp_post,
                   q_unchanged=(self.fp_pre == self.fp_post),
                   q_matches_registry=(check_baseline(self.fp_post) == []))
        with open(os.path.join(self.R, 'run.json'), 'w') as f:
            json.dump(run, f, indent=1)
        if self.a.keep_card:
            log('KEEP_CARD %s' % card)
        else:
            for junk in ('nand.img', 'cf.raw', 'frame.ppm', 'snor_user.bin'):
                p = os.path.join(self.R, junk)
                if os.path.exists(p):
                    os.unlink(p)
        # Retain all screen PPM evidence.
        pass
        log('RUN_DONE %s plan=%s verdict=%s ui=%s window=%.1fs rc=%d '
            'exit_ok=%s active_last=%s 3f5f=%s latency=%s'
            % (self.rid, self.a.plan, verdict, self.first_ui_at,
               run['window_s'], rc, diag.get('back_lv_hit'),
               diag.get('active_last'), diag.get('active_3f5f'),
               diag.get('exit_latency_s')))

    def run(self):
        self.fp_pre = baseline_fingerprint()
        bad = check_baseline(self.fp_pre)
        if bad and not self.a.allow_baseline_drift:
            raise SystemExit('$Q 与登记基线不一致，拒跑：%s' % '; '.join(bad))
        with open(self.a.plan, 'r', encoding='utf-8') as f:
            plan = json.load(f)
        self.prepare()
        self.start()
        verdict = 'incomplete'
        try:
            if not self.wait_ui(self.a.max_wait):
                verdict = 'no_ui'
                self.notes.append('no_ui')
            else:
                self.exec_plan(plan['steps'])
                from S2_C4_ptp import exercise
                exercise(self)
                verdict = plan.get('name', 'done')
        except Exception as e:              # noqa: BLE001
            verdict = 'exception'
            self.notes.append('exception:%r' % (e,))
            log('EXCEPTION %r' % (e,))
        finally:
            self.finish(verdict)
        return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--run-id', required=True)
    ap.add_argument('--plan', required=True)
    ap.add_argument('--keepalive', type=int, default=5)
    ap.add_argument('--card', default='master',
                    choices=['blank', 'master', 'file', 'none'])
    ap.add_argument('--card-file', default=None)
    ap.add_argument('--cfexpress', default='on', choices=['on', 'off'])
    ap.add_argument('--max-wait', type=int, default=90)
    ap.add_argument('--press-at', type=float, default=10.0)
    ap.add_argument('--keep-card', type=int, default=0)
    ap.add_argument('--exit-hold', type=float, default=None,
                    help='覆盖 tag 含 play_out 的按键 hold（秒）')
    ap.add_argument('--sio-sink', default='9:8:7')
    ap.add_argument('--accel-thread', default='multi', choices=['single', 'multi'])
    ap.add_argument('--no-card-read', type=int, default=0)
    ap.add_argument('--export-jpgs', type=int, default=0)
    ap.add_argument('--note', default='')
    ap.add_argument('--allow-baseline-drift', action='store_true')
    ap.add_argument('--trace', default=None)
    ap.add_argument('--plugin', action='append', default=None)
    a = ap.parse_args()
    if not a.run_id or '/' in a.run_id or a.run_id in ('.', '..'):
        raise SystemExit('--run-id 不能为空或含 /')
    return Runner(a).run()


if __name__ == '__main__':
    sys.exit(main())
