#!/usr/bin/env python3
"""Decode the SoC's own physical memory region table out of the eg image.

The image carries the map: 29 entries at `.data` VA 0xA02BD2380, stride 0x28,
fields {start, size, attr, name*, start}. The name field is a `.data` VA, so
it needs the init delta to reach the file -- the same 0x9BD60F000 that turns a
RAM pointer in a static initialiser back into a NOR offset.

It is a better naming key than any address scan, for two reasons: it covers
address space rather than interrupt lines, and it self-validates. `TOP`,
`UART` and `NoC` land on bases the board had already chosen independently, and
entries 15/16/17 reproduce the image window and the load base exactly.

With --pages <mmio_scan json> it labels each page in that scan with the region
it falls in, which is the work list for modelling.

    z63-tools/region_table.py <eg2010_0200i1.bi> [--pages scan.json]
"""
import argparse, json, pathlib, struct

IMAGE_BASE = 0x40160000
TABLE = 0x455C3380            # flat; = .data VA 0xA02BD2380
INIT_DELTA = 0x9BD60F000      # .data VA - this = flat/NOR offset
COUNT = 29
STRIDE = 0x28
# Inferred from how the entries group, not from documentation.
ATTR = {0: 'RAM', 2: 'exec image', 4: 'ROM/flash', 0x80000000: 'device'}


def decode(path):
    eg = pathlib.Path(path).read_bytes()

    def name(data_va):
        off = data_va - INIT_DELTA - IMAGE_BASE
        if 0 <= off < len(eg):
            return eg[off:off + 28].split(b'\0')[0].decode('ascii', 'replace')
        return '?'

    rows = []
    for i in range(COUNT):
        start, size, attr, namep, _again = struct.unpack_from(
            '<5Q', eg, TABLE - IMAGE_BASE + i * STRIDE)
        rows.append({'index': i, 'start': start, 'size': size, 'end': start + size,
                     'attr': attr, 'attr_name': ATTR.get(attr, '%#x' % attr),
                     'name': name(namep)})
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('image')
    ap.add_argument('--pages', help='mmio_scan.py --json output to label')
    ap.add_argument('--json')
    args = ap.parse_args()
    rows = decode(args.image)

    chained = sum(1 for a, b in zip(rows, rows[1:]) if a['end'] == b['start'])
    print("%-3s %-13s %-13s %-13s %-11s %s"
          % ("#", "start", "end", "size", "attr", "name"))
    for r in rows:
        print("%-3d %#012x  %#012x  %#012x  %-11s %s"
              % (r['index'], r['start'], r['end'], r['size'],
                 r['attr_name'], r['name']))
    print("\n%d entries, %d of %d adjacencies chain exactly"
          % (len(rows), chained, len(rows) - 1))

    if args.pages:
        scan = json.loads(pathlib.Path(args.pages).read_text())
        def region(page):
            for r in rows:
                if r['start'] <= page < r['end']:
                    return r
            return None
        gaps = [(p['sites'], int(p['page'], 16)) for p in scan['pages']
                if p['region'] is None]
        gaps.sort(reverse=True)
        print("\nunmodelled pages, labelled by the SoC's own region:")
        print("%-7s %-13s %-11s %s" % ("sites", "page", "attr", "region"))
        for sites, page in gaps:
            r = region(page)
            print("%-7d %#012x %-11s %s"
                  % (sites, page, r['attr_name'] if r else '-',
                     r['name'] if r else 'OUTSIDE every declared region'))
    if args.json:
        pathlib.Path(args.json).write_text(json.dumps(rows, indent=1))


if __name__ == '__main__':
    main()
