#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Single-command entrypoint for the Z6III Three-Tier Automated Regression Harness.

Usage examples (run inside WSL Ubuntu-24.04 as user nikon):
  python3 run_regression.py --qemu-bin build/qemu-system-aarch64 --tier host --smoke
  python3 run_regression.py --qemu-bin <bin> --tier all --smoke --out /tmp/reg_smoke.json
  python3 run_regression.py --qemu-bin <bin> --tier all --full --parallel 4 --resume /tmp/results.json --out /tmp/reg_full.json
  python3 run_regression.py --qemu-bin <bin> --tier host --smoke --inject-fail   # red->green negative verification
  python3 run_regression.py --selftest                                          # zero-QEMU harness self-test
  python3 run_regression.py --selftest --inject-fail                            # zero-QEMU red->green self-test
"""
from __future__ import annotations

import argparse
import contextlib
import datetime
import hashlib
import json
import os
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
from typing import Any, Dict, Iterator, List, Optional

try:
    import fcntl  # type: ignore
except ImportError:
    fcntl = None  # type: ignore

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from qmp_client import MAX_QEMU_SLOTS, poll_until
from tier1_host_contracts import DEFAULT_BASELINES, DEFAULT_LAB, DEFAULT_Q, run_tier1
from tier2_mmio_contracts import run_tier2
from tier3_guest_acceptance import resolve_assets_dir, run_tier3

DEFAULT_PARALLEL = 4

TIER3_SMOKE_CASES: List[str] = ["cold_boot", "jpeg_playback_lv", "single_nef14", "debug_base"]
TIER3_INJECT_FAIL_SUPPORTED = ("cold_boot", "dual_card_rw")
TIER3_FULL_CASES: List[str] = [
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


def _utc_now() -> str:
    return datetime.datetime.now(datetime.timezone.utc).isoformat()


def _clamp_parallel(value: int) -> int:
    return max(1, min(int(value), MAX_QEMU_SLOTS))


def _can_resume_tier(tier_name: str) -> bool:
    """Host integrity contracts (tier:host) must NEVER be skipped via --resume."""
    return tier_name != "host"


def _compute_harness_sha256(script_dir: Path) -> str:
    h = hashlib.sha256()
    for pf in sorted(script_dir.glob("*.py")):
        if pf.is_file():
            h.update(pf.name.encode("utf-8"))
            h.update(b"\0")
            h.update(hashlib.sha256(pf.read_bytes()).hexdigest().encode("ascii"))
            h.update(b"\n")
    return h.hexdigest()


def _sha256_file_stream(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def _pick_first_existing(*cands: Path) -> Path:
    for p in cands:
        if p.is_file():
            return p
    return cands[0]


def _compute_runtime_assets_sha256(lab_dir: Path, q_dir: Path, fast_snor: bool) -> str:
    """Hash the runtime assets/presets/plugins that actually exist.

    Missing optional presets are represented as MISSING without failing; this keeps
    --resume bound to the real inputs while allowing a source-only / stock-SNOR setup.
    """
    assets_dir = resolve_assets_dir(lab_dir)
    stage_assets = lab_dir / "stage-assets"
    firmware_dir = lab_dir / "firmware"
    presets_dir = lab_dir / "assets" / "presets"
    target_set: set[Path] = set()
    for d in (assets_dir, stage_assets):
        for n in ("bars.raw", "bios.bi", "loader.bin", "mcu.bi", "nand.img", "snor.bin", "top.bin"):
            target_set.add(d / n)
    for n in ("snor_es_jpeg.bin", "snor_es_nef14.bin"):
        target_set.add(presets_dir / n)
    for n in ("loader_0x40000000-0x40160000.bin", "ex2010_0200a0.bi"):
        target_set.add(firmware_dir / n)
    for n in ("libz63ftrace.so", "libz63watch.so"):
        target_set.add(q_dir / "z63-tools" / "plugins" / n)
    target_set.add(q_dir / "z63-tools" / "audit_nef.py")
    target_set.add(q_dir / "z63-tools" / "ptp.py")
    target_set.add(q_dir / "tools" / "regression" / "ptp_remote.py")
    if presets_dir.is_dir():
        target_set.update(presets_dir.glob("*.bin"))

    h = hashlib.sha256()
    h.update(f"fast_snor\0{bool(fast_snor)}\n".encode("utf-8"))
    h.update(f"assets_dir\0{assets_dir}\n".encode("utf-8"))
    for p in sorted(target_set, key=lambda x: str(x)):
        digest = _sha256_file_stream(p) if p.is_file() else "MISSING"
        h.update(f"{p}\0{digest}\n".encode("utf-8"))
    return h.hexdigest()


class ResumeLedger:
    """Thread-safe & cross-process flock-protected checkpoint ledger (results.json).

    - Binds persisted cases to `context` (e.g. `qemu_sha256`, `harness_sha256`,
      `assets_sha256`, `mode`, `fast_snor`); if any bound digest or run mode
      changes, stale `pass=True` entries are automatically invalidated rather
      than silently skipped.
    - Uses sidecar `fcntl.flock` + atomic `os.replace` around both reads and
      read-modify-write so concurrent processes never observe stale passes or
      lose updates, and corruption/deletion always clears cached state.
    """

    def __init__(self, path: Path, context: Optional[Dict[str, Any]] = None) -> None:
        self.path = Path(path)
        self.context: Dict[str, Any] = dict(context) if context else {}
        self._lock = threading.Lock()
        self.data: Dict[str, Any] = self._empty_state()
        with self._lock, self._flock_guard():
            self._load_unlocked()

    def _empty_state(self) -> Dict[str, Any]:
        return {
            "version": 2,
            "meta": dict(self.context),
            "updated_at": _utc_now(),
            "cases": {},
        }

    @contextlib.contextmanager
    def _flock_guard(self) -> Iterator[None]:
        if fcntl is None:
            yield
            return
        self.path.parent.mkdir(parents=True, exist_ok=True)
        lock_path = self.path.with_name(self.path.name + ".lock")
        flags = os.O_CREAT | os.O_RDWR | getattr(os, "O_NOFOLLOW", 0)
        fd = os.open(str(lock_path), flags, 0o600)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX)
            yield
        finally:
            try:
                fcntl.flock(fd, fcntl.LOCK_UN)
            finally:
                os.close(fd)

    def _context_matches(self, loaded_meta: Any) -> bool:
        if not self.context:
            return True
        if not isinstance(loaded_meta, dict):
            return False
        for k, v in self.context.items():
            if loaded_meta.get(k) != v:
                return False
        return True

    def _load_unlocked(self) -> None:
        if not self.path.is_file():
            self.data = self._empty_state()
            return
        try:
            loaded = json.loads(self.path.read_text(encoding="utf-8"))
            if isinstance(loaded, dict) and isinstance(loaded.get("cases"), dict):
                if self._context_matches(loaded.get("meta")):
                    self.data = loaded
                    if self.context:
                        self.data["meta"] = dict(self.context)
                    return
            # Schema invalid or context changed -> invalidate stale ledger
            self.data = self._empty_state()
        except Exception:
            # Corrupted or unreadable ledger -> clear any previously cached passes
            self.data = self._empty_state()

    def get(self, key: str) -> Optional[Dict[str, Any]]:
        with self._lock, self._flock_guard():
            self._load_unlocked()
            entry = self.data.get("cases", {}).get(key)
            return dict(entry) if isinstance(entry, dict) else None

    def get_passed(self, *keys: str) -> Optional[Dict[str, Any]]:
        """Atomically read the first passing entry among `keys` under a single lock."""
        with self._lock, self._flock_guard():
            self._load_unlocked()
            cases = self.data.get("cases", {})
            for key in keys:
                entry = cases.get(key)
                if isinstance(entry, dict) and entry.get("pass") is True:
                    return dict(entry)
            return None

    def is_passed(self, key: str) -> bool:
        return self.get_passed(key) is not None

    def record(self, key: str, passed: bool, detail: str) -> Dict[str, Any]:
        entry: Dict[str, Any] = {
            "pass": bool(passed),
            "detail": str(detail),
            "ts": _utc_now(),
        }
        with self._lock, self._flock_guard():
            # Reload latest on-disk state inside flock to prevent cross-process lost-update
            self._load_unlocked()
            self.data.setdefault("cases", {})[key] = entry
            if self.context:
                self.data["meta"] = dict(self.context)
            self.data["updated_at"] = entry["ts"]
            self._flush_locked()
        return entry

    def _flush_locked(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        tmp_path = self.path.with_name(self.path.name + f".tmp.{os.getpid()}.{threading.get_ident()}")
        tmp_path.write_text(
            json.dumps(self.data, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8",
        )
        os.replace(tmp_path, self.path)


def _run_selftest(inject_fail: bool = False) -> int:
    """Zero-QEMU unit self-test for poll_until, --resume ledger, --parallel clamp, and --inject-fail."""
    t_start = time.monotonic()
    checks: List[Dict[str, Any]] = []

    # 1. poll_until early-return (<0.3s) + timeout contract
    # When --inject-fail is active, genuinely inject a broken predicate so the real assertion fails.
    calls = {"n": 0}

    def _pred_ready() -> Any:
        calls["n"] += 1
        if inject_fail:
            return False
        return {"ready": True, "calls": calls["n"]} if calls["n"] >= 2 else False

    t0 = time.monotonic()
    got = poll_until(_pred_ready, timeout_s=(0.06 if inject_fail else 5.0), interval_s=(0.02 if inject_fail else 0.1))
    dt_early = time.monotonic() - t0

    t1 = time.monotonic()
    got_timeout = poll_until(lambda: False, timeout_s=0.12, interval_s=0.05)
    dt_timeout = time.monotonic() - t1

    poll_ok = (
        isinstance(got, dict)
        and got.get("ready") is True
        and dt_early < 0.3
        and got_timeout is None
        and dt_timeout < 0.5
    )
    checks.append(
        {
            "name": "poll_until_early_return",
            "pass": poll_ok,
            "detail": f"early_dt={dt_early:.3f}s (<0.3s), calls={calls['n']}, timeout_dt={dt_timeout:.3f}s, timeout_val={got_timeout}",
        }
    )

    # 2. --resume ledger persistence & skip behavior (+ --no-resume override)
    try:
        with tempfile.TemporaryDirectory(prefix="z63_reg_selftest_") as td:
            ledger_path = Path(td) / "results.json"
            cases = ["case_a", "case_b", "case_c"]

            # Pass 1: case_a=PASS, case_b=FAIL, case_c=PASS
            led1 = ResumeLedger(ledger_path)
            for c, ok in [("case_a", True), ("case_b", False), ("case_c", True)]:
                led1.record(f"guest:{c}", ok, f"pass1_{'ok' if ok else 'fail'}")

            raw_on_disk = json.loads(ledger_path.read_text(encoding="utf-8"))
            schema_ok = all(
                set(raw_on_disk["cases"][f"guest:{c}"].keys()) >= {"pass", "detail", "ts"}
                for c in cases
            )

            # Pass 2 (--resume): must skip case_a & case_c, execute only case_b
            led2 = ResumeLedger(ledger_path)
            executed_pass2: List[str] = []
            for c in cases:
                if led2.is_passed(f"guest:{c}"):
                    continue
                executed_pass2.append(c)
                led2.record(f"guest:{c}", True, "pass2_recovered")

            # Pass 3 (--resume --no-resume): must re-run all 3 cases
            led3 = ResumeLedger(ledger_path)
            no_resume = True
            executed_pass3: List[str] = []
            for c in cases:
                if (not no_resume) and led3.is_passed(f"guest:{c}"):
                    continue
                executed_pass3.append(c)

            # Pass 4 (context mismatch): changed qemu_sha256 must invalidate stale pass=True
            ctx_a = {"qemu_sha256": "aaaa1111", "mode": "smoke", "fast_snor": True}
            ctx_b = {"qemu_sha256": "bbbb2222", "mode": "smoke", "fast_snor": True}
            ctx_ledger_path = Path(td) / "ctx_results.json"
            led_a = ResumeLedger(ctx_ledger_path, context=ctx_a)
            led_a.record("guest:cold_boot", True, "passed_on_a")
            led_b = ResumeLedger(ctx_ledger_path, context=ctx_b)
            ctx_invalidated = not led_b.is_passed("guest:cold_boot")

            # Pass 5 (concurrent flock write): two separate ledger handles must not lose updates
            led_c1 = ResumeLedger(ctx_ledger_path, context=ctx_b)
            led_c2 = ResumeLedger(ctx_ledger_path, context=ctx_b)
            led_c1.record("guest:case_x", True, "from_c1")
            led_c2.record("guest:case_y", False, "from_c2")
            led_check = ResumeLedger(ctx_ledger_path, context=ctx_b)
            flock_merge_ok = (
                led_check.is_passed("guest:case_x")
                and (led_check.get("guest:case_y") or {}).get("pass") is False
            )

            # Pass 6 (host tier must NEVER be skipped via --resume even when marked passed)
            led_check.record("tier:host", True, "stale_host_pass")
            host_never_resumed = (
                led_check.is_passed("tier:host")
                and (not _can_resume_tier("host"))
                and _can_resume_tier("mmio")
                and _can_resume_tier("guest")
            )

            # Pass 7 (cross-handle live reload & corruption reset)
            led_c1.record("guest:live_case", True, "from_c1_pass")
            saw_pass = led_c2.is_passed("guest:live_case")
            led_c2.record("guest:live_case", False, "from_c2_fail")
            cross_handle_invalidated = saw_pass and (not led_c1.is_passed("guest:live_case"))

            # Corrupt disk ledger and verify cached passes are cleared (not republished)
            led_c1.record("guest:pre_corrupt", True, "cached_pass")
            ctx_ledger_path.write_text("{corrupt json", encoding="utf-8")
            corrupt_cleared_on_get = not led_c1.is_passed("guest:pre_corrupt")
            led_c1.record("guest:post_corrupt", True, "fresh_only")
            corrupt_no_republish = (not led_c1.is_passed("guest:pre_corrupt")) and led_c1.is_passed("guest:post_corrupt")

            # Pass 8 (codex_111 F01 + codex_120 B20-03: runtime asset fingerprint includes snor_es_jpeg.bin,
            # stage-assets, and firmware/{loader_0x40000000-0x40160000.bin,ex2010_0200a0.bi} even when fast_snor=False)
            fake_lab = Path(td) / "fake_lab"
            fake_q = Path(td) / "fake_q"
            (fake_lab / "assets" / "presets").mkdir(parents=True, exist_ok=True)
            (fake_lab / "stage-assets").mkdir(parents=True, exist_ok=True)
            (fake_lab / "firmware").mkdir(parents=True, exist_ok=True)
            sd_snor = fake_lab / "assets" / "presets" / "snor_es_jpeg.bin"
            stage_bios = fake_lab / "stage-assets" / "bios.bi"
            fw_loader = fake_lab / "firmware" / "loader_0x40000000-0x40160000.bin"
            fw_mcu = fake_lab / "firmware" / "ex2010_0200a0.bi"
            sd_snor.write_bytes(b"SNOR_V1")
            stage_bios.write_bytes(b"BIOS_V1")
            fw_loader.write_bytes(b"LOADER_V1")
            fw_mcu.write_bytes(b"MCU_V1")
            fp1 = _compute_runtime_assets_sha256(fake_lab, fake_q, fast_snor=False)
            sd_ledger_path = Path(td) / "sd_results.json"
            led_sd1 = ResumeLedger(sd_ledger_path, context={"assets_sha256": fp1, "fast_snor": False})
            led_sd1.record("guest:sd_write", True, "sd_pass_v1")
            sd_snor.write_bytes(b"SNOR_V2_MUTATED")
            fp2 = _compute_runtime_assets_sha256(fake_lab, fake_q, fast_snor=False)
            led_sd2 = ResumeLedger(sd_ledger_path, context={"assets_sha256": fp2, "fast_snor": False})
            stage_bios.write_bytes(b"BIOS_V2_MUTATED")
            fp3 = _compute_runtime_assets_sha256(fake_lab, fake_q, fast_snor=False)
            fw_loader.write_bytes(b"LOADER_V2_MUTATED")
            fp4 = _compute_runtime_assets_sha256(fake_lab, fake_q, fast_snor=False)
            fw_mcu.write_bytes(b"MCU_V2_MUTATED")
            fp5 = _compute_runtime_assets_sha256(fake_lab, fake_q, fast_snor=False)
            sd_assets_invalidated = (
                (fp1 != fp2)
                and (fp2 != fp3)
                and (fp3 != fp4)
                and (fp4 != fp5)
                and (not led_sd2.is_passed("guest:sd_write"))
            )

            resume_ok = (
                schema_ok
                and executed_pass2 == ["case_b"]
                and led3.is_passed("guest:case_b")
                and executed_pass3 == cases
                and ctx_invalidated
                and flock_merge_ok
                and host_never_resumed
                and cross_handle_invalidated
                and corrupt_cleared_on_get
                and corrupt_no_republish
                and sd_assets_invalidated
            )
            checks.append(
                {
                    "name": "resume_ledger_skip",
                    "pass": resume_ok,
                    "detail": (
                        f"schema_ok={schema_ok}, pass2_ran={executed_pass2}, "
                        f"ctx_invalidated={ctx_invalidated}, flock_merge={flock_merge_ok}, "
                        f"host_never_resumed={host_never_resumed}, "
                        f"cross_handle_invalidated={cross_handle_invalidated}, "
                        f"corrupt_cleared={corrupt_cleared_on_get and corrupt_no_republish}, "
                        f"sd_assets_invalidated={sd_assets_invalidated}"
                    ),
                }
            )
    except Exception as exc:
        checks.append({"name": "resume_ledger_skip", "pass": False, "detail": f"exception: {exc}"})

    # 3. --parallel clamping (default 4, capped at MAX_QEMU_SLOTS=5, min 1)
    p_def = _clamp_parallel(DEFAULT_PARALLEL)
    p_hi = _clamp_parallel(99)
    p_lo = _clamp_parallel(0)
    par_ok = (p_def == 4) and (p_hi == MAX_QEMU_SLOTS) and (p_lo == 1)
    checks.append(
        {
            "name": "parallel_clamp_contract",
            "pass": par_ok,
            "detail": f"default={p_def}, cap(99)={p_hi} (max={MAX_QEMU_SLOTS}), floor(0)={p_lo}",
        }
    )

    overall_pass = all(c["pass"] for c in checks)
    elapsed_s = round(time.monotonic() - t_start, 3)
    print(f"=== Z6III Regression Self-Test (zero-QEMU, inject_fail={inject_fail}) ===")
    for ck in checks:
        c_st = "PASS" if ck["pass"] else "FAIL"
        print(f"  - {ck['name']}: {c_st} | {ck['detail']}")
    print(f"OVERALL: {'PASS' if overall_pass else 'FAIL'} in {elapsed_s}s")
    return 0 if overall_pass else 1


def _run_guest_with_resume(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    is_full: bool,
    case_list: Optional[List[str]],
    inject_fail: bool,
    fast_snor: bool,
    parallel_workers: int,
    ledger: ResumeLedger,
    use_resume: bool,
) -> Dict[str, Any]:
    selected = case_list if case_list else (TIER3_FULL_CASES if is_full else TIER3_SMOKE_CASES)
    skipped_checks: Dict[str, List[Dict[str, Any]]] = {}
    pending: List[str] = []

    for c in selected:
        key = f"guest:{c}"
        entry = ledger.get_passed(key, c) if use_resume else None
        if entry is not None:
            skipped_checks[c] = [
                {
                    "name": c,
                    "pass": True,
                    "detail": f"RESUMED (skipped; passed at {entry.get('ts', 'unknown')}): {entry.get('detail', '')}",
                    "resumed": True,
                }
            ]
        else:
            pending.append(c)

    ran_checks: Dict[str, List[Dict[str, Any]]] = {}
    workers = _clamp_parallel(min(parallel_workers, max(1, len(pending))))

    def _exec_one(case_name: str) -> List[Dict[str, Any]]:
        sub = run_tier3(
            qemu_bin=qemu_bin,
            lab_dir=lab_dir,
            q_dir=q_dir,
            full=is_full,
            cases=[case_name],
            inject_fail=inject_fail,
            fast_snor=fast_snor,
            parallel=1,
        )
        sub_checks = list(sub.get("checks", []))
        case_ok = bool(sub.get("pass")) and all(bool(ck.get("pass")) for ck in sub_checks)
        summary = "; ".join(f"{ck['name']}={ck['detail']}" for ck in sub_checks)
        if not inject_fail:
            ledger.record(f"guest:{case_name}", case_ok, summary)
            for ck in sub_checks:
                if ck["name"] != case_name:
                    ledger.record(f"guest:{ck['name']}", bool(ck.get("pass")), str(ck.get("detail", "")))
        return sub_checks

    if workers <= 1 or len(pending) <= 1:
        for c in pending:
            ran_checks[c] = _exec_one(c)
    else:
        with ThreadPoolExecutor(max_workers=workers) as ex:
            fut_map = {ex.submit(_exec_one, c): c for c in pending}
            for fut in as_completed(fut_map):
                c = fut_map[fut]
                ran_checks[c] = fut.result()

    checks: List[Dict[str, Any]] = []
    for c in selected:
        if c in skipped_checks:
            checks.extend(skipped_checks[c])
        elif c in ran_checks:
            checks.extend(ran_checks[c])

    passed = all(ck["pass"] for ck in checks)
    return {
        "tier": "guest",
        "original_firmware_loaded": True,
        "mode": "full" if is_full else "smoke",
        "fast_snor": bool(fast_snor),
        "parallel": workers,
        "resumed_count": len(skipped_checks),
        "qemu_bin": str(qemu_bin),
        "qemu_sha256": hashlib.sha256(qemu_bin.read_bytes()).hexdigest() if qemu_bin.is_file() else None,
        "pass": passed,
        "passed_count": sum(1 for ck in checks if ck["pass"]),
        "total_count": len(checks),
        "checks": checks,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Z6III Three-Tier Regression Harness")
    ap.add_argument("--qemu-bin", required=False, default=None, type=Path, help="Path to qemu-system-aarch64 binary to test")
    ap.add_argument(
        "--tier",
        default="all",
        choices=["all", "host", "mmio", "guest", "1", "2", "3"],
        help="Which regression tier(s) to execute (1=host, 2=mmio, 3=guest)",
    )
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--smoke", action="store_true", help="Fast smoke mode (default)")
    mode.add_argument("--full", action="store_true", help="Full acceptance mode (10x cold boot, all hooks, 10min stress)")
    ap.add_argument("--cases", default="", help="Optional comma-separated Tier 3 cases override")
    ap.add_argument("--lab-dir", default=DEFAULT_LAB, type=Path)
    ap.add_argument("--q-dir", default=DEFAULT_Q, type=Path)
    ap.add_argument("--baselines", default=DEFAULT_BASELINES, type=Path)
    ap.add_argument("--tier1-mode", default="repo", choices=["repo", "lab"], help="Tier 1 mode: repo (public source/asset contracts) or lab (internal frozen-backup locks)")
    ap.add_argument("--iso-src", default=None, type=Path, help="Optional isolated QEMU source dir for Tier 1 hygiene check")
    ap.add_argument("--win-repo", default=None, type=Path, help="Optional lab-mode git repo path for Tier 1 hygiene check")
    ap.add_argument("--out", default=None, type=Path, help="Optional path to write full JSON report")
    ap.add_argument("--inject-fail", action="store_true", help="Intentional failure injection for red->green verification")
    ap.add_argument("--fast-snor", action="store_true", help="Use read-only SNOR presets for fast Tier 3 runs")
    ap.add_argument(
        "--parallel",
        type=int,
        default=DEFAULT_PARALLEL,
        help=f"Tier 3 concurrent worker count (default {DEFAULT_PARALLEL}, clamped to 1..{MAX_QEMU_SLOTS}, guarded by QemuSlotLock)",
    )
    ap.add_argument(
        "--resume",
        default=None,
        type=Path,
        help="Checkpoint ledger JSON (e.g. results.json); persists pass/detail/ts per case and skips passed items on rerun",
    )
    ap.add_argument(
        "--no-resume",
        action="store_true",
        help="Re-run all selected cases even if marked passed in --resume ledger (still updates ledger)",
    )
    ap.add_argument(
        "--selftest",
        action="store_true",
        help="Run zero-QEMU self-test verifying poll_until, --resume ledger, --parallel clamp, and --inject-fail",
    )
    args = ap.parse_args()

    if args.selftest:
        return _run_selftest(inject_fail=bool(args.inject_fail))

    tier_alias = {"1": "host", "2": "mmio", "3": "guest"}
    tier_norm = tier_alias.get(args.tier, args.tier)

    if args.qemu_bin is None:
        if tier_norm == "host":
            args.qemu_bin = args.q_dir / "build" / "qemu-system-aarch64"
        else:
            ap.error("--qemu-bin is required unless --selftest or --tier host/1 is specified")

    is_full = bool(args.full)
    parallel_workers = _clamp_parallel(args.parallel)
    qemu_sha = _sha256_file_stream(args.qemu_bin) if args.qemu_bin.is_file() else None
    tiers_to_run = ["host", "mmio", "guest"] if tier_norm == "all" else [tier_norm]
    case_list = [c.strip() for c in args.cases.split(",") if c.strip()] or None

    # F05: Refuse unsupported --inject-fail on Tier 3 cases upfront with distinct exit code 2
    # so a red->green gate cannot mistake an untested/unsupported case for a valid negative test.
    if args.inject_fail and "guest" in tiers_to_run:
        selected_t3 = case_list if case_list else (TIER3_FULL_CASES if is_full else TIER3_SMOKE_CASES)
        unsupported = [c for c in selected_t3 if c not in TIER3_INJECT_FAIL_SUPPORTED]
        if unsupported:
            print(
                f"UNSUPPORTED_INJECT_FAIL: Tier 3 --inject-fail is only implemented for "
                f"{list(TIER3_INJECT_FAIL_SUPPORTED)}; unsupported cases requested: {unsupported}",
                file=sys.stderr,
            )
            return 2

    ledger: Optional[ResumeLedger] = None
    if args.resume is not None:
        ledger_ctx = {
            "qemu_sha256": qemu_sha,
            "harness_sha256": _compute_harness_sha256(SCRIPT_DIR),
            "assets_sha256": _compute_runtime_assets_sha256(args.lab_dir, args.q_dir, bool(args.fast_snor)),
            "mode": "full" if is_full else "smoke",
            "fast_snor": bool(args.fast_snor),
            "q_dir": str(args.q_dir),
            "lab_dir": str(args.lab_dir),
        }
        ledger = ResumeLedger(args.resume, context=ledger_ctx)
    use_resume = (ledger is not None) and (not args.no_resume) and (not args.inject_fail)
    record_to_ledger = (ledger is not None) and (not args.inject_fail)

    t_start = time.monotonic()

    results: List[Dict[str, Any]] = []
    for t in tiers_to_run:
        if t == "host":
            # Host integrity contracts must NEVER be skipped via --resume.
            res_t1 = run_tier1(
                qemu_bin=args.qemu_bin,
                lab_dir=args.lab_dir,
                q_dir=args.q_dir,
                baselines_path=args.baselines,
                iso_src=args.iso_src,
                win_repo=args.win_repo,
                inject_fail=args.inject_fail,
                mode=args.tier1_mode,
            )
            results.append(res_t1)
            if record_to_ledger and ledger is not None:
                for ck in res_t1.get("checks", []):
                    ledger.record(f"host:{ck['name']}", bool(ck.get("pass")), str(ck.get("detail", "")))
                ledger.record(
                    "tier:host",
                    bool(res_t1.get("pass")),
                    f"{res_t1.get('passed_count', 0)}/{res_t1.get('total_count', 0)} checks passed",
                )
        elif t == "mmio":
            mmio_entry = (
                ledger.get_passed("tier:mmio")
                if (use_resume and _can_resume_tier("mmio") and ledger is not None)
                else None
            )
            if mmio_entry is not None:
                results.append(
                    {
                        "tier": "mmio",
                        "pass": True,
                        "passed_count": 1,
                        "total_count": 1,
                        "resumed": True,
                        "checks": [
                            {
                                "name": "tier:mmio",
                                "pass": True,
                                "detail": f"RESUMED (skipped; passed at {mmio_entry.get('ts', 'unknown')}): {mmio_entry.get('detail', '')}",
                                "resumed": True,
                            }
                        ],
                    }
                )
            else:
                res_t2 = run_tier2(
                    qemu_bin=args.qemu_bin,
                    q_dir=args.q_dir,
                    inject_fail=args.inject_fail,
                )
                results.append(res_t2)
                if record_to_ledger and ledger is not None:
                    for ck in res_t2.get("checks", []):
                        ledger.record(f"mmio:{ck['name']}", bool(ck.get("pass")), str(ck.get("detail", "")))
                    ledger.record(
                        "tier:mmio",
                        bool(res_t2.get("pass")),
                        f"{res_t2.get('passed_count', 0)}/{res_t2.get('total_count', 0)} checks passed",
                    )
        elif t == "guest":
            if ledger is not None:
                res_t3 = _run_guest_with_resume(
                    qemu_bin=args.qemu_bin,
                    lab_dir=args.lab_dir,
                    q_dir=args.q_dir,
                    is_full=is_full,
                    case_list=case_list,
                    inject_fail=args.inject_fail,
                    fast_snor=args.fast_snor,
                    parallel_workers=parallel_workers,
                    ledger=ledger,
                    use_resume=use_resume,
                )
            else:
                res_t3 = run_tier3(
                    qemu_bin=args.qemu_bin,
                    lab_dir=args.lab_dir,
                    q_dir=args.q_dir,
                    full=is_full,
                    cases=case_list,
                    inject_fail=args.inject_fail,
                    fast_snor=args.fast_snor,
                    parallel=parallel_workers,
                )
            results.append(res_t3)

    overall_pass = all(r["pass"] for r in results)
    elapsed_s = round(time.monotonic() - t_start, 2)

    report: Dict[str, Any] = {
        "timestamp": _utc_now(),
        "qemu_bin": str(args.qemu_bin),
        "qemu_sha256": qemu_sha,
        "tier_arg": args.tier,
        "mode": "full" if is_full else "smoke",
        "parallel": parallel_workers,
        "resume": str(args.resume) if args.resume is not None else None,
        "no_resume": bool(args.no_resume),
        "inject_fail": bool(args.inject_fail),
        "elapsed_s": elapsed_s,
        "pass": overall_pass,
        "tiers": results,
    }

    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    # Concise human-readable summary
    print(
        f"=== Z6III Regression ({report['mode']}, tier={args.tier}, "
        f"parallel={parallel_workers}, inject_fail={args.inject_fail}) ==="
    )
    print(f"QEMU: {args.qemu_bin} (sha256={(qemu_sha or 'MISSING')[:16]})")
    for tr in results:
        status = "PASS" if tr["pass"] else "FAIL"
        print(f"  [Tier {tr['tier']}] {status} ({tr['passed_count']}/{tr['total_count']})")
        for ck in tr["checks"]:
            c_st = "PASS" if ck["pass"] else "FAIL"
            print(f"    - {ck['name']}: {c_st} | {ck['detail']}")
    print(f"OVERALL: {'PASS' if overall_pass else 'FAIL'} in {elapsed_s}s")
    return 0 if overall_pass else 1


if __name__ == "__main__":
    sys.exit(main())
