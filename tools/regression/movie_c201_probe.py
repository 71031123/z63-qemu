#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Standalone C2.01 movie-recording probe (PTP 0x9435(1)/0x920A/0x920B).

Why this exists
---------------
`tier3_guest_acceptance.case_movie_hook` originally waited for the C2.00
LiveView word `0xa03d817b0 == 2`. On C2.01 that address reads 0, so the
readiness check timed out even though movie LiveView had started. The harness
now accepts the `Z9_152C_CONFIG ... value=5` / `Z9_1530_CONFIG ... value=4`
ACK handshake as an alternative readiness criterion, so `--cases movie`
works on both firmware versions.

This standalone probe keeps the same flow but prints the readiness counters
explicitly and writes a JSON report; it is handy for investigating movie-mode
readiness without running the whole three-tier suite.

Usage (from the repository root, Linux/WSL):

    python3 tools/regression/movie_c201_probe.py \
        --qemu-bin build/qemu-system-aarch64 \
        --lab-dir . --q-dir . \
        --assets-dir /path/to/c201_assets \
        --out /tmp/movie_c201_probe.json

The asset directory must contain `bios.bi`, `loader.bin`, `mcu.bi`,
`bars.raw`, `nand.img` and `snor.bin` (same layout as `stage-assets/`).
This probe does not inject audio, so `media_verifier` reports the audio
stream as silent (`media_pass=0/1`) while the video track is valid.
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import tier3_guest_acceptance as t3  # noqa: E402
from qmp_client import QMPClient, QemuSlotLock, terminate_process, wait_for_socket  # noqa: E402

ACK_152C = "Z9_152C_CONFIG bank=0 offset=1c value=5"
ACK_1530 = "Z9_1530_CONFIG addr=1530001c value=4"


def read_text(p: Path) -> str:
    return p.read_text(encoding="utf-8", errors="replace") if p.is_file() else ""


