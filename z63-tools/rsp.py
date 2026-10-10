#!/usr/bin/env python3
"""Minimal GDB-remote client: break at an address, report the argument registers.

QEMU's gdbstub is the only instrument that answers "what value was this
called with" for code the image reaches through a runtime-built vtable, which
is most of the application. Static analysis cannot follow those calls.

    rsp.py <port> <break addr> [more addrs ...] [--hits N]
    rsp.py <port> --write <addr>=<u32> [<addr>=<u32> ...] [--run SECONDS]

--write goes through the guest address space, so it reaches device models the
same way a guest store would. It is for testing a model against a layout
taken from documentation -- programming a register file by hand and seeing
whether the model accepts it -- and never for making the guest appear to work.
"""
import socket, sys, time

class Rsp:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=180)
        self.buf = b""
    def send(self, cmd):
        pkt = b"$" + cmd + b"#%02x" % (sum(cmd) & 0xff)
        self.s.sendall(pkt)
        while True:
            c = self.s.recv(1)
            if c == b"+":
                break
            if not c:
                raise EOFError
    def recv(self):
        while True:
            i = self.buf.find(b"#")
            if i >= 0 and len(self.buf) >= i + 3:
                body = self.buf[1:i]
                self.buf = self.buf[i + 3:]
                self.s.sendall(b"+")
                return body
            d = self.s.recv(65536)
            if not d:
                raise EOFError
            self.buf += d
    def cmd(self, c):
        self.send(c)
        return self.recv()

argv = sys.argv[1:]
hits = 1
if "--hits" in argv:
    i = argv.index("--hits")
    hits = int(argv[i + 1])
    del argv[i:i + 2]
args = argv
writes = []
if "--write" in argv:
    i = argv.index("--write")
    rest = argv[i + 1:]
    del argv[i:]
    for spec in rest:
        if spec.startswith("--"):
            break
        a, v = spec.split("=")
        writes.append((int(a, 0), int(v, 0)))
    args = argv
run_for = 0.0
if "--run" in sys.argv:
    run_for = float(sys.argv[sys.argv.index("--run") + 1])

port = int(args[0]); addrs = [int(a, 0) for a in args[1:]]

r = Rsp(port)
r.cmd(b"qSupported:multiprocess+")
if writes:
    for a, v in writes:
        payload = v.to_bytes(4, "little").hex().encode()
        resp = r.cmd(b"M%x,4:%s" % (a, payload))
        print(f"write {a:#x} = {v:#x}: {resp.decode() or 'empty'}")
    r.send(b"c")
    if run_for:
        time.sleep(run_for)
    sys.exit(0)
print("stopped at attach:", r.cmd(b"?").decode())
for a in addrs:
    resp = r.cmd(b"Z0,%x,4" % a)
    print(f"breakpoint at {a:#x}: {resp.decode() or 'OK(empty)'}")
seen_x0 = {}
printed = set()
for n in range(hits):
    r.send(b"c")
    stop = r.recv().decode()
    g = r.cmd(b"g").decode()
    regs = [int.from_bytes(bytes.fromhex(g[i*16:(i+1)*16]), "little") for i in range(34)]
    pc = regs[32]
    seen_x0.setdefault(regs[0], 0)
    seen_x0[regs[0]] += 1
    if n < 4 or regs[0] not in printed:
        printed.add(regs[0])
        print(f"hit {n}: stop={stop[:24]} pc={pc:#x}")
        print("   x0=%#x x1=%#x x2=%#x x3=%#x" % tuple(regs[0:4]))
        print("   x19=%#x x20=%#x x21=%#x lr=%#x" % (regs[19], regs[20], regs[21], regs[30]))
print("distinct x0 values seen:", {hex(k): v for k, v in sorted(seen_x0.items())})
