#!/usr/bin/env python3
"""pins.py <ex2010_0200a0.bi> <MCU RAM dump from 0x20000000> -- the MCU's logical pin ids and
timer ids, resolved to GPIO port/pin or peripheral object.

pin_res (0x08046ED4) maps an id through the ROM table that 0x2000F2A0 points at to a resource
index; res_get (0x08021198) maps that through 0x2000EDAC[] to a 16-byte object
{index, lock, base, mask}. Both tables are filled at run time, hence the RAM dump (m4mem.py)."""
import struct, sys

rom = open(sys.argv[1], 'rb').read()
ram = open(sys.argv[2], 'rb').read()

def r32(a):
    if 0x08000000 <= a < 0x08000000 + len(rom):
        return struct.unpack_from('<I', rom, a - 0x08000000)[0]
    return struct.unpack_from('<I', ram, a - 0x20000000)[0]

def r16(a):
    if 0x08000000 <= a < 0x08000000 + len(rom):
        return struct.unpack_from('<H', rom, a - 0x08000000)[0]
    return struct.unpack_from('<H', ram, a - 0x20000000)[0]

def describe(i):
    o = r32(0x2000EDAC + 4 * i)
    if not o:
        return '-'
    w = [r32(o + 4 * k) for k in range(4)]
    if 0x40020000 <= w[2] < 0x40022c00 and w[3] and not w[3] & (w[3] - 1):
        return 'P%s%d' % ('ABCDEFGHIJK'[(w[2] - 0x40020000) // 0x400], w[3].bit_length() - 1)
    return 'obj %08x {%s}' % (o, ' '.join('%08x' % x for x in w))

pin_tab, tim_tab = r32(0x2000F2A0), r32(0x2000F2AC)
print('# pin id -> resource -> GPIO (table 0x%x)' % pin_tab)
for i in range((tim_tab - pin_tab) // 2):
    ri = r16(pin_tab + 2 * i)
    print('pin\t%d\t%d\t%s' % (i, ri, describe(ri) if ri != 0xffff else '-'))
print('# timer id -> resource (table 0x%x)' % tim_tab)
for i in range(24):
    ri = r16(tim_tab + 2 * i)
    print('timer\t%d\t%d\t%s' % (i, ri, describe(ri) if ri < 317 else '-'))
