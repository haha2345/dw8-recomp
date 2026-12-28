#!/usr/bin/env python3
"""
tools/sim/test_audit_rss_soak.py

Double-blind D-08 unit test suite for Phase C M3.8 Part 1 (`tools/sim/audit_rss_soak.py`).
  - Fault injection (100% caught -> non-zero exit):
      * +0.65 MiB/battle post-warmup RSS drift -> RSS_LEAK_FAIL
      * Peak RSS 3.25 GiB (3328 MiB) -> RSS_LEAK_FAIL
      * madv_dontneed_calls == 0 -> RSS_LEAK_FAIL
      * madv_dontneed_calls stalled (flat across all 10 battles) -> RSS_LEAK_FAIL
      * skeleton_nan_count == 1 -> FAIL
      * audio_true_peak_dbtp == -0.5 -> AUDIO_CLIP_OR_SILENT
      * audio_clipped_samples == 1 -> AUDIO_CLIP_OR_SILENT
      * Fewer than 10 battles (6 battles) -> FAIL
  - Positive control:
      * Realistic 10-battle JSONL trace with large warmup jump in battles 1-2
        (+180 MiB), then stable battles 3-10 with ~0.12 MiB/battle slope,
        peak 2450 MiB, increasing madv_dontneed_calls, 0 NaN, -1.8 dBTP, 0 clipped
        -> PASS (exit 0)
      * Raw `[RSS_SOAK]` stdout log format -> PASS (exit 0)
"""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any, Dict, List

SCRIPT_DIR = Path(__file__).resolve().parent
CLI_PATH = SCRIPT_DIR / "audit_rss_soak.py"
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import audit_rss_soak as ars  # noqa: E402


def _make_healthy_trace(
    battles: int = 10,
    post_warmup_slope: float = 0.12,
    base_after_warmup: float = 2420.0,
) -> List[Dict[str, Any]]:
    rows: List[Dict[str, Any]] = []
    for idx in range(1, battles + 1):
        if idx == 1:
            rss = 2240.0
        elif idx == 2:
            rss = 2420.0  # +180 MiB warmup jump (dropped from OLS!)
        else:
            rss = round(base_after_warmup + post_warmup_slope * (idx - 2), 3)
        rows.append({
            "battle_idx": idx,
            "stage_id": (idx * 3) % 130,
            "rss_mib": rss,
            "vhwm_mib": min(2450.0, rss + 12.0),
            "madv_dontneed_calls": idx * 3,
            "madv_dontneed_bytes": idx * 16 * 1024 * 1024,
            "skeleton_nan_count": 0,
            "audio_true_peak_dbtp": -1.8,
            "audio_clipped_samples": 0,
        })
    return rows


def _run_cli(path: Path, fmt: str = "auto", out_path: Path | None = None) -> subprocess.CompletedProcess[str]:
    cmd = [sys.executable, str(CLI_PATH), "--input", str(path), "--format", fmt]
    if out_path is not None:
        cmd.extend(["--out", str(out_path)])
    return subprocess.run(cmd, capture_output=True, text=True, check=False)


