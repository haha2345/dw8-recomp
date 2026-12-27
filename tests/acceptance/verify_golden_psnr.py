#!/usr/bin/env python3
"""
tests/acceptance/verify_golden_psnr.py

Black-box image quality gate for DW8-Recomp Y700 Digital Twin.
Computes exact RGB PSNR between a 3040x1904 Lavapipe golden frame PPM and an
offline dxvk-native (dw8_host_full) reference PPM, asserting:
  - Both images are valid PPM (P6 or P3) at exact native resolution 3040x1904
  - Neither image is blank or a solid uniform constant colo
  - Exact RGB PSNR >= 35.0 dB (configurable via --min-psnr)

Includes --self-test to verify PSNR math and failure guards independently.
"""

from __future__ import annotations

import argparse
import math
import os
import sys
import tempfile
from pathlib import Path
from typing import Tuple

EXPECTED_WIDTH = 3040
EXPECTED_HEIGHT = 1904
DEFAULT_MIN_PSNR_DB = 35.0


def _read_token(data: bytes, pos: int) -> Tuple[str, int]:
    n = len(data)
    while pos < n:
        b = data[pos]
        if b in (9, 10, 13, 32):  # whitespace
            pos += 1
        elif b == 35:  # '#' comment
            while pos < n and data[pos] not in (10, 13):
                pos += 1
        else:
            break
    if pos >= n:
        raise ValueError("Unexpected EOF while parsing PPM header")
    start = pos
    while pos < n and data[pos] not in (9, 10, 13, 32, 35):
        pos += 1
    return data[start:pos].decode("ascii"), pos


def load_ppm_rgb(path: Path) -> Tuple[int, int, bytes]:
    raw = path.read_bytes()
    magic, pos = _read_token(raw, 0)
    if magic not in ("P6", "P3"):
        raise ValueError(f"{path}: unsupported PPM magic {magic!r} (expected P6 or P3)")

    w_str, pos = _read_token(raw, pos)
    h_str, pos = _read_token(raw, pos)
    maxval_str, pos = _read_token(raw, pos)
    width = int(w_str)
    height = int(h_str)
    maxval = int(maxval_str)
    if maxval != 255:
        raise ValueError(f"{path}: unsupported maxval {maxval} (expected 255)")

    # PPM spec: exactly one whitespace byte separates maxval from P6 raster data
    if magic == "P6":
        if pos >= len(raw) or raw[pos] not in (9, 10, 13, 32):
            raise ValueError(f"{path}: malformed P6 header whitespace")
        pos += 1
        expected_bytes = width * height * 3
        pixels = raw[pos:]
        if len(pixels) < expected_bytes:
            raise ValueError(
                f"{path}: truncated P6 raster data ({len(pixels)} < {expected_bytes} bytes)"
            )
        if len(pixels) > expected_bytes:
            pixels = pixels[:expected_bytes]
        return width, height, pixels

    # P3 ASCII fallback
    vals = []
    expected_vals = width * height * 3
    while len(vals) < expected_vals and pos < len(raw):
        tok, pos = _read_token(raw, pos)
        vals.append(int(tok))
    if len(vals) != expected_vals:
        raise ValueError(f"{path}: truncated P3 raster data ({len(vals)} != {expected_vals})")
    return width, height, bytes(vals)


