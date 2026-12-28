#!/usr/bin/env python3
"""
tools/sim/test_dxvk_oracle.py

Double-blind D-08 unit test suite for Phase C M3.5 Part 1:
  - Fixture check: `tests/fixtures/new_c01_lubu_bad_patches.npz` (< 1 MiB, 6 real ROIs)
  - Fault injection (100% caught -> VISUAL_ARTIFACT_FAIL / RESOLUTION_MISMATCH):
      * Inject real NEW-C01 Lu Bu eye/mouth bad patch (< 0.3% of 1920x1200 image) -> FAIL
      * Inject real NEW-C01 left-shoulder black triangle patch -> FAIL
      * Standalone `--scan-only` on real Phase B `S3_XLCombat_VCOMP4_xl_combat_peak_3040x1904.png`
        and `S3b_XLCombat_ForceOMP1_xl_combat_peak_omp1_3040x1904.png` -> FAIL
      * Standalone `--scan-only` on saved `.npz` shoulder & mouth/eye ROIs -> FAIL
      * Resolution mismatch (1920x1200 vs 3040x1904 without --allow-downsample) -> exit(2)
      * Heatmap PNG generated when flagged
  - Positive control (0 false positives -> PASS, exit 0):
      * Identical 1920x1200 clean frame -> PASS (SSIM=1.0, PSNR=999.0, 0 bad patches)
      * Mildly quantized (PSNR >= 40 dB, SSIM >= 0.995) 1920x1200 pair -> PASS
      * Smooth dark-night scene with natural soft shadow gradient -> PASS (0 black-triangle FP)
"""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np
from PIL import Image

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import compare_dxvk_oracle as ora  # noqa: E402

NPZ_PATH = REPO_ROOT / "tests" / "fixtures" / "new_c01_lubu_bad_patches.npz"
PY_BIN = sys.executable

S3_PNG = Path.home() / "workspace/dw8-recomp/build/host_pc/y700_matrix_out/wave1_cold/S3_XLCombat_VCOMP4/shots/S3_XLCombat_VCOMP4_xl_combat_peak_3040x1904.png"
S3B_PNG = Path.home() / "workspace/dw8-recomp/build/host_pc/y700_matrix_out/wave1_cold/S3b_XLCombat_ForceOMP1/shots/S3b_XLCombat_ForceOMP1_xl_combat_peak_omp1_3040x1904.png"


def _make_clean_scene(w: int = 1920, h: int = 1200) -> np.ndarray:
    """Smooth synthetic sky + terrain + subtle texture gradient (zero sharp black triangles)."""
    y = np.linspace(0.0, 1.0, h, dtype=np.float32)[:, None]
    x = np.linspace(0.0, 1.0, w, dtype=np.float32)[None, :]
    r = np.clip(110.0 + 55.0 * (1.0 - y) + 12.0 * np.sin(x * 8.0), 0, 255)
    g = np.clip(118.0 + 50.0 * (1.0 - y) + 10.0 * np.cos(y * 7.0) + 0.0 * x, 0, 255)
    b = np.clip(125.0 + 45.0 * (1.0 - y) + 8.0 * np.sin((x + y) * 6.0), 0, 255)
    return np.stack([r, g, b], axis=2).astype(np.uint8)


def _make_dark_night_scene(w: int = 1920, h: int = 1200) -> np.ndarray:
    """Clean dark night scene with a soft natural Gaussian shadow pool (no hard black edge)."""
    y = np.linspace(-1.0, 1.0, h, dtype=np.float32)[:, None]
    x = np.linspace(-1.0, 1.0, w, dtype=np.float32)[None, :]
    dist2 = (x * x) * 1.4 + (y * y) * 1.8
    # Smoothly descends to ~18 luma in shadow center, gently rises to ~65 luma moonlight
    base = 18.0 + 47.0 * (1.0 - np.exp(-dist2 * 1.6))
    r = np.clip(base * 0.85, 0, 255)
    g = np.clip(base * 0.95, 0, 255)
    b = np.clip(base * 1.15, 0, 255)
    return np.stack([r, g, b], axis=2).astype(np.uint8)


