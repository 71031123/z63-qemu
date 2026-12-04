#!/usr/bin/env python3
"""Aggregate a QEMU MMIO trace into a per-register report.

Run the machine with QEMU's own tracepoints -- no board change needed:

    qemu-system-aarch64 -machine nikon-z63,rom-page-stub=on -bios <eg> ... \
        --trace enable=memory_region_ops_read \
        --trace enable=memory_region_ops_write -D /tmp/z63-trace.log

then  tools/trace_report.py /tmp/z63-trace.log

The useful column is the number of distinct values a register returned. An
address read many times that always answers the same value is a guest polling
a model that cannot change: that is the register to give behaviour to next. An
address whose answers keep changing is already doing its job.
"""
import argparse, collections, re, sys

LINE = re.compile(
    r"memory_region_ops_(read|write) cpu (\d+) mr \S+ "
    r"addr (0x[0-9a-f]+) value (0x[0-9a-f]+) size (\d+) name '([^']*)'")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('log')
    ap.add_argument('--top', type=int, default=20)
    args = ap.parse_args()

    reads = collections.Counter()
    writes = collections.Counter()
    values = collections.defaultdict(collections.Counter)
    region = collections.Counter()
    total = 0
    with open(args.log) as f:
        for line in f:
            m = LINE.match(line)
            if not m:
                continue
            kind, _cpu, addr, value, _size, name = m.groups()
            total += 1
            key = (name, int(addr, 16))
            region[name] += 1
            if kind == 'read':
                reads[key] += 1
                values[key][value] += 1
            else:
                writes[key] += 1

    if not total:
        sys.exit("no memory_region_ops_* lines in %s" % args.log)
    print("accesses: %d\n" % total)
    print("%-26s %8s" % ("region", "accesses"))
    for name, n in region.most_common():
        print("%-26s %8d" % (name, n))

    print("\nmost-read registers")
    print("%-26s %-13s %7s %7s  %s"
          % ("region", "addr", "reads", "values", "answers"))
    for (name, addr), n in reads.most_common(args.top):
        v = values[(name, addr)]
        sample = ", ".join("%s x%d" % (k, c) for k, c in v.most_common(3))
        print("%-26s %#011x %7d %7d  %s"
              % (name, addr, n, len(v), sample[:58]))

    stuck = [(n, k) for k, n in reads.items() if n >= 8 and len(values[k]) == 1]
    stuck.sort(reverse=True)
    if stuck:
        print("\nread repeatedly, one answer only -- candidates for behaviour")
        for n, (name, addr) in stuck[:args.top]:
            print("  %-26s %#011x %6d reads, always %s"
                  % (name, addr, n, next(iter(values[(name, addr)]))))

    print("\nmost-written registers")
    for (name, addr), n in writes.most_common(10):
        print("  %-26s %#011x %7d" % (name, addr, n))


if __name__ == '__main__':
    main()
