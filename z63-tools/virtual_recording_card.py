#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 RdWing (upstream z8-qemu-main tools/virtual_recording_card.py)
# Ported for the Nikon Z 6III (Z63) QEMU tree, 2026-12-03 (S12_NEF2).
"""Create fresh Z 6III CFexpress virtual cards and audit them after a run.

Filesystems
-----------
* exFAT : generated with Linux exfatprogs (``mkfs.exfat`` / ``fsck.exfat``),
          placed in an MBR partition starting at byte 1,048,576.
* FAT32 : generated in Python with the same MBR offset and the geometry the
          tree's ``tools/mkfat32_card.py`` already uses (LBA 2048, 4 KiB
          clusters, 32 reserved sectors, 2 FATs).  No dosfstools needed.
* blank : 128 MiB sparse file, deliberately unformatted (negative control).

The camera files, firmware and filesystem implementation are never copied.
Only a newly created regular ``*.raw`` image in an existing directory is
written.  Boot-region field/checksum reference:
https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification

After QEMU stops, ``--audit-card`` extracts the partition into a fresh sparse
file, runs the matching read-only check (fsck.exfat / fsck.vfat, or a built-in
FAT32 geometry check when dosfstools is absent), and records that filesystem
integrity is not capture or codec correctness.

Run ``--self-check`` for a full create+audit cycle, or ``--help``.
"""
import argparse
import errno
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

PART_OFFSET = 1024 * 1024
PART_LBA = PART_OFFSET // 512
SECTOR = 512
LABEL = 'Z63QEMU'
DEFAULT_MIB = dict(blank=128, exfat=8192, fat32=8192)
FAT32_SPC = 8
FAT32_RESERVED = 32
FAT32_NFATS = 2


class CardError(RuntimeError):
    pass


def extents(stream, length):
    """Yield allocated (start, end) byte ranges of a sparse file."""
    position = 0
    while position < length:
        try:
            start = os.lseek(stream.fileno(), position, os.SEEK_DATA)
        except OSError as exc:
            if exc.errno == errno.ENXIO:
                return
            raise
        end = min(length, os.lseek(stream.fileno(), start, os.SEEK_HOLE))
        yield start, end
        position = end


def _tool(name, hint):
    path = shutil.which(name)
    if not path:
        raise CardError('%s not found (%s)' % (name, hint))
    return path


def _require_linux():
    if os.name == 'nt':
        raise CardError('run this tool inside WSL or Linux; Windows cannot create '
                        'a Linux-formatted virtual card')


def _new_sparse(path, size):
    path = Path(path)
    if path.exists():
        raise CardError('refusing to overwrite existing image: %s' % path)
    with path.open('xb') as stream:
        stream.truncate(size)


