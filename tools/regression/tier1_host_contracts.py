#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Tier 1: Host Contracts (firmware-free, zero QEMU execution).

Verifies:
Repo mode (default for a standalone clone):
1. S45 source-file manifest lock (baseline/S45_MANIFEST.json).
2. Baseline metadata self-consistency.
3. Target --qemu-bin exists, is executable, and its SHA-256 is recorded.
4. Required runtime assets & TCG plugins present.
5. Repository hygiene (clean tracked tree, no large/forbidden files tracked).
6. Regression harness Python syntax cleanliness.
7. Seqlock live-frame reader contract.
8. Privacy scan of tracked files and commit identities.

Lab mode (`--tier1-mode lab`) keeps the internal frozen-backup and $Q five-way lock checks.
"""
from __future__ import annotations

import hashlib
import json
import os
import py_compile
import re
import stat
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path
from typing import Any, Dict, List, Optional

_REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_LAB = Path(os.environ.get("Z63_LAB", str(_REPO_ROOT)))
DEFAULT_Q = Path(os.environ.get("Z63_QDIR", str(_REPO_ROOT)))
DEFAULT_BASELINES = Path(os.environ.get("Z63_BASELINES", "/etc/nikon-z63/baselines.json"))
REPO_MANIFEST_REL = Path("baseline") / "S45_MANIFEST.json"
EXPECTED_REPO_BINARY_SHA256 = "8a8c751e640f31960f01da78e68dcf959d3387657ceb62ae4dc3d0bc439a10ca"

ACTIVE_BASELINE_ID = "BL-20261211-S45"
EXPECTED_Q_HEAD = "a4c8f87f740a670acd41562aeab61029f470648b"
EXPECTED_Q_DIFF_SHA256 = "4a981d875d23f09c4bb4d7f144bc9b97e87417d0f20318c3797ca44e4391827f"
EXPECTED_Q_DIFF_HEAD_SHA256 = "1fea8c30b26169aca8115633a88c4ea9159e160a8c01feeb22f696debdb1aca3"
EXPECTED_Q_BIN_SHA256 = "8a8c751e640f31960f01da78e68dcf959d3387657ceb62ae4dc3d0bc439a10ca"
EXPECTED_Q_UNTRACKED_FILES = (
    "hw/arm/nikon-dma-observe.h",
    "hw/arm/nikon-expeed-register-image.h",
    "hw/arm/nikon-wave5-decode.h",
    "hw/arm/nikon-z63-ae.h",
    "hw/arm/nikon-z63-af-neupro.h",
    "hw/arm/nikon-z63-engine1524-sad.h",
    "hw/arm/nikon-z63-evf.h",
    "hw/arm/nikon-z63-hotshoe.h",
    "hw/arm/nikon-z63-ibis.h",
    "hw/arm/nikon-z63-ipcu.h",
    "hw/arm/nikon-z63-ipu.h",
    "hw/arm/nikon-z63-linet.h",
    "hw/arm/nikon-z63-mov-menu.h",
    "hw/arm/nikon-z63-per-audio.h",
    "hw/arm/nikon-z63-sensor-feed.h",
    "hw/arm/nikon-z63-uvc.h",
    "hw/arm/nikon-z63-vmstate.h",
    "hw/arm/nikon-z63-wifi-step1.h",
    "hw/arm/nikon-z63-z9lab-vmstate.h",
    "tests/unit/test-z63-wifi-step1.c",
)
EXPECTED_Q_UNTRACKED_SHA256 = "3a91c91f9c5f6daa54711dd67392d59d407ae14189878a884a1b9f4cbeb6f9c0"
UNTRACKED_IGNORED_PREFIXES = ("Fenestra-Z8-C311-source/", "NLoader-apps/")

S21_FROZEN_ID = "BL-20261203-S21-LOSSLESS14"
S21_EXPECTED_DIFF_SHA256 = "9f43bdf39b14411fc81576d4b44d7b3b53f8f68a9fea0becf9ae663266967802"
S21_EXPECTED_BIN_SHA256 = "adbf5007931ce726470f2c5cf82d4ec0910a753a7162e9cbdea55de6e55efa27"

FORBIDDEN_EXTS = {".bin", ".img", ".raw", ".qcow2", ".ppm", ".so", ".elf", ".bi"}
ROOT_FILE_WHITELIST = {"README.md", "AGENTS.md", "00_先读我.md", "CLAUDE.md", ".gitignore", ".gitattributes"}
PROTECTED_READONLY_DIRS = (
    "原始固件",
    "独立固件反编译",
    "独立内存反编译",
    "固件标准库",
    "z63-memdump",
    "z63chain",
    "_gh",
    "archive",
)
MAX_GIT_FILE_BYTES = 2 * 1024 * 1024
_HEX64_RE = re.compile(r"^[0-9a-f]{64}$")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def _check(name: str, ok: bool, detail: str, extra: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    res: Dict[str, Any] = {"name": name, "pass": bool(ok), "detail": detail}
    if extra:
        res.update(extra)
    return res


def check_git_index_flags(q_dir: Path) -> List[str]:
    """Detect assume-unchanged (lowercase tag) or skip-worktree ('S') entries that hide tracked edits from git diff."""
    out = subprocess.check_output(
        ["git", "-C", str(q_dir), "ls-files", "-v", "-z"],
        stderr=subprocess.STDOUT,
    )
    flagged: List[str] = []
    for raw_entry in out.split(b"\x00"):
        if not raw_entry or len(raw_entry) < 3:
            continue
        tag = chr(raw_entry[0])
        if ("a" <= tag <= "z") or tag == "S":
            rel = raw_entry[2:].decode("utf-8", errors="replace")
            flagged.append(f"{tag}:{rel}")
    return flagged


def compute_q_untracked_manifest(q_dir: Path) -> tuple[List[str], str]:
    """Return sorted untracked source-tree files in $Q (excluding static external ref dirs) and combined SHA-256."""
    out = subprocess.check_output(
        ["git", "-C", str(q_dir), "ls-files", "-z", "--others", "--exclude-standard"],
        stderr=subprocess.STDOUT,
    )
    files = sorted(
        entry.decode("utf-8", errors="replace")
        for entry in out.split(b"\x00")
        if entry and not entry.decode("utf-8", errors="replace").startswith(UNTRACKED_IGNORED_PREFIXES)
    )
    h = hashlib.sha256()
    for rel in files:
        p = q_dir / rel
        if p.is_symlink():
            fsha = "SYMLINK"
        elif p.is_file():
            fsha = sha256_file(p)
        else:
            fsha = "NONFILE"
        h.update(f"{rel}\0{fsha}\n".encode("utf-8"))
    return files, h.hexdigest()


def _load_active_baseline_from_reg(reg_path: Optional[Path]) -> Dict[str, Optional[str]]:
    """Parse active baseline lock fields from docs/基线登记.md if available."""
    out: Dict[str, Optional[str]] = {
        "baseline_id": None,
        "head": None,
        "diff_sha256": None,
        "diff_head_sha256": None,
        "untracked_sha256": None,
        "bin_sha256": None,
    }
    if reg_path is None or not reg_path.is_file():
        return out
    try:
        text = reg_path.read_text(encoding="utf-8")
    except OSError:
        return out
    for sec in re.split(r"(?m)^##\s+", text)[1:]:
        title = sec.splitlines()[0] if sec else ""
        if "当前生效" not in title:
            continue
        out["baseline_id"] = title.split("（", 1)[0].split("(", 1)[0].strip()
        m_head = re.search(r"基准 commit[^|]*\|\s*`([0-9a-fA-F]{40})`", sec)
        if m_head:
            out["head"] = m_head.group(1).lower()
        m_diff = re.search(r"源码 diff SHA\s*\|\s*`([0-9a-fA-F]{64})`", sec)
        if m_diff:
            out["diff_sha256"] = m_diff.group(1).lower()
        m_diff_head = re.search(r"源码 diff HEAD SHA\s*\|\s*`([0-9a-fA-F]{64})`", sec)
        if m_diff_head:
            out["diff_head_sha256"] = m_diff_head.group(1).lower()
        m_untracked = re.search(r"Untracked\(\d+\)[^|]*\|\s*`([0-9a-fA-F]{64})`", sec)
        if m_untracked:
            out["untracked_sha256"] = m_untracked.group(1).lower()
        m_bin = re.search(r"二进制 SHA[^|]*\|\s*`([0-9a-fA-F]{64})`", sec)
        if m_bin:
            out["bin_sha256"] = m_bin.group(1).lower()
        break
    return out


def check_q_baseline_lock(
    q_dir: Path,
    baselines_path: Path,
    win_repo: Optional[Path] = None,
    inject_fail: bool = False,
) -> Dict[str, Any]:
    if not q_dir.is_dir():
        return _check("q_baseline_lock", False, f"$Q directory missing: {q_dir}")
    try:
        head = subprocess.check_output(
            ["git", "-C", str(q_dir), "rev-parse", "HEAD"], text=True, stderr=subprocess.STDOUT
        ).strip()
        diff_bytes = subprocess.check_output(
            ["git", "-C", str(q_dir), "diff"], stderr=subprocess.STDOUT
        )
        diff_sha = hashlib.sha256(diff_bytes).hexdigest()
        diff_head_bytes = subprocess.check_output(
            ["git", "-C", str(q_dir), "diff", "HEAD"], stderr=subprocess.STDOUT
        )
        diff_head_sha = hashlib.sha256(diff_head_bytes).hexdigest()
        index_flags = check_git_index_flags(q_dir)
        untracked_files, untracked_sha = compute_q_untracked_manifest(q_dir)
    except Exception as exc:
        return _check("q_baseline_lock", False, f"git inspection failed on {q_dir}: {exc}")

    q_bin = q_dir / "build" / "qemu-system-aarch64"
    if not q_bin.is_file():
        return _check("q_baseline_lock", False, f"$Q binary missing: {q_bin}")
    bin_sha = sha256_file(q_bin)

    # Cross-check docs/基线登记.md strictly: fail-closed if missing or conflicting
    repo_root = win_repo if win_repo is not None else Path(__file__).resolve().parents[2]
    reg_path = repo_root / "docs" / "基线登记.md"
    reg_info = _load_active_baseline_from_reg(reg_path)

    # Also record /etc/nikon-z63/baselines.json presence without modifying it
    baselines_json_ok = baselines_path.is_file()

    mismatches = []
    if index_flags:
        mismatches.append(f"git index assume-unchanged/skip-worktree bypass detected: {index_flags[:5]}")
    if not reg_path.is_file():
        mismatches.append(f"authoritative baseline registry missing (fail-closed): {reg_path}")
    else:
        if not reg_info.get("baseline_id"):
            mismatches.append("docs/基线登记.md missing active ('当前生效') baseline section")
        else:
            if reg_info["baseline_id"] != ACTIVE_BASELINE_ID:
                mismatches.append(f"reg conflict baseline_id={reg_info['baseline_id']} != const {ACTIVE_BASELINE_ID}")
            if reg_info.get("head") != EXPECTED_Q_HEAD:
                mismatches.append(f"reg conflict head={reg_info.get('head')} != const {EXPECTED_Q_HEAD}")
            if reg_info.get("diff_sha256") != EXPECTED_Q_DIFF_SHA256:
                mismatches.append(f"reg conflict diff_sha={reg_info.get('diff_sha256')} != const {EXPECTED_Q_DIFF_SHA256}")
            if reg_info.get("diff_head_sha256") != EXPECTED_Q_DIFF_HEAD_SHA256:
                mismatches.append(
                    f"reg conflict diff_head_sha={reg_info.get('diff_head_sha256')} != const {EXPECTED_Q_DIFF_HEAD_SHA256}"
                )
            if reg_info.get("untracked_sha256") != EXPECTED_Q_UNTRACKED_SHA256:
                mismatches.append(
                    f"reg conflict untracked_sha={reg_info.get('untracked_sha256')} != const {EXPECTED_Q_UNTRACKED_SHA256}"
                )
            if reg_info.get("bin_sha256") != EXPECTED_Q_BIN_SHA256:
                mismatches.append(f"reg conflict bin_sha={reg_info.get('bin_sha256')} != const {EXPECTED_Q_BIN_SHA256}")

    expected_bin = (
        ("0" * 64) if inject_fail else EXPECTED_Q_BIN_SHA256
    )
    if head != EXPECTED_Q_HEAD:
        mismatches.append(f"HEAD={head} != {EXPECTED_Q_HEAD}")
    if diff_sha != EXPECTED_Q_DIFF_SHA256:
        mismatches.append(f"diff_sha={diff_sha} != {EXPECTED_Q_DIFF_SHA256}")
    if diff_head_sha != EXPECTED_Q_DIFF_HEAD_SHA256:
        mismatches.append(f"diff_head_sha={diff_head_sha} != {EXPECTED_Q_DIFF_HEAD_SHA256}")
    if bin_sha != expected_bin:
        mismatches.append(f"bin_sha={bin_sha} != {expected_bin}" + (" [injected-fail]" if inject_fail else ""))
    if tuple(untracked_files) != EXPECTED_Q_UNTRACKED_FILES:
        extra_u = sorted(set(untracked_files) - set(EXPECTED_Q_UNTRACKED_FILES))
        missing_u = sorted(set(EXPECTED_Q_UNTRACKED_FILES) - set(untracked_files))
        mismatches.append(f"untracked_files drift (extra={extra_u[:5]}, missing={missing_u[:5]})")
    if untracked_sha != EXPECTED_Q_UNTRACKED_SHA256:
        mismatches.append(f"untracked_sha={untracked_sha} != {EXPECTED_Q_UNTRACKED_SHA256}")

    ok = len(mismatches) == 0
    detail = (
        f"PASS ({ACTIVE_BASELINE_ID}: HEAD, diff={diff_sha[:8]}..., diff_head={diff_head_sha[:8]}..., "
        f"bin={bin_sha[:8]}..., untracked({len(untracked_files)})={untracked_sha[:8]}... match)"
        if ok
        else "; ".join(mismatches)
    )
    return _check(
        "q_baseline_lock",
        ok,
        detail,
        {
            "baseline_id": ACTIVE_BASELINE_ID,
            "head": head,
            "diff_sha256": diff_sha,
            "diff_head_sha256": diff_head_sha,
            "q_bin_sha256": bin_sha,
            "untracked_count": len(untracked_files),
            "untracked_sha256": untracked_sha,
            "expected_diff_sha256": EXPECTED_Q_DIFF_SHA256,
            "expected_diff_head_sha256": EXPECTED_Q_DIFF_HEAD_SHA256,
            "expected_bin_sha256": expected_bin,
            "expected_untracked_sha256": EXPECTED_Q_UNTRACKED_SHA256,
            "baselines_json_present": baselines_json_ok,
        },
    )


def _verify_untracked_tarball(tar_path: Path) -> List[str]:
    """Safely inspect a frozen untracked archive and bind its members to EXPECTED_Q_UNTRACKED_*."""
    issues: List[str] = []
    member_shas: Dict[str, str] = {}
    try:
        with tarfile.open(tar_path, "r:*") as tf:
            for member in tf.getmembers():
                raw_name = member.name
                if not raw_name or raw_name.startswith("/") or "\\" in raw_name:
                    issues.append(f"unsafe tar member path in {tar_path.name}: {raw_name!r}")
                    continue
                norm = raw_name[2:] if raw_name.startswith("./") else raw_name
                norm = norm.rstrip("/")
                parts = Path(norm).parts
                if not norm or ".." in parts or any(p == "" for p in parts):
                    issues.append(f"path traversal tar member in {tar_path.name}: {raw_name!r}")
                    continue
                if member.issym() or member.islnk():
                    issues.append(f"link member disallowed in {tar_path.name}: {raw_name!r}")
                    continue
                if member.isdir():
                    continue
                if not member.isreg():
                    issues.append(f"non-regular member disallowed in {tar_path.name}: {raw_name!r}")
                    continue
                if norm in member_shas:
                    issues.append(f"duplicate tar member in {tar_path.name}: {norm!r}")
                    continue
                ef = tf.extractfile(member)
                if ef is None:
                    issues.append(f"unreadable tar member in {tar_path.name}: {norm!r}")
                    continue
                h_file = hashlib.sha256()
                for chunk in iter(lambda: ef.read(1024 * 1024), b""):
                    h_file.update(chunk)
                member_shas[norm] = h_file.hexdigest()
    except Exception as exc:
        return [f"failed to inspect untracked archive {tar_path.name}: {exc}"]

    if issues:
        return issues

    found_files = tuple(sorted(member_shas.keys()))
    if found_files != EXPECTED_Q_UNTRACKED_FILES:
        extra = sorted(set(found_files) - set(EXPECTED_Q_UNTRACKED_FILES))
        missing = sorted(set(EXPECTED_Q_UNTRACKED_FILES) - set(found_files))
        issues.append(
            f"untracked archive {tar_path.name} file list mismatch (extra={extra[:5]}, missing={missing[:5]})"
        )
        return issues

    h_manifest = hashlib.sha256()
    for rel in found_files:
        h_manifest.update(f"{rel}\0{member_shas[rel]}\n".encode("utf-8"))
    if h_manifest.hexdigest() != EXPECTED_Q_UNTRACKED_SHA256:
        issues.append(
            f"untracked archive {tar_path.name} content manifest SHA mismatch: "
            f"{h_manifest.hexdigest()} != {EXPECTED_Q_UNTRACKED_SHA256}"
        )
    return issues


def check_active_frozen_backup(lab_dir: Path, win_repo: Optional[Path] = None) -> Dict[str, Any]:
    """Verify current active baseline frozen rollback backup (fail-closed completeness & containment)."""
    repo_root = win_repo if win_repo is not None else Path(__file__).resolve().parents[2]
    reg_path = repo_root / "docs" / "基线登记.md"
    if not reg_path.is_file():
        return _check("active_frozen_backup", False, f"Authoritative baseline registry missing: {reg_path}")
    reg_info = _load_active_baseline_from_reg(reg_path)
    active_id = reg_info.get("baseline_id")
    if not active_id:
        return _check("active_frozen_backup", False, f"Failed to parse active baseline_id from {reg_path}")
    if active_id != ACTIVE_BASELINE_ID:
        return _check(
            "active_frozen_backup",
            False,
            f"Active baseline_id conflict: reg={active_id} != const={ACTIVE_BASELINE_ID}",
        )
    fb_dir = lab_dir / "frozen_backups" / active_id
    if fb_dir.is_symlink() or not fb_dir.is_dir():
        return _check("active_frozen_backup", False, f"Active frozen backup dir missing or symlink: {fb_dir}")
    fb_real = fb_dir.resolve()

    manifest_path = fb_dir / "MANIFEST.json"
    if manifest_path.is_symlink() or not manifest_path.is_file():
        return _check("active_frozen_backup", False, f"MANIFEST.json missing or symlink in {fb_dir}")
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except Exception as exc:
        return _check("active_frozen_backup", False, f"Failed to parse MANIFEST.json: {exc}")

    issues: List[str] = []
    if manifest.get("baseline_id") != active_id:
        issues.append(f"MANIFEST baseline_id={manifest.get('baseline_id')} != {active_id}")
    if manifest.get("git_head") != EXPECTED_Q_HEAD:
        issues.append(f"MANIFEST git_head={manifest.get('git_head')} != {EXPECTED_Q_HEAD}")
    if manifest.get("git_diff_sha256") != EXPECTED_Q_DIFF_SHA256:
        issues.append("MANIFEST git_diff_sha256 mismatch")
    if manifest.get("git_diff_head_sha256") != EXPECTED_Q_DIFF_HEAD_SHA256:
        issues.append("MANIFEST git_diff_head_sha256 mismatch")
    if manifest.get("qemu_bin_sha256") != EXPECTED_Q_BIN_SHA256:
        issues.append("MANIFEST qemu_bin_sha256 mismatch")
    if manifest.get("untracked_sha256") != EXPECTED_Q_UNTRACKED_SHA256:
        issues.append("MANIFEST untracked_sha256 mismatch")
    if tuple(manifest.get("untracked_files") or ()) != EXPECTED_Q_UNTRACKED_FILES:
        issues.append("MANIFEST untracked_files list mismatch")

    # Verify dir & MANIFEST.json read-only (a-w)
    for p in (fb_dir, manifest_path):
        mode = p.stat().st_mode
        if mode & (stat.S_IWUSR | stat.S_IWGRP | stat.S_IWOTH):
            issues.append(f"writable frozen artifact (expected a-w): {p.name} (mode={oct(mode & 0o777)})")

    files_map = manifest.get("files")
    if not isinstance(files_map, dict) or not files_map:
        issues.append("MANIFEST files map missing or empty")
        files_map = {}

    checked_files = 0
    verified_shas: Dict[str, str] = {}
    for fname, meta in files_map.items():
        if not isinstance(fname, str) or not fname or fname.startswith("/") or ".." in Path(fname).parts:
            issues.append(f"invalid frozen file path in MANIFEST: {fname!r}")
            continue
        fp = fb_dir / fname
        if fp.is_symlink():
            issues.append(f"symlink not allowed in frozen backup: {fname}")
            continue
        try:
            fp_real = fp.resolve()
            if not fp_real.is_relative_to(fb_real):
                issues.append(f"frozen file escapes backup dir: {fname}")
                continue
        except OSError as exc:
            issues.append(f"failed to resolve frozen file {fname}: {exc}")
            continue
        if not fp.is_file():
            issues.append(f"missing frozen file: {fname}")
            continue
        if not isinstance(meta, dict):
            issues.append(f"MANIFEST entry metadata must be object for {fname}")
            continue
        exp_sha = meta.get("sha256")
        if not isinstance(exp_sha, str) or not _HEX64_RE.match(exp_sha.lower()):
            issues.append(f"MANIFEST missing/invalid sha256 for {fname}")
            continue
        exp_sha = exp_sha.lower()
        try:
            st = fp.stat()
            mode = st.st_mode
            if mode & (stat.S_IWUSR | stat.S_IWGRP | stat.S_IWOTH):
                issues.append(f"writable frozen file (expected a-w): {fname} (mode={oct(mode & 0o777)})")
            exp_size = meta.get("size_bytes")
            if exp_size is not None and st.st_size != int(exp_size):
                issues.append(f"size mismatch for {fname}: {st.st_size} != {exp_size}")
            cur_sha = sha256_file(fp)
        except OSError as exc:
            issues.append(f"unreadable frozen file {fname}: {exc}")
            continue
        checked_files += 1
        if cur_sha != exp_sha:
            issues.append(f"SHA mismatch for {fname}: {cur_sha} != {exp_sha}")
        else:
            verified_shas[fname] = cur_sha

    # Enforce mandatory rollback package completeness (binary + dual patches + untracked archive + rollback script)
    verified_sha_set = set(verified_shas.values())
    if EXPECTED_Q_BIN_SHA256 not in verified_sha_set:
        issues.append("frozen backup missing verified QEMU binary matching EXPECTED_Q_BIN_SHA256")
    if EXPECTED_Q_DIFF_SHA256 not in verified_sha_set:
        issues.append("frozen backup missing verified unstaged diff patch matching EXPECTED_Q_DIFF_SHA256")
    if EXPECTED_Q_DIFF_HEAD_SHA256 not in verified_sha_set:
        issues.append("frozen backup missing verified diff-HEAD patch matching EXPECTED_Q_DIFF_HEAD_SHA256")
    tar_archives = [fn for fn in verified_shas if fn.endswith((".tar.gz", ".tar.xz", ".tgz"))]
    if not tar_archives:
        issues.append("frozen backup missing verified untracked files archive (.tar.gz/.tar.xz)")
    else:
        for fn in sorted(tar_archives):
            issues.extend(_verify_untracked_tarball(fb_dir / fn))
    if not any(fn.startswith("rollback") and fn.endswith(".sh") for fn in verified_shas):
        issues.append("frozen backup missing verified rollback*.sh script")

    ok = len(issues) == 0
    detail = (
        f"PASS ({active_id} intact & read-only: {checked_files} files verified against MANIFEST.json)"
        if ok
        else "; ".join(issues[:8])
    )
    return _check(
        "active_frozen_backup",
        ok,
        detail,
        {
            "baseline_id": active_id,
            "backup_dir": str(fb_dir),
            "checked_files": checked_files,
            "issues": issues,
        },
    )


def check_s21_frozen_backup(lab_dir: Path) -> Dict[str, Any]:
    """Verify immutable S21 rollback backup package integrity & read-only permissions."""
    fb_dir = lab_dir / "frozen_backups" / S21_FROZEN_ID
    if not fb_dir.is_dir():
        return _check("s21_frozen_backup", False, f"Frozen backup dir missing: {fb_dir}")

    manifest_path = fb_dir / "MANIFEST.json"
    if not manifest_path.is_file():
        return _check("s21_frozen_backup", False, f"MANIFEST.json missing in {fb_dir}")
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except Exception as exc:
        return _check("s21_frozen_backup", False, f"Failed to parse MANIFEST.json: {exc}")

    files_map = manifest.get("files") or {}
    bin_path = fb_dir / files_map.get("binary", "qemu-system-aarch64.S21")
    patch_path = fb_dir / files_map.get("patch", "s21_baseline.patch")
    rollback_path = fb_dir / files_map.get("rollback_script", "rollback_to_S21.sh")

    issues: List[str] = []
    for label, p in [("binary", bin_path), ("patch", patch_path), ("rollback_script", rollback_path)]:
        if not p.is_file():
            issues.append(f"missing {label}: {p.name}")

    bin_sha = sha256_file(bin_path) if bin_path.is_file() else None
    patch_sha = sha256_file(patch_path) if patch_path.is_file() else None
    if bin_sha and bin_sha != S21_EXPECTED_BIN_SHA256:
        issues.append(f"S21 bin SHA mismatch: {bin_sha} != {S21_EXPECTED_BIN_SHA256}")
    if patch_sha and patch_sha != S21_EXPECTED_DIFF_SHA256:
        issues.append(f"S21 patch SHA mismatch: {patch_sha} != {S21_EXPECTED_DIFF_SHA256}")
    if manifest.get("binary_sha256") != S21_EXPECTED_BIN_SHA256:
        issues.append("MANIFEST binary_sha256 mismatch")
    if manifest.get("git_diff_sha256") != S21_EXPECTED_DIFF_SHA256:
        issues.append("MANIFEST git_diff_sha256 mismatch")

    # Verify read-only (chmod a-w) on frozen artifacts
    for p in (bin_path, patch_path, manifest_path):
        if p.is_file():
            mode = p.stat().st_mode
            if mode & (stat.S_IWUSR | stat.S_IWGRP | stat.S_IWOTH):
                issues.append(f"writable frozen file (expected a-w): {p.name} (mode={oct(mode & 0o777)})")

    ok = len(issues) == 0
    detail = (
        f"PASS ({S21_FROZEN_ID} intact & read-only: bin={str(bin_sha)[:8]}..., patch={str(patch_sha)[:8]}...)"
        if ok
        else "; ".join(issues)
    )
    return _check(
        "s21_frozen_backup",
        ok,
        detail,
        {
            "backup_dir": str(fb_dir),
            "binary_sha256": bin_sha,
            "patch_sha256": patch_sha,
            "issues": issues,
        },
    )


def check_target_qemu_bin(qemu_bin: Path) -> Dict[str, Any]:
    if not qemu_bin.is_file():
        return _check("target_qemu_bin", False, f"Target QEMU binary not found: {qemu_bin}")
    if not os.access(qemu_bin, os.X_OK):
        return _check("target_qemu_bin", False, f"Target QEMU binary not executable: {qemu_bin}")
    bsha = sha256_file(qemu_bin)
    try:
        ver = subprocess.check_output([str(qemu_bin), "--version"], text=True, stderr=subprocess.STDOUT, timeout=10)
        first_line = ver.splitlines()[0] if ver.splitlines() else ""
    except Exception as exc:
        return _check("target_qemu_bin", False, f"--version failed: {exc}", {"sha256": bsha})
    return _check("target_qemu_bin", True, first_line, {"path": str(qemu_bin), "sha256": bsha})


def check_required_assets(lab_dir: Path, q_dir: Path) -> Dict[str, Any]:
    required_files = [
        lab_dir / "stage-assets" / "bars.raw",
        lab_dir / "stage-assets" / "bios.bi",
        lab_dir / "stage-assets" / "loader.bin",
        lab_dir / "stage-assets" / "mcu.bi",
        lab_dir / "stage-assets" / "nand.img",
        lab_dir / "stage-assets" / "snor.bin",
        q_dir / "z63-tools" / "plugins" / "libz63ftrace.so",
        q_dir / "z63-tools" / "plugins" / "libz63watch.so",
        q_dir / "z63-tools" / "audit_nef.py",
        q_dir / "z63-tools" / "ptp.py",
        q_dir / "tools" / "regression" / "ptp_remote.py",
        q_dir / "tools" / "cfread.py",
        q_dir / "tools" / "mkfat32_card.py",
    ]
    missing = [str(p) for p in required_files if not p.is_file()]
    ok = len(missing) == 0
    detail = f"All {len(required_files)} required assets & plugins present" if ok else f"Missing: {missing}"
    return _check("required_assets", ok, detail, {"checked": len(required_files), "missing": missing})


def check_iso_src_hygiene(iso_src: Optional[Path]) -> Dict[str, Any]:
    if iso_src is None:
        return _check("iso_src_hygiene", True, "Skipped (--iso-src not specified)", {"skipped": True})
    if not iso_src.is_dir():
        return _check("iso_src_hygiene", False, f"Isolated source dir missing: {iso_src}")
    if (iso_src / ".git").exists():
        try:
            head = subprocess.check_output(["git", "-C", str(iso_src), "rev-parse", "--short", "HEAD"], text=True).strip()
            status = subprocess.check_output(["git", "-C", str(iso_src), "status", "--short"], text=True).strip()
            lines = status.splitlines() if status else []
            return _check(
                "iso_src_hygiene",
                True,
                f"git HEAD={head}, dirty_entries={len(lines)}",
                {"head": head, "dirty_count": len(lines)},
            )
        except Exception as exc:
            return _check("iso_src_hygiene", False, f"git check failed in {iso_src}: {exc}")
    return _check("iso_src_hygiene", False, f"Isolated source dir is not a git repo: {iso_src}")


def check_git_worktree_hygiene(win_repo: Optional[Path], round_dir: Optional[Path] = None) -> Dict[str, Any]:
    if win_repo is None:
        win_repo = Path(__file__).resolve().parents[2]
    if not (win_repo / ".git").exists():
        return _check("git_worktree_hygiene", False, f"Not a git repo: {win_repo}")

    violations: List[str] = []
    checked_count = 0

    # 1. Inspect staged blobs directly from the git index (NUL-delimited, independent of working tree)
    try:
        raw_staged = subprocess.check_output(
            ["git", "-C", str(win_repo), "diff", "--cached", "--name-status", "-z"],
            stderr=subprocess.STDOUT,
            timeout=20,
        )
        tokens = [t.decode("utf-8", errors="replace") for t in raw_staged.split(b"\x00") if t]
        idx = 0
        staged_present_paths: List[str] = []
        staged_removed_paths: List[str] = []
        while idx < len(tokens):
            status = tokens[idx]
            idx += 1
            if status.startswith("R"):
                if idx + 1 < len(tokens):
                    staged_removed_paths.append(tokens[idx])
                    staged_present_paths.append(tokens[idx + 1])
                idx += 2
            elif status.startswith("C"):
                if idx + 1 < len(tokens):
                    staged_present_paths.append(tokens[idx + 1])
                idx += 2
            elif status.startswith("D"):
                if idx < len(tokens):
                    staged_removed_paths.append(tokens[idx])
                idx += 1
            else:
                if idx < len(tokens):
                    staged_present_paths.append(tokens[idx])
                idx += 1

        for rel in staged_removed_paths:
            checked_count += 1
            norm = rel.replace("\\", "/")
            top = norm.split("/", 1)[0]
            if top in PROTECTED_READONLY_DIRS:
                violations.append(f"PROTECTED_READONLY_DIR: {norm}")

        for rel in staged_present_paths:
            checked_count += 1
            norm = rel.replace("\\", "/")
            top = norm.split("/", 1)[0]
            if top in PROTECTED_READONLY_DIRS:
                violations.append(f"PROTECTED_READONLY_DIR: {norm}")
            if "/" not in norm and norm not in ROOT_FILE_WHITELIST:
                violations.append(f"STAGED_ROOT_NON_WHITELIST: {norm}")
            ext = Path(norm).suffix.lower()
            if ext in FORBIDDEN_EXTS:
                violations.append(f"FORBIDDEN_EXT({ext}): {norm}")
            stage_out = subprocess.check_output(
                ["git", "-C", str(win_repo), "ls-files", "--stage", "-z", "--", f":(literal){norm}"],
                stderr=subprocess.STDOUT,
                timeout=10,
            )
            stage_entries = [e.decode("utf-8", errors="replace") for e in stage_out.split(b"\x00") if e]
            if not stage_entries:
                violations.append(f"STAGED_INDEX_MISSING: {norm}")
                continue
            head_meta = stage_entries[0].split("\t", 1)[0].split()
            mode = head_meta[0] if head_meta else ""
            if mode == "120000":
                violations.append(f"STAGED_SYMLINK: {norm}")
                continue
            blob_sz_txt = subprocess.check_output(
                ["git", "-C", str(win_repo), "cat-file", "-s", f":{norm}"],
                text=True,
                stderr=subprocess.STDOUT,
                timeout=10,
            ).strip()
            blob_sz = int(blob_sz_txt)
            if blob_sz > MAX_GIT_FILE_BYTES:
                violations.append(f"OVER_2MB({blob_sz}B): {norm}")
    except Exception as exc:
        return _check("git_worktree_hygiene", False, f"git staged blob inspection failed: {exc}")

    # 2. Scan the active round/suite directory (followlinks=False, reject symlinks)
    active_round = round_dir if round_dir is not None else Path(__file__).resolve().parent
    if active_round.is_dir():
        for dirpath, dirnames, filenames in os.walk(active_round, followlinks=False):
            dp = Path(dirpath)
            if "__pycache__" in dp.parts:
                dirnames[:] = []
                continue
            for dname in list(dirnames):
                sub = dp / dname
                if sub.is_symlink():
                    violations.append(f"SYMLINK_DIR: {sub}")
                    dirnames.remove(dname)
            for fname in filenames:
                full = dp / fname
                checked_count += 1
                try:
                    rel = str(full.relative_to(win_repo))
                except ValueError:
                    rel = str(full)
                if full.is_symlink():
                    violations.append(f"SYMLINK_FILE: {rel}")
                    continue
                size = full.stat().st_size
                ext = full.suffix.lower()
                if size > MAX_GIT_FILE_BYTES:
                    violations.append(f"OVER_2MB({size}B): {rel}")
                if ext in FORBIDDEN_EXTS:
                    violations.append(f"FORBIDDEN_EXT({ext}): {rel}")

    # 3. Root file whitelist check
    for entry in win_repo.iterdir():
        if entry.is_symlink():
            violations.append(f"ROOT_SYMLINK: {entry.name}")
        elif entry.is_file() and entry.name not in ROOT_FILE_WHITELIST:
            violations.append(f"ROOT_NON_WHITELIST: {entry.name}")

    ok = len(violations) == 0
    detail = f"Clean ({checked_count} staged/round files checked, 0 violations)" if ok else "; ".join(violations[:10])
    return _check("git_worktree_hygiene", ok, detail, {"checked": checked_count, "violation_count": len(violations), "violations": violations[:20]})


def check_harness_syntax(script_dir: Path) -> Dict[str, Any]:
    py_files = sorted(script_dir.glob("*.py"))
    errors = []
    for pf in py_files:
        try:
            src = pf.read_text(encoding="utf-8")
            compile(src, str(pf), "exec")
        except Exception as exc:
            errors.append(f"{pf.name}: {exc}")
    ok = len(errors) == 0
    detail = f"Compiled {len(py_files)} harness scripts cleanly (in-memory, zero .pyc)" if ok else "; ".join(errors)
    return _check("harness_syntax", ok, detail, {"files": [p.name for p in py_files]})


def check_seqlock_reader_contract(script_dir: Path) -> Dict[str, Any]:
    """Verify qmp_client.read_live_frame unbuffered seqlock acceptance & odd-seq rejection."""
    try:
        if str(script_dir) not in sys.path:
            sys.path.insert(0, str(script_dir))
        from qmp_client import read_live_frame

        with tempfile.TemporaryDirectory(prefix="z63-t1-seqlock-") as td:
            p = Path(td) / "live.bin"

            def _mk_hdr(seq: int, w: int = 2, h: int = 2, frames: int = 7) -> bytes:
                hdr = bytearray(4096)
                hdr[0:8] = b"Z63LIVE1"
                hdr[8:12] = (4096).to_bytes(4, "little")
                hdr[12:16] = (w * h * 4).to_bytes(4, "little")
                hdr[16:24] = seq.to_bytes(8, "little")
                hdr[24:28] = w.to_bytes(4, "little")
                hdr[28:32] = h.to_bytes(4, "little")
                hdr[32:40] = frames.to_bytes(8, "little")
                hdr[40:48] = (123456).to_bytes(8, "little", signed=True)
                return bytes(hdr) + (b"\x11\x22\x33\x00" * (w * h))

            p.write_bytes(_mk_hdr(seq=4))
            even_res = read_live_frame(p, include_pixels=True, retries=2)
            p.write_bytes(_mk_hdr(seq=5))
            odd_res = read_live_frame(p, include_pixels=False, retries=2)
            ok = (
                isinstance(even_res, dict)
                and even_res.get("valid") is True
                and even_res.get("seq") == 4
                and len(even_res.get("pixels") or b"") == 16
                and odd_res is None
            )
            return _check(
                "seqlock_reader_contract",
                ok,
                f"even_seq_ok={isinstance(even_res, dict) and even_res.get('seq') == 4}, odd_seq_rejected={odd_res is None}",
            )
    except Exception as exc:
        return _check("seqlock_reader_contract", False, f"seqlock contract check failed: {exc}")



_BANNED_LITERALS = (
    "/ho" + "me/nik" + "on",
    "/mnt/" + "g/" + "尼康",
    "/Us" + "ers/admin/LiBr",
    "/Us" + "ers/libr/",
    "/Vol" + "umes/ExAPFS",
    "G:\\" + "尼康",
    "C:\\" + "Users\\",
    "1803" + "838832",
    "nikon@exa" + "mple.invalid",
    "azure" + "user@",
    "internal" + ".cloudapp.net",
    "20232" + "10605101",
)
_PRIVACY_PATTERNS = [re.compile(re.escape(x)) for x in _BANNED_LITERALS] + [
    re.compile("gho" + r"_[A-Za-z0-9]{20,}"),
    re.compile("ghp" + r"_[A-Za-z0-9]{20,}"),
]


def _repo_tracked_files(q_dir: Path) -> List[str]:
    raw = subprocess.check_output(
        ["git", "-C", str(q_dir), "ls-files", "-z"], stderr=subprocess.STDOUT, timeout=30
    )
    return [t.decode("utf-8", errors="replace") for t in raw.split(b"\x00") if t]


def check_source_manifest_lock(q_dir: Path) -> Dict[str, Any]:
    manifest_path = q_dir / REPO_MANIFEST_REL
    if not manifest_path.is_file():
        return _check("source_manifest_lock", False, f"Missing baseline manifest: {manifest_path}")
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except Exception as exc:
        return _check("source_manifest_lock", False, f"Manifest parse failed: {exc}")
    files = manifest.get("source_files")
    if not isinstance(files, dict) or not files:
        return _check("source_manifest_lock", False, "Manifest has no source_files mapping")
    mismatches: List[str] = []
    missing: List[str] = []
    for rel, expected in sorted(files.items()):
        p = q_dir / rel
        if p.is_symlink() or not p.is_file():
            missing.append(rel)
            continue
        actual = sha256_file(p)
        if actual != expected:
            mismatches.append(f"{rel} (got {actual[:8]}..., exp {str(expected)[:8]}...)")
    ok = not missing and not mismatches
    detail = (
        f"PASS ({len(files)} S45 source files match manifest)"
        if ok
        else f"missing={missing[:5]} mismatches={mismatches[:5]}"
    )
    return _check(
        "source_manifest_lock",
        ok,
        detail,
        {"checked": len(files), "missing": missing, "mismatches": mismatches},
    )


def check_baseline_metadata(q_dir: Path) -> Dict[str, Any]:
    manifest_path = q_dir / REPO_MANIFEST_REL
    if not manifest_path.is_file():
        return _check("baseline_metadata", False, f"Missing baseline manifest: {manifest_path}")
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except Exception as exc:
        return _check("baseline_metadata", False, f"Manifest parse failed: {exc}")
    issues: List[str] = []
    if manifest.get("baseline_id") != ACTIVE_BASELINE_ID:
        issues.append(f"baseline_id={manifest.get('baseline_id')!r}")
    if manifest.get("frozen_binary_sha256") != EXPECTED_REPO_BINARY_SHA256:
        issues.append("frozen_binary_sha256 mismatch")
    if not isinstance(manifest.get("source_files"), dict) or len(manifest["source_files"]) < 1000:
        issues.append("source_files manifest too small")
    if not manifest.get("expected_assets"):
        issues.append("expected_assets missing")
    ok = not issues
    detail = (
        f"PASS ({ACTIVE_BASELINE_ID}, binary={str(manifest.get('frozen_binary_sha256'))[:8]}..., "
        f"source_files={len(manifest.get('source_files', {}))})"
        if ok
        else "; ".join(issues)
    )
    return _check("baseline_metadata", ok, detail)


def check_repo_hygiene(q_dir: Path) -> Dict[str, Any]:
    issues: List[str] = []
    try:
        status = subprocess.check_output(
            ["git", "-C", str(q_dir), "status", "--porcelain", "--untracked-files=no"],
            text=True,
            stderr=subprocess.STDOUT,
            timeout=30,
        ).strip()
    except Exception as exc:
        return _check("repo_hygiene", False, f"git status failed: {exc}")
    if status:
        issues.append(f"tracked worktree changes: {status.splitlines()[:5]}")
    forbidden_prefixes = (
        "stage-assets/", "assets/presets/", "assets/", "firmware/", "run/", "build/",
    )
    forbidden_suffixes = (".bi", ".mov", ".nef")
    tracked = _repo_tracked_files(q_dir)
    bad_files: List[str] = []
    for rel in tracked:
        if any(rel.startswith(s) for s in forbidden_prefixes):
            bad_files.append(rel)
            continue
        if rel.lower().endswith(forbidden_suffixes):
            bad_files.append(rel)
            continue
        p = q_dir / rel
        try:
            if p.is_file() and p.stat().st_size > 10 * 1024 * 1024:
                bad_files.append(f"{rel} (>10MB)")
        except OSError:
            pass
    if bad_files:
        issues.append(f"forbidden tracked files: {bad_files[:8]}")
    ok = not issues
    detail = f"PASS ({len(tracked)} tracked files, clean worktree, no forbidden assets)" if ok else "; ".join(issues)
    return _check("repo_hygiene", ok, detail)


def check_privacy_scan(q_dir: Path) -> Dict[str, Any]:
    hits: List[str] = []
    tracked = _repo_tracked_files(q_dir)
    for rel in tracked:
        p = q_dir / rel
        if not p.is_file() or p.is_symlink():
            continue
        try:
            if p.stat().st_size > 4 * 1024 * 1024:
                continue
            data = p.read_bytes()
        except OSError:
            continue
        if b"\x00" in data[:4096]:
            continue
        text = data.decode("utf-8", errors="ignore")
        for pat in _PRIVACY_PATTERNS:
            m = pat.search(text)
            if m:
                line_no = text.count("\n", 0, m.start()) + 1
                hits.append(f"{rel}:{line_no}:{m.group(0)}")
                break
    try:
        ident = subprocess.check_output(
            ["git", "-C", str(q_dir), "log", "HEAD", "--format=%an <%ae>|%cn <%ce>"],
            text=True,
            stderr=subprocess.STDOUT,
            timeout=30,
        )
        for pat in _PRIVACY_PATTERNS:
            m = pat.search(ident)
            if m:
                hits.append(f"git-identity:{m.group(0)}")
                break
    except Exception as exc:
        hits.append(f"git-log-failed:{exc}")
    ok = not hits
    detail = "PASS (0 privacy/path hits in tracked files and commit identities)" if ok else f"hits={hits[:8]}"
    return _check("privacy_scan", ok, detail, {"hits": hits})


def run_tier1_repo(
    qemu_bin: Path,
    lab_dir: Path,
    q_dir: Path,
    inject_fail: bool = False,
) -> Dict[str, Any]:
    script_dir = Path(__file__).resolve().parent
    bin_res = check_target_qemu_bin(qemu_bin)
    if inject_fail:
        bin_res["pass"] = False
        bin_res["detail"] = f"injected failure; {bin_res.get('detail', '')}"
    checks = [
        check_source_manifest_lock(q_dir),
        check_baseline_metadata(q_dir),
        bin_res,
        check_required_assets(lab_dir, q_dir),
        check_repo_hygiene(q_dir),
        check_harness_syntax(script_dir),
        check_seqlock_reader_contract(script_dir),
        check_privacy_scan(q_dir),
    ]
    passed = all(c["pass"] for c in checks)
    return {
        "tier": "host",
        "mode": "repo",
        "original_firmware_loaded": False,
        "pass": passed,
        "passed_count": sum(1 for c in checks if c["pass"]),
        "total_count": len(checks),
        "checks": checks,
    }


def run_tier1(
    qemu_bin: Path,
    lab_dir: Path = DEFAULT_LAB,
    q_dir: Path = DEFAULT_Q,
    baselines_path: Path = DEFAULT_BASELINES,
    iso_src: Optional[Path] = None,
    win_repo: Optional[Path] = None,
    round_dir: Optional[Path] = None,
    inject_fail: bool = False,
    mode: str = "repo",
) -> Dict[str, Any]:
    if mode == "repo":
        return run_tier1_repo(qemu_bin, lab_dir, q_dir, inject_fail=inject_fail)
    script_dir = Path(__file__).resolve().parent
    all_checks = [
        check_q_baseline_lock(q_dir, baselines_path, win_repo=win_repo, inject_fail=inject_fail),
        check_active_frozen_backup(lab_dir, win_repo=win_repo),
        check_s21_frozen_backup(lab_dir),
        check_target_qemu_bin(qemu_bin),
        check_required_assets(lab_dir, q_dir),
        check_iso_src_hygiene(iso_src),
        check_git_worktree_hygiene(win_repo, round_dir=round_dir),
        check_harness_syntax(script_dir),
        check_seqlock_reader_contract(script_dir),
    ]
    checks = [c for c in all_checks if not c.get("skipped")]
    skipped_checks = [c for c in all_checks if c.get("skipped")]

    passed = all(c["pass"] for c in checks)
    return {
        "tier": "host",
        "original_firmware_loaded": False,
        "pass": passed,
        "passed_count": sum(1 for c in checks if c["pass"]),
        "total_count": len(checks),
        "skipped_count": len(skipped_checks),
        "skipped_checks": skipped_checks,
        "checks": checks,
    }


if __name__ == "__main__":
    import argparse

    ap = argparse.ArgumentParser(description="Tier 1: Z6III host contracts (zero QEMU)")
    ap.add_argument("--qemu-bin", required=True, type=Path)
    ap.add_argument("--mode", default="repo", choices=["repo", "lab"])
    ap.add_argument("--lab-dir", default=DEFAULT_LAB, type=Path)
    ap.add_argument("--q-dir", default=DEFAULT_Q, type=Path)
    ap.add_argument("--baselines", default=DEFAULT_BASELINES, type=Path)
    ap.add_argument("--iso-src", default=None, type=Path)
    ap.add_argument("--win-repo", default=None, type=Path)
    ap.add_argument("--round-dir", default=None, type=Path)
    ap.add_argument("--inject-fail", action="store_true")
    args = ap.parse_args()

    res = run_tier1(
        qemu_bin=args.qemu_bin,
        lab_dir=args.lab_dir,
        q_dir=args.q_dir,
        baselines_path=args.baselines,
        iso_src=args.iso_src,
        win_repo=args.win_repo,
        round_dir=args.round_dir,
        inject_fail=args.inject_fail,
        mode=args.mode,
    )
    print(json.dumps(res, indent=2, ensure_ascii=False))
    sys.exit(0 if res["pass"] else 1)
