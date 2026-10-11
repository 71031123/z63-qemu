#!/usr/bin/env python3
"""Dump the RTOS's task table from a running machine: name, state, wait object.

EXPEED 7's RTOS is SOLID-OS on a TOPPERS/FMP 1.4.0 kernel, so its task
control blocks have a documented shape. On this image the TCB array is at
0xa04cf8078 with a 0x80 stride. Each TCB holds its queue link at +0x00/+0x08
(so +0x08 names the wait queue -- the object, or the waiter ahead of it),
p_tinib at +0x10, and tstat in the low byte of +0x18.

The TINIB's exinf (+0x08) is a pointer to SOLID's own per-task object, not
the name itself. That object is

    +0x00  u64   task ID (TCB index + 2)
    +0x08  u64   entry point
    +0x10  u32   priority
    +0x14  u32   stack size
    +0x18  u32   core
    +0x1d  char  name, NUL-terminated

measured, not assumed: for TCB 12 exinf is 0xa02fadbf0, ID 0x0e, entry
0x402df860 and name TFTDIR -- the object and body docs/register-windows.md
traced by other means. Reading exinf's target at +0 as text is what gave an
earlier version of this script a column of ASCII in order: that is the ID.

This answers "which task is blocked, and on what" directly, which is the
question a block count only approximates.

    tasks.py <qmp socket> [--tcb 0xa04cf8078] [--stride 0x80] [--count 256]
"""
import json, socket, struct, sys, tempfile, os

args = sys.argv[1:]
def opt(name, default):
    return args[args.index(name) + 1] if name in args else default
sock_path = args[0]
TCB = int(opt('--tcb', '0xa04cf8078'), 0)
STRIDE = int(opt('--stride', '0x80'), 0)
COUNT = int(opt('--count', '256'), 0)

s = socket.socket(socket.AF_UNIX); s.connect(sock_path)
f = s.makefile('rw', encoding='utf-8', newline='\n')
f.readline()
f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n"); f.flush(); f.readline()

def cmd(ex, **a):
    f.write(json.dumps({"execute": ex, "arguments": a}) + "\n"); f.flush()
    while True:
        line = f.readline()
        if not line:
            raise SystemExit("qmp closed")
        d = json.loads(line)
        if 'return' in d: return d['return']
        if 'error' in d: raise SystemExit("qmp error: %s" % d['error'])

tmp = tempfile.mktemp(suffix='.bin')
def read(pa, n):
    cmd("pmemsave", val=pa, size=n, filename=tmp)
    with open(tmp, 'rb') as fh:
        return fh.read()

def cstr(pa, n=24):
    try:
        b = read(pa, n)
    except SystemExit:
        return ''
    b = b.split(b'\0')[0]
    return b.decode('latin1') if all(32 <= c < 127 for c in b) else ''

blob = read(TCB, STRIDE * COUNT)
print("%-4s %-10s %-5s %-4s %-4s %-12s %-14s %s" %
      ("#", "name", "tstat", "pri", "core", "entry", "wait queue", "tcb"))
live = 0
for i in range(COUNT):
    rec = blob[i * STRIDE: (i + 1) * STRIDE]
    if len(rec) < 0x20 or not any(rec):
        continue
    wait, tinib, st = struct.unpack_from('<QQQ', rec, 8)
    if not (0xa00000000 <= tinib < 0xa40000000):
        continue
    exinf = struct.unpack_from('<Q', read(tinib + 8, 8), 0)[0]
    if not (0xa00000000 <= exinf < 0xa40000000):
        continue
    obj = read(exinf, 0x28)
    tid, entry, pri, _stk, core = struct.unpack_from('<QQIII', obj, 0)
    if tid != i + 2:
        continue          # not SOLID's task object; do not guess a name
    name = obj[0x1d:].split(b'\0')[0]
    name = name.decode('latin1') if name and all(32 <= c < 127 for c in name) else ''
    live += 1
    print("%-4d %-10s 0x%02x  %-4d %-4d 0x%08x  0x%011x  0x%011x" %
          (i, name or '?', st & 0xff, pri, core, entry, wait, TCB + i * STRIDE))
print("\n%d tasks" % live)
try:
    os.unlink(tmp)
except OSError:
    pass