def _format_exfat(path, total):
    partition = path.with_name(path.stem + '-initial-volume.raw')
    if partition.exists():
        raise CardError('stale partition image exists: %s' % partition)
    offset = PART_OFFSET
    length = total - offset
    _new_sparse(partition, length)
    mkfs = _tool('mkfs.exfat', 'apt install exfatprogs')
    command = [mkfs, '-L', LABEL, '-c', '128K', str(partition)]
    formatted = subprocess.run(command, check=True, text=True, capture_output=True)
    with partition.open('r+b') as stream:
        for boot_start in (0, 12 * SECTOR):
            stream.seek(boot_start)
            region = bytearray(stream.read(11 * SECTOR))
            if region[3:11] != b'EXFAT   ' or region[108] != 9:
                raise CardError('512-byte exFAT boot region expected')
            struct.pack_into('<Q', region, 64, offset // SECTOR)
            checksum = 0
            for index, value in enumerate(region):
                if index not in (106, 107, 112):
                    checksum = (((checksum >> 1) | ((checksum & 1) << 31)) + value) & 0xFFFFFFFF
            stream.seek(boot_start)
            stream.write(region)
            stream.write(struct.pack('<I', checksum) * 128)
    checked = _check_volume(partition, 'exfat')
    if checked['exit'] != 0:
        raise CardError('fresh exFAT volume failed fsck: %s' % checked['output'])
    mbr = bytearray(SECTOR)
    struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\x20\x21\x00', 7,
                     b'\xfe\xff\xff', offset // SECTOR, length // SECTOR)
    mbr[510:] = b'\x55\xaa'
    copied = []
    with partition.open('rb') as source, path.open('r+b') as target:
        target.write(mbr)
        for start, end in extents(source, length):
            digest = hashlib.sha256()
            position = start
            while position < end:
                source.seek(position)
                data = source.read(min(1024 * 1024, end - position))
                target.seek(offset + position)
                target.write(data)
                digest.update(data)
                position += len(data)
            copied.append(dict(start=start, end=end, sha256=digest.hexdigest()))
        target.flush()
        for part in copied:
            target.seek(offset + part['start'])
            digest = hashlib.sha256()
            left = part['end'] - part['start']
            while left:
                data = target.read(min(left, 1024 * 1024))
                digest.update(data)
                left -= len(data)
            if digest.hexdigest() != part['sha256']:
                raise CardError('partition copy mismatch')
    return dict(partition_offset=offset, partition_bytes=length,
                format_command=command, format_output=formatted.stdout + formatted.stderr,
                fsck_output=checked['output'],
                initial_allocated_partition_extents=copied,
                mbr_sha256=hashlib.sha256(mbr).hexdigest(), initial_volume=str(partition))


def _fat32_geometry(total):
    part_sectors = total // SECTOR - PART_LBA
    if part_sectors <= 0:
        raise CardError('image too small for the MBR partition')
    spf = 1
    while True:
        clusters = (part_sectors - FAT32_RESERVED - FAT32_NFATS * spf) // FAT32_SPC
        need = ((clusters + 2) * 4 + SECTOR - 1) // SECTOR
        if need <= spf:
            break
        spf = need
    clusters = (part_sectors - FAT32_RESERVED - FAT32_NFATS * spf) // FAT32_SPC
    if not 65525 <= clusters <= 0x0FFFFFEE:
        raise CardError('capacity cannot form a legal FAT32 data-cluster count: %d'
                        % clusters)
    return part_sectors, spf, clusters


def _format_fat32(path, total):
    offset = PART_OFFSET
    part_sectors, spf, clusters = _fat32_geometry(total)
    boot = bytearray(SECTOR)
    boot[0:3] = b'\xEB\x58\x90'
    boot[3:11] = b'MSWIN4.1'
    struct.pack_into('<H', boot, 11, SECTOR)
    boot[13] = FAT32_SPC
    struct.pack_into('<H', boot, 14, FAT32_RESERVED)
    boot[16] = FAT32_NFATS
    struct.pack_into('<H', boot, 17, 0)
    struct.pack_into('<H', boot, 19, 0)
    boot[21] = 0xF8
    struct.pack_into('<H', boot, 22, 0)
    struct.pack_into('<H', boot, 24, 32)
    struct.pack_into('<H', boot, 26, 64)
    struct.pack_into('<I', boot, 28, PART_LBA)
    struct.pack_into('<I', boot, 32, part_sectors)
    struct.pack_into('<I', boot, 36, spf)
    struct.pack_into('<H', boot, 40, 0)
    struct.pack_into('<H', boot, 42, 0)
    struct.pack_into('<I', boot, 44, 2)
    struct.pack_into('<H', boot, 48, 1)
    struct.pack_into('<H', boot, 50, 6)
    boot[64] = 0x80
    boot[66] = 0x29
    struct.pack_into('<I', boot, 67, 0x5A364332)
    boot[71:82] = LABEL.ljust(11).encode('ascii')[:11]
    boot[82:90] = b'FAT32   '
    boot[510] = 0x55
    boot[511] = 0xAA
    fsinfo = bytearray(SECTOR)
    struct.pack_into('<I', fsinfo, 0, 0x41615252)
    struct.pack_into('<I', fsinfo, 484, 0x61417272)
    struct.pack_into('<I', fsinfo, 488, clusters - 1)
    struct.pack_into('<I', fsinfo, 492, 3)
    struct.pack_into('<I', fsinfo, 508, 0xAA550000)
    fat = bytearray(spf * SECTOR)
    struct.pack_into('<I', fat, 0, 0x0FFFFFF8)
    struct.pack_into('<I', fat, 4, 0x0FFFFFFF)
    struct.pack_into('<I', fat, 8, 0x0FFFFFFF)
    mbr = bytearray(SECTOR)
    struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\x20\x21\x00', 0x0C,
                     b'\xfe\xff\xff', PART_LBA, part_sectors)
    mbr[510:] = b'\x55\xaa'
    with path.open('r+b') as stream:
        stream.write(mbr)
        stream.seek(offset)
        stream.write(boot)
        stream.seek(offset + SECTOR)
        stream.write(fsinfo)
        stream.seek(offset + 6 * SECTOR)
        stream.write(boot)
        stream.seek(offset + 7 * SECTOR)
        stream.write(fsinfo)
        for index in range(FAT32_NFATS):
            stream.seek(offset + (FAT32_RESERVED + index * spf) * SECTOR)
            stream.write(fat)
        stream.flush()
    checked = _check_volume(path, 'fat32', base=offset)
    if checked['exit'] != 0:
        raise CardError('fresh FAT32 volume failed check: %s' % checked['output'])
    return dict(partition_offset=offset, partition_bytes=part_sectors * SECTOR,
                format_command=['builtin:fat32', 'spc=%d' % FAT32_SPC,
                                'spf=%d' % spf, 'clusters=%d' % clusters],
                format_output='wrote MBR type 0x0C at LBA %d\n' % PART_LBA,
                fsck_output=checked['output'],
                mbr_sha256=hashlib.sha256(mbr).hexdigest(),
                initial_volume=None, initial_allocated_partition_extents=[])


