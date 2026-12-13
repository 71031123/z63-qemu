#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 RdWing (upstream z8-qemu-main tools/audit_nef.py)
# Ported for the Nikon Z 6III (Z63) QEMU tree, 2026-12-03 (S12_NEF2).
"""Independent Z 6III NEF audit: structure, previews, guard and sample comparison.

Read-only with respect to camera files.  The audit consumes one stopped-run
directory produced by the capture harness, a firmware image, and (for pixel
evidence) the synthetic sensor input supplied to that run.  It never builds a
camera file, never substitutes data, and never treats a successful LibRaw
decode alone as proof of a Nikon lossless bitstream: nef_ifds rejects the
packed-size fallback first.

Z 6III expectations (defaults, from the C 2.00 firmware and a camera NEF):
  * RAW IFD 6064x4040, 14-bit, Compression 34713 (Nikon NEF)
  * lossless F0 linearization table with four 2048 predictors
  * JPEG previews 6048x4032, 1620x1080 and 160x120
  * active area 6048x4032 with crop origin (8,4)

Structural-only mode (``--structural-only``) checks the file without decoder,
sample comparison or producer snapshot; the JSON verdict says so explicitly.
Decode mode requires rawpy+NumPy.  ``--self-check`` exercises both paths with a
synthetic NEF and a fake decoder mapping, and reports optional dependencies.

Exit codes: 0 audit PASS, 1 audit FAIL, 2 usage error.
"""
import argparse
import hashlib
import importlib.util
import io
import json
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
import nef_ifds

DEFAULT_RUN_NEF = 'DSC_0001.NEF'
PRODUCERS = ('engine1540-raw-side-target.bin', 'engine151-raw-side-target.bin')
SCOPE = ('Firmware-written Z 6III NEF with F0 lossless entropy coding. Synthetic '
         'pixels are compared to the supplied input and guest producer. Physical '
         'codec, ISP and image quality remain unmodeled.')


class AuditError(RuntimeError):
    pass


def sha256_file(path):
    digest = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def _require(condition, message):
    if not condition:
        raise AuditError(message)


def _parse_size(text):
    try:
        width, height = (int(v) for v in text.lower().split('x', 1))
    except (ValueError, AttributeError):
        raise argparse.ArgumentTypeError('expected WIDTHxHEIGHT, e.g. 6048x4032')
    if width <= 0 or height <= 0:
        raise argparse.ArgumentTypeError('preview dimensions must be positive')
    return (width, height)


def _module(name):
    return importlib.util.find_spec(name) is not None


