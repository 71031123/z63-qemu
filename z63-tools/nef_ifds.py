#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 RdWing (upstream z8-qemu-main tools/nef_ifds.py)
# Ported for the Nikon Z 6III (Z63) QEMU tree, 2026-12-03 (S12_NEF2).
"""Bounded TIFF/IFD reader and Nikon-lossless-14 bitstream guard for Z 6III NEFs.

The upstream Z8 tool hard-coded the Z8 readout (8280x5520).  A Z 6III
14-bit lossless NEF carries the sensor readout 6064x4040 (active area
6048x4032, crop offset 8,4), so that geometry is the default profile here;
the Z8 profile is kept for cross-checking upstream artefacts.

Why the guard exists (unchanged from upstream): LibRaw accepts an
uncompressed packed Bayer buffer under Nikon's lossless Compression tag when
the byte count happens to match its packed-size fallback.  A packed buffer is
not the F0 entropy-coded stream.  This module checks the F0 metadata before an
independent decoder is allowed to call a successful decode evidence of a
valid Nikon lossless bitstream.

Only little-endian ('II') NEF containers are accepted, matching the Z 6III
and Z8 firmware output.  All offsets are bounds-checked; the file is treated
as untrusted input and is never written.

Run ``python3 nef_ifds.py --self-check`` for the built-in synthetic oracle,
``python3 nef_ifds.py FILE`` to inspect a real NEF, or ``--help``.
"""
import argparse
import hashlib
import json
import shutil
import struct
import subprocess
import sys
from pathlib import Path

PROFILES = {
    'z63': {
        'name': 'Nikon Z 6III',
        'model': 'NIKON Z6_3',
        'raw': (6064, 4040),          # sensor readout in the RAW IFD
        'active': (6048, 4032),       # DCF/JPEG active area
        'crop': (8, 4),               # MakerNote CropArea left,top
        'bits': 14,
        'compression': 34713,         # TIFF Compression: Nikon NEF
        'previews': ((6048, 4032), (1620, 1080), (160, 120)),
        'fixture': (b'NZ9RAW1\0', 6048, 4032, 14, 0, 0, 16383),
    },
    'z8': {
        'name': 'Nikon Z 8',
        'model': 'NIKON Z 8',
        'raw': (8280, 5520),
        'active': (8256, 5504),
        'crop': (12, 8),
        'bits': 14,
        'compression': 34713,
        'previews': ((8256, 5504), (1620, 1080), (160, 120)),
        'fixture': (b'NZ9RAW1\0', 8256, 5504, 14, 0, 0, 16383),
    },
}
DEFAULT_PROFILE = 'z63'

# IFD tags copied into a row.  This is the upstream Z8 set; tag 330 (SubIFDs)
# and 513/514 (JPEG preview offset/length) carry the traversal and previews.
IMAGE_TAGS = (254, 256, 257, 258, 259, 262, 273, 278, 279, 330, 513, 514)
_UNIT = {1: 1, 2: 1, 3: 2, 4: 4, 5: 8, 6: 1, 7: 1, 8: 2, 9: 4, 10: 8, 11: 4, 12: 8, 13: 4}
_LINEARIZATION_MAGIC = b'F0' + struct.pack('<4H', *([2048] * 4))


class NefError(ValueError):
    """Malformed or unsupported NEF structure (bounded reader error)."""


def _u16(data, offset):
    if offset < 0 or offset + 2 > len(data):
        raise NefError('read outside NEF')
    return struct.unpack_from('<H', data, offset)[0]


def _u32(data, offset):
    if offset < 0 or offset + 4 > len(data):
        raise NefError('read outside NEF')
    return struct.unpack_from('<I', data, offset)[0]


def _entries(data, offset, limit=1024):
    """Return {tag: (kind, count, payload_start)} for one little-endian IFD."""
    if not 0 <= offset <= len(data) - 2:
        raise NefError('IFD offset outside NEF')
    n = _u16(data, offset)
    if n > limit or offset + 2 + 12 * n + 4 > len(data):
        raise NefError('IFD truncated or entry count invalid')
    rows = {}
    for i in range(n):
        at = offset + 2 + 12 * i
        tag, kind, count, pointer = struct.unpack_from('<HHII', data, at)
        unit = _UNIT.get(kind)
        if unit is None:
            raise NefError('unknown TIFF field type %d' % kind)
        if not 0 < count <= 1 << 24:
            raise NefError('TIFF field count invalid')
        start = at + 8 if unit * count <= 4 else pointer
        if start + unit * count > len(data):
            raise NefError('TIFF field payload outside NEF')
        rows[tag] = (kind, count, start)
    return rows