def _save_png(arr: np.ndarray, path: Path) -> Path:
    Image.fromarray(arr).save(path)
    return path


class TestNewC01Fixture(unittest.TestCase):
    def test_fixture_exists_compact_and_valid(self) -> None:
        self.assertTrue(NPZ_PATH.is_file(), f"missing {NPZ_PATH}")
        self.assertLess(NPZ_PATH.stat().st_size, 1024 * 1024, "fixture must stay < 1 MiB")
        with np.load(NPZ_PATH, allow_pickle=False) as data:
            meta = json.loads(str(data["metadata_json"]))
            self.assertEqual(meta["schema_version"], "dw8-new-c01-fixture/v1")
            self.assertEqual(meta["defect_id"], "NEW-C01")
            self.assertEqual(len(meta["rois"]), 6)
            for r in meta["rois"]:
                name = r["name"]
                self.assertIn(f"{name}_rgb", data)
                self.assertIn(f"{name}_bbox_norm", data)
                self.assertIn(f"{name}_luma_hist", data)
                bn = data[f"{name}_bbox_norm"]
                self.assertTrue(np.all((bn >= 0.0) & (bn <= 1.0)))


class TestDxvkOracleFaultInjection(unittest.TestCase):
    def test_tiny_eye_mouth_bad_patch_caught(self) -> None:
        with np.load(NPZ_PATH, allow_pickle=False) as data:
            # Crop a tiny 64x64 (~0.18% of 1920x1200) slice directly from the real NEW-C01 mouth artifact
            patch = data["s3_mouth_block_rgb"][20:84, 80:144].copy()
        area_pct = 100.0 * (patch.shape[0] * patch.shape[1]) / (1920 * 1200)
        self.assertLess(area_pct, 0.3, f"expected <0.3% area, got {area_pct:.3f}%")

        with tempfile.TemporaryDirectory() as td:
            ref = _make_clean_scene(1920, 1200)
            bad = ref.copy()
            bad[500:564, 900:964] = patch
            ref_p = _save_png(ref, Path(td) / "ref.png")
            bad_p = _save_png(bad, Path(td) / "bad.png")
            hm_p = Path(td) / "heatmap.png"

            proc = subprocess.run(
                [PY_BIN, str(SCRIPT_DIR / "compare_dxvk_oracle.py"), "--ref", str(ref_p), "--test", str(bad_p), "--heatmap-out", str(hm_p)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
            res = json.loads(proc.stdout)
            self.assertEqual(res["verdict"], "VISUAL_ARTIFACT_FAIL")
            self.assertGreaterEqual(res["bad_patch_count"], 1)
            self.assertTrue(hm_p.is_file() and hm_p.stat().st_size > 0)

    def test_left_shoulder_black_triangle_patch_caught(self) -> None:
        with np.load(NPZ_PATH, allow_pickle=False) as data:
            patch = data["s3_shoulder_triangle_rgb"].copy()
        with tempfile.TemporaryDirectory() as td:
            ref = _make_clean_scene(1920, 1200)
            bad = ref.copy()
            ph, pw, _ = patch.shape
            bad[400:400 + ph, 1200:1200 + pw] = patch
            ref_p = _save_png(ref, Path(td) / "ref.png")
            bad_p = _save_png(bad, Path(td) / "bad.png")

            proc = subprocess.run(
                [PY_BIN, str(SCRIPT_DIR / "compare_dxvk_oracle.py"), "--ref", str(ref_p), "--test", str(bad_p)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
            res = json.loads(proc.stdout)
            self.assertEqual(res["verdict"], "VISUAL_ARTIFACT_FAIL")
            self.assertGreaterEqual(len(res["black_triangle_regions"]), 1)

    def test_scan_only_saved_shoulder_roi_caught(self) -> None:
        with np.load(NPZ_PATH, allow_pickle=False) as data:
            rois = {k: data[k].copy() for k in ("s3_shoulder_triangle_rgb", "s3_collar_wedge_rgb", "s3b_shoulder_triangle_rgb")}
        with tempfile.TemporaryDirectory() as td:
            for key, arr in rois.items():
                roi_p = _save_png(arr, Path(td) / f"{key}.png")
                rc, res = ora.scan_single_image(roi_p)
                self.assertEqual(rc, 1, f"{key}: {res}")
                self.assertEqual(res["verdict"], "VISUAL_ARTIFACT_FAIL")
                self.assertGreaterEqual(len(res["black_triangle_regions"]), 1, key)

    def test_scan_only_real_phase_b_lubu_screenshots_caught(self) -> None:
        if not S3_PNG.is_file():
            self.skipTest(f"missing {S3_PNG}")
        with tempfile.TemporaryDirectory() as td:
            hm_p = Path(td) / "s3_heatmap.png"
            proc = subprocess.run(
                [PY_BIN, str(SCRIPT_DIR / "compare_dxvk_oracle.py"), "--scan-only", str(S3_PNG), "--heatmap-out", str(hm_p)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
            res = json.loads(proc.stdout)
            self.assertEqual(res["verdict"], "VISUAL_ARTIFACT_FAIL")
            self.assertGreaterEqual(len(res["black_triangle_regions"]), 1)
            self.assertTrue(hm_p.is_file())

            if S3B_PNG.is_file():
                rc_b, res_b = ora.scan_single_image(S3B_PNG)
                self.assertEqual(rc_b, 1, res_b)
                self.assertGreaterEqual(len(res_b["black_triangle_regions"]), 1)

    def test_resolution_mismatch_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p1 = _save_png(_make_clean_scene(1920, 1200), Path(td) / "a.png")
            p2 = _save_png(_make_clean_scene(3040, 1904), Path(td) / "b.png")
            proc = subprocess.run(
                [PY_BIN, str(SCRIPT_DIR / "compare_dxvk_oracle.py"), "--ref", str(p1), "--test", str(p2)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
            res = json.loads(proc.stdout)
            self.assertEqual(res["verdict"], "RESOLUTION_MISMATCH")


class TestDxvkOraclePositiveControl(unittest.TestCase):
    def test_identical_1200p_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            img = _make_clean_scene(1920, 1200)
            p1 = _save_png(img, Path(td) / "ref.png")
            p2 = _save_png(img, Path(td) / "test.png")
            rc, res = ora.compare_images(p1, p2)
            self.assertEqual(rc, 0, res)
            self.assertEqual(res["verdict"], "PASS")
            self.assertTrue(res["exact_match"])
            self.assertEqual(res["ssim"], 1.0)
            self.assertEqual(res["bad_patch_count"], 0)
            self.assertEqual(len(res["black_triangle_regions"]), 0)

    def test_mild_quantized_1200p_passes(self) -> None:
        rng = np.random.default_rng(42)
        with tempfile.TemporaryDirectory() as td:
            ref = _make_clean_scene(1920, 1200)
            # Mild 1-LSB quantization (models framebuffer/BC rounding drift)
            mild = (ref & 0xFE).astype(np.uint8)
            p1 = _save_png(ref, Path(td) / "ref.png")
            p2 = _save_png(mild, Path(td) / "mild.png")
            rc, res = ora.compare_images(p1, p2)
            self.assertEqual(rc, 0, res)
            self.assertGreaterEqual(res["ssim"], 0.995)
            self.assertGreaterEqual(res["psnr_db"], 40.0)
            self.assertEqual(res["bad_patch_count"], 0)

    def test_smooth_dark_night_scene_zero_false_positives(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            dark_p = _save_png(_make_dark_night_scene(1920, 1200), Path(td) / "night.png")
            rc, res = ora.scan_single_image(dark_p)
            self.assertEqual(rc, 0, res)
            self.assertEqual(res["verdict"], "PASS")
            self.assertEqual(len(res["black_triangle_regions"]), 0)
            self.assertEqual(res["blocky_seam_count"], 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
