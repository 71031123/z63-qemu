#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 RdWing (upstream z8-qemu-main tools/inspect_card_volume.py)
# Ported for the Nikon Z 6III (Z63) QEMU tree, 2026-12-03 (S12_NEF2).
"""Bounded, read-only catalog of an extracted Z 6III virtual-card volume.

Reports names/sizes only.  A file entry is not proof of a decoded photograph.
Supports both card layouts used by this tree: MBR/exFAT (the upstream Z8
virtual card) and MBR/FAT32 (the camera's native CFexpress format and
``tools/mkfat32_card.py``).  The base offset is auto-detected from the MBR when
not supplied.

Layout references: Microsoft exFAT specification sections 3 and 7; Microsoft
FAT32 specification (BPB, FAT chains, 8.3 + LFN directory entries).

Run ``--self-check`` to build a temporary FAT32 card with one file and verify
the catalog, ``--help`` for usage.
"""
import argparse
import json
import math
from pathlib import Path
import struct
import sys

MAX_DIR_BYTES = 16 * 1024 * 1024
MAX_ENTRIES = 1024
MAX_DEPTH = 6
MAX_CLUSTERS = 1 << 18
SECTOR_MIN = 512
PART_OFFSET = 1024 * 1024
MBR_TYPES_EXFAT = (0x07,)
MBR_TYPES_FAT32 = (0x0B, 0x0C)


class VolumeError(ValueError):
    pass


def _u16(data, offset):
    return struct.unpack_from('<H', data, offset)[0]


def _u32(data, offset):
    return struct.unpack_from('<I', data, offset)[0]


def detect_base(path, base=None):
    """Return the byte offset of the filesystem, auto-detecting an MBR."""
    if base is not None:
        if base < 0:
            raise VolumeError('negative volume base')
        return int(base)
    with Path(path).open('rb') as stream:
        head = stream.read(SECTOR_MIN)
    if len(head) < 64:
        raise VolumeError('volume shorter than 64 bytes')
    if head[510:512] == b'\x55\xaa' and head[450] in MBR_TYPES_EXFAT + MBR_TYPES_FAT32:
        start = _u32(head, 454)
        if not start:
            raise VolumeError('MBR partition starts at LBA 0')
        return start * SECTOR_MIN
    if head[3:11] == b'EXFAT   ' or head[82:90] == b'FAT32   ':
        return 0
    raise VolumeError('no MBR/exFAT/FAT32 signature at the selected base')


def detect_filesystem(path, base):
    with Path(path).open('rb') as stream:
        stream.seek(base)
        boot = stream.read(SECTOR_MIN)
    if len(boot) < 512:
        raise VolumeError('short boot sector')
    if boot[3:11] == b'EXFAT   ':
        return 'exfat'
    fatsz32 = _u32(boot, 36)
    fatsz16 = _u16(boot, 22)
    root_entries = _u16(boot, 17)
    if boot[82:90] == b'FAT32   ' or (fatsz32 and not fatsz16 and not root_entries):
        return 'fat32'
    raise VolumeError('unsupported filesystem: exFAT or FAT32 boot sector required')


def volume_geometry(path, base=None):
    """Return the geometry fields needed to walk file chains."""
    path = Path(path)
    base = detect_base(path, base)
    filesystem = detect_filesystem(path, base)
    with path.open('rb') as stream:
        stream.seek(base)
        boot = stream.read(SECTOR_MIN)
    if filesystem == 'exfat':
        sector = 1 << boot[108]
        cluster = sector << boot[109]
        fat, _, heap, count, root = struct.unpack_from('<IIIII', boot, 80)
        return dict(filesystem='exfat', base=base, sector=sector, cluster=cluster,
                    fat_off=base + fat * sector, heap_off=base + heap * sector,
                    cluster_count=count, root=root)
    bps = _u16(boot, 11)
    spc = boot[13]
    reserved = _u16(boot, 14)
    nfats = boot[16]
    fatsz = _u32(boot, 36) or _u16(boot, 22)
    total = _u32(boot, 32) or _u16(boot, 19)
    root = _u32(boot, 44)
    if bps not in (512, 1024, 2048, 4096) or not spc or not nfats or not fatsz or not total:
        raise VolumeError('invalid FAT32 BPB')
    data_start = reserved + nfats * fatsz
    count = (total - data_start) // spc
    return dict(filesystem='fat32', base=base, sector=bps, cluster=bps * spc,
                fat_off=base + reserved * bps, heap_off=base + data_start * bps,
                cluster_count=count, root=root)


