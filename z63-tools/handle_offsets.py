#!/usr/bin/env python3
"""Find every byte offset a driver applies to a device base it loads out of a
descriptor field.

    handle_offsets.py --port 8084 --range 0x40c2a000 0x40c2e000
                      [--field 8] [--limit 0x5000] [--json out.json]
                      [--window-base 0x0e700000] [--array-base 0xa02dc41a8]
                      [--const-window 0x15440000 0x15450000]
                      [--call-arg 0x40c5b300:0,0x40c5b2e8:0]

Two base shapes occur. By default the device base is the descriptor field
itself (`LDR Xn,[X0,#8]`). With --window-base, the base is a constant in the
text and the descriptor field is an instance *index*:

    MOV  X8, #0            ; \
    MOVK X8, #0xe70,LSL#16 ;  > 0x0e700000
    LDR  W9, [X0,#8]       ; the instance number
    ADD  X9, X8, X9,LSL#8  ; base + index * 0x100
    LDR  W10, [X9,#0x3c]!

Offsets are then reported relative to one instance, which is what a QEMU
window with a stride wants.

With --array-base the base is loaded out of a runtime pointer array, which
is the third shape and the one no static scan of the text can follow:

    MOV  X9, #0x41a8          ; \
    MOVK X9, #0x2dc,LSL#16    ;  > 0xa02dc41a8, a .data pointer array
    MOVK X9, #0xa,LSL#32      ; /
    LDR  W8, [X22,#4]         ; the instance index
    LDR  X23, [X9,X8,LSL#3]   ; the device base
    LDR  W8, [X23,#0x14]

The array is filled at run time, so which base each slot holds is not in the
image; what is in the image is that every register this driver touches is at
one of the offsets it applies to such a pointer.

--const-window is the fourth shape and the plainest: the whole register
address is a materialised constant, and the driver does not go through a
descriptor at all.

    MOV  X8, #0x308
    MOVK X8, #0x1544,LSL#16   ; 0x15440308, register and base in one
    STR  WZR, [X8]
    STR  WZR, [X8,#4]

Every constant the dataflow builds whose value lands in the window counts as
a register, as does every immediate-offset access through such a register.

--call-arg is for the fifth shape, where the driver has one generic accessor
pair and the register offset is an *argument*, so it appears at the call
sites and not in the accessor at all:

    sub_40C5B300:               a caller:
      BL   sub_40C5B258           MOV  W0, #0x7f8
      STR  W19, [X0,X20]          MOV  W1, ...
                                  BL   sub_40C5B300

Each `callee:reg` pair says which argument register of which callee holds the
offset; every BL to that callee with a known constant in that register
contributes one offset. Nothing is recorded for a call whose argument the
dataflow cannot pin down, which is the usual trade: this finds the offsets
the firmware names statically, not every offset it can reach.

Several EXPEED 7 blocks are reached only through a descriptor: the base never
appears as an immediate, and the driver is a family of tiny accessors that
each start

    LDR Xn, [X0,#8]          ; the device base, out of the handle

and then apply a constant offset. This walks those functions and reports the
offsets, so a QEMU register window can be built from what the firmware
actually names rather than from guesses or from one VM stop at a time.

Why this is a CFG analysis and not a linear scan
------------------------------------------------
The accessors are written as a branch or a CSEL chain picking one register
out of several, and the chosen offset is applied in a block the scan reaches
in address order rather than in execution order. sub_40C2BD0C is the case
that forced this:

    LDR  X8, [X0,#8]
    CMP  W1, #2
    B.EQ 0x40c2bd38
    ADD  X9,  X8, #0x16c      <- false path
    ADD  X10, X8, #0x22c
    ADD  X8,  X8, #0x10c
    CSEL X8, X10, X8, NE
    CSEL X8, X9,  X8, EQ
    B    0x40c2bd3c
    ADD  X8,  X8, #0x1cc      <- true path, X8 is still the base here
    STR  W2, [X8]             <- +0x10c, +0x16c, +0x1cc or +0x22c

Walking that in address order applies the true path's +0x1cc to the register
the false path just overwrote, which both loses the four real offsets and
invents three that the firmware never touches. So the walk is a forward
worklist over the basic-block graph, a register holds the *set* of offsets it
may hold, and a join is a union -- a may-analysis, because the question is
which offsets the firmware reaches for some argument.

A register whose definition the walk cannot prove is dropped rather than
guessed, and an offset outside --limit is discarded: a descriptor field is
only this device's base, and the next instance's base bounds the window.
"""
import json, re, sys, collections, urllib.request