def image_ifds(data):
    """Walk the IFD tree and return rows with the tags the auditor needs.

    Compatible with the upstream Z8 API: each row is
    ``{'offset': int, 'tags': {tag: [int, ...]}}``.
    """
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise TypeError('bytes-like NEF expected')
    if data[:4] != b'II*\0':
        raise NefError('expected actual little-endian TIFF NEF (II*\\0)')
    seen, rows = set(), []

    def visit(offset):
        if not offset or offset in seen:
            return
        if len(seen) >= 32 or not 0 <= offset <= len(data) - 2:
            raise NefError('native IFD bound reached')
        seen.add(offset)
        n = _u16(data, offset)
        if n > 1024 or offset + 2 + 12 * n + 4 > len(data):
            raise NefError('native IFD truncated')
        tags = {}
        for i in range(n):
            at = offset + 2 + 12 * i
            tag, kind, count, pointer = struct.unpack_from('<HHII', data, at)
            if tag not in IMAGE_TAGS or kind not in (3, 4):
                continue
            unit, fmt = (2, 'H') if kind == 3 else (4, 'I')
            if not 0 < count <= 1024:
                raise NefError('native image tag count invalid')
            start = at + 8 if unit * count <= 4 else pointer
            if start + unit * count > len(data):
                raise NefError('native image tag payload outside file')
            tags[tag] = list(struct.unpack_from('<' + fmt * count, data, start))
        rows.append(dict(offset=offset, tags=tags))
        for child in tags.get(330, []):
            visit(child)
        visit(_u32(data, offset + 2 + 12 * n))

    visit(_u32(data, 4))
    return rows


def _tiff_payload(data, entry):
    kind, count, start = entry
    return bytes(data[start:start + _UNIT[kind] * count])


def nikon_makernote(data):
    """Return the Nikon MakerNote TIFF view, or None when not present.

    Result: dict(offset, length, tiff, endian, entries) where ``entries``
    keys are Nikon MakerNote tags and offsets are relative to ``tiff``.
    """
    try:
        t0 = _entries(data, _u32(data, 4))
    except NefError:
        return None
    exif = t0.get(0x8769)
    mn = None
    if exif is not None:
        exif_off = struct.unpack_from('<I', data, exif[2])[0]
        try:
            te = _entries(data, exif_off)
        except NefError:
            te = {}
        mn = te.get(0x927C)
    if mn is None:
        mn = t0.get(0x927C)
    if mn is None:
        return None
    kind, count, start = mn
    unit = _UNIT[kind]
    length = unit * count
    if start + length > len(data) or length < 10 or data[start:start + 6] != b'Nikon\0':
        return None
    tiff = start + 10
    if data[tiff:tiff + 4] not in (b'II*\0', b'MM\0*'):
        return None
    endian = '<' if data[tiff:tiff + 2] == b'II' else '>'
    if endian != '<':
        return None
    try:
        off = struct.unpack_from('<I', data, tiff + 4)[0]
        entries = _entries(data, tiff + off)
    except NefError:
        return None
    return dict(offset=start, length=length, tiff=tiff, endian=endian, entries=entries)


def _makernote_tag(data, tag):
    mn = nikon_makernote(data)
    if not mn or tag not in mn['entries']:
        return None
    kind, count, start = mn['entries'][tag]
    absolute = mn['tiff'] + start          # MakerNote fields are TIFF-relative
    return bytes(data[absolute:absolute + _UNIT[kind] * count])


def ascii_tag(data, tag):
    """Return a NUL-terminated ASCII IFD0 tag, or None."""
    try:
        t0 = _entries(data, _u32(data, 4))
    except NefError:
        return None
    if tag not in t0:
        return None
    return _tiff_payload(data, t0[tag]).split(b'\0', 1)[0].decode('ascii', 'replace')


