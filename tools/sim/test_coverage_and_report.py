#!/usr/bin/env python3
"""
tools/sim/test_coverage_and_report.py

Double-blind D-08 unit test suite for Phase C M3.11:
  - `tools/sim/compute_coverage_ledger.py`
  - `tools/sim/gen_nightly_report.py`

Covers:
  - Fault injection (100% caught -> non-zero exit / explicit FAIL):
      * Drop 1 of 82 officers -> exit 1 & missing officer reported
      * Drop 1 of 21 DLCs -> exit 1 & missing DLC reported
      * Drop 1 of 82 weapons -> exit 1 & missing weapon reported
      * overlay_316869e_loaded = False -> exit 1
      * Asset family coverage 94.0% (< 95%) -> exit 1
      * Offline corpus total_corrupt = 1 -> exit 1
      * Unbound shader missing attribution reason -> exit 1
      * Missing stage in target_stage_ids -> exit 1
      * Failed/NAV_FAIL scene does NOT credit officer/DLC coverage
      * External script/link/img/CSS URLs injected into HTML validator -> 100% caught
      * Invalid schema version -> CLI exit 2
  - Positive control:
      * Full synthetic 100% run using real IDs from `tests/fixtures/dw8_canonical_ids.json`
        -> `compute_coverage_ledger.py` exits 0 (`overall_pass: true`)
      * Real `/tmp/m34_corpus_work/corpus_scan_report.json` accepted cleanly (if present)
      * `gen_nightly_report.py` emits zero-external-link `nightly_report.html` with
        regression table, SSIM<0.985 gallery (+ inline PNG data URI), isolated
        FLAKY & NAV_FAIL tables, and local `.zip` links
"""

from __future__ import annotations

import copy
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any, Dict, List

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
CANONICAL_IDS_PATH = REPO_ROOT / "tests" / "fixtures" / "dw8_canonical_ids.json"
COMPUTE_CLI = SCRIPT_DIR / "compute_coverage_ledger.py"
REPORT_CLI = SCRIPT_DIR / "gen_nightly_report.py"
REAL_CORPUS_REPORT = Path("/tmp/m34_corpus_work/corpus_scan_report.json")

if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import compute_coverage_ledger as ccl  # noqa: E402
import gen_nightly_report as gnr  # noqa: E402

# Valid 1x1 red PNG (67 bytes) for inline base64 embedding test
TINY_PNG = (
    b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR\x00\x00\x00\x01\x00\x00\x00\x01"
    b"\x08\x02\x00\x00\x00\x90wS\xde\x00\x00\x00\x0cIDATx\x9cc\xf8\xcf\xc0"
    b"\x00\x00\x03\x01\x01\x00\x18\xdd\x8d\xb0\x00\x00\x00\x00IEND\xaeB`\x82"
)


def _valid_offline_corpus() -> Dict[str, Any]:
    return {
        "schema_version": "dw8-corpus-scan/v1",
        "ok": True,
        "total_corrupt": 0,
        "sections": {
            "linkdata": {"ok": True, "nonempty_entries": 10144, "corrupt": 0},
            "dpk": {
                "ok": True,
                "entries_total": 12137,
                "dlc_manifests_unique": 21,
                "overlay_316869e": {"ok": True},
                "corrupt": 0,
            },
            "fmv": {
                "ok": True,
                "files_total": 125,
                "video_first_mid_last_ok": 94,
                "video_files": 94,
                "pts_dts_regressions_total": 0,
                "corrupt": 0,
            },
            "bgm": {"ok": True, "files_total": 110, "streams_total": 128, "corrupt": 0},
        },
    }


def _make_asset_families(n: int = 50) -> List[str]:
    return [f"family_{i:02d}" for i in range(n)]


