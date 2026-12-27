#!/usr/bin/env python3
"""
tools/sim/eval_delta_e2000.py

Exact CIEDE2000 (Sharma, Wu & Dalal 2005) color-difference evaluator for
FMV/render color-matrix verification (M2.9 / P1-23).

Supports:
  - Binary PPM (P6, 8-bit/16-bit) and ASCII PPM (P3) with zero external deps.
  - PNG (via Pillow if installed, or pure-stdlib fallback for non-interlaced RGB/RGBA 8-bit).
  - JSON summary with mean/max/p95 ΔE2000 and pass/fail against threshold (default < 2.0).
  - --self-test: Sharma, Wu & Dalal (2005) Table 1 reference pairs (< 1e-4) +
                 BT.709 vs BT.601 color-bar fault-injection CLI check.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import struct
import sys
import tempfile
import zlib
from pathlib import Path
from typing import Iterable, List, Optional, Sequence, Tuple

LabTuple = Tuple[float, float, float]
RgbTuple = Tuple[int, int, int]

# CIE D65 2-degree reference white (Y = 100)
_D65_XN = 95.047
_D65_YN = 100.000
_D65_ZN = 108.883

_EPSILON = 216.0 / 24389.0  # (6/29)^3
_KAPPA = 24389.0 / 27.0     # (29/3)^3
_POW25_7 = 25.0 ** 7


def _srgb_channel_to_linear(v: float) -> float:
    if v <= 0.04045:
        return v / 12.92
    return ((v + 0.055) / 1.055) ** 2.4


def rgb_to_lab(r: float, g: float, b: float, normalized: bool = False) -> LabTuple:
    """Convert sRGB (0..255 by default, or 0..1 when normalized=True) to CIELAB (D65)."""
    if not normalized:
        r /= 255.0
        g /= 255.0
        b /= 255.0

    r = max(0.0, min(1.0, r))
    g = max(0.0, min(1.0, g))
    b = max(0.0, min(1.0, b))

    rl = _srgb_channel_to_linear(r)
    gl = _srgb_channel_to_linear(g)
    bl = _srgb_channel_to_linear(b)

    # sRGB -> XYZ (D65, Y=100)
    x = 100.0 * (0.4124564 * rl + 0.3575761 * gl + 0.1804375 * bl)
    y = 100.0 * (0.2126729 * rl + 0.7151522 * gl + 0.0721750 * bl)
    z = 100.0 * (0.0193339 * rl + 0.1191920 * gl + 0.9503041 * bl)

    def _f(t: float) -> float:
        if t > _EPSILON:
            return t ** (1.0 / 3.0)
        return (_KAPPA * t + 16.0) / 116.0

    fx = _f(x / _D65_XN)
    fy = _f(y / _D65_YN)
    fz = _f(z / _D65_ZN)

    l_star = 116.0 * fy - 16.0
    a_star = 500.0 * (fx - fy)
    b_star = 200.0 * (fy - fz)
    return (l_star, a_star, b_star)


def delta_e2000(
    lab1: LabTuple,
    lab2: LabTuple,
    k_l: float = 1.0,
    k_c: float = 1.0,
    k_h: float = 1.0,
) -> float:
    """Exact CIEDE2000 formula per Sharma, Wu & Dalal (2005)."""
    l1, a1, b1 = lab1
    l2, a2, b2 = lab2

    c1 = math.hypot(a1, b1)
    c2 = math.hypot(a2, b2)
    c_bar = 0.5 * (c1 + c2)
    c_bar7 = c_bar ** 7
    g = 0.5 * (1.0 - math.sqrt(c_bar7 / (c_bar7 + _POW25_7)))

    a1p = (1.0 + g) * a1
    a2p = (1.0 + g) * a2

    c1p = math.hypot(a1p, b1)
    c2p = math.hypot(a2p, b2)

    def _hp_deg(ap: float, bp: float) -> float:
        if ap == 0.0 and bp == 0.0:
            return 0.0
        deg = math.degrees(math.atan2(bp, ap))
        return deg + 360.0 if deg < 0.0 else deg

    h1p = _hp_deg(a1p, b1)
    h2p = _hp_deg(a2p, b2)

    d_lp = l2 - l1
    d_cp = c2p - c1p

    prod_cp = c1p * c2p
    if prod_cp == 0.0:
        d_hp_deg = 0.0
    else:
        dh = h2p - h1p
        if abs(dh) <= 180.0:
            d_hp_deg = dh
        elif dh > 180.0:
            d_hp_deg = dh - 360.0
        else:
            d_hp_deg = dh + 360.0

    d_hp = 2.0 * math.sqrt(prod_cp) * math.sin(math.radians(0.5 * d_hp_deg))

    l_bar_p = 0.5 * (l1 + l2)
    c_bar_p = 0.5 * (c1p + c2p)

    if prod_cp == 0.0:
        h_bar_p = h1p + h2p
    else:
        abs_dh = abs(h1p - h2p)
        if abs_dh <= 180.0:
            h_bar_p = 0.5 * (h1p + h2p)
        elif (h1p + h2p) < 360.0:
            h_bar_p = 0.5 * (h1p + h2p + 360.0)
        else:
            h_bar_p = 0.5 * (h1p + h2p - 360.0)

    t = (
        1.0
        - 0.17 * math.cos(math.radians(h_bar_p - 30.0))
        + 0.24 * math.cos(math.radians(2.0 * h_bar_p))
        + 0.32 * math.cos(math.radians(3.0 * h_bar_p + 6.0))
        - 0.20 * math.cos(math.radians(4.0 * h_bar_p - 63.0))
    )

    d_theta = 30.0 * math.exp(-(((h_bar_p - 275.0) / 25.0) ** 2))
    c_bar_p7 = c_bar_p ** 7
    r_c = 2.0 * math.sqrt(c_bar_p7 / (c_bar_p7 + _POW25_7))
    l_diff_sq = (l_bar_p - 50.0) ** 2
    s_l = 1.0 + (0.015 * l_diff_sq) / math.sqrt(20.0 + l_diff_sq)
    s_c = 1.0 + 0.045 * c_bar_p
    s_h = 1.0 + 0.015 * c_bar_p * t
    r_t = -math.sin(math.radians(2.0 * d_theta)) * r_c

    tl = d_lp / (k_l * s_l)
    tc = d_cp / (k_c * s_c)
    th = d_hp / (k_h * s_h)

    return math.sqrt(max(0.0, tl * tl + tc * tc + th * th + r_t * tc * th))


def _load_ppm(path: Path) -> Tuple[int, int, List[RgbTuple]]:
    data = path.read_bytes()
    idx = 0
    n = len(data)

    def _next_token() -> bytes:
        nonlocal idx
        while idx < n:
            b = data[idx]
            if b in b" \t\r\n":
                idx += 1
            elif b == ord("#"):
                while idx < n and data[idx] != ord("\n"):
                    idx += 1
            else:
                break
        start = idx
        while idx < n and data[idx] not in b" \t\r\n#":
            idx += 1
        return data[start:idx]

    magic = _next_token()
    if magic not in (b"P6", b"P3"):
        raise ValueError(f"{path}: unsupported PPM magic {magic!r}")
    width = int(_next_token())
    height = int(_next_token())
    maxval = int(_next_token())
    if width <= 0 or height <= 0 or maxval <= 0 or maxval > 65535:
        raise ValueError(f"{path}: invalid PPM header {width}x{height} maxval={maxval}")

    pixels: List[RgbTuple] = []
    if magic == b"P6":
        if idx < n and data[idx] in b" \t\r\n":
            idx += 1
        raw = data[idx:]
        if maxval <= 255:
            expected = width * height * 3
            if len(raw) < expected:
                raise ValueError(f"{path}: truncated P6 data ({len(raw)} < {expected})")
            scale = 255.0 / maxval
            for p in range(0, expected, 3):
                pixels.append((
                    int(round(raw[p] * scale)),
                    int(round(raw[p + 1] * scale)),
                    int(round(raw[p + 2] * scale)),
                ))
        else:
            expected = width * height * 6
            if len(raw) < expected:
                raise ValueError(f"{path}: truncated 16-bit P6 data")
            scale = 255.0 / maxval
            for p in range(0, expected, 6):
                r16, g16, b16 = struct.unpack_from(">HHH", raw, p)
                pixels.append((
                    int(round(r16 * scale)),
                    int(round(g16 * scale)),
                    int(round(b16 * scale)),
                ))
    else:
        scale = 255.0 / maxval
        count = width * height
        for _ in range(count):
            r = int(round(int(_next_token()) * scale))
            g = int(round(int(_next_token()) * scale))
            b = int(round(int(_next_token()) * scale))
            pixels.append((r, g, b))
    return width, height, pixels


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def _load_png_stdlib(path: Path) -> Tuple[int, int, List[RgbTuple]]:
    data = path.read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{path}: invalid PNG signature")
    pos = 8
    width = height = bit_depth = color_type = interlace = 0
    idat = bytearray()
    while pos + 8 <= len(data):
        length, ctype = struct.unpack_from(">I4s", data, pos)
        pos += 8
        chunk = data[pos:pos + length]
        pos += length + 4
        if ctype == b"IHDR":
            width, height, bit_depth, color_type, comp, flt, interlace = struct.unpack(">IIBBBBB", chunk)
            if comp != 0 or flt != 0 or interlace != 0:
                raise ValueError(f"{path}: unsupported PNG flags (interlace={interlace})")
            if bit_depth != 8 or color_type not in (2, 6):
                raise ValueError(f"{path}: stdlib PNG supports 8-bit RGB/RGBA only (depth={bit_depth}, type={color_type})")
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break

    bpp = 3 if color_type == 2 else 4
    stride = width * bpp
    raw = zlib.decompress(bytes(idat))
    if len(raw) < height * (stride + 1):
        raise ValueError(f"{path}: truncated PNG pixel data")

    prev = bytearray(stride)
    pixels: List[RgbTuple] = []
    offset = 0
    for _ in range(height):
        ftype = raw[offset]
        offset += 1
        row = bytearray(raw[offset:offset + stride])
        offset += stride
        if ftype == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                up = prev[i]
                up_left = prev[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + _paeth(left, up, up_left)) & 0xFF
        elif ftype != 0:
            raise ValueError(f"{path}: unsupported PNG filter {ftype}")
        for x in range(0, stride, bpp):
            pixels.append((row[x], row[x + 1], row[x + 2]))
        prev = row
    return width, height, pixels


def load_image_rgb(path: Path) -> Tuple[int, int, List[RgbTuple]]:
    suffix = path.suffix.lower()
    if suffix == ".ppm":
        return _load_ppm(path)
    if suffix == ".png":
        try:
            from PIL import Image  # type: ignore

            with Image.open(path) as im:
                rgb = im.convert("RGB")
                w, h = rgb.size
                return w, h, list(rgb.getdata())
        except ImportError:
            return _load_png_stdlib(path)
    # Probe magic bytes
    head = path.read_bytes()[:8]
    if head.startswith(b"P6") or head.startswith(b"P3"):
        return _load_ppm(path)
    if head == b"\x89PNG\r\n\x1a\n":
        return _load_png_stdlib(path)
    raise ValueError(f"{path}: unsupported image format")


def write_ppm_p6(path: Path, width: int, height: int, pixels: Sequence[RgbTuple]) -> None:
    if len(pixels) != width * height:
        raise ValueError("pixel count mismatch")
    header = f"P6\n{width} {height}\n255\n".encode("ascii")
    buf = bytearray(width * height * 3)
    for i, (r, g, b) in enumerate(pixels):
        j = i * 3
        buf[j] = max(0, min(255, int(r)))
        buf[j + 1] = max(0, min(255, int(g)))
        buf[j + 2] = max(0, min(255, int(b)))
    path.write_bytes(header + bytes(buf))


def _percentile(sorted_vals: Sequence[float], pct: float) -> float:
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return sorted_vals[0]
    pos = (pct / 100.0) * (len(sorted_vals) - 1)
    lo = int(math.floor(pos))
    hi = min(len(sorted_vals) - 1, lo + 1)
    frac = pos - lo
    return sorted_vals[lo] * (1.0 - frac) + sorted_vals[hi] * frac


def evaluate_pixel_pairs(
    ref_pixels: Sequence[RgbTuple],
    cand_pixels: Sequence[RgbTuple],
    threshold: float = 2.0,
    sample_step: int = 1,
) -> dict:
    if len(ref_pixels) != len(cand_pixels):
        raise ValueError(f"pixel count mismatch: ref={len(ref_pixels)} cand={len(cand_pixels)}")
    if sample_step < 1:
        sample_step = 1

    diffs: List[float] = []
    lab_cache: dict[RgbTuple, LabTuple] = {}

    for i in range(0, len(ref_pixels), sample_step):
        p1 = ref_pixels[i]
        p2 = cand_pixels[i]
        if p1 == p2:
            diffs.append(0.0)
            continue
        lab1 = lab_cache.get(p1)
        if lab1 is None:
            lab1 = rgb_to_lab(p1[0], p1[1], p1[2])
            lab_cache[p1] = lab1
        lab2 = lab_cache.get(p2)
        if lab2 is None:
            lab2 = rgb_to_lab(p2[0], p2[1], p2[2])
            lab_cache[p2] = lab2
        diffs.append(delta_e2000(lab1, lab2))

    if not diffs:
        raise ValueError("no pixels evaluated")

    diffs.sort()
    mean_val = sum(diffs) / len(diffs)
    max_val = diffs[-1]
    p95_val = _percentile(diffs, 95.0)
    passed = mean_val < threshold

    return {
        "mean_de2000": round(mean_val, 6),
        "max_de2000": round(max_val, 6),
        "p95_de2000": round(p95_val, 6),
        "pixel_count": len(diffs),
        "threshold": threshold,
        "pass": passed,
    }


def evaluate_images(
    ref_path: Path,
    cand_path: Path,
    threshold: float = 2.0,
    sample_step: int = 1,
) -> dict:
    w1, h1, p1 = load_image_rgb(ref_path)
    w2, h2, p2 = load_image_rgb(cand_path)
    if (w1, h1) != (w2, h2):
        raise ValueError(f"image dimension mismatch: {w1}x{h1} vs {w2}x{h2}")
    res = evaluate_pixel_pairs(p1, p2, threshold=threshold, sample_step=sample_step)
    res["width"] = w1
    res["height"] = h1
    res["ref"] = str(ref_path)
    res["cand"] = str(cand_path)
    return res


# Published reference pairs from Sharma, Wu & Dalal (2005), Table 1 (kL=kC=kH=1).
SHARMA_2005_PAIRS: List[Tuple[LabTuple, LabTuple, float]] = [
    ((50.0000, 2.6772, -79.7751), (50.0000, 0.0000, -82.7485), 2.0425),
    ((50.0000, 3.1571, -77.2803), (50.0000, 0.0000, -82.7485), 2.8615),
    ((50.0000, 2.8361, -74.0200), (50.0000, 0.0000, -82.7485), 3.4412),
    ((50.0000, -1.3802, -84.2814), (50.0000, 0.0000, -82.7485), 1.0000),
    ((50.0000, -1.1848, -84.8006), (50.0000, 0.0000, -82.7485), 1.0000),
    ((50.0000, -0.9009, -85.5211), (50.0000, 0.0000, -82.7485), 1.0000),
    ((50.0000, 0.0000, 0.0000), (50.0000, -1.0000, 2.0000), 2.3669),
    ((50.0000, -1.0000, 2.0000), (50.0000, 0.0000, 0.0000), 2.3669),
    ((50.0000, 2.4900, -0.0010), (50.0000, -2.4900, 0.0009), 7.1792),
    ((50.0000, 2.4900, -0.0010), (50.0000, -2.4900, 0.0010), 7.1792),
    ((50.0000, 2.4900, -0.0010), (50.0000, -2.4900, 0.0011), 7.2195),
    ((50.0000, 2.4900, -0.0010), (50.0000, -2.4900, 0.0012), 7.2195),
    ((50.0000, -0.0010, 2.4900), (50.0000, 0.0009, -2.4900), 4.8045),
    ((50.0000, -0.0010, 2.4900), (50.0000, 0.0011, -2.4900), 4.7461),
    ((50.0000, 2.5000, 0.0000), (50.0000, 0.0000, -2.5000), 4.3065),
    ((50.0000, 2.5000, 0.0000), (73.0000, 25.0000, -18.0000), 27.1492),
    ((50.0000, 2.5000, 0.0000), (61.0000, -5.0000, 29.0000), 22.8977),
    ((50.0000, 2.5000, 0.0000), (56.0000, -27.0000, -3.0000), 31.9030),
    ((50.0000, 2.5000, 0.0000), (58.0000, 24.0000, 15.0000), 19.4535),
    ((50.0000, 2.5000, 0.0000), (50.0000, 3.1736, 0.5854), 1.0000),
    ((50.0000, 2.5000, 0.0000), (50.0000, 3.2972, 0.0000), 1.0000),
    ((50.0000, 2.5000, 0.0000), (50.0000, 1.8634, 0.5757), 1.0000),
    ((50.0000, 2.5000, 0.0000), (50.0000, 3.2592, 0.3350), 1.0000),
    ((60.2574, -34.0099, 36.2677), (60.4626, -34.1751, 39.4387), 1.2644),
    ((63.0109, -31.0961, -5.8663), (62.8187, -29.7946, -4.0864), 1.2630),
    ((61.2901, 3.7196, -5.3901), (61.4292, 2.2480, -4.9620), 1.8731),
    ((35.0831, -44.1164, 3.7933), (35.0232, -40.0716, 1.5901), 1.8645),
    ((22.7233, 20.0904, -46.6940), (23.0331, 14.9730, -42.5619), 2.0373),
    ((36.4612, 47.8580, 18.3852), (36.2715, 50.5065, 21.2231), 1.4146),
    ((90.8027, -2.0831, 1.4410), (91.1528, -1.6435, 0.0447), 1.4441),
    ((90.9257, -0.5406, -0.9208), (88.6381, -0.8985, -0.7239), 1.5381),
    ((6.7747, -0.2908, -2.4247), (5.8714, -0.0985, -2.2286), 0.6377),
    ((2.0776, 0.0795, -1.1350), (0.9033, -0.0636, -0.5514), 0.9082),
]


def _rgb_to_ycbcr_full(r: int, g: int, b: int, kr: float, kb: float) -> Tuple[float, float, float]:
    kg = 1.0 - kr - kb
    rf, gf, bf = r / 255.0, g / 255.0, b / 255.0
    y = kr * rf + kg * gf + kb * bf
    cb = (bf - y) / (2.0 * (1.0 - kb))
    cr = (rf - y) / (2.0 * (1.0 - kr))
    return y, cb, cr


def _ycbcr_to_rgb_full(y: float, cb: float, cr: float, kr: float, kb: float) -> RgbTuple:
    kg = 1.0 - kr - kb
    r = y + 2.0 * (1.0 - kr) * cr
    b = y + 2.0 * (1.0 - kb) * cb
    g = (y - kr * r - kb * b) / kg
    return (
        int(round(max(0.0, min(1.0, r)) * 255.0)),
        int(round(max(0.0, min(1.0, g)) * 255.0)),
        int(round(max(0.0, min(1.0, b)) * 255.0)),
    )


def run_self_test() -> int:
    # 1. Sharma, Wu & Dalal (2005) Table 1 CIEDE2000 reference pairs (< 1e-4)
    max_err = 0.0
    for idx, (lab1, lab2, expected) in enumerate(SHARMA_2005_PAIRS, start=1):
        got = delta_e2000(lab1, lab2)
        err = abs(got - expected)
        max_err = max(max_err, err)
        if err >= 1e-4:
            print(
                f"FAIL Sharma pair #{idx}: got={got:.6f} expected={expected:.4f} err={err:.6f}",
                file=sys.stderr,
            )
            return 1

    # 2. Fault-injection: 75% SMPTE color bars encoded BT.709, decoded BT.709 vs BT.601
    bars: List[RgbTuple] = [
        (191, 191, 191),  # White (75%)
        (191, 191, 0),    # Yellow
        (0, 191, 191),    # Cyan
        (0, 191, 0),      # Green
        (191, 0, 191),    # Magenta
        (191, 0, 0),      # Red
        (0, 0, 191),      # Blue
        (16, 16, 16),     # Black
    ]
    bar_w, bar_h = 8, 8
    ref_pixels: List[RgbTuple] = []
    ok_pixels: List[RgbTuple] = []
    bad_pixels: List[RgbTuple] = []
    for _y in range(bar_h):
        for rgb in bars:
            for _x in range(bar_w):
                ref_pixels.append(rgb)
                y709, cb709, cr709 = _rgb_to_ycbcr_full(rgb[0], rgb[1], rgb[2], 0.2126, 0.0722)
                ok_pixels.append(_ycbcr_to_rgb_full(y709, cb709, cr709, 0.2126, 0.0722))
                bad_pixels.append(_ycbcr_to_rgb_full(y709, cb709, cr709, 0.2990, 0.1140))

    width = len(bars) * bar_w
    height = bar_h
    with tempfile.TemporaryDirectory(prefix="dw8_de2000_") as td:
        p_ref = Path(td) / "ref.ppm"
        p_ok = Path(td) / "ok_709.ppm"
        p_bad = Path(td) / "bad_601.ppm"
        write_ppm_p6(p_ref, width, height, ref_pixels)
        write_ppm_p6(p_ok, width, height, ok_pixels)
        write_ppm_p6(p_bad, width, height, bad_pixels)

        res_ok = evaluate_images(p_ref, p_ok, threshold=2.0)
        res_bad = evaluate_images(p_ref, p_bad, threshold=2.0)

    if not res_ok["pass"] or res_ok["mean_de2000"] >= 0.5:
        print(f"FAIL correct BT.709 matrix check: {res_ok}", file=sys.stderr)
        return 1
    if res_bad["pass"] or res_bad["mean_de2000"] <= 2.0:
        print(f"FAIL fault-injection BT.601 mismatch check: {res_bad}", file=sys.stderr)
        return 1

    print(json.dumps({
        "self_test": "PASS",
        "sharma_pairs_checked": len(SHARMA_2005_PAIRS),
        "sharma_max_abs_err": round(max_err, 7),
        "bt709_correct_mean_de2000": res_ok["mean_de2000"],
        "bt601_wrong_mean_de2000": res_bad["mean_de2000"],
        "bt601_wrong_pass": res_bad["pass"],
    }, indent=2))
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="CIEDE2000 image pair evaluator (M2.9)")
    parser.add_argument("--self-test", action="store_true", help="Run Sharma 2005 & fault-injection tests")
    parser.add_argument("--ref", type=Path, help="Reference image path (PPM/PNG)")
    parser.add_argument("--cand", type=Path, help="Candidate image path (PPM/PNG)")
    parser.add_argument("--threshold", type=float, default=2.0, help="Mean ΔE2000 pass threshold (default: 2.0)")
    parser.add_argument("--sample-step", type=int, default=1, help="Pixel sampling stride (default: 1)")
    parser.add_argument("--json-out", type=Path, help="Optional JSON output file path")
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()

    if not args.ref or not args.cand:
        parser.error("--ref and --cand are required unless --self-test is passed")

    result = evaluate_images(
        args.ref,
        args.cand,
        threshold=args.threshold,
        sample_step=args.sample_step,
    )
    payload = json.dumps(result, indent=2)
    if args.json_out:
        args.json_out.write_text(payload + "\n", encoding="utf-8")
    print(payload)
    return 0 if result["pass"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