def main() -> int:
    ap = argparse.ArgumentParser(description="C2.01 movie recording probe")
    ap.add_argument("--qemu-bin", type=Path, default=Path("build/qemu-system-aarch64"))
    ap.add_argument("--lab-dir", type=Path, default=HERE.parent.parent)
    ap.add_argument("--q-dir", type=Path, default=HERE.parent.parent)
    ap.add_argument("--assets-dir", type=Path, default=None)
    ap.add_argument("--out", type=Path, default=Path("movie_c201_probe_result.json"))
    a = ap.parse_args()

    qemu = a.qemu_bin.resolve()
    lab = a.lab_dir.resolve()
    qdir = a.q_dir.resolve()
    assets = (a.assets_dir or Path(os.environ.get("Z63_REG_ASSETS_DIR", "")) or (lab / "stage-assets")).resolve()
    if not (assets / "bios.bi").is_file():
        ap.error(f"assets dir has no bios.bi: {assets}")
    t3.resolve_assets_dir = lambda _lab: assets

    run_dir = t3.prepare_run_dir(lab, "movie_ptp_c201probe")
    usb_sock = run_dir / "usb.sock"
    base_props = t3._load_z9lab_default_props(qdir, qemu)
    movie_rec_extra = [
        "raw-pipeline-151c-completion-model=on",
        "video-main-output-model=on",
        "wave5-vpu-model=on",
        "wave5-host-codec-diagnostic=on",
        "wave5-host-decoder-diagnostic=on",
        "wave5-lossless=off",
        "wave5-irq=120",
    ]
    merged, seen = [], set()
    for item in base_props + t3.MOVIE_LIVEVIEW_OPTIN_PROPS + movie_rec_extra:
        k = item.split("=", 1)[0]
        if k in seen:
            merged = [x for x in merged if x.split("=", 1)[0] != k]
        seen.add(k)
        merged.append(item)
    props_str = ";".join(merged)
    cmd = t3.build_guest_cmd(
        qemu,
        lab,
        run_dir,
        thread="multi",
        use_qmp=True,
        usb_tether_sock=usb_sock,
        extra_machine_props=f"audio-codec=on,z9-capture-props={props_str}",
    )
    stderr_path = run_dir / "stderr.log"
    proc = None
    rc_mode = rc_start = rc_stop = 0
    int_events_count = 0
    lv_ready = False
    lv_word_last = ""
    a152 = a1530 = 0
    wave5_mid = {}
    result = {
        "script": str(Path(__file__).resolve()),
        "qemu": str(qemu),
        "assets": str(assets),
        "run_dir": str(run_dir),
        "steps": {},
    }
    try:
        with QemuSlotLock(label="movie_c201probe") as slot:
            with stderr_path.open("wb") as err_fp:
                proc = t3._spawn_qemu(cmd, slot, cwd=str(run_dir), stdout=subprocess.DEVNULL, stderr=err_fp)
                wait_for_socket(run_dir / "qmp.sock", timeout_s=15.0, proc=proc)
                t0 = time.monotonic()
                while time.monotonic() - t0 < 40.0:
                    if proc.poll() is not None:
                        raise RuntimeError(f"QEMU exited early rc={proc.returncode}")
                    if t3.analyze_ppm(run_dir / "frame.ppm").get("non_black"):
                        break
                    time.sleep(0.3)
                with QMPClient(run_dir / "qmp.sock") as qmp:
                    time.sleep(4.0)
                    qmp.qom_set("/machine", "usb-cable", True)
                    time.sleep(3.0)
                    from ptp_remote import open_ptp_with_retry  # type: ignore

                    p = open_ptp_with_retry(usb_sock, poll_int=True, retries=3, import_retries=15, retry_delay_s=2.0)
                    try:
                        qmp.qom_set("/machine", "mcu-keys", "mode=M:lever=photo:half")
                        time.sleep(0.3)
                        qmp.qom_set("/machine", "mcu-keys", "mode=M:lever=video")
                        z9_path = None
                        for cand in ("/machine/z9lab", "/machine/unattached/z9lab"):
                            try:
                                qmp.command("qom-get", path=cand, property="video-main-output-state")
                                z9_path = cand
                                break
                            except Exception:
                                pass
                        # Readiness: 152C/1530 ACK counters (C2.01 does not mirror
                        # the C2.00-only PA word 0xa03d817b0 == 2).
                        for _ in range(60):
                            time.sleep(0.5)
                            txt = read_text(stderr_path)
                            a152 = txt.count(ACK_152C)
                            a1530 = txt.count(ACK_1530)
                            try:
                                hmp_lv = str(
                                    qmp.command(
                                        "human-monitor-command",
                                        **{"command-line": "xp /1wx 0xa03d817b0"},
                                    )
                                )
                                lv_word_last = " ".join(hmp_lv.split())[-60:]
                            except Exception:
                                pass
                            if a152 >= 5 and a1530 >= 5:
                                lv_ready = True
                                break
                        qmp.qom_set("/machine", "mcu-keys", "")
                        time.sleep(0.2)
                        result["steps"]["readiness"] = {
                            "152C_ACK": a152,
                            "1530_ACK": a1530,
                            "lv_word_last": lv_word_last,
                            "ready": lv_ready,
                        }
                        if not lv_ready:
                            raise RuntimeError("Movie LiveView not ready (ACK-based)")
                        time.sleep(2.0)

                        rc_mode, _, _ = p.transaction(0x9435, (1,))
                        result["steps"]["0x9435"] = hex(rc_mode)
                        if rc_mode == 0x2001:
                            for att in range(5):
                                rc_start, _, _ = p.transaction(0x920A, ())
                                if rc_start == 0x2001:
                                    break
                                time.sleep(1.0)
                            result["steps"]["0x920A"] = hex(rc_start)
                        if rc_start == 0x2001:
                            t_rec0 = time.monotonic()
                            while time.monotonic() - t_rec0 < 25.0:
                                time.sleep(1.0)
                                if proc.poll() is not None:
                                    raise RuntimeError(f"QEMU exited during REC rc={proc.returncode}")
                                if z9_path:
                                    try:
                                        w5_raw = qmp.command("qom-get", path=z9_path, property="wave5-vpu-state")
                                        w5_d = json.loads(w5_raw) if isinstance(w5_raw, str) and w5_raw.startswith("{") else {}
                                        wave5_mid = w5_d
                                        if int(w5_d.get("pics", 0)) >= 30:
                                            break
                                    except Exception:
                                        pass
                            result["steps"]["wave5_during"] = {
                                k: wave5_mid.get(k)
                                for k in ("pics", "output_bytes", "booted", "created")
                                if k in wave5_mid
                            }
                            rc_stop, _, _ = p.transaction(0x920B, ())
                            result["steps"]["0x920B"] = hex(rc_stop)
                            if z9_path:
                                for _ in range(30):
                                    time.sleep(1.0)
                                    if proc.poll() is not None:
                                        raise RuntimeError(f"QEMU exited during STOP flush rc={proc.returncode}")
                                    try:
                                        w5_raw = qmp.command("qom-get", path=z9_path, property="wave5-vpu-state")
                                        w5_d = json.loads(w5_raw) if isinstance(w5_raw, str) and w5_raw.startswith("{") else {}
                                        if not w5_d.get("booted"):
                                            break
                                    except Exception:
                                        pass
                            time.sleep(2.5)
                        try:
                            p.transaction(0x9435, (0,))
                        except Exception:
                            pass
                        int_events_count = len(p.int_events)
                        try:
                            p.close_session()
                        except Exception:
                            pass
                    finally:
                        try:
                            p.close()
                        except Exception:
                            pass
                    qmp.quit()
                proc.wait(timeout=10.0)
    except Exception as exc:  # noqa: BLE001
        result["error"] = repr(exc)
    finally:
        if proc is not None:
            terminate_process(proc)

    err_txt = read_text(stderr_path)
    unmapped = err_txt.count("Z63_UNMAPPED")
    extracted = t3._extract_card_files(run_dir / "cf.raw", run_dir / "extracted", qdir)
    movs = [p for p in extracted if p.suffix.lower() in {".mov", ".mp4"} and p.stat().st_size > 4096]
    verdicts = [t3.verify_video(p) for p in movs]
    result.update(
        {
            "rc_mode": hex(rc_mode),
            "rc_start": hex(rc_start),
            "rc_stop": hex(rc_stop),
            "int_events": int_events_count,
            "unmapped": unmapped,
            "movs": [str(p) for p in movs],
            "music": [v.get("size_bytes") for v in verdicts],
            "media_verification": verdicts,
        }
    )
    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_text(json.dumps(result, ensure_ascii=False, indent=1), encoding="utf-8")
    brief = {k: v for k, v in result.items() if k != "media_verification"}
    print(json.dumps(brief, ensure_ascii=False, indent=1))
    for v in verdicts:
        print(
            "MEDIA:",
            "pass=", v.get("pass"),
            "size=", v.get("size_bytes"),
            "codecs=", v.get("codecs"),
            "errors=", v.get("errors"),
        )
        fs = v.get("ffprobe", {}).get("streams", [])
        if fs:
            vs = [s for s in fs if s.get("codec_type") == "video"]
            if vs:
                print(
                    "VIDEO:",
                    vs[0].get("codec_name"),
                    vs[0].get("profile"),
                    f"{vs[0].get('width')}x{vs[0].get('height')}",
                    vs[0].get("pix_fmt"),
                    vs[0].get("r_frame_rate"),
                    "frames=", vs[0].get("nb_frames"),
                )
        stat = v.get("decoded_frame_stats") or {}
        print("DECODE:", "valid=", stat.get("valid"), "non_black=", stat.get("non_black"), "mean_luma=", stat.get("mean_luma"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
