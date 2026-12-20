#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""run_dual_version.py - run the SAME regression selection against C2.00 and C2.01 asset sets, sequentially,
with separate --resume ledgers / --out reports, and a combined verdict (PASS only if BOTH versions pass).
Draft (isolated, not wired into tools/).  Usage (Linux/WSL, from the repository root):

  python3 run_dual_version.py --qemu-bin <bin> --assets-c200 <dir> --assets-c201 <dir> --out-dir /tmp/dual \
        [--tier all] [--smoke|--full] [--parallel 4] [--cases cold_boot,...] [--inject-fail] [--selftest]

Each asset dir must contain bios.bi (eg image: C2.00 eg2010_0200i1.bi / C2.01 VERIFIED eg2010_0201i0.bi sha d78e4d03..),
snor.bin, nand.img, bars.raw, loader.bin, mcu.bi like stage-assets.  Concurrency is delegated to run_regression's QemuSlotLock (<=5).
"""
import argparse, json, os, subprocess, sys, time
from pathlib import Path
HERE = Path(__file__).resolve().parent
ap = argparse.ArgumentParser()
ap.add_argument('--qemu-bin'); ap.add_argument('--assets-c200'); ap.add_argument('--assets-c201')
ap.add_argument('--out-dir', required=True)
ap.add_argument('--tier', default='all'); ap.add_argument('--parallel', default='4'); ap.add_argument('--cases', default='')
g = ap.add_mutually_exclusive_group(); g.add_argument('--smoke', action='store_true'); g.add_argument('--full', action='store_true')
ap.add_argument('--inject-fail', action='store_true'); ap.add_argument('--selftest', action='store_true'); ap.add_argument('--fast-snor', action='store_true')
a = ap.parse_args()
out = Path(a.out_dir); out.mkdir(parents=True, exist_ok=True)
runs = []
for tag, assets in (('c200', a.assets_c200), ('c201', a.assets_c201)):
    if not a.selftest and not assets:
        sys.exit(f'--assets-{tag} required')
    cmd = [sys.executable, str(HERE / 'reg_one.py')]
    if a.selftest:
        cmd += ['--selftest']
    else:
        cmd += ['--qemu-bin', a.qemu_bin, '--tier', a.tier, '--parallel', a.parallel,
                '--resume', str(out / f'resume_{tag}.json'), '--out', str(out / f'report_{tag}.json')]
        cmd += ['--full'] if a.full else ['--smoke']
        if a.cases: cmd += ['--cases', a.cases]
        if a.fast_snor: cmd += ['--fast-snor']
    if a.inject_fail: cmd += ['--inject-fail']
    env = dict(os.environ, Z63_REG_FW_TAG=tag)
    if assets: env['Z63_REG_ASSETS_DIR'] = assets
    t0 = time.time()
    so_p, se_p = out / f'{tag}.stdout.log', out / f'{tag}.stderr.log'
    with open(so_p, 'wb') as so, open(se_p, 'wb') as se:   # file redirection, no pipe deadlock
        rc = subprocess.run(cmd, env=env, stdout=so, stderr=se).returncode
    log_txt = (so_p.read_text(errors='replace') + '\n' + se_p.read_text(errors='replace'))
    rep_p = out / f'report_{tag}.json'
    rep_inj = False
    if rep_p.is_file():
        try:
            rep_inj = bool(json.loads(rep_p.read_text(errors='replace')).get('inject_fail'))
        except Exception:
            rep_inj = False
    inj_confirmed = rep_inj or ('inject_fail=True' in log_txt) or ('injected' in log_txt.lower())
    runs.append(dict(tag=tag, rc=rc, inject_confirmed=inj_confirmed, secs=round(time.time() - t0, 1), assets=assets, cmd=cmd))
    print(f'[{tag}] rc={rc} ({runs[-1]["secs"]}s)')
verdict = all(r['rc'] == 0 for r in runs)
if a.inject_fail:
    # Tightened P1: require rc == 1 AND injected-failure confirmation (reject rc=2 crashes/missing-assets)
    verdict = all(r['rc'] == 1 and r['inject_confirmed'] for r in runs)
(out / 'dual_summary.json').write_text(json.dumps(dict(verdict='PASS' if verdict else 'FAIL', inject_fail=a.inject_fail, runs=runs), indent=1))
print('DUAL', 'PASS' if verdict else 'FAIL', 'inject_fail' if a.inject_fail else '')
sys.exit(0 if verdict else 1)
