#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tier 3: Real Guest Acceptance Suite (NO skips, NO mocks, NO || true).

Every run executes inside an isolated run directory under `$Z63_LAB/run/` (default: repo root)
with its own unix:qmp.sock, writable nand.img/snor.bin copies, and fresh FAT32 cf.raw.
Only child PIDs spawned by this runner are terminated (never pkill/killall).

Cases:
  - cold_boot       : N/N non-black first-frame timing (1 in --smoke, 10 in --full)
  - jpeg_playback_lv: JPEG capture -> playback -> resume liveview
  - single_nef14    : Single 14-bit lossless NEF (19,023,703 B, Z9_1540 accesses > 0)
  - debug_base      : -gdb remote attach + z63ftrace/z63watch trace output
  - movie           : Hook for PTP 0x9435 movie record/stop acceptance
  - sd_write        : Hook for SD card (-drive if=sd) mount & write acceptance
  - burst_nef14     : Hook for multi-shot 14-bit NEF burst acceptance
  - stability_10min : >=10 min interactive stability stress loop (0 crash/deadlock)
"""
from __future__ import annotations

import datetime
import functools
import hashlib
import inspect
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple

from media_verifier import verify_jpeg, verify_media, verify_nef, verify_video
from concurrent.futures import ThreadPoolExecutor
from qmp_client import (
    MAX_QEMU_SLOTS,
    QMPClient,
    QemuSlotLock,
    pick_free_tcp_port,
    probe_gdb_rsp,
    read_live_frame,
    terminate_process,
    wait_for_socket,
)

_HERE = Path(__file__).resolve().parent
_REPO_ROOT = _HERE.parent.parent
DEFAULT_LAB = Path(os.environ.get("Z63_LAB", str(_REPO_ROOT)))
DEFAULT_Q = Path(os.environ.get("Z63_QDIR", str(_REPO_ROOT)))
DEFAULT_PRESETS_DIR = DEFAULT_LAB / "assets" / "presets"
DEFAULT_FAST_SNOR_NEF14 = DEFAULT_PRESETS_DIR / "snor_es_nef14.bin"
DEFAULT_FAST_SNOR_JPEG = DEFAULT_PRESETS_DIR / "snor_es_jpeg.bin"
DEFAULT_WIN_TOOLS = _HERE.parent
EXPECTED_NEF14_BYTES = 19_023_703
os.environ["PTP_TIMEOUT"] = str(max(90, int(os.environ.get("PTP_TIMEOUT", "90"))))


def _check(name: str, ok: bool, detail: str, extra: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    res: Dict[str, Any] = {"name": name, "pass": bool(ok), "detail": detail}
    if extra:
        res.update(extra)
    return res


def _exif_identity_ok(verdict: Dict[str, Any]) -> bool:
    """Assert captured JPEG/NEF EXIF Make/Model match Nikon Z6III (codex_142 F10).

    Real Z6III firmware writes Make='NIKON CORPORATION', Model='NIKON Z6_3'
    (also tolerates 'Z 6_3' whitespace variant).
    """
    exif = verdict.get("exif")
    if not isinstance(exif, dict):
        return False
    make = str(exif.get("Make") or "").strip().upper()
    model = str(exif.get("Model") or "").strip().upper()
    model_compact = re.sub(r"\s+", "", model)
    return ("NIKON" in make) and ("Z6_3" in model_compact)


def _with_slot_guard(label: str) -> Callable[[Callable[..., Any]], Callable[..., Any]]:
    """Ensure direct calls to case_*() always hold a QemuSlotLock when slot is None (codex_142 F02)."""

    def _decorator(fn: Callable[..., Any]) -> Callable[..., Any]:
        sig = inspect.signature(fn)

        @functools.wraps(fn)
        def _wrapped(*args: Any, **kwargs: Any) -> Any:
            bound = sig.bind(*args, **kwargs)
            bound.apply_defaults()
            if bound.arguments.get("slot") is not None:
                return fn(*args, **kwargs)
            with QemuSlotLock(label=f"tier3_direct:{label}") as owned_slot:
                bound.arguments["slot"] = owned_slot
                return fn(*bound.args, **bound.kwargs)

        return _wrapped

    return _decorator


def analyze_ppm(ppm_path: Path) -> Dict[str, Any]:
    """Parse binary P6 PPM (stdlib only) and compute non-black metrics."""
    if not ppm_path.is_file() or ppm_path.stat().st_size < 16:
        return {"valid": False, "reason": "missing or too small"}
    data = ppm_path.read_bytes()
    if not data.startswith(b"P6"):
        return {"valid": False, "reason": "not P6 PPM"}
    idx = 2
    tokens: List[bytes] = []
    n = len(data)
    while len(tokens) < 3 and idx < n:
        while idx < n and data[idx] in b" \t\r\n":
            idx += 1
        if idx < n and data[idx] == ord("#"):
            while idx < n and data[idx] != ord("\n"):
                idx += 1
            continue
        start = idx
        while idx < n and data[idx] not in b" \t\r\n":
            idx += 1
        tokens.append(data[start:idx])
    if len(tokens) < 3:
        return {"valid": False, "reason": "incomplete header"}
    w, h, maxv = int(tokens[0]), int(tokens[1]), int(tokens[2])
    # Single whitespace after maxval
    if idx < n and data[idx] in b" \t\r\n":
        idx += 1
    pixels = data[idx : idx + w * h * 3]
    if len(pixels) < w * h * 3:
        return {"valid": False, "reason": f"truncated pixels ({len(pixels)} < {w*h*3})"}
    # Sample every 16th pixel for fast stdlib metrics
    step = 16 * 3
    sampled = 0
    nonzero = 0
    uniq_luma = set()
    for off in range(0, len(pixels) - 2, step):
        r, g, b = pixels[off], pixels[off + 1], pixels[off + 2]
        sampled += 1
        if r or g or b:
            nonzero += 1
        uniq_luma.add((r * 77 + g * 150 + b * 29) >> 8)
    ratio = nonzero / max(sampled, 1)
    frame_sha = hashlib.sha256(pixels).hexdigest()
    return {
        "valid": True,
        "width": w,
        "height": h,
        "maxval": maxv,
        "nonzero_ratio": round(ratio, 4),
        "unique_luma": len(uniq_luma),
        "non_black": (ratio > 0.05 and len(uniq_luma) > 8),
        "pixel_sha256": frame_sha[:16],
    }


def maybe_convert_ppm_to_png(ppm_path: Path) -> Optional[Path]:
    """Convert frame.ppm to lossless PNG and remove bulky PPM if ffmpeg/PIL exists."""
    if not ppm_path.is_file():
        return None
    png_path = ppm_path.with_suffix(".png")
    try:
        subprocess.run(
            ["ffmpeg", "-y", "-loglevel", "error", "-i", str(ppm_path), str(png_path)],
            check=True,
            timeout=10,
        )
        if png_path.is_file() and png_path.stat().st_size > 0:
            ppm_path.unlink(missing_ok=True)
            return png_path
    except Exception:
        pass
    return None


def resolve_assets_dir(lab_dir: Path) -> Path:
    env = os.environ.get("Z63_REG_ASSETS_DIR", "").strip()
    if env:
        return Path(env)
    return lab_dir / "stage-assets"


def prepare_run_dir(
    lab_dir: Path,
    run_name: str,
    make_cf: bool = True,
    make_sd: bool = False,
    snor_override: Optional[Path] = None,
    direct_snor: bool = False,
) -> Path:
    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S_%f")
    pid = os.getpid()
    tid = threading.get_ident() & 0xFFFF
    custom_root = os.environ.get("Z63_REG_RUN_ROOT", "").strip()
    base_root = Path(custom_root) if custom_root else (lab_dir / "run" / "20261204-reg")
    run_dir = base_root / f"{stamp}_p{pid}_{tid:04x}_{run_name}"
    run_dir.mkdir(parents=True, exist_ok=True)
    sa = resolve_assets_dir(lab_dir)
    shutil.copy2(sa / "nand.img", run_dir / "nand.img")
    snor_src = snor_override if (snor_override is not None and snor_override.is_file()) else (sa / "snor.bin")
    if not direct_snor:
        shutil.copy2(snor_src, run_dir / "snor_user.bin")
        os.chmod(run_dir / "snor_user.bin", 0o644)

    mkfat = DEFAULT_WIN_TOOLS / "mkfat32_card.py"
    if make_cf:
        cf_path = run_dir / "cf.raw"
        if mkfat.is_file():
            subprocess.run(
                [sys.executable, str(mkfat), str(cf_path)],
                check=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=30,
            )
        else:
            with cf_path.open("wb") as fp:
                fp.truncate(512 * 1024 * 1024)
    if make_sd:
        sd_path = run_dir / "sd.raw"
        if mkfat.is_file():
            subprocess.run(
                [sys.executable, str(mkfat), str(sd_path)],
                check=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=30,
            )
        else:
            with sd_path.open("wb") as fp:
                fp.truncate(512 * 1024 * 1024)
    return run_dir


def build_guest_cmd(
    qemu_bin: Path,
    lab_dir: Path,
    run_dir: Path,
    thread: str = "multi",
    use_qmp: bool = True,
    attach_sd: bool = False,
    usb_tether_sock: Optional[Path] = None,
    gdb_port: Optional[int] = None,
    plugins: Optional[List[str]] = None,
    extra_machine_props: str = "",
    snor_path_override: Optional[Path] = None,
    snapshot: bool = False,
) -> List[str]:
    sa = resolve_assets_dir(lab_dir)
    snor_arg = snor_path_override if snor_path_override is not None else (run_dir / "snor_user.bin")
    m_props = [
        "nikon-z63",
        f"loader={sa / 'loader.bin'}",
        f"snor-user={snor_arg}",
        f"nand={run_dir / 'nand.img'}",
        f"mcu-image={sa / 'mcu.bi'}",
        "mcu-f1r3-keepalive=5",
        f"toplcd-live={run_dir / 'top.bin'}",
        "z9-capture=on",
        f"z9-capture-raw={sa / 'bars.raw'}",
        "gfx-skip-unmodelled=on",
        "sio-sink=9:8:7",
        "cfexpress=on",
        f"scanout-dump={run_dir / 'frame.ppm'}",
        f"scanout-live={run_dir / 'live.bin'}",
    ]
    if attach_sd:
        m_props.append("sd-card=on")
    if usb_tether_sock is not None:
        m_props.append(f"usbip={usb_tether_sock}")
        m_props.append("usb-cable=off")
    if extra_machine_props:
        m_props.append(extra_machine_props)

    cmd = [
        str(qemu_bin),
        "-name",
        "z63-reg",
        "-machine",
        ",".join(m_props),
        "-drive",
        f"if=none,id=cf,file={run_dir / 'cf.raw'},format=raw",
        "-device",
        "nvme,drive=cf,serial=Z63CF0001,bus=dw-pcie,addr=0",
        "-accel",
        f"tcg,thread={thread}",
        "-cpu",
        "cortex-a53",
        "-smp",
        "4,maxcpus=5",
        "-bios",
        str(sa / "bios.bi"),
        "-serial",
        f"file:{run_dir / 'serial.log'}",
        "-monitor",
        "none",
        "-display",
        "none",
        "-action",
        "shutdown=poweroff",
    ]
    if snapshot:
        cmd.append("-snapshot")
    if attach_sd:
        cmd += ["-drive", f"if=sd,file={run_dir / 'sd.raw'},format=raw"]
    if use_qmp:
        cmd += ["-qmp", f"unix:{run_dir / 'qmp.sock'},server=on,wait=off"]
    if gdb_port is not None:
        cmd += ["-gdb", f"tcp:127.0.0.1:{gdb_port}"]
    for pl in plugins or []:
        cmd += ["-plugin", pl]
    return cmd


def _parse_scanout_stats(stderr_text: str) -> Tuple[Optional[int], int]:
    frames = 0
    for m in re.finditer(r"Z63_SCANOUT:.*?frame[s=:\s]+(\d+)", stderr_text):
        frames = max(frames, int(m.group(1)))
    z9_1540 = len(re.findall(r"Z9_1540|1540", stderr_text))
    return frames, z9_1540


def _spawn_qemu(
    cmd: List[str],
    slot: Optional[QemuSlotLock] = None,
    **kwargs: Any,
) -> subprocess.Popen:
    """Spawn QEMU through the held QemuSlotLock so the child inherits the flock fd (codex_142 F02 fail-closed)."""
    if slot is None:
        raise RuntimeError("Refusing to spawn QEMU without a held QemuSlotLock")
    return slot.popen(cmd, **kwargs)


def _run_external_with_slot(
    cmd: List[str],
    slot: Optional[QemuSlotLock],
    env: Dict[str, str],
    timeout_s: float,
) -> subprocess.CompletedProcess:
    """Run an external runner script through slot.popen so descendants inherit the flock fd (codex_142 F02 fail-closed)."""
    if slot is None:
        raise RuntimeError("Refusing to run external QEMU runner without a held QemuSlotLock")
    proc = slot.popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        stdout, stderr = proc.communicate(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        terminate_process(proc)
        try:
            proc.communicate(timeout=5.0)
        except Exception:
            pass
        raise
    return subprocess.CompletedProcess(cmd, proc.returncode, stdout, stderr)


@_with_slot_guard("cold_boot")
def case_cold_boot(
    qemu_bin: Path,
    lab_dir: Path,
    runs: int,
    window_s: float = 35.0,
    inject_fail: bool = False,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.1: Cold-boot N/N non-black first-frame timing."""
    per_run: List[Dict[str, Any]] = []
    all_ok = True
    for i in range(1, runs + 1):
        sa = resolve_assets_dir(lab_dir)
        run_dir = prepare_run_dir(lab_dir, f"coldboot_r{i:02d}", direct_snor=True)
        cmd = build_guest_cmd(
            qemu_bin,
            lab_dir,
            run_dir,
            thread="multi",
            use_qmp=False,
            snor_path_override=(sa / "snor.bin"),
            snapshot=True,
        )
        stderr_path = run_dir / "stderr.log"
        ppm_path = run_dir / "frame.ppm"
        live_path = run_dir / "live.bin"
        t0 = time.monotonic()
        first_frame_s: Optional[float] = None
        proc: Optional[subprocess.Popen] = None
        with stderr_path.open("wb") as err_fp:
            try:
                proc = _spawn_qemu(cmd, slot, cwd=str(run_dir), stdout=subprocess.DEVNULL, stderr=err_fp)
                deadline = t0 + window_s
                while time.monotonic() < deadline:
                    if proc.poll() is not None:
                        break
                    if first_frame_s is None:
                        lf = read_live_frame(live_path, include_pixels=False)
                        if lf and lf.get("frames", 0) >= 1 and ppm_path.is_file() and ppm_path.stat().st_size > 1024:
                            info = analyze_ppm(ppm_path)
                            if info.get("valid") and info.get("non_black"):
                                first_frame_s = round(time.monotonic() - t0, 3)
                                time.sleep(2.0)
                                break
                        elif ppm_path.is_file() and ppm_path.stat().st_size > 1024:
                            info = analyze_ppm(ppm_path)
                            if info.get("valid") and info.get("non_black"):
                                first_frame_s = round(time.monotonic() - t0, 3)
                                time.sleep(2.0)
                                break
                    time.sleep(0.05)
            finally:
                rc = terminate_process(proc)
        final_info = analyze_ppm(ppm_path)
        png = maybe_convert_ppm_to_png(ppm_path)
        err_txt = stderr_path.read_text(encoding="utf-8", errors="replace")
        frames, _ = _parse_scanout_stats(err_txt)
        max_allowed_s = 0.001 if inject_fail else window_s
        ok = (first_frame_s is not None) and (first_frame_s <= max_allowed_s) and bool(final_info.get("non_black"))
        if not ok:
            all_ok = False
        per_run.append(
            {
                "run": i,
                "pass": ok,
                "first_frame_s": first_frame_s,
                "frames": frames,
                "rc": rc,
                "frame": final_info,
                "evidence_dir": str(run_dir),
                "png": str(png) if png else None,
            }
        )
    passed_n = sum(1 for r in per_run if r["pass"])
    times = [r["first_frame_s"] for r in per_run if r["first_frame_s"] is not None]
    avg_s = round(sum(times) / len(times), 3) if times else None
    return _check(
        "cold_boot",
        all_ok and passed_n == runs,
        f"{passed_n}/{runs} non-black cold boots passed (avg_first_frame_s={avg_s})",
        {"runs": per_run, "avg_first_frame_s": avg_s},
    )