def _catalog_exfat(path, base):
    size = path.stat().st_size - base
    rows, visited = [], set()
    with path.open('rb') as stream:
        def read(offset, length):
            if offset < 0 or length < 0 or offset + length > size \
                    or length > MAX_DIR_BYTES:
                raise VolumeError('out-of-range volume read')
            stream.seek(base + offset)
            data = stream.read(length)
            if len(data) != length:
                raise VolumeError('short volume read')
            return data

        boot = read(0, 512)
        if boot[3:11] != b'EXFAT   ' or not 9 <= boot[108] <= 12 or boot[109] > 16:
            raise VolumeError('unsupported exFAT geometry')
        sector = 1 << boot[108]
        cluster = sector << boot[109]
        fat, fat_length, heap, count, root = struct.unpack_from('<IIIII', boot, 80)
        if heap * sector + count * cluster > size or count * 4 + 8 > fat_length * sector:
            raise VolumeError('inconsistent volume geometry')

        def clusters(first, length=None, contiguous=False):
            current = first
            seen = set()
            remaining = math.ceil(length / cluster) if length is not None else None
            while current < 0xFFFFFFF8 and remaining != 0:
                if not 2 <= current < count + 2 or current in seen \
                        or len(seen) >= MAX_CLUSTERS:
                    raise VolumeError('invalid or excessive directory cluster chain')
                seen.add(current)
                yield current
                if remaining is not None:
                    remaining -= 1
                current = (current + 1 if contiguous
                           else struct.unpack('<I', read(fat * sector + current * 4, 4))[0])

        def directory(first, prefix='', length=None, contiguous=False, depth=0):
            if first in visited or depth > MAX_DEPTH or len(rows) > MAX_ENTRIES:
                raise VolumeError('directory traversal bound reached')
            visited.add(first)
            chunks, total = [], 0
            for chunk in clusters(first, length, contiguous):
                total += cluster
                if total > MAX_DIR_BYTES:
                    raise VolumeError('directory byte bound reached')
                chunks.append(read(heap * sector + (chunk - 2) * cluster, cluster))
            data = b''.join(chunks)
            at = 0
            while at + 32 <= len(data):
                kind = data[at]
                if kind == 0:
                    return
                if kind != 0x85:
                    at += 32
                    continue
                secondary = data[at + 1]
                end = at + 32 * (secondary + 1)
                if not 2 <= secondary <= 18 or end > len(data):
                    raise VolumeError('invalid file entry set')
                group = data[at:end]
                checksum = 0
                for index, value in enumerate(group):
                    if index not in (2, 3):
                        checksum = (((checksum >> 1) | ((checksum & 1) << 15)) + value) & 0xFFFF
                if checksum != _u16(group, 2) or group[32] != 0xC0:
                    raise VolumeError('file entry checksum or stream invalid')
                names = [group[offset + 2:offset + 32]
                         for offset in range(64, len(group), 32) if group[offset] == 0xC1]
                name = b''.join(names)[:group[35] * 2].decode('utf-16le')
                if len(name) != group[35] or '/' in name or name in ('.', '..'):
                    raise VolumeError('unexpected directory name')
                attributes = _u16(group, 4)
                valid = struct.unpack_from('<Q', group, 40)[0]
                start = _u32(group, 52)
                length = struct.unpack_from('<Q', group, 56)[0]
                contiguous = bool(group[33] & 2)
                row = dict(path=prefix + name, directory=bool(attributes & 0x10),
                           bytes=length, valid_bytes=valid, first_cluster=start,
                           contiguous=contiguous)
                if len(rows) >= MAX_ENTRIES:
                    raise VolumeError('directory entry bound reached')
                rows.append(row)
                if row['directory']:
                    directory(start, prefix + name + '/', length, contiguous, depth + 1)
                at = end

        directory(root)
    return rows


def _lfn_checksum(short11):
    value = 0
    for byte in short11:
        value = (((value >> 1) | ((value & 1) << 7)) + byte) & 0xFF
    return value