def _check_fat32_builtin(path, base):
    path = Path(path)
    size = path.stat().st_size
    with path.open('rb') as stream:
        stream.seek(base)
        boot = stream.read(SECTOR)
        if len(boot) != SECTOR or boot[510:512] != b'\x55\xaa':
            return dict(tool='builtin-fat32', exit=1, output='missing FAT32 boot signature')
        bps = struct.unpack_from('<H', boot, 11)[0]
        spc = boot[13]
        reserved = struct.unpack_from('<H', boot, 14)[0]
        nfats = boot[16]
        root_entries = struct.unpack_from('<H', boot, 17)[0]
        total = struct.unpack_from('<I', boot, 32)[0] or struct.unpack_from('<H', boot, 19)[0]
        fatsz = struct.unpack_from('<I', boot, 36)[0] or struct.unpack_from('<H', boot, 22)[0]
        root_cluster = struct.unpack_from('<I', boot, 44)[0]
        if bps not in (512, 1024, 2048, 4096) or not spc or not nfats or not total:
            return dict(tool='builtin-fat32', exit=1, output='invalid FAT32 BPB fields')
        if root_entries != 0 or not fatsz:
            return dict(tool='builtin-fat32', exit=1, output='not a FAT32 BPB (FAT12/16 not supported)')
        data_start = reserved + nfats * fatsz
        clusters = (total - data_start) // spc
        if clusters < 1 or data_start * bps + clusters * spc * bps > size - base:
            return dict(tool='builtin-fat32', exit=1, output='inconsistent FAT32 geometry')
        stream.seek(base + reserved * bps)
        fat0 = stream.read(12)
        if len(fat0) != 12:
            return dict(tool='builtin-fat32', exit=1, output='short FAT read')
        values = struct.unpack('<III', fat0)
        if values[0] & 0x0FFFFFF8 != 0x0FFFFFF8 or values[1] & 0x0FFFFFFF != 0x0FFFFFFF:
            return dict(tool='builtin-fat32', exit=1, output='invalid FAT reserved entries')
        if not 2 <= root_cluster < clusters + 2:
            return dict(tool='builtin-fat32', exit=1, output='root cluster outside data area')
        root_value = None
        if root_cluster < clusters + 2:
            stream.seek(base + reserved * bps + root_cluster * 4)
            raw = stream.read(4)
            if len(raw) == 4:
                root_value = struct.unpack('<I', raw)[0] & 0x0FFFFFFF
        if root_value is None or not (root_value >= 0x0FFFFFF8
                                     or 2 <= root_value < clusters + 2):
            return dict(tool='builtin-fat32', exit=1,
                        output='root cluster chain is not allocated')
        # FSInfo signatures and backup boot sector
        stream.seek(base + SECTOR)
        info = stream.read(SECTOR)
        if len(info) != SECTOR or struct.unpack_from('<I', info, 0)[0] != 0x41615252 \
                or struct.unpack_from('<I', info, 484)[0] != 0x61417272:
            return dict(tool='builtin-fat32', exit=1, output='invalid FAT32 FSInfo')
        stream.seek(base + 6 * SECTOR)
        backup = stream.read(SECTOR)
        if len(backup) != SECTOR or backup[82:90] != b'FAT32   ':
            return dict(tool='builtin-fat32', exit=1, output='missing FAT32 backup boot sector')
    return dict(tool='builtin-fat32', exit=0,
                output='builtin FAT32 geometry OK: %d clusters, %d FATs, root chain value 0x%x'
                       % (clusters, nfats, root_value))


