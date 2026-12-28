#!/usr/bin/env python3
"""
tools/sim/test_bot_dsl.py

Double-blind D-08 unit test suite for Phase C M3.10 Part 1:
  - Fault injection (100% rejected with exit(2)):
      * bad officer_id
      * bad weapon_id
      * bad stage_id
      * bad dlc_id
      * bad fmv_id (missing slot 35)
      * duplicate scene_id
      * quick-tier scene missing dxvk_oracle=true
      * unknown extra field
      * breadth patrol combat_frames out of RT-C09 band
  - Positive control (exit(0)):
      * full tests/bot_scenes/ catalog validates cleanly with full coverage
        (82/82 officers, 82/82 weapons, 21/21 DLC, 47/47 HD FMVs, 316869E.bin,
         ~280 total scenes, quick == 24, dxvk_oracle in [40, 65])
"""

from __future__ import annotations

import copy
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import bot_dsl_schema as dsl  # noqa: E402

IDS_PATH = dsl.DEFAULT_CANONICAL_IDS_PATH
SCENES_DIR = dsl.DEFAULT_SCENES_DIR


def _valid_scene(**overrides) -> dict:
    sc = {
        "scene_id": "TEST_VALID_00",
        "title": "Valid Test Scene",
        "tier": "quick",
        "category": "officer",
        "mode": "free",
        "stage_id": 1,
        "officer_id": 10,
        "weapon_ids": [10, 16],
        "weather": "clear",
        "dxvk_oracle": True,
        "frame_budget": {"combat_frames": 1000, "total_frames": 1900},
        "nav_timeout_frames": 450,
        "actions": ["nav_to_prep", "set_prep_slots", "start_battle", "combat_patrol_cycle", "capture_oracle_frame", "force_victory", "wait_results"],
        "expected_states": ["PREP_SCREEN", "COMBAT_ACTIVE", "RESULTS_SCREEN"],
    }
    sc.update(overrides)
    return sc


def _run_cli_on_scenes(scenes: list[dict]) -> subprocess.CompletedProcess:
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "01_test.json"
        p.write_text(
            json.dumps({"schema_version": dsl.SUITE_SCHEMA_VERSION, "category": "test", "count": len(scenes), "scenes": scenes}),
            encoding="utf-8",
        )
        return subprocess.run(
            [sys.executable, str(SCRIPT_DIR / "bot_dsl_schema.py"), "--scenes-dir", td, "--canonical-ids", str(IDS_PATH)],
            capture_output=True, text=True, check=False,
        )


class TestBotDslFaultInjection(unittest.TestCase):
    def test_bad_officer_id_exit_2(self) -> None:
        proc = _run_cli_on_scenes([_valid_scene(officer_id=82)])
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("invalid officer_id", proc.stderr)

    def test_bad_weapon_id_exit_2(self) -> None:
        proc = _run_cli_on_scenes([_valid_scene(weapon_ids=[10, 99])])
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("invalid weapon_ids", proc.stderr)

    def test_bad_stage_id_exit_2(self) -> None:
        proc = _run_cli_on_scenes([_valid_scene(stage_id=999)])
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("invalid stage_id", proc.stderr)

    def test_bad_dlc_id_exit_2(self) -> None:
        proc = _run_cli_on_scenes([_valid_scene(dlc_ids=[316440, 999999])])
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("invalid dlc_id", proc.stderr)

    def test_missing_fmv_slot_35_exit_2(self) -> None:
        proc = _run_cli_on_scenes([_valid_scene(fmv_ids=[0, 35])])
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("invalid fmv_id", proc.stderr)

    def test_duplicate_scene_id_exit_2(self) -> None:
        s1 = _valid_scene(scene_id="DUP_01")
        s2 = _valid_scene(scene_id="DUP_01", officer_id=16)
        proc = _run_cli_on_scenes([s1, s2])
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("duplicate scene_id", proc.stderr)

    def test_quick_without_dxvk_oracle_exit_2(self) -> None:
        proc = _run_cli_on_scenes([_valid_scene(tier="quick", dxvk_oracle=False)])
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("dxvk_oracle=true", proc.stderr)

    def test_unknown_field_exit_2(self) -> None:
        sc = _valid_scene()
        sc["unexpected_magic"] = 123
        proc = _run_cli_on_scenes([sc])
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("unknown fields", proc.stderr)

    def test_breadth_frame_budget_violation_exit_2(self) -> None:
        sc = _valid_scene(frame_budget={"combat_frames": 200, "total_frames": 1000})
        proc = _run_cli_on_scenes([sc])
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("RT-C09", proc.stderr)

    def test_taxonomy_constants(self) -> None:
        self.assertEqual(len(dsl.PRODUCT_FAIL_CLASSES), 7)
        self.assertIn("NAV_FAIL", dsl.ALL_VERDICTS)
        self.assertIn("FLAKY", dsl.ALL_VERDICTS)
        self.assertNotIn("NAV_FAIL", dsl.PRODUCT_FAIL_CLASSES)


class TestBotDslPositiveControl(unittest.TestCase):
    def test_full_catalog_validates_exit_0(self) -> None:
        proc = subprocess.run(
            [
                sys.executable, str(SCRIPT_DIR / "bot_dsl_schema.py"),
                "--scenes-dir", str(SCENES_DIR),
                "--canonical-ids", str(IDS_PATH),
                "--require-full-coverage",
            ],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        ok, summary, errs = dsl.validate_scenes_dir(SCENES_DIR, IDS_PATH, require_full_coverage=True)
        self.assertTrue(ok, errs)
        self.assertEqual(summary["total_scenes"], 280)
        self.assertEqual(summary["quick_scenes"], 24)
        self.assertGreaterEqual(summary["dxvk_oracle_scenes"], 40)
        self.assertLessEqual(summary["dxvk_oracle_scenes"], 65)
        cov = summary["coverage"]
        self.assertEqual(cov["officers"], "82/82")
        self.assertEqual(cov["weapons"], "82/82")
        self.assertEqual(cov["dlc"], "21/21")
        self.assertEqual(cov["fmv_hd"], "47/47")
        self.assertTrue(cov["overlay_316869e_checked"])

    def test_catalog_index_matches_suites(self) -> None:
        idx = json.loads((SCENES_DIR / "catalog_index.json").read_text(encoding="utf-8"))
        self.assertEqual(idx["schema_version"], "dw8-bot-catalog-index/v1")
        self.assertEqual(idx["total_scenes"], 280)
        self.assertEqual(idx["quick_count"], 24)
        self.assertEqual(len(idx["quick_scene_ids"]), 24)
        self.assertEqual(sum(s["count"] for s in idx["suites"]), 280)


if __name__ == "__main__":
    unittest.main(verbosity=2)