ap = sys.argv[1:]
def opt(name, default=None, n=1):
    if name not in ap:
        return default
    i = ap.index(name)
    return ap[i + 1] if n == 1 else ap[i + 1:i + 1 + n]

port = opt("--port", "8084")
lo, hi = (int(v, 0) for v in opt("--range", n=2))
field = int(opt("--field", "8"), 0)
limit = int(opt("--limit", "0x10000"), 0)
out_json = opt("--json")
window_base = opt("--window-base")
window_base = int(window_base, 0) if window_base else None
array_base = opt("--array-base")
array_base = int(array_base, 0) if array_base else None
call_args = {}
if "--call-arg" in ap:
    for spec in opt("--call-arg").split(","):
        callee, reg = spec.split(":")
        call_args[int(callee, 0)] = "X" + reg.strip()
const_window = opt("--const-window", n=2) if "--const-window" in ap else None
if const_window:
    const_window = tuple(int(v, 0) for v in const_window)
    limit = const_window[1] - const_window[0]

def query(sql):
    req = urllib.request.Request(f"http://localhost:{port}/query",
                                 data=sql.encode(), method="POST")
    with urllib.request.urlopen(req, timeout=600) as r:
        res = json.load(r)["results"][0]
    if res.get("error"):
        sys.exit(f"idasql: {res['error']}")
    return res["rows"]

insns = collections.defaultdict(list)
# CAST everywhere: idasql returns these columns as text, and a bare
# numeric comparison against a text column silently matches nothing --
# which showed up as an empty edge set and a dataflow that degraded to a
# linear scan without saying so.
for fa, a, dis in query(f"SELECT func_addr,addr,disasm FROM instructions "
                        f"WHERE CAST(addr AS INTEGER)>={lo} "
                        f"AND CAST(addr AS INTEGER)<{hi} ORDER BY addr"):
    insns[int(fa)].append((int(a), ' '.join(dis.split())))

blocks = collections.defaultdict(list)
for fa, sa, ea, _ in query(f"SELECT func_addr,start_addr,end_addr,size FROM "
                           f"blocks WHERE CAST(start_addr AS INTEGER)>={lo} "
                           f"AND CAST(start_addr AS INTEGER)<{hi}"):
    blocks[int(fa)].append((int(sa), int(ea)))

succ = collections.defaultdict(list)
# cfg_edges is a virtual table: it only yields rows for an *equality*
# constraint on func_addr. A range predicate returns nothing at all, with
# no error, which left the dataflow running with an empty edge set and
# silently degraded it to the linear scan this tool exists to replace.
fns = sorted(insns)
for i in range(0, len(fns), 200):
    chunk = ",".join(str(f) for f in fns[i:i + 200])
    for fa, fb, tb, _ in query(f"SELECT func_addr,from_block,to_block,"
                               f"edge_type FROM cfg_edges "
                               f"WHERE func_addr IN ({chunk})"):
        succ[int(fb)].append(int(tb))

