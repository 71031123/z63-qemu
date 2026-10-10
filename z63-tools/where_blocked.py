#!/usr/bin/env python3
"""Where did the RTOS stop making progress, and what did it call?

Boots the machine under `-d exec` and answers it two ways.

**Where progress stopped** is measured as the last time a block ran that had
never run before. After that point the guest executes only code it has
already executed, which is the honest definition of "no longer making
progress" — it survives a task looping, and it does not depend on guessing
which address ranges are "the application".

An earlier version of this script used address ranges for that instead, and
it was wrong: it classified 0x40C00000-0x40E00000 as BSP and platform, so the
clock sequencer at 0x40C2F300 — which is the application's own work, called
straight from the display init — did not count, and the frontier was reported
about 500 blocks too early. The range table below is still printed, because
knowing which subsystems ran at all is useful, but it no longer decides
anything.

**The growth curve** shows the shape: how many new blocks appear in each
hundredth of the run. A healthy boot has a long tail; a stall has a cliff.

    z63-tools/where_blocked.py <components-dir> [--seconds 60] [--idasql 8084]
"""
import argparse, collections, json, os, re, signal, subprocess, sys, tempfile
import time, urllib.request

TRACE = re.compile(r'^Trace \d+: 0x[0-9a-f]+ \[([0-9a-f]+)/([0-9a-f]+)/')

# Address ranges, from the SOLID descriptor and from which code the reversing
# so far has attributed where. Only the boundary between "application" and
# "kernel plus the BSP tick" matters for the verdict.
REGIONS = [
    (0x40160000, 0x40168000, 'bootstrap',        False),
    (0x40168000, 0x401a0000, 'kernel',           False),
    (0x401a0000, 0x40280000, 'kernel/mm',        False),
    (0x40280000, 0x402b0000, 'EXS drivers',      True),
    (0x402b0000, 0x40400000, 'display/card HAL', True),
    (0x40400000, 0x40c00000, 'app and UI',       True),
    (0x40c00000, 0x40d00000, 'BSP',              False),
    (0x40d00000, 0x40e00000, 'platform',         False),
    (0x40e00000, 0x41000000, 'services',         True),
    (0x41000000, 0x41200000, 'BSP catalogs',     False),
    (0x41200000, 0x41847000, 'runtime',          False),
]


def classify(addr):
    for lo, hi, name, is_app in REGIONS:
        if lo <= addr < hi:
            return name, is_app
    return 'outside the image', False


def func_of(port, addr):
    sql = ("SELECT addr, name, size FROM funcs "
           "WHERE addr <= %d AND end_addr > %d" % (addr, addr))
    try:
        req = urllib.request.Request("http://127.0.0.1:%s/query" % port,
                                     data=sql.encode())
        rows = json.load(urllib.request.urlopen(req, timeout=60))
        rows = rows['results'][0]['rows']
        if rows:
            return "%s (%s bytes)" % (rows[0][1], rows[0][2])
    except Exception as exc:
        return "idasql unavailable (%s)" % exc
    return "no function"


def run(qemu, eg, seconds, log):
    # The loader and the LI payload change the answer completely, so honour
    # the same environment smoke.sh uses rather than measuring a machine
    # nobody runs.
    opt = 'nikon-z63'
    ld = os.environ.get('LOADER')
    opt += (',loader=' + ld) if ld and os.path.exists(ld) else ',rom-page-stub=on'
    li = os.environ.get('LI')
    if li and os.path.exists(li):
        opt += ',li-image=' + li + ',cpu3-entry=0xa07800000'
    cmd = [qemu, '-machine', opt, '-cpu', 'cortex-a53',
           '-smp', '4', '-bios', eg, '-serial', 'null', '-monitor', 'none',
           '-display', 'none', '-d', 'exec', '-D', log]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    try:
        time.sleep(seconds)
    finally:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(10)
        except subprocess.TimeoutExpired:
            proc.kill()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('components')
    ap.add_argument('--seconds', type=int, default=60)
    ap.add_argument('--idasql', default='8084')
    ap.add_argument('--context', type=int, default=14)
    ap.add_argument('--keep-trace', action='store_true')
    args = ap.parse_args()

    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    qemu = os.path.join(here, 'build', 'qemu-system-aarch64')
    eg = os.path.join(args.components, 'eg2010_0200i1.bi')
    for path in (qemu, eg):
        if not os.path.exists(path):
            sys.exit("missing %s" % path)

    log = tempfile.mktemp(prefix='z63-exec-', suffix='.log')
    print("tracing %d seconds ..." % args.seconds)
    run(qemu, eg, args.seconds, log)

    rows = []
    with open(log) as f:
        for line in f:
            m = TRACE.match(line)
            if m:
                rows.append(int(m.group(2), 16))
    if not rows:
        sys.exit("no trace output -- is this QEMU built with TCG logging?")
    print("%d block executions, %d distinct\n" % (len(rows), len(set(rows))))

    seen = collections.OrderedDict()
    for i, a in enumerate(rows):
        name, is_app = classify(a)
        seen.setdefault(name, [i, i, is_app])
        seen[name][1] = i
    print("%-20s %-12s %-12s %s" % ("region", "first", "last", "% through run"))
    for name, (first, last, is_app) in sorted(seen.items(), key=lambda kv: kv[1][0]):
        print("%-20s %-12d %-12d %5.1f%%%s"
              % (name, first, last, 100.0 * last / len(rows),
                 '   <-- application' if is_app else ''))

    # Growth curve: new blocks per hundredth of the run.
    seen_set = set()
    slices = 50
    width = max(1, len(rows) // slices)
    curve = []
    for i, a in enumerate(rows):
        if i % width == 0:
            curve.append([i, 0])
        if a not in seen_set:
            seen_set.add(a)
            curve[-1][1] += 1
    print("\nnew blocks per %d executions:" % width)
    for pos, new in curve:
        if new:
            bar = '#' * min(60, new)
            print("  %6.1f%%  %-5d %s" % (100.0 * pos / len(rows), new, bar))

    # The frontier: the last block that had never run before.
    seen_set = set()
    last = 0
    for i, a in enumerate(rows):
        if a not in seen_set:
            seen_set.add(a)
            last = i
    print("\nlast first-execution of any block: %d of %d (%.2f%% through "
          "the run)" % (last, len(rows), 100.0 * last / len(rows)))
    print("after it the guest only re-runs code it has already run.")

    # The number to watch. The kernel keeps discovering new paths forever --
    # a timeout arm, a different scheduler arm, an exception vector -- and
    # those are not progress. Everything outside the kernel proper is work
    # the camera is doing, whatever subsystem it belongs to.
    KERNEL = (0x40168000, 0x401a0000)
    seen_set = set()
    work = 0
    for i, a in enumerate(rows):
        if a not in seen_set:
            seen_set.add(a)
            if not (KERNEL[0] <= a < KERNEL[1]):
                work = i
    print("last first-execution outside the kernel: %d (%.2f%%)"
          % (work, 100.0 * work / len(rows)))
    last = work
    print("\n%-9s %-13s %s" % ("position", "block", "containing function"))
    lo = max(0, last - args.context)
    hi = min(len(rows), last + args.context)
    for i in range(lo, hi):
        a = rows[i]
        tag = '  <== FRONTIER' if i == last else ''
        print("%-9d %#011x  %-46s%s" % (i, a, func_of(args.idasql, a), tag))
    if args.keep_trace:
        print("\ntrace kept at %s" % log)
    else:
        os.unlink(log)


if __name__ == '__main__':
    main()
