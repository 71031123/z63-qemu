#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Minimal synchronous QMP & QTest Unix-socket clients + safe PID runner.

Modeled on WonderLantern/z8-qemu tests/qemu_control.py.
Zero third-party dependencies (Python 3 stdlib only).
Never invokes pkill/killall; only terminates child PIDs spawned by this runner.
"""
from __future__ import annotations

import json
import os
import tempfile
import signal
import socket
import stat
import subprocess
import time
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple


def poll_until(
    predicate: Callable[[], Any],
    timeout_s: float = 10.0,
    interval_s: float = 0.1,
    raise_on_timeout: bool = False,
    desc: str = "condition",
) -> Any:
    """Lightweight 0.1s condition poller replacing fixed long time.sleep(3..25).

    Calls `predicate()` immediately and then every `interval_s` (default 0.1s)
    until it returns a truthy value or `timeout_s` elapses. Returns the truthy
    value as soon as the condition is met, or None on timeout (or raises
    TimeoutError when `raise_on_timeout=True`).
    """
    deadline = time.monotonic() + max(0.0, float(timeout_s))
    step = max(0.005, float(interval_s))
    while True:
        val = predicate()
        if val:
            return val
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            if raise_on_timeout:
                raise TimeoutError(f"Timed out after {timeout_s:.2f}s waiting for {desc}")
            return None
        time.sleep(min(step, remaining))


def wait_for_socket(path: Path, timeout_s: float = 10.0, proc: Optional[subprocess.Popen] = None) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if path.exists():
            return
        if proc is not None and proc.poll() is not None:
            raise RuntimeError(f"QEMU exited early with rc={proc.returncode} before creating {path}")
        time.sleep(0.05)
    raise TimeoutError(f"Timed out after {timeout_s:.1f}s waiting for socket {path}")


MAX_LINE_BYTES = 1024 * 1024  # 1 MiB safety cap per QMP/QTest response line


def _send_all_before(sock: socket.socket, data: bytes, deadline: float, context: str) -> None:
    view = memoryview(data)
    offset = 0
    total = len(view)
    while offset < total:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"{context} exceeded total deadline while sending")
        sock.settimeout(remaining)
        try:
            sent = sock.send(view[offset:])
        except socket.timeout as exc:
            raise TimeoutError(f"{context} exceeded total deadline while sending") from exc
        if sent <= 0:
            raise EOFError(f"{context}: socket closed while sending")
        offset += sent


def _recv_line_before(
    sock: socket.socket,
    rx_buf: bytearray,
    deadline: float,
    context: str,
    max_line_bytes: int = MAX_LINE_BYTES,
) -> bytes:
    """Receive a single newline-terminated line bounded by both total deadline and max_line_bytes."""
    while True:
        nl = rx_buf.find(b"\n")
        if nl != -1:
            if nl + 1 > max_line_bytes:
                raise RuntimeError(f"{context}: response line exceeded {max_line_bytes} bytes")
            line = bytes(rx_buf[: nl + 1])
            del rx_buf[: nl + 1]
            return line
        if len(rx_buf) > max_line_bytes:
            raise RuntimeError(f"{context}: response line exceeded {max_line_bytes} bytes without newline")
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"{context} exceeded total deadline")
        sock.settimeout(remaining)
        try:
            chunk = sock.recv(4096)
        except socket.timeout as exc:
            raise TimeoutError(f"{context} exceeded total deadline") from exc
        if not chunk:
            if rx_buf:
                line = bytes(rx_buf)
                rx_buf.clear()
                return line
            return b""
        rx_buf.extend(chunk)


class QMPClient:
    """Synchronous QMP client over a Unix domain socket."""

    MAX_RETAINED_EVENTS = 256

    def __init__(self, sock_path: Path, timeout_s: float = 5.0) -> None:
        self.sock_path = Path(sock_path)
        self.timeout_s = max(0.1, float(timeout_s))
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._rx_buf = bytearray()
        self.events: List[Dict[str, Any]] = []
        self.seq = 0
        try:
            self.sock.settimeout(self.timeout_s)
            self.sock.connect(str(self.sock_path))
            raw = _recv_line_before(
                self.sock,
                self._rx_buf,
                time.monotonic() + self.timeout_s,
                "QMP greeting",
            )
            if not raw:
                raise EOFError("Empty QMP greeting")
            greeting = json.loads(raw.decode("utf-8", errors="replace"))
            if "QMP" not in greeting:
                raise RuntimeError(f"Unexpected QMP greeting: {greeting}")
            self.command("qmp_capabilities")
        except Exception:
            self.close()
            raise

    def command(self, name: str, **arguments: Any) -> Any:
        self.seq += 1
        req: Dict[str, Any] = {"execute": name, "id": self.seq}
        if arguments:
            req["arguments"] = arguments
        deadline = time.monotonic() + self.timeout_s
        try:
            _send_all_before(
                self.sock,
                (json.dumps(req) + "\n").encode("utf-8"),
                deadline,
                f"QMP command {name}",
            )
            while True:
                raw = _recv_line_before(
                    self.sock,
                    self._rx_buf,
                    deadline,
                    f"QMP command {name}",
                )
                if not raw:
                    raise EOFError(f"QMP disconnected during {name}")
                msg = json.loads(raw.decode("utf-8", errors="replace"))
                if "event" in msg:
                    if len(self.events) >= self.MAX_RETAINED_EVENTS:
                        del self.events[: len(self.events) - self.MAX_RETAINED_EVENTS + 1]
                    self.events.append(msg)
                    continue
                if msg.get("id") != self.seq:
                    raise RuntimeError(f"Out-of-order QMP response: {msg}")
                if "error" in msg:
                    raise RuntimeError(f"QMP error in {name}: {msg['error']}")
                return msg.get("return")
        finally:
            try:
                self.sock.settimeout(self.timeout_s)
            except OSError:
                pass

    def qom_get(self, path: str, prop: str) -> Any:
        return self.command("qom-get", path=path, property=prop)

    def qom_set(self, path: str, prop: str, value: Any) -> Any:
        return self.command("qom-set", path=path, property=prop, value=value)

    def quit(self) -> None:
        try:
            self.command("quit")
        except Exception:
            pass

    def close(self) -> None:
        try:
            self.sock.close()
        except Exception:
            pass

    def __enter__(self) -> "QMPClient":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()


class QTestClient:
    """Minimal synchronous QTest protocol client over a Unix domain socket."""

    def __init__(self, sock_path: Path, timeout_s: float = 5.0) -> None:
        self.sock_path = Path(sock_path)
        self.timeout_s = max(0.1, float(timeout_s))
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._rx_buf = bytearray()
        try:
            self.sock.settimeout(self.timeout_s)
            self.sock.connect(str(self.sock_path))
        except Exception:
            self.close()
            raise

    def cmd(self, line: str) -> str:
        deadline = time.monotonic() + self.timeout_s
        try:
            _send_all_before(
                self.sock,
                (line.strip() + "\n").encode("utf-8"),
                deadline,
                f"QTest command {line}",
            )
            while True:
                raw = _recv_line_before(
                    self.sock,
                    self._rx_buf,
                    deadline,
                    f"QTest command {line}",
                )
                if not raw:
                    raise EOFError(f"QTest disconnected during: {line}")
                resp = raw.decode("utf-8", errors="replace").strip()
                if resp.startswith("IRQ "):
                    continue
                if not resp.startswith("OK"):
                    raise RuntimeError(f"QTest command failed: {line!r} -> {resp!r}")
                return resp
        finally:
            try:
                self.sock.settimeout(self.timeout_s)
            except OSError:
                pass

    def readl(self, addr: int) -> int:
        resp = self.cmd(f"readl 0x{addr:x}")
        parts = resp.split()
        if len(parts) < 2:
            raise RuntimeError(f"Malformed QTest readl response: {resp!r}")
        return int(parts[1], 16)

    def writel(self, addr: int, val: int) -> None:
        self.cmd(f"writel 0x{addr:x} 0x{val:x}")

    def clock_step(self, ns: int) -> int:
        resp = self.cmd(f"clock_step {ns}")
        parts = resp.split()
        return int(parts[1]) if len(parts) >= 2 else 0

    def close(self) -> None:
        try:
            self.sock.close()
        except Exception:
            pass

    def __enter__(self) -> "QTestClient":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()


def terminate_process(proc: Optional[subprocess.Popen], grace_s: float = 3.0) -> Optional[int]:
    """Terminate only the specific child process we spawned (never pkill/killall)."""
    if proc is None:
        return None
    if proc.poll() is not None:
        return proc.returncode
    try:
        proc.terminate()
        return proc.wait(timeout=grace_s)
    except subprocess.TimeoutExpired:
        try:
            proc.kill()
            return proc.wait(timeout=grace_s)
        except Exception:
            return proc.poll()
    except Exception:
        return proc.poll()


def pick_free_tcp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def probe_gdb_rsp(
    port: int,
    timeout_s: float = 5.0,
    detach: bool = True,
    proc: Optional[subprocess.Popen] = None,
) -> Tuple[bool, str]:
    """Connect to QEMU gdbstub over TCP and perform a minimal RSP handshake.

    When `proc` is provided, verifies the spawned QEMU child remains alive
    before, during, and after the handshake so another listener on the port
    cannot produce a false PASS.
    """
    deadline = time.monotonic() + timeout_s
    last_err = ""
    while time.monotonic() < deadline:
        if proc is not None and proc.poll() is not None:
            return False, f"QEMU child exited early with rc={proc.returncode} before gdbstub handshake"
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=2.0) as s:
                s.settimeout(1.5)
                s.sendall(b"+$?#3f")
                buf = b""
                read_deadline = min(deadline, time.monotonic() + 2.0)
                while time.monotonic() < read_deadline:
                    if proc is not None and proc.poll() is not None:
                        return False, f"QEMU child exited with rc={proc.returncode} during gdbstub handshake"
                    chunk = s.recv(1024)
                    if not chunk:
                        break
                    buf += chunk
                    text = buf.decode("ascii", errors="replace")
                    dollar = text.find("$")
                    if dollar != -1:
                        hash_idx = text.find("#", dollar)
                        if hash_idx != -1 and len(text) >= hash_idx + 3:
                            if text[dollar + 1 : dollar + 2] in ("T", "S"):
                                if proc is not None and proc.poll() is not None:
                                    return (
                                        False,
                                        f"QEMU child already exited (rc={proc.returncode}); reply likely from another process",
                                    )
                                s.sendall(b"+$D#44" if detach else b"+$k#6b")
                                return True, text[dollar : hash_idx + 3]
                            return False, f"Unexpected RSP packet: {text!r}"
                return False, f"Incomplete RSP reply: {buf.decode('ascii', errors='replace')!r}"
        except OSError as exc:
            last_err = str(exc)
            time.sleep(0.1)
    return False, f"Failed to connect to gdbstub on 127.0.0.1:{port}: {last_err}"


DEFAULT_SLOTS_DIR = Path(os.environ.get("Z63_SLOTS_DIR", "/dev/shm/z63_qemu_slots" if Path("/dev/shm").is_dir() else str(Path(tempfile.gettempdir()) / "z63_qemu_slots")))
MAX_QEMU_SLOTS = 5


def _pread_exact(fd: int, size: int, offset: int) -> bytes:
    """Unbuffered positional read via os.pread (bypasses userspace stdio buffers)."""
    chunks: List[bytes] = []
    remaining = size
    pos = offset
    while remaining > 0:
        chunk = os.pread(fd, remaining, pos)
        if not chunk:
            break
        chunks.append(chunk)
        n = len(chunk)
        remaining -= n
        pos += n
    return b"".join(chunks)


def read_live_frame(live_bin: Path, include_pixels: bool = False, retries: int = 6) -> Optional[Dict[str, Any]]:
    """Seqlock-safe unbuffered reader for Z63LIVE1 scanout-live mmap/file.

    Uses raw os.pread() (or unbuffered I/O fallback on Windows) so the second
    sequence observation is guaranteed to fetch fresh kernel/page-cache bytes
    rather than stale userspace BufferedReader data.

    Matches hw/arm/nikon-z63-scanout.h Z63LiveHeader (4096-byte header):
      [0:8]   b"Z63LIVE1"
      [8:12]  header_bytes (uint32 LE; 4096)
      [12:16] capacity     (uint32 LE; pixel buffer capacity in bytes)
      [16:24] seq          (uint64 LE; odd => writer in progress)
      [24:28] width        (uint32 LE)
      [28:32] height       (uint32 LE)
      [32:40] frames       (uint64 LE; total scanout frame counter)
      [40:48] host_ns      (int64 LE; host wall-clock ns of last change)
      [48:248] note        (NUL-terminated string)
      [header_bytes:]      width * height little-endian u32 0x00RRGGBB pixels
    """
    p = Path(live_bin)
    if not p.is_file():
        return None
    use_pread = hasattr(os, "pread")
    for _ in range(retries):
        fd: Optional[int] = None
        try:
            if use_pread:
                fd = os.open(str(p), os.O_RDONLY)
                sz = os.fstat(fd).st_size
                if sz < 48:
                    return None
                hdr1 = _pread_exact(fd, 48, 0)
            else:
                with p.open("rb", buffering=0) as fp:
                    sz = os.fstat(fp.fileno()).st_size
                    if sz < 48:
                        return None
                    hdr1 = fp.read(48)
                    if len(hdr1) < 48 or not hdr1.startswith(b"Z63LIVE1"):
                        return None
                    header_bytes = int.from_bytes(hdr1[8:12], "little")
                    capacity = int.from_bytes(hdr1[12:16], "little")
                    seq1 = int.from_bytes(hdr1[16:24], "little")
                    w = int.from_bytes(hdr1[24:28], "little")
                    h = int.from_bytes(hdr1[28:32], "little")
                    frames = int.from_bytes(hdr1[32:40], "little")
                    host_ns = int.from_bytes(hdr1[40:48], "little", signed=True)
                    if header_bytes < 48 or header_bytes > 65536:
                        return None
                    if seq1 & 1:
                        time.sleep(0.005)
                        continue
                    pixels = None
                    if include_pixels and w > 0 and h > 0:
                        need = w * h * 4
                        if sz < header_bytes + need:
                            time.sleep(0.005)
                            continue
                        fp.seek(header_bytes)
                        pixels = fp.read(need)
                        if len(pixels) != need:
                            time.sleep(0.005)
                            continue
                    fp.seek(16)
                    seq2_raw = fp.read(8)
                    if len(seq2_raw) != 8:
                        time.sleep(0.005)
                        continue
                    seq2 = int.from_bytes(seq2_raw, "little")
                    if seq1 != seq2 or (seq2 & 1):
                        time.sleep(0.005)
                        continue
                    out_win: Dict[str, Any] = {
                        "valid": True,
                        "header_bytes": header_bytes,
                        "capacity": capacity,
                        "width": w,
                        "height": h,
                        "seq": seq1,
                        "frames": frames,
                        "host_ns": host_ns,
                    }
                    if pixels is not None:
                        out_win["pixels"] = pixels
                    return out_win

            if len(hdr1) < 48 or not hdr1.startswith(b"Z63LIVE1"):
                return None
            header_bytes = int.from_bytes(hdr1[8:12], "little")
            capacity = int.from_bytes(hdr1[12:16], "little")
            seq1 = int.from_bytes(hdr1[16:24], "little")
            w = int.from_bytes(hdr1[24:28], "little")
            h = int.from_bytes(hdr1[28:32], "little")
            frames = int.from_bytes(hdr1[32:40], "little")
            host_ns = int.from_bytes(hdr1[40:48], "little", signed=True)
            if header_bytes < 48 or header_bytes > 65536:
                return None
            if seq1 & 1:
                time.sleep(0.005)
                continue
            pixels = None
            if include_pixels and w > 0 and h > 0:
                need = w * h * 4
                if sz < header_bytes + need:
                    time.sleep(0.005)
                    continue
                pixels = _pread_exact(fd, need, header_bytes)
                if len(pixels) != need:
                    time.sleep(0.005)
                    continue
            seq2_raw = _pread_exact(fd, 8, 16)
            if len(seq2_raw) != 8:
                time.sleep(0.005)
                continue
            seq2 = int.from_bytes(seq2_raw, "little")
            if seq1 != seq2 or (seq2 & 1):
                time.sleep(0.005)
                continue
            out: Dict[str, Any] = {
                "valid": True,
                "header_bytes": header_bytes,
                "capacity": capacity,
                "width": w,
                "height": h,
                "seq": seq1,
                "frames": frames,
                "host_ns": host_ns,
            }
            if pixels is not None:
                out["pixels"] = pixels
            return out
        except OSError:
            time.sleep(0.005)
        finally:
            if fd is not None:
                try:
                    os.close(fd)
                except OSError:
                    pass
    return None


class QemuSlotLock:
    """5-slot POSIX flock concurrency guard for QEMU launches.

    Acquires an exclusive non-blocking flock on one of:
      <slots_dir>/slot0.lock .. slot4.lock
    automatically released by the OS kernel when the process exits or crashes.
    """

    def __init__(
        self,
        slots_dir: Path = DEFAULT_SLOTS_DIR,
        max_slots: int = MAX_QEMU_SLOTS,
        timeout_s: float = 300.0,
        poll_s: float = 0.5,
        label: str = "",
    ) -> None:
        self.slots_dir = Path(slots_dir)
        self.max_slots = int(max_slots)
        self.timeout_s = float(timeout_s)
        self.poll_s = float(poll_s)
        self.label = label
        self.slot_index: Optional[int] = None
        self._fd: Optional[int] = None
        self._children: List[subprocess.Popen] = []

    @property
    def fd(self) -> Optional[int]:
        return self._fd

    def track_process(self, proc: subprocess.Popen) -> subprocess.Popen:
        self._children.append(proc)
        return proc

    def popen(self, cmd: Any, **kwargs: Any) -> subprocess.Popen:
        """Spawn a child process bound to this slot's flock open file description.

        Passing `self._fd` via `pass_fds` ensures that if the Python runner is
        killed (SIGKILL/SIGTERM) while QEMU survives, the OS kernel keeps the
        flock held until the QEMU child itself exits.
        """
        kw = dict(kwargs)
        if os.name != "nt" and self._fd is not None:
            existing = tuple(kw.get("pass_fds", ()))
            if self._fd not in existing:
                kw["pass_fds"] = existing + (self._fd,)
        proc = subprocess.Popen(cmd, **kw)
        self._children.append(proc)
        return proc

    def acquire(self) -> int:
        if os.name == "nt":
            self.slot_index = 0
            return 0
        import fcntl

        if self.slots_dir.is_symlink():
            raise RuntimeError(f"Refusing symlink QEMU slots directory: {self.slots_dir}")
        self.slots_dir.mkdir(parents=True, exist_ok=True, mode=0o700)
        st_dir = os.lstat(self.slots_dir)
        if not stat.S_ISDIR(st_dir.st_mode) or stat.S_ISLNK(st_dir.st_mode):
            raise RuntimeError(f"Invalid QEMU slots directory: {self.slots_dir}")
        euid = os.geteuid()
        if st_dir.st_uid != euid:
            raise RuntimeError(
                f"Untrusted owner on QEMU slots directory {self.slots_dir}: uid={st_dir.st_uid} != euid={euid}"
            )
        try:
            os.chmod(self.slots_dir, 0o700)
        except OSError:
            pass
        open_flags = os.O_CREAT | os.O_RDWR | getattr(os, "O_NOFOLLOW", 0)
        deadline = time.monotonic() + self.timeout_s
        while True:
            for idx in range(self.max_slots):
                lock_path = self.slots_dir / f"slot{idx}.lock"
                if lock_path.is_symlink():
                    raise RuntimeError(f"Refusing symlink QEMU slot lock file: {lock_path}")
                fd = os.open(str(lock_path), open_flags, 0o600)
                try:
                    st_fd = os.fstat(fd)
                    if not stat.S_ISREG(st_fd.st_mode):
                        raise RuntimeError(f"Non-regular QEMU slot lock file: {lock_path}")
                    if st_fd.st_uid != euid:
                        raise RuntimeError(
                            f"Untrusted owner on QEMU slot lock {lock_path}: uid={st_fd.st_uid} != euid={euid}"
                        )
                    try:
                        os.fchmod(fd, 0o600)
                    except OSError:
                        pass
                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    # Verify pathname was not unlinked/replaced between open() and flock()
                    st_path = os.lstat(lock_path)
                    if st_path.st_ino != st_fd.st_ino or st_path.st_dev != st_fd.st_dev:
                        fcntl.flock(fd, fcntl.LOCK_UN)
                        os.close(fd)
                        continue
                except BlockingIOError:
                    os.close(fd)
                    continue
                except OSError:
                    os.close(fd)
                    continue
                except Exception:
                    os.close(fd)
                    raise
                try:
                    os.ftruncate(fd, 0)
                    os.write(fd, f"pid={os.getpid()} label={self.label} ts={int(time.time())}\n".encode())
                except OSError:
                    pass
                self._fd = fd
                self.slot_index = idx
                return idx
            if time.monotonic() >= deadline:
                raise TimeoutError(
                    f"Timed out after {self.timeout_s}s waiting for a free QEMU slot in {self.slots_dir} (max={self.max_slots})"
                )
            time.sleep(self.poll_s)

    def release(self) -> None:
        all_dead = True
        for child in self._children:
            if child.poll() is None:
                terminate_process(child)
            if child.poll() is None:
                all_dead = False
        self._children.clear()
        if self._fd is not None:
            # Only explicitly LOCK_UN when all tracked children have exited.
            # If a child somehow survived, closing only our fd preserves the
            # kernel flock on the child's inherited fd until that child exits.
            if all_dead:
                try:
                    if os.name != "nt":
                        import fcntl

                        fcntl.flock(self._fd, fcntl.LOCK_UN)
                except OSError:
                    pass
            try:
                os.close(self._fd)
            except OSError:
                pass
            self._fd = None
            self.slot_index = None

    def __enter__(self) -> "QemuSlotLock":
        self.acquire()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.release()
