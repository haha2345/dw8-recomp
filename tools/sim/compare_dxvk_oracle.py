#!/usr/bin/env python3
"""
tools/sim/compare_dxvk_oracle.py

DXVK 1:1 visual oracle comparator and standalone local-artifact scanner
(Phase C milestone M3.5 / WP-C4, NEW-C01, RT-C03, RT-C11).

Modes:
  1. Reference comparison (`--ref <imgA> --test <imgB>`):
     - Enforces strict identical resolution (e.g. 1920x1200 vs 1920x1200) unless
       `--allow-downsample` is explicitly passed for advisory 3040x1904 checks.
     - Computes global luminance SSIM (>= 0.985) and PSNR (>= 35.0 dB).
     - Runs integral-image 16x16 sliding-window patch analysis (min_patch_ssim,
       local MAE, high-delta pixel count) so even <0.3% localized eye/mouth
       corruption triggers VISUAL_ARTIFACT_FAIL.
     - Detects hard-edge pure-black triangular/polygonal occlusion anomalies
       newly appearing in `test`.
  2. Standalone scan (`--scan-only <imgPath>`):
     - Detects razor-sharp pure-black triangular/polygonal occlusions
       (e.g. NEW-C01 Lu Bu left shoulder armor & collar wedges) and localized
       high-contrast blocky seam discontinuities without needing a reference frame.

Optionally writes `--heatmap-out <png>` with red boxes around flagged regions.
Exit codes: 0 = PASS, 1 = VISUAL_ARTIFACT_FAIL, 2 = RESOLUTION_MISMATCH / error.
"""

from __future__ import annotations

import argparse
import collections
import json
import math
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

import numpy as np
from PIL import Image, ImageDraw

SCHEMA_VERSION = "dw8-dxvk-oracle/v1"
VERDICT_PASS = "PASS"
VERDICT_ARTIFACT_FAIL = "VISUAL_ARTIFACT_FAIL"
VERDICT_RES_MISMATCH = "RESOLUTION_MISMATCH"

DEFAULT_MIN_SSIM = 0.985
DEFAULT_MIN_PSNR_DB = 35.0
DEFAULT_PATCH_SIZE = 16
DEFAULT_PATCH_STRIDE = 8
DEFAULT_MIN_PATCH_SSIM = 0.80
DEFAULT_MAX_PATCH_MAE = 18.0
DEFAULT_BLACK_THRESH = 4
DEFAULT_SHARP_EDGE_DELTA = 60.0

_SSIM_C1 = (0.01 * 255.0) ** 2
_SSIM_C2 = (0.03 * 255.0) ** 2


def load_rgb(path: Path) -> np.ndarray:
    """Load PNG/PPM/BMP image as contiguous RGB uint8 array [H, W, 3]."""
    with Image.open(path) as im:
        return np.ascontiguousarray(im.convert("RGB"), dtype=np.uint8)


def rgb_to_luma(rgb: np.ndarray) -> np.ndarray:
    """BT.601 luminance [H, W] in float64 [0..255]."""
    r = rgb[:, :, 0].astype(np.float64)
    g = rgb[:, :, 1].astype(np.float64)
    b = rgb[:, :, 2].astype(np.float64)
    return 0.299 * r + 0.587 * g + 0.114 * b


def _box_sum_2d(img: np.ndarray, k: int) -> np.ndarray:
    """Exact integral-image box sum over every kxk window -> [H-k+1, W-k+1]."""
    h, w = img.shape
    if h < k or w < k:
        return np.empty((0, 0), dtype=np.float64)
    pad = np.zeros((h + 1, w + 1), dtype=np.float64)
    pad[1:, 1:] = img.cumsum(axis=0).cumsum(axis=1)
    return pad[k:, k:] - pad[:-k, k:] - pad[k:, :-k] + pad[:-k, :-k]