def _check_volume(path, filesystem, base=0):
    """Run the matching read-only fsck (or the built-in FAT32 geometry check)."""
    if filesystem == 'exfat':
        tool = _tool('fsck.exfat', 'apt install exfatprogs')
        result = subprocess.run([tool, '-n', str(path)], text=True, capture_output=True)
        return dict(tool='fsck.exfat', exit=result.returncode,
                    output=(result.stdout or '') + (result.stderr or ''))
    if filesystem == 'fat32':
        if base == 0 and shutil.which('fsck.vfat'):
            result = subprocess.run([shutil.which('fsck.vfat'), '-n', str(path)],
                                    text=True, capture_output=True)
            return dict(tool='fsck.vfat', exit=result.returncode,
                        output=(result.stdout or '') + (result.stderr or ''))
        return _check_fat32_builtin(path, base)
    raise CardError('unsupported filesystem: %s' % filesystem)


def create(path, filesystem='exfat', size_mib=None):
    _require_linux()
    path = Path(path).resolve()
    if path.suffix != '.raw' or not path.parent.is_dir():
        raise CardError('a fresh regular .raw file in an existing run directory is required')
    if filesystem not in ('blank', 'exfat', 'fat32'):
        raise CardError('unsupported card fixture: %s' % filesystem)
    size = (size_mib or DEFAULT_MIB[filesystem]) * 1024 * 1024
    if size % SECTOR or size <= PART_OFFSET:
        raise CardError('image size must be a sector multiple above 1 MiB')
    if path.exists():
        raise CardError('refusing to overwrite existing image: %s' % path)
    _new_sparse(path, size)
    result = dict(path=str(path), bytes=size, format='raw', filesystem=filesystem,
                  label=LABEL, initially_blank=filesystem == 'blank',
                  camera_files_supplied=False,
                  physical_card_identity_verified=False,
                  source_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest())
    if filesystem == 'exfat':
        result.update(_format_exfat(path, size))
    elif filesystem == 'fat32':
        result.update(_format_fat32(path, size))
    result['allocated_bytes'] = path.stat().st_blocks * 512
    result['sparse_zero_holes'] = result['allocated_bytes'] < size
    path.with_suffix('.initial.json').write_text(json.dumps(result, indent=2) + '\n')
    return result


def audit(path):
    """Extract the card's partition into a fresh sparse file and check it read-only."""
    _require_linux()
    path = Path(path).resolve()
    if not path.is_file():
        raise CardError('existing regular card image required: %s' % path)
    before = path.stat()
    with path.open('rb') as source:
        mbr = source.read(SECTOR)
        if len(mbr) != SECTOR or mbr[510:] != b'\x55\xaa':
            raise CardError('expected generated MBR card image')
        part_type = mbr[450]
        start, sectors = struct.unpack_from('<II', mbr, 454)
        if part_type == 0x07:
            filesystem = 'exfat'
        elif part_type in (0x0B, 0x0C):
            filesystem = 'fat32'
        else:
            raise CardError('expected exFAT (0x07) or FAT32 (0x0B/0x0C) MBR partition, '
                            'got type 0x%02x' % part_type)
        offset, length = start * SECTOR, sectors * SECTOR
        if offset < SECTOR or not length or offset + length > before.st_size:
            raise CardError('invalid partition bounds')
    output = path.with_name(path.stem + '-after-volume.raw')
    if output.exists():
        raise CardError('stale after-volume image exists: %s' % output)
    _new_sparse(output, length)
    with path.open('rb') as source, output.open('r+b') as target:
        for first, last in extents(source, before.st_size):
            first, last = max(first, offset), min(last, offset + length)
            while first < last:
                source.seek(first)
                data = source.read(min(last - first, 1024 * 1024))
                target.seek(first - offset)
                target.write(data)
                first += len(data)
    checked = _check_volume(output, filesystem)
    after = path.stat()
    counts = re.search(r'directories (\d+), files (\d+)', checked['output'])
    result = dict(source_card=str(path), derived_volume=str(output),
                  filesystem=filesystem, fsck_tool=checked['tool'],
                  fsck_exit=checked['exit'], fsck_output=checked['output'],
                  source_unchanged=(before.st_size, before.st_mtime_ns)
                  == (after.st_size, after.st_mtime_ns),
                  directories=int(counts.group(1)) if counts else None,
                  files=int(counts.group(2)) if counts else None,
                  capture_verified=False, codec_verified=False,
                  scope='filesystem integrity only; not capture or codec correctness',
                  auditor_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest())
    path.with_suffix('.audit.json').write_text(json.dumps(result, indent=2) + '\n')
    return result


# ---------------------------------------------------------------------------
# Self-check
# ---------------------------------------------------------------------------

