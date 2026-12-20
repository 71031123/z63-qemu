#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Independent Pixel / EXIF / Media Verifier for Nikon Z6III captures (.NEF, .JPG, .MOV/.MP4).

Modeled on independent acceptance verification (z8-qemu style):
  - Does NOT trust guest logs or file size alone.
  - Independently parses TIFF/IFD/SubIFD/ExifIFD/MakerNote for .NEF, verifies 14-bit RAW strip
    bounds, segment entropy (catches all-zero/constant strips & truncation), and decodes embedded
    JPEG previews with PIL to assert non-black pixels, dynamic range, and zero horizontal banding.
  - Independently decodes .JPG via PIL (img.load()) + EXIF check + pixel stats + 8-band zero check.
  - Independently parses .MOV/.MP4 ISO BMFF atoms (ftyp/moov/trak/stsd/mdat) and, when ffprobe/ffmpeg
    are installed, validates streams and decodes a video frame.
  - Cross-checks with external dcraw/exiftool/rawpy/ffprobe/ffmpeg when present on the host.
  - Fails closed on any corruption, truncation, all-black frame, or missing required metadata.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import math
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

try:
    from PIL import Image, ExifTags  # type: ignore

    HAS_PIL = True
except Exception:
    HAS_PIL = False

# TIFF field type sizes
_TIFF_TYPE_SIZES = {
    1: 1,   # BYTE
    2: 1,   # ASCII
    3: 2,   # SHORT
    4: 4,   # LONG
    5: 8,   # RATIONAL
    6: 1,   # SBYTE
    7: 1,   # UNDEFINED
    8: 2,   # SSHORT
    9: 4,   # SLONG
    10: 8,  # SRATIONAL
    11: 4,  # FLOAT
    12: 8,  # DOUBLE
    13: 4,  # IFD
}

_TAG_NAMES = {
    0x00FE: "NewSubfileType",
    0x0100: "ImageWidth",
    0x0101: "ImageLength",
    0x0102: "BitsPerSample",
    0x0103: "Compression",
    0x0106: "PhotometricInterpretation",
    0x010F: "Make",
    0x0110: "Model",
    0x0111: "StripOffsets",
    0x0112: "Orientation",
    0x0115: "SamplesPerPixel",
    0x0116: "RowsPerStrip",
    0x0117: "StripByteCounts",
    0x0131: "Software",
    0x0132: "DateTime",
    0x0142: "TileWidth",
    0x0143: "TileLength",
    0x0144: "TileOffsets",
    0x0145: "TileByteCounts",
    0x014A: "SubIFDs",
    0x0201: "JPEGInterchangeFormat",
    0x0202: "JPEGInterchangeFormatLength",
    0x828D: "CFARepeatPatternDim",
    0x828E: "CFAPattern",
    0x8769: "ExifIFDPointer",
    0x9003: "DateTimeOriginal",
    0x927C: "MakerNote",
}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _find_tool_with_win_fallback(name: str) -> Optional[str]:
    """Locate a host CLI tool via PATH or an explicit Z63_FFMPEG_DIR directory."""
    native = shutil.which(name)
    if native:
        return native
    win_in_path = shutil.which(f"{name}.exe")
    if win_in_path:
        return win_in_path
    if name in ("ffmpeg", "ffprobe"):
        env_dir = os.environ.get("Z63_FFMPEG_DIR", "").strip()
        if env_dir:
            for cand in (Path(env_dir) / name, Path(env_dir) / f"{name}.exe"):
                if cand.is_file():
                    return str(cand)
    return None


def _tool_arg_path(tool_bin: str, path: Path) -> str:
    """Convert a WSL POSIX path via `wslpath -w` when invoking a Windows .exe binary."""
    if tool_bin.lower().endswith(".exe") and shutil.which("wslpath"):
        try:
            p = subprocess.run(
                ["wslpath", "-w", str(path.resolve())],
                capture_output=True,
                text=True,
                timeout=5,
            )
            win_p = p.stdout.strip()
            if p.returncode == 0 and win_p:
                return win_p
        except Exception:
            pass
    return str(path)


def _detect_external_tools() -> Dict[str, Optional[str]]:
    return {
        "exiftool": _find_tool_with_win_fallback("exiftool"),
        "dcraw": _find_tool_with_win_fallback("dcraw"),
        "ffprobe": _find_tool_with_win_fallback("ffprobe"),
        "ffmpeg": _find_tool_with_win_fallback("ffmpeg"),
    }