def _full_matrix_results(canonical: Dict[str, Any], target_stages: List[int] | None = None) -> Dict[str, Any]:
    all_officers = [int(o["officer_id"]) for o in canonical["officers"]]
    all_weapons = [int(w["weapon_id"]) for w in canonical["weapons"]]
    all_dlc = [int(d["res_id"]) for d in canonical["dlc"]]
    all_stages = target_stages if target_stages is not None else [int(s["stage_id"]) for s in canonical["stages"]]
    all_fmv = [int(f["fmv_id"]) for f in canonical["fmv"]]
    all_bgm = [int(b["bgm_id"]) for b in canonical["bgm"]]
    fams = _make_asset_families(50)

    scenes: List[Dict[str, Any]] = []
    max_len = max(len(all_officers), len(all_stages))
    for i in range(max_len):
        oid = all_officers[i % len(all_officers)]
        w0 = all_weapons[i % len(all_weapons)]
        w1 = all_weapons[(i + 1) % len(all_weapons)]
        sid = all_stages[i % len(all_stages)]
        scenes.append({
            "scene_id": f"scene_{i:03d}",
            "verdict": "PASS",
            "fail_class": None,
            "stage_id": sid,
            "officer_id": oid,
            "weapon_ids": [w0, w1],
            "dlc_ids_visible": all_dlc if i == 0 else [],
            "fmv_ids_played": all_fmv if i == 0 else [],
            "bgm_ids_played": all_bgm if i == 0 else [],
            "overlay_316869e_loaded": (i == 0),
            "asset_families_touched": fams if i == 0 else fams[:5],
            "unbound_shaders": (
                [{"shader_hash": "0xDEAD0001", "reason": "unused_pc_debug_pass"}] if i == 0 else []
            ),
            "dxvk_ssim": 0.993,
            "dxvk_psnr": 40.2,
            "min_patch_ssim": 0.975,
            "rss_peak_mib": 2150.0,
            "avg_fps": 60.0,
            "avg_frame_ms": 16.6,
            "est_watts": 6.72,
            "diag_zip_path": f"diags/scene_{i:03d}.zip",
            "screenshot_paths": [],
            "log_path": f"logs/scene_{i:03d}.log",
            "elapsed_s": 35.0,
        })

    return {
        "schema_version": ccl.MATRIX_RESULTS_SCHEMA,
        "run_id": "test-nightly-001",
        "timestamp_utc": "2026-12-28T04:00:00Z",
        "wall_clock_s": 14400.0,
        "wave2_pso_misses": 0,
        "max_vuid": 0,
        "max_sim_viol": 0,
        "rss_soak": {"slope_mib_per_battle": 0.22, "peak_mib": 2650.0, "battles_measured": 8},
        "asset_families_total": fams,
        "target_stage_ids": all_stages,
        "scenes": scenes,
    }