class TestAuditRssSoakDoubleBlind(unittest.TestCase):
    def test_positive_control_healthy_10_battle_jsonl(self) -> None:
        rows = _make_healthy_trace()
        with tempfile.TemporaryDirectory() as td:
            inp = Path(td) / "soak.jsonl"
            out = Path(td) / "verdict.json"
            inp.write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="utf-8")
            r = _run_cli(inp, out_path=out)
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            v = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(v["verdict"], "PASS")
            self.assertTrue(v["overall_pass"])
            self.assertEqual(v["warmup_battles_dropped"], 2)
            self.assertEqual(v["post_warmup_battles_measured"], 8)
            self.assertAlmostEqual(v["ols_slope_mib_per_battle"], 0.12, places=3)
            self.assertLessEqual(v["peak_rss_mib"], 2450.0)
            self.assertGreater(v["madv_dontneed_calls"], 0)
            self.assertGreater(v["madv_dontneed_delta"], 0)

    def test_positive_control_raw_stdout_log(self) -> None:
        rows = _make_healthy_trace()
        lines = [
            f"[RSS_SOAK] battle={r['battle_idx']} stage={r['stage_id']} "
            f"rss_mib={r['rss_mib']:.2f} vhwm_mib={r['vhwm_mib']:.2f} "
            f"dontneed_calls={r['madv_dontneed_calls']} dontneed_bytes={r['madv_dontneed_bytes']} "
            f"skel_nan={r['skeleton_nan_count']} tp_dbtp={r['audio_true_peak_dbtp']:.2f} "
            f"clipped={r['audio_clipped_samples']}"
            for r in rows
        ]
        with tempfile.TemporaryDirectory() as td:
            inp = Path(td) / "soak.log"
            inp.write_text("\n".join(lines) + "\n", encoding="utf-8")
            r = _run_cli(inp, fmt="log")
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            self.assertIn("verdict=PASS", r.stdout)

    def test_fault_leak_slope_065_mib_per_battle(self) -> None:
        rows = _make_healthy_trace(post_warmup_slope=0.65)
        with tempfile.TemporaryDirectory() as td:
            inp = Path(td) / "leak.jsonl"
            out = Path(td) / "verdict.json"
            inp.write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="utf-8")
            r = _run_cli(inp, out_path=out)
            self.assertEqual(r.returncode, 1)
            v = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(v["verdict"], "RSS_LEAK_FAIL")
            self.assertAlmostEqual(v["ols_slope_mib_per_battle"], 0.65, places=3)

    def test_fault_peak_rss_325_gib(self) -> None:
        rows = _make_healthy_trace()
        rows[5]["rss_mib"] = 3328.0  # 3.25 GiB > 3.20 GiB
        rows[5]["vhwm_mib"] = 3328.0
        res = ars.audit_rss_soak_records(rows)
        self.assertFalse(res["overall_pass"])
        self.assertEqual(res["verdict"], "RSS_LEAK_FAIL")
        self.assertTrue(any("peak_rss_exceeded" in x for x in res["reasons"]))

    def test_fault_madv_dontneed_zero_and_stalled(self) -> None:
        rows_zero = _make_healthy_trace()
        for r in rows_zero:
            r["madv_dontneed_calls"] = 0
        res0 = ars.audit_rss_soak_records(rows_zero)
        self.assertFalse(res0["overall_pass"])
        self.assertEqual(res0["verdict"], "RSS_LEAK_FAIL")
        self.assertTrue(any("madv_dontneed_zero" in x for x in res0["reasons"]))

        rows_flat = _make_healthy_trace()
        for r in rows_flat:
            r["madv_dontneed_calls"] = 5
        res_f = ars.audit_rss_soak_records(rows_flat)
        self.assertFalse(res_f["overall_pass"])
        self.assertTrue(any("madv_dontneed_stalled" in x for x in res_f["reasons"]))

    def test_fault_skeleton_nan(self) -> None:
        rows = _make_healthy_trace()
        rows[4]["skeleton_nan_count"] = 1
        res = ars.audit_rss_soak_records(rows)
        self.assertFalse(res["overall_pass"])
        self.assertEqual(res["verdict"], "FAIL")
        self.assertTrue(any("skeleton_nan_detected" in x for x in res["reasons"]))

    def test_fault_audio_true_peak_and_clipping(self) -> None:
        rows_tp = _make_healthy_trace()
        rows_tp[7]["audio_true_peak_dbtp"] = -0.5
        res_tp = ars.audit_rss_soak_records(rows_tp)
        self.assertFalse(res_tp["overall_pass"])
        self.assertEqual(res_tp["verdict"], "AUDIO_CLIP_OR_SILENT")
        self.assertTrue(any("audio_true_peak_exceeded" in x for x in res_tp["reasons"]))

        rows_cl = _make_healthy_trace()
        rows_cl[8]["audio_clipped_samples"] = 1
        res_cl = ars.audit_rss_soak_records(rows_cl)
        self.assertFalse(res_cl["overall_pass"])
        self.assertEqual(res_cl["verdict"], "AUDIO_CLIP_OR_SILENT")
        self.assertTrue(any("audio_clipping_detected" in x for x in res_cl["reasons"]))

    def test_fault_fewer_than_10_battles(self) -> None:
        rows = _make_healthy_trace(battles=6)
        res = ars.audit_rss_soak_records(rows)
        self.assertFalse(res["overall_pass"])
        self.assertEqual(res["verdict"], "FAIL")
        self.assertTrue(any("insufficient_battles" in x for x in res["reasons"]))


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