def sample_coordinates(raw_width, raw_height, sensor_width, sensor_height):
    """Return (sx, sy) mapping RAW readout samples into the active sensor area.

    This is the upstream Z8 sampling model, re-parameterised for 6064x4040
    and 6048x4032.  It ignores the optical-black border: the synthetic sensor
    input describes only the active area.
    """
    import numpy as np
    if raw_width % 2 or raw_height % 2 or sensor_width % 2 or sensor_height % 2:
        raise AuditError('odd readout dimensions are not supported')
    x = np.arange(raw_width, dtype=np.int64)
    sx = (x // 2 * (sensor_width // 2) // (raw_width // 2)) * 2 + (x & 1)
    y = np.arange(raw_height, dtype=np.int64)
    sy = (y // 2 * (sensor_height // 2) // (raw_height // 2)) * 2 + (y & 1)
    return sx, sy


def sample_mismatches(decoded, source, raw_width, raw_height,
                      sensor_width, sensor_height):
    """Count decoded RAW samples that differ from the synthetic sensor input."""
    import numpy as np
    sx, sy = sample_coordinates(raw_width, raw_height, sensor_width, sensor_height)
    total = 0
    for y in range(raw_height):
        total += int(np.count_nonzero(decoded[y] != source[sy[y], sx]))
    return total


def producer_mismatches(decoded, producer, raw_width, height, bits):
    """Compare decoded rows with the guest RAW producer snapshot (packed 14-bit)."""
    import numpy as np
    stride = ((raw_width * bits + 7) // 8 + 15) // 16 * 16
    expected = stride * height
    actual_size = Path(producer).stat().st_size
    _require(actual_size == expected,
             'producer snapshot is %d bytes, expected %d (stride %d x %d)'
             % (actual_size, expected, stride, height))
    actual = np.memmap(producer, dtype=np.uint8, mode='r', shape=(height, stride))
    packets = 7 * 8 // bits
    row_bytes = raw_width * bits // 8
    if row_bytes % 7:
        raise AuditError('producer row is not a whole 7-byte lossless packet group')
    total = 0
    for y in range(height):
        groups = actual[y, :row_bytes].reshape(-1, 7).astype(np.uint64)
        words = np.zeros(groups.shape[0], dtype=np.uint64)
        for byte in range(7):
            words |= groups[:, byte] << (8 * byte)
        pixels = np.stack(
            [(words >> (bits * k)) & ((1 << bits) - 1) for k in range(packets)],
            axis=1).reshape(-1)
        total += int(np.count_nonzero(decoded[y] != pixels))
    return total, expected


def _preview_rows(ifds, data):
    rows = []
    for row in ifds:
        tags = row['tags']
        if len(tags.get(513, [])) == 1 and len(tags.get(514, [])) == 1:
            offset, length = tags[513][0], tags[514][0]
            if not length or offset < 0 or offset + length > len(data):
                raise AuditError('preview span outside NEF')
            blob = data[offset:offset + length]
            size = nef_ifds.jpeg_dimensions(blob)
            decodable = None
            try:
                from PIL import Image
                with Image.open(io.BytesIO(blob)) as image:
                    image.load()
                    decodable = list(image.size)
            except Exception as exc:                # Pillow optional
                decodable = False
                decode_error = '%s: %s' % (type(exc).__name__, exc)
            else:
                decode_error = None
            rows.append(dict(offset=offset, bytes=length, size=size,
                             sha256=hashlib.sha256(blob).hexdigest(),
                             pillow_decoded=decodable,
                             pillow_error=decode_error))
    return rows


def audit(output, firmware, raw=None, nef=None, adobe_dng=None,
          profile=nef_ifds.DEFAULT_PROFILE, expect_preview=None,
          expect_model=None, expect_firmware_sha256=None, producer=None,
          require_producer=False, require_decoder=False,
          require_preview_decode=False, require_receipt=False,
          require_result=False, structural_only=False, skip_decode=False):
    """Run the audit and return the result dict.  Raises AuditError on FAIL."""
    prof = nef_ifds.PROFILES[profile] if isinstance(profile, str) else profile
    run = Path(output).resolve()
    _require(run.is_dir(), 'run output directory required: %s' % run)
    firmware = Path(firmware)
    _require(firmware.is_file(), 'firmware image required: %s' % firmware)
    nef = Path(nef) if nef else run / DEFAULT_RUN_NEF
    _require(nef.is_file(), 'NEF file required: %s' % nef)
    expect_preview = tuple(prof['previews'] if expect_preview is None else expect_preview)
    expect_model = prof['model'] if expect_model is None else expect_model
    if structural_only:
        skip_decode = True

    # 1. stopped-run manifest (optional unless --require-result)
    manifest = None
    manifest_path = run / 'result.json'
    if manifest_path.is_file():
        try:
            manifest = json.loads(manifest_path.read_text())
        except (ValueError, OSError) as exc:
            raise AuditError('unreadable run result.json: %s' % exc)
        _require(manifest.get('owned_qemu_stopped') is True,
                 'run result must attest owned_qemu_stopped')
        _require(not manifest.get('ram_patches'),
                 'run result must attest no RAM patches')
        _require(not manifest.get('cpu_register_redirection'),
                 'run result must attest no CPU register redirection')
    elif require_result:
        raise AuditError('run result.json required but absent')

    # 2. firmware identity
    firmware_sha = sha256_file(firmware)
    if expect_firmware_sha256:
        _require(firmware_sha == expect_firmware_sha256,
                 'firmware sha256 %s != expected %s' % (firmware_sha, expect_firmware_sha256))
    if manifest and manifest.get('firmware_sha256'):
        _require(firmware_sha == manifest['firmware_sha256'],
                 'firmware sha256 does not match the run manifest')

    data = nef.read_bytes()
    file_sha = hashlib.sha256(data).hexdigest()

    # 3. extraction receipt (optional unless --require-receipt)
    receipt_path = Path(str(nef) + '.extraction.json')
    receipt = None
    if receipt_path.is_file():
        try:
            receipt = json.loads(receipt_path.read_text())
        except (ValueError, OSError) as exc:
            raise AuditError('unreadable extraction receipt: %s' % exc)
        _require(receipt.get('sha256') == file_sha, 'extraction receipt sha256 mismatch')
        _require(receipt.get('bytes') == len(data), 'extraction receipt byte count mismatch')
        entry = receipt.get('entry') or {}
        _require(entry.get('valid_bytes') == len(data),
                 'extraction receipt entry.valid_bytes mismatch')
    elif require_receipt:
        raise AuditError('extraction receipt required but absent: %s' % receipt_path)

    # 4. TIFF/IFD structure and previews
    try:
        ifds = nef_ifds.image_ifds(data)
    except nef_ifds.NefError as exc:
        raise AuditError('NEF structure invalid: %s' % exc)
    previews = _preview_rows(ifds, data)
    found_sizes = [tuple(p['size']) for p in previews if p['size']]
    missing = [size for size in expect_preview if size not in found_sizes]
    _require(not missing, 'missing JPEG preview size(s): %s (found %s)'
             % (missing, found_sizes))
    if require_preview_decode:
        bad = [p['size'] for p in previews
               if p['size'] in expect_preview and not p['pillow_decoded']]
        _require(not bad, 'preview(s) failed independent Pillow decode: %s' % bad)

    # 5. exactly one full-resolution CFA RAW IFD with complete strips
    raw_rows = [r for r in ifds
                if r['tags'].get(254) == [0] and r['tags'].get(262) == [32803]]
    _require(len(raw_rows) == 1,
             'expected exactly one full-resolution CFA RAW IFD, got %d' % len(raw_rows))
    raw_row = raw_rows[0]
    tags = raw_row['tags']
    expected_dims = [prof['raw'][0], prof['raw'][1], prof['bits']]
    got_dims = [tags.get(k, [None])[0] for k in (256, 257, 258)]
    _require(got_dims == expected_dims,
             'RAW geometry %s != expected %s' % (got_dims, expected_dims))
    offsets, lengths = tags.get(273, []), tags.get(279, [])
    _require(len(offsets) == len(lengths) and len(offsets) >= 1,
             'RAW strip offset/length arrays are inconsistent')

    # 6. lossless-14 guard (HE/HE* must fail here; runs before file-span checks
    #    so the LibRaw packed-size fallback is rejected on metadata alone)
    lin = nef_ifds.linearization_table(data, nef, prefer_exiftool=True)
    _require(lin is not None,
             'NEFLinearizationTable not found; High Efficiency/HE* is not '
             'Nikon lossless-14 RAW')
    try:
        nef_ifds.require_lossless14(tags, lin['value'], prof)
    except nef_ifds.NefError as exc:
        raise AuditError('lossless-14 guard rejected the NEF: %s' % exc)
    compression = nef_ifds.nef_compression(data)
    if compression is not None:
        _require(compression == 3,
                 'Nikon NEFCompression is %d, expected 3 (Lossless)' % compression)
    for offset, length in zip(offsets, lengths):
        _require(length > 0 and offset >= 0 and offset + length <= len(data),
                 'RAW strip span outside NEF')

    # 7. synthetic sensor input identity
    sensor_sha = None
    if raw is not None:
        raw = Path(raw)
        _require(raw.is_file(), 'sensor input required: %s' % raw)
        head = raw.open('rb').read(32)
        _require(len(head) == 32, 'sensor input shorter than its 32-byte header')
        magic, width, height, bits, cfa, black, white = struct.unpack_from('<8s6I', head, 0)
        _require((magic, width, height, bits, cfa, black, white) == prof['fixture'],
                 'sensor input header %r != Z 6III fixture %r'
                 % ((magic, width, height, bits, cfa, black, white), prof['fixture']))
        sensor_sha = sha256_file(raw)
        if manifest and manifest.get('raw_sha256'):
            _require(sensor_sha == manifest['raw_sha256'],
                     'sensor input sha256 does not match the run manifest')
    elif not structural_only:
        raise AuditError('sensor input --raw is required unless --structural-only is used')

    # 8. independent decode and sample comparison
    decode = dict(status='skipped', reason=None)
    decoded_sha = None
    mismatch = None
    missing_decoder = not (_module('numpy') and _module('rawpy'))
    if skip_decode:
        decode['reason'] = 'structural-only' if structural_only else '--skip-decode'
    elif missing_decoder and not require_decoder:
        decode['reason'] = 'rawpy or NumPy missing (install both for pixel evidence)'
    else:
        _require(not missing_decoder, 'decode audit needs NumPy and rawpy '
                                      '(pip install rawpy numpy), or pass --structural-only')
        import numpy as np
        import rawpy
        _require(raw is not None, 'sample comparison needs --raw')
        source = np.memmap(raw, dtype='<u2', mode='r', offset=32,
                           shape=(prof['active'][1], prof['active'][0]))
        with rawpy.imread(str(nef)) as decoded_raw:
            decoded = decoded_raw.raw_image
            expected_shape = (prof['raw'][1], prof['raw'][0])
            _require(tuple(decoded.shape) == expected_shape,
                     'LibRaw decoded shape %r != %r' % (decoded.shape, expected_shape))
            decoded_sha = hashlib.sha256(np.ascontiguousarray(decoded).tobytes()).hexdigest()
            mismatch = sample_mismatches(decoded, source,
                                         prof['raw'][0], prof['raw'][1],
                                         prof['active'][0], prof['active'][1])
            _require(mismatch == 0,
                     'decoded RAW differs from the synthetic sensor input: %d samples'
                     % mismatch)
            producer_result = None
            producer_path = Path(producer) if producer else None
            if producer_path is None:
                for name in PRODUCERS:
                    candidate = run / name
                    if candidate.is_file():
                        producer_path = candidate
                        break
            if producer_path is not None:
                _require(producer_path.is_file(),
                         'producer snapshot required: %s' % producer_path)
                producer_mismatch, producer_bytes = producer_mismatches(
                    decoded, producer_path, prof['raw'][0], prof['raw'][1], prof['bits'])
                _require(producer_mismatch == 0,
                         'decoded RAW differs from the guest producer: %d samples'
                         % producer_mismatch)
                producer_result = dict(path=str(producer_path),
                                       bytes=producer_path.stat().st_size,
                                       expected_bytes=producer_bytes,
                                       mismatches=producer_mismatch)
            elif require_producer:
                raise AuditError('guest RAW producer snapshot required but not found')
            adobe = None
            if adobe_dng is not None:
                adobe_dng = Path(adobe_dng)
                _require(adobe_dng.is_file(), 'Adobe DNG required: %s' % adobe_dng)
                with rawpy.imread(str(adobe_dng)) as converted:
                    _require(tuple(converted.raw_image.shape) == expected_shape,
                             'Adobe DNG RAW shape %r != %r'
                             % (converted.raw_image.shape, expected_shape))
                    different = int(np.count_nonzero(decoded != converted.raw_image))
                    _require(different == 0,
                             'Adobe RAW sample mismatches: %d' % different)
                    adobe = dict(dng_sha256=sha256_file(adobe_dng),
                                 decoded_samples=int(np.prod(expected_shape)),
                                 raw_sample_mismatches=different)
            decode = dict(status='ok', rawpy=rawpy.__version__,
                          libraw=list(rawpy.libraw_version),
                          decoded_shape=list(decoded.shape),
                          decoded_samples=int(np.prod(decoded.shape)),
                          decoded_sha256=decoded_sha,
                          mismatches=mismatch,
                          producer=producer_result,
                          adobe=adobe,
                          reason=None)

    # 9. independent metadata (ExifTool when installed)
    model = nef_ifds.ascii_tag(data, 0x0110)
    metadata = dict(tool='exiftool' if shutil.which('exiftool') else None,
                    model=model, nef_compression=None, picture_control=None,
                    verified=False)
    if metadata['tool']:
        try:
            meta = json.loads(subprocess.check_output(
                ['exiftool', '-j', '-G1', '-s', str(nef)], text=True))[0]
        except (subprocess.CalledProcessError, ValueError, OSError) as exc:
            raise AuditError('exiftool metadata read failed: %s' % exc)
        _require(meta.get('IFD0:Model') == expect_model,
                 'ExifTool model %r != expected %r' % (meta.get('IFD0:Model'), expect_model))
        _require(meta.get('Nikon:NEFCompression') == 'Lossless',
                 'ExifTool NEFCompression %r != Lossless' % meta.get('Nikon:NEFCompression'))
        bad = [key for key in meta if key.endswith((':Warning', ':Error'))]
        _require(not bad, 'ExifTool reported warning/error fields: %s' % bad)
        metadata.update(nef_compression=meta.get('Nikon:NEFCompression'),
                        picture_control=meta.get('Nikon:PictureControlName'),
                        verified=True)
    else:
        _require(model == expect_model,
                 'NEF model %r != expected %r' % (model, expect_model))

    result = dict(
        session=run.name, pass_=True, verdict='PASS',
        file=str(nef), file_bytes=len(data), file_sha256=file_sha,
        firmware=str(firmware), firmware_sha256=firmware_sha,
        sensor_input=str(raw) if raw else None, sensor_input_sha256=sensor_sha,
        tool='audit_nef.py', tool_sha256=sha256_file(Path(__file__)),
        profile=profile, model=model,
        run_manifest=dict(present=manifest is not None,
                          path=str(manifest_path) if manifest else None,
                          owned_qemu_stopped=manifest.get('owned_qemu_stopped')
                          if manifest else None),
        extraction_receipt=dict(present=receipt is not None,
                                path=str(receipt_path) if receipt else None,
                                verified=receipt is not None),
        previews=previews, expected_previews=[list(s) for s in expect_preview],
        raw_ifd=dict(offset=raw_row['offset'], width=got_dims[0], height=got_dims[1],
                     bits=got_dims[2], compression=tags.get(259),
                     strip_offsets=offsets, strip_bytes=lengths),
        linearization=dict(source=lin['source'], bytes=len(lin['value']),
                           first10=lin['value'][:10].hex()),
        nef_compression=compression, metadata=metadata,
        nikon_lossless14_decoded=decode['status'] == 'ok',
        libraw_packed_size_fallback_excluded=True,
        decode=decode,
        scope=SCOPE,
    )
    result['full_file_accepted'] = bool(
        decode.get('status') == 'ok' and decode.get('adobe'))
    result['verdict'] = ('PASS' if result['nikon_lossless14_decoded']
                         else 'STRUCTURE_PASS (decode skipped: %s)' % decode['reason'])
    path = run / 'native-nef-audit.json'
    path.write_text(json.dumps(result, indent=2) + '\n')
    return result


def _write_failure(run, nef, message):
    if not run:
        return
    try:
        run = Path(run)
        if run.is_dir():
            (run / 'native-nef-audit.json').write_text(json.dumps(dict(
                pass_=False, verdict='FAIL', file=str(nef) if nef else None,
                error=message, tool='audit_nef.py'), indent=2) + '\n')
    except OSError:
        pass


# ---------------------------------------------------------------------------
# Self-check
# ---------------------------------------------------------------------------

def self_check():
    checks = []

    def ok(name, condition):
        checks.append((name, bool(condition)))
        if not condition:
            raise AuditError('SELF-CHECK failed: ' + name)

    prof = nef_ifds.PROFILES[nef_ifds.DEFAULT_PROFILE]
    with tempfile.TemporaryDirectory(prefix='z63-nef-audit-') as tmp:
        root = Path(tmp)
        run = root / 'run'
        run.mkdir()
        nef = run / DEFAULT_RUN_NEF
        nef.write_bytes(nef_ifds.build_selftest_nef())
        firmware = root / 'firmware.bi'
        firmware.write_bytes(b'Z63 selftest firmware placeholder')
        fixture = root / 'sensor-14bit.raw'
        with fixture.open('wb') as stream:
            stream.write(struct.pack('<8s6I', *prof['fixture']))
            stream.truncate(32 + prof['active'][0] * prof['active'][1] * 2)
        receipt = dict(sha256=sha256_file(nef), bytes=nef.stat().st_size,
                       entry=dict(valid_bytes=nef.stat().st_size))
        Path(str(nef) + '.extraction.json').write_text(json.dumps(receipt))
        (run / 'result.json').write_text(json.dumps(dict(
            owned_qemu_stopped=True, ram_patches=False,
            cpu_register_redirection=False,
            firmware_sha256=sha256_file(firmware),
            raw_sha256=sha256_file(fixture))))

        result = audit(run, firmware, raw=fixture, nef=nef,
                       require_receipt=True, skip_decode=True)
        ok('synthetic run audits without a decoder (structure PASS)', result['pass_'])
        ok('all three Z 6III preview sizes found',
           [tuple(p['size']) for p in result['previews']] == list(prof['previews']))
        ok('F0 linearization recorded from MakerNote',
           result['linearization']['source'] == 'makernote:0x0096')
        ok('audit JSON written', (run / 'native-nef-audit.json').is_file())

        # Guard negatives
        for label, kwargs in (
            ('packed-size fallback NEF',
             dict(strip_size=((prof['raw'][0] * 7 + 3) // 4 + 15) // 16 * 16 * prof['raw'][1])),
            ('missing linearization NEF', dict(linearization=b'')),
        ):
            bad = run / ('bad-' + label.split()[0] + '.NEF')
            bad.write_bytes(nef_ifds.build_selftest_nef(**kwargs))
            try:
                audit(run, firmware, skip_decode=True, structural_only=True, nef=bad)
            except AuditError as exc:
                ok(label + ' rejected: ' + str(exc)[:48], True)
            else:
                ok(label + ' rejected', False)

        # The sample comparison code itself, without LibRaw.
        if _module('numpy'):
            import numpy as np
            sx, sy = sample_coordinates(prof['raw'][0], prof['raw'][1],
                                        prof['active'][0], prof['active'][1])
            source = np.arange(prof['active'][0] * prof['active'][1],
                               dtype=np.uint16).reshape(prof['active'][1],
                                                        prof['active'][0])
            decoded = source[sy][:, sx]
            ok('RAW->active sample mapping is exact',
               sample_mismatches(decoded, source, prof['raw'][0], prof['raw'][1],
                                 prof['active'][0], prof['active'][1]) == 0)
            broken = decoded.copy()
            broken[0, 0] ^= 1
            ok('single wrong sample is detected',
               sample_mismatches(broken, source, prof['raw'][0], prof['raw'][1],
                                 prof['active'][0], prof['active'][1]) == 1)
        else:
            ok('NumPy absent: sample-mapping check skipped (recorded)', True)

    deps = dict(rawpy=_module('rawpy'), numpy=_module('numpy'),
                pillow=_module('PIL'), exiftool=bool(shutil.which('exiftool')),
                exfatprogs=bool(shutil.which('mkfs.exfat') and shutil.which('fsck.exfat')))
    print('SELF-CHECK audit_nef.py')
    print('dependencies %s' % json.dumps(deps, sort_keys=True))
    for name, passed in checks:
        print(('ok   ' if passed else 'FAIL ') + name)
    if not deps['rawpy'] or not deps['numpy']:
        print('note: rawpy/NumPy missing -> decode audit not exercised here '
              '(structure and guard are)')
    print('SELF-CHECK PASS (%d checks)' % len(checks))
    return checks


def main(argv=None):
    ap = argparse.ArgumentParser(
        prog='audit_nef.py',
        description='Independent Z 6III NEF audit (ported from z8-qemu-main '
                    'tools/audit_nef.py). Read-only with respect to camera files.')
    ap.add_argument('--output', type=Path, required=False,
                    help='stopped capture run directory (writes native-nef-audit.json)')
    ap.add_argument('--firmware', type=Path, help='firmware image used by the run')
    ap.add_argument('--raw', type=Path,
                    help='synthetic NZ9RAW1 sensor input supplied to the run')
    ap.add_argument('--nef', type=Path,
                    help='NEF to audit (default: RUN/%s)' % DEFAULT_RUN_NEF)
    ap.add_argument('--adobe-dng', type=Path,
                    help='optional Adobe-converted DNG for a second decoder')
    ap.add_argument('--profile', choices=sorted(nef_ifds.PROFILES),
                    default=nef_ifds.DEFAULT_PROFILE)
    ap.add_argument('--expect-firmware-sha256', help='require this firmware sha256')
    ap.add_argument('--expect-model', help='require this TIFF model string')
    ap.add_argument('--expect-preview', type=_parse_size, action='append', metavar='WxH',
                    help='required preview size (repeatable; default: Z 6III profile)')
    ap.add_argument('--producer', type=Path, help='guest RAW producer snapshot')
    ap.add_argument('--require-producer', action='store_true',
                    help='fail when no producer snapshot is available')
    ap.add_argument('--require-decoder', action='store_true',
                    help='fail instead of skipping when decode evidence is missing')
    ap.add_argument('--require-preview-decode', action='store_true',
                    help='require Pillow to fully decode every expected preview')
    ap.add_argument('--require-receipt', action='store_true',
                    help='require the extract_card_file.py extraction receipt')
    ap.add_argument('--require-result', action='store_true',
                    help='require the stopped-run result.json manifest')
    ap.add_argument('--structural-only', action='store_true',
                    help='check structure/previews/guard only; no pixels')
    ap.add_argument('--skip-decode', action='store_true',
                    help='skip decode but keep --raw identity checks')
    ap.add_argument('--json', action='store_true', help='print the audit JSON')
    ap.add_argument('--self-check', action='store_true',
                    help='run the built-in synthetic audit oracle and exit')
    args = ap.parse_args(argv)
    try:
        if args.self_check:
            self_check()
            return 0
        if not args.output or not args.firmware:
            ap.error('--output and --firmware are required unless --self-check is used')
        result = audit(args.output, args.firmware, raw=args.raw, nef=args.nef,
                       adobe_dng=args.adobe_dng, profile=args.profile,
                       expect_preview=tuple(args.expect_preview) if args.expect_preview else None,
                       expect_model=args.expect_model,
                       expect_firmware_sha256=args.expect_firmware_sha256,
                       producer=args.producer, require_producer=args.require_producer,
                       require_decoder=args.require_decoder,
                       require_preview_decode=args.require_preview_decode,
                       require_receipt=args.require_receipt,
                       require_result=args.require_result,
                       structural_only=args.structural_only,
                       skip_decode=args.skip_decode)
        if args.json:
            print(json.dumps(result, indent=2))
        else:
            print('AUDIT PASS  %s' % result['file'])
            print('  model=%s previews=%s' % (
                result['model'], [p['size'] for p in result['previews']]))
            print('  decode=%s compression=%s lin=%s' % (
                result['decode']['status'], result['nef_compression'],
                result['linearization']['source']))
        return 0
    except (AuditError, nef_ifds.NefError, OSError) as exc:
        _write_failure(args.output, args.nef, str(exc))
        print('AUDIT FAIL  %s' % exc, file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())