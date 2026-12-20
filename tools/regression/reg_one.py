#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""reg_one.py - run tools/regression/run_regression.py main() with a firmware-version assets override (NO edit of tools/).

Env:
  Z63_REG_ASSETS_DIR   directory that must contain bars.raw bios.bi nand.img snor.bin (what resolve_assets_dir() normally returns)
  Z63_REG_FW_TAG       free label (c200 / c201) copied into the printed banner
Everything else (args, exit code) is run_regression.py's own.  Works by monkeypatching resolve_assets_dir in both
tier3_guest_acceptance and run_regression before main().  --selftest bypasses assets entirely.
"""
import os, sys
from pathlib import Path
REG = os.environ.get('Z63_REG_TOOLS') or str(Path(__file__).resolve().parent)
REG = Path(REG)
sys.path.insert(0, str(REG))
import tier3_guest_acceptance as t3  # noqa: E402
import run_regression as rr  # noqa: E402

override = os.environ.get('Z63_REG_ASSETS_DIR', '').strip()
if override:
    p = Path(override)
    need = ('bios.bi', 'snor.bin', 'nand.img')
    miss = [n for n in need if not (p / n).is_file()]
    if miss and '--selftest' not in sys.argv:
        print(f'reg_one: Z63_REG_ASSETS_DIR={p} missing {miss}', file=sys.stderr); sys.exit(2)
    _orig = t3.resolve_assets_dir
    def _resolve(lab_dir, _p=p):
        return _p
    t3.resolve_assets_dir = _resolve
    rr.resolve_assets_dir = _resolve
    print(f'reg_one[{os.environ.get("Z63_REG_FW_TAG","?")}]: assets_dir override -> {p}', file=sys.stderr)
sys.exit(rr.main())
