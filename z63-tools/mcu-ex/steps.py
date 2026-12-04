# steps.py -- lens sequence steps: what each start fn sends, where each done fn goes
import re, os, sys, struct
sys.path.insert(0, os.path.dirname(__file__))
import egmem
DC = '/Users/admin/LiBr/claude-work/dc'
D = 0x9BD60F000
def src(a):
    p = os.path.join(DC, '%x.c' % a)
    if not os.path.exists(p): return ''
    return re.sub(r'^/\* [0-9A-F ]{6,10} \*/ ?', '', open(p).read(), flags=re.M)
cmdtab = {}
for i in range(0x5c):
    b = egmem.rd(0xA02B4B350 - D + 48 * i, 48)
    cmdtab[i] = struct.unpack_from('<H', b, 0)[0]
def follow(a, depth=0):
    """calls made by a start fn, resolving one level of thunks/wrappers"""
    s = src(a); out = []
    for m in re.finditer(r'sub_([0-9A-F]{8})\(([^;]*)\)', s):
        f = int(m.group(1), 16); args = m.group(2)
        out.append((f, args))
    return s, out
MCU = {0x4109521C: 'MCU kind1(mode)', 0x41095258: 'MCU kind2(PF12)', 0x41095300: 'MCU kind4(PG4 latch)',
       0x41095348: 'MCU kind5(query)', 0x41087B08: 'MCU kind3', 0x41083D70: 'LENS cmd', 0x41096398: 'LENS cmd(raw)'}
for i in range(0x53):
    a = 0x45535de0 + 32 * i
    st, dn, ck, pa = [egmem.q(a + 8 * k) for k in range(4)]
    s, calls = follow(st)
    what = []
    for f, args in calls:
        if f in MCU:
            what.append('%s %s' % (MCU[f], args.replace('a1: ', '').replace('a2: ', '').replace('a3: ', '').replace('a4: ', '')))
        else:
            s2, c2 = follow(f)
            for g, a2 in c2:
                if g in MCU: what.append('%s via %x(%s) -> %s %s' % ('', f, args[:30], MCU[g], a2[:40]))
    d = src(dn)
    nxt = sorted(set(re.findall(r'MEMORY\[0xA02995F84\] = (\w+);', d)))
    calls_dn = sorted(set(re.findall(r'sub_4107DAA0\(result: 0, a2: (\w+)', d)))
    pinfo = ('cmd %02x code %04x' % (pa, cmdtab.get(pa, 0))) if ck == 0x41096a3c else ('chk %x p %x' % (ck, pa))
    print('%2d %-26s start %x | %s | done %x -> %s %s' % (i, pinfo, st, '; '.join(what)[:150], dn, ','.join(nxt), ('retry-fail->' + ','.join(calls_dn)) if calls_dn else ''))
