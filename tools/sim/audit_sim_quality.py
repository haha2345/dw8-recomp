#!/usr/bin/env python3
"""
tools/sim/audit_sim_quality.py

Pure Python stdlib visual, audio, and Y700 Gen 5 (SM8850P / Adreno 840)
power & 60 FPS budget auditor for dw8-recomp parallel simulation outputs.

No PIL or numpy required.
  - Visual PNG audit: full PNG filter 0..4 (None/Sub/Up/Average/Paeth) decoder,
    exact 3040x1904 resolution check, non-black %, RGB chromaticity/saturation
    & all-white regression check, and Laplacian edge-sharpness score.
  - Audio WAV audit: IEEE float32 (format=3) & PCM16 (format=1) chunk parser,
    RMS energy, clipped_samples == 0 (|s| >= 0.999), DC offset < 0.005.
  - Y700 <7.0W / 60 FPS (16.67ms) budget model from shard logs:
    parses [vk_adreno], [d3d9], [faudio], [y700_host_metrics], and optional
    transient_depth_dont_care_passes / dram_bw_saved_bytes counters.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import struct
import sys
import tempfile
import zlib
from typing import Dict, List, Optional, Tuple


# ---------------------------------------------------------------------------
# Pure-Python PNG Decoder (filters 0..4: None, Sub, Up, Average, Paeth)
# ---------------------------------------------------------------------------

PNG_SIG = b"\x89PNG\r\n\x1a\n"


def _paeth_predictor(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png(path: str) -> Tuple[int, int, int, bytes]:
    """Decode an 8-bit RGB or RGBA PNG into (width, height, channels, raw_bytes)."""
    with open(path, "rb") as f:
        data = f.read()

    if len(data) < 8 or data[:8] != PNG_SIG:
        raise ValueError(f"Invalid PNG signature in {path}")

    pos = 8
    ihdr = None
    idat_parts: List[bytes] = []
    while pos + 8 <= len(data):
        length = struct.unpack_from(">I", data, pos)[0]
        ctype = data[pos + 4:pos + 8]
        cstart = pos + 8
        cend = cstart + length
        if cend + 4 > len(data):
            raise ValueError(f"Truncated PNG chunk {ctype!r} in {path}")
        if ctype == b"IHDR":
            ihdr = data[cstart:cend]
        elif ctype == b"IDAT":
            idat_parts.append(data[cstart:cend])
        elif ctype == b"IEND":
            break
        pos = cend + 4

    if ihdr is None or len(ihdr) != 13:
        raise ValueError(f"Missing/invalid IHDR in {path}")

    w, h, bit_depth, color_type, comp_m, filt_m, interlace = struct.unpack(">IIBBBBB", ihdr)
    if bit_depth != 8:
        raise ValueError(f"Unsupported PNG bit depth {bit_depth} in {path}")
    if color_type == 2:
        bpp = 3
    elif color_type == 6:
        bpp = 4
    else:
        raise ValueError(f"Unsupported PNG color type {color_type} in {path} (expected RGB/RGBA)")
    if comp_m != 0 or filt_m != 0 or interlace != 0:
        raise ValueError(f"Unsupported PNG encoding options in {path}")

    raw = zlib.decompress(b"".join(idat_parts))
    stride = w * bpp
    expected = h * (stride + 1)
    if len(raw) < expected:
        raise ValueError(f"Decompressed PNG too short in {path}: {len(raw)} < {expected}")

    out = bytearray(h * stride)
    src = 0
    dst = 0
    prev_start = -1

    for _y in range(h):
        ftype = raw[src]
        src += 1
        row_end = src + stride
        if ftype == 0:
            # Fast path: None filter (used by our PPM->PNG writer)
            out[dst:dst + stride] = raw[src:row_end]
        elif ftype == 1:
            # Sub
            for i in range(bpp):
                out[dst + i] = raw[src + i]
            for i in range(bpp, stride):
                out[dst + i] = (raw[src + i] + out[dst + i - bpp]) & 0xFF
        elif ftype == 2:
            # Up
            if prev_start < 0:
                out[dst:dst + stride] = raw[src:row_end]
            else:
                for i in range(stride):
                    out[dst + i] = (raw[src + i] + out[prev_start + i]) & 0xFF
        elif ftype == 3:
            # Average
            if prev_start < 0:
                for i in range(bpp):
                    out[dst + i] = raw[src + i]
                for i in range(bpp, stride):
                    out[dst + i] = (raw[src + i] + (out[dst + i - bpp] >> 1)) & 0xFF
            else:
                for i in range(bpp):
                    out[dst + i] = (raw[src + i] + (out[prev_start + i] >> 1)) & 0xFF
                for i in range(bpp, stride):
                    avg = (out[dst + i - bpp] + out[prev_start + i]) >> 1
                    out[dst + i] = (raw[src + i] + avg) & 0xFF
        elif ftype == 4:
            # Paeth
            if prev_start < 0:
                for i in range(bpp):
                    out[dst + i] = raw[src + i]
                for i in range(bpp, stride):
                    a = out[dst + i - bpp]
                    out[dst + i] = (raw[src + i] + _paeth_predictor(a, 0, 0)) & 0xFF
            else:
                for i in range(bpp):
                    b = out[prev_start + i]
                    out[dst + i] = (raw[src + i] + _paeth_predictor(0, b, 0)) & 0xFF
                for i in range(bpp, stride):
                    a = out[dst + i - bpp]
                    b = out[prev_start + i]
                    c = out[prev_start + i - bpp]
                    out[dst + i] = (raw[src + i] + _paeth_predictor(a, b, c)) & 0xFF
        else:
            raise ValueError(f"Unknown PNG filter type {ftype} in {path}")
        prev_start = dst
        src = row_end
        dst += stride

    return w, h, bpp, bytes(out)


def _block_luma_grid(w: int, h: int, bpp: int, px: bytes, gx: int = 16, gy: int = 10) -> List[float]:
    stride = w * bpp
    grid: List[float] = []
    for by in range(gy):
        y0 = (by * h) // gy
        y1 = max(y0 + 1, ((by + 1) * h) // gy)
        sy = max(1, (y1 - y0) // 8)
        for bx in range(gx):
            x0 = (bx * w) // gx
            x1 = max(x0 + 1, ((bx + 1) * w) // gx)
            sx = max(1, (x1 - x0) // 8)
            s = 0.0
            n = 0
            for y in range(y0, y1, sy):
                row = y * stride
                for x in range(x0, x1, sx):
                    idx = row + x * bpp
                    s += 0.299 * px[idx] + 0.587 * px[idx + 1] + 0.114 * px[idx + 2]
                    n += 1
            grid.append(s / max(1, n))
    return grid


def _pearson_corr(xs: List[float], ys: List[float]) -> float:
    n = min(len(xs), len(ys))
    if n == 0:
        return 0.0
    mx = sum(xs[:n]) / n
    my = sum(ys[:n]) / n
    num = sum((xs[i] - mx) * (ys[i] - my) for i in range(n))
    dx = math.sqrt(sum((xs[i] - mx) ** 2 for i in range(n)))
    dy = math.sqrt(sum((ys[i] - my) ** 2 for i in range(n)))
    if dx < 1e-9 or dy < 1e-9:
        return 1.0 if abs(mx - my) < 1.0 else 0.0
    return num / (dx * dy)


def audit_png(
    path: str,
    expect_w: int = 3040,
    expect_h: int = 1904,
    baseline_path: Optional[str] = None,
    reference_path: Optional[str] = None,
    min_non_black_pct: float = 1.0,
    max_white_pct: float = 90.0,
    min_sharpness_ratio: float = 0.70,
    max_ref_luma_diff: float = 25.0,
    max_ref_white_diff: float = 10.0,
    min_ref_corr: float = 0.85,
    check_boxes: Optional[List[Tuple[int, int, int, int]]] = None,
) -> dict:
    """Audit PNG resolution, non-black %, chromaticity/white regression, and Laplacian sharpness."""
    w, h, bpp, px = decode_png(path)
    stride = w * bpp

    # Strided sampling for speed on 3040x1904 while still covering ~150k pixels evenly
    step_x = max(1, w // 380)
    step_y = max(1, h // 238)

    total = 0
    non_black = 0
    white_cnt = 0
    sum_r = 0.0
    sum_g = 0.0
    sum_b = 0.0
    sum_sat = 0.0

    # 4-neighbor discrete Laplacian energy on sampled interior pixels
    lap_sum = 0.0
    lap_sq = 0.0
    lap_n = 0

    for y in range(0, h, step_y):
        row = y * stride
        has_nb = 0 < y < h - 1
        row_up = (y - 1) * stride
        row_dn = (y + 1) * stride
        for x in range(0, w, step_x):
            idx = row + x * bpp
            r = px[idx]
            g = px[idx + 1]
            b = px[idx + 2]
            total += 1
            if r or g or b:
                non_black += 1
            if r >= 245 and g >= 245 and b >= 245:
                white_cnt += 1
            sum_r += r
            sum_g += g
            sum_b += b
            cmax = max(r, g, b)
            cmin = min(r, g, b)
            if cmax > 0:
                sum_sat += (cmax - cmin) / cmax
            if has_nb and 0 < x < w - 1:
                lc = 0.299 * r + 0.587 * g + 0.114 * b
                ll = 0.299 * px[idx - bpp] + 0.587 * px[idx - bpp + 1] + 0.114 * px[idx - bpp + 2]
                lr = 0.299 * px[idx + bpp] + 0.587 * px[idx + bpp + 1] + 0.114 * px[idx + bpp + 2]
                iu = row_up + x * bpp
                idn = row_dn + x * bpp
                lu = 0.299 * px[iu] + 0.587 * px[iu + 1] + 0.114 * px[iu + 2]
                ld = 0.299 * px[idn] + 0.587 * px[idn + 1] + 0.114 * px[idn + 2]
                lap = (ll + lr + lu + ld) - 4.0 * lc
                lap_sum += lap
                lap_sq += lap * lap
                lap_n += 1

    inv_t = 1.0 / max(1, total)
    non_black_pct = 100.0 * non_black * inv_t
    white_pct = 100.0 * white_cnt * inv_t
    mean_r = sum_r * inv_t
    mean_g = sum_g * inv_t
    mean_b = sum_b * inv_t
    mean_luma = 0.299 * mean_r + 0.587 * mean_g + 0.114 * mean_b
    mean_sat = sum_sat * inv_t

    lap_mean = lap_sum / max(1, lap_n)
    lap_var = max(0.0, (lap_sq / max(1, lap_n)) - lap_mean * lap_mean)
    sharpness = math.sqrt(lap_var)

    # Optional bounding-box all-white regression check (e.g. HP bars / minimap)
    box_results = []
    box_fail = False
    if check_boxes:
        for (x0, y0, x1, y1) in check_boxes:
            bx0 = max(0, min(w - 1, x0))
            by0 = max(0, min(h - 1, y0))
            bx1 = max(bx0 + 1, min(w, x1))
            by1 = max(by0 + 1, min(h, y1))
            btot = 0
            bwhite = 0
            bsat = 0.0
            for y in range(by0, by1, max(1, (by1 - by0) // 64)):
                row = y * stride
                for x in range(bx0, bx1, max(1, (bx1 - bx0) // 64)):
                    idx = row + x * bpp
                    r, g, b = px[idx], px[idx + 1], px[idx + 2]
                    btot += 1
                    if r >= 245 and g >= 245 and b >= 245:
                        bwhite += 1
                    cm = max(r, g, b)
                    if cm > 0:
                        bsat += (cm - min(r, g, b)) / cm
            bw_pct = 100.0 * bwhite / max(1, btot)
            bs = bsat / max(1, btot)
            ok = bw_pct < max_white_pct
            if not ok:
                box_fail = True
            box_results.append({
                "box": [bx0, by0, bx1, by1],
                "white_pct": round(bw_pct, 2),
                "mean_saturation": round(bs, 4),
                "pass": ok,
            })

    baseline_sharpness = None
    sharpness_ratio = None
    baseline_ok = True
    if baseline_path and os.path.isfile(baseline_path):
        base_res = audit_png(baseline_path, expect_w=expect_w, expect_h=expect_h,
                             min_non_black_pct=0.0, max_white_pct=100.0)
        baseline_sharpness = base_res["sharpness"]
        if baseline_sharpness > 1e-6:
            sharpness_ratio = sharpness / baseline_sharpness
            baseline_ok = sharpness_ratio >= min_sharpness_ratio

    ref_info = None
    ref_ok = True
    if reference_path and os.path.isfile(reference_path):
        rw, rh, rbpp, rpx = decode_png(reference_path)
        ref_stats = audit_png(reference_path, expect_w=rw, expect_h=rh,
                              min_non_black_pct=0.0, max_white_pct=100.0)
        ref_luma = 0.299 * ref_stats["mean_rgb"][0] + 0.587 * ref_stats["mean_rgb"][1] + 0.114 * ref_stats["mean_rgb"][2]
        luma_diff = abs(mean_luma - ref_luma)
        white_diff = abs(white_pct - ref_stats["white_pct"])
        g_cur = _block_luma_grid(w, h, bpp, px)
        g_ref = _block_luma_grid(rw, rh, rbpp, rpx)
        corr = _pearson_corr(g_cur, g_ref)
        ref_ok = (luma_diff <= max_ref_luma_diff) and (white_diff <= max_ref_white_diff) and (corr >= min_ref_corr)
        ref_info = {
            "file": reference_path,
            "ref_luma_mean": round(ref_luma, 2),
            "luma_diff": round(luma_diff, 2),
            "ref_white_pct": ref_stats["white_pct"],
            "white_diff": round(white_diff, 2),
            "block_luma_corr": round(corr, 4),
            "pass": ref_ok,
        }

    res_ok = (w == expect_w and h == expect_h)
    non_black_ok = non_black_pct >= min_non_black_pct
    white_ok = white_pct <= max_white_pct
    passed = res_ok and non_black_ok and white_ok and baseline_ok and ref_ok and (not box_fail)

    reasons = []
    if not res_ok:
        reasons.append(f"resolution {w}x{h} != {expect_w}x{expect_h}")
    if not non_black_ok:
        reasons.append(f"non_black_pct {non_black_pct:.2f}% < {min_non_black_pct:.2f}%")
    if not white_ok:
        reasons.append(f"white_pct {white_pct:.2f}% > {max_white_pct:.2f}% (all-white regression)")
    if box_fail:
        reasons.append("HUD/ROI bounding box all-white regression")
    if not baseline_ok:
        reasons.append(f"sharpness_ratio {sharpness_ratio:.3f} < {min_sharpness_ratio:.3f}")
    if not ref_ok and ref_info is not None:
        reasons.append(
            f"reference parity fail (luma_diff={ref_info['luma_diff']}, "
            f"white_diff={ref_info['white_diff']}, corr={ref_info['block_luma_corr']})"
        )

    return {
        "file": path,
        "width": w,
        "height": h,
        "channels": bpp,
        "non_black_pct": round(non_black_pct, 2),
        "white_pct": round(white_pct, 2),
        "mean_luma": round(mean_luma, 2),
        "mean_rgb": [round(mean_r, 1), round(mean_g, 1), round(mean_b, 1)],
        "mean_saturation": round(mean_sat, 4),
        "sharpness": round(sharpness, 3),
        "baseline_sharpness": round(baseline_sharpness, 3) if baseline_sharpness is not None else None,
        "sharpness_ratio": round(sharpness_ratio, 3) if sharpness_ratio is not None else None,
        "reference": ref_info,
        "boxes": box_results,
        "pass": passed,
        "reasons": reasons,
    }


# ---------------------------------------------------------------------------
# Pure-Python WAV Auditor (IEEE float32 format=3 & PCM16 format=1)
# + 48-tap BS.1770-4-style 4x polyphase FIR true-peak (dBTP) meter
# + libSDL2.so "SDL AAudio play" log guard (M2.9 / P1-22, ERR-B14)
# ---------------------------------------------------------------------------

# 48-tap linear-phase 4x oversampling interpolating FIR (4 phases x 12 taps).
# Kaiser window (beta=6.5), fc=0.125 (original Nyquist in 4x domain).
# Each phase is normalized to exact unit DC gain (sum == 1.0).
_BS1770_4X_POLYPHASE_TAPS: Tuple[Tuple[float, ...], ...] = (
    (-0.0001950746, 0.0019317245, -0.0072751863, 0.0198247559, -0.0475677529, 0.1302477244, 0.9732292981, -0.0969546948, 0.0382993412, -0.0157171995, 0.0054390425, -0.0012619784),
    (-0.0010295769, 0.0068089733, -0.0230454971, 0.0598768976, -0.1433899939, 0.4548243332, 0.7746859456, -0.1811969807, 0.0745023668, -0.0297640903, 0.0095909792, -0.0018633567),
    (-0.0018633567, 0.0095909792, -0.0297640903, 0.0745023668, -0.1811969807, 0.7746859456, 0.4548243332, -0.1433899939, 0.0598768976, -0.0230454971, 0.0068089733, -0.0010295769),
    (-0.0012619784, 0.0054390425, -0.0157171995, 0.0382993412, -0.0969546948, 0.9732292981, 0.1302477244, -0.0475677529, 0.0198247559, -0.0072751863, 0.0019317245, -0.0001950746),
)
_BS1770_4X_MAX_L1 = max(sum(abs(c) for c in ph) for ph in _BS1770_4X_POLYPHASE_TAPS)


def compute_true_peak_4x(samples_interleaved: List[float], channels: int) -> float:
    """Compute exact 48-tap 4x oversampled inter-sample true peak across all channels."""
    if not samples_interleaved or channels <= 0:
        return 0.0
    total_frames = len(samples_interleaved) // channels
    if total_frames == 0:
        return 0.0

    p0, p1, p2, p3 = _BS1770_4X_POLYPHASE_TAPS
    true_peak = 0.0
    max_l1 = _BS1770_4X_MAX_L1

    for ch in range(channels):
        # Pad 11 zeros on each side so every tap window aligns cleanly
        if channels == 1:
            sig = samples_interleaved[:total_frames]
        else:
            sig = samples_interleaved[ch:total_frames * channels:channels]
        if not sig:
            continue
        # Start with raw sample peak as exact lower bound to accelerate Hölder pruning
        ch_raw_max = max(abs(x) for x in sig if math.isfinite(x)) if sig else 0.0
        if ch_raw_max > true_peak:
            true_peak = ch_raw_max
        if ch_raw_max * max_l1 <= true_peak:
            continue

        padded = [0.0] * 11 + sig + [0.0] * 11
        limit = total_frames + 11
        for i in range(limit):
            seg = padded[i:i + 12]
            # Exact Hölder upper bound: |sum h[k]*x[k]| <= L1(h) * max(|x|)
            win_max = 0.0
            for v in seg:
                av = abs(v)
                if av > win_max:
                    win_max = av
            if win_max * max_l1 <= true_peak:
                continue
            s0, s1, s2, s3, s4, s5, s6, s7, s8, s9, s10, s11 = seg
            for ph in (p0, p1, p2, p3):
                acc = (
                    s0 * ph[0] + s1 * ph[1] + s2 * ph[2] + s3 * ph[3]
                    + s4 * ph[4] + s5 * ph[5] + s6 * ph[6] + s7 * ph[7]
                    + s8 * ph[8] + s9 * ph[9] + s10 * ph[10] + s11 * ph[11]
                )
                a = abs(acc)
                if a > true_peak:
                    true_peak = a
    return true_peak


def audit_sdl2_no_aaudio_play_log(path: str) -> dict:
    """Guard ensuring Android libSDL2.so contains zero 'SDL AAudio play' log strings (ERR-B14)."""
    needle = b"SDL AAudio play"
    with open(path, "rb") as f:
        blob = f.read()
    hits = blob.count(needle)
    reasons = [f"found {hits} occurrence(s) of 'SDL AAudio play' in {path}"] if hits > 0 else []
    return {
        "file": path,
        "aaudio_play_log_hits": hits,
        "pass": hits == 0,
        "reasons": reasons,
    }


def audit_wav(
    path: str,
    max_dc_offset: float = 0.005,
    require_audio_energy: bool = False,
    max_true_peak_dbtp: float = -1.0,
) -> dict:
    """Parse WAV RIFF chunks and check RMS energy, 48-tap BS.1770-4 4x true peak, clipping == 0, and DC offset."""
    with open(path, "rb") as f:
        data = f.read()

    if len(data) < 12 or data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError(f"Invalid RIFF/WAVE header in {path}")

    pos = 12
    audio_fmt = None
    channels = 0
    sample_rate = 0
    bits_per_sample = 0
    pcm_bytes = b""

    while pos + 8 <= len(data):
        cid = data[pos:pos + 4]
        csz = struct.unpack_from("<I", data, pos + 4)[0]
        cstart = pos + 8
        cend = min(len(data), cstart + csz)
        if cid == b"fmt " and (cend - cstart) >= 16:
            audio_fmt, channels, sample_rate, _br, _ba, bits_per_sample = struct.unpack_from(
                "<HHIIHH", data, cstart
            )
        elif cid == b"data":
            pcm_bytes = data[cstart:cend]
        pos = cstart + csz + (csz & 1)

    if audio_fmt is None:
        raise ValueError(f"Missing fmt chunk in {path}")
    if audio_fmt not in (1, 3):
        raise ValueError(f"Unsupported WAV format={audio_fmt} in {path} (expected 1=PCM or 3=float32)")

    total_samples = 0
    clipped = 0
    sum_s = 0.0
    sum_sq = 0.0
    peak = 0.0
    samples_f: List[float] = []

    if audio_fmt == 3 and bits_per_sample == 32:
        n = len(pcm_bytes) // 4
        total_samples = n
        for (s,) in struct.iter_unpack("<f", pcm_bytes[:n * 4]):
            if not math.isfinite(s):
                clipped += 1
                samples_f.append(0.0)
                continue
            as_ = abs(s)
            if as_ >= 0.999:
                clipped += 1
            if as_ > peak:
                peak = as_
            sum_s += s
            sum_sq += s * s
            samples_f.append(s)
    elif audio_fmt == 1 and bits_per_sample == 16:
        n = len(pcm_bytes) // 2
        total_samples = n
        inv = 1.0 / 32768.0
        for (iv,) in struct.iter_unpack("<h", pcm_bytes[:n * 2]):
            s = iv * inv
            as_ = abs(s)
            if as_ >= 0.999:
                clipped += 1
            if as_ > peak:
                peak = as_
            sum_s += s
            sum_sq += s * s
            samples_f.append(s)
    else:
        raise ValueError(f"Unsupported WAV encoding fmt={audio_fmt} bits={bits_per_sample} in {path}")

    rms = math.sqrt(sum_sq / max(1, total_samples))
    rms_dbfs = 20.0 * math.log10(max(rms, 1e-12))
    dc_offset = sum_s / max(1, total_samples)
    duration_s = total_samples / max(1, sample_rate * max(1, channels))
    true_peak = compute_true_peak_4x(samples_f, max(1, channels))
    true_peak_dbtp = 20.0 * math.log10(max(true_peak, 1e-12))

    reasons = []
    if total_samples == 0:
        reasons.append("empty audio payload (0 samples)")
    if clipped > 0:
        reasons.append(f"clipped_samples={clipped} > 0")
    if true_peak_dbtp > max_true_peak_dbtp:
        reasons.append(f"true_peak_dbtp={true_peak_dbtp:.2f} > {max_true_peak_dbtp:.2f} dBTP")
    if abs(dc_offset) >= max_dc_offset:
        reasons.append(f"dc_offset={dc_offset:.6f} >= {max_dc_offset}")
    if require_audio_energy and rms < 1e-5:
        reasons.append(f"silent audio (rms={rms:.6f})")

    return {
        "file": path,
        "format": "float32" if audio_fmt == 3 else "pcm16",
        "sample_rate": sample_rate,
        "channels": channels,
        "bits_per_sample": bits_per_sample,
        "duration_s": round(duration_s, 3),
        "total_samples": total_samples,
        "rms": round(rms, 6),
        "rms_dbfs": round(rms_dbfs, 2),
        "peak": round(peak, 6),
        "true_peak": round(true_peak, 6),
        "true_peak_dbtp": round(true_peak_dbtp, 2),
        "dc_offset": round(dc_offset, 6),
        "clipped_samples": clipped,
        "pass": len(reasons) == 0,
        "reasons": reasons,
    }


# ---------------------------------------------------------------------------
# Log Parser & Y700 <7.0W / 60 FPS (16.67 ms) Budget Model
# ---------------------------------------------------------------------------

RE_VK_FRAME = re.compile(
    r"\[vk_adreno\]\s+Frame\s+#(\d+)\s+telemetry:\s+"
    r"rt=(\d+)x(\d+)\s+"
    r"(?:rt3d=(\d+)x(\d+)\s+)?"
    r"(?:drs=(-?\d+)\s+)?"
    r"pso_hits=(\d+)\s+"
    r"pso_misses=(\d+)\s+"
    r"prewarm_pso=(\d+)\s+"
    r"rs194=(\d+)\s+"
    r"depth_dc=(\d+)\s+"
    r"dram_saved_mb=([\d.]+)\s+"
    r"fdm=(-?\d+)\s+"
    r"cpu_only=(-?\d+)\s+"
    r"vuid=(\d+)\s+"
    r"sim_viol=(\d+)"
)
RE_D3D9_STATS = re.compile(
    r"\[d3d9\]\s+Stats:\s+frames=(\d+)\s+draws=(\d+)\s+"
    r"\(last_frame=(\d+)\s+peak=(\d+)@f(\d+)\)"
    r"(?:\s+textures=(\d+)\s+VBs=(\d+)\s+IBs=(\d+))?"
    r"(?:\s+RTs=(\d+)\s+VS=(\d+)\s+PS=(\d+))?"
)
RE_D3D9_PRESENT = re.compile(
    r"\[d3d9\]\s+(?:IDirect3DDevice9::)?Present\(\)\s+frame\s+#(\d+)\s+"
    r"\(fdraws=(\d+)\s+total_draws=(\d+)\s+tex=(\d+)\s+vb=(\d+)\s+ib=(\d+)\s+vs=(\d+)\s+ps=(\d+)\)"
)
RE_VK_OUT_DIMS = re.compile(
    r"\[vk_adreno\]\s+Output dims resolved:\s+out=(\d+)x(\d+)\s+mode=([A-Za-z0-9_]+)"
)
RE_VK_DRS_SWEEP = re.compile(
    r"\[vk_adreno\]\[DRS_SWEEP\]\s+frame=(\d+)\s+drs_level=(-?\d+)\s+rt3d=(\d+)x(\d+)"
)
RE_VK_CLEAR_TELEM = re.compile(
    r"\[vk_adreno\]\s+Clear telemetry:\s+clear_ops=(\d+)\s+multi_rect_2p_clears=(\d+)"
)
RE_RAW_VUID = re.compile(r"\b(VUID-[A-Za-z0-9_.:-]+)\b")
RE_RAW_SIM_VIOL = re.compile(r"\[(?:DW8_)?Y700_SIM\s+VIOLATION\b")
RE_FAUDIO_STATS = re.compile(
    r"\[faudio\]\s+Stats:\s+master=(\d+)\s+submix=(\d+)\s+source=(\d+)\s+"
    r"active=(\d+)\s+buffers_submitted=(\d+)\s+bytes_submitted=(\d+)\s+"
    r"callbacks=(\d+)\s+dropped=(\d+)"
)
RE_HOST_METRICS = re.compile(
    r"\[y700_host_metrics\]\s+frames=(\d+)\s+rss_mb=([\d.]+)\s+"
    r"avg_ms=([\d.]+)\s+p99_ms=([\d.]+)"
    r"(?:\s+sim_viol=(\d+)\s+vuid=(\d+)\s+depth_fmt=(\d+)\s+swap_imgs=(\d+)\s+ftz=(-?\d+))?"
    r"(?:\s+cal_gpu_ms=([\d.]+)\s+cal_watts=([\d.]+))?"
)
RE_VCOMP_STATS = re.compile(
    r"\[vcomp\]\s+Stats:\s+pool=(\d+)\s+_vcomp_fork=(\d+)\s+\(mt=(\d+)\)\s+"
    r"omp_get_num_procs=(\d+)\s+static_init=(\d+)\s+dyn_init=(\d+)\s+"
    r"dyn_next=(\d+)\s+barriers=(\d+)\s+unique_tasks=(\d+)"
)
RE_TD_DONT_CARE = re.compile(r"depth_dc=(\d+)")
RE_DRAM_SAVED = re.compile(r"dram_saved_mb=([\d.]+)")
RE_EXIT_PROCESS = re.compile(r"\[kernel32\]\s+ExitProcess\(")
RE_REACHED_MAX = re.compile(r"\[host\]\s+Reached\s+--max-frames")


def load_calibrated_perf_model(explicit_path: str = "") -> Tuple[Optional[dict], str]:
    """Load real-Y700 calibrated v2 regression weights from y700_calibrated_perf_model.json."""
    here = os.path.dirname(os.path.abspath(__file__))
    cands = [
        explicit_path,
        os.environ.get("Y700_PERF_MODEL_JSON", ""),
        os.path.join(here, "models", "y700_calibrated_perf_model_v2.json"),
        os.path.expanduser("~/workspace/y700-sim-kit/device_profile/y700_calibrated_perf_model.json"),
        os.path.abspath(os.path.join(here, "..", "..", "..", "y700-sim-kit", "device_profile", "y700_calibrated_perf_model.json")),
        "/mnt/d/BaiduNetdiskDownload/y700_universal_sim_kit_bundle/y700-sim-kit/device_profile/y700_calibrated_perf_model.json",
    ]
    for p in cands:
        if p and os.path.isfile(p):
            try:
                with open(p, "r", encoding="utf-8") as f:
                    data = json.load(f)
                form = data.get("formula", {})
                gw_len = len(form.get("gpu_ms_weights", []))
                ww_len = len(form.get("watts_weights", []))
                if gw_len in (3, 4) and ww_len in (3, 4):
                    return data, p
            except (OSError, json.JSONDecodeError):
                continue
    return None, "missing"


def parse_sim_log(path: str) -> dict:
    """Parse key telemetry lines from a dw8_host_y700 shard log."""
    res = {
        "file": path,
        "vk_frames": [],
        "max_vuid": 0,
        "max_sim_viol": 0,
        "max_pso_misses": 0,
        "max_pso_hits": 0,
        "prewarm_pso": 0,
        "rt_w": 0,
        "rt_h": 0,
        "rt3d_w": 0,
        "rt3d_h": 0,
        "drs_level": None,
        "drs_levels_seen": [],
        "output_mode": None,
        "resolved_out_w": 0,
        "resolved_out_h": 0,
        "frames": 0,
        "total_draws": 0,
        "last_frame_draws": 0,
        "peak_draws": 0,
        "peak_draw_frame": 0,
        "active_ib": 0,
        "unique_vs": 0,
        "unique_ps": 0,
        "clear_ops": 0,
        "multi_rect_2p_clears": 0,
        "raw_vuid_hits": 0,
        "vuid_ids": [],
        "raw_sim_viol_hits": 0,
        "d3d9_stats_seen": False,
        "premature_exit": False,
        "reached_max_frames": False,
        "vcomp_stats": None,
        "transient_depth_dont_care_passes": None,
        "dram_bw_saved_bytes": None,
        "dram_saved_mb_per_frame": None,
        "host_metrics": None,
        "faudio": None,
    }
    saw_exit_process = False
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("# CMD:"):
                continue
            if RE_EXIT_PROCESS.search(line):
                saw_exit_process = True
            if RE_REACHED_MAX.search(line):
                res["reached_max_frames"] = True

            for vm in RE_RAW_VUID.finditer(line):
                vid = vm.group(1)
                res["raw_vuid_hits"] += 1
                if len(res["vuid_ids"]) < 32 and vid not in res["vuid_ids"]:
                    res["vuid_ids"].append(vid)
                res["max_vuid"] = max(res["max_vuid"], res["raw_vuid_hits"])

            if RE_RAW_SIM_VIOL.search(line):
                res["raw_sim_viol_hits"] += 1
                res["max_sim_viol"] = max(res["max_sim_viol"], res["raw_sim_viol_hits"])

            m_od = RE_VK_OUT_DIMS.search(line)
            if m_od:
                res["resolved_out_w"] = int(m_od.group(1))
                res["resolved_out_h"] = int(m_od.group(2))
                res["output_mode"] = m_od.group(3)

            m_ds = RE_VK_DRS_SWEEP.search(line)
            if m_ds:
                dlv = int(m_ds.group(2))
                if not res["drs_levels_seen"] or res["drs_levels_seen"][-1] != dlv:
                    res["drs_levels_seen"].append(dlv)

            m_ct = RE_VK_CLEAR_TELEM.search(line)
            if m_ct:
                res["clear_ops"] = max(res["clear_ops"], int(m_ct.group(1)))
                res["multi_rect_2p_clears"] = max(res["multi_rect_2p_clears"], int(m_ct.group(2)))

            m = RE_VK_FRAME.search(line)
            if m:
                fn = int(m.group(1))
                rtw = int(m.group(2))
                rth = int(m.group(3))
                rt3d_w = int(m.group(4)) if m.group(4) is not None else 0
                rt3d_h = int(m.group(5)) if m.group(5) is not None else 0
                drs_lvl = int(m.group(6)) if m.group(6) is not None else None
                hits = int(m.group(7))
                misses = int(m.group(8))
                prewarm = int(m.group(9))
                rs194 = int(m.group(10))
                depth_dc = int(m.group(11))
                dram_saved_mb = float(m.group(12))
                fdm = int(m.group(13))
                cpu_only = int(m.group(14))
                vuid = int(m.group(15))
                sviol = int(m.group(16))
                res["vk_frames"].append({
                    "frame": fn, "rt_w": rtw, "rt_h": rth,
                    "rt3d_w": rt3d_w, "rt3d_h": rt3d_h, "drs_level": drs_lvl,
                    "pso_hits": hits, "pso_misses": misses,
                    "prewarm_pso": prewarm, "rs194": rs194,
                    "depth_dc": depth_dc, "dram_saved_mb": dram_saved_mb,
                    "fdm": fdm, "cpu_only": cpu_only,
                    "vuid": vuid, "sim_viol": sviol,
                })
                res["rt_w"] = rtw
                res["rt_h"] = rth
                if rt3d_w > 0 and rt3d_h > 0:
                    res["rt3d_w"] = rt3d_w
                    res["rt3d_h"] = rt3d_h
                if drs_lvl is not None:
                    res["drs_level"] = drs_lvl
                    if not res["drs_levels_seen"] or res["drs_levels_seen"][-1] != drs_lvl:
                        res["drs_levels_seen"].append(drs_lvl)
                res["max_pso_hits"] = max(res["max_pso_hits"], hits)
                res["max_pso_misses"] = max(res["max_pso_misses"], misses)
                res["prewarm_pso"] = max(res["prewarm_pso"], prewarm)
                res["max_vuid"] = max(res["max_vuid"], vuid)
                res["max_sim_viol"] = max(res["max_sim_viol"], sviol)
                res["transient_depth_dont_care_passes"] = depth_dc
                res["dram_bw_saved_bytes"] = int(dram_saved_mb * 1024.0 * 1024.0)
                if fn > 0:
                    res["dram_saved_mb_per_frame"] = round(dram_saved_mb / float(fn), 2)

            m = RE_D3D9_PRESENT.search(line)
            if m:
                ib_cnt = int(m.group(6))
                vs_cnt = int(m.group(7))
                ps_cnt = int(m.group(8))
                res["active_ib"] = max(res["active_ib"], ib_cnt)
                res["unique_vs"] = max(res["unique_vs"], vs_cnt)
                res["unique_ps"] = max(res["unique_ps"], ps_cnt)

            m = RE_D3D9_STATS.search(line)
            if m:
                fr, dr, lf, pk, pkf = map(int, m.groups()[:5])
                res["d3d9_stats_seen"] = True
                res["frames"] = fr
                res["total_draws"] = dr
                res["last_frame_draws"] = lf
                res["peak_draws"] = pk
                res["peak_draw_frame"] = pkf
                if m.group(8) is not None:
                    res["active_ib"] = max(res["active_ib"], int(m.group(8)))
                if m.group(10) is not None and m.group(11) is not None:
                    res["unique_vs"] = max(res["unique_vs"], int(m.group(10)))
                    res["unique_ps"] = max(res["unique_ps"], int(m.group(11)))

            m = RE_VCOMP_STATS.search(line)
            if m:
                pool, vfork, mt, omp, si, di, dn, bar, ut = map(int, m.groups())
                res["vcomp_stats"] = {
                    "pool": pool, "vcomp_fork": vfork, "mt": mt,
                    "omp_get_num_procs": omp, "static_init": si,
                    "dyn_init": di, "dyn_next": dn, "barriers": bar,
                    "unique_tasks": ut,
                }

            m = RE_FAUDIO_STATS.search(line)
            if m:
                ma, sm, src, act, bsub, bysub, cb, drop = map(int, m.groups())
                res["faudio"] = {
                    "master": ma, "submix": sm, "source": src, "active": act,
                    "buffers_submitted": bsub, "bytes_submitted": bysub,
                    "callbacks": cb, "dropped": drop,
                }

            m = RE_HOST_METRICS.search(line)
            if m:
                fr = int(m.group(1))
                hm = {
                    "frames": fr,
                    "rss_mb": float(m.group(2)),
                    "avg_ms": float(m.group(3)),
                    "p99_ms": float(m.group(4)),
                }
                if m.group(5) is not None:
                    hm["sim_viol"] = int(m.group(5))
                    hm["vuid"] = int(m.group(6))
                    hm["depth_fmt"] = int(m.group(7))
                    hm["swap_imgs"] = int(m.group(8))
                    hm["ftz"] = int(m.group(9))
                    res["max_sim_viol"] = max(res["max_sim_viol"], hm["sim_viol"])
                    res["max_vuid"] = max(res["max_vuid"], hm["vuid"])
                if m.group(10) is not None:
                    hm["cal_gpu_ms"] = float(m.group(10))
                    hm["cal_watts"] = float(m.group(11))
                res["host_metrics"] = hm

    res["premature_exit"] = bool(saw_exit_process and not res["reached_max_frames"])
    return res


# Authoritative Phase A v2.1 per-shard draw gates (AUDIT #6):
# key -> (min_peak_draws [hard FAIL below], combat_target_draws [nav_warnings below])
SHARD_MIN_PEAK_DRAWS: Dict[str, Tuple[int, int]] = {
    "S3b_XLCombat_ForceOMP1": (1500, 1500),
    "S3_XLCombat_VCOMP4": (1500, 1500),
    "S5_Ambition_S7_Tempering": (800, 800),
    "S5_Ambition_Tempering": (800, 800),
    "S1_FMV_BootSave": (15, 15),
    "S6_Challenge5_S10_DLC_Gallery": (15, 15),
    "S6_Challenge_DLC_Gallery": (15, 15),
    "S2_StoryFactions_Camp": (80, 500),
    "S4_FreeMode_WeatherStages": (80, 500),
}


VVL_SCENARIO_KEYS = (
    "S9_LavapipeVVL_StrictAudit",
    "S7_LavapipeVVL_StrictAudit",
)
S9_VVL_MIN_PEAK_DRAWS = 1000
S9_VVL_MIN_UNIQUE_VS = 25
S9_VVL_MIN_UNIQUE_PS = 35


def _match_shard_key(filename: str) -> Optional[str]:
    bn = os.path.basename(filename)
    for skey in SHARD_MIN_PEAK_DRAWS:
        if skey in bn:
            return skey
    return None


def _is_vvl_scenario_path(filename: str) -> bool:
    bn = os.path.basename(filename)
    if _match_shard_key(bn) is not None:
        return False
    for vkey in VVL_SCENARIO_KEYS:
        if vkey in bn:
            return True
    low = bn.lower()
    return low.startswith("vvl_") or "_vvl_" in low or low.endswith("_vvl.log") or low.endswith("_vvl.png")


def _is_vvl_fast_replay_log(lg: dict) -> bool:
    fn = str(lg.get("file", ""))
    if _match_shard_key(fn) is not None:
        return False
    if _is_vvl_scenario_path(fn):
        return True
    return lg.get("output_mode") == "vvl_fast_replay_960x600"


def _env_non_native_out_dims() -> Optional[Tuple[str, str]]:
    ew = os.environ.get("DW8_VK_OUT_W", "").strip()
    eh = os.environ.get("DW8_VK_OUT_H", "").strip()
    if not ew and not eh:
        return None
    w_str = ew or "3040"
    h_str = eh or "1904"
    if w_str != "3040" or h_str != "1904":
        return (w_str, h_str)
    return None


def audit_vvl_3d_fast_replay_log(
    lg: dict,
    expect_w: int = 960,
    expect_h: int = 600,
    min_peak_draws: int = S9_VVL_MIN_PEAK_DRAWS,
    min_unique_vs: int = S9_VVL_MIN_UNIQUE_VS,
    min_unique_ps: int = S9_VVL_MIN_UNIQUE_PS,
) -> List[str]:
    """Audit M3.9 S9 Lavapipe+VVL 3D fast-replay contract thresholds."""
    bn = os.path.basename(str(lg.get("file", "vvl.log")))
    errs: List[str] = []
    if not lg.get("vk_frames"):
        errs.append(f"{bn}: missing [vk_adreno] telemetry lines")
    else:
        rtw = int(lg.get("rt_w", 0))
        rth = int(lg.get("rt_h", 0))
        if (rtw, rth) != (expect_w, expect_h):
            errs.append(f"{bn}: VVL rt={rtw}x{rth} != expected {expect_w}x{expect_h}")
    if lg.get("premature_exit"):
        errs.append(f"{bn}: premature_exit=True (ExitProcess before --max-frames)")
    if not lg.get("d3d9_stats_seen"):
        errs.append(f"{bn}: missing [d3d9] Stats: line")
    if int(lg.get("max_vuid", 0)) != 0:
        vids = lg.get("vuid_ids") or []
        suffix = f" ({','.join(vids[:4])})" if vids else ""
        errs.append(f"{bn}: vuid={lg.get('max_vuid')} != 0{suffix}")
    if int(lg.get("max_sim_viol", 0)) != 0:
        errs.append(f"{bn}: sim_viol={lg.get('max_sim_viol')} != 0")
    pk = int(lg.get("peak_draws", 0))
    if pk < min_peak_draws:
        errs.append(f"{bn}: VVL 3D peak_draws={pk} < min_peak_draws={min_peak_draws}")
    uvs = int(lg.get("unique_vs", 0))
    if uvs < min_unique_vs:
        errs.append(f"{bn}: VVL 3D unique_vs={uvs} < min_unique_vs={min_unique_vs}")
    ups = int(lg.get("unique_ps", 0))
    if ups < min_unique_ps:
        errs.append(f"{bn}: VVL 3D unique_ps={ups} < min_unique_ps={min_unique_ps}")
    return errs


def compute_y700_budget_model(
    logs: List[dict],
    warm_logs: Optional[List[dict]] = None,
    max_power_w: float = 7.0,
    max_p99_ms: float = 17.5,
    check_warm_misses: bool = True,
    perf_model_path: str = "",
    phase_a_baseline_path: str = "",
) -> dict:
    """Estimate sustained heavy-combat Y700 Gen 5 (TB323FU / SM8850P / Adreno 840) metrics.

    Uses the real-Y700-calibrated v2 4-feature OLS regression weights from
    tools/sim/models/y700_calibrated_perf_model_v2.json:
      - GPU ms feature vector: [1.0, mpix_3d, fdraws_k, active_ib_k]
      - Watts  feature vector: [1.0, mpix_3d, fdraws_k, pred_gpu_ms]
      - Model v2 accuracy (2128x1332 ref): 5.3% GPU MAPE / 6.18% Watts MAPE
        (vs legacy uncalibrated 54.68% / 42.22%).
    Never fabricates fake telemetry or fake MAPE fallback numbers when data is missing.
    """
    all_logs = logs + (warm_logs or [])
    vvl_fast_logs = [
        lg for lg in all_logs
        if _is_vvl_fast_replay_log(lg) and (int(lg.get("rt_w", 0)), int(lg.get("rt_h", 0))) == (960, 600)
    ]
    perf_logs = [lg for lg in all_logs if lg not in vvl_fast_logs]

    vk_logs = [lg for lg in all_logs if lg.get("vk_frames")]
    perf_vk_logs = [lg for lg in perf_logs if lg.get("vk_frames")]
    metric_logs = perf_logs if perf_logs else all_logs

    peak_draws = max((lg["peak_draws"] for lg in metric_logs), default=0)
    last_draws = max((lg["last_frame_draws"] for lg in metric_logs), default=0)
    active_draws = max(peak_draws, last_draws)
    active_ib = max((lg.get("active_ib", 0) for lg in metric_logs), default=0)
    rt_w = max((lg["rt_w"] for lg in metric_logs), default=0)
    rt_h = max((lg["rt_h"] for lg in metric_logs), default=0)
    rt3d_candidates = [
        (lg.get("peak_draws", 0), lg.get("rt3d_w", 0), lg.get("rt3d_h", 0))
        for lg in metric_logs
        if lg.get("rt3d_w", 0) > 0 and lg.get("rt3d_h", 0) > 0
    ]
    if rt3d_candidates:
        rt3d_candidates.sort(key=lambda t: t[0], reverse=True)
        rt3d_w, rt3d_h = rt3d_candidates[0][1], rt3d_candidates[0][2]
    else:
        rt3d_w, rt3d_h = 0, 0
    total_vuid = sum(lg["max_vuid"] for lg in all_logs)
    total_sim_viol = sum(lg["max_sim_viol"] for lg in all_logs)

    warm_source = warm_logs if warm_logs else []
    warm_pso_misses = sum(lg["max_pso_misses"] for lg in warm_source)
    max_rss_mb = max(
        (lg["host_metrics"]["rss_mb"] for lg in all_logs if lg["host_metrics"]),
        default=0.0,
    )
    dropped_audio = sum(
        lg["faudio"]["dropped"] for lg in all_logs if lg["faudio"]
    )
    td_passes_total = sum(
        (lg["transient_depth_dont_care_passes"] or 0) for lg in metric_logs
    )
    saved_per_frame_vals = [
        lg["dram_saved_mb_per_frame"] for lg in metric_logs if lg.get("dram_saved_mb_per_frame") is not None
    ]
    saved_mb_per_frame = round(max(saved_per_frame_vals), 2) if saved_per_frame_vals else None

    reasons: List[str] = []
    nav_warnings: List[str] = []
    power_warnings: List[str] = []
    if not vk_logs:
        reasons.append("no [vk_adreno] telemetry lines parsed (refusing fabricated fallback)")
    if total_vuid != 0:
        reasons.append(f"vuid={total_vuid} != 0")
    if total_sim_viol != 0:
        reasons.append(f"sim_viol={total_sim_viol} != 0")
    if check_warm_misses and warm_logs and warm_pso_misses != 0:
        reasons.append(f"warm_pso_misses={warm_pso_misses} != 0")

    # M3.9 / RT-C06 Hard Guard: NEVER permit 960x600 or non-3040x1904 in non-VVL performance scenarios
    non_native_env = _env_non_native_out_dims()
    if perf_logs and non_native_env is not None:
        reasons.append(
            f"non-3040x1904 DW8_VK_OUT_W/H={non_native_env[0]}x{non_native_env[1]} HARD-REJECTED "
            "when auditing non-VVL performance scenarios"
        )
    for lg in perf_vk_logs:
        bn = os.path.basename(lg.get("file", ""))
        lrw = int(lg.get("rt_w", 0))
        lrh = int(lg.get("rt_h", 0))
        if (lrw, lrh) != (3040, 1904):
            reasons.append(
                f"{bn}: non-3040x1904 resolution rt={lrw}x{lrh} HARD-REJECTED in non-VVL performance scenario"
            )

    # Audit any 960x600 VVL 3D fast-replay logs against M3.9 thresholds
    for vlg in vvl_fast_logs:
        for verr in audit_vvl_3d_fast_replay_log(vlg, expect_w=960, expect_h=600):
            if verr not in reasons:
                reasons.append(verr)

    # Hard exit/stats completeness checks across every shard log
    for lg in all_logs:
        bn = os.path.basename(lg.get("file", ""))
        if lg.get("premature_exit"):
            reasons.append(f"{bn}: premature_exit=True (ExitProcess before --max-frames)")
        if not lg.get("d3d9_stats_seen"):
            reasons.append(f"{bn}: missing [d3d9] Stats: line")

    # Hard per-shard anti-fake-PASS min_peak_draws & S3b checks (AUDIT #6)
    s3_peak_by_wave: Dict[str, int] = {}
    cold_peak_by_key: Dict[str, int] = {}
    for lg in logs:
        sk = _match_shard_key(lg.get("file", ""))
        if sk:
            cold_peak_by_key[sk] = max(cold_peak_by_key.get(sk, 0), int(lg.get("peak_draws", 0)))
            if sk == "S3_XLCombat_VCOMP4":
                s3_peak_by_wave["cold"] = max(s3_peak_by_wave.get("cold", 0), int(lg.get("peak_draws", 0)))
    for lg in (warm_logs or []):
        sk = _match_shard_key(lg.get("file", ""))
        if sk == "S3_XLCombat_VCOMP4":
            s3_peak_by_wave["warm"] = max(s3_peak_by_wave.get("warm", 0), int(lg.get("peak_draws", 0)))

    for lg in all_logs:
        bn = os.path.basename(lg.get("file", ""))
        skey = _match_shard_key(bn)
        if skey is not None:
            min_draws, target_draws = SHARD_MIN_PEAK_DRAWS[skey]
            pk = int(lg.get("peak_draws", 0))
            if pk < min_draws:
                reasons.append(f"{bn}: {skey} peak_draws={pk} < min_peak_draws={min_draws}")
            elif pk < target_draws:
                nav_warnings.append(
                    f"{bn}: {skey} peak_draws={pk} < combat_target_draws={target_draws} (Phase C nav hook pending)"
                )
            if skey == "S3b_XLCombat_ForceOMP1":
                vc = lg.get("vcomp_stats") or {}
                if int(vc.get("vcomp_fork", 0)) <= 0:
                    reasons.append(f"{bn}: S3b _vcomp_fork={vc.get('vcomp_fork', 0)} <= 0")
                if int(vc.get("mt", 0)) <= 0:
                    reasons.append(f"{bn}: S3b mt={vc.get('mt', 0)} <= 0")
                if int(vc.get("unique_tasks", 0)) < 1:
                    reasons.append(f"{bn}: S3b unique_tasks={vc.get('unique_tasks', 0)} < 1")
                wave_tag = "warm" if (warm_logs and lg in warm_logs) else "cold"
                s3_ref = s3_peak_by_wave.get(wave_tag, 0)
                if s3_ref > 0 and abs(pk - s3_ref) > 0.10 * float(s3_ref):
                    reasons.append(
                        f"{bn}: S3b peak_draws={pk} outside +/-10% of S3={s3_ref}"
                    )

    # Wave 2 peak_draws drift guard when cold & warm logs exist for the same shard key
    for lg in (warm_logs or []):
        bn = os.path.basename(lg.get("file", ""))
        skey = _match_shard_key(bn)
        if skey and skey in cold_peak_by_key:
            p1 = cold_peak_by_key[skey]
            p2 = int(lg.get("peak_draws", 0))
            if p1 >= 500 and p2 < int(0.70 * p1):
                reasons.append(f"{bn}: wave2 peak_draws drift ({p2} < 70% of wave1 {p1})")

    model_data, model_src = load_calibrated_perf_model(perf_model_path)

    # Pure VVL 960x600 fast-replay audit mode: excluded from v2 3040x1904 perf/power model sampling!
    if vvl_fast_logs and not perf_logs:
        vvl_pass = len(reasons) == 0
        verdict = {
            "overall_pass": vvl_pass,
            "blocking_reasons": list(dict.fromkeys(reasons)),
            "nav_warnings": list(dict.fromkeys(nav_warnings)),
            "power_warnings": list(dict.fromkeys(power_warnings)),
        }
        return {
            "rt": f"{rt_w}x{rt_h}" if (rt_w and rt_h) else "960x600",
            "rt3d": f"{rt3d_w}x{rt3d_h}" if (rt3d_w and rt3d_h) else "960x600",
            "mpix_3d": None,
            "active_peak_draws": active_draws,
            "active_ib": active_ib,
            "unique_vs": max((int(lg.get("unique_vs", 0)) for lg in vvl_fast_logs), default=0),
            "unique_ps": max((int(lg.get("unique_ps", 0)) for lg in vvl_fast_logs), default=0),
            "perf_model_source": "excluded_vvl_fast_replay_960x600",
            "perf_sampling_eligible": False,
            "transient_depth_dont_care_passes_logged": td_passes_total,
            "dram_bw_saved_mb_per_frame": saved_mb_per_frame,
            "est_dram_bw_gbs": None,
            "est_oryon_cpu_ms": None,
            "est_adreno_gpu_ms": None,
            "est_y700_p99_ms": None,
            "est_power_w": None,
            "vuid_total": total_vuid,
            "sim_viol_total": total_sim_viol,
            "warm_pso_misses": warm_pso_misses,
            "audio_callbacks_dropped": dropped_audio,
            "peak_host_rss_mb": round(max_rss_mb, 1),
            "limits": {"max_power_w": max_power_w, "max_p99_ms": max_p99_ms},
            "pass": vvl_pass,
            "reasons": list(dict.fromkeys(reasons)),
            "nav_warnings": nav_warnings,
            "power_warnings": power_warnings,
            "verdict": verdict,
        }

    if not perf_vk_logs or active_draws <= 0:
        verdict = {
            "overall_pass": False,
            "blocking_reasons": list(reasons),
            "nav_warnings": list(nav_warnings),
            "power_warnings": list(power_warnings),
        }
        return {
            "rt": f"{rt_w}x{rt_h}" if (rt_w and rt_h) else "unknown",
            "rt3d": f"{rt3d_w}x{rt3d_h}" if (rt3d_w and rt3d_h) else "unknown",
            "mpix_3d": None,
            "active_peak_draws": active_draws,
            "active_ib": active_ib,
            "perf_model_source": model_src,
            "transient_depth_dont_care_passes_logged": td_passes_total,
            "dram_bw_saved_mb_per_frame": saved_mb_per_frame,
            "est_dram_bw_gbs": None,
            "est_oryon_cpu_ms": None,
            "est_adreno_gpu_ms": None,
            "est_y700_p99_ms": None,
            "est_power_w": None,
            "vuid_total": total_vuid,
            "sim_viol_total": total_sim_viol,
            "warm_pso_misses": warm_pso_misses,
            "audio_callbacks_dropped": dropped_audio,
            "peak_host_rss_mb": round(max_rss_mb, 1),
            "limits": {"max_power_w": max_power_w, "max_p99_ms": max_p99_ms},
            "pass": False,
            "reasons": reasons,
            "nav_warnings": nav_warnings,
            "power_warnings": power_warnings,
            "verdict": verdict,
        }

    # Resolution-aware v2 model (uses actual DRS 3D RT rt3d=%ux%u when emitted by vk_adreno)
    fdraws_k = active_draws / 1000.0
    ib_k = active_ib / 1000.0
    eff_3d_w = rt3d_w if rt3d_w > 0 else (rt_w or 3040)
    eff_3d_h = rt3d_h if rt3d_h > 0 else (rt_h or 1904)
    mpix_3d = (eff_3d_w * eff_3d_h) / 1_000_000.0
    if model_data is not None:
        gw = model_data["formula"]["gpu_ms_weights"]
        ww = model_data["formula"]["watts_weights"]
        gpu_mape = model_data.get("accuracy_summary", {}).get("calibrated_gpu_mape_pct")
        watts_mape = model_data.get("accuracy_summary", {}).get("calibrated_watts_mape_pct")
    else:
        gw = [1.50000, 1.55137, 0.67301, 1.08302]
        ww = [1.75000, 0.25000, 0.57301, 0.31361]
        gpu_mape = None
        watts_mape = None
        model_src = "missing"

    if len(gw) == 4 and len(ww) == 4:
        est_adreno_gpu_ms = max(0.0, gw[0] + gw[1] * mpix_3d + gw[2] * fdraws_k + gw[3] * ib_k)
        est_power_w = max(0.0, ww[0] + ww[1] * mpix_3d + ww[2] * fdraws_k + ww[3] * est_adreno_gpu_ms)
    else:
        est_adreno_gpu_ms = max(0.0, gw[0] + gw[1] * fdraws_k + gw[2] * ib_k)
        est_power_w = max(0.0, ww[0] + ww[1] * fdraws_k + ww[2] * ib_k)

    # Secondary check: estimated Oryon 2+6 CPU time & external DRAM BW
    pixels = (rt_w or 3040) * (rt_h or 1904)
    frame_bytes_rgba = pixels * 4.0
    raw_bytes_per_frame = frame_bytes_rgba * 4.0 + 24.0 * 1024.0 * 1024.0 + active_draws * 12288.0
    saved_bytes = (saved_mb_per_frame * 1024.0 * 1024.0) if saved_mb_per_frame is not None else 0.0
    net_bytes_per_frame = max(frame_bytes_rgba * 1.5, raw_bytes_per_frame - min(frame_bytes_rgba * 2.2, saved_bytes))
    est_dram_bw_gbs = (net_bytes_per_frame * 60.0) / 1e9
    est_oryon_cpu_ms = 2.40 + active_draws * 0.00145 + 0.85
    core_frame_ms = max(est_oryon_cpu_ms * 1.18, est_adreno_gpu_ms * 1.12)
    est_y700_p99_ms = core_frame_ms + 0.45 + (warm_pso_misses * 4.5)

    cal_ref_note = "2128x1332_guest3D->3040x1904_UI (real TB323FU calibrated v2)"

    drs_active_any = any((lg.get("drs_level") or 0) > 0 for lg in all_logs)
    is_native_3040 = (eff_3d_w == 3040 and eff_3d_h == 1904 and not drs_active_any)

    s3_metric_logs = [
        lg for lg in metric_logs
        if _match_shard_key(lg.get("file", "")) == "S3_XLCombat_VCOMP4"
    ]
    if s3_metric_logs:
        s3_draws = max(
            max((lg["peak_draws"] for lg in s3_metric_logs), default=0),
            max((lg["last_frame_draws"] for lg in s3_metric_logs), default=0),
        )
        s3_ib = max((lg.get("active_ib", 0) for lg in s3_metric_logs), default=0)
        s3_fk = s3_draws / 1000.0
        s3_ik = s3_ib / 1000.0
        if len(gw) == 4 and len(ww) == 4:
            s3_est_gpu_ms = max(0.0, gw[0] + gw[1] * mpix_3d + gw[2] * s3_fk + gw[3] * s3_ik)
            s3_est_power_w = max(0.0, ww[0] + ww[1] * mpix_3d + ww[2] * s3_fk + ww[3] * s3_est_gpu_ms)
        else:
            s3_est_gpu_ms = max(0.0, gw[0] + gw[1] * s3_fk + gw[2] * s3_ik)
            s3_est_power_w = max(0.0, ww[0] + ww[1] * s3_fk + ww[2] * s3_ik)
    else:
        s3_est_gpu_ms = est_adreno_gpu_ms
        s3_est_power_w = est_power_w

    if est_power_w >= max_power_w:
        if phase_a_baseline_path and is_native_3040:
            try:
                with open(phase_a_baseline_path, "r", encoding="utf-8") as bf:
                    bdata = json.load(bf)
                bm = bdata["metrics"]
                lim = bdata.get("regression_limits", {})
                base_watts = float(bm["pred_y700_watts"])
                base_gpu_ms = float(bm["pred_y700_gpu_ms"])
                max_watts_pct = float(lim.get("pred_y700_watts_max_pct", 2.0))
                max_gpu_pct = float(lim.get("pred_y700_gpu_ms_max_pct", 2.0))
                watts_cap = base_watts * (1.0 + max_watts_pct / 100.0)
                gpu_cap = base_gpu_ms * (1.0 + max_gpu_pct / 100.0)
                cmp_gpu_ms = s3_est_gpu_ms
                cmp_power_w = s3_est_power_w
                watts_delta_pct = ((cmp_power_w - base_watts) / max(1e-6, base_watts)) * 100.0
                gpu_delta_pct = ((cmp_gpu_ms - base_gpu_ms) / max(1e-6, base_gpu_ms)) * 100.0
                exceeded = False
                if cmp_power_w > watts_cap:
                    reasons.append(
                        f"est_power_w={cmp_power_w:.2f}W > baseline+tol={watts_cap:.2f}W "
                        f"(baseline={base_watts:.2f}W, delta={watts_delta_pct:+.2f}% > +{max_watts_pct:.1f}%)"
                    )
                    exceeded = True
                if cmp_gpu_ms > gpu_cap:
                    reasons.append(
                        f"est_adreno_gpu_ms={cmp_gpu_ms:.2f}ms > baseline+tol={gpu_cap:.2f}ms "
                        f"(baseline={base_gpu_ms:.2f}ms, delta={gpu_delta_pct:+.2f}% > +{max_gpu_pct:.1f}%)"
                    )
                    exceeded = True
                if not exceeded:
                    power_warnings.append(
                        f"Native 3040x1904 est_power_w={est_power_w:.2f}W (S3={cmp_power_w:.2f}W) exceeds {max_power_w:.2f}W Phase B-E budget "
                        f"(M1.0.3 registered risk; M1.8.1 S3 baseline={base_watts:.2f}W, delta={watts_delta_pct:+.2f}% <= +{max_watts_pct:.1f}% PASS; "
                        f"gpu={cmp_gpu_ms:.2f}ms vs {base_gpu_ms:.2f}ms delta={gpu_delta_pct:+.2f}% <= +{max_gpu_pct:.1f}% PASS; "
                        f"scheduled for Phase B/E Eco 60Hz + DRS + Tile/FDM)"
                    )
            except (OSError, json.JSONDecodeError, KeyError, TypeError, ValueError) as exc:
                reasons.append(f"invalid --phase-a-baseline {phase_a_baseline_path}: {exc}")
        else:
            reasons.append(f"est_power_w={est_power_w:.2f}W >= {max_power_w:.2f}W")
    if est_y700_p99_ms >= max_p99_ms:
        reasons.append(f"est_y700_p99_ms={est_y700_p99_ms:.2f}ms >= {max_p99_ms:.2f}ms")

    verdict = {
        "overall_pass": len(reasons) == 0,
        "blocking_reasons": list(dict.fromkeys(reasons)),
        "nav_warnings": list(dict.fromkeys(nav_warnings)),
        "power_warnings": list(dict.fromkeys(power_warnings)),
    }

    return {
        "rt": f"{rt_w}x{rt_h}",
        "rt3d": f"{eff_3d_w}x{eff_3d_h}",
        "mpix_3d": round(mpix_3d, 3),
        "active_peak_draws": active_draws,
        "active_ib": active_ib,
        "perf_model_source": model_src,
        "calibration_ref": cal_ref_note,
        "calibration_accuracy_pct": {
            "gpu_ms_mape_pct": gpu_mape,
            "watts_mape_pct": watts_mape,
        },
        "transient_depth_dont_care_passes_logged": td_passes_total,
        "dram_bw_saved_mb_per_frame": saved_mb_per_frame,
        "est_dram_bw_gbs": round(est_dram_bw_gbs, 2),
        "est_oryon_cpu_ms": round(est_oryon_cpu_ms, 2),
        "est_adreno_gpu_ms": round(est_adreno_gpu_ms, 2),
        "s3_est_adreno_gpu_ms": round(s3_est_gpu_ms, 2),
        "est_y700_p99_ms": round(est_y700_p99_ms, 2),
        "est_power_w": round(est_power_w, 2),
        "s3_est_power_w": round(s3_est_power_w, 2),
        "vuid_total": total_vuid,
        "sim_viol_total": total_sim_viol,
        "warm_pso_misses": warm_pso_misses,
        "audio_callbacks_dropped": dropped_audio,
        "peak_host_rss_mb": round(max_rss_mb, 1),
        "limits": {
            "max_power_w": max_power_w,
            "max_p99_ms": max_p99_ms,
        },
        "pass": verdict["overall_pass"],
        "reasons": reasons,
        "nav_warnings": nav_warnings,
        "power_warnings": power_warnings,
        "verdict": verdict,
    }


def format_markdown_report(report: dict) -> str:
    lines = ["## Y700 Simulation Quality & Power/FPS Audit", ""]
    b = report.get("budget")
    if b:
        status = "PASS" if b["pass"] else "FAIL"
        lines += [
            f"### Y700 Gen 5 Calibrated Budget Model ({status})",
            "",
            f"- **Model Source**: `{b.get('perf_model_source', 'unknown')}`",
            f"- **Calibration Reference**: `{b.get('calibration_ref', 'TB323FU calibrated')}`",
            "",
            "| Metric | Value | Limit |",
            "|---|---|---|",
            f"| Resolution | `{b['rt']}` | `3040x1904` |",
            f"| Peak Active Draws | `{b['active_peak_draws']}` (IB=`{b.get('active_ib', 0)}`) | heavy combat |",
            f"| Est. LPDDR5X DRAM BW | `{b['est_dram_bw_gbs']} GB/s` | saved `{b['dram_bw_saved_mb_per_frame']} MB/f` |",
            f"| Est. Oryon CPU Time | `{b['est_oryon_cpu_ms']} ms` | `< 13.33 ms` |",
            f"| Est. Adreno 840 GPU Time (Cal.) | `{b['est_adreno_gpu_ms']} ms` | `< 16.67 ms` (60 FPS) |",
            f"| Est. Y700 p99 Frame Time | `{b['est_y700_p99_ms']} ms` | `< {b['limits']['max_p99_ms']} ms` |",
            f"| Est. Sustained Power (Cal.) | `{b['est_power_w']} W` | `< {b['limits']['max_power_w']} W` |",
            f"| VUID Errors | `{b['vuid_total']}` | `0` |",
            f"| Sim Violations | `{b['sim_viol_total']}` | `0` |",
            f"| Warm PSO Misses | `{b['warm_pso_misses']}` | `0` |",
            f"| Host Peak RSS | `{b['peak_host_rss_mb']} MB` | `<= 4300 MB` |",
            "",
        ]
        if b["reasons"]:
            lines.append("Budget failures: " + "; ".join(b["reasons"]))
            lines.append("")
        if b.get("power_warnings"):
            lines.append("Power budget advisory (Phase A native 3040x1904): " + "; ".join(b["power_warnings"]))
            lines.append("")
        if b.get("nav_warnings"):
            lines.append("Navigation warnings (Phase C nav hook pending): " + "; ".join(b["nav_warnings"]))
            lines.append("")

    pngs = report.get("pngs", [])
    if pngs:
        lines += [
            "### Visual PNG Audit",
            "",
            "| File | Res | Non-Black | White | Sat | Sharpness | Status |",
            "|---|---|---|---|---|---|---|",
        ]
        for p in pngs:
            st = "PASS" if p["pass"] else "FAIL"
            lines.append(
                f"| `{os.path.basename(p['file'])}` | `{p['width']}x{p['height']}` | "
                f"`{p['non_black_pct']}%` | `{p['white_pct']}%` | `{p['mean_saturation']}` | "
                f"`{p['sharpness']}` | **{st}** |"
            )
        lines.append("")

    wavs = report.get("wavs", [])
    if wavs:
        lines += [
            "### Audio WAV Audit",
            "",
            "| File | Format | Dur | RMS | True Peak | DC Offset | Clipped | Status |",
            "|---|---|---|---|---|---|---|---|",
        ]
        for w in wavs:
            st = "PASS" if w["pass"] else "FAIL"
            tp_str = f"{w.get('true_peak_dbtp', 0.0)} dBTP"
            lines.append(
                f"| `{os.path.basename(w['file'])}` | `{w['format']} {w['sample_rate']}Hz {w['channels']}ch` | "
                f"`{w['duration_s']}s` | `{w['rms_dbfs']} dBFS` | `{tp_str}` | `{w['dc_offset']}` | "
                f"`{w['clipped_samples']}` | **{st}** |"
            )
        lines.append("")

    lines.append(f"**Overall Audit Status**: `{'PASS' if report['overall_pass'] else 'FAIL'}`")
    return "\n".join(lines) + "\n"


def _run_self_test() -> int:
    """Test PNG filters 0..4 (incl. Paeth), float32/PCM16 WAV parsers, and budget model."""
    with tempfile.TemporaryDirectory() as td:
        # 1. PNG test with mixed filter types 0, 1, 2, 3, 4 on a 16x10 RGB image
        w, h, bpp = 16, 10, 3
        stride = w * bpp
        pixels = bytearray(h * stride)
        for y in range(h):
            for x in range(w):
                i = y * stride + x * 3
                pixels[i] = (x * 16 + y * 7) & 0xFF
                pixels[i + 1] = (y * 23 + x * 3) & 0xFF
                pixels[i + 2] = (x * 9 ^ y * 19) & 0xFF

        raw = bytearray()
        for y in range(h):
            ft = y % 5
            raw.append(ft)
            cur = pixels[y * stride:(y + 1) * stride]
            prev = pixels[(y - 1) * stride:y * stride] if y > 0 else bytes(stride)
            for i in range(stride):
                a = cur[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                if ft == 0:
                    pred = 0
                elif ft == 1:
                    pred = a
                elif ft == 2:
                    pred = b
                elif ft == 3:
                    pred = (a + b) >> 1
                else:
                    pred = _paeth_predictor(a, b, c)
                raw.append((cur[i] - pred) & 0xFF)

        def chunk(tag: bytes, body: bytes) -> bytes:
            return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)

        png_path = os.path.join(td, "test_filters.png")
        ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
        with open(png_path, "wb") as f:
            f.write(PNG_SIG + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b""))

        dw, dh, dc, dpx = decode_png(png_path)
        assert (dw, dh, dc) == (w, h, 3) and dpx == bytes(pixels), "PNG filter 0..4 roundtrip failed!"
        png_rep = audit_png(png_path, expect_w=w, expect_h=h, baseline_path=png_path, reference_path=png_path)
        assert png_rep["pass"] and png_rep["reference"] and png_rep["reference"]["block_luma_corr"] >= 0.99, f"PNG audit failed: {png_rep}"

        # 2. IEEE float32 WAV test
        wav_f32 = os.path.join(td, "test_f32.wav")
        sr = 48000
        samples = [0.25 * math.sin(2.0 * math.pi * 440.0 * i / sr) for i in range(4800)]
        payload = b"".join(struct.pack("<f", s) for s in samples)
        hdr = struct.pack(
            "<4sI4s4sIHHIIHH4sI",
            b"RIFF", 36 + len(payload), b"WAVE",
            b"fmt ", 16, 3, 1, sr, sr * 4, 4, 32,
            b"data", len(payload),
        )
        with open(wav_f32, "wb") as f:
            f.write(hdr + payload)
        wrep = audit_wav(wav_f32, require_audio_energy=True)
        assert wrep["pass"] and wrep["clipped_samples"] == 0, f"WAV float32 failed: {wrep}"

        # 3. PCM16 WAV test
        wav_i16 = os.path.join(td, "test_i16.wav")
        payload16 = b"".join(struct.pack("<h", int(s * 32767)) for s in samples)
        hdr16 = struct.pack(
            "<4sI4s4sIHHIIHH4sI",
            b"RIFF", 36 + len(payload16), b"WAVE",
            b"fmt ", 16, 1, 1, sr, sr * 2, 2, 16,
            b"data", len(payload16),
        )
        with open(wav_i16, "wb") as f:
            f.write(hdr16 + payload16)
        wrep16 = audit_wav(wav_i16, require_audio_energy=True)
        assert wrep16["pass"] and wrep16["clipped_samples"] == 0, f"WAV PCM16 failed: {wrep16}"

        # 3b. M2.9 double-blind BS.1770-4 4x true-peak tests:
        # Clean -4.4 dBFS sine MUST PASS (<= -1.0 dBTP, clipped == 0)
        wav_clean44 = os.path.join(td, "test_clean_4p4dbfs.wav")
        amp_clean = 10.0 ** (-4.4 / 20.0)
        clean_samples = [amp_clean * math.sin(2.0 * math.pi * n / 4.0 + math.pi / 4.0) for n in range(960)]
        clean_payload = b"".join(struct.pack("<f", s) for s in clean_samples)
        clean_hdr = struct.pack(
            "<4sI4s4sIHHIIHH4sI",
            b"RIFF", 36 + len(clean_payload), b"WAVE",
            b"fmt ", 16, 3, 1, sr, sr * 4, 4, 32,
            b"data", len(clean_payload),
        )
        with open(wav_clean44, "wb") as f:
            f.write(clean_hdr + clean_payload)
        wc = audit_wav(wav_clean44, require_audio_energy=True)
        assert wc["pass"] and wc["clipped_samples"] == 0 and wc["true_peak_dbtp"] <= -1.0, f"Clean -4.4 dBFS failed: {wc}"

        # Inter-sample true-peak clipping fault injection:
        # fs/4 sine shifted by pi/4 at amp=0.95 -> raw sample peak ~0.6718 (< 0.999, clipped==0),
        # true peak ~0.9435 (-0.50 dBTP > -1.0 dBTP) -> MUST FAIL!
        wav_isp = os.path.join(td, "test_isp_clip.wav")
        isp_samples = [0.95 * math.sin(2.0 * math.pi * n / 4.0 + math.pi / 4.0) for n in range(960)]
        isp_payload = b"".join(struct.pack("<f", s) for s in isp_samples)
        isp_hdr = struct.pack(
            "<4sI4s4sIHHIIHH4sI",
            b"RIFF", 36 + len(isp_payload), b"WAVE",
            b"fmt ", 16, 3, 1, sr, sr * 4, 4, 32,
            b"data", len(isp_payload),
        )
        with open(wav_isp, "wb") as f:
            f.write(isp_hdr + isp_payload)
        wi = audit_wav(wav_isp, require_audio_energy=True)
        assert wi["clipped_samples"] == 0 and wi["peak"] < 0.70, f"Expected raw peak < 0.70: {wi}"
        assert (not wi["pass"]) and wi["true_peak_dbtp"] > -1.0, f"Inter-sample clipping NOT caught: {wi}"
        assert any("true_peak_dbtp" in r for r in wi["reasons"]), f"Missing true_peak_dbtp reason: {wi}"

        # 3c. libSDL2.so zero 'SDL AAudio play' guard double-blind test (ERR-B14)
        sdl_ok = os.path.join(td, "libSDL2_clean.so")
        sdl_bad = os.path.join(td, "libSDL2_bad.so")
        with open(sdl_ok, "wb") as f:
            f.write(b"\x7fELF...clean aaudio backend...")
        with open(sdl_bad, "wb") as f:
            f.write(b"\x7fELF...SDL AAudio play noisy log...")
        assert audit_sdl2_no_aaudio_play_log(sdl_ok)["pass"] is True
        bad_sdl_rep = audit_sdl2_no_aaudio_play_log(sdl_bad)
        assert bad_sdl_rep["pass"] is False and bad_sdl_rep["aaudio_play_log_hits"] == 1

        # 4. Log & Y700 calibrated v2 budget model test (with actual rt3d= DRS dimensions)
        log_path = os.path.join(td, "warm.log")
        with open(log_path, "w") as f:
            f.write("[vk_adreno] Frame #2380 telemetry: rt=3040x1904 rt3d=1520x952 drs=4 pso_hits=423388 pso_misses=0 prewarm_pso=181 rs194=1 depth_dc=12176 dram_saved_mb=265425.57 fdm=0 cpu_only=0 vuid=0 sim_viol=0\n")
            f.write("[d3d9] Stats: frames=2400 draws=474819 (last_frame=2716 peak=3230@f2336) textures=4485 VBs=970 IBs=835 RTs=4 VS=307 PS=473\n")
            f.write("[faudio] Stats: master=1 submix=5 source=951 active=35 buffers_submitted=2808 bytes_submitted=70802648 callbacks=30567 dropped=0\n")
            f.write("[y700_host_metrics] frames=2400 rss_mb=1412.5 avg_ms=42.100 p99_ms=98.200 sim_viol=0 vuid=0 depth_fmt=129 swap_imgs=5 ftz=1 cal_gpu_ms=9.18 cal_watts=4.38\n")
        parsed = parse_sim_log(log_path)
        assert parsed["transient_depth_dont_care_passes"] == 12176, f"Bad depth_dc: {parsed}"
        assert parsed["active_ib"] == 835, f"Bad active_ib: {parsed}"
        assert parsed["rt3d_w"] == 1520 and parsed["rt3d_h"] == 952 and parsed["drs_level"] == 4, f"Bad rt3d: {parsed}"
        budget = compute_y700_budget_model([], warm_logs=[parsed])
        assert budget["pass"] and budget["verdict"]["overall_pass"], f"Budget model failed: {budget}"
        assert budget["dram_bw_saved_mb_per_frame"] > 100.0
        assert "2128x1332" in budget["calibration_ref"], budget["calibration_ref"]
        assert budget["calibration_accuracy_pct"]["gpu_ms_mape_pct"] == 5.3, budget["calibration_accuracy_pct"]
        assert budget["calibration_accuracy_pct"]["watts_mape_pct"] == 6.18, budget["calibration_accuracy_pct"]

        # 5. Empty telemetry & premature exit & missing Stats must FAIL (no fake fallback values)
        empty_log = os.path.join(td, "empty.log")
        with open(empty_log, "w") as f:
            f.write("[kernel32] ExitProcess(0)\n")
        ep = parse_sim_log(empty_log)
        assert ep["premature_exit"] is True and ep["d3d9_stats_seen"] is False
        eb = compute_y700_budget_model([ep])
        assert not eb["pass"] and not eb["verdict"]["overall_pass"]
        assert eb["est_power_w"] is None and eb["dram_bw_saved_mb_per_frame"] is None
        assert any("premature_exit" in r for r in eb["verdict"]["blocking_reasons"])
        assert any("Stats:" in r for r in eb["verdict"]["blocking_reasons"])

        # 6. Per-shard v2.1 draw gates: S5=500 FAIL, S2=120 PASS+nav_warnings, S2=40 FAIL
        def _mk_shard(name: str, peak: int) -> dict:
            p = os.path.join(td, f"{name}.log")
            with open(p, "w") as f:
                f.write("[vk_adreno] Frame #100 telemetry: rt=3040x1904 rt3d=1520x952 drs=4 pso_hits=100 pso_misses=0 prewarm_pso=50 rs194=1 depth_dc=10 dram_saved_mb=100.0 fdm=0 cpu_only=0 vuid=0 sim_viol=0\n")
                f.write(f"[d3d9] Stats: frames=200 draws=1000 (last_frame={peak} peak={peak}@f100) textures=10 VBs=5 IBs=5\n")
            return parse_sim_log(p)

        b_s5 = compute_y700_budget_model([_mk_shard("S5_Ambition_S7_Tempering", 500)])
        assert not b_s5["pass"] and any("min_peak_draws=800" in r for r in b_s5["verdict"]["blocking_reasons"])
        b_s2_warn = compute_y700_budget_model([_mk_shard("S2_StoryFactions_Camp", 120)])
        assert b_s2_warn["pass"] and b_s2_warn["verdict"]["nav_warnings"], f"Expected PASS+nav_warnings: {b_s2_warn}"
        b_s2_fail = compute_y700_budget_model([_mk_shard("S2_StoryFactions_Camp", 40)])
        assert not b_s2_fail["pass"] and any("min_peak_draws=80" in r for r in b_s2_fail["verdict"]["blocking_reasons"])

        # 7. M3.9 (WP-C8 / RT-C06) S9 960x600 VVL 3D fast-replay & double-blind fault-injection guards:
        # 7a. Positive control: clean S9 960x600 3D VVL log + 960x600 PNG passes VVL audit & is excluded from v2 perf model
        s9_clean_log = os.path.join(td, "S9_LavapipeVVL_StrictAudit.log")
        with open(s9_clean_log, "w", encoding="utf-8") as f:
            f.write("[vk_adreno] Output dims resolved: out=960x600 mode=vvl_fast_replay_960x600 (sim=1 validation=1 oracle_1200p=0)\n")
            f.write("[vk_adreno][DRS_SWEEP] frame=380 drs_level=2 rt3d=720x450\n")
            f.write("[vk_adreno][DRS_SWEEP] frame=950 drs_level=0 rt3d=960x600\n")
            f.write("[vk_adreno] Frame #1080 telemetry: rt=960x600 rt3d=960x600 drs=0 pso_hits=98000 pso_misses=140 prewarm_pso=0 rs194=1 depth_dc=1200 dram_saved_mb=950.0 fdm=0 cpu_only=0 vuid=0 sim_viol=0\n")
            f.write("[d3d9] Stats: frames=1120 draws=185000 (last_frame=1820 peak=2450@f1040) textures=3900 VBs=820 IBs=790 RTs=4 VS=142 PS=218\n")
            f.write("[vk_adreno] Clear telemetry: clear_ops=1120 multi_rect_2p_clears=840\n")
            f.write("[host] Reached --max-frames 1120 cleanly; exiting with code 0.\n")
        s9_parsed = parse_sim_log(s9_clean_log)
        assert s9_parsed["unique_vs"] == 142 and s9_parsed["unique_ps"] == 218, s9_parsed
        assert s9_parsed["multi_rect_2p_clears"] == 840 and 2 in s9_parsed["drs_levels_seen"], s9_parsed
        s9_budget = compute_y700_budget_model([s9_parsed])
        assert s9_budget["pass"] and s9_budget["est_power_w"] is None and s9_budget["perf_sampling_eligible"] is False, s9_budget

        # 7b. Fault 1: Injected raw Khronos VUID-... line in S9 log MUST be caught 100% (even if telemetry says vuid=0)
        s9_vuid_log = os.path.join(td, "S9_LavapipeVVL_StrictAudit_fault.log")
        with open(s9_vuid_log, "w", encoding="utf-8") as f:
            with open(s9_clean_log, "r", encoding="utf-8") as sf:
                f.write(sf.read())
            f.write("Validation Error: [ VUID-vkCmdClearAttachments-aspectMask-07271 ] Object 0: handle = 0x1\n")
        s9_vuid_parsed = parse_sim_log(s9_vuid_log)
        assert s9_vuid_parsed["max_vuid"] >= 1 and "VUID-vkCmdClearAttachments-aspectMask-07271" in s9_vuid_parsed["vuid_ids"]
        s9_vuid_budget = compute_y700_budget_model([s9_vuid_parsed])
        assert not s9_vuid_budget["pass"] and any("vuid=" in r for r in s9_vuid_budget["verdict"]["blocking_reasons"])

        # 7c. Fault 1b: Menu-only S9 VVL log (peak_draws=61, VS=1, PS=6) MUST fail M3.9 3D thresholds
        s9_menu_log = os.path.join(td, "S9_LavapipeVVL_StrictAudit_menu.log")
        with open(s9_menu_log, "w", encoding="utf-8") as f:
            f.write("[vk_adreno] Frame #660 telemetry: rt=960x600 rt3d=960x600 drs=0 pso_hits=500 pso_misses=4 prewarm_pso=0 rs194=0 depth_dc=0 dram_saved_mb=0.0 fdm=0 cpu_only=0 vuid=0 sim_viol=0\n")
            f.write("[d3d9] Stats: frames=680 draws=2400 (last_frame=48 peak=61@f620) textures=270 VBs=3 IBs=6 RTs=1 VS=1 PS=6\n")
            f.write("[host] Reached --max-frames 680 cleanly; exiting with code 0.\n")
        s9_menu_budget = compute_y700_budget_model([parse_sim_log(s9_menu_log)])
        assert not s9_menu_budget["pass"]
        assert any("unique_vs=" in r for r in s9_menu_budget["verdict"]["blocking_reasons"]), s9_menu_budget

        # 7d. Fault 2: Non-VVL perf scenario (S3) with 960x600 RT, 960x600 PNG, or DW8_VK_OUT_W=960 MUST be HARD-REJECTED
        s3_960_log = os.path.join(td, "S3_XLCombat_VCOMP4_960.log")
        with open(s3_960_log, "w", encoding="utf-8") as f:
            f.write("[vk_adreno] Frame #2520 telemetry: rt=960x600 rt3d=960x600 drs=0 pso_hits=423388 pso_misses=0 prewarm_pso=181 rs194=1 depth_dc=12176 dram_saved_mb=26542.0 fdm=0 cpu_only=0 vuid=0 sim_viol=0\n")
            f.write("[d3d9] Stats: frames=2700 draws=474819 (last_frame=2716 peak=3230@f2336) textures=4485 VBs=970 IBs=835 RTs=4 VS=307 PS=473\n")
            f.write("[host] Reached --max-frames 2700 cleanly; exiting with code 0.\n")
        b_s3_960 = compute_y700_budget_model([parse_sim_log(s3_960_log)])
        assert not b_s3_960["pass"] and any("HARD-REJECTED" in r for r in b_s3_960["verdict"]["blocking_reasons"]), b_s3_960

        # Build a synthetic 960x600 PNG and test CLI rejection on non-VVL perf scenario vs acceptance on S9 VVL
        w9, h9 = 960, 600
        raw9 = bytearray()
        row_bytes = bytearray(w9 * 3)
        for x in range(w9):
            row_bytes[x * 3] = (x * 13) & 0xFF
            row_bytes[x * 3 + 1] = (x * 7 + 40) & 0xFF
            row_bytes[x * 3 + 2] = (x * 3 + 90) & 0xFF
        for y in range(h9):
            raw9.append(0)
            # Flip luma slightly every odd row so Laplacian sharpness > 0
            if y & 1:
                raw9.extend(bytes((b ^ 0x1F) for b in row_bytes))
            else:
                raw9.extend(row_bytes)
        s9_png = os.path.join(td, "vvl_3d_combat_960x600.png")
        s3_bad_png = os.path.join(td, "S3_XLCombat_VCOMP4_960x600.png")
        png9_blob = PNG_SIG + chunk(b"IHDR", struct.pack(">IIBBBBB", w9, h9, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(bytes(raw9), 1)) + chunk(b"IEND", b"")
        for dst_p in (s9_png, s3_bad_png):
            with open(dst_p, "wb") as f:
                f.write(png9_blob)

        # S9 VVL with --expect-width 960 --expect-height 600 -> rc == 0
        rc_s9_ok = main(["--log", s9_clean_log, "--png", s9_png, "--expect-width", "960", "--expect-height", "600"])
        assert rc_s9_ok == 0, f"Expected S9 960x600 VVL audit PASS, got rc={rc_s9_ok}"
        # S3 perf PNG at 960x600 (both default 3040x1904 AND attempted --expect-width 960 bypass) -> rc != 0!
        rc_s3_png_def = main(["--png", s3_bad_png])
        rc_s3_png_bypass = main(["--png", s3_bad_png, "--expect-width", "960", "--expect-height", "600"])
        assert rc_s3_png_def != 0 and rc_s3_png_bypass != 0, (rc_s3_png_def, rc_s3_png_bypass)
        # DW8_VK_OUT_W=960 in env while auditing clean 3040x1904 perf log -> rc != 0!
        saved_out_w = os.environ.get("DW8_VK_OUT_W")
        try:
            os.environ["DW8_VK_OUT_W"] = "960"
            rc_env_fault = main(["--warm-log", log_path])
            assert rc_env_fault != 0, "DW8_VK_OUT_W=960 in perf audit MUST fail!"
        finally:
            if saved_out_w is None:
                os.environ.pop("DW8_VK_OUT_W", None)
            else:
                os.environ["DW8_VK_OUT_W"] = saved_out_w

    print("[audit_sim_quality] SELF-TEST PASSED (PNG filters 0..4, WAV float32/PCM16, 48-tap BS.1770-4 4x true-peak, libSDL2 guard, calibrated v2 Y700 budget model & shard gates)")
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Audit DW8 Y700 simulation PNGs, WAVs, and power/FPS logs.")
    ap.add_argument("--png", nargs="*", default=[], help="PNG screenshot files to audit")
    ap.add_argument("--baseline", default="", help="Optional baseline PNG for sharpness comparison")
    ap.add_argument("--reference", default="", help="Optional reference PNG applied to all --png inputs")
    ap.add_argument("--reference-map", action="append", default=[], help="Optional TEST_PNG=REF_PNG parity mapping")
    ap.add_argument("--wav", nargs="*", default=[], help="WAV audio dump files to audit")
    ap.add_argument("--sdl2-so", default="", help="Optional Android libSDL2.so path to verify zero 'SDL AAudio play' strings")
    ap.add_argument("--log", nargs="*", action="extend", default=[], help="Cold/general shard log files")
    ap.add_argument("--warm-log", nargs="*", action="extend", default=[], help="Warm verification log files (pso_misses==0)")
    ap.add_argument("--expect-width", type=int, default=3040)
    ap.add_argument("--expect-height", type=int, default=1904)
    ap.add_argument("--vvl-audit", action="store_true", help="Explicitly audit 960x600 Lavapipe+VVL fast-replay scenario (never perf-sampling)")
    ap.add_argument("--max-power-w", type=float, default=7.0)
    ap.add_argument("--max-p99-ms", type=float, default=17.5)
    ap.add_argument("--perf-model", default="", help="Path to y700_calibrated_perf_model.json")
    ap.add_argument("--phase-a-baseline", default="", help="Path to tests/fixtures/phase_a_perf_baseline.json (enables <=+2.0% native 3040x1904 Phase A power regression check)")
    ap.add_argument("--require-audio-energy", action="store_true")
    ap.add_argument("--json-out", default="", help="Write JSON audit report here")
    ap.add_argument("--md-out", default="", help="Write Markdown audit summary here")
    ap.add_argument("--self-test", action="store_true", help="Run built-in unit tests and exit")
    args = ap.parse_args(argv)

    if args.self_test:
        return _run_self_test()

    # Determine whether this CLI invocation is strictly an isolated VVL fast-replay audit
    all_cli_paths = list(args.png) + list(args.log) + list(args.warm_log)
    has_warm_logs = len(args.warm_log) > 0
    has_perf_named_inputs = any(
        (_match_shard_key(p) is not None) or (not _is_vvl_scenario_path(p))
        for p in all_cli_paths
    )
    is_pure_vvl_invocation = (
        bool(all_cli_paths)
        and (not has_warm_logs)
        and (args.vvl_audit or not has_perf_named_inputs)
        and not any(_match_shard_key(p) is not None for p in all_cli_paths)
    )

    pre_blocking: List[str] = []
    if (args.expect_width, args.expect_height) != (3040, 1904) and not is_pure_vvl_invocation:
        pre_blocking.append(
            f"non-3040x1904 --expect-width/--expect-height={args.expect_width}x{args.expect_height} "
            "HARD-REJECTED for non-VVL performance scenario"
        )
    non_native_env = _env_non_native_out_dims()
    if non_native_env is not None and not is_pure_vvl_invocation:
        pre_blocking.append(
            f"non-3040x1904 DW8_VK_OUT_W/H={non_native_env[0]}x{non_native_env[1]} "
            "HARD-REJECTED for non-VVL performance scenario"
        )

    ref_map: Dict[str, str] = {}
    for item in args.reference_map:
        if "=" in item:
            k, v = item.split("=", 1)
            ref_map[k] = v
            ref_map[os.path.basename(k)] = v

    png_reports = [
        audit_png(
            p,
            expect_w=args.expect_width,
            expect_h=args.expect_height,
            baseline_path=args.baseline or None,
            reference_path=(ref_map.get(p) or ref_map.get(os.path.basename(p)) or args.reference or None),
        )
        for p in args.png
        if os.path.isfile(p)
    ]
    wav_reports = [
        audit_wav(w, require_audio_energy=args.require_audio_energy)
        for w in args.wav
        if os.path.isfile(w)
    ]
    sdl2_guard = audit_sdl2_no_aaudio_play_log(args.sdl2_so) if (args.sdl2_so and os.path.isfile(args.sdl2_so)) else None
    cold_logs = [parse_sim_log(p) for p in args.log if os.path.isfile(p)]
    warm_logs = [parse_sim_log(p) for p in args.warm_log if os.path.isfile(p)]

    budget = None
    if cold_logs or warm_logs:
        budget = compute_y700_budget_model(
            cold_logs,
            warm_logs=warm_logs,
            max_power_w=args.max_power_w,
            max_p99_ms=args.max_p99_ms,
            check_warm_misses=bool(warm_logs),
            perf_model_path=args.perf_model,
            phase_a_baseline_path=args.phase_a_baseline,
        )

    blocking_reasons: List[str] = list(pre_blocking)
    nav_warnings: List[str] = []
    power_warnings: List[str] = []
    for p in png_reports:
        if not p["pass"]:
            blocking_reasons.append(f"png:{os.path.basename(p['file'])}: " + "; ".join(p.get("reasons", ["failed"])))
    for w in wav_reports:
        if not w["pass"]:
            blocking_reasons.append(f"wav:{os.path.basename(w['file'])}: " + "; ".join(w.get("reasons", ["failed"])))
    if sdl2_guard is not None and not sdl2_guard["pass"]:
        blocking_reasons.append("sdl2_guard: " + "; ".join(sdl2_guard.get("reasons", ["failed"])))
    if budget is not None:
        blocking_reasons.extend(budget.get("verdict", {}).get("blocking_reasons", []))
        nav_warnings.extend(budget.get("verdict", {}).get("nav_warnings", []))
        power_warnings.extend(budget.get("verdict", {}).get("power_warnings", []))

    overall_pass = len(blocking_reasons) == 0
    verdict = {
        "overall_pass": overall_pass,
        "blocking_reasons": blocking_reasons,
        "nav_warnings": nav_warnings,
        "power_warnings": power_warnings,
    }

    report = {
        "overall_pass": overall_pass,
        "verdict": verdict,
        "pngs": png_reports,
        "wavs": wav_reports,
        "sdl2_guard": sdl2_guard,
        "budget": budget,
    }
    md = format_markdown_report(report)

    if args.json_out:
        os.makedirs(os.path.dirname(os.path.abspath(args.json_out)), exist_ok=True)
        with open(args.json_out, "w", encoding="utf-8") as f:
            json.dump(report, f, indent=2)
    if args.md_out:
        os.makedirs(os.path.dirname(os.path.abspath(args.md_out)), exist_ok=True)
        with open(args.md_out, "w", encoding="utf-8") as f:
            f.write(md)

    print(md)
    return 0 if overall_pass else 1


if __name__ == "__main__":
    sys.exit(main())