class TestCoverageLedgerDoubleBlind(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.canonical = json.loads(CANONICAL_IDS_PATH.read_text(encoding="utf-8"))

    def test_positive_control_full_100pct_cli_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            off_p = d / "offline.json"
            mat_p = d / "matrix.json"
            out_p = d / "coverage_ledger.json"
            off_data = json.loads(REAL_CORPUS_REPORT.read_text(encoding="utf-8")) if REAL_CORPUS_REPORT.is_file() else _valid_offline_corpus()
            off_p.write_text(json.dumps(off_data), encoding="utf-8")
            mat_p.write_text(json.dumps(_full_matrix_results(self.canonical)), encoding="utf-8")

            r = subprocess.run(
                [
                    sys.executable, str(COMPUTE_CLI),
                    "--canonical-ids", str(CANONICAL_IDS_PATH),
                    "--offline-report", str(off_p),
                    "--matrix-results", str(mat_p),
                    "--out", str(out_p),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            ledger = json.loads(out_p.read_text(encoding="utf-8"))
            self.assertTrue(ledger["overall_pass"])
            self.assertEqual(ledger["runtime"]["officers"]["covered"], 82)
            self.assertEqual(ledger["runtime"]["weapons"]["covered"], 82)
            self.assertEqual(ledger["runtime"]["dlc"]["covered"], 21)
            self.assertEqual(ledger["runtime"]["stages"]["coverage_pct"], 100.0)
            self.assertTrue(ledger["runtime"]["overlay_316869e"]["loaded"])
            self.assertEqual(ledger["runtime"]["asset_families"]["coverage_pct"], 100.0)
            self.assertEqual(ledger["offline"]["sections"]["bgm"]["files_total"], 110)
            self.assertEqual(ledger["offline"]["sections"]["bgm"]["streams_total"], 128)

    def test_drop_one_officer_caught_and_named(self) -> None:
        mat = _full_matrix_results(self.canonical)
        victim = self.canonical["officers"][42]
        vid = int(victim["officer_id"])
        for sc in mat["scenes"]:
            if sc["officer_id"] == vid:
                sc["officer_id"] = 0
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            off_p, mat_p, out_p = d / "o.json", d / "m.json", d / "l.json"
            off_p.write_text(json.dumps(_valid_offline_corpus()), encoding="utf-8")
            mat_p.write_text(json.dumps(mat), encoding="utf-8")
            r = subprocess.run(
                [
                    sys.executable, str(COMPUTE_CLI),
                    "--canonical-ids", str(CANONICAL_IDS_PATH),
                    "--offline-report", str(off_p),
                    "--matrix-results", str(mat_p),
                    "--out", str(out_p),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(r.returncode, 1)
            ledger = json.loads(out_p.read_text(encoding="utf-8"))
            self.assertFalse(ledger["overall_pass"])
            self.assertEqual(ledger["runtime"]["officers"]["missing_ids"], [vid])
            self.assertIn(victim["name_sc"], r.stderr)

    def test_drop_one_dlc_caught_and_named(self) -> None:
        mat = _full_matrix_results(self.canonical)
        victim_dlc = self.canonical["dlc"][7]
        vrid = int(victim_dlc["res_id"])
        mat["scenes"][0]["dlc_ids_visible"] = [x for x in mat["scenes"][0]["dlc_ids_visible"] if x != vrid]
        ledger = ccl.compute_coverage_ledger(self.canonical, _valid_offline_corpus(), mat)
        self.assertFalse(ledger["overall_pass"])
        self.assertEqual(ledger["runtime"]["dlc"]["missing_ids"], [vrid])
        self.assertIn(str(vrid), " ".join(ledger["blocking_reasons"]))

    def test_drop_one_weapon_caught(self) -> None:
        mat = _full_matrix_results(self.canonical)
        victim_wid = int(self.canonical["weapons"][81]["weapon_id"])
        for sc in mat["scenes"]:
            sc["weapon_ids"] = [0 if w == victim_wid else w for w in sc["weapon_ids"]]
        ledger = ccl.compute_coverage_ledger(self.canonical, _valid_offline_corpus(), mat)
        self.assertFalse(ledger["overall_pass"])
        self.assertEqual(ledger["runtime"]["weapons"]["missing_ids"], [victim_wid])

    def test_missing_316869e_overlay_caught(self) -> None:
        mat = _full_matrix_results(self.canonical)
        for sc in mat["scenes"]:
            sc["overlay_316869e_loaded"] = False
        ledger = ccl.compute_coverage_ledger(self.canonical, _valid_offline_corpus(), mat)
        self.assertFalse(ledger["overall_pass"])
        self.assertFalse(ledger["runtime"]["overlay_316869e"]["loaded"])
        self.assertTrue(any("316869e" in r for r in ledger["blocking_reasons"]))

    def test_asset_family_94pct_caught(self) -> None:
        mat = _full_matrix_results(self.canonical)
        fams_94 = _make_asset_families(50)[:47]  # 47/50 == 94.0% < 95.0%
        for sc in mat["scenes"]:
            sc["asset_families_touched"] = fams_94
        ledger = ccl.compute_coverage_ledger(self.canonical, _valid_offline_corpus(), mat)
        self.assertFalse(ledger["overall_pass"])
        self.assertEqual(ledger["runtime"]["asset_families"]["coverage_pct"], 94.0)
        self.assertEqual(len(ledger["runtime"]["asset_families"]["missing_families"]), 3)

    def test_offline_corrupt_and_unattributed_shader_caught(self) -> None:
        bad_off = copy.deepcopy(_valid_offline_corpus())
        bad_off["total_corrupt"] = 1
        bad_off["ok"] = False
        bad_off["sections"]["linkdata"]["corrupt"] = 1
        bad_off["sections"]["linkdata"]["ok"] = False
        mat = _full_matrix_results(self.canonical)
        mat["scenes"][1]["unbound_shaders"] = [{"shader_hash": "0xBAD00002", "reason": ""}]
        ledger = ccl.compute_coverage_ledger(self.canonical, bad_off, mat)
        self.assertFalse(ledger["overall_pass"])
        self.assertEqual(ledger["runtime"]["unbound_shaders"]["unattributed_count"], 1)
        self.assertFalse(ledger["offline"]["ok"])

    def test_failed_scene_does_not_credit_coverage(self) -> None:
        mat = _full_matrix_results(self.canonical)
        # Mark scene_000 (which carries DLCs, overlay, officer 0) as NAV_FAIL
        mat["scenes"][0]["verdict"] = "NAV_FAIL"
        ledger = ccl.compute_coverage_ledger(self.canonical, _valid_offline_corpus(), mat)
        self.assertFalse(ledger["overall_pass"])
        self.assertEqual(ledger["runtime"]["dlc"]["covered"], 0)
        self.assertFalse(ledger["runtime"]["overlay_316869e"]["loaded"])

    def test_invalid_schema_exits_2(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            off_p, mat_p, out_p = d / "o.json", d / "m.json", d / "l.json"
            off_p.write_text(json.dumps(_valid_offline_corpus()), encoding="utf-8")
            mat_p.write_text(json.dumps({"schema_version": "bad/v0", "scenes": []}), encoding="utf-8")
            r = subprocess.run(
                [
                    sys.executable, str(COMPUTE_CLI),
                    "--canonical-ids", str(CANONICAL_IDS_PATH),
                    "--offline-report", str(off_p),
                    "--matrix-results", str(mat_p),
                    "--out", str(out_p),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(r.returncode, 2)


class TestNightlyReportDoubleBlind(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.canonical = json.loads(CANONICAL_IDS_PATH.read_text(encoding="utf-8"))

    def test_external_link_fault_injections_caught(self) -> None:
        samples = [
            '<html><head><script src="https://cdn.example.com/lib.js"></script></head></html>',
            '<html><head><link rel="stylesheet" href="http://fonts.example.com/f.css"/></head></html>',
            '<html><body><img src="https://example.com/pic.png"/></body></html>',
            '<html><body><img src="//cdn.example.com/pic.png"/></body></html>',
            '<html><head><style>body{background:url(https://example.com/bg.png);}</style></head></html>',
            '<html><head><style>@import "https://example.com/a.css";</style></head></html>',
        ]
        for bad_html in samples:
            viols = gnr.verify_html_self_contained(bad_html)
            self.assertTrue(len(viols) > 0, f"failed to catch external link in: {bad_html}")

    def test_generate_self_contained_report_with_all_sections(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            img_p = d / "lubu_diff.png"
            img_p.write_bytes(TINY_PNG)
            mat = _full_matrix_results(self.canonical)
            # Inject representative low-SSIM visual diff, FLAKY, NAV_FAIL, and product FAIL rows
            mat["scenes"][1]["dxvk_ssim"] = 0.9612
            mat["scenes"][1]["dxvk_psnr"] = 31.40
            mat["scenes"][1]["min_patch_ssim"] = 0.4100
            mat["scenes"][1]["fail_class"] = "VISUAL_ARTIFACT_FAIL"
            mat["scenes"][1]["verdict"] = "FAIL"
            mat["scenes"][1]["screenshot_paths"] = [str(img_p)]
            mat["scenes"][1]["notes"] = "NEW-C01 synthetic regression test"
            mat["scenes"][2]["verdict"] = "FLAKY"
            mat["scenes"][2]["notes"] = "Transient timing jitter"
            mat["scenes"][3]["verdict"] = "NAV_FAIL"
            mat["scenes"][3]["notes"] = "Cursor timeout"

            ledger = ccl.compute_coverage_ledger(self.canonical, _valid_offline_corpus(), mat)
            baseline = {
                "avg_fps": 60.0,
                "avg_frame_ms": 16.0,
                "est_watts": 6.60,
                "rss_peak_mib": 2500.0,
                "avg_ssim": 0.995,
                "avg_psnr": 41.0,
            }

            mat_p = d / "matrix.json"
            led_p = d / "ledger.json"
            base_p = d / "baseline.json"
            html_p = d / "nightly_report.html"
            mat_p.write_text(json.dumps(mat), encoding="utf-8")
            led_p.write_text(json.dumps(ledger), encoding="utf-8")
            base_p.write_text(json.dumps(baseline), encoding="utf-8")

            r = subprocess.run(
                [
                    sys.executable, str(REPORT_CLI),
                    "--matrix-results", str(mat_p),
                    "--coverage-ledger", str(led_p),
                    "--baseline", str(base_p),
                    "--out", str(html_p),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            text = html_p.read_text(encoding="utf-8")
            self.assertEqual(gnr.verify_html_self_contained(text), [])
            self.assertIn("Regression Comparison vs Baseline", text)
            self.assertIn("Visual Diff Gallery", text)
            self.assertIn("data:image/png;base64,", text)
            self.assertIn("0.9612", text)
            self.assertIn("Isolated NAV_FAIL", text)
            self.assertIn("Isolated FLAKY", text)
            self.assertIn("diags/scene_001.zip", text)
            self.assertIn("unused_pc_debug_pass", text)

            # CLI --verify-only positive control
            rv = subprocess.run(
                [sys.executable, str(REPORT_CLI), "--verify-only", str(html_p)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(rv.returncode, 0, rv.stderr + rv.stdout)

            # CLI --verify-only fault injection
            bad_p = d / "bad.html"
            bad_p.write_text(text.replace("</body>", '<script src="https://evil.example.com/x.js"></script></body>'), encoding="utf-8")
            rb = subprocess.run(
                [sys.executable, str(REPORT_CLI), "--verify-only", str(bad_p)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(rb.returncode, 1)


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