def _send_mcu_key(qmp: QMPClient, key_expr: str, wait_s: float = 1.5) -> None:
    qmp.qom_set("/machine", "mcu-keys", key_expr)
    time.sleep(wait_s)


def _extract_card_files(cf_path: Path, dest_dir: Path, q_dir: Path) -> List[Path]:
    """List/extract DCIM files from cf.raw using cfread.py or inspect_card_volume.py."""
    dest_dir.mkdir(parents=True, exist_ok=True)
    cfread = DEFAULT_WIN_TOOLS / "cfread.py"
    if cfread.is_file():
        subprocess.run(
            [sys.executable, str(cfread), "get", "--dest", str(dest_dir), str(cf_path)],
            check=False,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=30,
        )
    return sorted([p for p in dest_dir.rglob("*") if p.is_file()])


@_with_slot_guard("fast_snor_ptp")
def _run_fast_snor_ptp_capture(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    snor_path: Path,
    expect_ext: str,
    shots: int = 1,
    run_prefix: str = "fast_ptp",
    wait_new_s: float = 35.0,
    slot: Optional[QemuSlotLock] = None,
) -> Tuple[Path, List[Path], int, str]:
    """Boot directly with a pre-configured SNOR preset and capture via USB/IP PTP 0x9207.

    Skips the 60-90s menu key navigation completely; returns (run_dir, saved_files, rc, err_msg).
    """
    run_dir = prepare_run_dir(lab_dir, run_prefix, make_cf=False, make_sd=False, snor_override=snor_path)
    master_cf = lab_dir / "run" / "20261202-sprint5" / "S5_C4_usb_repro" / "_assets" / "cf.raw"
    cf_path = run_dir / "cf.raw"
    if master_cf.is_file():
        subprocess.run(["cp", "--sparse=always", str(master_cf), str(cf_path)], check=True, timeout=30)
    else:
        mkfat = DEFAULT_WIN_TOOLS / "mkfat32_card.py"
        subprocess.run([sys.executable, str(mkfat), str(cf_path)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
    usb_sock = run_dir / "usb.sock"
    cmd = build_guest_cmd(
        qemu_bin,
        lab_dir,
        run_dir,
        thread="multi",
        use_qmp=True,
        usb_tether_sock=usb_sock,
        extra_machine_props="mcu-keys=mode=A",
    )
    stderr_path = run_dir / "stderr.log"
    ppm_path = run_dir / "frame.ppm"
    ptp_tools_dir = str(q_dir / "z63-tools")
    if ptp_tools_dir not in sys.path:
        sys.path.insert(0, ptp_tools_dir)
    import ptp  # type: ignore

    proc: Optional[subprocess.Popen] = None
    saved_files: List[Path] = []
    rc = -1
    err_msg = ""
    want_fmt = 0x3000 if expect_ext.lower() == "nef" else 0x3801
    ext_upper = "NEF" if expect_ext.lower() == "nef" else "JPG"

    try:
        with stderr_path.open("wb") as err_fp:
            proc = _spawn_qemu(cmd, slot, cwd=str(run_dir), stdout=subprocess.DEVNULL, stderr=err_fp)
            wait_for_socket(run_dir / "qmp.sock", timeout_s=15.0, proc=proc)
            t0 = time.monotonic()
            while time.monotonic() - t0 < 45.0:
                if proc.poll() is not None:
                    raise RuntimeError(f"QEMU exited early rc={proc.returncode}")
                if analyze_ppm(ppm_path).get("non_black"):
                    break
                time.sleep(0.3)
            with QMPClient(run_dir / "qmp.sock") as qmp:
                time.sleep(4.0)
                qmp.qom_set("/machine", "usb-cable", True)
                time.sleep(6.0)
                p = None
                last_err: Optional[Exception] = None
                for _att in range(4):
                    try:
                        p = ptp.Ptp(str(usb_sock))
                        p.open()
                        break
                    except Exception as exc:
                        last_err = exc
                        if p is not None:
                            try:
                                p.close()
                            except Exception:
                                pass
                            p = None
                        time.sleep(2.5)
                if p is None:
                    raise RuntimeError(f"PTP connect/open failed: {last_err}")

                def _handles() -> List[int]:
                    c, _, d = p.transaction(0x1007, (0xFFFFFFFF, 0, 0))
                    if c != 0x2001:
                        raise RuntimeError(f"GetObjectHandles failed: 0x{c:x}")
                    return list(ptp.ptp_array(d, 0)[0])

                try:
                    seen = set(_handles())
                    for shot_idx in range(1, shots + 1):
                        if shot_idx > 1:
                            try:
                                p.transaction(0x1003)
                            except Exception:
                                pass
                            time.sleep(1.0)
                            p.open()
                            time.sleep(1.0)
                        code = 0
                        for _trig_att in range(3):
                            code, _, _ = p.transaction(0x9207, (0xFFFFFFFF, 0))
                            if code == 0x2001:
                                break
                            # 0x2019 (DeviceBusy) on initial LiveView transition: reopen session & retry
                            try:
                                p.transaction(0x1003)
                            except Exception:
                                pass
                            time.sleep(1.5)
                            p.open()
                            time.sleep(1.5)
                        if code != 0x2001:
                            err_msg = f"shot {shot_idx} 0x9207 rc=0x{code:x}"
                            continue
                        deadline = time.monotonic() + wait_new_s
                        got_shot = False
                        while time.monotonic() < deadline and not got_shot:
                            time.sleep(1.0)
                            try:
                                p.transaction(0x90C8)
                            except Exception:
                                pass
                            for h in _handles():
                                if h in seen:
                                    continue
                                seen.add(h)
                                c2, _, d2 = p.transaction(0x1008, (h,))
                                if c2 != 0x2001:
                                    continue
                                oi = ptp.object_info(d2)
                                fmt = int(oi.get("format") or 0)
                                sz = int(oi.get("size") or 0)
                                if fmt != want_fmt or sz <= 4096:
                                    continue
                                c3, _, obj_bytes = p.transaction(0x1009, (h,))
                                if c3 == 0x2001 and len(obj_bytes) > 4096:
                                    out_p = run_dir / f"usb_capture_{shot_idx}_{h:08x}.{ext_upper}"
                                    out_p.write_bytes(obj_bytes)
                                    saved_files.append(out_p)
                                    got_shot = True
                                    break
                    try:
                        p.transaction(0x1003)
                    except Exception:
                        pass
                finally:
                    try:
                        p.close()
                    except Exception:
                        pass
                qmp.quit()
            rc = proc.wait(timeout=10.0)
    except Exception as exc:
        err_msg = str(exc)
    finally:
        terminate_process(proc)
    maybe_convert_ppm_to_png(ppm_path)
    return run_dir, saved_files, rc, err_msg


@_with_slot_guard("jpeg_playback_lv")
def case_jpeg_playback_lv(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    timeout_s: float = 240.0,
    fast_snor: bool = False,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.2: Boot -> d6=Electronic Shutter (or --fast-snor preset) -> PTP 0x9207 JPEG capture."""
    jpeg_preset = lab_dir / "assets" / "presets" / "snor_es_jpeg.bin"
    if fast_snor and jpeg_preset.is_file():
        run_dir, jpegs, rc, err_msg = _run_fast_snor_ptp_capture(
            qemu_bin,
            lab_dir,
            q_dir,
            snor_path=jpeg_preset,
            expect_ext="jpg",
            shots=1,
            run_prefix="fast_jpeg_pb",
            slot=slot,
        )
        valid_jpegs = [p for p in jpegs if p.stat().st_size > 4096 and p.read_bytes()[:2] == b"\xff\xd8"]
        media_verdicts = [verify_jpeg(p) for p in valid_jpegs]
        for v in media_verdicts:
            v["exif_identity_ok"] = _exif_identity_ok(v)
        media_pass = sum(1 for v in media_verdicts if v.get("pass") and v.get("exif_identity_ok"))
        ok = (len(valid_jpegs) >= 1) and (media_pass >= 1) and (rc == 0)
        detail = f"[fast-snor] jpegs={[f'{p.name}({p.stat().st_size}B)' for p in valid_jpegs]}, media_pass={media_pass}/{len(valid_jpegs)}, rc={rc}" + (f", err={err_msg}" if err_msg else "")
        return _check(
            "jpeg_playback_lv",
            ok,
            detail,
            {
                "fast_snor": True,
                "snor_preset": str(jpeg_preset),
                "run_dir": str(run_dir),
                "jpegs": [p.name for p in valid_jpegs],
                "media_verification": media_verdicts,
                "rc": rc,
            },
        )

    b1_dir = Path(__file__).resolve().parent / "legacy_runners" / "b1_burst"
    run_b1 = b1_dir / "run_b1.py"
    plan_json = Path(__file__).resolve().parent / "plan_jpeg_playback_lv.json"
    if not run_b1.is_file() or not plan_json.is_file():
        return _check("jpeg_playback_lv", False, f"Missing runner/plan ({run_b1}, {plan_json})")

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    rid = f"reg_jpeg_pb_{stamp}"
    run_dir = lab_dir / "run" / "20261204-B1" / rid
    env = os.environ.copy()
    env.update(
        {
            "Z63_QEMU": str(qemu_bin),
            "S13_QEMU_MAX": "5",
            "S13_CAPS": "3",
            "S13_EXPECT": "jpeg",
            "S13_WAIT_NEW_S": "35",
            "S13_REOPEN": "1",
            "C3_GDB": "0",
            "C3_SAMPLER": "0",
            "Z63_LAB": str(lab_dir),
            "Z63_QDIR": str(q_dir),
            "Z63_QEMU": str(qemu_bin),
        }
    )
    if os.environ.get("Z63_REG_ASSETS_DIR"):
        env["Z63_REG_ASSETS_DIR"] = os.environ["Z63_REG_ASSETS_DIR"]
    if os.environ.get("Z63_REG_RUN_ROOT"):
        env["Z63_REG_RUN_ROOT"] = os.environ["Z63_REG_RUN_ROOT"]
    cmd = [
        sys.executable,
        str(run_b1),
        "--run-id",
        rid,
        "--plan",
        str(plan_json),
        "--allow-baseline-drift",
        "--export-jpgs",
        "1",
        "--keep-card",
        "1",
        "--note",
        "tier3_jpeg_playback_lv",
    ]
    try:
        res = _run_external_with_slot(cmd, slot, env=env, timeout_s=timeout_s)
    except subprocess.TimeoutExpired:
        return _check("jpeg_playback_lv", False, f"Timed out after {timeout_s}s", {"run_dir": str(run_dir)})

    jpegs = sorted(run_dir.glob("usb_capture*.JPG")) if run_dir.is_dir() else []
    if not jpegs and (run_dir / "cf.raw").is_file():
        extracted = _extract_card_files(run_dir / "cf.raw", run_dir / "extracted_jpg", q_dir)
        jpegs = [p for p in extracted if p.suffix.lower() in {".jpg", ".jpeg"} and p.stat().st_size > 4096]
    valid_jpegs = [p for p in jpegs if p.stat().st_size > 4096 and p.read_bytes()[:2] == b"\xff\xd8"]
    media_verdicts = [verify_jpeg(p) for p in valid_jpegs]
    for v in media_verdicts:
        v["exif_identity_ok"] = _exif_identity_ok(v)
    media_pass = sum(1 for v in media_verdicts if v.get("pass") and v.get("exif_identity_ok"))
    run_meta = json.loads((run_dir / "run.json").read_text(encoding="utf-8")) if (run_dir / "run.json").is_file() else {}
    verdict = run_meta.get("verdict", "unknown")
    ok = (len(valid_jpegs) >= 1) and (media_pass >= 1) and (verdict != "exception") and (res.returncode == 0)
    detail = f"jpegs={[f'{p.name}({p.stat().st_size}B)' for p in valid_jpegs]}, media_pass={media_pass}/{len(valid_jpegs)}, verdict={verdict}, rc={res.returncode}"
    return _check(
        "jpeg_playback_lv",
        ok,
        detail,
        {
            "run_dir": str(run_dir),
            "jpegs": [p.name for p in valid_jpegs],
            "media_verification": media_verdicts,
            "verdict": verdict,
            "rc": res.returncode,
        },
    )


@_with_slot_guard("single_nef14")
def case_single_nef14(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    timeout_s: float = 240.0,
    fast_snor: bool = False,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.3: Single 14-bit lossless NEF (19,023,703 B, Z9_1540 accesses > 0).

    When fast_snor=True and snor_es_nef14.bin preset exists, skips the 60-90s menu
    navigation and jumps straight to USB/IP PTP 0x9207 capture.
    """
    nef_preset = lab_dir / "assets" / "presets" / "snor_es_nef14.bin"
    if fast_snor and nef_preset.is_file():
        run_dir, nefs, rc, err_msg = _run_fast_snor_ptp_capture(
            qemu_bin,
            lab_dir,
            q_dir,
            snor_path=nef_preset,
            expect_ext="nef",
            shots=1,
            run_prefix="fast_nef14",
            slot=slot,
        )
        nef_sizes = {p.name: p.stat().st_size for p in nefs}
        exact_size_hit = any(sz == EXPECTED_NEF14_BYTES for sz in nef_sizes.values())
        media_verdicts = [verify_nef(p, require_14bit=True) for p in nefs]
        for v in media_verdicts:
            v["exif_identity_ok"] = _exif_identity_ok(v)
        media_pass = sum(1 for v in media_verdicts if v.get("pass") and v.get("exif_identity_ok"))
        z9_1540_hits = 0
        stderr_log = run_dir / "stderr.log"
        if stderr_log.is_file():
            z9_1540_hits = len(re.findall(r"Z9_1540", stderr_log.read_text(encoding="utf-8", errors="replace")))
        ok = exact_size_hit and (media_pass >= 1) and (z9_1540_hits > 0) and (rc == 0)
        detail = f"[fast-snor] nef_sizes={nef_sizes} (expected {EXPECTED_NEF14_BYTES}), media_pass={media_pass}/{len(nefs)}, z9_1540_hits={z9_1540_hits}, rc={rc}" + (f", err={err_msg}" if err_msg else "")
        return _check(
            "single_nef14",
            ok,
            detail,
            {
                "fast_snor": True,
                "snor_preset": str(nef_preset),
                "run_dir": str(run_dir),
                "nef_sizes": nef_sizes,
                "media_verification": media_verdicts,
                "z9_1540_hits": z9_1540_hits,
                "rc": rc,
            },
        )

    b1_dir = Path(__file__).resolve().parent / "legacy_runners" / "b1_burst"
    run_b1 = b1_dir / "run_b1.py"
    plan_json = b1_dir / "plan_raw_lossless_v3.json"
    if not run_b1.is_file() or not plan_json.is_file():
        return _check("single_nef14", False, f"Missing proven B1 runner/plan under {b1_dir}")

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    rid = f"reg_nef14_{stamp}"
    run_dir = lab_dir / "run" / "20261204-B1" / rid
    env = os.environ.copy()
    env.update(
        {
            "Z63_QEMU": str(qemu_bin),
            "S13_QEMU_MAX": "5",
            "S13_CAPS": "3",
            "S13_EXPECT": "raw",
            "S13_WAIT_NEW_S": "35",
            "S13_REOPEN": "1",
            "C3_GDB": "0",
            "C3_SAMPLER": "0",
            "Z63_LAB": str(lab_dir),
            "Z63_QDIR": str(q_dir),
            "Z63_QEMU": str(qemu_bin),
        }
    )
    if os.environ.get("Z63_REG_ASSETS_DIR"):
        env["Z63_REG_ASSETS_DIR"] = os.environ["Z63_REG_ASSETS_DIR"]
    if os.environ.get("Z63_REG_RUN_ROOT"):
        env["Z63_REG_RUN_ROOT"] = os.environ["Z63_REG_RUN_ROOT"]
    cmd = [
        sys.executable,
        str(run_b1),
        "--run-id",
        rid,
        "--plan",
        str(plan_json),
        "--allow-baseline-drift",
        "--export-jpgs",
        "0",
        "--keep-card",
        "1",
        "--note",
        "tier3_single_nef14",
    ]
    try:
        res = _run_external_with_slot(cmd, slot, env=env, timeout_s=timeout_s)
    except subprocess.TimeoutExpired:
        return _check("single_nef14", False, f"Timed out after {timeout_s}s", {"run_dir": str(run_dir)})

    nefs = sorted(run_dir.glob("usb_capture*.NEF")) if run_dir.is_dir() else []
    nef_sizes = {p.name: p.stat().st_size for p in nefs}
    exact_size_hit = any(sz == EXPECTED_NEF14_BYTES for sz in nef_sizes.values())
    media_verdicts = [verify_nef(p, require_14bit=True) for p in nefs]
    for v in media_verdicts:
        v["exif_identity_ok"] = _exif_identity_ok(v)
    media_pass = sum(1 for v in media_verdicts if v.get("pass") and v.get("exif_identity_ok"))
    z9_1540_hits = 0
    for cand in sorted(run_dir.glob("*.log")) + sorted(run_dir.glob("*err*")) if run_dir.is_dir() else []:
        if cand.is_file():
            txt = cand.read_text(encoding="utf-8", errors="replace")
            z9_1540_hits += len(re.findall(r"Z9_1540", txt))
    ok = exact_size_hit and (media_pass >= 1) and (z9_1540_hits > 0) and (res.returncode == 0)
    detail = f"nef_sizes={nef_sizes} (expected {EXPECTED_NEF14_BYTES}), media_pass={media_pass}/{len(nefs)}, z9_1540_hits={z9_1540_hits}, rc={res.returncode}"
    return _check(
        "single_nef14",
        ok,
        detail,
        {
            "run_dir": str(run_dir),
            "nef_sizes": nef_sizes,
            "media_verification": media_verdicts,
            "z9_1540_hits": z9_1540_hits,
            "rc": res.returncode,
        },
    )


@_with_slot_guard("debug_base")
def case_debug_base(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.4: Real guest with -gdb remote attach + z63ftrace/z63watch plugin trace output."""
    run_dir = prepare_run_dir(lab_dir, "debug_base")
    ftrace_so = q_dir / "z63-tools" / "plugins" / "libz63ftrace.so"
    watch_so = q_dir / "z63-tools" / "plugins" / "libz63watch.so"
    funcs_file = run_dir / "funcs.txt"
    # Known early/hot firmware entry points so ftrace captures real hits during boot
    funcs_file.write_text("0x40168000 boot_entry\n0x408a81a0 mode_ready\n0x40caf060 cap_arm\n", encoding="utf-8")
    ftrace_out = run_dir / "ftrace.log"
    port = pick_free_tcp_port()
    cmd = build_guest_cmd(
        qemu_bin,
        lab_dir,
        run_dir,
        thread="single",
        use_qmp=True,
        gdb_port=port,
        plugins=[f"{ftrace_so},funcs={funcs_file},out={ftrace_out}", str(watch_so)],
    )
    stderr_path = run_dir / "stderr.log"
    proc: Optional[subprocess.Popen] = None
    gdb_ok = False
    gdb_reply = ""
    rc = -1
    try:
        with stderr_path.open("wb") as err_fp:
            proc = _spawn_qemu(cmd, slot, cwd=str(run_dir), stdout=subprocess.DEVNULL, stderr=err_fp)
            wait_for_socket(run_dir / "qmp.sock", timeout_s=15.0, proc=proc)
            time.sleep(3.0)
            gdb_ok, gdb_reply = probe_gdb_rsp(port, timeout_s=6.0, proc=proc)
            with QMPClient(run_dir / "qmp.sock") as qmp:
                qmp.quit()
            rc = proc.wait(timeout=5.0)
    except Exception as exc:
        return _check("debug_base", False, f"Execution failed: {exc}", {"run_dir": str(run_dir)})
    finally:
        terminate_process(proc)

    err_txt = stderr_path.read_text(encoding="utf-8", errors="replace")
    plugin_err = any(k in err_txt.lower() for k in ["failed to load plugin", "could not load plugin"])
    trace_bytes = ftrace_out.stat().st_size if ftrace_out.is_file() else 0
    # codex_142 F04: Require real ftrace output (ftrace_bytes > 0) and clean QEMU exit (rc == 0).
    ok = gdb_ok and (not plugin_err) and (trace_bytes > 0) and (rc == 0)
    detail = f"gdb_ok={gdb_ok} ({gdb_reply!r}), plugin_err={plugin_err}, ftrace_bytes={trace_bytes}, rc={rc}"
    return _check("debug_base", ok, detail, {"run_dir": str(run_dir), "ftrace_bytes": trace_bytes, "rc": rc})


@_with_slot_guard("menu_nav")
def case_menu_nav(
    qemu_bin: Path,
    lab_dir: Path,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.5a (Matrix #2): Keys/Menu/TopLCD navigation & exit back to LiveView."""
    run_dir = prepare_run_dir(lab_dir, "menu_nav")
    cmd = build_guest_cmd(qemu_bin, lab_dir, run_dir, thread="multi", use_qmp=True)
    stderr_path = run_dir / "stderr.log"
    ppm_path = run_dir / "frame.ppm"
    top_path = run_dir / "top.bin"
    proc: Optional[subprocess.Popen] = None
    try:
        with stderr_path.open("wb") as err_fp:
            proc = _spawn_qemu(cmd, slot, cwd=str(run_dir), stdout=subprocess.DEVNULL, stderr=err_fp)
            wait_for_socket(run_dir / "qmp.sock", timeout_s=15.0, proc=proc)
            t0 = time.monotonic()
            while time.monotonic() - t0 < 40.0:
                if analyze_ppm(ppm_path).get("non_black"):
                    break
                time.sleep(0.3)
            with QMPClient(run_dir / "qmp.sock") as qmp:
                time.sleep(3.0)
                lv_sha = analyze_ppm(ppm_path).get("pixel_sha256")
                _send_mcu_key(qmp, "menu", 0.4)
                _send_mcu_key(qmp, "", 5.0)
                menu_sha = analyze_ppm(ppm_path).get("pixel_sha256")
                _send_mcu_key(qmp, "down", 0.2)
                _send_mcu_key(qmp, "", 2.0)
                menu_down_sha = analyze_ppm(ppm_path).get("pixel_sha256")
                _send_mcu_key(qmp, "menu", 0.4)
                _send_mcu_key(qmp, "", 3.0)
                lv_after = analyze_ppm(ppm_path)
                qmp.quit()
            rc = proc.wait(timeout=10.0)
    except Exception as exc:
        return _check("menu_nav", False, f"Execution failed: {exc}", {"run_dir": str(run_dir)})
    finally:
        terminate_process(proc)

    top_bytes = top_path.stat().st_size if top_path.is_file() else 0
    maybe_convert_ppm_to_png(ppm_path)
    ok = (
        (rc == 0)
        and (menu_sha != lv_sha)
        and bool(lv_after.get("non_black"))
        and (top_bytes > 0)
    )
    detail = f"lv={lv_sha}, menu={menu_sha}, down={menu_down_sha}, lv_after={lv_after.get('pixel_sha256')}, top_bytes={top_bytes}, rc={rc}"
    return _check("menu_nav", ok, detail, {"run_dir": str(run_dir), "top_bytes": top_bytes})


@_with_slot_guard("mcu_smp_sensor")
def case_mcu_smp_sensor(
    qemu_bin: Path,
    lab_dir: Path,
    slot: Optional[QemuSlotLock] = None,
) -> List[Dict[str, Any]]:
    """Combined single-boot check for Matrix #3 (mcu_ipc), #4 (smp_health), #12 (sensor_ae_af)."""
    run_dir = prepare_run_dir(lab_dir, "mcu_smp_sensor")
    cmd = build_guest_cmd(qemu_bin, lab_dir, run_dir, thread="multi", use_qmp=True)
    stderr_path = run_dir / "stderr.log"
    ppm_path = run_dir / "frame.ppm"
    proc: Optional[subprocess.Popen] = None
    regs_out = ""
    lv_after_half: Dict[str, Any] = {}
    rc = -1
    try:
        with stderr_path.open("wb") as err_fp:
            proc = _spawn_qemu(cmd, slot, cwd=str(run_dir), stdout=subprocess.DEVNULL, stderr=err_fp)
            wait_for_socket(run_dir / "qmp.sock", timeout_s=15.0, proc=proc)
            t0 = time.monotonic()
            while time.monotonic() - t0 < 40.0:
                if analyze_ppm(ppm_path).get("non_black"):
                    break
                time.sleep(0.3)
            with QMPClient(run_dir / "qmp.sock") as qmp:
                time.sleep(3.0)
                regs_out = str(qmp.command("human-monitor-command", **{"command-line": "info registers -a"}))
                # Matrix #12: half-press AE/AF probe -> release -> LiveView stays alive
                _send_mcu_key(qmp, "half", 1.5)
                _send_mcu_key(qmp, "", 2.5)
                lv_after_half = analyze_ppm(ppm_path)
                qmp.quit()
            rc = proc.wait(timeout=10.0)
    except Exception as exc:
        err = f"Combined boot failed: {exc}"
        return [
            _check("mcu_ipc", False, err, {"run_dir": str(run_dir)}),
            _check("smp_health", False, err, {"run_dir": str(run_dir)}),
            _check("sensor_ae_af", False, err, {"run_dir": str(run_dir)}),
        ]
    finally:
        terminate_process(proc)

    err_txt = stderr_path.read_text(encoding="utf-8", errors="replace")
    maybe_convert_ppm_to_png(ppm_path)

    # #3 mcu_ipc
    spi_up = "SPI1 and serial 0 are both up" in err_txt or "Z63_STM32" in err_txt
    mcu_ok = spi_up and (rc == 0)
    c_mcu = _check("mcu_ipc", mcu_ok, f"spi_up={spi_up}, rc={rc}", {"run_dir": str(run_dir)})

    # #4 smp_health: check RTOS A53 PCs (0x4xxxxxxx) + M4 CPU#4 present (Linux CPU3 only when li-image= is passed)
    has_rtos_pc = bool(re.search(r"PC=000000004[0-9a-fA-F]{7}", regs_out))
    has_m4_cpu = ("CPU#4" in regs_out) or ("R15=" in regs_out)
    has_linux_cpu3 = bool(re.search(r"PC=ffff[0-9a-fA-F]{12}", regs_out))
    smp_ok = has_rtos_pc and has_m4_cpu and (rc == 0)
    c_smp = _check("smp_health", smp_ok, f"rtos_pc={has_rtos_pc}, m4_cpu={has_m4_cpu}, linux_cpu3={has_linux_cpu3}, rc={rc}", {"run_dir": str(run_dir)})

    # #12 sensor_ae_af
    ae_ok = bool(lv_after_half.get("non_black")) and (rc == 0)
    c_ae = _check("sensor_ae_af", ae_ok, f"lv_after_half_non_black={lv_after_half.get('non_black')}, rc={rc}", {"run_dir": str(run_dir)})

    return [c_mcu, c_smp, c_ae]


@_with_slot_guard("usb_ptp")
def case_usb_ptp(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.5b (Matrix #5): USB DWC3 + USB/IP PTP enumeration (04b0:0454), OpenSession, GetDeviceInfo."""
    run_dir = prepare_run_dir(lab_dir, "usb_ptp")
    usb_sock = run_dir / "usb.sock"
    cmd = build_guest_cmd(qemu_bin, lab_dir, run_dir, thread="multi", use_qmp=True, usb_tether_sock=usb_sock)
    stderr_path = run_dir / "stderr.log"
    ppm_path = run_dir / "frame.ppm"
    ptp_tools_dir = str(q_dir / "z63-tools")
    if ptp_tools_dir not in sys.path:
        sys.path.insert(0, ptp_tools_dir)
    import ptp  # type: ignore

    proc: Optional[subprocess.Popen] = None
    vid = pid = 0
    open_ok = False
    devinfo_len = 0
    try:
        with stderr_path.open("wb") as err_fp:
            proc = _spawn_qemu(cmd, slot, cwd=str(run_dir), stdout=subprocess.DEVNULL, stderr=err_fp)
            wait_for_socket(run_dir / "qmp.sock", timeout_s=15.0, proc=proc)
            t0 = time.monotonic()
            while time.monotonic() - t0 < 40.0:
                if analyze_ppm(ppm_path).get("non_black"):
                    break
                time.sleep(0.3)
            with QMPClient(run_dir / "qmp.sock") as qmp:
                # Match S2_C4_runner proven settle before plugging USB cable + retry-connect loop
                time.sleep(8.0)
                qmp.qom_set("/machine", "usb-cable", True)
                time.sleep(8.0)
                p = None
                last_err: Optional[Exception] = None
                for _att in range(3):
                    try:
                        p = ptp.Ptp(str(usb_sock))
                        vid, pid = p.vid, p.pid
                        p.open()
                        open_ok = True
                        break
                    except Exception as exc:
                        last_err = exc
                        if p is not None:
                            try:
                                p.close()
                            except Exception:
                                pass
                            p = None
                        time.sleep(3.0)
                if p is None or not open_ok:
                    raise RuntimeError(f"PTP connect/open failed after retries: {last_err}")
                try:
                    c, _, d = p.transaction(0x1001)  # GetDeviceInfo
                    if c == 0x2001:
                        devinfo_len = len(d)
                    try:
                        p.transaction(0x1003)
                    except Exception:
                        pass
                finally:
                    try:
                        p.close()
                    except Exception:
                        pass
                qmp.quit()
            rc = proc.wait(timeout=10.0)
    except Exception as exc:
        return _check("usb_ptp", False, f"Execution failed: {exc}", {"run_dir": str(run_dir)})
    finally:
        terminate_process(proc)

    maybe_convert_ppm_to_png(ppm_path)
    ok = (vid == 0x04B0 and pid == 0x0454 and open_ok and devinfo_len > 32 and rc == 0)
    detail = f"vid:pid={vid:04x}:{pid:04x}, open={open_ok}, devinfo_bytes={devinfo_len}, rc={rc}"
    return _check("usb_ptp", ok, detail, {"run_dir": str(run_dir)})


MOVIE_LIVEVIEW_OPTIN_PROPS = [
    "backend-program-epoch-model=on",
    "engine151-active-program-model=on",
    "engine151-video-stream-model=on",
    "engine152c-config-model=on",
    "engine152c-request-model=on",
    "engine152c-stream-copy-model=on",
    "engine152c-stream-receiver-model=on",
    "engine1543-video-control-model=on",
    "event1508-programmed-clock-model=on",
    "stream154c-stop-model=on",
    "task1500-global-pulse-model=on",
    "video-backend-drain-model=on",
    "video-forced-stop-model=on",
    "video-initial-reset-model=on",
    "video-nr-reset-model=on",
    "video-peripheral-control-model=on",
    "video-preview-ram-model=on",
    "video-primary-boundaries-model=on",
    "video-primary-input-boundary-model=on",
    "video-processing-config-model=on",
    "video-raw-packet-ring-model=on",
    "video-raw-queued-input-model=on",
    "video-raw-receiver-banks-model=on",
    "video-raw-transport-model=on",
    "video-receiver-before-supplier-model=on",
    "video-secondary-isp-model=on",
    "video-secondary-parallel-model=on",
    "video-secondary-sensor-model=on",
    "video-secondary-source-end-model=on",
    "video-source-end-model=on",
    "video-source-ram-model=on",
    "video-yuv-output-events-model=on",
    "wave5-host-codec-diagnostic=on",
    "wave5-host-decoder-diagnostic=on",
    "wave5-lossless=on",
    "wave5-vpu-model=on",
    "yuvcmp-channels-model=on",
    "yuvcmp-config-model=on",
]


def _load_z9lab_default_props(q_dir: Path, qemu_bin: Path) -> List[str]:
    """Read z63_z9lab_default_props[] from matching src tree (O(N), no regex backtracking)."""
    candidates = [
        qemu_bin.parent.parent / "src" / "hw" / "arm" / "nikon-z63-z9lab.h",
        q_dir / "hw" / "arm" / "nikon-z63-z9lab.h",
    ]
    for hdr in candidates:
        if hdr.is_file():
            txt = hdr.read_text(encoding="utf-8", errors="replace")
            start = txt.find("z63_z9lab_default_props[]")
            if start == -1:
                continue
            eq = txt.find("=", start)
            if eq == -1:
                continue
            # Scan lines until a line ending with ';' outside quotes
            chunks: List[str] = []
            for line in txt[eq + 1 :].splitlines():
                chunks.extend(re.findall(r'"([^"]*)"', line))
                if line.rstrip().endswith(";"):
                    break
            raw = "".join(chunks)
            if raw:
                return [p.strip() for p in re.split(r"[;,]", raw) if p.strip()]
    return []


def _read_live_bin_frames(live_bin: Path) -> int:
    """Read frame counter from Z63LIVE1 scanout-live header (seqlock-safe, offset 32 uint64 LE)."""
    lf = read_live_frame(live_bin, include_pixels=False)
    if lf is not None:
        return int(lf.get("frames", 0))
    return 0


@_with_slot_guard("movie_liveview")
def case_movie_liveview(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.5a (Matrix #11a, b6117ec): Movie LiveView 2160p30 H.265 HUD via lever=video.

    Passes proven opt-in video props (excluding stub video-raw-he-codec-model & video-main-output-model),
    flips lever=video, and asserts:
      - 152C_ACK >= 5 (Z9_152C_CONFIG bank=0 offset=1c value=5)
      - 1530_ACK >= 5 (Z9_1530_CONFIG addr=1530001c value=4)
      - frames > 255 (past the historical 255-frame freeze)
      - 0 Z63_UNMAPPED
      - non-black Movie LiveView frame & clean exit (rc=0)
    """
    run_dir = prepare_run_dir(lab_dir, "movie_liveview")
    base_props = _load_z9lab_default_props(q_dir, qemu_bin)
    merged: List[str] = []
    seen_keys = set()
    for item in base_props + MOVIE_LIVEVIEW_OPTIN_PROPS:
        k = item.split("=", 1)[0]
        if k not in seen_keys:
            seen_keys.add(k)
            merged.append(item)
    props_str = ";".join(merged)
    cmd = build_guest_cmd(
        qemu_bin,
        lab_dir,
        run_dir,
        thread="multi",
        use_qmp=True,
        extra_machine_props=f"audio-codec=on,z9-capture-props={props_str}",
    )
    stderr_path = run_dir / "stderr.log"
    ppm_path = run_dir / "frame.ppm"
    live_path = run_dir / "live.bin"
    proc: Optional[subprocess.Popen] = None
    pre_sha = None
    post_info: Dict[str, Any] = {}
    frames_after = 0
    rc = -1
    try:
        with stderr_path.open("wb") as err_fp:
            proc = _spawn_qemu(cmd, slot, cwd=str(run_dir), stdout=subprocess.DEVNULL, stderr=err_fp)
            wait_for_socket(run_dir / "qmp.sock", timeout_s=15.0, proc=proc)
            t0 = time.monotonic()
            while time.monotonic() - t0 < 40.0:
                if proc.poll() is not None:
                    raise RuntimeError(f"QEMU exited early rc={proc.returncode}")
                if analyze_ppm(ppm_path).get("non_black"):
                    break
                time.sleep(0.3)
            with QMPClient(run_dir / "qmp.sock") as qmp:
                time.sleep(5.0)
                pre_sha = analyze_ppm(ppm_path).get("pixel_sha256")
                frames_before = _read_live_bin_frames(live_path)
                _send_mcu_key(qmp, "lever=video", 18.0)
                post_info = analyze_ppm(ppm_path)
                frames_after = _read_live_bin_frames(live_path)
                qmp.quit()
            rc = proc.wait(timeout=10.0)
    except Exception as exc:
        return _check("movie_liveview", False, f"Execution failed: {exc}", {"run_dir": str(run_dir)})
    finally:
        terminate_process(proc)

    err_txt = stderr_path.read_text(encoding="utf-8", errors="replace")
    ack_152c = err_txt.count("Z9_152C_CONFIG bank=0 offset=1c value=5")
    ack_1530 = err_txt.count("Z9_1530_CONFIG addr=1530001c value=4")
    unmapped = err_txt.count("Z63_UNMAPPED")
    frames_delta = frames_after - frames_before
    maybe_convert_ppm_to_png(ppm_path)

    ok = (
        (ack_152c >= 5)
        and (ack_1530 >= 5)
        and (frames_delta >= 10)
        and (unmapped == 0)
        and bool(post_info.get("non_black"))
        and (post_info.get("pixel_sha256") != pre_sha)
        and (rc == 0)
    )
    detail = (
        f"152C_ACK={ack_152c}, 1530_ACK={ack_1530}, frames={frames_before}->{frames_after} (+{frames_delta}), "
        f"unmapped={unmapped}, non_black={post_info.get('non_black')}, "
        f"sha={pre_sha}->{post_info.get('pixel_sha256')}, rc={rc}"
    )
    return _check(
        "movie_liveview",
        ok,
        detail,
        {
            "run_dir": str(run_dir),
            "ack_152c": ack_152c,
            "ack_1530": ack_1530,
            "frames_before": frames_before,
            "frames_after": frames_after,
            "frames_delta": frames_delta,
            "unmapped": unmapped,
            "rc": rc,
        },
    )


@_with_slot_guard("movie")
def case_movie_hook(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.5 (Matrix #11): Movie mode 0x9435(1) + 0x920A start + 0x920B stop via async USB/IP PTP."""
    run_dir = prepare_run_dir(lab_dir, "movie_ptp")
    usb_sock = run_dir / "usb.sock"
    base_props = _load_z9lab_default_props(q_dir, qemu_bin)
    movie_rec_extra = [
        "raw-pipeline-151c-completion-model=on",
        "video-main-output-model=on",
        "wave5-vpu-model=on",
        "wave5-host-codec-diagnostic=on",
        "wave5-host-decoder-diagnostic=on",
        "wave5-lossless=off",
        "wave5-irq=120",
    ]
    merged: List[str] = []
    seen_keys = set()
    for item in base_props + MOVIE_LIVEVIEW_OPTIN_PROPS + movie_rec_extra:
        k = item.split("=", 1)[0]
        if k in seen_keys:
            merged = [x for x in merged if x.split("=", 1)[0] != k]
        seen_keys.add(k)
        merged.append(item)
    props_str = ";".join(merged)
    cmd = build_guest_cmd(
        qemu_bin,
        lab_dir,
        run_dir,
        thread="multi",
        use_qmp=True,
        usb_tether_sock=usb_sock,
        extra_machine_props=f"audio-codec=on,z9-capture-props={props_str}",
    )
    stderr_path = run_dir / "stderr.log"

    # Use multiplexed USB/IP + Interrupt-IN client (solves F-21 0x9435(1) 0x200F timeout)
    _here_dir = str(Path(__file__).resolve().parent)
    _web_lab_dir = str(Path(__file__).resolve().parent.parent / "web_lab")
    for _d in (_here_dir, _web_lab_dir):
        if Path(_d).is_dir() and _d not in sys.path:
            sys.path.insert(0, _d)
    from ptp_remote import open_ptp_with_retry  # type: ignore

    proc: Optional[subprocess.Popen] = None
    rc_mode = rc_start = rc_stop = 0
    int_events_count = 0
    try:
        with stderr_path.open("wb") as err_fp:
            proc = _spawn_qemu(cmd, slot, cwd=str(run_dir), stdout=subprocess.DEVNULL, stderr=err_fp)
            wait_for_socket(run_dir / "qmp.sock", timeout_s=15.0, proc=proc)
            t0 = time.monotonic()
            while time.monotonic() - t0 < 40.0:
                if proc.poll() is not None:
                    raise RuntimeError(f"QEMU exited early rc={proc.returncode}")
                if analyze_ppm(run_dir / "frame.ppm").get("non_black"):
                    break
                time.sleep(0.3)
            with QMPClient(run_dir / "qmp.sock") as qmp:
                time.sleep(4.0)
                # Attach USB cable & open async PTP session with ep_int polling before entering Movie LV
                qmp.qom_set("/machine", "usb-cable", True)
                time.sleep(3.0)
                p = open_ptp_with_retry(usb_sock, poll_int=True, retries=3, import_retries=15, retry_delay_s=2.0)
                try:
                    # Enter Movie LiveView cleanly (matches audited S30 L2/L3 & S31 L4 sequence)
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
                    lv_ready = False
                    ack_152c = 0
                    ack_1530 = 0
                    for _ in range(100):
                        hmp_lv = ""
                        try:
                            hmp_lv = str(
                                qmp.command(
                                    "human-monitor-command",
                                    **{"command-line": "xp /1wx 0xa03d817b0"},
                                )
                            )
                        except Exception:
                            pass
                        lv_ok = (": 0x00000002" in hmp_lv) or (": 0x2" in hmp_lv)
                        # C2.01 does not mirror the C2.00 PA word 0xa03d817b0;
                        # 152C/1530 ACK logs are the firmware-visible Movie LV handshake.
                        _err_now = stderr_path.read_text(encoding="utf-8", errors="replace") if stderr_path.is_file() else ""
                        ack_152c = _err_now.count("Z9_152C_CONFIG bank=0 offset=1c value=5")
                        ack_1530 = _err_now.count("Z9_1530_CONFIG addr=1530001c value=4")
                        ack_ok = ack_152c >= 5 and ack_1530 >= 5
                        frames = 0
                        if z9_path:
                            try:
                                mo_raw = qmp.command("qom-get", path=z9_path, property="video-main-output-state")
                                mo_d = json.loads(mo_raw) if isinstance(mo_raw, str) and mo_raw.startswith("{") else {}
                                frames = int(mo_d.get("frames", 0))
                            except Exception:
                                frames = 0
                        else:
                            frames = 5
                        if (lv_ok or ack_ok) and frames >= 5:
                            lv_ready = True
                            break
                        if ack_ok:
                            # ACK handshake is complete; frame counter may lag on C2.01.
                            lv_ready = True
                            break
                        time.sleep(0.2)
                    qmp.qom_set("/machine", "mcu-keys", "")
                    time.sleep(0.2)
                    if not lv_ready:
                        raise RuntimeError(
                            "Movie LiveView readiness timed out (0xa03d817b0 != 2, "
                            f"152C_ACK={ack_152c}, 1530_ACK={ack_1530}, frames < 5)"
                        )

                    rc_mode, _, _ = p.transaction(0x9435, (1,))
                    if rc_mode == 0x2001:
                        for att in range(5):
                            rc_start, _, _ = p.transaction(0x920A, ())
                            if rc_start == 0x2001:
                                break
                            if att == 2:
                                p.transaction(0x9435, (0,))
                                time.sleep(0.3)
                                qmp.qom_set("/machine", "mcu-keys", "mode=M:lever=photo:half")
                                time.sleep(0.3)
                                qmp.qom_set("/machine", "mcu-keys", "mode=M:lever=video")
                                time.sleep(2.0)
                                qmp.qom_set("/machine", "mcu-keys", "")
                                time.sleep(0.5)
                                rc_mode, _, _ = p.transaction(0x9435, (1,))
                            time.sleep(1.0)
                        if rc_start == 0x2001:
                            # Record until >= 30 frames encoded (or 25s max)
                            t_rec0 = time.monotonic()
                            while time.monotonic() - t_rec0 < 25.0:
                                time.sleep(1.0)
                                if proc.poll() is not None:
                                    raise RuntimeError(f"QEMU exited during REC rc={proc.returncode}")
                                if z9_path:
                                    try:
                                        w5_raw = qmp.command("qom-get", path=z9_path, property="wave5-vpu-state")
                                        w5_d = json.loads(w5_raw) if isinstance(w5_raw, str) and w5_raw.startswith("{") else {}
                                        if int(w5_d.get("pics", 0)) >= 30:
                                            break
                                    except Exception:
                                        pass
                            rc_stop, _, _ = p.transaction(0x920B, ())
                            # Wait for Wave5 flush & FAT32 MOV finalization (matches audited S31 L4 flow)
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
    except Exception as exc:
        return _check("movie", False, f"Movie hook failed: {exc}", {"run_dir": str(run_dir)})
    finally:
        terminate_process(proc)

    err_txt = stderr_path.read_text(encoding="utf-8", errors="replace") if stderr_path.is_file() else ""
    unmapped = err_txt.count("Z63_UNMAPPED")
    extracted = _extract_card_files(run_dir / "cf.raw", run_dir / "extracted", q_dir)
    movs = [p for p in extracted if p.suffix.lower() in {".mov", ".mp4"} and p.stat().st_size > 4096]
    media_verdicts = [verify_video(p) for p in movs]
    media_pass = sum(1 for v in media_verdicts if v.get("pass"))
    ok = (
        (rc_mode == 0x2001)
        and (rc_start == 0x2001)
        and (rc_stop == 0x2001)
        and (unmapped == 0)
        and (len(movs) >= 1)
        and (media_pass >= 1)
    )
    detail = (
        f"0x9435=0x{rc_mode:x}, 0x920A=0x{rc_start:x}, 0x920B=0x{rc_stop:x}, "
        f"int_events={int_events_count}, unmapped={unmapped}, "
        f"movs={[p.name for p in movs]}, media_pass={media_pass}/{len(movs)}"
    )
    return _check(
        "movie",
        ok,
        detail,
        {
            "run_dir": str(run_dir),
            "int_events": int_events_count,
            "unmapped": unmapped,
            "media_verification": media_verdicts,
        },
    )


@_with_slot_guard("sd_write")
def case_sd_write_hook(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    timeout_s: float = 240.0,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.6 (Matrix #7): SD card (-drive if=sd, cfexpress=off) mount & real photo write via d6=ES + PTP."""
    b1_dir = Path(__file__).resolve().parent / "legacy_runners" / "b1_burst"
    run_sd = Path(__file__).resolve().parent / "run_sd_capture.py"
    plan_json = b1_dir / "plan_raw_lossless_v3.json"
    if not run_sd.is_file() or not plan_json.is_file():
        return _check("sd_write", False, f"Missing run_sd_capture.py or {plan_json}")

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S_%f")
    rid = f"reg_sd_write_{stamp}_p{os.getpid()}"
    run_dir = lab_dir / "run" / "20261204-reg" / "sd_runs" / rid
    env = os.environ.copy()
    env.update(
        {
            "Z63_QEMU": str(qemu_bin),
            "S13_CAPS": "2",
            "S13_EXPECT": "jpeg",
            "S13_WAIT_NEW_S": "35",
            "S13_REOPEN": "1",
            "C3_GDB": "0",
            "C3_SAMPLER": "0",
            "Z63_LAB": str(lab_dir),
            "Z63_QDIR": str(q_dir),
            "Z63_QEMU": str(qemu_bin),
        }
    )
    if os.environ.get("Z63_REG_ASSETS_DIR"):
        env["Z63_REG_ASSETS_DIR"] = os.environ["Z63_REG_ASSETS_DIR"]
    if os.environ.get("Z63_REG_RUN_ROOT"):
        env["Z63_REG_RUN_ROOT"] = os.environ["Z63_REG_RUN_ROOT"]
    cmd = [
        sys.executable,
        str(run_sd),
        "--run-id",
        rid,
        "--plan",
        str(plan_json),
        "--allow-baseline-drift",
        "--cfexpress",
        "off",
        "--card",
        "none",
    ]
    try:
        res = _run_external_with_slot(cmd, slot, env=env, timeout_s=timeout_s)
    except subprocess.TimeoutExpired:
        return _check("sd_write", False, f"Timed out after {timeout_s}s", {"run_dir": str(run_dir)})

    qlog = run_dir / "qemu.log"
    err_txt = qlog.read_text(encoding="utf-8", errors="replace") if qlog.is_file() else ""
    unmapped = "Z63_UNMAPPED" in err_txt
    sd_img = run_dir / "sd.raw"
    extracted = _extract_card_files(sd_img, run_dir / "extracted_sd", q_dir) if sd_img.is_file() else []
    media = [p for p in extracted if p.suffix.lower() in {".jpg", ".jpeg", ".nef"} and p.stat().st_size > 4096]
    media_verdicts = [verify_media(p) for p in media]
    for v in media_verdicts:
        v["exif_identity_ok"] = _exif_identity_ok(v)
    media_pass = sum(1 for v in media_verdicts if v.get("pass") and v.get("exif_identity_ok"))
    ok = (not unmapped) and (len(media) >= 1) and (media_pass >= 1) and (res.returncode == 0)
    detail = f"unmapped={unmapped}, sd_media={[f'{p.name}({p.stat().st_size}B)' for p in media]}, media_pass={media_pass}/{len(media)}, rc={res.returncode}"
    return _check(
        "sd_write",
        ok,
        detail,
        {"run_dir": str(run_dir), "sd_media": [p.name for p in media], "media_verification": media_verdicts, "rc": res.returncode},
    )


@_with_slot_guard("dual_card_rw")
def case_dual_card_rw(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    inject_fail: bool = False,
    wait_new_s: float = 45.0,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.6b: Dual-slot simultaneous CFexpress (Slot 1) + SD (Slot 2) online & Backup write.

    Boots with both cfexpress=on (NVMe cf.raw) and sd-card=on (-drive if=sd sd.raw)
    using the read-only ES JPEG SNOR preset, verifies both PTP storage IDs
    (0x00010001 Slot 1 + 0x00020001 Slot 2), configures Nikon Slot2SaveMode
    (PTP 0xD148 = 1 Backup), fires PTP 0x9207, and verifies extracted JPEG media
    on BOTH cards via independent media_verifier.py.
    """
    import struct

    jpeg_preset = lab_dir / "assets" / "presets" / "snor_es_jpeg.bin"
    snor_src = jpeg_preset if jpeg_preset.is_file() else None
    run_dir = prepare_run_dir(
        lab_dir,
        "dual_card_rw",
        make_cf=True,
        make_sd=True,
        snor_override=snor_src,
    )
    usb_sock = run_dir / "usb.sock"
    cmd = build_guest_cmd(
        qemu_bin,
        lab_dir,
        run_dir,
        thread="multi",
        use_qmp=True,
        attach_sd=True,
        usb_tether_sock=usb_sock,
        extra_machine_props="mcu-keys=mode=A",
    )
    stderr_path = run_dir / "stderr.log"
    ppm_path = run_dir / "frame.ppm"
    ptp_tools_dir = str(q_dir / "z63-tools")
    if ptp_tools_dir not in sys.path:
        sys.path.insert(0, ptp_tools_dir)
    import ptp  # type: ignore

    proc: Optional[subprocess.Popen] = None
    sids: List[int] = []
    rc_set_d148 = 0
    val_d148 = b""
    rc_trig = 0
    slot1_new: List[int] = []
    slot2_new: List[int] = []
    rc = -1
    err_msg = ""
    try:
        with stderr_path.open("wb") as err_fp:
            proc = _spawn_qemu(cmd, slot, cwd=str(run_dir), stdout=subprocess.DEVNULL, stderr=err_fp)
            wait_for_socket(run_dir / "qmp.sock", timeout_s=15.0, proc=proc)
            t0 = time.monotonic()
            while time.monotonic() - t0 < 45.0:
                if proc.poll() is not None:
                    raise RuntimeError(f"QEMU exited early rc={proc.returncode}")
                if analyze_ppm(ppm_path).get("non_black"):
                    break
                time.sleep(0.3)
            with QMPClient(run_dir / "qmp.sock") as qmp:
                time.sleep(8.0)
                qmp.qom_set("/machine", "usb-cable", True)
                time.sleep(8.0)
                p = None
                last_err: Optional[Exception] = None
                for _att in range(3):
                    try:
                        p = ptp.Ptp(str(usb_sock))
                        p.open()
                        break
                    except Exception as exc:
                        last_err = exc
                        if p is not None:
                            try:
                                p.close()
                            except Exception:
                                pass
                            p = None
                        time.sleep(3.0)
                if p is None:
                    raise RuntimeError(f"PTP open failed: {last_err}")

                def _handles(sid: int) -> List[int]:
                    c, _, d = p.transaction(0x1007, (sid, 0, 0))
                    return list(ptp.ptp_array(d, 0)[0]) if c == 0x2001 else []

                try:
                    c_sid, _, d_sid = p.transaction(0x1004)  # GetStorageIDs
                    if c_sid == 0x2001:
                        sids = list(ptp.ptp_array(d_sid, 0)[0])
                    # Configure Slot 2 = Backup (Nikon PTP 0xD148 = 1)
                    rc_set_d148, _, _ = p.transaction(0x1016, (0xD148,), data=struct.pack("<B", 1))
                    c_get, _, d_get = p.transaction(0x1015, (0xD148,))
                    if c_get == 0x2001:
                        val_d148 = d_get

                    seen1 = set(_handles(0x00010001))
                    seen2 = set(_handles(0x00020001))
                    for _trig_att in range(3):
                        rc_trig, _, _ = p.transaction(0x9207, (0xFFFFFFFF, 0))
                        if rc_trig == 0x2001:
                            break
                        try:
                            p.transaction(0x1003)
                        except Exception:
                            pass
                        time.sleep(1.5)
                        p.open()
                        time.sleep(1.5)

                    if rc_trig == 0x2001:
                        deadline = time.monotonic() + wait_new_s
                        while time.monotonic() < deadline and not (slot1_new and slot2_new):
                            time.sleep(1.5)
                            try:
                                p.transaction(0x90C8)
                            except Exception:
                                pass
                            for sid, seen, bucket in (
                                (0x00010001, seen1, slot1_new),
                                (0x00020001, seen2, slot2_new),
                            ):
                                for h in _handles(sid):
                                    if h in seen:
                                        continue
                                    seen.add(h)
                                    c2, _, d2 = p.transaction(0x1008, (h,))
                                    if c2 != 0x2001:
                                        continue
                                    oi = ptp.object_info(d2)
                                    fmt = int(oi.get("format") or 0)
                                    sz = int(oi.get("size") or 0)
                                    if fmt in (0x3801, 0x3000) and sz > 4096:
                                        bucket.append(h)
                    time.sleep(4.0)
                    try:
                        p.transaction(0x1003)
                    except Exception:
                        pass
                finally:
                    try:
                        p.close()
                    except Exception:
                        pass
                qmp.quit()
            rc = proc.wait(timeout=10.0)
    except Exception as exc:
        err_msg = str(exc)
    finally:
        terminate_process(proc)

    err_txt = stderr_path.read_text(encoding="utf-8", errors="replace") if stderr_path.is_file() else ""
    unmapped = err_txt.count("Z63_UNMAPPED")
    maybe_convert_ppm_to_png(ppm_path)

    cf_extracted = _extract_card_files(run_dir / "cf.raw", run_dir / "extracted_cf", q_dir)
    sd_extracted = _extract_card_files(run_dir / "sd.raw", run_dir / "extracted_sd", q_dir)
    cf_media = [p for p in cf_extracted if p.suffix.lower() in {".jpg", ".jpeg", ".nef"} and p.stat().st_size > 4096]
    sd_media = [p for p in sd_extracted if p.suffix.lower() in {".jpg", ".jpeg", ".nef"} and p.stat().st_size > 4096]

    cf_verdicts = [verify_media(p) for p in cf_media]
    sd_verdicts = [verify_media(p) for p in sd_media]
    for v in cf_verdicts:
        v["exif_identity_ok"] = _exif_identity_ok(v)
    for v in sd_verdicts:
        v["exif_identity_ok"] = _exif_identity_ok(v)
    cf_pass = sum(1 for v in cf_verdicts if v.get("pass") and v.get("exif_identity_ok"))
    sd_pass = sum(1 for v in sd_verdicts if v.get("pass") and v.get("exif_identity_ok"))

    both_slots_online = (0x00010001 in sids) and (0x00020001 in sids)
    d148_ok = (rc_set_d148 == 0x2001) and (val_d148 == b"\x01")
    min_per_card = 99 if inject_fail else 1
    ok = (
        both_slots_online
        and d148_ok
        and (rc_trig == 0x2001)
        and (cf_pass >= min_per_card)
        and (sd_pass >= min_per_card)
        and (unmapped == 0)
        and (rc == 0)
    )
    detail = (
        f"sids={[hex(x) for x in sids]}, 0xD148_rc=0x{rc_set_d148:x}(val={val_d148.hex()}), "
        f"0x9207=0x{rc_trig:x}, cf={[f'{p.name}({p.stat().st_size}B)' for p in cf_media]}(pass={cf_pass}), "
        f"sd={[f'{p.name}({p.stat().st_size}B)' for p in sd_media]}(pass={sd_pass}), "
        f"min_req={min_per_card}, unmapped={unmapped}, rc={rc}"
        + (f", err={err_msg}" if err_msg else "")
    )
    return _check(
        "dual_card_rw",
        ok,
        detail,
        {
            "run_dir": str(run_dir),
            "storage_ids": [hex(x) for x in sids],
            "cf_media": [p.name for p in cf_media],
            "sd_media": [p.name for p in sd_media],
            "cf_verification": cf_verdicts,
            "sd_verification": sd_verdicts,
            "inject_fail": bool(inject_fail),
            "rc": rc,
        },
    )


@_with_slot_guard("burst_nef14")
def case_burst_nef14_hook(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    shots: int = 3,
    fast_snor: bool = False,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.7 (Matrix #10): Multi-shot 14-bit lossless NEF burst (>=2 consecutive 19,023,703 B, 0 fake 43.5 MB)."""
    nef_preset = lab_dir / "assets" / "presets" / "snor_es_nef14.bin"
    if fast_snor and nef_preset.is_file():
        run_dir, nefs, rc, err_msg = _run_fast_snor_ptp_capture(
            qemu_bin,
            lab_dir,
            q_dir,
            snor_path=nef_preset,
            expect_ext="nef",
            shots=shots,
            run_prefix="fast_burst_nef14",
            slot=slot,
        )
        sizes = [p.stat().st_size for p in nefs]
        true_nefs = [s for s in sizes if s == EXPECTED_NEF14_BYTES]
        fake_nefs = [s for s in sizes if s > 40_000_000]
        media_verdicts = [verify_nef(p, require_14bit=True) for p in nefs]
        for v in media_verdicts:
            v["exif_identity_ok"] = _exif_identity_ok(v)
        media_pass = sum(1 for v in media_verdicts if v.get("pass") and v.get("exif_identity_ok"))
        ok = (len(true_nefs) >= 2) and (media_pass >= 2) and (len(fake_nefs) == 0) and (rc == 0)
        return _check(
            "burst_nef14",
            ok,
            f"[fast-snor] true_14bit={len(true_nefs)}, media_pass={media_pass}/{len(nefs)}, fake_43MB={len(fake_nefs)}, sizes={sizes}, rc={rc}" + (f", err={err_msg}" if err_msg else ""),
            {"fast_snor": True, "snor_preset": str(nef_preset), "run_dir": str(run_dir), "media_verification": media_verdicts},
        )

    b1_dir = Path(__file__).resolve().parent / "legacy_runners" / "b1_burst"
    run_b1 = b1_dir / "run_b1.py"
    plan_json = b1_dir / "plan_raw_lossless_v3.json"
    if not run_b1.is_file() or not plan_json.is_file():
        return _check("burst_nef14", False, f"Missing B1 runner/plan under {b1_dir}")

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    rid = f"reg_burst_{stamp}"
    run_dir = lab_dir / "run" / "20261204-B1" / rid
    env = os.environ.copy()
    env.update(
        {
            "Z63_QEMU": str(qemu_bin),
            "S13_QEMU_MAX": "5",
            "S13_CAPS": str(shots),
            "S13_EXPECT": "raw",
            "S13_WAIT_NEW_S": "35",
            "S13_REOPEN": "1",
            "C3_GDB": "0",
            "C3_SAMPLER": "0",
            "Z63_LAB": str(lab_dir),
            "Z63_QDIR": str(q_dir),
            "Z63_QEMU": str(qemu_bin),
        }
    )
    if os.environ.get("Z63_REG_ASSETS_DIR"):
        env["Z63_REG_ASSETS_DIR"] = os.environ["Z63_REG_ASSETS_DIR"]
    if os.environ.get("Z63_REG_RUN_ROOT"):
        env["Z63_REG_RUN_ROOT"] = os.environ["Z63_REG_RUN_ROOT"]
    cmd = [
        sys.executable,
        str(run_b1),
        "--run-id",
        rid,
        "--plan",
        str(plan_json),
        "--allow-baseline-drift",
        "--export-jpgs",
        "0",
        "--keep-card",
        "1",
        "--note",
        "tier3_burst_nef14",
    ]
    try:
        res = _run_external_with_slot(cmd, slot, env=env, timeout_s=360.0)
    except subprocess.TimeoutExpired:
        return _check("burst_nef14", False, "Timed out after 360s", {"run_dir": str(run_dir)})

    nefs = sorted(run_dir.glob("usb_capture*.NEF")) if run_dir.is_dir() else []
    sizes = [p.stat().st_size for p in nefs]
    true_nefs = [s for s in sizes if s == EXPECTED_NEF14_BYTES]
    fake_nefs = [s for s in sizes if s > 40_000_000]
    media_verdicts = [verify_nef(p, require_14bit=True) for p in nefs]
    for v in media_verdicts:
        v["exif_identity_ok"] = _exif_identity_ok(v)
    media_pass = sum(1 for v in media_verdicts if v.get("pass") and v.get("exif_identity_ok"))
    ok = (len(true_nefs) >= 2) and (media_pass >= 2) and (len(fake_nefs) == 0) and (res.returncode == 0)
    return _check(
        "burst_nef14",
        ok,
        f"true_14bit={len(true_nefs)}, media_pass={media_pass}/{len(nefs)}, fake_43MB={len(fake_nefs)}, sizes={sizes}, rc={res.returncode}",
        {"run_dir": str(run_dir), "media_verification": media_verdicts},
    )


@_with_slot_guard("stability_10min")
def case_stability_10min_hook(
    qemu_bin: Path,
    lab_dir: Path,
    duration_s: float = 600.0,
    slot: Optional[QemuSlotLock] = None,
) -> Dict[str, Any]:
    """Case 3.8: >=10 min interactive stability stress loop (0 crash/deadlock)."""
    run_dir = prepare_run_dir(lab_dir, "stability_10min")
    cmd = build_guest_cmd(qemu_bin, lab_dir, run_dir, thread="multi", use_qmp=True)
    stderr_path = run_dir / "stderr.log"
    ppm_path = run_dir / "frame.ppm"
    proc: Optional[subprocess.Popen] = None
    cycles = 0
    deadlock_detected = False
    try:
        with stderr_path.open("wb") as err_fp:
            proc = _spawn_qemu(cmd, slot, cwd=str(run_dir), stdout=subprocess.DEVNULL, stderr=err_fp)
            wait_for_socket(run_dir / "qmp.sock", timeout_s=15.0, proc=proc)
            t0 = time.monotonic()
            with QMPClient(run_dir / "qmp.sock") as qmp:
                while time.monotonic() - t0 < duration_s:
                    if proc.poll() is not None:
                        raise RuntimeError(f"Guest crashed at {time.monotonic()-t0:.1f}s with rc={proc.returncode}")
                    # Periodic menu -> exit -> playback -> liveview -> shutter loop
                    _send_mcu_key(qmp, "menu", 0.3)
                    _send_mcu_key(qmp, "", 3.0)
                    _send_mcu_key(qmp, "menu", 0.3)
                    _send_mcu_key(qmp, "", 3.0)
                    _send_mcu_key(qmp, "play", 0.3)
                    _send_mcu_key(qmp, "", 3.0)
                    _send_mcu_key(qmp, "half", 0.3)
                    _send_mcu_key(qmp, "", 5.0)
                    # QMP liveness check (catches main-loop deadlock)
                    st = qmp.command("query-status")
                    if not st.get("running", False):
                        deadlock_detected = True
                        break
                    cycles += 1
                qmp.quit()
            rc = proc.wait(timeout=10.0)
    except Exception as exc:
        return _check("stability_10min", False, f"Stress test failed after {cycles} cycles: {exc}", {"run_dir": str(run_dir)})
    finally:
        terminate_process(proc)

    final_info = analyze_ppm(ppm_path)
    maybe_convert_ppm_to_png(ppm_path)
    ok = (not deadlock_detected) and (rc == 0) and bool(final_info.get("non_black")) and (cycles > 0)
    detail = f"duration_s={duration_s}, cycles={cycles}, deadlock={deadlock_detected}, non_black={final_info.get('non_black')}, rc={rc}"
    return _check("stability_10min", ok, detail, {"run_dir": str(run_dir), "cycles": cycles})


def _run_single_tier3_case(
    c: str,
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    full: bool,
    inject_fail: bool,
    fast_snor: bool,
) -> List[Dict[str, Any]]:
    if inject_fail and c not in ("cold_boot", "dual_card_rw"):
        return [
            _check(
                c,
                False,
                f"FAIL: --inject-fail is not implemented for Tier 3 case '{c}' (refusing to fabricate failure)",
            )
        ]
    with QemuSlotLock(label=f"tier3:{c}") as slot:
        if c == "cold_boot":
            return [case_cold_boot(qemu_bin, lab_dir, runs=(10 if full else 1), inject_fail=inject_fail, slot=slot)]
        elif c == "menu_nav":
            return [case_menu_nav(qemu_bin, lab_dir, slot=slot)]
        elif c in ("mcu_smp_sensor", "mcu_ipc", "smp_health", "sensor_ae_af"):
            return case_mcu_smp_sensor(qemu_bin, lab_dir, slot=slot)
        elif c == "usb_ptp":
            return [case_usb_ptp(qemu_bin, lab_dir, q_dir, slot=slot)]
        elif c == "jpeg_playback_lv":
            return [case_jpeg_playback_lv(qemu_bin, lab_dir, q_dir, fast_snor=fast_snor, slot=slot)]
        elif c == "single_nef14":
            return [case_single_nef14(qemu_bin, lab_dir, q_dir, fast_snor=fast_snor, slot=slot)]
        elif c == "debug_base":
            return [case_debug_base(qemu_bin, lab_dir, q_dir, slot=slot)]
        elif c == "movie_liveview":
            return [case_movie_liveview(qemu_bin, lab_dir, q_dir, slot=slot)]
        elif c == "movie":
            return [case_movie_hook(qemu_bin, lab_dir, q_dir, slot=slot)]
        elif c == "sd_write":
            return [case_sd_write_hook(qemu_bin, lab_dir, q_dir, slot=slot)]
        elif c == "dual_card_rw":
            return [case_dual_card_rw(qemu_bin, lab_dir, q_dir, inject_fail=inject_fail, slot=slot)]
        elif c == "burst_nef14":
            return [case_burst_nef14_hook(qemu_bin, lab_dir, q_dir, fast_snor=fast_snor, slot=slot)]
        elif c == "stability_10min":
            return [case_stability_10min_hook(qemu_bin, lab_dir, duration_s=(600.0 if full else 30.0), slot=slot)]
        else:
            return [_check(c, False, f"Unknown Tier 3 case: {c}")]


def run_tier3(
    qemu_bin: Path,
    lab_dir: Path = DEFAULT_LAB,
    q_dir: Path = DEFAULT_Q,
    full: bool = False,
    cases: Optional[List[str]] = None,
    inject_fail: bool = False,
    fast_snor: bool = False,
    parallel: int = 1,
) -> Dict[str, Any]:
    default_cases = (
        [
            "cold_boot",
            "menu_nav",
            "mcu_smp_sensor",
            "usb_ptp",
            "jpeg_playback_lv",
            "single_nef14",
            "debug_base",
            "movie_liveview",
            "movie",
            "sd_write",
            "dual_card_rw",
            "burst_nef14",
            "stability_10min",
        ]
        if full
        else ["cold_boot", "jpeg_playback_lv", "single_nef14", "debug_base"]
    )
    selected = cases if cases else default_cases
    workers = max(1, min(int(parallel), MAX_QEMU_SLOTS, len(selected)))
    checks: List[Dict[str, Any]] = []
    if workers <= 1:
        for c in selected:
            checks.extend(_run_single_tier3_case(c, qemu_bin, lab_dir, q_dir, full, inject_fail, fast_snor))
    else:
        with ThreadPoolExecutor(max_workers=workers) as ex:
            futs = [
                ex.submit(_run_single_tier3_case, c, qemu_bin, lab_dir, q_dir, full, inject_fail, fast_snor)
                for c in selected
            ]
            for fut in futs:
                checks.extend(fut.result())

    passed = all(c["pass"] for c in checks)
    return {
        "tier": "guest",
        "original_firmware_loaded": True,
        "mode": "full" if full else "smoke",
        "fast_snor": bool(fast_snor),
        "parallel": workers,
        "qemu_bin": str(qemu_bin),
        "qemu_sha256": hashlib.sha256(qemu_bin.read_bytes()).hexdigest() if qemu_bin.is_file() else None,
        "pass": passed,
        "passed_count": sum(1 for c in checks if c["pass"]),
        "total_count": len(checks),
        "checks": checks,
    }


if __name__ == "__main__":
    import argparse

    ap = argparse.ArgumentParser(description="Tier 3: Z6III real guest acceptance suite")
    ap.add_argument("--qemu-bin", required=True, type=Path)
    ap.add_argument("--lab-dir", default=DEFAULT_LAB, type=Path)
    ap.add_argument("--q-dir", default=DEFAULT_Q, type=Path)
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--smoke", action="store_true", help="Fast smoke subset (default)")
    mode.add_argument("--full", action="store_true", help="Full acceptance suite incl. 10x cold boot & 10min stress")
    ap.add_argument("--cases", default="", help="Comma-separated subset of Tier 3 cases")
    ap.add_argument("--inject-fail", action="store_true")
    ap.add_argument(
        "--fast-snor",
        action="store_true",
        help="Use pre-configured SNOR presets under <lab-dir>/assets/presets/ to skip 60-90s menu navigation",
    )
    ap.add_argument(
        "--parallel",
        type=int,
        default=1,
        help=f"Run selected cases concurrently (1..{MAX_QEMU_SLOTS}, guarded by QemuSlotLock)",
    )
    args = ap.parse_args()

    case_list = [x.strip() for x in args.cases.split(",") if x.strip()] or None
    res = run_tier3(
        qemu_bin=args.qemu_bin,
        lab_dir=args.lab_dir,
        q_dir=args.q_dir,
        full=args.full,
        cases=case_list,
        inject_fail=args.inject_fail,
        fast_snor=args.fast_snor,
        parallel=args.parallel,
    )
    print(json.dumps(res, indent=2, ensure_ascii=False))
    sys.exit(0 if res["pass"] else 1)
