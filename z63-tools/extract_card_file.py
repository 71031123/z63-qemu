#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 RdWing (upstream z8-qemu-main tools/extract_card_file.py)
# Ported for the Nikon Z 6III (Z63) QEMU tree, 2026-12-03 (S12_NEF2).
"""Extract one actual file from an already audited, stopped Z 6III virtual card.

This only reads the volume.  It never constructs a camera file or changes a
card.  The directory parser from inspect_card_volume.py validates entry
checksums and geometry first; extraction then follows the FAT chain (or the
exFAT NoFatChain contiguous run) with bounds and cycle checks.

Supports both MBR/exFAT and MBR/FAT32 card images.  The byte count written
must equal the validated directory-entry size, and a receipt with the SHA-256
is written next to the output for audit_nef.py to verify.

Run ``--self-check`` for a synthetic FAT32 card/extraction cycle, ``--help``
for usage.
"""
import argparse
import hashlib
import json
import math
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
from inspect_card_volume import (VolumeError, build_selftest_fat32_volume,
                                 catalog, volume_geometry)

MAX_FILE_BYTES = 256 * 1024 * 1024


class ExtractError(RuntimeError):
    pass


def extract(volume, name, output, base=None):
    volume, output = Path(volume), Path(output)
    result = catalog(volume, base)
    base = result['base']
    filesystem = result['filesystem']
    rows = [row for row in result['files']
            if row['path'] == name and not row['directory']]
    if len(rows) != 1:
        raise ExtractError('one exact, validated file entry required (found %d)' % len(rows))
    row = rows[0]
    length = row['bytes']
    if not 0 < length <= MAX_FILE_BYTES or row['valid_bytes'] != length:
        raise ExtractError('bounded, fully initialized file required')
    if output.exists() or not output.parent.is_dir():
        raise ExtractError('fresh output in an existing directory required')
    geometry = volume_geometry(volume, base)
    cluster = geometry['cluster']
    count = geometry['cluster_count']
    fat_off = geometry['fat_off']
    heap_off = geometry['heap_off']
    volume_bytes = volume.stat().st_size
    digest = hashlib.sha256()
    with volume.open('rb') as source, output.open('xb') as target:
        current = row['first_cluster']
        seen = set()
        left = length
        for _ in range(math.ceil(length / cluster)):
            if not 2 <= current < count + 2 or current in seen:
                raise ExtractError('invalid, short or cyclic file chain cluster %d' % current)
            seen.add(current)
            offset = heap_off + (current - 2) * cluster
            size = min(left, cluster)
            if offset + size > volume_bytes:
                raise ExtractError('file span exceeds the volume')
            source.seek(offset)
            data = source.read(size)
            if len(data) != size:
                raise ExtractError('short file read')
            target.write(data)
            digest.update(data)
            left -= size
            if not left:
                break
            if row['contiguous']:
                current += 1
                continue
            source.seek(fat_off + current * 4)
            value = source.read(4)
            if len(value) != 4:
                raise ExtractError('short FAT read')
            current = struct.unpack('<I', value)[0]
            if filesystem == 'fat32':
                current &= 0x0FFFFFFF
            if filesystem == 'exfat' and current >= 0xFFFFFFF8:
                raise ExtractError('FAT chain ended before the declared file size')
        if left:
            raise ExtractError('actual file incomplete')
    result = dict(volume=str(volume), filesystem=filesystem, base=base, entry=row,
                  output=str(output), bytes=length, sha256=digest.hexdigest(),
                  camera_image_decoded=False,
                  scope='actual initialized file bytes extracted read-only; no '
                        'substituted data, codec or camera-file acceptance')
    Path(str(output) + '.extraction.json').write_text(
        json.dumps(result, indent=2) + '\n')
    return result


# ---------------------------------------------------------------------------
# Self-check
# ---------------------------------------------------------------------------

def self_check():
    import tempfile
    checks = []

    def ok(name, condition):
        checks.append((name, bool(condition)))
        if not condition:
            raise ExtractError('SELF-CHECK failed: ' + name)

    payload = b'Z63 selftest payload\n'
    with tempfile.TemporaryDirectory(prefix='z63-extract-') as tmp:
        root = Path(tmp)
        card = build_selftest_fat32_volume(root / 'card.raw', payload=payload)
        extracted = root / 'TEST.JPG'
        result = extract(card, 'DCIM/TEST.JPG', extracted)
        ok('FAT32 file extracted through the directory catalog',
           result['filesystem'] == 'fat32' and result['bytes'] == len(payload))
        ok('extracted bytes match the written payload', extracted.read_bytes() == payload)
        ok('extraction SHA-256 matches the output',
           result['sha256'] == hashlib.sha256(payload).hexdigest())
        receipt = json.loads(Path(str(extracted) + '.extraction.json').read_text())
        ok('extraction receipt written',
           receipt['sha256'] == result['sha256']
           and receipt['entry']['valid_bytes'] == len(payload))
        try:
            extract(card, 'DCIM/NOPE.JPG', root / 'nope.jpg')
        except ExtractError:
            ok('unknown file name rejected', True)
        else:
            ok('unknown file name rejected', False)
        try:
            extract(card, 'DCIM/TEST.JPG', extracted)
        except ExtractError:
            ok('existing output path rejected', True)
        else:
            ok('existing output path rejected', False)

    print('SELF-CHECK extract_card_file.py')
    for name, passed in checks:
        print(('ok   ' if passed else 'FAIL ') + name)
    print('SELF-CHECK PASS (%d checks)' % len(checks))
    return checks


def main(argv=None):
    ap = argparse.ArgumentParser(
        prog='extract_card_file.py',
        description='Extract one validated file from a stopped Z 6III virtual card '
                    '(ported from z8-qemu-main tools/extract_card_file.py).')
    ap.add_argument('--volume', type=Path,
                    help='card image or extracted volume (MBR auto-detected)')
    ap.add_argument('--file', help='exact catalog path, e.g. DCIM/100NZ6_3/DSC_0001.NEF')
    ap.add_argument('--output', type=Path, help='fresh output file')
    ap.add_argument('--base', type=int, default=None,
                    help='filesystem byte offset (default: auto-detect MBR)')
    ap.add_argument('--json', action='store_true', help='print the extraction JSON')
    ap.add_argument('--self-check', action='store_true',
                    help='build a synthetic FAT32 card and verify extraction')
    args = ap.parse_args(argv)
    try:
        if args.self_check:
            self_check()
            return 0
        if not args.volume or not args.file or not args.output:
            ap.error('--volume, --file and --output are required unless --self-check is used')
        result = extract(args.volume, args.file, args.output, args.base)
        if args.json:
            print(json.dumps(result, indent=2))
        else:
            print('%s -> %s  %d bytes  sha256=%s' % (
                result['entry']['path'], result['output'], result['bytes'],
                result['sha256']))
        return 0
    except (ExtractError, VolumeError, OSError) as exc:
        print('extract_card_file: %s' % exc, file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())