def _short_name(raw11, case_flags):
    base = bytearray(raw11[:8])
    ext = bytearray(raw11[8:11])
    if case_flags & 0x08:
        base = bytearray((b + 32 if 65 <= b <= 90 else b) for b in base)
    if case_flags & 0x10:
        ext = bytearray((b + 32 if 65 <= b <= 90 else b) for b in ext)
    return base.rstrip(b' ').decode('ascii', 'replace') + (
        '.' + ext.rstrip(b' ').decode('ascii', 'replace') if ext.rstrip(b' ') else '')


def _lfn_name(entries):
    entries = sorted(entries, key=lambda e: e[0] & 0x3F)
    units = bytearray()
    for entry in entries:
        units += entry[1:11] + entry[14:26] + entry[28:32]
    return bytes(units).decode('utf-16le', 'strict').split('\0', 1)[0]


def _catalog_fat32(path, base, geometry):
    rows, visited = [], set()
    sector, cluster = geometry['sector'], geometry['cluster']
    fat_off, heap_off = geometry['fat_off'], geometry['heap_off']
    count = geometry['cluster_count']
    file_size = path.stat().st_size
    if heap_off + count * cluster > file_size:
        raise VolumeError('FAT32 data area exceeds the image')

    with path.open('rb') as stream:
        def fat_entry(cluster_number):
            stream.seek(fat_off + cluster_number * 4)
            data = stream.read(4)
            if len(data) != 4:
                raise VolumeError('short FAT read')
            return _u32(data, 0) & 0x0FFFFFFF

        def chain(first):
            current, seen = first, set()
            while 2 <= current < count + 2:
                if current in seen or len(seen) >= MAX_CLUSTERS:
                    raise VolumeError('cyclic or excessive FAT32 cluster chain')
                seen.add(current)
                yield current
                value = fat_entry(current)
                if value >= 0x0FFFFFF8:
                    return
                if value in (0, 1):
                    raise VolumeError('free or reserved cluster in FAT32 chain')
                if value == current:
                    raise VolumeError('cyclic FAT32 cluster chain')
                current = value
            if len(seen) == 0:
                raise VolumeError('invalid FAT32 first cluster')

        def directory(first, prefix='', depth=0):
            if first in visited or depth > MAX_DEPTH or len(rows) > MAX_ENTRIES:
                raise VolumeError('directory traversal bound reached')
            visited.add(first)
            chunks, total = [], 0
            for chunk in chain(first):
                total += cluster
                if total > MAX_DIR_BYTES:
                    raise VolumeError('directory byte bound reached')
                stream.seek(heap_off + (chunk - 2) * cluster)
                data = stream.read(cluster)
                if len(data) != cluster:
                    raise VolumeError('short directory cluster read')
                chunks.append(data)
            data = b''.join(chunks)
            lfn, at = [], 0
            while at + 32 <= len(data):
                entry = data[at:at + 32]
                at += 32
                if entry[0] == 0:
                    return
                if entry[0] == 0xE5:
                    lfn = []
                    continue
                attributes = entry[11]
                if attributes == 0x0F:
                    lfn.append(entry)
                    continue
                if attributes & 0x08:              # volume label
                    lfn = []
                    continue
                raw11 = entry[0:11]
                if raw11 in (b'.          ', b'..         '):
                    lfn = []
                    continue
                if lfn:
                    if any(entry2[13] != _lfn_checksum(raw11) for entry2 in lfn):
                        raise VolumeError('LFN checksum mismatch')
                    name = _lfn_name(lfn)
                    lfn = []
                else:
                    name = _short_name(raw11, entry[12])
                if not name or '/' in name:
                    raise VolumeError('unexpected directory name')
                first_cluster = (_u16(entry, 20) << 16) | _u16(entry, 26)
                length = _u32(entry, 28)
                is_directory = bool(attributes & 0x10)
                row = dict(path=prefix + name, directory=is_directory, bytes=length,
                           valid_bytes=length, first_cluster=first_cluster,
                           contiguous=False)
                if len(rows) >= MAX_ENTRIES:
                    raise VolumeError('directory entry bound reached')
                rows.append(row)
                if is_directory:
                    if not 2 <= first_cluster < count + 2:
                        raise VolumeError('directory entry has an invalid cluster')
                    directory(first_cluster, prefix + name + '/', depth + 1)
            if lfn:
                raise VolumeError('dangling LFN entries')

        if not 2 <= geometry['root'] < count + 2:
            raise VolumeError('FAT32 root cluster outside the data area')
        directory(geometry['root'])
    return rows