def compute_ssim_map_16(
    luma_a: np.ndarray,
    luma_b: np.ndarray,
    patch_size: int = DEFAULT_PATCH_SIZE,
) -> np.ndarray:
    """Vectorized SSIM map over every patch_size x patch_size window."""
    h, w = luma_a.shape
    k = min(patch_size, h, w)
    if k < 4:
        return np.array([[1.0]], dtype=np.float64)
    inv = 1.0 / float(k * k)
    mu_x = _box_sum_2d(luma_a, k) * inv
    mu_y = _box_sum_2d(luma_b, k) * inv
    mu_x2 = mu_x * mu_x
    mu_y2 = mu_y * mu_y
    mu_xy = mu_x * mu_y

    sig_x2 = np.maximum(0.0, _box_sum_2d(luma_a * luma_a, k) * inv - mu_x2)
    sig_y2 = np.maximum(0.0, _box_sum_2d(luma_b * luma_b, k) * inv - mu_y2)
    sig_xy = _box_sum_2d(luma_a * luma_b, k) * inv - mu_xy

    num = (2.0 * mu_xy + _SSIM_C1) * (2.0 * sig_xy + _SSIM_C2)
    den = (mu_x2 + mu_y2 + _SSIM_C1) * (sig_x2 + sig_y2 + _SSIM_C2)
    return num / np.maximum(den, 1e-12)


def compute_psnr_db(rgb_a: np.ndarray, rgb_b: np.ndarray) -> Tuple[float, bool]:
    diff = rgb_a.astype(np.float64) - rgb_b.astype(np.float64)
    mse = float(np.mean(diff * diff))
    if mse == 0.0:
        return 999.0, True
    return float(20.0 * math.log10(255.0 / math.sqrt(mse))), False


def _connected_components_4(mask: np.ndarray) -> Tuple[np.ndarray, int]:
    """Fast pure-NumPy/Python 4-connected component labeling via deque BFS."""
    h, w = mask.shape
    labels = np.zeros((h, w), dtype=np.int32)
    cur_label = 0
    ys, xs = np.where(mask)
    for idx in range(len(ys)):
        sy, sx = int(ys[idx]), int(xs[idx])
        if labels[sy, sx] != 0:
            continue
        cur_label += 1
        labels[sy, sx] = cur_label
        q = collections.deque([(sy, sx)])
        while q:
            cy, cx = q.popleft()
            if cy > 0 and mask[cy - 1, cx] and labels[cy - 1, cx] == 0:
                labels[cy - 1, cx] = cur_label
                q.append((cy - 1, cx))
            if cy + 1 < h and mask[cy + 1, cx] and labels[cy + 1, cx] == 0:
                labels[cy + 1, cx] = cur_label
                q.append((cy + 1, cx))
            if cx > 0 and mask[cy, cx - 1] and labels[cy, cx - 1] == 0:
                labels[cy, cx - 1] = cur_label
                q.append((cy, cx - 1))
            if cx + 1 < w and mask[cy, cx + 1] and labels[cy, cx + 1] == 0:
                labels[cy, cx + 1] = cur_label
                q.append((cy, cx + 1))
    return labels, cur_label