multi = [f for f in fns if len(blocks.get(f, [])) > 1]
without = [f for f in multi if not any(b in succ for b, _ in blocks[f])]
# The point of this check is the silent-degradation case, where the edge
# query matched nothing at all and the dataflow quietly became the linear
# scan this tool exists to replace. A handful of functions with no edges is
# ordinary -- IDA does not always build a graph -- so the threshold is
# proportional, and the few are named rather than fatal.
if multi and len(without) > max(4, len(multi) // 10):
    sys.exit(f"{len(without)} of {len(multi)} branching functions came back "
             f"with no CFG edges (first {without[0]:#x}) -- refusing to "
             f"report offsets from a dataflow with no graph")
if without:
    print(f"note: {len(without)} of {len(multi)} branching functions have no "
          f"CFG edges (first {without[0]:#x}); they are walked in address "
          f"order, so offsets attributed to them are the weaker kind")
print(f"{len(fns)} functions, {len(multi)} with branches, "
      f"{sum(len(v) for v in succ.values())} edges")

IMM = r'#(-?0x[0-9A-Fa-f]+|-?\d+)'
# IDA prints small offsets in decimal and larger ones in hex (#8, #0x10).
re_handle = re.compile(r'^LDR\s+(X\d+),\s*\[(X\d+),#(?:%d|0x%X)\]$'
                       % (field, field))
re_mov_r  = re.compile(r'^MOV\s+([WX]\d+),\s*([WX]\d+)$')
re_mov_i  = re.compile(r'^(?:MOV|MOVZ)\s+([WX]\d+),\s*' + IMM + r'$')
re_movk   = re.compile(r'^MOVK\s+([WX]\d+),\s*' + IMM + r'(?:,LSL#(\d+))?$')
re_add_i  = re.compile(r'^(ADD|SUB)\s+(X\d+),\s*(X\d+),\s*' + IMM +
                       r'(?:,LSL#(\d+))?$')
re_add_r  = re.compile(r'^(ADD|SUB)\s+(X\d+),\s*(X\d+),\s*([WX]\d+)'
                       r'(?:,\s*(?:LSL|UXTW|SXTW)\s*#?(\d+))?$')
re_mem    = re.compile(r'^(LDR|STR|LDUR|STUR|LDRB|STRB|LDRH|STRH|LDP|STP)\s+'
                       r'([WXwx]\d+|WZR|XZR)(?:,\s*(?:[WXwx]\d+|WZR|XZR))?'
                       r',\s*\[(X\d+)(?:,\s*' + IMM + r')?\](?:,\s*' + IMM + r')?')
re_csel   = re.compile(r'^(?:CSEL|CSINC|CSINV|CSNEG)\s+(X\d+),\s*(X\d+),\s*(X\d+),')
re_defs   = re.compile(r'^[A-Z][A-Z0-9.]*\s+([WX]\d+)')

def val(s):
    return int(s, 16) if s.lower().lstrip('-').startswith('0x') else int(s)

def x(r):
    return 'X' + r[1:]

hits = collections.defaultdict(set)

def run_block(fa, body, state):
    """Execute one basic block, record hits, return the outgoing state."""
    base, const = dict(state[0]), dict(state[1])
    for a, dis in body:
        m = re_handle.match(dis)
        if m:
            base[m.group(1)] = frozenset({0})
            const.pop(m.group(1), None)
            continue
        if array_base is not None:
            # the index is optional: a block may be named by a single
            # runtime pointer rather than by a slot in an array.
            m = re.match(r'^LDR\s+(X\d+),\s*\[(X\d+)'
                         r'(?:,\s*[WX]\d+(?:,\s*(?:LSL|UXTW|SXTW)\s*#?\d+)?)?'
                         r'\]$', dis)
            if m and const.get(m.group(2)) == array_base:
                base[m.group(1)] = frozenset({0})
                const.pop(m.group(1), None)
                continue
        m = re_mem.match(dis)
        if m:
            op, rt, rn, off, post = m.groups()
            if rn in base:
                size = {'LDRB': 1, 'STRB': 1, 'LDRH': 2, 'STRH': 2}.get(
                    op, 4 if rt[0] in 'Ww' else 8)
                kind = 'w' if op[0] == 'S' else 'r'
                for b in base[rn]:
                    o = b + (val(off) if off else 0)
                    if 0 <= o < limit:
                        hits[o].add((fa, a, kind, size))
                if post:
                    base[rn] = frozenset(b + val(post) for b in base[rn])
            if op[0] == 'L':
                base.pop(x(rt), None); const.pop(x(rt), None)
            continue
        m = re_add_i.match(dis)
        if m:
            op, rd, rn, imm, sh = m.groups()
            k = val(imm) << (int(sh) if sh else 0)
            if op == 'SUB':
                k = -k
            if window_base is not None and op == 'ADD' and \
                    const.get(rn) == window_base:
                base[rd] = frozenset({k})
                const.pop(rd, None)
                continue
            if rn in base:
                base[rd] = frozenset(b + k for b in base[rn])
            else:
                base.pop(rd, None)
            if rn in const:
                const[rd] = const[rn] + k
            else:
                const.pop(rd, None)
            continue
        m = re_add_r.match(dis)
        if m:
            op, rd, rn, rm, sh = m.groups()
            if window_base is not None and op == 'ADD' and \
                    const.get(rn) == window_base:
                # base + index << k: the instance base, offset zero
                base[rd] = frozenset({0})
                const.pop(rd, None)
                continue
            k = None
            if x(rm) in const:
                k = const[x(rm)] << (int(sh) if sh else 0)
                if op == 'SUB':
                    k = -k
            if rn in base and k is not None:
                base[rd] = frozenset(b + k for b in base[rn])
            elif x(rm) in base and rn in const and op == 'ADD':
                base[rd] = frozenset(b + const[rn] for b in base[x(rm)])
            else:
                base.pop(rd, None)
            const.pop(rd, None)
            continue
        m = re_mov_i.match(dis)
        if m:
            const[x(m.group(1))] = val(m.group(2))
            base.pop(x(m.group(1)), None)
            continue
        m = re_movk.match(dis)
        if m:
            rd, imm, sh = x(m.group(1)), val(m.group(2)), int(m.group(3) or 0)
            if rd in const:
                const[rd] = (const[rd] & ~(0xffff << sh)) | (imm << sh)
            base.pop(rd, None)
            continue
        m = re_mov_r.match(dis)
        if m:
            rd, rn = x(m.group(1)), x(m.group(2))
            for d in (base, const):
                if rn in d:
                    d[rd] = d[rn]
                else:
                    d.pop(rd, None)
            continue
        m = re_csel.match(dis)
        if m:
            rd, rn, rm = m.groups()
            if rn in base and rm in base:
                base[rd] = base[rn] | base[rm]
            else:
                base.pop(rd, None)
            const.pop(rd, None)
            continue
        if call_args:
            # `B` as well as `BL`: these accessors are routinely tail
            # called, and a tail call is a call. sub_40C5B368 writes two
            # words, +0x7f8 with a BL and +0x7fc with a B, and matching only
            # BL found the first and missed the second.
            m = re.match(r'^BL?\s+(?:sub_|loc_)?([0-9A-Fa-fx]+)$', dis)
            if m:
                try:
                    target = int(m.group(1), 16)
                except ValueError:
                    target = None
                if target in call_args:
                    reg = call_args[target]
                    if reg in const and 0 <= const[reg] < limit:
                        hits[const[reg]].add((fa, a, 'a', 4))
                # a call clobbers the argument and result registers
                for r in ('X0', 'X1', 'X2', 'X3', 'X4', 'X5', 'X6', 'X7'):
                    base.pop(r, None); const.pop(r, None)
                continue

        m = re_defs.match(dis)
        if m:
            base.pop(x(m.group(1)), None); const.pop(x(m.group(1)), None)

        if const_window:
            lo_w, hi_w = const_window
            for r, v in list(const.items()):
                if lo_w <= v < hi_w:
                    # the constant is itself a register address
                    hits[v - lo_w].add((fa, a, 'c', 4))
                    base[r] = frozenset({v - lo_w})
    return (base, const)

def join(a, b):
    """May-analysis join: a register is base-derived if it is on any path in."""
    out = []
    for da, db in zip(a, b):
        m = dict(da)
        for r, v in db.items():
            if r in m:
                m[r] = (m[r] | v) if isinstance(v, frozenset) else (
                    m[r] if m[r] == v else None)
                if m[r] is None:
                    del m[r]
            else:
                m[r] = v
        out.append(m)
    return tuple(out)

for fa, body in sorted(insns.items()):
    bl = sorted(blocks.get(fa, [])) or [(body[0][0], body[-1][0] + 4)]
    code = {s: [(a, d) for a, d in body if s <= a < e] for s, e in bl}
    entry = bl[0][0]
    state = {entry: ({}, {})}
    work = [entry]
    seen = collections.Counter()
    while work:
        b = work.pop()
        seen[b] += 1
        if b not in code or seen[b] > 8:      # the bound is for loops
            continue
        out = run_block(fa, code[b], state[b])
        for t in succ.get(b, []):
            if t not in code:
                continue
            merged = join(state[t], out) if t in state else out
            if t not in state or merged != state[t]:
                state[t] = merged
                work.append(t)

what = (f"passed as an argument to {len(call_args)} accessor(s)" if call_args else
        f"materialised in [{const_window[0]:#x},{const_window[1]:#x})"
        if const_window else
        f"off the instance base of {window_base:#x}" if window_base is not None
        else f"off a base loaded from the array at {array_base:#x}"
        if array_base is not None
        else f"off [handle+{field}]")
print(f"{len(hits)} distinct offsets {what} below {limit:#x}, "
      f"from {len(insns)} functions in [{lo:#x},{hi:#x})")
res = {}
for off in sorted(hits):
    s = hits[off]
    res[hex(off)] = {
        "kinds": sorted({k for _, _, k, _ in s}),
        "funcs": sorted({hex(f) for f, _, _, _ in s}),
    }
if out_json:
    json.dump(res, open(out_json, "w"), indent=1)
    print("wrote", out_json)
else:
    for off, v in res.items():
        print(f"  +{off:>8s}  {''.join(v['kinds']):2s}  {len(v['funcs'])} fn")