def nef_compression(data):
    """Nikon MakerNote NEFCompression (0x0093), or None when absent.

    ExifTool values: 3 = Lossless, 13 = High Efficiency, 14 = High
    Efficiency*.  Absent on some files (e.g. TicoRAW HE samples), so the F0
    linearization check remains the authoritative lossless-14 discriminator.
    """
    raw = _makernote_tag(data, 0x0093)
    if raw is None or len(raw) < 2:
        return None
    return struct.unpack_from('<H', raw, 0)[0]


def linearization_table(data, path=None, prefer_exiftool=False):
    """Locate the Nikon NEFLinearizationTable with explicit provenance.

    Order: ExifTool (when installed and the file path is known), MakerNote
    tag 0x0096, MakerNote byte scan, then a bounded header-area scan.  The
    returned dict is ``{'value': bytes, 'source': str}`` or None.
    """
    if prefer_exiftool and path is not None and shutil.which('exiftool'):
        try:
            out = subprocess.check_output(
                ['exiftool', '-b', '-NEFLinearizationTable', str(path)],
                stderr=subprocess.DEVNULL)
        except (subprocess.CalledProcessError, OSError):
            out = b''
        if out:
            return dict(value=out, source='exiftool:NEFLinearizationTable')
    raw = _makernote_tag(data, 0x0096)
    if raw:
        return dict(value=raw, source='makernote:0x0096')
    mn = nikon_makernote(data)
    if mn:
        region = data[mn['offset']:mn['offset'] + mn['length']]
        at = region.find(_LINEARIZATION_MAGIC)
        if at >= 0:
            return dict(value=region[at:at + 2048], source='makernote:scan@+0x%x' % at)
    limit = min(len(data), 4 * 1024 * 1024)
    at = data.find(_LINEARIZATION_MAGIC, 0, limit)
    if at >= 0:
        return dict(value=bytes(data[at:at + 2048]), source='file-scan@0x%x' % at)
    return None