def catalog(path, base=None):
    """Return {'volume','base','filesystem','files','capture_verified'}."""
    path = Path(path)
    if not path.is_file():
        raise VolumeError('regular extracted volume file required')
    base = detect_base(path, base)
    filesystem = detect_filesystem(path, base)
    geometry = volume_geometry(path, base)
    if filesystem == 'exfat':
        rows = _catalog_exfat(path, base)
    else:
        rows = _catalog_fat32(path, base, geometry)
    return dict(volume=str(path), base=base, filesystem=filesystem,
                files=rows, capture_verified=False,
                scope='names and sizes only; a directory entry is not a decoded image')


# ---------------------------------------------------------------------------
# Self-check
# ---------------------------------------------------------------------------

def build_selftest_fat32_volume(path, payload=b'Z63 selftest payload\n',
                                total_mib=64):
    """Write a fresh MBR/FAT32 image with /DCIM/TEST.JPG; returns the image path."""
    path = Path(path)
    total = (PART_OFFSET + total_mib * 1024 * 1024) // 512 * 512
    spc = 1
    reserved = 32
    nfats = 2
    part_sectors = total // 512 - PART_OFFSET // 512
    spf = 1
    while True:
        clusters = (part_sectors - reserved - nfats * spf) // spc
        need = ((clusters + 2) * 4 + 511) // 512
        if need <= spf:
            break
        spf = need
    clusters = (part_sectors - reserved - nfats * spf) // spc
    if clusters < 3:
        raise VolumeError('self-check image too small')
    boot = bytearray(512)
    boot[0:3] = b'\xEB\x58\x90'
    boot[3:11] = b'MSWIN4.1'
    struct.pack_into('<H', boot, 11, 512)
    boot[13] = spc
    struct.pack_into('<H', boot, 14, reserved)
    boot[16] = nfats
    struct.pack_into('<I', boot, 28, PART_OFFSET // 512)
    struct.pack_into('<I', boot, 32, part_sectors)
    struct.pack_into('<I', boot, 36, spf)
    struct.pack_into('<I', boot, 44, 2)
    struct.pack_into('<H', boot, 48, 1)
    struct.pack_into('<H', boot, 50, 6)
    boot[66] = 0x29
    struct.pack_into('<I', boot, 67, 0x5A364332)
    boot[71:82] = b'Z63SELFTEST'
    boot[82:90] = b'FAT32   '
    boot[510:512] = b'\x55\xaa'
    fsinfo = bytearray(512)
    struct.pack_into('<I', fsinfo, 0, 0x41615252)
    struct.pack_into('<I', fsinfo, 484, 0x61417272)
    struct.pack_into('<I', fsinfo, 488, clusters - 4)
    struct.pack_into('<I', fsinfo, 492, 5)
    struct.pack_into('<I', fsinfo, 508, 0xAA550000)
    fat = bytearray(spf * 512)
    struct.pack_into('<I', fat, 0, 0x0FFFFFF8)
    struct.pack_into('<I', fat, 4, 0x0FFFFFFF)
    for index in (2, 3, 4):
        struct.pack_into('<I', fat, index * 4, 0x0FFFFFFF)
    root = bytearray(512)
    root[0:11] = b'DCIM       '
    root[11] = 0x10
    struct.pack_into('<H', root, 20, 3 >> 16)
    struct.pack_into('<H', root, 26, 3 & 0xFFFF)
    struct.pack_into('<I', root, 28, 0)
    dcim = bytearray(512)
    dcim[0:11] = b'TEST    JPG'
    dcim[11] = 0x20
    struct.pack_into('<H', dcim, 26, 4)
    struct.pack_into('<I', dcim, 28, len(payload))
    mbr = bytearray(512)
    struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\x20\x21\x00', 0x0C,
                     b'\xfe\xff\xff', PART_OFFSET // 512, part_sectors)
    mbr[510:512] = b'\x55\xaa'
    with path.open('xb') as stream:
        stream.truncate(total)
        stream.write(mbr)
        base = PART_OFFSET
        stream.seek(base)
        stream.write(boot)
        stream.seek(base + 512)
        stream.write(fsinfo)
        stream.seek(base + 6 * 512)
        stream.write(boot)
        stream.seek(base + 7 * 512)
        stream.write(fsinfo)
        for index in range(nfats):
            stream.seek(base + (reserved + index * spf) * 512)
            stream.write(fat)
        heap = base + (reserved + nfats * spf) * 512
        stream.seek(heap)
        stream.write(root)
        stream.seek(heap + 512)
        stream.write(dcim)
        stream.seek(heap + 2 * 512)
        stream.write(payload)
    return path


def self_check():
    import shutil
    import tempfile
    checks = []

    def ok(name, condition):
        checks.append((name, bool(condition)))
        if not condition:
            raise VolumeError('SELF-CHECK failed: ' + name)

    with tempfile.TemporaryDirectory(prefix='z63-volume-') as tmp:
        root = Path(tmp)
        volume = build_selftest_fat32_volume(root / 'fat32-card.raw')
        result = catalog(volume)
        ok('MBR/FAT32 base auto-detected at 1 MiB', result['base'] == PART_OFFSET)
        ok('filesystem detected as FAT32', result['filesystem'] == 'fat32')
        paths = [row['path'] for row in result['files']]
        ok('directory and file catalogued: %s' % paths,
           paths == ['DCIM', 'DCIM/TEST.JPG'])
        file_row = result['files'][1]
        ok('file size and cluster reported',
           file_row['bytes'] == len(b'Z63 selftest payload\n')
           and file_row['first_cluster'] == 4 and not file_row['directory'])
        try:
            catalog(root / 'missing.raw')
        except VolumeError:
            ok('missing volume rejected', True)
        else:
            ok('missing volume rejected', False)
        broken = root / 'broken.raw'
        broken.write_bytes(b'\0' * 4096)
        try:
            catalog(broken)
        except VolumeError:
            ok('volume without MBR/FS signature rejected', True)
        else:
            ok('volume without MBR/FS signature rejected', False)
        if shutil.which('mkfs.exfat'):
            exfat = root / 'empty-exfat.raw'
            exfat.write_bytes(b'')
            with exfat.open('r+b') as stream:
                stream.truncate(64 * 1024 * 1024)
            import subprocess
            subprocess.run(['mkfs.exfat', '-L', 'Z63SELFTEST', str(exfat)],
                           check=True, capture_output=True)
            result = catalog(exfat)
            ok('empty exFAT volume catalogs as zero files', result['files'] == [])
        else:
            ok('mkfs.exfat absent: exFAT case skipped (recorded)', True)

    print('SELF-CHECK inspect_card_volume.py')
    print('volume formats: MBR/exFAT, MBR/FAT32')
    for name, passed in checks:
        print(('ok   ' if passed else 'FAIL ') + name)
    print('SELF-CHECK PASS (%d checks)' % len(checks))
    return checks


def main(argv=None):
    ap = argparse.ArgumentParser(
        prog='inspect_card_volume.py',
        description='Bounded read-only catalog of a Z 6III virtual-card exFAT or '
                    'FAT32 volume (ported from z8-qemu-main '
                    'tools/inspect_card_volume.py).')
    ap.add_argument('volume', nargs='?', type=Path, help='extracted volume or full card image')
    ap.add_argument('--base', type=int, default=None,
                    help='filesystem byte offset (default: auto-detect MBR)')
    ap.add_argument('--json', action='store_true', help='print JSON')
    ap.add_argument('--self-check', action='store_true',
                    help='build a temporary FAT32 card and verify the catalog')
    args = ap.parse_args(argv)
    try:
        if args.self_check:
            self_check()
            return 0
        if args.volume is None:
            ap.error('a volume path is required unless --self-check is used')
        result = catalog(args.volume, args.base)
        if args.json:
            print(json.dumps(result, indent=2))
        else:
            print('%s  filesystem=%s base=%d' % (result['volume'],
                                                 result['filesystem'], result['base']))
            for row in result['files']:
                print('%-40s %10d  cluster=%d%s' % (
                    row['path'] + ('/' if row['directory'] else ''), row['bytes'],
                    row['first_cluster'], '  contiguous' if row['contiguous'] else ''))
        return 0
    except (VolumeError, OSError) as exc:
        print('inspect_card_volume: %s' % exc, file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())