#!/usr/bin/env python3
"""Extract the real SNOR_USER region from a full NOR dump.

    snor_user_extract.py <dump.elf|dump.bin> <out.bin> [--json out.json]

The firmware *update package* contains only two components, the loader/RTOS
image (`eg`) and the Linux payload (`li`), and the partition table at rodata
0x4531fd24 proves that: its first two entries are those two slots and the
remaining forty-two describe flash that neither component covers. Those are
the factory-written per-unit bodies -- parameter tables, calibration, audio
and sequence resources -- and PTP service 0xF032 cannot read them either,
because its blocklist covers 0x40000000-0x48000000 exactly.

A **full NOR dump taken from a body** does contain them, and that is what
this reads. `/Users/admin/LiBr/nikon/ida/z63_eg.elf` is one: its single LOAD
segment spans 0x40160000-0x47fffff0, so it holds the whole window rather than
just the package component, which is why it is 132 MB against the package's
88.8 MB. The content is unmistakably real -- `ENDM` trailers exactly where the
partition table's body sizes put them, an `AUDIO` body at 0x462e0000, a part
number after the trailer at 0x462ffffc, and ANSI-coloured console strings at
0x45980000.

This is per-unit data from somebody's camera. It is fine to run your own
emulator on your own dump; it is not something to publish. The output carries
the dump's hash so a run can always say which body it came from.

Anything the dump does not cover is filled with 0xff, the erased state of
NOR flash, and the record says how many bytes that was.
"""
import hashlib
import json
import struct
import sys
from pathlib import Path

SNOR_BASE = 0x45980000
SNOR_SIZE = 0x02680000


def sha(data):
    return hashlib.sha256(data).hexdigest()


def elf_segments(data):
    if data[:4] != b'\x7fELF':
        return None
    is64 = data[4] == 2
    if not is64:
        return None
    phoff, = struct.unpack_from('<Q', data, 0x20)
    phentsize, phnum = struct.unpack_from('<HH', data, 0x36)
    out = []
    for i in range(phnum):
        o = phoff + i * phentsize
        p_type, = struct.unpack_from('<I', data, o)
        if p_type != 1:          # PT_LOAD
            continue
        p_offset, p_vaddr, _p_paddr, p_filesz, p_memsz = struct.unpack_from(
            '<QQQQQ', data, o + 8)
        out.append((p_vaddr, p_offset, p_filesz, p_memsz))
    return out


def main():
    argv = sys.argv[1:]
    json_out = None
    if '--json' in argv:
        i = argv.index('--json')
        json_out = argv[i + 1]
        del argv[i:i + 2]
    if len(argv) != 2:
        sys.exit("usage: snor_user_extract.py <dump> <out.bin> [--json f]")

    src = Path(argv[0])
    data = src.read_bytes()
    segs = elf_segments(data)

    region = bytearray(b'\xff' * SNOR_SIZE)
    covered = 0
    sources = []
    if segs:
        for vaddr, off, filesz, _memsz in segs:
            lo = max(vaddr, SNOR_BASE)
            hi = min(vaddr + filesz, SNOR_BASE + SNOR_SIZE)
            if hi <= lo:
                continue
            region[lo - SNOR_BASE:hi - SNOR_BASE] = \
                data[off + (lo - vaddr):off + (hi - vaddr)]
            covered += hi - lo
            sources.append(dict(vaddr=hex(vaddr), took=hex(hi - lo),
                                from_offset=hex(off + (lo - vaddr))))
    else:
        # a flat dump: the caller must say where it starts, and the only
        # layout this firmware uses is the image base
        base = 0x40160000
        lo, hi = SNOR_BASE, min(base + len(data), SNOR_BASE + SNOR_SIZE)
        if hi > lo:
            region[lo - SNOR_BASE:hi - SNOR_BASE] = \
                data[lo - base:hi - base]
            covered = hi - lo
            sources.append(dict(flat_base=hex(base), took=hex(hi - lo)))

    if covered == 0:
        sys.exit(f"{src} covers none of 0x{SNOR_BASE:x}-"
                 f"0x{SNOR_BASE + SNOR_SIZE:x}; is it a full NOR dump?")

    Path(argv[1]).write_bytes(bytes(region))
    record = dict(
        classification='real per-unit serial-NOR content from a body dump; '
                       'not for publication',
        region=dict(base=hex(SNOR_BASE), size=hex(SNOR_SIZE)),
        dump=str(src), dump_bytes=len(data), dump_sha256=sha(data),
        covered_bytes=covered,
        filled_with_ff=SNOR_SIZE - covered,
        segments_used=sources,
        output_sha256=sha(bytes(region)),
        source_sha256=sha(Path(__file__).read_bytes()),
        synthetic=False,
    )
    text = json.dumps(record, indent=1)
    if json_out:
        Path(json_out).write_text(text)
    print(text)


if __name__ == '__main__':
    main()
