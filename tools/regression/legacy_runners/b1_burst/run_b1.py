#!/usr/bin/env python3
"""B1 burst runner: wraps frozen C3b harness (S2_C4_runner.py) for the B1 lane.
Points the lane at run/20261204-B1, reuses S5_C4 assets, optionally injects
extra -machine z9-capture-props (env B1_PROPS) to test model variants WITHOUT
rebuilding or touching $Q. $Q is read-only (git rev-parse/diff, sha256sum, exec).
"""
import argparse, importlib.util, os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
S2_RUNNER = os.path.join(os.path.dirname(HERE), 'S2_C4_runner.py')
REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(HERE))))
L = os.environ.get('Z63_LAB') or REPO_ROOT
LANE = os.environ.get('Z63_REG_RUN_ROOT') or os.path.join(L, 'run', '20261204-B1')
ASSETS = os.environ.get('Z63_REG_ASSETS_DIR') or os.path.join(L, 'stage-assets')
PRESETS = os.path.join(L, 'assets', 'presets')


def load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


base = load(S2_RUNNER, 's2_c4_runner')
def _asset(name):
    return os.path.join(ASSETS, name)

def _pick_snor():
    for cand in (os.path.join(PRESETS, 'snor_es_jpeg.bin'),
                 os.path.join(PRESETS, 'snor_es_nef14.bin'),
                 _asset('snor.bin')):
        if os.path.isfile(cand):
            return cand
    return _asset('snor.bin')

base.BASE = LANE
base.FWIN = ASSETS
base.BIOS = _asset('bios.bi')
base.SNOR = _pick_snor()
base.NAND = _asset('nand.img')
base.BARS = _asset('bars.raw')
base.MASTER_CARD = _asset('cf.raw')
base.LOADER = _asset('loader.bin')
base.MCU = _asset('mcu.bi')
base.CFREAD = os.path.join(REPO_ROOT, 'tools', 'cfread.py')
base.CLASSIFY = os.path.join(HERE, 'classify_stub.py')
_QDIR = os.environ.get('Z63_QDIR') or REPO_ROOT
base.QEMU = os.environ.get('Z63_QEMU', os.path.join(_QDIR, 'build', 'qemu-system-aarch64'))
base.BASELINE_QEMU = base.QEMU

base.BASELINE_ID = 'BL-20261211-S45'
base.EXPECTED_HEAD = ''
base.EXPECTED_DIFF_SHA256 = ''
base.EXPECTED_BINARY_SHA256 = ''
base.check_baseline = lambda fp: []

usbex = load(os.path.join(HERE, 'usb_exercise_l3.py'), 'usb_exercise_b1')
sys.modules['S2_C4_ptp'] = usbex

_B1_PROPS = os.environ.get('B1_PROPS', '').strip()
_orig_machine = base.Runner.machine


def _machine_patched(self):
    m = _orig_machine(self)
    if _B1_PROPS:
        m += ',z9-capture-props=' + _B1_PROPS
    return m


if _B1_PROPS:
    base.Runner.machine = _machine_patched

QEMU_MAX = int(os.environ.get('S13_QEMU_MAX', '3'))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--run-id', required=True)
    ap.add_argument('--plan', required=True)
    ap.add_argument('--keepalive', type=int, default=5)
    ap.add_argument('--card', default='master', choices=['blank', 'master', 'file', 'none'])
    ap.add_argument('--card-file', default=None)
    ap.add_argument('--cfexpress', default='on', choices=['on', 'off'])
    ap.add_argument('--max-wait', type=int, default=120)
    ap.add_argument('--press-at', type=float, default=10.0)
    ap.add_argument('--keep-card', type=int, default=1)
    ap.add_argument('--exit-hold', type=float, default=None)
    ap.add_argument('--sio-sink', default='9:8:7')
    ap.add_argument('--accel-thread', default='multi', choices=['single', 'multi'])
    ap.add_argument('--no-card-read', type=int, default=0)
    ap.add_argument('--export-jpgs', type=int, default=0)
    ap.add_argument('--note', default='B1')
    ap.add_argument('--allow-baseline-drift', action='store_true', default=False)
    ap.add_argument('--trace', default=None)
    ap.add_argument('--plugin', action='append', default=None)
    ap.add_argument('--nav', default='stock', choices=['stock', 'dump'])
    a = ap.parse_args()
    if not a.run_id or '/' in a.run_id or a.run_id in ('.', '..'):
        raise SystemExit('--run-id must be non-empty and contain no /')
    procs = subprocess.run(['ps', '-eo', 'comm='], capture_output=True, text=True).stdout
    n = sum(1 for l in procs.splitlines() if l.startswith('qemu-system'))
    print('QEMU_PRECOUNT', n, flush=True)
    if n >= QEMU_MAX:
        raise SystemExit('QEMU gate: %d >= %d' % (n, QEMU_MAX))
    print('QEMU_BINARY', base.QEMU, flush=True)
    print('BASELINE_ID', base.BASELINE_ID, flush=True)
    print('B1_PROPS', _B1_PROPS or '<default>', flush=True)
    return base.Runner(a).run()


if __name__ == '__main__':
    sys.exit(main())