def detect_black_triangle_regions(
    rgb: np.ndarray,
    ref_rgb: Optional[np.ndarray] = None,
    black_thresh: int = DEFAULT_BLACK_THRESH,
    sharp_delta: float = DEFAULT_SHARP_EDGE_DELTA,
    min_area_px: Optional[int] = None,
) -> List[dict]:
    """Detect razor-sharp pure-black triangular/polygonal occlusion regions."""
    h, w, _ = rgb.shape
    if min_area_px is None:
        # Scale minimum region size cleanly with image resolution (e.g. ~800px at 3040x1904, >=150px on small ROIs)
        min_area_px = max(150, int(0.00015 * h * w))

    # Downsample by integer factor for fast CC labeling on large frames while keeping exact sharp-edge checks.
    step = 4 if max(h, w) >= 1600 else (2 if max(h, w) >= 600 else 1)
    small = rgb[::step, ::step]
    sh, sw, _ = small.shape
    # Threshold core at black_thresh+8 (<=12) so 1-px dark fringes don't hide the razor-sharp jump to sky/armor,
    # while requiring genuine pure-black (<=4) pixels to make up >=20% of the component.
    pure_small = (small[:, :, 0] <= black_thresh) & (small[:, :, 1] <= black_thresh) & (small[:, :, 2] <= black_thresh)
    mask = (small[:, :, 0] <= black_thresh + 8) & (small[:, :, 1] <= black_thresh + 8) & (small[:, :, 2] <= black_thresh + 8)

    if ref_rgb is not None:
        rsmall = ref_rgb[::step, ::step]
        ref_dark = (rsmall[:, :, 0] <= black_thresh + 14) & (rsmall[:, :, 1] <= black_thresh + 14) & (rsmall[:, :, 2] <= black_thresh + 14)
        # Only flag NEW pure-black occlusions absent in reference
        pure_small = pure_small & (~ref_dark)
        mask = mask & (~ref_dark)

    min_small_area = max(10, min_area_px // (step * step))
    if int(pure_small.sum()) < min_small_area:
        return []

    labels, n_labels = _connected_components_4(mask)
    luma_small = rgb_to_luma(small)
    regions: List[dict] = []
    is_full_frame = (w >= 1280 and h >= 720)

    for lbl in range(1, n_labels + 1):
        comp = labels == lbl
        area_s = int(comp.sum())
        pure_s = int((comp & pure_small).sum())
        if area_s < min_small_area or pure_s < min_small_area:
            continue
        if (pure_s / max(1, area_s)) < 0.20:
            continue
        # In no-reference full-frame scan, exclude giant (>20% screen) whole-character/night silhouettes
        if ref_rgb is None and is_full_frame and (area_s * step * step) > int(0.20 * h * w):
            continue
        ys, xs = np.where(comp)
        sy0, sy1 = int(ys.min()), int(ys.max()) + 1
        sx0, sx1 = int(xs.min()), int(xs.max()) + 1
        pys, pxs = np.where(comp & pure_small)
        # A genuine 2D triangular/polygonal occlusion has a pure-black core spanning >= 2
        # downsampled cells in BOTH axes (excludes 1-px outer framebuffer/post-process D3D9
        # half-texel border lines at x=0 or y=0 even when adjacent to dark night terrain).
        if (
            (sx1 - sx0) < 2
            or (sy1 - sy0) < 2
            or (int(pxs.max()) + 1 - int(pxs.min())) < 2
            or (int(pys.max()) + 1 - int(pys.min())) < 2
        ):
            continue
        bbox_area_s = max(1, (sy1 - sy0) * (sx1 - sx0))
        fill_ratio = float(area_s) / float(bbox_area_s)

        # Compute 1-px exterior ring around dark component (catches sharp jump across 1-2 px border)
        dil = np.zeros_like(comp)
        dil[1:, :] |= comp[:-1, :]
        dil[:-1, :] |= comp[1:, :]
        dil[:, 1:] |= comp[:, :-1]
        dil[:, :-1] |= comp[:, 1:]
        ring = dil & (~comp)
        if ref_rgb is None and is_full_frame:
            sub_y = int(0.80 * small.shape[0])
            sub_mask = np.zeros_like(ring)
            sub_mask[sub_y:, :] = luma_small[sub_y:, :] >= 185.0
            ring = ring & (~sub_mask)
        if int(ring.sum()) < 8:
            continue

        ring_luma = luma_small[ring]
        sharp_ratio = float(np.mean(ring_luma >= sharp_delta))
        ring_max = float(ring_luma.max())
        ring_mean = float(ring_luma.mean())

        # Measure sharp gradient at FULL resolution on a padded bbox (handles edges touching crop border)
        pad_px = max(2, step)
        fy0, fy1 = max(0, sy0 * step - pad_px), min(h, sy1 * step + pad_px)
        fx0, fx1 = max(0, sx0 * step - pad_px), min(w, sx1 * step + pad_px)
        roi_full = rgb[fy0:fy1, fx0:fx1]
        luma_full = rgb_to_luma(roi_full)
        gx_f = np.abs(np.diff(luma_full, axis=1)) if luma_full.shape[1] > 1 else np.zeros((1, 1))
        gy_f = np.abs(np.diff(luma_full, axis=0)) if luma_full.shape[0] > 1 else np.zeros((1, 1))
        if ref_rgb is None and is_full_frame:
            full_y = np.arange(fy0, fy1)[:, None]
            sub_px = (full_y >= int(0.80 * h)) & (luma_full >= 185.0)
            if luma_full.shape[1] > 1:
                gx_f = np.where(~(sub_px[:, :-1] | sub_px[:, 1:]), gx_f, 0.0)
            if luma_full.shape[0] > 1:
                gy_f = np.where(~(sub_px[:-1, :] | sub_px[1:, :]), gy_f, 0.0)
        max_step = float(max(gx_f.max(), gy_f.max()))
        sharp_full_px = int((gx_f >= sharp_delta).sum() + (gy_f >= sharp_delta).sum())

        # A natural dark night shadow has soft low-gradient boundary (max_step < 45, sharp_full_px == 0).
        # A NEW-C01 hard-edge black triangle has pure-black core jumping abruptly to bright armor/sky
        # (max_step >= 75 and either high ring contrast OR dozens of razor-sharp full-res edge pixels).
        is_hard_black_triangle = (
            max_step >= sharp_delta + 15.0
            and fill_ratio <= 0.88
            and (
                (sharp_ratio >= 0.15 and ring_max >= sharp_delta + 15.0)
                or (sharp_full_px >= 24 and ring_max >= sharp_delta * 0.5)
            )
        )
        if is_hard_black_triangle:
            regions.append({
                "bbox_px": [fx0, fy0, fx1, fy1],
                "area_px": int(area_s * step * step),
                "fill_ratio": round(fill_ratio, 3),
                "sharp_edge_ratio": round(sharp_ratio, 3),
                "ring_mean_luma": round(ring_mean, 2),
                "ring_max_luma": round(ring_max, 2),
                "max_fullres_step": round(max_step, 2),
            })

    regions.sort(key=lambda r: r["area_px"], reverse=True)
    return regions


def detect_blocky_seam_patches(
    rgb: np.ndarray,
    patch_size: int = DEFAULT_PATCH_SIZE,
    black_regions: Optional[List[dict]] = None,
) -> Tuple[int, Optional[List[int]]]:
    """Standalone detector for razor-sharp pure-black occlusion seam patches (excludes 2D HUD/subtitle glyphs)."""
    regions = detect_black_triangle_regions(rgb, ref_rgb=None) if black_regions is None else black_regions
    if not regions:
        return 0, None
    h, w, _ = rgb.shape
    luma = rgb_to_luma(rgb)
    dark = (
        (rgb[:, :, 0] <= DEFAULT_BLACK_THRESH + 14)
        & (rgb[:, :, 1] <= DEFAULT_BLACK_THRESH + 14)
        & (rgb[:, :, 2] <= DEFAULT_BLACK_THRESH + 14)
    )
    count = 0
    worst_score = 0.0
    worst_bbox: Optional[List[int]] = None
    step = max(8, patch_size // 2)
    for r in regions:
        bx0, by0, bx1, by1 = r["bbox_px"]
        for y in range(max(0, (by0 // step) * step), min(h - patch_size + 1, by1), step):
            for x in range(max(0, (bx0 // step) * step), min(w - patch_size + 1, bx1), step):
                pd = dark[y:y + patch_size, x:x + patch_size]
                if not pd.any() or pd.all():
                    continue
                pl = luma[y:y + patch_size, x:x + patch_size]
                gx = np.abs(np.diff(pl, axis=1))
                gy = np.abs(np.diff(pl, axis=0))
                mx = float(max(gx.max(), gy.max()))
                if mx >= DEFAULT_SHARP_EDGE_DELTA:
                    count += 1
                    if mx > worst_score:
                        worst_score = mx
                        worst_bbox = [x, y, x + patch_size, y + patch_size]
    return count, worst_bbox


def _write_heatmap(
    base_rgb: np.ndarray,
    boxes: List[Tuple[List[int], Tuple[int, int, int]]],
    out_path: Path,
    diff_rgb: Optional[np.ndarray] = None,
) -> None:
    canvas = base_rgb.copy()
    if diff_rgb is not None:
        # Blend subtle red intensity map where pixel deltas occur
        delta = np.max(np.abs(base_rgb.astype(np.int16) - diff_rgb.astype(np.int16)), axis=2)
        hi = delta >= 10
        canvas[hi, 0] = np.clip(canvas[hi, 0].astype(np.int16) + delta[hi] * 2, 0, 255).astype(np.uint8)
        canvas[hi, 1] = (canvas[hi, 1].astype(np.int16) // 2).astype(np.uint8)
        canvas[hi, 2] = (canvas[hi, 2].astype(np.int16) // 2).astype(np.uint8)

    im = Image.fromarray(canvas)
    draw = ImageDraw.Draw(im)
    for (x0, y0, x1, y1), color in boxes:
        draw.rectangle([x0, y0, max(x0, x1 - 1), max(y0, y1 - 1)], outline=color, width=3)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    im.save(out_path)


def compare_images(
    ref_path: Path,
    test_path: Path,
    min_ssim: float = DEFAULT_MIN_SSIM,
    min_psnr_db: float = DEFAULT_MIN_PSNR_DB,
    min_patch_ssim: float = DEFAULT_MIN_PATCH_SSIM,
    max_patch_mae: float = DEFAULT_MAX_PATCH_MAE,
    patch_size: int = DEFAULT_PATCH_SIZE,
    patch_stride: int = DEFAULT_PATCH_STRIDE,
    allow_downsample: bool = False,
    heatmap_out: Optional[Path] = None,
) -> Tuple[int, dict]:
    ref_rgb = load_rgb(ref_path)
    test_rgb = load_rgb(test_path)
    rh, rw, _ = ref_rgb.shape
    th, tw, _ = test_rgb.shape
    downsampled = False

    if (rh, rw) != (th, tw):
        if not allow_downsample:
            return 2, {
                "schema_version": SCHEMA_VERSION,
                "mode": "compare",
                "verdict": VERDICT_RES_MISMATCH,
                "ref_resolution": [rw, rh],
                "test_resolution": [tw, th],
                "reasons": [f"resolution mismatch: ref={rw}x{rh} vs test={tw}x{th} (pass --allow-downsample for advisory mode)"],
            }
        target_w, target_h = min(rw, tw), min(rh, th)
        if (rw, rh) != (target_w, target_h):
            ref_rgb = np.ascontiguousarray(Image.fromarray(ref_rgb).resize((target_w, target_h), Image.Resampling.BILINEAR))
        if (tw, th) != (target_w, target_h):
            test_rgb = np.ascontiguousarray(Image.fromarray(test_rgb).resize((target_w, target_h), Image.Resampling.BILINEAR))
        downsampled = True

    ref_luma = rgb_to_luma(ref_rgb)
    test_luma = rgb_to_luma(test_rgb)
    ssim_map = compute_ssim_map_16(ref_luma, test_luma, patch_size=patch_size)
    global_ssim = float(np.mean(ssim_map))
    psnr_db, exact_match = compute_psnr_db(ref_rgb, test_rgb)

    # Strided 16x16 patch evaluation (R-C07: distinguish <=4-pixel binary alpha-test tips and
    # 1-px-thick shallow-slope 4-bit Lavapipe vs 8-bit GPU subpixel silhouette edge shifts
    # on existing lit edges with MAE < 2.5 from genuine 2D corrupt blocks, cracks, or streaks)
    win_sz = min(patch_size, int(ref_luma.shape[0]), int(ref_luma.shape[1]))
    s_sub = ssim_map[::patch_stride, ::patch_stride]
    abs_diff = np.mean(np.abs(ref_rgb.astype(np.float64) - test_rgb.astype(np.float64)), axis=2)
    mae_map = _box_sum_2d(abs_diff, win_sz) / float(patch_size * patch_size)
    m_sub = mae_map[::patch_stride, ::patch_stride]
    px_diff_map = _box_sum_2d((abs_diff > 8.0).astype(np.float64), win_sz)
    px_diff_sub = px_diff_map[::patch_stride, ::patch_stride]
    isolated_edge_round = (px_diff_sub <= 4.0) & (m_sub < 2.5)
    eff_s_sub = np.where(isolated_edge_round, 1.0, s_sub).copy()

    cand_ys, cand_xs = np.where((eff_s_sub < min_patch_ssim) & (m_sub < 2.5))
    for cy, cx in zip(cand_ys.tolist(), cand_xs.tolist()):
        py = cy * patch_stride
        px = cx * patch_stride
        hi = abs_diff[py:py + win_sz, px:px + win_sz] > 8.0
        n_hi = int(hi.sum())
        if n_hi == 0 or n_hi > 12:
            continue
        hys, hxs = np.where(hi)
        span_h = int(hys.max() - hys.min()) + 1
        span_w = int(hxs.max() - hxs.min()) + 1
        if span_h != 1 and span_w != 1:
            continue
        t_patch = test_luma[py:py + win_sz, px:px + win_sz]
        r_patch = ref_luma[py:py + win_sz, px:px + win_sz]
        # Never excuse pure-black cracks/seams; require an existing pre-present edge in ref
        if float(t_patch[hi].min()) <= 20.0:
            continue
        y0 = max(0, int(hys.min()) - 1)
        y1 = min(win_sz, int(hys.max()) + 2)
        x0 = max(0, int(hxs.min()) - 1)
        x1 = min(win_sz, int(hxs.max()) + 2)
        ref_band = r_patch[y0:y1, x0:x1]
        if float(ref_band.max() - ref_band.min()) >= 20.0 and float(t_patch[hi].max()) <= float(ref_band.max()) + 10.0:
            eff_s_sub[cy, cx] = 1.0

    min_idx = np.unravel_index(int(np.argmin(eff_s_sub)), eff_s_sub.shape)
    worst_ssim = float(eff_s_sub[min_idx])
    wy = int(min_idx[0] * patch_stride)
    wx = int(min_idx[1] * patch_stride)
    worst_bbox = [wx, wy, min(ref_rgb.shape[1], wx + patch_size), min(ref_rgb.shape[0], wy + patch_size)]

    bad_mask = (eff_s_sub < min_patch_ssim) | (m_sub > max_patch_mae)
    bad_patch_count = int(bad_mask.sum())
    max_mae_patch = float(m_sub.max()) if m_sub.size else 0.0

    # New pure-black sharp-edge triangle occlusion check
    black_regions = detect_black_triangle_regions(test_rgb, ref_rgb=ref_rgb)

    reasons: List[str] = []
    if global_ssim < min_ssim:
        reasons.append(f"global SSIM {global_ssim:.5f} < {min_ssim:.5f}")
    if psnr_db < min_psnr_db:
        reasons.append(f"global PSNR {psnr_db:.2f} dB < {min_psnr_db:.2f} dB")
    if worst_ssim < min_patch_ssim:
        reasons.append(f"worst 16x16 patch SSIM {worst_ssim:.4f} < {min_patch_ssim:.4f} at {worst_bbox}")
    if max_mae_patch > max_patch_mae:
        reasons.append(f"max 16x16 patch MAE {max_mae_patch:.2f} > {max_patch_mae:.2f}")
    if black_regions:
        reasons.append(f"detected {len(black_regions)} new hard-edge pure-black triangle region(s)")

    verdict = VERDICT_PASS if not reasons else VERDICT_ARTIFACT_FAIL
    if heatmap_out is not None:
        boxes: List[Tuple[List[int], Tuple[int, int, int]]] = []
        if worst_ssim < min_patch_ssim or max_mae_patch > max_patch_mae:
            boxes.append((worst_bbox, (255, 48, 48)))
        for br in black_regions[:10]:
            boxes.append((br["bbox_px"], (255, 0, 255)))
        _write_heatmap(test_rgb, boxes, heatmap_out, diff_rgb=ref_rgb)

    payload = {
        "schema_version": SCHEMA_VERSION,
        "mode": "compare",
        "verdict": verdict,
        "ref_path": str(ref_path),
        "test_path": str(test_path),
        "resolution": [int(test_rgb.shape[1]), int(test_rgb.shape[0])],
        "downsampled": downsampled,
        "exact_match": exact_match,
        "ssim": round(global_ssim, 6),
        "psnr_db": round(psnr_db, 3),
        "min_patch_ssim": round(worst_ssim, 6),
        "max_patch_mae": round(max_mae_patch, 3),
        "bad_patch_count": bad_patch_count,
        "worst_patch_bbox": worst_bbox,
        "black_triangle_regions": black_regions,
        "reasons": reasons,
    }
    return (0 if verdict == VERDICT_PASS else 1), payload


def scan_single_image(
    img_path: Path,
    heatmap_out: Optional[Path] = None,
    min_blocky_patches: int = 8,
) -> Tuple[int, dict]:
    rgb = load_rgb(img_path)
    black_regions = detect_black_triangle_regions(rgb, ref_rgb=None)
    blocky_count, worst_seam_bbox = detect_blocky_seam_patches(rgb, black_regions=black_regions)

    reasons: List[str] = []
    if black_regions:
        reasons.append(f"detected {len(black_regions)} hard-edge pure-black triangle region(s)")
    if blocky_count >= min_blocky_patches:
        reasons.append(f"detected {blocky_count} sharp blocky-seam patch(es) >= {min_blocky_patches}")

    verdict = VERDICT_PASS if not reasons else VERDICT_ARTIFACT_FAIL
    if heatmap_out is not None:
        boxes: List[Tuple[List[int], Tuple[int, int, int]]] = [
            (br["bbox_px"], (255, 48, 48)) for br in black_regions[:12]
        ]
        if worst_seam_bbox is not None and blocky_count >= min_blocky_patches:
            boxes.append((worst_seam_bbox, (255, 200, 0)))
        _write_heatmap(rgb, boxes, heatmap_out, diff_rgb=None)

    payload = {
        "schema_version": SCHEMA_VERSION,
        "mode": "scan_only",
        "verdict": verdict,
        "test_path": str(img_path),
        "resolution": [int(rgb.shape[1]), int(rgb.shape[0])],
        "ssim": None,
        "psnr_db": None,
        "min_patch_ssim": None,
        "bad_patch_count": blocky_count,
        "blocky_seam_count": blocky_count,
        "worst_patch_bbox": worst_seam_bbox,
        "black_triangle_regions": black_regions,
        "reasons": reasons,
    }
    return (0 if verdict == VERDICT_PASS else 1), payload


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="DXVK 1:1 visual oracle comparator & NEW-C01 artifact scanner")
    parser.add_argument("--ref", type=Path, help="Reference image (DXVK 1920x1200 PPM/PNG)")
    parser.add_argument("--test", type=Path, help="Test image (vk_adreno PPM/PNG)")
    parser.add_argument("--scan-only", type=Path, help="Standalone no-reference local artifact scan")
    parser.add_argument("--allow-downsample", action="store_true", help="Allow advisory comparison of mismatched resolutions")
    parser.add_argument("--min-ssim", type=float, default=DEFAULT_MIN_SSIM)
    parser.add_argument("--min-psnr", type=float, default=DEFAULT_MIN_PSNR_DB)
    parser.add_argument("--min-patch-ssim", type=float, default=DEFAULT_MIN_PATCH_SSIM)
    parser.add_argument("--max-patch-mae", type=float, default=DEFAULT_MAX_PATCH_MAE)
    parser.add_argument("--heatmap-out", type=Path, help="Optional annotated heatmap PNG output")
    parser.add_argument("--json-out", type=Path, help="Optional JSON report output path")
    args = parser.parse_args(argv)

    if args.scan_only:
        rc, payload = scan_single_image(args.scan_only, heatmap_out=args.heatmap_out)
    elif args.ref and args.test:
        rc, payload = compare_images(
            args.ref,
            args.test,
            min_ssim=args.min_ssim,
            min_psnr_db=args.min_psnr,
            min_patch_ssim=args.min_patch_ssim,
            max_patch_mae=args.max_patch_mae,
            allow_downsample=args.allow_downsample,
            heatmap_out=args.heatmap_out,
        )
    else:
        parser.error("provide either (--ref and --test) or --scan-only")
        return 2

    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    print(json.dumps(payload, ensure_ascii=False))
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
