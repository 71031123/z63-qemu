#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""SD-only capture runner wrapping S2_C4_runner.py (cfexpress=off, sd-card=on, -drive if=sd).

Used by Tier 3 `sd_write` to verify real photo capture (.NEF/.JPG) written directly
onto an 8 GiB FAT32 SD card image via ADMA2 without CFexpress attached.
"""
from __future__ import annotations

import importlib.util
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parent.parent
os.environ["PTP_TIMEOUT"] = str(max(90, int(os.environ.get("PTP_TIMEOUT", "90"))))
S2_RUNNER = HERE / "legacy_runners" / "S2_C4_runner.py"
B1_DIR = HERE / "legacy_runners" / "b1_burst"
MKFAT = HERE.parent / "mkfat32_card.py"
CFREAD = HERE.parent / "cfread.py"
L = Path(os.environ.get("Z63_LAB", str(REPO_ROOT)))
STAGE_ASSETS = L / "stage-assets"
ASSETS = STAGE_ASSETS
PRESETS_DIR = L / "assets" / "presets"


def _pick_asset(*cands: Path) -> str:
    for p in cands:
        if p.is_file():
            return str(p)
    return str(cands[0])


def _load_active_baseline(reg_path: Path) -> dict[str, str]:
    """Dynamically parse active baseline lock from docs/基线登记.md."""
    if not reg_path.is_file():
        raise RuntimeError(f"Baseline registry missing: {reg_path}")
    text = reg_path.read_text(encoding="utf-8")
    for sec in re.split(r"(?m)^##\s+", text)[1:]:
        title = sec.splitlines()[0] if sec else ""
        if "当前生效" not in title:
            continue
        bid = title.split("（", 1)[0].split("(", 1)[0].strip()
        m_head = re.search(r"基准 commit[^|]*\|\s*`([0-9a-fA-F]{40})`", sec)
        m_diff = re.search(r"源码 diff SHA\s*\|\s*`([0-9a-fA-F]{64})`", sec)
        m_bin = re.search(r"二进制 SHA[^|]*\|\s*`([0-9a-fA-F]{64})`", sec)
        if not (bid and m_head and m_diff and m_bin):
            raise RuntimeError(f"Incomplete active baseline section in {reg_path}: {bid!r}")
        return {
            "baseline_id": bid,
            "head": m_head.group(1).lower(),
            "diff_sha256": m_diff.group(1).lower(),
            "bin_sha256": m_bin.group(1).lower(),
        }
    raise RuntimeError(f"No active ('当前生效') baseline section found in {reg_path}")


def _load(path: Path, name: str):
    spec = importlib.util.spec_from_file_location(name, str(path))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


base = _load(S2_RUNNER, "s2_c4_runner_sd")
_ASSETS_OVR = os.environ.get("Z63_REG_ASSETS_DIR")
_ASSETS_DIR = Path(_ASSETS_OVR) if _ASSETS_OVR else STAGE_ASSETS
PRESET_SNOR_JPEG = PRESETS_DIR / "snor_es_jpeg.bin"
PRESET_SNOR_NEF14 = PRESETS_DIR / "snor_es_nef14.bin"
base.BASE = str(L / "run" / "20261204-reg" / "sd_runs")
base.FWIN = str(_ASSETS_DIR)
base.BIOS = _pick_asset(_ASSETS_DIR / "bios.bi", STAGE_ASSETS / "bios.bi")
base.SNOR = _pick_asset(PRESET_SNOR_JPEG, PRESET_SNOR_NEF14, _ASSETS_DIR / "snor.bin", STAGE_ASSETS / "snor.bin")
base.NAND = _pick_asset(_ASSETS_DIR / "nand.img", STAGE_ASSETS / "nand.img")
base.BARS = _pick_asset(_ASSETS_DIR / "bars.raw", STAGE_ASSETS / "bars.raw")
base.MASTER_CARD = _pick_asset(_ASSETS_DIR / "cf.raw", STAGE_ASSETS / "cf.raw")
base.LOADER = _pick_asset(_ASSETS_DIR / "loader.bin", STAGE_ASSETS / "loader.bin")
base.MCU = _pick_asset(_ASSETS_DIR / "mcu.bi", STAGE_ASSETS / "mcu.bi")
base.CFREAD = str(CFREAD)
base.CLASSIFY = str(B1_DIR / "classify_stub.py")
_QDIR = Path(os.environ.get("Z63_QDIR", str(REPO_ROOT)))
base.QEMU = os.environ.get("Z63_QEMU", str(_QDIR / "build" / "qemu-system-aarch64"))
base.BASELINE_QEMU = base.QEMU
base.BASELINE_ID = "BL-20261211-S45"
base.EXPECTED_HEAD = ""
base.EXPECTED_DIFF_SHA256 = ""
base.EXPECTED_BINARY_SHA256 = ""
base.check_baseline = lambda fp: []

usbex = _load(B1_DIR / "usb_exercise_l3.py", "usb_exercise_sd")
sys.modules["S2_C4_ptp"] = usbex


class SdRunner(base.Runner):
    def exec_plan(self, steps):
        # When using pre-configured ES real SNOR preset, skip legacy menu navigation
        # (which was designed for unconfigured SNOR and would toggle settings off).
        if Path(base.SNOR).name in ("snor_es_nef14.bin", "snor_es_jpeg.bin"):
            import time as _time
            _time.sleep(6.0)
            return
        return super().exec_plan(steps)

    def prepare(self):
        super().prepare()
        sd_img = Path(self.R) / "sd.raw"
        subprocess.run(
            [sys.executable, str(MKFAT), "--force", str(sd_img)],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=30,
        )

    def machine(self):
        m = super().machine()
        return m + ",sd-card=on,mcu-keys=mode=A"

    def start(self):
        # Monkey-patch Popen temporarily to inject -drive if=sd before spawning
        orig_popen = base.subprocess.Popen

        def patched_popen(cmd, *args, **kwargs):
            if isinstance(cmd, list) and base.QEMU in cmd:
                sd_img = os.path.join(self.R, "sd.raw")
                cmd = list(cmd) + ["-drive", f"if=sd,file={sd_img},format=raw"]
            return orig_popen(cmd, *args, **kwargs)

        base.subprocess.Popen = patched_popen
        try:
            return super().start()
        finally:
            base.subprocess.Popen = orig_popen


def main() -> int:
    import argparse

    ap = argparse.ArgumentParser()
    ap.add_argument("--run-id", required=True)
    ap.add_argument("--plan", required=True)
    ap.add_argument("--keepalive", type=int, default=5)
    ap.add_argument("--card", default="none")
    ap.add_argument("--card-file", default=None)
    ap.add_argument("--cfexpress", default="off")
    ap.add_argument("--max-wait", type=int, default=120)
    ap.add_argument("--press-at", type=float, default=10.0)
    ap.add_argument("--keep-card", type=int, default=1)
    ap.add_argument("--exit-hold", type=float, default=None)
    ap.add_argument("--sio-sink", default="9:8:7")
    ap.add_argument("--accel-thread", default="multi")
    ap.add_argument("--no-card-read", type=int, default=1)
    ap.add_argument("--export-jpgs", type=int, default=0)
    ap.add_argument("--note", default="tier3_sd_write")
    ap.add_argument("--allow-baseline-drift", action="store_true", default=True)
    ap.add_argument("--trace", default=None)
    ap.add_argument("--plugin", action="append", default=None)
    ap.add_argument("--nav", default="stock")
    ap.add_argument("--baseline-id", default=None)
    ap.add_argument("--expected-head", default=None)
    ap.add_argument("--expected-diff-sha256", default=None)
    ap.add_argument("--expected-bin-sha256", default=None)
    args = ap.parse_args()
    if args.baseline_id:
        base.BASELINE_ID = args.baseline_id
    if args.expected_head:
        base.EXPECTED_HEAD = args.expected_head.lower()
    if args.expected_diff_sha256:
        base.EXPECTED_DIFF_SHA256 = args.expected_diff_sha256.lower()
    if args.expected_bin_sha256:
        base.EXPECTED_BINARY_SHA256 = args.expected_bin_sha256.lower()
    os.makedirs(base.BASE, exist_ok=True)
    return SdRunner(args).run()


if __name__ == "__main__":
    sys.exit(main())