def self_check():
    checks = []

    def ok(name, condition):
        checks.append((name, bool(condition)))
        if not condition:
            raise CardError('SELF-CHECK failed: ' + name)

    deps = dict(mkfs_exfat=bool(shutil.which('mkfs.exfat')),
                fsck_exfat=bool(shutil.which('fsck.exfat')),
                fsck_vfat=bool(shutil.which('fsck.vfat')))
    with tempfile.TemporaryDirectory(prefix='z63-card-') as tmp:
        root = Path(tmp)
        blank = root / 'blank.raw'
        create(blank, 'blank', size_mib=2)
        ok('blank 2 MiB sparse image created', blank.stat().st_size == 2 * 1024 * 1024)
        try:
            audit(blank)
        except CardError as exc:
            ok('unformatted blank card rejected by audit: ' + str(exc)[:40], True)
        else:
            ok('unformatted blank card rejected by audit', False)

        fat = root / 'fat32.raw'
        created = create(fat, 'fat32', size_mib=512)
        ok('FAT32 MBR partition at 1 MiB',
           created['partition_offset'] == PART_OFFSET)
        with fat.open('rb') as stream:
            mbr = stream.read(SECTOR)
        ok('FAT32 MBR type 0x0C',
           mbr[450] == 0x0C and struct.unpack_from('<I', mbr, 454)[0] == PART_LBA)
        audited = audit(fat)
        ok('FAT32 card passes read-only check (%s exit %d)'
           % (audited['fsck_tool'], audited['fsck_exit']), audited['fsck_exit'] == 0)
        ok('FAT32 audit extracts the partition', Path(audited['derived_volume']).stat().st_size
           == created['partition_bytes'])

        if deps['mkfs_exfat'] and deps['fsck_exfat']:
            exfat = root / 'exfat.raw'
            created = create(exfat, 'exfat', size_mib=512)
            with exfat.open('rb') as stream:
                mbr = stream.read(SECTOR)
            ok('exFAT MBR type 0x07',
               mbr[450] == 0x07 and struct.unpack_from('<I', mbr, 454)[0] == PART_LBA)
            audited = audit(exfat)
            ok('exFAT card passes fsck.exfat (exit %d)' % audited['fsck_exit'],
               audited['fsck_exit'] == 0)
        else:
            ok('exFAT tools absent: create/audit case skipped (recorded)', True)

        bad = root / 'bad.raw'
        bad.write_bytes(b'\0' * 4096)
        try:
            audit(bad)
        except CardError:
            ok('card image without MBR rejected', True)
        else:
            ok('card image without MBR rejected', False)

    print('SELF-CHECK virtual_recording_card.py')
    print('dependencies %s' % json.dumps(deps, sort_keys=True))
    for name, passed in checks:
        print(('ok   ' if passed else 'FAIL ') + name)
    print('SELF-CHECK PASS (%d checks)' % len(checks))
    return checks


def main(argv=None):
    ap = argparse.ArgumentParser(
        prog='virtual_recording_card.py',
        description='Create fresh Z 6III exFAT/FAT32 virtual CFexpress cards and '
                    'audit them after a run (ported from z8-qemu-main '
                    'tools/virtual_recording_card.py).')
    ap.add_argument('--output', type=Path,
                    help='fresh card image to create (e.g. run/capture-card.raw)')
    ap.add_argument('--filesystem', choices=('blank', 'exfat', 'fat32'),
                    default='exfat', help='card fixture (default: %(default)s)')
    ap.add_argument('--size-mib', type=int,
                    help='image size in MiB (default: 128 blank / 8192 formatted)')
    ap.add_argument('--audit-card', type=Path, metavar='CARD',
                    help='extract and read-only check an existing card image')
    ap.add_argument('--json', action='store_true', help='print the full JSON result')
    ap.add_argument('--self-check', action='store_true',
                    help='create/audit temporary cards and exit')
    args = ap.parse_args(argv)
    try:
        if args.self_check:
            self_check()
            return 0
        if bool(args.output) == bool(args.audit_card):
            ap.error('use exactly one of --output (create) or --audit-card (audit)')
        if args.output:
            result = create(args.output, args.filesystem, args.size_mib)
        else:
            result = audit(args.audit_card)
        if args.json:
            print(json.dumps(result, indent=2))
        else:
            print(json.dumps({k: result[k] for k in result
                              if k not in ('format_output', 'fsck_output',
                                           'initial_allocated_partition_extents')},
                             indent=2))
        return 0 if result.get('fsck_exit', 0) == 0 else 1
    except (CardError, OSError, subprocess.CalledProcessError) as exc:
        print('virtual_recording_card: %s' % exc, file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())