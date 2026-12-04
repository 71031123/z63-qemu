#!/usr/bin/env python3
"""Which MMIO pages does the Z 6III RTOS image reference, and which are mapped?

A linear decode of the EG image's text for the three ways an AArch64 build
materialises a device address -- MOVZ/MOVK sequences, ADRP, and 64-bit literal
pool loads -- keeping every value inside the SoC's peripheral band. Counts are
per 4 KiB page, the granularity a QEMU memory region is mapped at, and count
distinct code sites, so one busy loop cannot outvote a whole subsystem.

The board's own address map is parsed out of hw/arm/nikon-z63.c, so the gap
list stays correct as regions are added.

Two limits worth knowing. A count measures how often an absolute address in
that page is *built*, which is not the same as how often the block is used: a
driver that keeps its base in a struct and adds offsets shows up once. And a
page with no count is not necessarily unused -- it may be reached entirely
through such a base. Treat the list as a ranking of leads, not a census.

    z63-tools/mmio_scan.py <eg2010_0200i1.bi> [--board hw/arm/nikon-z63.c]
"""
import argparse, bisect, collections, json, pathlib, re, struct, sys

IMAGE_BASE = 0x40160000
# bootstrap 0..0x8000, text 0x8000..+0x16de40c, from the component's own SOLID
# descriptor at EG 0x8000.
TEXT = (0x8000, 0x8000 + 0x16de40c)
# The peripheral band. The board's lowest region is the boot ROM page at
# 0x08201000 and the device tree declares nothing below it; every hit under
# 0x08000000 in practice was a plain integer constant, not an address.
BAND = (0x08000000, 0x20000000)
# Initialised data, from the same SOLID descriptor. Peripheral bases that a
# driver keeps in a struct never appear as an instruction immediate, so a
# text-only scan cannot see them at all -- which is how an earlier version of
# this script concluded that the Z 8 board's display bases were unused here,
# when 0x15480000 and 0x15C80000 are in fact reached through the descriptor at
# VA 0xA02808438. Scanning .data for band-valued pointers finds those.
DATA = (0x5099000, 0x5099000 + 0x3d5021)
DATA_VA = 0xa02808000


def board_regions(path):
    """(name, base) for every Z63_*BASE-looking constant in the board."""
    text = pathlib.Path(path).read_text()
    defs = {}
    for m in re.finditer(r'#define\s+(Z63_[A-Z0-9_]+)\s+(0x[0-9a-fA-F]+)(?:ULL)?',
                         text):
        defs[m.group(1)] = int(m.group(2), 16)
    for m in re.finditer(r'#define\s+(Z63_[A-Z0-9_]+)\s+\(([^)]*)\)', text):
        expr = m.group(2).replace('MiB', '*1048576').replace('KiB', '*1024')
        try:
            defs[m.group(1)] = int(eval(expr, {}, dict(defs)))
        except Exception:
            pass
    picked = [(v, n) for n, v in defs.items()
              if BAND[0] <= v < BAND[1] and
              ('BASE' in n or 'MAGIC' in n or 'ENTRY' in n)]
    # Sorted by base, because the caller bisects on it.
    # Bases that live in an array rather than a #define -- the main DMA banks
    # are declared as z63_dma_bases[], and a *_BASE-only scan reports them as
    # gaps.
    for m in re.finditer(r'(\w+)\s*\[[^\]]*\]\s*=\s*\{([^}]*)\}', text):
        name = m.group(1)
        for hexv in re.findall(r'0x[0-9a-fA-F]{6,9}', m.group(2)):
            v = int(hexv, 16)
            if BAND[0] <= v < BAND[1]:
                picked.append((v, name + '[]'))
    return [(n, v) for v, n in sorted(set(picked))]


def data_pointers(path):
    """page -> {VA in .data holding a pointer into it}"""
    d = pathlib.Path(path).read_bytes()
    out = collections.defaultdict(set)
    lo, hi = DATA
    for off in range(lo, min(hi, len(d) - 8), 8):
        v = struct.unpack_from('<Q', d, off)[0]
        if BAND[0] <= v < BAND[1] and v % 4 == 0:
            out[v & ~0xfff].add(DATA_VA + (off - lo))
    return out