def _analyze_pil_image(img: "Image.Image", bands: int = 8) -> Dict[str, Any]:
    """Compute pixel statistics & horizontal band health on a decoded PIL Image."""
    img.load()
    w, h = img.size
    rgb = img.convert("RGB")
    raw = rgb.tobytes()
    total_px = w * h
    if total_px <= 0 or len(raw) < total_px * 3:
        return {"valid": False, "reason": "empty or truncated decoded RGB buffer"}

    # Sample stride for fast stats on 24MP images (~24k samples)
    stride_px = max(1, total_px // 24000)
    step = stride_px * 3
    lumas: List[int] = []
    nonzero = 0
    for off in range(0, len(raw) - 2, step):
        r, g, b = raw[off], raw[off + 1], raw[off + 2]
        if r or g or b:
            nonzero += 1
        lumas.append((r * 77 + g * 150 + b * 29) >> 8)

    n = max(len(lumas), 1)
    min_l = min(lumas) if lumas else 0
    max_l = max(lumas) if lumas else 0
    mean_l = sum(lumas) / n
    var_l = sum((x - mean_l) ** 2 for x in lumas) / n
    std_l = math.sqrt(var_l)
    uniq_l = len(set(lumas))
    nonzero_ratio = nonzero / n

    # Check horizontal bands for all-zero strip / bottom truncation / banding
    zero_bands = 0
    band_ratios: List[float] = []
    row_bytes = w * 3
    band_h = max(1, h // bands)
    for b_idx in range(bands):
        y0 = b_idx * band_h
        y1 = h if b_idx == bands - 1 else min(h, (b_idx + 1) * band_h)
        b_nonzero = 0
        b_sampled = 0
        y_step = max(1, (y1 - y0) // 16)
        x_step = max(1, w // 64)
        for y in range(y0, y1, y_step):
            base = y * row_bytes
            for x in range(0, w, x_step):
                o = base + x * 3
                b_sampled += 1
                if raw[o] or raw[o + 1] or raw[o + 2]:
                    b_nonzero += 1
        br = b_nonzero / max(b_sampled, 1)
        band_ratios.append(round(br, 4))
        if br < 0.01:
            zero_bands += 1

    return {
        "valid": True,
        "width": w,
        "height": h,
        "mode": img.mode,
        "min_luma": min_l,
        "max_luma": max_l,
        "dynamic_range": max_l - min_l,
        "mean_luma": round(mean_l, 2),
        "std_luma": round(std_l, 2),
        "unique_luma": uniq_l,
        "nonzero_ratio": round(nonzero_ratio, 4),
        "zero_bands": zero_bands,
        "band_nonzero_ratios": band_ratios,
        "non_black": (nonzero_ratio > 0.05 and (max_l - min_l) >= 16 and std_l >= 2.0 and zero_bands == 0),
    }


def _parse_tiff_ifd(data: bytes, endian: str, offset: int, base_offset: int = 0) -> Tuple[Dict[int, Any], int]:
    """Parse a single TIFF IFD at `base_offset + offset`. Returns (tags_dict, next_ifd_offset)."""
    pos = base_offset + offset
    if pos < 0 or pos + 2 > len(data):
        raise ValueError(f"IFD offset out of range: {pos} (len={len(data)})")
    count = struct.unpack_from(endian + "H", data, pos)[0]
    pos += 2
    if pos + count * 12 + 4 > len(data):
        raise ValueError(f"IFD entry table truncated at offset {pos} (count={count})")

    tags: Dict[int, Any] = {}
    for i in range(count):
        e_off = pos + i * 12
        tag, typ, cnt = struct.unpack_from(endian + "HHI", data, e_off)
        val_field = data[e_off + 8 : e_off + 12]
        unit_sz = _TIFF_TYPE_SIZES.get(typ, 1)
        total_sz = unit_sz * cnt
        if total_sz <= 4:
            raw_val = val_field[:total_sz]
            val_off = e_off + 8
        else:
            rel_off = struct.unpack_from(endian + "I", val_field, 0)[0]
            val_off = base_offset + rel_off
            if val_off < 0 or val_off + total_sz > len(data):
                # Keep offset info for diagnostics instead of crashing on huge MakerNotes
                tags[tag] = {"_truncated": True, "type": typ, "count": cnt, "offset": val_off}
                continue
            raw_val = data[val_off : val_off + total_sz]

        if typ == 2:  # ASCII
            tags[tag] = raw_val.split(b"\x00", 1)[0].decode("ascii", errors="replace").strip()
        elif typ == 3:  # SHORT
            vals = struct.unpack(endian + f"{cnt}H", raw_val)
            tags[tag] = vals[0] if cnt == 1 else list(vals)
        elif typ in (4, 13):  # LONG / IFD
            vals = struct.unpack(endian + f"{cnt}I", raw_val)
            tags[tag] = vals[0] if cnt == 1 else list(vals)
        elif typ == 1:  # BYTE
            tags[tag] = raw_val[0] if cnt == 1 else list(raw_val)
        elif typ == 5:  # RATIONAL
            rats = []
            for r_i in range(min(cnt, 16)):
                num, den = struct.unpack_from(endian + "II", raw_val, r_i * 8)
                rats.append(round(num / den, 6) if den else 0.0)
            tags[tag] = rats[0] if cnt == 1 else rats
        else:
            # UNDEFINED / binary: store small bytes directly, else slice metadata
            if total_sz <= 128:
                tags[tag] = raw_val
            else:
                tags[tag] = {"_bytes_offset": val_off, "_bytes_len": total_sz}

    next_ifd = struct.unpack_from(endian + "I", data, pos + count * 12)[0]
    return tags, next_ifd


def _walk_tiff(data: bytes, base_offset: int = 0) -> Dict[str, Any]:
    """Parse TIFF header + all top-level IFDs + SubIFDs + ExifIFD."""
    if base_offset + 8 > len(data):
        raise ValueError("TIFF header truncated")
    magic = data[base_offset : base_offset + 4]
    if magic == b"II*\x00":
        endian = "<"
    elif magic == b"MM\x00*":
        endian = ">"
    else:
        raise ValueError(f"Invalid TIFF magic: {magic!r}")

    first_ifd = struct.unpack_from(endian + "I", data, base_offset + 4)[0]
    ifds: List[Dict[str, Any]] = []
    visited = set()
    cur = first_ifd
    while cur and cur not in visited and len(ifds) < 32:
        visited.add(cur)
        tags, nxt = _parse_tiff_ifd(data, endian, cur, base_offset)
        ifds.append({"offset": cur, "kind": "IFD", "tags": tags})
        # Walk SubIFDs (0x014A)
        sub_offs = tags.get(0x014A)
        if isinstance(sub_offs, int):
            sub_offs = [sub_offs]
        if isinstance(sub_offs, list):
            for so in sub_offs:
                if isinstance(so, int) and so and so not in visited:
                    visited.add(so)
                    stags, _ = _parse_tiff_ifd(data, endian, so, base_offset)
                    ifds.append({"offset": so, "kind": "SubIFD", "tags": stags})
        cur = nxt

    exif_tags: Dict[int, Any] = {}
    if ifds and isinstance(ifds[0]["tags"].get(0x8769), int):
        exif_off = ifds[0]["tags"][0x8769]
        if exif_off and exif_off not in visited:
            exif_tags, _ = _parse_tiff_ifd(data, endian, exif_off, base_offset)

    # Parse Nikon Type 3 MakerNote if present (header "Nikon\x00\x02...")
    makernote_tags: Dict[int, Any] = {}
    mn_val = exif_tags.get(0x927C)
    if isinstance(mn_val, dict) and "_bytes_offset" in mn_val:
        mn_off = mn_val["_bytes_offset"]
        mn_len = mn_val["_bytes_len"]
        if mn_off + 18 <= len(data) and data[mn_off : mn_off + 6] == b"Nikon\x00":
            inner_base = mn_off + 10
            if inner_base + 8 <= len(data) and data[inner_base : inner_base + 4] in (b"II*\x00", b"MM\x00*"):
                inner_endian = "<" if data[inner_base : inner_base + 2] == b"II" else ">"
                inner_first = struct.unpack_from(inner_endian + "I", data, inner_base + 4)[0]
                try:
                    makernote_tags, _ = _parse_tiff_ifd(data, inner_endian, inner_first, inner_base)
                except Exception:
                    pass

    return {
        "endian": endian,
        "ifds": ifds,
        "exif": exif_tags,
        "makernote": makernote_tags,
    }


def _check_raw_strip_segments(data: bytes, offsets: List[int], counts: List[int], segments: int = 8) -> Dict[str, Any]:
    """Verify RAW strip bounds & entropy across segments (catches all-zero strips / truncation)."""
    if not offsets or len(offsets) != len(counts):
        return {"valid": False, "reason": "missing or mismatched strip offsets/counts"}
    file_len = len(data)
    total_bytes = 0
    ranges: List[Tuple[int, int]] = []
    for off, cnt in zip(offsets, counts):
        if off < 0 or cnt <= 0 or off + cnt > file_len:
            return {
                "valid": False,
                "reason": f"strip out of bounds: offset={off}, count={cnt}, file_len={file_len}",
            }
        ranges.append((off, cnt))
        total_bytes += cnt

    # Concatenate virtual view or sample across ranges
    # For single-strip NEF (typical Nikon Z6III), direct slice is O(1)
    if len(ranges) == 1:
        base_off, base_cnt = ranges[0]
        seg_len = max(1, base_cnt // segments)
        zero_segs = 0
        const_segs = 0
        seg_entropies: List[int] = []
        for i in range(segments):
            s0 = base_off + i * seg_len
            sample = data[s0 : min(base_off + base_cnt, s0 + min(seg_len, 65536))]
            if not any(sample):
                zero_segs += 1
            uniq = len(set(sample))
            seg_entropies.append(uniq)
            if uniq < 16:
                const_segs += 1
    else:
        zero_segs = 0
        const_segs = 0
        seg_entropies = []
        step = max(1, len(ranges) // segments)
        for idx in range(0, len(ranges), step):
            s0, cnt = ranges[idx]
            sample = data[s0 : s0 + min(cnt, 65536)]
            if not any(sample):
                zero_segs += 1
            uniq = len(set(sample))
            seg_entropies.append(uniq)
            if uniq < 16:
                const_segs += 1

    return {
        "valid": (total_bytes > 0 and zero_segs == 0 and const_segs == 0),
        "strip_count": len(ranges),
        "total_bytes": total_bytes,
        "zero_segments": zero_segs,
        "constant_segments": const_segs,
        "segment_unique_bytes": seg_entropies,
    }


def _verify_nef_lossless_jpeg_stream(
    data: bytes,
    offsets: List[int],
    counts: List[int],
    *,
    expected_bps: int = 14,
    expected_w: int = 0,
    expected_h: int = 0,
) -> Dict[str, Any]:
    """Strict pure-Python Nikon Lossless JPEG (SOF3 0xFFC3) bitstream structural validator.

    Verifies SOI (0xFFD8), SOF3 (0xFFC3) precision/dimensions/components, valid DHT (0xFFC4),
    valid SOS (0xFFDA) lossless predictor, non-empty entropy scan, and EOI (0xFFD9) near strip end.
    Fails closed on any truncation, corruption, wrong bit depth, or missing required marker.
    """
    if not offsets or len(offsets) != len(counts):
        return {"valid": False, "reason": "missing strip offsets/counts"}
    file_len = len(data)
    for off, cnt in zip(offsets, counts):
        if off < 0 or cnt <= 0 or off + cnt > file_len:
            return {"valid": False, "reason": f"strip out of bounds: off={off}, cnt={cnt}"}
    buf = data[offsets[0] : offsets[0] + counts[0]] if len(offsets) == 1 else b"".join(
        data[o : o + c] for o, c in zip(offsets, counts)
    )
    blen = len(buf)
    if blen < 128 or buf[0:2] != b"\xff\xd8":
        return {"valid": False, "reason": "missing lossless JPEG SOI (0xFFD8) at RAW strip start"}

    pos = 2
    sof3_info: Optional[Dict[str, Any]] = None
    dht_count = 0
    dht_symbols = 0
    sos_info: Optional[Dict[str, Any]] = None
    entropy_start = -1

    while pos + 2 <= blen:
        while pos < blen and buf[pos] != 0xFF:
            pos += 1
        while pos < blen and buf[pos] == 0xFF:
            pos += 1
        if pos >= blen:
            break
        marker = buf[pos]
        pos += 1
        if marker == 0xD9:  # EOI before SOS -> invalid
            return {"valid": False, "reason": "premature EOI (0xFFD9) before SOS"}
        if marker in (0x00, 0x01) or (0xD0 <= marker <= 0xD7):
            continue
        if pos + 2 > blen:
            return {"valid": False, "reason": f"truncated marker 0xFF{marker:02X} length"}
        seg_len = struct.unpack_from(">H", buf, pos)[0]
        if seg_len < 2 or pos + seg_len > blen:
            return {"valid": False, "reason": f"invalid marker 0xFF{marker:02X} seg_len={seg_len}"}
        seg = buf[pos + 2 : pos + seg_len]

        if marker == 0xC3:  # SOF3 (Lossless Sequential Huffman)
            if len(seg) < 6:
                return {"valid": False, "reason": "truncated SOF3 segment"}
            prec = seg[0]
            sof_h, sof_w = struct.unpack_from(">HH", seg, 1)
            n_comp = seg[5]
            if seg_len != 8 + 3 * n_comp or n_comp < 1:
                return {"valid": False, "reason": f"malformed SOF3 length={seg_len}, n_comp={n_comp}"}
            sof3_info = {"precision": prec, "width": sof_w, "height": sof_h, "components": n_comp}
        elif marker == 0xC4:  # DHT
            dpos = 0
            while dpos + 17 <= len(seg):
                tc_th = seg[dpos]
                counts16 = seg[dpos + 1 : dpos + 17]
                n_sym = sum(counts16)
                dpos += 17 + n_sym
                if dpos > len(seg):
                    return {"valid": False, "reason": "truncated DHT symbol table"}
                dht_count += 1
                dht_symbols += n_sym
            if dpos != len(seg) or dht_count == 0:
                return {"valid": False, "reason": "malformed DHT segment"}
        elif marker == 0xDA:  # SOS
            if len(seg) < 4:
                return {"valid": False, "reason": "truncated SOS segment"}
            ns = seg[0]
            if seg_len != 6 + 2 * ns or ns < 1:
                return {"valid": False, "reason": f"malformed SOS length={seg_len}, ns={ns}"}
            ss = seg[1 + 2 * ns]
            se = seg[2 + 2 * ns]
            ah_al = seg[3 + 2 * ns]
            sos_info = {"components": ns, "predictor": ss, "se": se, "al": ah_al & 0x0F}
            entropy_start = pos + seg_len
            break

        pos += seg_len

    if sof3_info is None:
        return {"valid": False, "reason": "missing SOF3 (0xFFC3) lossless JPEG header"}
    if expected_bps and sof3_info["precision"] != expected_bps:
        return {"valid": False, "reason": f"SOF3 precision={sof3_info['precision']} != expected {expected_bps}"}
    if sof3_info["width"] <= 0 or sof3_info["height"] <= 0:
        return {"valid": False, "reason": f"invalid SOF3 dimensions {sof3_info['width']}x{sof3_info['height']}"}
    if expected_w > 0 and expected_h > 0:
        sof_samples = sof3_info["width"] * sof3_info["height"] * sof3_info["components"]
        exp_samples = expected_w * expected_h
        if sof_samples < int(exp_samples * 0.90) or sof_samples > int(exp_samples * 1.15):
            return {
                "valid": False,
                "reason": f"SOF3 sample count mismatch: {sof_samples} vs RAW {expected_w}x{expected_h}={exp_samples}",
            }
    if dht_count == 0 or dht_symbols == 0:
        return {"valid": False, "reason": "missing valid DHT (0xFFC4) Huffman table"}
    if sos_info is None or entropy_start < 0:
        return {"valid": False, "reason": "missing SOS (0xFFDA) scan header"}
    if sos_info["components"] != sof3_info["components"]:
        return {"valid": False, "reason": f"SOS components={sos_info['components']} != SOF3 {sof3_info['components']}"}
    if not (1 <= sos_info["predictor"] <= 7) or sos_info["se"] != 0:
        return {"valid": False, "reason": f"invalid lossless SOS predictor={sos_info['predictor']}, se={sos_info['se']}"}

    # Require EOI (0xFFD9) near end of strip & substantial non-zero entropy payload
    tail_window = max(entropy_start, blen - 64)
    eoi_pos = buf.rfind(b"\xff\xd9", tail_window)
    if eoi_pos < 0 or eoi_pos <= entropy_start + 64:
        return {"valid": False, "reason": "missing EOI (0xFFD9) near end of lossless JPEG RAW strip"}
    entropy_len = eoi_pos - entropy_start
    sample_ent = buf[entropy_start : min(eoi_pos, entropy_start + 65536)]
    if not any(sample_ent):
        return {"valid": False, "reason": "all-zero entropy scan payload"}

    return {
        "valid": True,
        "sof3": sof3_info,
        "dht_tables": dht_count,
        "dht_symbols": dht_symbols,
        "sos": sos_info,
        "entropy_bytes": entropy_len,
        "eoi_offset": eoi_pos,
    }


def _verify_nikon_type2_nef_stream(
    data: bytes,
    offsets: List[int],
    counts: List[int],
    mn_0096: Optional[bytes],
    *,
    expected_bps: int = 14,
    expected_w: int = 0,
    expected_h: int = 0,
) -> Dict[str, Any]:
    """Strict pure-Python Nikon Type-2 14-bit Lossless Huffman-DPCM NEF bitstream validator.

    Real Nikon Z6III C2.00 `Compression=34713` NEFs store a raw Nikon Huffman-DPCM stream
    (no JPEG SOI/SOF3 wrapper) parameterized by MakerNote tag 0x0096 (`0x46`/`0x49` header +
    4x16-bit vpred + Huffman table). Validates MakerNote 0x0096 structure, compression ratio
    bounds, and 16-window bitstream entropy/non-degeneracy fail-closed.
    """
    if not offsets or len(offsets) != len(counts):
        return {"valid": False, "reason": "missing strip offsets/counts"}
    if not mn_0096 or len(mn_0096) < 10:
        return {"valid": False, "reason": "missing or truncated MakerNote 0x0096 linearization header"}
    if mn_0096[0] not in (0x46, 0x49):
        return {"valid": False, "reason": f"invalid MakerNote 0x0096 version byte 0x{mn_0096[0]:02x}"}
    vpreds = struct.unpack_from(">4H", mn_0096, 2)
    max_val = (1 << max(expected_bps, 12)) - 1
    if any(v > max_val for v in vpreds):
        return {"valid": False, "reason": f"MakerNote 0x0096 vpred out of {expected_bps}-bit range: {vpreds}"}

    file_len = len(data)
    total_bytes = 0
    for off, cnt in zip(offsets, counts):
        if off < 0 or cnt <= 0 or off + cnt > file_len:
            return {"valid": False, "reason": f"strip out of bounds: off={off}, cnt={cnt}"}
        total_bytes += cnt

    if expected_w > 0 and expected_h > 0:
        uncomp_bytes = (expected_w * expected_h * max(expected_bps, 12)) // 8
        ratio = total_bytes / float(max(uncomp_bytes, 1))
        if ratio < 0.15 or ratio > 1.05:
            return {
                "valid": False,
                "reason": f"Nikon Type-2 RAW compression ratio out of bounds: {ratio:.3f} ({total_bytes}B vs {uncomp_bytes}B)",
            }
    else:
        ratio = 0.0

    # Sample 16 evenly distributed windows across the RAW strip; reject all-zero / all-0xFF / degenerate entropy
    buf = data[offsets[0] : offsets[0] + counts[0]] if len(offsets) == 1 else b"".join(
        data[o : o + c] for o, c in zip(offsets, counts)
    )
    blen = len(buf)
    if blen < 4096:
        return {"valid": False, "reason": f"RAW bitstream too short ({blen} B)"}

    n_win = 16
    win_sz = min(8192, max(256, blen // n_win))
    min_entropy = 8.0
    max_entropy = 0.0
    zero_wins = 0
    ff_wins = 0
    for i in range(n_win):
        start = (i * (blen - win_sz)) // max(n_win - 1, 1)
        w = buf[start : start + win_sz]
        if not any(w):
            zero_wins += 1
            continue
        if all(b == 0xFF for b in w):
            ff_wins += 1
            continue
        hist = [0] * 256
        for b in w:
            hist[b] += 1
        ent = 0.0
        inv = 1.0 / len(w)
        for c in hist:
            if c:
                p = c * inv
                ent -= p * math.log2(p)
        if ent < min_entropy:
            min_entropy = ent
        if ent > max_entropy:
            max_entropy = ent

    if zero_wins > 0 or ff_wins > 0:
        return {
            "valid": False,
            "reason": f"degenerate RAW bitstream windows (zero={zero_wins}, all_ff={ff_wins})",
        }
    if min_entropy < 1.0 or max_entropy < 1.8:
        return {
            "valid": False,
            "reason": f"abnormally low RAW bitstream entropy (min={min_entropy:.2f}, max={max_entropy:.2f} bits/byte)",
        }

    return {
        "valid": True,
        "format": "nikon_type2_huffman_dpcm",
        "mn_0096_header": mn_0096[:10].hex(),
        "vpreds": list(vpreds),
        "total_bytes": total_bytes,
        "compression_ratio": round(ratio, 3),
        "min_window_entropy": round(min_entropy, 2),
        "max_window_entropy": round(max_entropy, 2),
    }


def verify_jpeg(
    path: Path,
    min_width: int = 160,
    min_height: int = 120,
    require_exif: bool = True,
) -> Dict[str, Any]:
    errors: List[str] = []
    if not path.is_file():
        return {"pass": False, "format": "jpeg", "path": str(path), "errors": ["file not found"]}
    data = path.read_bytes()
    size = len(data)
    if size < 128 or not data.startswith(b"\xff\xd8"):
        return {
            "pass": False,
            "format": "jpeg",
            "path": str(path),
            "size_bytes": size,
            "errors": ["invalid JPEG SOI header (missing 0xFFD8)"],
        }
    has_eoi = b"\xff\xd9" in data[-64:] or data.endswith(b"\xff\xd9")
    if not has_eoi:
        errors.append("missing JPEG EOI marker (0xFFD9) near end of file")

    pixel_stats: Dict[str, Any] = {}
    exif_summary: Dict[str, Any] = {}
    if not HAS_PIL:
        errors.append("PIL/Pillow not installed; cannot decode JPEG pixels")
    else:
        try:
            with Image.open(io.BytesIO(data)) as img:
                pixel_stats = _analyze_pil_image(img)
                if not pixel_stats.get("valid"):
                    errors.append(f"pixel decode failed: {pixel_stats.get('reason')}")
                else:
                    if pixel_stats["width"] < min_width or pixel_stats["height"] < min_height:
                        errors.append(
                            f"dimensions {pixel_stats['width']}x{pixel_stats['height']} below minimum {min_width}x{min_height}"
                        )
                    if not pixel_stats.get("non_black"):
                        errors.append(
                            f"image failed non-black/dynamic-range/banding check: "
                            f"nonzero={pixel_stats.get('nonzero_ratio')}, dr={pixel_stats.get('dynamic_range')}, "
                            f"std={pixel_stats.get('std_luma')}, zero_bands={pixel_stats.get('zero_bands')}"
                        )
                raw_exif = img.getexif()
                if raw_exif:
                    for tag_id, val in raw_exif.items():
                        tname = ExifTags.TAGS.get(tag_id, hex(tag_id))
                        if tname in ("Make", "Model", "DateTime", "Orientation", "Software", "ExifImageWidth", "ExifImageHeight"):
                            exif_summary[tname] = str(val).replace("\x00", "").strip()
        except Exception as exc:
            errors.append(f"PIL decode exception: {exc}")

    if require_exif and not (exif_summary.get("Make") or exif_summary.get("Model")):
        errors.append("missing EXIF Make/Model metadata")

    ok = len(errors) == 0
    return {
        "pass": ok,
        "format": "jpeg",
        "path": str(path),
        "size_bytes": size,
        "sha256": hashlib.sha256(data).hexdigest()[:16],
        "has_eoi": has_eoi,
        "pixel_stats": pixel_stats,
        "exif": exif_summary,
        "external_tools": _detect_external_tools(),
        "errors": errors,
    }


def verify_nef(
    path: Path,
    require_14bit: bool = True,
    min_raw_bytes: int = 1_000_000,
    require_dcraw: bool = True,
) -> Dict[str, Any]:
    errors: List[str] = []
    if not path.is_file():
        return {"pass": False, "format": "nef", "path": str(path), "errors": ["file not found"]}
    data = path.read_bytes()
    size = len(data)
    if size < 4096:
        return {
            "pass": False,
            "format": "nef",
            "path": str(path),
            "size_bytes": size,
            "errors": ["file too small to be a valid NEF"],
        }

    try:
        tiff = _walk_tiff(data)
    except Exception as exc:
        return {
            "pass": False,
            "format": "nef",
            "path": str(path),
            "size_bytes": size,
            "errors": [f"TIFF/IFD parse failed: {exc}"],
        }

    ifds = tiff["ifds"]
    if not ifds:
        return {"pass": False, "format": "nef", "path": str(path), "size_bytes": size, "errors": ["no IFDs found"]}

    ifd0 = ifds[0]["tags"]
    exif_summary = {
        "Make": ifd0.get(0x010F),
        "Model": ifd0.get(0x0110),
        "Software": ifd0.get(0x0131),
        "DateTime": ifd0.get(0x0132),
        "Orientation": ifd0.get(0x0112),
        "DateTimeOriginal": tiff["exif"].get(0x9003),
    }
    if not exif_summary.get("Make") or "NIKON" not in str(exif_summary["Make"]).upper():
        errors.append(f"unexpected or missing EXIF Make: {exif_summary.get('Make')!r}")
    if not exif_summary.get("Model"):
        errors.append("missing EXIF Model")

    # Find primary CFA RAW SubIFD (largest non-empty PhotometricInterpretation=32803) and embedded JPEG previews
    raw_ifd = None
    raw_area = -1
    previews: List[Tuple[int, int, int, int]] = []  # (byte_count, offset, w, h)
    for entry in ifds:
        t = entry["tags"]
        photo = t.get(0x0106)
        comp = t.get(0x0103)
        bps = t.get(0x0102)
        w = int(t.get(0x0100) or 0)
        h = int(t.get(0x0101) or 0)
        if photo == 32803 and w > 0 and h > 0:
            area = w * h
            if area > raw_area:
                raw_area = area
                raw_ifd = t
        elif raw_ifd is None and comp in (34713, 1) and isinstance(bps, int) and bps >= 12 and w > 0 and h > 0:
            raw_area = w * h
            raw_ifd = t
        j_off = t.get(0x0201)
        j_len = t.get(0x0202)
        if isinstance(j_off, int) and isinstance(j_len, int) and j_len > 1024 and j_off + j_len <= size:
            previews.append((j_len, j_off, w, h))

    raw_info: Dict[str, Any] = {}
    if raw_ifd is None:
        errors.append("no CFA RAW SubIFD (PhotometricInterpretation=32803) found")
    else:
        raw_w = raw_ifd.get(0x0100)
        raw_h = raw_ifd.get(0x0101)
        bps = raw_ifd.get(0x0102)
        comp = raw_ifd.get(0x0103)
        s_offs = raw_ifd.get(0x0111) or raw_ifd.get(0x0144)
        s_cnts = raw_ifd.get(0x0117) or raw_ifd.get(0x0145)
        if isinstance(s_offs, int):
            s_offs = [s_offs]
        if isinstance(s_cnts, int):
            s_cnts = [s_cnts]
        strip_check = _check_raw_strip_segments(data, s_offs or [], s_cnts or [])
        raw_info = {
            "width": raw_w,
            "height": raw_h,
            "bits_per_sample": bps,
            "compression": comp,
            "strip_check": strip_check,
        }
        if not raw_w or not raw_h or raw_w < 1000 or raw_h < 1000:
            errors.append(f"invalid RAW dimensions: {raw_w}x{raw_h}")
        if require_14bit and bps != 14:
            errors.append(f"expected 14-bit RAW BitsPerSample=14, got {bps}")
        if comp not in (34713, 1):
            errors.append(f"unexpected RAW Compression tag: {comp!r} (expected 34713 lossless or 1 uncompressed)")
        if not strip_check.get("valid"):
            errors.append(f"RAW strip verification failed: {strip_check}")
        elif strip_check.get("total_bytes", 0) < min_raw_bytes:
            errors.append(f"RAW payload too small: {strip_check.get('total_bytes')} < {min_raw_bytes}")

        # Enforce MakerNote 0x0096 LinearizationTable for 14-bit lossless compressed NEF
        mn_lin = tiff["makernote"].get(0x0096)
        if isinstance(mn_lin, bytes) and len(mn_lin) >= 2:
            raw_info["linearization_header_hex"] = mn_lin[:10].hex()
            raw_info["lossless14_guard"] = (mn_lin[0] in (0x46, 0x49))
        elif isinstance(mn_lin, dict) and "_bytes_offset" in mn_lin:
            lo = mn_lin["_bytes_offset"]
            hdr = data[lo : lo + 10]
            raw_info["linearization_header_hex"] = hdr.hex()
            raw_info["lossless14_guard"] = (len(hdr) >= 2 and hdr[0] in (0x46, 0x49))
        else:
            raw_info["lossless14_guard"] = False

        if require_14bit and comp == 34713 and not raw_info.get("lossless14_guard"):
            errors.append(
                f"NEF 14-bit lossless14_guard failed (MakerNote 0x0096 header={raw_info.get('linearization_header_hex')!r})"
            )

    # Independently decode largest embedded JPEG preview to verify real pixel content
    preview_stats: Dict[str, Any] = {}
    if not previews:
        errors.append("no embedded JPEG preview found in NEF")
    elif HAS_PIL:
        previews.sort(reverse=True)
        j_len, j_off, _, _ = previews[0]
        try:
            with Image.open(io.BytesIO(data[j_off : j_off + j_len])) as pimg:
                preview_stats = _analyze_pil_image(pimg)
                if not preview_stats.get("valid") or not preview_stats.get("non_black"):
                    errors.append(f"embedded JPEG preview failed pixel verification: {preview_stats}")
        except Exception as exc:
            errors.append(f"embedded JPEG preview decode failed: {exc}")
    else:
        errors.append("PIL/Pillow not installed; cannot decode embedded NEF preview")

    # Fail-closed independent RAW verification: dcraw when installed, otherwise strict pure-Python SOF3 bitstream check
    ext_tools = _detect_external_tools()
    dcraw_info: Optional[str] = None
    if ext_tools["dcraw"]:
        try:
            p = subprocess.run([ext_tools["dcraw"], "-i", "-v", str(path)], capture_output=True, text=True, timeout=15)
            dcraw_info = p.stdout.strip()[:400]
            if p.returncode != 0:
                errors.append(f"dcraw -i -v failed (rc={p.returncode}): {p.stderr.strip()[:200]}")
            else:
                p_dec = subprocess.run([ext_tools["dcraw"], "-c", "-h", str(path)], capture_output=True, timeout=30)
                if p_dec.returncode != 0 or len(p_dec.stdout) < 64 or not p_dec.stdout.startswith((b"P6", b"P5")):
                    errors.append(
                        f"dcraw -c -h RAW decode failed (rc={p_dec.returncode}, bytes={len(p_dec.stdout)}): "
                        f"{p_dec.stderr.decode('utf-8', 'replace')[:200]}"
                    )
        except Exception as exc:
            errors.append(f"dcraw execution failed: {exc}")
    elif raw_ifd is not None:
        comp = raw_ifd.get(0x0103)
        raw_w = int(raw_ifd.get(0x0100) or 0)
        raw_h = int(raw_ifd.get(0x0101) or 0)
        bps = int(raw_ifd.get(0x0102) or 0)
        s_offs = raw_ifd.get(0x0111) or raw_ifd.get(0x0144) or []
        s_cnts = raw_ifd.get(0x0117) or raw_ifd.get(0x0145) or []
        if isinstance(s_offs, int):
            s_offs = [s_offs]
        if isinstance(s_cnts, int):
            s_cnts = [s_cnts]
        if comp == 34713:
            first_bytes = data[s_offs[0] : s_offs[0] + 2] if (s_offs and s_offs[0] + 2 <= size) else b""
            if first_bytes == b"\xff\xd8":
                sof3_chk = _verify_nef_lossless_jpeg_stream(
                    data,
                    s_offs,
                    s_cnts,
                    expected_bps=(14 if require_14bit else bps),
                    expected_w=raw_w,
                    expected_h=raw_h,
                )
                raw_info["sof3_stream"] = sof3_chk
                if not sof3_chk.get("valid"):
                    errors.append(f"NEF SOF3 lossless JPEG stream verification failed: {sof3_chk.get('reason')}")
                else:
                    dcraw_info = (
                        f"python_sof3_fallback(prec={sof3_chk['sof3']['precision']}bit,"
                        f"sof={sof3_chk['sof3']['width']}x{sof3_chk['sof3']['height']}x{sof3_chk['sof3']['components']},"
                        f"dht={sof3_chk['dht_tables']},entropy={sof3_chk['entropy_bytes']}B)"
                    )
            else:
                mn_lin = tiff["makernote"].get(0x0096)
                if isinstance(mn_lin, dict) and "_bytes_offset" in mn_lin:
                    lo = mn_lin["_bytes_offset"]
                    ll = mn_lin["_bytes_len"]
                    mn_bytes: Optional[bytes] = data[lo : lo + ll]
                elif isinstance(mn_lin, bytes):
                    mn_bytes = mn_lin
                else:
                    mn_bytes = None
                t2_chk = _verify_nikon_type2_nef_stream(
                    data,
                    s_offs,
                    s_cnts,
                    mn_bytes,
                    expected_bps=(14 if require_14bit else bps),
                    expected_w=raw_w,
                    expected_h=raw_h,
                )
                raw_info["nikon_type2_stream"] = t2_chk
                if not t2_chk.get("valid"):
                    errors.append(f"NEF Nikon Type-2 RAW bitstream verification failed: {t2_chk.get('reason')}")
                else:
                    dcraw_info = (
                        f"python_nikon_type2_fallback(ratio={t2_chk['compression_ratio']},"
                        f"min_ent={t2_chk['min_window_entropy']}b/B,bytes={t2_chk['total_bytes']}B)"
                    )
        elif comp == 1:
            min_uncomp = (raw_w * raw_h * max(bps, 12)) // 8
            tot = int(raw_info.get("strip_check", {}).get("total_bytes") or 0)
            if tot < min_uncomp:
                errors.append(f"uncompressed NEF RAW payload truncated: {tot} < {min_uncomp}")
            else:
                dcraw_info = f"python_uncompressed_fallback({tot}B)"
        elif require_dcraw:
            errors.append(f"missing dcraw and unsupported RAW compression={comp!r} for Python fallback")
    elif require_dcraw:
        errors.append("missing required tool: dcraw and no valid RAW SubIFD")

    ok = len(errors) == 0
    return {
        "pass": ok,
        "format": "nef",
        "path": str(path),
        "size_bytes": size,
        "sha256": hashlib.sha256(data).hexdigest()[:16],
        "ifd_count": len(ifds),
        "exif": exif_summary,
        "raw": raw_info,
        "preview_count": len(previews),
        "preview_pixel_stats": preview_stats,
        "dcraw": dcraw_info,
        "external_tools": ext_tools,
        "errors": errors,
    }


def _walk_bmff_atoms(data: bytes, start: int, end: int, depth: int = 0) -> List[Dict[str, Any]]:
    """Pure-Python ISO BMFF / QuickTime atom walker."""
    atoms: List[Dict[str, Any]] = []
    containers = {b"moov", b"trak", b"mdia", b"minf", b"stbl", b"edts", b"udta"}
    pos = start
    while pos + 8 <= end and len(atoms) < 256:
        size, typ = struct.unpack_from(">I4s", data, pos)
        hdr_sz = 8
        if size == 1:
            if pos + 16 > end:
                break
            size = struct.unpack_from(">Q", data, pos + 8)[0]
            hdr_sz = 16
        elif size == 0:
            size = end - pos
        if size < hdr_sz or pos + size > end:
            atoms.append({"type": typ.decode("latin1", errors="replace"), "offset": pos, "size": size, "truncated": True})
            break
        node: Dict[str, Any] = {"type": typ.decode("latin1", errors="replace"), "offset": pos, "size": size}
        if typ == b"ftyp" and size >= hdr_sz + 4:
            node["brand"] = data[pos + hdr_sz : pos + hdr_sz + 4].decode("latin1", errors="replace")
        elif typ == b"stsd" and size >= hdr_sz + 16:
            node["codec"] = data[pos + hdr_sz + 12 : pos + hdr_sz + 16].decode("latin1", errors="replace")
        elif typ in containers and depth < 6:
            node["children"] = _walk_bmff_atoms(data, pos + hdr_sz, pos + size, depth + 1)
        atoms.append(node)
        pos += size
    return atoms


def _collect_atom_types(atoms: List[Dict[str, Any]]) -> Tuple[List[str], List[str]]:
    types: List[str] = []
    codecs: List[str] = []
    for a in atoms:
        types.append(a["type"])
        if "codec" in a:
            codecs.append(a["codec"])
        if "children" in a:
            ct, cc = _collect_atom_types(a["children"])
            types.extend(ct)
            codecs.extend(cc)
    return types, codecs


def verify_video(path: Path, require_audio: bool = True) -> Dict[str, Any]:
    errors: List[str] = []
    if not path.is_file():
        return {"pass": False, "format": "video", "path": str(path), "errors": ["file not found"]}
    data = path.read_bytes()
    size = len(data)
    if size < 64:
        return {"pass": False, "format": "video", "path": str(path), "size_bytes": size, "errors": ["file too small"]}

    atoms = _walk_bmff_atoms(data, 0, size)
    top_types = [a["type"] for a in atoms]
    all_types, codecs = _collect_atom_types(atoms)
    truncated = any(a.get("truncated") for a in atoms)
    if truncated:
        errors.append("truncated ISO BMFF / QuickTime atom")
    if "ftyp" not in top_types:
        errors.append(f"missing ftyp atom (top atoms={top_types})")
    if "moov" not in top_types:
        errors.append(f"missing moov atom (top atoms={top_types})")
    if "mdat" not in top_types:
        errors.append(f"missing mdat atom (top atoms={top_types})")
    else:
        mdat = next(a for a in atoms if a["type"] == "mdat")
        mdat_sample = data[mdat["offset"] + 8 : min(mdat["offset"] + mdat["size"], mdat["offset"] + 8 + 65536)]
        if mdat["size"] <= 16 or not any(mdat_sample):
            errors.append(f"mdat payload empty or all-zero (size={mdat['size']})")
    if "trak" not in all_types:
        errors.append("no trak atom inside moov")

    ext_tools = _detect_external_tools()
    ffprobe_meta: Optional[Dict[str, Any]] = None
    decoded_frame_stats: Optional[Dict[str, Any]] = None
    audio_stats: Optional[Dict[str, Any]] = None

    # Fail-closed when required MOV verification tools are missing (never degrade to PASS)
    if not ext_tools["ffprobe"]:
        errors.append("missing required tool: ffprobe (fail-closed; cannot verify video/audio streams)")
    if not ext_tools["ffmpeg"]:
        errors.append("missing required tool: ffmpeg (fail-closed; cannot decode video/audio frames)")
    if not HAS_PIL:
        errors.append("PIL/Pillow not installed (fail-closed; cannot analyze decoded video frame)")

    if ext_tools["ffprobe"]:
        try:
            probe_target = _tool_arg_path(ext_tools["ffprobe"], path)
            p = subprocess.run(
                [ext_tools["ffprobe"], "-v", "error", "-print_format", "json", "-show_format", "-show_streams", probe_target],
                capture_output=True,
                text=True,
                timeout=20,
            )
            if p.returncode != 0:
                errors.append(f"ffprobe failed (rc={p.returncode}): {p.stderr.strip()[:200]}")
            else:
                ffprobe_meta = json.loads(p.stdout)
                streams = ffprobe_meta.get("streams", [])
                vstreams = [s for s in streams if s.get("codec_type") == "video"]
                if not vstreams:
                    errors.append("ffprobe found 0 video streams")
                else:
                    vs0 = vstreams[0]
                    if int(vs0.get("width", 0)) <= 0 or int(vs0.get("height", 0)) <= 0:
                        errors.append(f"ffprobe video stream has invalid dimensions: {vs0}")
                    fmt_dur = float((ffprobe_meta.get("format") or {}).get("duration") or 0.0)
                    v_dur = float(vs0.get("duration") or 0.0)
                    nb_frames = int(vs0.get("nb_frames") or 0)
                    if fmt_dur <= 0.0 and v_dur <= 0.0 and nb_frames <= 0:
                        errors.append("ffprobe video stream has zero duration and zero frame count")
                if require_audio:
                    astreams = [s for s in streams if s.get("codec_type") == "audio"]
                    if not astreams:
                        errors.append("ffprobe found 0 audio streams (require_audio=True)")
        except Exception as exc:
            errors.append(f"ffprobe exception: {exc}")

    if ext_tools["ffmpeg"] and HAS_PIL and not errors:
        try:
            ff_target = _tool_arg_path(ext_tools["ffmpeg"], path)
            p = subprocess.run(
                [ext_tools["ffmpeg"], "-v", "error", "-i", ff_target, "-vframes", "1", "-f", "image2pipe", "-vcodec", "png", "-"],
                capture_output=True,
                timeout=20,
            )
            if p.returncode != 0 or not p.stdout:
                errors.append(f"ffmpeg first-frame decode failed (rc={p.returncode}): {p.stderr.decode('utf-8', 'replace')[:200]}")
            else:
                with Image.open(io.BytesIO(p.stdout)) as fimg:
                    decoded_frame_stats = _analyze_pil_image(fimg)
                    if not decoded_frame_stats.get("non_black"):
                        errors.append(f"decoded video frame failed non-black check: {decoded_frame_stats}")
        except Exception as exc:
            errors.append(f"ffmpeg frame decode exception: {exc}")

    if require_audio and ext_tools["ffmpeg"] and not errors:
        try:
            ff_target = _tool_arg_path(ext_tools["ffmpeg"], path)
            p_aud = subprocess.run(
                [ext_tools["ffmpeg"], "-v", "error", "-i", ff_target, "-vn", "-f", "s16le", "-acodec", "pcm_s16le", "-"],
                capture_output=True,
                timeout=20,
            )
            if p_aud.returncode != 0:
                errors.append(f"ffmpeg audio decode failed (rc={p_aud.returncode}): {p_aud.stderr.decode('utf-8', 'replace')[:200]}")
            else:
                pcm = p_aud.stdout
                n_samples = len(pcm) // 2
                if n_samples == 0:
                    errors.append("decoded audio stream has 0 PCM samples")
                    audio_stats = {"sample_count": 0, "peak_abs": 0, "rms": 0.0, "non_silent": False}
                else:
                    stride = max(1, n_samples // 48000)
                    peak = 0
                    sum_sq = 0.0
                    sampled = 0
                    for idx in range(0, n_samples, stride):
                        val = struct.unpack_from("<h", pcm, idx * 2)[0]
                        av = abs(val)
                        if av > peak:
                            peak = av
                        sum_sq += val * val
                        sampled += 1
                    rms = math.sqrt(sum_sq / max(sampled, 1))
                    non_silent = peak > 0
                    audio_stats = {
                        "sample_count": n_samples,
                        "peak_abs": peak,
                        "rms": round(rms, 2),
                        "non_silent": non_silent,
                    }
                    if not non_silent:
                        errors.append(f"decoded audio stream is completely silent (samples={n_samples}, peak=0)")
        except Exception as exc:
            errors.append(f"ffmpeg audio decode exception: {exc}")

    ok = len(errors) == 0
    return {
        "pass": ok,
        "format": "video",
        "path": str(path),
        "size_bytes": size,
        "sha256": hashlib.sha256(data).hexdigest()[:16],
        "top_atoms": top_types,
        "codecs": codecs,
        "ffprobe": ffprobe_meta,
        "decoded_frame_stats": decoded_frame_stats,
        "audio_stats": audio_stats,
        "external_tools": ext_tools,
        "errors": errors,
    }


def verify_media(path: Path, **kwargs: Any) -> Dict[str, Any]:
    ext = path.suffix.lower()
    if ext == ".nef":
        return verify_nef(path, **kwargs)
    if ext in (".jpg", ".jpeg"):
        return verify_jpeg(path, **kwargs)
    if ext in (".mov", ".mp4"):
        return verify_video(path)
    return {"pass": False, "format": "unknown", "path": str(path), "errors": [f"unsupported extension: {ext}"]}


def _make_test_jpeg(path: Path, mode: str = "valid") -> None:
    assert HAS_PIL, "PIL required for selftest"
    w, h = 320, 240
    img = Image.new("RGB", (w, h))
    px = img.load()
    for y in range(h):
        for x in range(w):
            if mode == "black":
                px[x, y] = (0, 0, 0)
            elif mode == "half_black" and y >= h // 2:
                px[x, y] = (0, 0, 0)
            else:
                px[x, y] = ((x * 255) // w, (y * 255) // h, ((x + y) * 127) // (w + h))
    exif = Image.Exif()
    exif[0x010F] = "NIKON CORPORATION"
    exif[0x0110] = "NIKON Z6_3"
    img.save(path, format="JPEG", quality=90, exif=exif.tobytes())


def _make_minimal_mov(path: Path, valid: bool = True) -> None:
    def atom(typ: bytes, payload: bytes) -> bytes:
        return struct.pack(">I4s", 8 + len(payload), typ) + payload

    ftyp = atom(b"ftyp", b"qt  \x00\x00\x00\x00qt  ")
    stsd = atom(b"stsd", b"\x00\x00\x00\x00\x00\x00\x00\x01" + struct.pack(">I4s", 16, b"hvc1") + b"\x00" * 8)
    stbl = atom(b"stbl", stsd)
    minf = atom(b"minf", stbl)
    mdia = atom(b"mdia", minf)
    trak = atom(b"trak", mdia)
    moov = atom(b"moov", trak)
    mdat = atom(b"mdat", bytes((i * 37) % 256 for i in range(4096)) if valid else b"\x00" * 4096)
    if valid:
        path.write_bytes(ftyp + moov + mdat)
    else:
        path.write_bytes(ftyp + mdat)  # missing moov + zero mdat


def run_selftest() -> Tuple[bool, List[Dict[str, Any]]]:
    checks: List[Dict[str, Any]] = []

    def rec(name: str, ok: bool, detail: str) -> None:
        checks.append({"name": name, "pass": bool(ok), "detail": detail})

    with tempfile.TemporaryDirectory(prefix="z63-media-ver-") as td:
        tmp = Path(td)
        # 1. Valid synthetic JPEG with EXIF
        j_ok = tmp / "ok.jpg"
        _make_test_jpeg(j_ok, "valid")
        r = verify_jpeg(j_ok)
        rec("jpeg_valid_pass", r["pass"] is True, f"pass={r['pass']}, dr={r.get('pixel_stats', {}).get('dynamic_range')}")

        # 2. Negative: all-black JPEG must FAIL
        j_blk = tmp / "black.jpg"
        _make_test_jpeg(j_blk, "black")
        r = verify_jpeg(j_blk)
        rec("jpeg_black_reject", r["pass"] is False, f"pass={r['pass']}, errors={r['errors'][:1]}")

        # 3. Negative: half-black banded JPEG must FAIL
        j_band = tmp / "band.jpg"
        _make_test_jpeg(j_band, "half_black")
        r = verify_jpeg(j_band)
        rec("jpeg_banding_reject", r["pass"] is False and r["pixel_stats"].get("zero_bands", 0) > 0,
            f"pass={r['pass']}, zero_bands={r['pixel_stats'].get('zero_bands')}")

        # 4. Negative: corrupt NEF header must FAIL
        n_bad = tmp / "corrupt.nef"
        n_bad.write_bytes(b"NOT_A_TIFF" * 600)
        r = verify_nef(n_bad)
        rec("nef_corrupt_reject", r["pass"] is False, f"pass={r['pass']}, errors={r['errors'][:1]}")

        # 5. Valid minimal MOV container (pure-Python atom parser; skip ffprobe mismatch if ffprobe installed)
        m_ok = tmp / "ok.mov"
        _make_minimal_mov(m_ok, valid=True)
        atoms = _walk_bmff_atoms(m_ok.read_bytes(), 0, m_ok.stat().st_size)
        all_t, codecs = _collect_atom_types(atoms)
        rec("mov_atom_parser_valid", ("ftyp" in all_t and "moov" in all_t and "mdat" in all_t and "hvc1" in codecs),
            f"atoms={all_t}, codecs={codecs}")

        # 6. Negative: broken MOV missing moov & zero mdat must FAIL
        m_bad = tmp / "bad.mov"
        _make_minimal_mov(m_bad, valid=False)
        r = verify_video(m_bad)
        rec("mov_invalid_reject", r["pass"] is False, f"pass={r['pass']}, errors={r['errors'][:2]}")

        # 7. Fail-closed: synthetic non-decodable MOV must NEVER pass verify_video (missing ffprobe/ffmpeg or decode error)
        r_synth = verify_video(m_ok)
        rec("mov_fail_closed_undecodable", r_synth["pass"] is False, f"pass={r_synth['pass']}, errors={r_synth['errors'][:2]}")

        # 8. Pure-Python NEF SOF3 (14-bit lossless JPEG) positive + negative (truncated / wrong-bit) checks
        def _build_sof3_stream(prec: int = 14, include_eoi: bool = True) -> bytes:
            sof3 = b"\xff\xc3" + struct.pack(">HBHHB", 14, prec, 1000, 1500, 2) + b"\x01\x11\x00\x02\x11\x00"
            dht_counts = bytes([1] + [0] * 15)
            dht_payload = b"\x00" + dht_counts + b"\x00"
            dht = b"\xff\xc4" + struct.pack(">H", 2 + len(dht_payload)) + dht_payload
            sos_payload = b"\x02\x01\x00\x02\x00\x01\x00\x00"
            sos = b"\xff\xda" + struct.pack(">H", 2 + len(sos_payload)) + sos_payload
            ent = bytes(((i * 53) & 0xFF) or 1 for i in range(256))
            return b"\xff\xd8" + sof3 + dht + sos + ent + (b"\xff\xd9" if include_eoi else b"")

        s_ok = _build_sof3_stream(prec=14, include_eoi=True)
        chk_ok = _verify_nef_lossless_jpeg_stream(s_ok, [0], [len(s_ok)], expected_bps=14, expected_w=3000, expected_h=1000)
        s_trunc = _build_sof3_stream(prec=14, include_eoi=False)
        chk_trunc = _verify_nef_lossless_jpeg_stream(s_trunc, [0], [len(s_trunc)], expected_bps=14, expected_w=3000, expected_h=1000)
        s_12bit = _build_sof3_stream(prec=12, include_eoi=True)
        chk_12 = _verify_nef_lossless_jpeg_stream(s_12bit, [0], [len(s_12bit)], expected_bps=14, expected_w=3000, expected_h=1000)
        rec(
            "nef_sof3_stream_valid_and_negative_reject",
            chk_ok.get("valid") is True and chk_trunc.get("valid") is False and chk_12.get("valid") is False,
            f"ok={chk_ok.get('valid')}, trunc_rej={not chk_trunc.get('valid')}, bit12_rej={not chk_12.get('valid')}",
        )

        # 9. Pure-Python Nikon Type-2 14-bit NEF bitstream positive + negative checks
        mn_ok = bytes.fromhex("46300008000800080008")
        mn_bad = bytes.fromhex("00000008000800080008")
        t2_payload = bytes(((i * 131 + (i >> 3) * 17) & 0xFF) for i in range(65536))
        t2_ok = _verify_nikon_type2_nef_stream(t2_payload, [0], [len(t2_payload)], mn_ok, expected_bps=14)
        t2_zero = _verify_nikon_type2_nef_stream(b"\x00" * 65536, [0], [65536], mn_ok, expected_bps=14)
        t2_bad_mn = _verify_nikon_type2_nef_stream(t2_payload, [0], [len(t2_payload)], mn_bad, expected_bps=14)
        rec(
            "nef_nikon_type2_stream_valid_and_negative_reject",
            t2_ok.get("valid") is True and t2_zero.get("valid") is False and t2_bad_mn.get("valid") is False,
            f"ok={t2_ok.get('valid')}, zero_rej={not t2_zero.get('valid')}, bad_mn_rej={not t2_bad_mn.get('valid')}",
        )

    return all(c["pass"] for c in checks), checks


def main() -> int:
    ap = argparse.ArgumentParser(description="Independent Z6III Pixel/EXIF/Media Verifier")
    ap.add_argument("files", nargs="*", type=Path, help="Media files (.NEF/.JPG/.MOV/.MP4) to verify")
    ap.add_argument("--selftest", action="store_true", help="Run built-in positive & negative self-tests")
    ap.add_argument("--no-require-exif", action="store_true", help="Allow JPEGs without EXIF Make/Model")
    ap.add_argument("--json", action="store_true", help="Print JSON output")
    args = ap.parse_args()

    if args.selftest:
        ok, checks = run_selftest()
        if args.json:
            print(json.dumps({"pass": ok, "checks": checks}, indent=2, ensure_ascii=False))
        else:
            for c in checks:
                print(f"[{'PASS' if c['pass'] else 'FAIL'}] {c['name']}: {c['detail']}")
            print(f"SELFTEST: {'PASS' if ok else 'FAIL'} ({sum(c['pass'] for c in checks)}/{len(checks)})")
        return 0 if ok else 1

    if not args.files:
        ap.error("Provide at least one media file or --selftest")

    results = []
    for fp in args.files:
        kw: Dict[str, Any] = {}
        if fp.suffix.lower() in (".jpg", ".jpeg") and args.no_require_exif:
            kw["require_exif"] = False
        results.append(verify_media(fp, **kw))

    overall = all(r["pass"] for r in results)
    if args.json:
        print(json.dumps({"pass": overall, "results": results}, indent=2, ensure_ascii=False))
    else:
        for r in results:
            tag = "PASS" if r["pass"] else "FAIL"
            err = f" | errors={r['errors']}" if r.get("errors") else ""
            print(f"[{tag}] {r['format'].upper()} {r['path']} ({r.get('size_bytes', 0)} B){err}")
    return 0 if overall else 1


if __name__ == "__main__":
    sys.exit(main())