def check_non_blank(rgb: bytes, label: str) -> None:
    if not rgb:
        raise ValueError(f"{label}: empty pixel buffer")
    first_px = rgb[0:3]
    non_zero = False
    non_uniform = False
    # Fast scan in 3-byte steps using slice/byte comparisons
    # First check if all bytes are identical to first byte -> fast blank/uniform reject
    if rgb == first_px * (len(rgb) // 3):
        raise ValueError(
            f"{label}: frame is uniform solid color RGB=({first_px[0]},{first_px[1]},{first_px[2]})"
        )
    # Check if at least some non-zero luminance exists
    for i in range(0, min(len(rgb), 3 * 4096), 3):
        if rgb[i] or rgb[i + 1] or rgb[i + 2]:
            non_zero = True
            break
    if not non_zero:
        if any(rgb):
            non_zero = True
    if not non_zero:
        raise ValueError(f"{label}: frame is completely black")

    # Verify non-trivial spatial variation (at least > 16 distinct pixel bytes or > 0.01% non-bg)
    r0, g0, b0 = first_px
    diff_samples = 0
    stride = max(3, (len(rgb) // 3 // 20000) * 3)
    for i in range(0, len(rgb), stride):
        if rgb[i] != r0 or rgb[i + 1] != g0 or rgb[i + 2] != b0:
            diff_samples += 1
            if diff_samples >= 8:
                non_uniform = True
                break
    if not non_uniform:
        # Full scan fallback for small sparse UI frames
        for i in range(0, len(rgb), 3):
            if rgb[i] != r0 or rgb[i + 1] != g0 or rgb[i + 2] != b0:
                diff_samples += 1
                if diff_samples >= 8:
                    non_uniform = True
                    break
    if not non_uniform:
        raise ValueError(f"{label}: frame lacks meaningful non-blank content (< 8 varied pixels)")


def compute_rgb_psnr(rgb_a: bytes, rgb_b: bytes) -> Tuple[float, float]:
    if len(rgb_a) != len(rgb_b):
        raise ValueError(f"Buffer size mismatch: {len(rgb_a)} vs {len(rgb_b)}")
    n = len(rgb_a)
    if n == 0:
        raise ValueError("Zero-length image")

    try:
        import numpy as np  # type: ignore

        a = np.frombuffer(rgb_a, dtype=np.uint8).astype(np.int32)
        b = np.frombuffer(rgb_b, dtype=np.uint8).astype(np.int32)
        diff = a - b
        mse = float(np.mean(diff * diff, dtype=np.float64))
    except ImportError:
        # Fast pure-Python fallback using chunked memoryviews & integer arithmetic
        sq_sum = 0
        # 256-entry LUT is huge for pairs, so iterate in 1-byte steps via sum(map)
        sq_lut = [d * d for d in range(-255, 256)]
        offset = 255
        mv_a = memoryview(rgb_a)
        mv_b = memoryview(rgb_b)
        for x, y in zip(mv_a, mv_b):
            sq_sum += sq_lut[x - y + offset]
        mse = sq_sum / float(n)

    if mse == 0.0:
        return 0.0, float("inf")
    psnr = 10.0 * math.log10((255.0 * 255.0) / mse)
    return mse, psnr


def verify_pair(
    golden_path: Path,
    ref_path: Path,
    min_psnr: float = DEFAULT_MIN_PSNR_DB,
    expected_w: int = EXPECTED_WIDTH,
    expected_h: int = EXPECTED_HEIGHT,
) -> Tuple[float, float]:
    gw, gh, g_rgb = load_ppm_rgb(golden_path)
    rw, rh, r_rgb = load_ppm_rgb(ref_path)

    if (gw, gh) != (expected_w, expected_h):
        raise ValueError(
            f"Golden frame resolution {gw}x{gh} != expected {expected_w}x{expected_h}"
        )
    if (rw, rh) != (expected_w, expected_h):
        raise ValueError(
            f"Reference frame resolution {rw}x{rh} != expected {expected_w}x{expected_h}"
        )

    check_non_blank(g_rgb, f"Golden({golden_path.name})")
    check_non_blank(r_rgb, f"Reference({ref_path.name})")

    mse, psnr = compute_rgb_psnr(g_rgb, r_rgb)
    if psnr < min_psnr:
        raise AssertionError(
            f"PSNR {psnr:.3f} dB < required {min_psnr:.2f} dB (MSE={mse:.4f})"
        )
    return mse, psnr


def _write_p6(path: Path, width: int, height: int, rgb: bytes) -> None:
    header = f"P6\n{width} {height}\n255\n".encode("ascii")
    path.write_bytes(header + rgb)


def run_self_test() -> int:
    print("=== verify_golden_psnr.py self-test (3040x1904) ===")
    w, h = EXPECTED_WIDTH, EXPECTED_HEIGHT
    n_bytes = w * h * 3

    # Build deterministic gradient + test pattern (17.36 MB)
    row = bytearray(w * 3)
    for x in range(w):
        row[x * 3 + 0] = (x * 255) // w
        row[x * 3 + 1] = ((x * 7) & 0xFF)
        row[x * 3 + 2] = 64
    base_rgb = bytes(row) * h

    with tempfile.TemporaryDirectory(prefix="dw8_psnr_test_") as td:
        tmp = Path(td)
        ref_p = tmp / "ref_3040x1904.ppm"
        exact_p = tmp / "exact_3040x1904.ppm"
        near_p = tmp / "near_3040x1904.ppm"
        bad_p = tmp / "bad_3040x1904.ppm"
        blank_p = tmp / "blank_3040x1904.ppm"
        small_p = tmp / "wrong_res.ppm"

        _write_p6(ref_p, w, h, base_rgb)
        _write_p6(exact_p, w, h, base_rgb)

        # +2 luma offset -> MSE = 4.0 -> PSNR = 10*log10(65025/4) = 42.11 dB >= 35.0 dB
        near_rgb = bytes((b + 2 if b <= 253 else b - 2) for b in range(256))
        near_buf = base_rgb.translate(near_rgb)
        _write_p6(near_p, w, h, near_buf)

        # Large degradation (+30 offset) -> MSE = 900 -> PSNR = 18.59 dB < 35.0 dB
        bad_lut = bytes((b + 30 if b <= 225 else b - 30) for b in range(256))
        _write_p6(bad_p, w, h, base_rgb.translate(bad_lut))

        # Blank all-black frame
        _write_p6(blank_p, w, h, b"\x00" * n_bytes)

        # Wrong resolution
        _write_p6(small_p, 1280, 720, b"\x7f" * (1280 * 720 * 3))

        mse1, psnr1 = verify_pair(exact_p, ref_p)
        assert mse1 == 0.0 and math.isinf(psnr1)
        print(f"[PASS] Identical 3040x1904 frames: MSE={mse1:.4f}, PSNR=inf dB")

        mse2, psnr2 = verify_pair(near_p, ref_p)
        assert 41.5 <= psnr2 <= 42.5
        print(f"[PASS] Near-identical 3040x1904 frames: MSE={mse2:.4f}, PSNR={psnr2:.3f} dB (>= 35.0 dB)")

        try:
            verify_pair(bad_p, ref_p)
            raise RuntimeError("Expected failure for degraded frame")
        except AssertionError as e:
            print(f"[PASS] Degraded frame rejected: {e}")

        try:
            verify_pair(blank_p, ref_p)
            raise RuntimeError("Expected failure for blank frame")
        except ValueError as e:
            print(f"[PASS] Blank frame rejected: {e}")

        try:
            verify_pair(small_p, ref_p)
            raise RuntimeError("Expected failure for wrong resolution")
        except ValueError as e:
            print(f"[PASS] Wrong resolution rejected: {e}")

    print("=== verify_golden_psnr.py self-test PASSED ===")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Verify 3040x1904 Lavapipe golden PPM against dxvk-native reference PPM"
    )
    parser.add_argument("golden_ppm", nargs="?", help="Path to 3040x1904 Lavapipe golden PPM")
    parser.add_argument("reference_ppm", nargs="?", help="Path to 3040x1904 dxvk-native reference PPM")
    parser.add_argument("--min-psnr", type=float, default=DEFAULT_MIN_PSNR_DB,
                        help=f"Minimum acceptable RGB PSNR in dB (default: {DEFAULT_MIN_PSNR_DB})")
    parser.add_argument("--width", type=int, default=EXPECTED_WIDTH)
    parser.add_argument("--height", type=int, default=EXPECTED_HEIGHT)
    parser.add_argument("--self-test", action="store_true", help="Run built-in PSNR/sanity self-tests")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    if not args.golden_ppm or not args.reference_ppm:
        parser.error("golden_ppm and reference_ppm are required unless --self-test is passed")

    golden = Path(args.golden_ppm)
    ref = Path(args.reference_ppm)
    if not golden.is_file():
        print(f"[FAIL] Golden PPM missing: {golden}", file=sys.stderr)
        return 1
    if not ref.is_file():
        print(f"[FAIL] Reference PPM missing: {ref}", file=sys.stderr)
        return 1

    try:
        mse, psnr = verify_pair(golden, ref, args.min_psnr, args.width, args.height)
    except Exception as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        return 1

    psnr_str = "inf" if math.isinf(psnr) else f"{psnr:.3f}"
    print(f"[PASS] Golden frame PSNR={psnr_str} dB (MSE={mse:.4f}, threshold>={args.min_psnr:.2f} dB, {args.width}x{args.height})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