def sites(path):
    """page -> {code address where a materialisation of it starts}

    Keyed on where the sequence *starts*, not on the instruction that happens
    to complete the value. A 64-bit address is built as MOVZ + MOVK x3, and
    the value is already in the peripheral band after the second instruction,
    so counting every instruction that leaves it in band counts one
    materialisation three times -- which is exactly what an earlier version of
    this script did, inflating every figure in docs/mmio-coverage.md by about
    3x. Recording the run's first instruction collapses them to one.
    """
    d = pathlib.Path(path).read_bytes()
    out = collections.defaultdict(set)
    wide = {}
    start = {}          # register -> VA where its current run began
    pending = {}        # register -> (value, run start) not yet flushed
    lo, hi = TEXT
    for off in range(lo, min(hi, len(d) - 8), 4):
        w = struct.unpack_from('<I', d, off)[0]
        va = IMAGE_BASE + off
        value = None
        rd = None
        if (w & 0x7f800000) == 0x52800000:                 # MOVZ: run begins
            rd = w & 0x1f
            wide[rd] = ((w >> 5) & 0xffff) << (16 * ((w >> 21) & 3))
            start[rd] = va
            value = wide[rd]
        elif (w & 0x7f800000) == 0x72800000:               # MOVK: run continues
            rd = w & 0x1f
            shift = 16 * ((w >> 21) & 3)
            wide[rd] = (wide.get(rd, 0) & ~(0xffff << shift)) | \
                       (((w >> 5) & 0xffff) << shift)
            start.setdefault(rd, va)
            value = wide[rd]
        elif (w & 0x9f000000) == 0x90000000:               # ADRP: run begins
            rd = w & 0x1f
            imm = (((w >> 5) & 0x7ffff) << 2) | ((w >> 29) & 3)
            if imm >> 20:
                imm -= 1 << 21
            wide[rd] = (va & ~0xfff) + imm * 4096
            start[rd] = va
        elif (w & 0xff000000) == 0x58000000:               # LDR literal
            rd = w & 0x1f
            imm = (w >> 5) & 0x7ffff
            if imm >> 18:
                imm -= 1 << 19
            pool = va + imm * 4 - IMAGE_BASE
            if 0 <= pool + 8 <= len(d):
                value = struct.unpack_from('<Q', d, pool)[0]
                start[rd] = va
        # A register address is 4-byte aligned -- both blocks reversed so far
        # are accessed only with LDR W / STR W. Without this filter the
        # ranking fills up with plain integers that merely look like
        # addresses: 0x10000000 is 256 MiB, 0x10624DD3 is a division
        # reciprocal, and 0x15555555 is another. Each was referenced by
        # hundreds of functions and ranked near the top.
        # Only a *completed* run counts. A 64-bit DRAM address is built low
        # half first, so 0xA1AA00000 passes through 0x1AA00000 -- which looks
        # exactly like a peripheral address until the `MOVK #0xA,LSL#32`
        # arrives. An earlier version recorded every intermediate value and
        # so reported the USB gadget's DMA buffers in DRAM as an MMIO
        # register file. Buffer the candidate per register and flush it only
        # when the run ends.
        if value is not None:
            pending[rd] = (value, start.get(rd, va))
        elif rd is not None:
            pending.pop(rd, None)
        for reg, (v, site) in list(pending.items()):
            if reg == rd:
                continue                      # run may still continue
            if BAND[0] <= v < BAND[1] and v % 4 == 0:
                out[v & ~0xfff].add(site)
            pending.pop(reg)
    for reg, (v, site) in pending.items():
        if BAND[0] <= v < BAND[1] and v % 4 == 0:
            out[v & ~0xfff].add(site)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('image')
    ap.add_argument('--board', default='hw/arm/nikon-z63.c')
    ap.add_argument('--span', type=lambda s: int(s, 0), default=0x100000,
                    help='how far above a declared base a page still counts as '
                         'covered (default 1 MiB; generous on purpose, so the '
                         'gap list under-reports rather than invents)')
    ap.add_argument('--top', type=int, default=40)
    ap.add_argument('--json')
    args = ap.parse_args()

    regions = board_regions(args.board)
    bases = [b for _n, b in regions]

    def covered(page):
        i = bisect.bisect_right(bases, page) - 1
        if i < 0 or page - bases[i] > args.span:
            return None
        name, base = regions[i]
        return name if base & ~0xfff == page else name + '+'

    pages = sites(args.image)
    pointers = data_pointers(args.image)
    rows = sorted(((len(r), p, covered(p)) for p, r in pages.items()),
                  reverse=True)
    pointer_only = sorted(p for p in pointers if p not in pages)
    gaps = [r for r in rows if r[2] is None]
    print("board regions in the band : %d" % len(regions))
    print("MMIO pages referenced     : %d" % len(rows))
    print("covered by a region       : %d" % (len(rows) - len(gaps)))
    print("not covered               : %d" % len(gaps))
    print("\n%-7s %-13s %s" % ("sites", "page", "nearest board region"))
    for n, page, name in rows[:args.top]:
        print("%-7d %#011x %s" % (n, page, name or '-'))
    print("\npages reached only through an initialised .data pointer, so "
          "invisible to the text scan: %d" % len(pointer_only))
    for page in pointer_only[:args.top]:
        holders = sorted(pointers[page])
        print("%-7s %#011x %-22s held at %s"
              % ('ptr', page, covered(page) or '-',
                 ", ".join("%#x" % h for h in holders[:3])))
    if args.json:
        pathlib.Path(args.json).write_text(json.dumps(
            {'regions': [{'name': n, 'base': '%#x' % b} for n, b in regions],
             'pages': [{'page': '%#x' % p, 'sites': n, 'region': c}
                       for n, p, c in rows],
             'pointer_only': [{'page': '%#x' % p, 'region': covered(p),
                               'held_at': ['%#x' % h for h in sorted(pointers[p])]}
                              for p in pointer_only]}, indent=1))


if __name__ == '__main__':
    main()
