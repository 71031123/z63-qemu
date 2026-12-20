#!/usr/bin/env python3
"""Minimal PPM classifier stub (grades.txt only; not used for the verdict).

Copied verbatim from S10_USB3/scripts/classify_stub.py so that
S2_C4_runner.finish() keeps producing grades.txt without depending on the
frozen `$L/run/20261114-up/classify_ppm.py`.
"""
import sys


def main():
    if len(sys.argv) < 2:
        print("usage: classify_ppm.py <ppm>")
        return 2
    path = sys.argv[1]
    with open(path, 'rb') as f:
        data = f.read()
    if len(data) < 16 or data[:2] != b'P6':
        print("bad_ppm %d" % len(data))
        return 0
    idx = 2
    toks = []
    while len(toks) < 3 and idx < len(data):
        while idx < len(data) and data[idx:idx + 1].isspace():
            idx += 1
        s = idx
        while idx < len(data) and not data[idx:idx + 1].isspace():
            idx += 1
        toks.append(data[s:idx])
    idx += 1
    body = data[idx:]
    n = len(body)
    if n == 0:
        print("empty")
        return 0
    step = max(1, n // 4096)
    s = 0
    c = 0
    for i in range(0, n, step):
        s += body[i]
        c += 1
    print("ppm bytes=%d mean=%.1f" % (len(data), s / c if c else 0.0))
    return 0


if __name__ == '__main__':
    sys.exit(main())
