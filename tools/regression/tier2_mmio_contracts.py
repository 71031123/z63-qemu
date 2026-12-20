#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tier 2: Actual-Board MMIO & Device Contracts (firmware-free, fast QTest/QMP).

Checks against a built qemu-system-aarch64 binary without loading original firmware:
1. SDHCI Present State hotplug contract (0x17820024):
   - Detached (no -drive if=sd): reads 0x01fa0000 (empty slot)
   - Attached (-drive if=sd + sd-card=on): reads 0x01ff0000 (card inserted & stable)
   - QMP qom-get/qom-set /machine sd-card toggle succeeds cleanly
2. GDB stub attachability (-S -gdb tcp:127.0.0.1:<port> + RSP handshake)
3. TCG plugin loading (libz63ftrace.so & libz63watch.so) with zero load/ABI errors.
"""
from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Optional

from qmp_client import (
    QMPClient,
    QTestClient,
    QemuSlotLock,
    pick_free_tcp_port,
    probe_gdb_rsp,
    terminate_process,
    wait_for_socket,
)

DEFAULT_Q = Path(os.environ.get("Z63_QDIR", str(Path(__file__).resolve().parents[2])))
SDHCI_PRESENT_STATE_ADDR = 0x17820024
SDHCI_EMPTY_PRESENT_STATE = 0x01FA0000
SDHCI_INSERTED_PRESENT_STATE = 0x01FF0000
# EXS index 3 (0x17A00000 + 0x000C): bit 0 is active-low SD card detect (0=present, 1=absent)
EXS_SD_DETECT_ADDR = 0x17A0000C


def _check(name: str, ok: bool, detail: str, extra: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    res: Dict[str, Any] = {"name": name, "pass": bool(ok), "detail": detail}
    if extra:
        res.update(extra)
    return res


def _make_sparse_file(path: Path, size_bytes: int) -> None:
    with path.open("wb") as fp:
        fp.truncate(size_bytes)


def _run_qtest_sdhci_probe(qemu_bin: Path, attach_sd: bool, tmp_dir: Path) -> Dict[str, Any]:
    tag = "attached" if attach_sd else "detached"
    qmp_sock = tmp_dir / f"qmp_{tag}.sock"
    qtest_sock = tmp_dir / f"qtest_{tag}.sock"
    stderr_path = tmp_dir / f"stderr_{tag}.log"
    bios_stub = tmp_dir / "bios_stub.bin"
    if not bios_stub.exists():
        _make_sparse_file(bios_stub, 64 * 1024)

    machine_prop = f"nikon-z63,sd-card={'on' if attach_sd else 'off'},sio-sink=9:8:7"
    cmd = [
        str(qemu_bin),
        "-M",
        machine_prop,
        "-cpu",
        "cortex-a53",
        "-smp",
        "4,maxcpus=5",
        "-bios",
        str(bios_stub),
        "-accel",
        "qtest",
        "-display",
        "none",
        "-monitor",
        "none",
        "-serial",
        "none",
        "-qmp",
        f"unix:{qmp_sock},server=on,wait=off",
        "-qtest",
        f"unix:{qtest_sock},server=on",
    ]
    if attach_sd:
        sd_img = tmp_dir / "sd_dummy.raw"
        _make_sparse_file(sd_img, 16 * 1024 * 1024)
        cmd += ["-drive", f"if=sd,file={sd_img},format=raw"]

    proc: Optional[subprocess.Popen] = None
    with QemuSlotLock(label=f"tier2:sdhci_{tag}") as slot, stderr_path.open("wb") as err_fp:
        try:
            proc = slot.popen(cmd, stdout=subprocess.DEVNULL, stderr=err_fp)
            wait_for_socket(qtest_sock, timeout_s=10.0, proc=proc)
            wait_for_socket(qmp_sock, timeout_s=10.0, proc=proc)
            with QTestClient(qtest_sock) as qt, QMPClient(qmp_sock) as qmp:
                pstate = qt.readl(SDHCI_PRESENT_STATE_ADDR)
                exs_initial = qt.readl(EXS_SD_DETECT_ADDR)
                sd_prop_initial = qmp.qom_get("/machine", "sd-card")

                qmp.qom_set("/machine", "sd-card", not bool(sd_prop_initial))
                sd_prop_toggled = qmp.qom_get("/machine", "sd-card")
                pstate_toggled = qt.readl(SDHCI_PRESENT_STATE_ADDR)
                exs_toggled = qt.readl(EXS_SD_DETECT_ADDR)

                qmp.qom_set("/machine", "sd-card", bool(sd_prop_initial))
                sd_prop_restored = qmp.qom_get("/machine", "sd-card")
                pstate_restored = qt.readl(SDHCI_PRESENT_STATE_ADDR)
                exs_restored = qt.readl(EXS_SD_DETECT_ADDR)
                qmp.quit()
            rc = proc.wait(timeout=5.0)
            return {
                "present_state": pstate,
                "present_state_hex": f"0x{pstate:08x}",
                "present_state_toggled": pstate_toggled,
                "present_state_toggled_hex": f"0x{pstate_toggled:08x}",
                "present_state_restored": pstate_restored,
                "present_state_restored_hex": f"0x{pstate_restored:08x}",
                "exs_initial": exs_initial,
                "exs_toggled": exs_toggled,
                "exs_restored": exs_restored,
                "sd_prop_initial": sd_prop_initial,
                "sd_prop_toggled": sd_prop_toggled,
                "sd_prop_restored": sd_prop_restored,
                "rc": rc,
                "stderr": stderr_path.read_text(encoding="utf-8", errors="replace")[-1000:],
            }
        finally:
            terminate_process(proc)


def check_sdhci_present_state_hotplug(qemu_bin: Path, inject_fail: bool = False) -> Dict[str, Any]:
    with tempfile.TemporaryDirectory(prefix="z63-t2-sdhci-") as td:
        tmp = Path(td)
        try:
            detached = _run_qtest_sdhci_probe(qemu_bin, attach_sd=False, tmp_dir=tmp)
            attached = _run_qtest_sdhci_probe(qemu_bin, attach_sd=True, tmp_dir=tmp)
        except Exception as exc:
            return _check("sdhci_present_state_hotplug", False, f"QTest/QMP probe error: {exc}")

    exp_empty = SDHCI_EMPTY_PRESENT_STATE if not inject_fail else 0xDEADBEEF
    exp_inserted = SDHCI_INSERTED_PRESENT_STATE
    ok_empty = (
        detached["present_state"] == exp_empty
        and detached["present_state_toggled"] == exp_empty
        and detached["present_state_restored"] == exp_empty
    )
    ok_inserted = (
        attached["present_state"] == exp_inserted
        and attached["present_state_toggled"] == exp_inserted
        and attached["present_state_restored"] == exp_inserted
    )
    ok_toggle = (
        detached["sd_prop_initial"] is False
        and detached["sd_prop_toggled"] is True
        and detached["sd_prop_restored"] is False
        and attached["sd_prop_initial"] is True
        and attached["sd_prop_toggled"] is False
        and attached["sd_prop_restored"] is True
    )
    # EXS SD detect line (0x17A0000C bit 0, active-low: 0=present, 1=absent) must track qom-set live
    ok_exs_hotplug = (
        (detached["exs_initial"] & 1) == 1
        and (detached["exs_toggled"] & 1) == 0
        and (detached["exs_restored"] & 1) == 1
        and (attached["exs_initial"] & 1) == 0
        and (attached["exs_toggled"] & 1) == 1
        and (attached["exs_restored"] & 1) == 0
    )
    ok_rc = (detached["rc"] == 0) and (attached["rc"] == 0)
    ok = ok_empty and ok_inserted and ok_toggle and ok_exs_hotplug and ok_rc
    detail = (
        f"detached={detached['present_state_hex']} (exp 0x{exp_empty:08x}, rc={detached['rc']}), "
        f"attached={attached['present_state_hex']} (exp 0x{exp_inserted:08x}, rc={attached['rc']}), "
        f"qom_toggle={ok_toggle}, exs_mmio_hotplug={ok_exs_hotplug}"
    )
    return _check(
        "sdhci_present_state_hotplug",
        ok,
        detail,
        {
            "addr": f"0x{SDHCI_PRESENT_STATE_ADDR:08x}",
            "exs_addr": f"0x{EXS_SD_DETECT_ADDR:08x}",
            "detached": detached,
            "attached": attached,
        },
    )


def check_gdb_stub_attach(qemu_bin: Path) -> Dict[str, Any]:
    with tempfile.TemporaryDirectory(prefix="z63-t2-gdb-") as td:
        tmp = Path(td)
        bios_stub = tmp / "bios_stub.bin"
        _make_sparse_file(bios_stub, 64 * 1024)
        last_port = 0
        last_reply = ""
        last_err_tail = ""
        last_rc: Optional[int] = None
        with QemuSlotLock(label="tier2:gdb_stub") as slot:
            for attempt in range(3):
                port = pick_free_tcp_port()
                last_port = port
                qmp_sock = tmp / f"gdb_qmp_{attempt}.sock"
                stderr_path = tmp / f"gdb_stderr_{attempt}.log"
                cmd = [
                    str(qemu_bin),
                    "-M",
                    "nikon-z63,sio-sink=9:8:7",
                    "-cpu",
                    "cortex-a53",
                    "-smp",
                    "4,maxcpus=5",
                    "-bios",
                    str(bios_stub),
                    "-accel",
                    "tcg,thread=single",
                    "-display",
                    "none",
                    "-monitor",
                    "none",
                    "-serial",
                    "none",
                    "-S",
                    "-qmp",
                    f"unix:{qmp_sock},server=on,wait=off",
                    "-gdb",
                    f"tcp:127.0.0.1:{port}",
                ]
                proc: Optional[subprocess.Popen] = None
                with stderr_path.open("wb") as err_fp:
                    try:
                        proc = slot.popen(cmd, stdout=subprocess.DEVNULL, stderr=err_fp)
                        wait_for_socket(qmp_sock, timeout_s=10.0, proc=proc)
                        with QMPClient(qmp_sock, timeout_s=5.0) as qmp:
                            qmp.command("query-status")
                            ok, reply = probe_gdb_rsp(port, timeout_s=8.0, proc=proc)
                            qmp.quit()
                        rc = proc.wait(timeout=5.0)
                        last_rc = rc
                        if ok and rc == 0:
                            return _check(
                                "gdb_stub_attach",
                                True,
                                f"port={port}, reply={reply!r}, rc={rc}",
                                {"port": port, "rc": rc, "attempt": attempt + 1},
                            )
                        last_reply = reply if not ok else f"non-zero exit rc={rc}"
                    except Exception as exc:
                        last_reply = str(exc)
                    finally:
                        terminate_process(proc)
                last_err_tail = stderr_path.read_text(encoding="utf-8", errors="replace")[-500:]
                if "address already in use" in last_err_tail.lower() or "failed to bind" in last_err_tail.lower():
                    continue
                break
        return _check(
            "gdb_stub_attach",
            False,
            f"port={last_port}, rc={last_rc}, err={last_reply}; stderr={last_err_tail!r}",
            {"port": last_port, "rc": last_rc},
        )


def check_tcg_plugin_load(qemu_bin: Path, plugin_path: Path, needs_ftrace_funcs: bool = False) -> Dict[str, Any]:
    name = f"tcg_plugin_{plugin_path.stem}"
    if not plugin_path.is_file():
        return _check(name, False, f"Plugin missing: {plugin_path}")

    with tempfile.TemporaryDirectory(prefix=f"z63-t2-{plugin_path.stem}-") as td:
        tmp = Path(td)
        bios_stub = tmp / "bios_stub.bin"
        _make_sparse_file(bios_stub, 64 * 1024)
        qmp_sock = tmp / "qmp.sock"
        stderr_path = tmp / "plugin_stderr.log"
        if needs_ftrace_funcs:
            funcs_file = tmp / "funcs.txt"
            funcs_file.write_text("0x40168000 boot_entry\n", encoding="utf-8")
            out_file = tmp / "ftrace.log"
            plug_arg = f"{plugin_path},funcs={funcs_file},out={out_file}"
        else:
            plug_arg = str(plugin_path)
        cmd = [
            str(qemu_bin),
            "-M",
            "nikon-z63,sio-sink=9:8:7",
            "-cpu",
            "cortex-a53",
            "-smp",
            "4,maxcpus=5",
            "-bios",
            str(bios_stub),
            "-accel",
            "tcg,thread=single",
            "-display",
            "none",
            "-monitor",
            "none",
            "-serial",
            "none",
            "-S",
            "-qmp",
            f"unix:{qmp_sock},server=on,wait=off",
            "-plugin",
            plug_arg,
        ]
        proc: Optional[subprocess.Popen] = None
        with QemuSlotLock(label=f"tier2:{name}") as slot, stderr_path.open("wb") as err_fp:
            try:
                proc = slot.popen(cmd, stdout=subprocess.DEVNULL, stderr=err_fp)
                wait_for_socket(qmp_sock, timeout_s=10.0, proc=proc)
                with QMPClient(qmp_sock) as qmp:
                    status = qmp.command("query-status")
                    qmp.quit()
                rc = proc.wait(timeout=5.0)
            except Exception as exc:
                err_txt = stderr_path.read_text(encoding="utf-8", errors="replace")[-1000:]
                return _check(name, False, f"Plugin launch/QMP failed: {exc}; stderr={err_txt!r}")
            finally:
                terminate_process(proc)

        err_txt = stderr_path.read_text(encoding="utf-8", errors="replace")
        bad_err = any(k in err_txt.lower() for k in ["failed to load plugin", "could not load plugin", "undefined symbol"])
        ok = (rc == 0) and not bad_err
        detail = f"rc={rc}, status={status.get('status')}, plugin={plugin_path.name}" if ok else f"rc={rc}, stderr={err_txt[-500:]!r}"
        return _check(name, ok, detail, {"plugin": str(plugin_path), "rc": rc})


def run_tier2(
    qemu_bin: Path,
    q_dir: Path = DEFAULT_Q,
    inject_fail: bool = False,
) -> Dict[str, Any]:
    plugins_dir = q_dir / "z63-tools" / "plugins"
    checks = [
        check_sdhci_present_state_hotplug(qemu_bin, inject_fail=inject_fail),
        check_gdb_stub_attach(qemu_bin),
        check_tcg_plugin_load(qemu_bin, plugins_dir / "libz63ftrace.so", needs_ftrace_funcs=True),
        check_tcg_plugin_load(qemu_bin, plugins_dir / "libz63watch.so"),
    ]
    passed = all(c["pass"] for c in checks)
    return {
        "tier": "mmio",
        "original_firmware_loaded": False,
        "qemu_bin": str(qemu_bin),
        "qemu_sha256": hashlib.sha256(qemu_bin.read_bytes()).hexdigest() if qemu_bin.is_file() else None,
        "pass": passed,
        "passed_count": sum(1 for c in checks if c["pass"]),
        "total_count": len(checks),
        "checks": checks,
    }


if __name__ == "__main__":
    import argparse

    ap = argparse.ArgumentParser(description="Tier 2: Z6III MMIO & device contracts (firmware-free)")
    ap.add_argument("--qemu-bin", required=True, type=Path)
    ap.add_argument("--q-dir", default=DEFAULT_Q, type=Path)
    ap.add_argument("--inject-fail", action="store_true")
    args = ap.parse_args()

    res = run_tier2(qemu_bin=args.qemu_bin, q_dir=args.q_dir, inject_fail=args.inject_fail)
    print(json.dumps(res, indent=2, ensure_ascii=False))
    sys.exit(0 if res["pass"] else 1)
