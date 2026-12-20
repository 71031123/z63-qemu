#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Self-contained multiplexed USB/IP + Interrupt-IN (ep_int) PTP client for QEMU Z6III movie recording.

Drains Nikon's 16-byte 0x4005 StoreRemoved interrupt event during 0x9435(1)
ChangeApplicationMode so 0x920A StartMovieRecInCard and 0x920B EndMovieRec
return 0x2001 cleanly without hitting the 5s 0x200F timeout.
"""
from __future__ import annotations

import socket
import struct
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

USBIP_VERSION = 0x0111
BUSID = b"1-1"

PTP_CMD = 1
PTP_DATA = 2
PTP_RESP = 3
PTP_EVENT = 4

OP_OPEN_SESSION = 0x1002
OP_CLOSE_SESSION = 0x1003
OP_NIKON_DEVICE_READY = 0x90C8
RC_OK = 0x2001


class AsyncUsbIp:
    """Multiplexed USB/IP client supporting concurrent Interrupt-IN and Bulk/Control URBs."""

    def __init__(self, sock_path: str | Path, timeout: float = 60.0):
        self.sock_path = str(sock_path)
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(self.sock_path)
        self.s.settimeout(timeout)
        self.timeout = timeout
        self.seq = 0
        self.send_lock = threading.Lock()
        self.pending: Dict[int, Tuple[Optional[threading.Event], Dict[str, Any], bool, str]] = {}
        self.pending_lock = threading.Lock()
        self.int_events: List[Dict[str, Any]] = []
        self.int_ep: Optional[int] = None
        self.int_active = False
        self.closed = False
        self._import_device()
        self.rx_thread = threading.Thread(target=self._rx_loop, daemon=True)
        self.rx_thread.start()

    def _recvn(self, n: int) -> bytes:
        chunks = bytearray()
        while len(chunks) < n:
            c = self.s.recv(n - len(chunks))
            if not c:
                raise IOError("USB/IP socket closed")
            chunks.extend(c)
        return bytes(chunks)

    def _import_device(self) -> None:
        req = struct.pack(">HHI", USBIP_VERSION, 0x8003, 0) + BUSID.ljust(32, b"\0")
        self.s.sendall(req)
        _ver, _code, status = struct.unpack(">HHI", self._recvn(8))
        if status:
            raise IOError(f"USB/IP import refused: status={status}")
        dev = self._recvn(312)
        self.vid, self.pid = struct.unpack(">HH", dev[300:304])

    def _rx_loop(self) -> None:
        self.s.settimeout(None)
        while not self.closed:
            try:
                r = self._recvn(48)
            except Exception:
                break
            _cmd, seq = struct.unpack(">II", r[:8])
            status, actual = struct.unpack(">ii", r[20:28])
            with self.pending_lock:
                entry = self.pending.pop(seq, None)
            is_in = entry[2] if entry else False
            payload = b""
            if is_in and actual > 0 and status == 0:
                try:
                    payload = self._recvn(actual)
                except Exception:
                    break
            if entry is not None:
                kind = entry[3]
                if kind == "int":
                    if status == 0 and len(payload) >= 12:
                        ln, ty, code, tid = struct.unpack("<IHHI", payload[:12])
                        body = payload[12 : min(ln, len(payload))]
                        nparams = len(body) // 4
                        params = struct.unpack(f"<{nparams}I", body[: nparams * 4]) if nparams else ()
                        self.int_events.append({
                            "ts": round(time.monotonic(), 3),
                            "type": ty,
                            "code": f"0x{code:04x}",
                            "tid": f"0x{tid:08x}",
                            "params": [f"0x{x:08x}" for x in params],
                            "len": len(payload),
                        })
                    if self.int_active and status == 0 and not self.closed:
                        try:
                            self._arm_int_in()
                        except Exception:
                            break
                else:
                    entry[1]["status"] = status
                    entry[1]["payload"] = payload
                    if entry[0] is not None:
                        entry[0].set()
        with self.pending_lock:
            for _seq, entry in list(self.pending.items()):
                if entry[0] is not None:
                    entry[1]["status"] = -108
                    entry[1]["payload"] = b""
                    entry[0].set()
            self.pending.clear()

    def _arm_int_in(self) -> None:
        if self.int_ep is None or self.closed:
            return
        with self.send_lock:
            self.seq += 1
            seq = self.seq
            with self.pending_lock:
                self.pending[seq] = (None, {}, True, "int")
            hdr = struct.pack(">IIIII", 1, seq, 0x00010002, 1, self.int_ep)
            hdr += struct.pack(">IiiiI", 0, 64, 0, 0, 0) + b"\0" * 8
            self.s.sendall(hdr)

    def start_int_polling(self, ep_int: int) -> None:
        self.int_ep = ep_int
        self.int_active = True
        self._arm_int_in()

    def stop_int_polling(self) -> None:
        self.int_active = False

    def submit(
        self,
        ep: int,
        direction: int,
        length: int = 0,
        setup: bytes = b"\0" * 8,
        data: bytes = b"",
        timeout: Optional[float] = None,
    ) -> Tuple[int, bytes]:
        ev = threading.Event()
        box: Dict[str, Any] = {}
        with self.send_lock:
            self.seq += 1
            seq = self.seq
            with self.pending_lock:
                self.pending[seq] = (ev, box, bool(direction), "sync")
            hdr = struct.pack(">IIIII", 1, seq, 0x00010002, direction, ep)
            hdr += struct.pack(">IiiiI", 0, length if direction else len(data), 0, 0, 0) + setup
            self.s.sendall(hdr + (data if not direction else b""))
        if not ev.wait(timeout if timeout is not None else self.timeout):
            raise TimeoutError(f"URB timeout ep={ep} dir={direction} seq={seq}")
        return int(box["status"]), bytes(box["payload"])

    def control(self, bmRequestType: int, bRequest: int, wValue: int, wIndex: int, data_or_len: int | bytes) -> bytes:
        setup_in = 1 if (bmRequestType & 0x80) else 0
        length = int(data_or_len) if setup_in else len(data_or_len)  # type: ignore[arg-type]
        setup = struct.pack("<BBHHH", bmRequestType, bRequest, wValue, wIndex, length)
        st, d = self.submit(0, setup_in, length, setup, b"" if setup_in else bytes(data_or_len))  # type: ignore[arg-type]
        if st:
            raise IOError(f"control {bmRequestType:02x}/{bRequest:02x} failed: {st}")
        return d

    def bulk_out(self, ep: int, data: bytes) -> None:
        st, _ = self.submit(ep, 0, data=data)
        if st:
            raise IOError(f"bulk OUT ep {ep} failed: {st}")

    def bulk_in(self, ep: int, max_len: int = 1 << 20) -> bytes:
        st, d = self.submit(ep, 1, length=max_len)
        if st:
            raise IOError(f"bulk IN ep {ep} failed: {st}")
        return d

    def close(self) -> None:
        self.closed = True
        self.int_active = False
        try:
            self.s.shutdown(socket.SHUT_RDWR)
        except Exception:
            pass
        try:
            self.s.close()
        except Exception:
            pass


class AsyncPtp:
    """Nikon PTP/MTP session client backed by `AsyncUsbIp`."""

    def __init__(self, sock_path: str | Path, *, poll_int: bool = True, timeout: float = 60.0):
        self.u = AsyncUsbIp(sock_path, timeout=timeout)
        self.tid = 0
        self.ep_in: Optional[int] = None
        self.ep_out: Optional[int] = None
        self.ep_int: Optional[int] = None
        self.iface: Optional[int] = None
        self._enumerate()
        if poll_int and self.ep_int is not None:
            self.u.start_int_polling(self.ep_int)

    def _enumerate(self) -> None:
        self.u.control(0x80, 6, 0x0100, 0, 18)
        cfg_hdr = self.u.control(0x80, 6, 0x0200, 0, 9)
        total = struct.unpack_from("<H", cfg_hdr, 2)[0]
        cfg = self.u.control(0x80, 6, 0x0200, 0, total)
        cfg_val = cfg[5]
        i = 0
        while i + 2 <= len(cfg):
            ln, ty = cfg[i], cfg[i + 1]
            if ln == 0:
                break
            if ty == 4 and self.iface is None:
                self.iface = cfg[i + 2]
            elif ty == 5:
                addr, attr = cfg[i + 2], cfg[i + 3] & 3
                if attr == 2:
                    if addr & 0x80:
                        self.ep_in = addr & 0x0F
                    else:
                        self.ep_out = addr & 0x0F
                elif attr == 3 and (addr & 0x80):
                    self.ep_int = addr & 0x0F
            i += ln
        if self.ep_in is None or self.ep_out is None:
            raise IOError("PTP bulk endpoints not found in USB config descriptor")
        self.u.control(0x00, 9, cfg_val, 0, b"")

    @property
    def int_events(self) -> List[Dict[str, Any]]:
        return self.u.int_events

    def start_int_polling(self) -> None:
        if self.ep_int is None:
            raise RuntimeError("No Interrupt-IN endpoint found")
        self.u.start_int_polling(self.ep_int)

    def stop_int_polling(self) -> None:
        self.u.stop_int_polling()

    def _read_container(self) -> Tuple[int, int, int, bytes]:
        assert self.ep_in is not None
        buf = bytearray(self.u.bulk_in(self.ep_in, 1 << 20))
        while len(buf) < 12:
            buf.extend(self.u.bulk_in(self.ep_in, 1 << 20))
        ln, ty, code, tid = struct.unpack_from("<IHHI", buf, 0)
        while len(buf) < ln:
            buf.extend(self.u.bulk_in(self.ep_in, min(1 << 20, max(65536, ln - len(buf)))))
        return ty, code, tid, bytes(buf[12:ln])

    def transaction(self, op: int, params: Sequence[int] = (), data_out: Optional[bytes] = None) -> Tuple[int, Tuple[int, ...], bytes]:
        assert self.ep_out is not None
        self.tid += 1
        tid = self.tid
        hdr = struct.pack(f"<IHHI{len(params)}I", 12 + 4 * len(params), PTP_CMD, op, tid, *params)
        self.u.bulk_out(self.ep_out, hdr)
        if data_out is not None:
            dhdr = struct.pack("<IHHI", 12 + len(data_out), PTP_DATA, op, tid) + data_out
            self.u.bulk_out(self.ep_out, dhdr)
        data_in = b""
        while True:
            ty, code, _rtid, body = self._read_container()
            if ty == PTP_DATA:
                data_in = body
            elif ty == PTP_RESP:
                nparams = len(body) // 4
                rparams = struct.unpack(f"<{nparams}I", body[: nparams * 4]) if nparams else ()
                return code, rparams, data_in

    def open_session(self, session_id: int = 1) -> int:
        rc, _, _ = self.transaction(OP_OPEN_SESSION, (session_id,))
        if rc != RC_OK:
            raise IOError(f"OpenSession failed: 0x{rc:04x}")
        return rc

    def close_session(self) -> int:
        rc, _, _ = self.transaction(OP_CLOSE_SESSION, ())
        return rc

    def close(self) -> None:
        self.u.close()


def open_ptp_with_retry(
    usb_sock: str | Path,
    *,
    poll_int: bool = True,
    retries: int = 3,
    import_retries: int = 15,
    retry_delay_s: float = 2.0,
    connect_timeout: float = 90.0,
    timeout: float = 90.0,
) -> AsyncPtp:
    last_err: Optional[Exception] = None
    open_attempts = 0
    import_attempts = 0
    while open_attempts < max(1, retries) and import_attempts < max(1, import_retries):
        client: Optional[AsyncPtp] = None
        try:
            client = AsyncPtp(usb_sock, poll_int=False, timeout=connect_timeout)
            client.open_session(1)
            client.u.timeout = timeout
            if poll_int:
                client.start_int_polling()
                time.sleep(0.25)
            return client
        except Exception as exc:
            last_err = exc
            if client is not None:
                try:
                    client.close()
                except Exception:
                    pass
            if "import refused" in str(exc):
                import_attempts += 1
            else:
                open_attempts += 1
            time.sleep(retry_delay_s)
    raise IOError(f"PTP USB/IP connect failed: {last_err}")