def require_lossless14(tags, linearization, profile=DEFAULT_PROFILE):
    """Reject anything that is not a Z 6III Nikon lossless-14 RAW IFD.

    ``tags`` is one row's tag dict from :func:`image_ifds`; ``linearization``
    is the raw NEFLinearizationTable bytes.  Raises :class:`NefError`.
    """
    if isinstance(profile, str):
        profile = PROFILES[profile]
    width, height = profile['raw']
    expected = [[width], [height], [profile['bits']], [profile['compression']]]
    got = [tags.get(k) for k in (256, 257, 258, 259)]
    if got != expected:
        raise NefError('Expected %s %dx%d %d-bit Nikon-compressed RAW IFD, got %r'
                       % (profile['name'], width, height, profile['bits'], got))
    if not linearization or not bytes(linearization).startswith(_LINEARIZATION_MAGIC):
        raise NefError('Expected F0 lossless metadata with four 2048 predictors')
    sizes = tags.get(279, [])
    packed_sizes = [((width * 7 * channels // 4 + 15) // 16 * 16) * height
                    for channels in (1, 3)]
    if len(sizes) != 1 or sizes[0] <= 4:
        raise NefError('Expected one complete Nikon lossless RAW strip')
    if sizes[0] in packed_sizes:
        raise NefError('RAW strip matches LibRaw packed-size fallback; '
                       'Nikon lossless encoding is unverified')


def jpeg_dimensions(blob):
    """Return (width, height) from a JPEG SOF marker, or None."""
    data = bytes(blob)
    if data[:2] != b'\xff\xd8':
        return None
    at, size = 2, len(data)
    while at + 4 <= size:
        if data[at] != 0xFF:
            at += 1
            continue
        while at < size and data[at] == 0xFF:
            at += 1
        if at >= size:
            break
        marker = data[at]
        at += 1
        if marker in (0xD8, 0xD9) or 0xD0 <= marker <= 0xD7:
            continue
        if at + 2 > size:
            break
        length = struct.unpack_from('>H', data, at)[0]
        if length < 2 or at + length > size:
            break
        if marker in (0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7,
                      0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF):
            if length < 7:
                return None
            height, width = struct.unpack_from('>HH', data, at + 3)
            return (width, height)
        at += length
    return None


def inspect(path, profile=DEFAULT_PROFILE):
    path = Path(path)
    data = path.read_bytes()
    prof = PROFILES[profile] if isinstance(profile, str) else profile
    rows = image_ifds(data)
    previews = []
    for row in rows:
        tags = row['tags']
        if 513 in tags and 514 in tags and len(tags[513]) == 1 and len(tags[514]) == 1:
            offset, length = tags[513][0], tags[514][0]
            if length > 0 and 0 <= offset <= len(data) - length:
                blob = data[offset:offset + length]
                previews.append(dict(offset=offset, bytes=length,
                                     size=jpeg_dimensions(blob),
                                     sha256=hashlib.sha256(blob).hexdigest()))
    raw_rows = [r for r in rows
                if r['tags'].get(254) == [0] and r['tags'].get(262) == [32803]]
    guard, guard_error = False, None
    lin = linearization_table(data, path, prefer_exiftool=True)
    if len(raw_rows) == 1 and lin:
        try:
            require_lossless14(raw_rows[0]['tags'], lin['value'], prof)
            guard = True
        except NefError as exc:
            guard_error = str(exc)
    elif len(raw_rows) != 1:
        guard_error = 'expected exactly one full-resolution CFA RAW IFD, got %d' % len(raw_rows)
    else:
        guard_error = 'NEFLinearizationTable not found'
    model = None
    try:
        t0 = _entries(data, _u32(data, 4))
        if 0x0110 in t0:
            raw = _tiff_payload(data, t0[0x0110])
            model = raw.split(b'\0', 1)[0].decode('ascii', 'replace')
    except NefError:
        pass
    return dict(
        tool='nef_ifds.py', profile=profile,
        file=str(path), bytes=len(data), sha256=hashlib.sha256(data).hexdigest(),
        model=model, ifds=rows, previews=previews,
        raw_ifd=raw_rows[0] if len(raw_rows) == 1 else None,
        linearization=dict(value_bytes=len(lin['value']),
                           first10=lin['value'][:10].hex(), source=lin['source'])
        if lin else None,
        nef_compression=nef_compression(data),
        lossless14_guard=guard, lossless14_error=guard_error)


# ---------------------------------------------------------------------------
# Self-check oracle: build a structurally valid synthetic NEF in memory.
# ---------------------------------------------------------------------------

def _fake_jpeg(width, height):
    """Minimal SOF-only JPEG skeleton (dimensions parse, content is synthetic)."""
    sof = struct.pack('>BHHB', 8, height, width, 3) + b'\x01\x11\x00\x02\x11\x01\x03\x11\x01'
    return b'\xff\xd8' + b'\xff\xe0' + struct.pack('>H', 16) + b'JFIF\0\x01\x01\0\0\x01\0\x01\0\0' \
        + b'\xff\xc0' + struct.pack('>H', len(sof) + 2) + sof + b'\xff\xd9'


class _Builder:
    def __init__(self):
        self.buf = bytearray(0x400)
        self.cursor = 0x800

    def allocate(self, data, align=2):
        self.cursor = (self.cursor + align - 1) // align * align
        end = self.cursor + len(data)
        if end > len(self.buf):
            self.buf.extend(b'\0' * (end - len(self.buf)))
        self.buf[self.cursor:end] = data
        at, self.cursor = self.cursor, end
        return at

    def ifd(self, offset, entries, next_offset=0):
        need = offset + 2 + 12 * len(entries) + 4
        if need > len(self.buf):
            self.buf.extend(b'\0' * (need - len(self.buf)))
        struct.pack_into('<H', self.buf, offset, len(entries))
        for i, (tag, kind, values) in enumerate(entries):
            at = offset + 2 + 12 * i
            if isinstance(values, bytes):
                payload, count = values, len(values)
            elif isinstance(values, int):
                fmt = 'H' if kind == 3 else 'I'
                payload, count = struct.pack('<' + fmt, values), 1
            else:
                fmt = 'H' if kind == 3 else 'I'
                payload, count = struct.pack('<' + fmt * len(values), *values), len(values)
            if len(payload) <= 4:
                field = payload + b'\0' * (4 - len(payload))
            else:
                field = struct.pack('<I', self.allocate(payload))
            struct.pack_into('<HHI4s', self.buf, at, tag, kind, count, field)
        struct.pack_into('<I', self.buf, offset + 2 + 12 * len(entries), next_offset)


def _nikon_makernote(linearization):
    tiff = bytearray(b'II*\0' + struct.pack('<I', 8))
    table_at = 8 + 2 + 2 * 12 + 4
    tiff += struct.pack('<H', 2)
    tiff += struct.pack('<HHI4s', 0x0093, 3, 1, struct.pack('<H', 3) + b'\0\0')
    tiff += struct.pack('<HHI4s', 0x0096, 7, len(linearization),
                        struct.pack('<I', table_at) if linearization else b'\0\0\0\0')
    tiff += b'\0' * 4
    tiff += linearization
    return b'Nikon\0' + b'\x02\x11' + b'\0\0' + bytes(tiff)


def build_selftest_nef(profile=DEFAULT_PROFILE, linearization=None,
                       width=None, height=None, strip_size=None,
                       big_endian=False):
    """Build a synthetic NEF exercising the parser and the lossless-14 guard."""
    prof = PROFILES[profile] if isinstance(profile, str) else profile
    width = prof['raw'][0] if width is None else width
    height = prof['raw'][1] if height is None else height
    lin = (_LINEARIZATION_MAGIC + b'\x00\x08' * 8) if linearization is None else linearization
    b = _Builder()
    images = []
    for width_, height_ in prof['previews']:
        blob = _fake_jpeg(width_, height_)
        images.append((width_, height_, b.allocate(blob, 1), blob))
    strip = b'\x11' * 64
    strip_at = b.allocate(strip, 1)
    makernote = _nikon_makernote(lin)
    b.allocate(makernote, 1)
    ifd0, exif, raw = 0x40, 0x100, 0x180
    preview_ifds = [0x280 + 0x100 * i for i in range(len(images))]
    b.ifd(raw, [
        (254, 4, [0]), (256, 4, width), (257, 4, height),
        (258, 3, [prof['bits']]), (259, 3, [prof['compression']]),
        (262, 3, [32803]), (273, 4, [strip_at]), (277, 3, [1]),
        (278, 4, height), (279, 4, strip_size if strip_size is not None else len(strip)),
    ])
    for off, (width_, height_, image_at, image) in zip(preview_ifds, images):
        b.ifd(off, [
            (254, 4, [1]), (256, 4, width_), (257, 4, height_),
            (258, 3, [8, 8, 8]), (259, 3, [6]), (262, 3, [6]),
            (273, 4, [image_at]), (277, 3, [3]), (278, 4, height_),
            (279, 4, len(image)), (513, 4, [image_at]), (514, 4, len(image)),
        ])
    b.ifd(exif, [(0x927C, 7, makernote), (0x9003, 2, b'2026:12:03 00:00:00\0')])
    b.ifd(ifd0, [
        (0x010F, 2, b'NIKON CORPORATION\0'), (0x0110, 2, (prof['model'] + '\0').encode()),
        (0x0112, 3, 1), (0x0131, 2, b'nef_ifds-selftest\0'),
        (0x014A, 4, [raw] + preview_ifds), (0x8769, 4, [exif]),
    ])
    data = bytearray(b.buf)
    data[0:8] = b'II*\0' + struct.pack('<I', ifd0)
    if big_endian:
        data[0:4] = b'MM\0*'
    return bytes(data)


def self_check():
    prof = PROFILES[DEFAULT_PROFILE]
    checks = []

    def ok(name, condition):
        checks.append((name, bool(condition)))
        if not condition:
            raise AssertionError(name)

    data = build_selftest_nef()
    rows = image_ifds(data)
    raw = [r for r in rows if r['tags'].get(254) == [0]][0]
    ok('synthetic NEF parses with %d IFDs' % len(rows), len(rows) >= 3)
    ok('RAW IFD is %dx%d %d-bit compression %d' % (
        prof['raw'][0], prof['raw'][1], prof['bits'], prof['compression']),
        raw['tags'][256] == [prof['raw'][0]]
        and raw['tags'][257] == [prof['raw'][1]]
        and raw['tags'][258] == [prof['bits']]
        and raw['tags'][259] == [prof['compression']])
    lin = linearization_table(data, prefer_exiftool=False)
    ok('linearization found from MakerNote 0x0096', lin and lin['source'] == 'makernote:0x0096')
    require_lossless14(raw['tags'], lin['value'])
    ok('Z 6III lossless-14 guard accepts F0 metadata', True)
    for label, kwargs, needle in (
        ('wrong geometry', dict(width=profile_width('z8')), '6064x4040'),
        ('missing linearization', dict(linearization=b''), 'F0 lossless'),
        ('packed-size fallback strip',
         dict(strip_size=((prof['raw'][0] * 7 + 3) // 4 + 15) // 16 * 16 * prof['raw'][1]),
         'packed-size fallback'),
    ):
        try:
            rows = image_ifds(build_selftest_nef(**kwargs))
            row = [r for r in rows if r['tags'].get(254) == [0]][0]
            lin2 = linearization_table(build_selftest_nef(**kwargs), prefer_exiftool=False)
            require_lossless14(row['tags'], lin2['value'] if lin2 else b'')
        except NefError as exc:
            ok(label + ' rejected', needle in str(exc))
        else:
            ok(label + ' rejected', False)
    try:
        image_ifds(build_selftest_nef(big_endian=True))
    except NefError as exc:
        ok('big-endian NEF rejected', 'little-endian' in str(exc))
    else:
        ok('big-endian NEF rejected', False)
    truncated = build_selftest_nef()[:0x50]
    try:
        image_ifds(truncated)
    except NefError:
        ok('truncated NEF rejected', True)
    else:
        ok('truncated NEF rejected', False)
    # Cycle / repeat offset must terminate rather than loop forever.
    cyclic = bytearray(build_selftest_nef())
    field = 0x40 + 2 + 12 * 4 + 8          # IFD0 tag 0x014A payload pointer
    array_at = struct.unpack_from('<I', cyclic, field)[0]
    struct.pack_into('<I', cyclic, array_at, 0x40)  # SubIFD[0] -> IFD0
    try:
        image_ifds(bytes(cyclic))
        ok('self-referential IFD terminates', True)
    except NefError:
        ok('self-referential IFD terminates', True)
    print('SELF-CHECK nef_ifds.py')
    print('profile %s raw=%dx%d active=%dx%d bits=%d' % (
        DEFAULT_PROFILE, prof['raw'][0], prof['raw'][1],
        prof['active'][0], prof['active'][1], prof['bits']))
    for name, passed in checks:
        print(('ok   ' if passed else 'FAIL ') + name)
    print('SELF-CHECK PASS (%d checks)' % len(checks))
    return checks


def profile_width(name):
    return PROFILES[name]['raw'][0]


def main(argv=None):
    ap = argparse.ArgumentParser(
        prog='nef_ifds.py',
        description='Z 6III NEF TIFF/IFD reader and Nikon lossless-14 guard '
                    '(ported from z8-qemu-main tools/nef_ifds.py).')
    ap.add_argument('file', nargs='?', help='NEF/TIFF file to inspect')
    ap.add_argument('--profile', choices=sorted(PROFILES), default=DEFAULT_PROFILE,
                    help='expected camera geometry (default: %(default)s)')
    ap.add_argument('--json', action='store_true', help='print the inspection as JSON')
    ap.add_argument('--self-check', action='store_true',
                    help='run the built-in synthetic NEF oracle and exit')
    args = ap.parse_args(argv)
    try:
        if args.self_check:
            self_check()
            return 0
        if not args.file:
            ap.error('a NEF file is required unless --self-check is used')
        result = inspect(args.file, args.profile)
        if args.json:
            print(json.dumps(result, indent=2))
        else:
            print('%s  %d bytes  sha256=%s' % (result['file'], result['bytes'],
                                               result['sha256'][:16]))
            print('model=%s ifds=%d previews=%s' % (
                result['model'], len(result['ifds']),
                [p['size'] for p in result['previews']]))
            print('linearization=%s compression=%s' % (
                result['linearization'], result['nef_compression']))
            print('lossless14_guard=%s%s' % (
                result['lossless14_guard'],
                '' if result['lossless14_guard'] else ': ' + str(result['lossless14_error'])))
        return 0 if result['lossless14_guard'] else 1
    except (NefError, OSError) as exc:
        print('nef_ifds: %s' % exc, file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())