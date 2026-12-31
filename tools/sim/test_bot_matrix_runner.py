#!/usr/bin/env python3
"""
tools/sim/test_bot_matrix_runner.py

Double-blind D-08 unit test suite for Phase C M3.10 Part 2A
(`tools/sim/run_y700_bot_matrix.py`).

Fault injections:
  (a) Unreachable nav state -> 100% classified `NAV_FAIL` (never PASS or product FAIL)
  (b) Fail-once (NAV_FAIL / timeout) then pass -> classified `FLAKY`
  (c) `Y700_SIM VIOLATION` / `VUID-` / Wave-2 `pso_misses > 0` -> `VVL_OR_SIM_VIOLATION`
  (d) `compare_dxvk_oracle.py` `VISUAL_ARTIFACT_FAIL` -> `VISUAL_ARTIFACT_FAIL`
  (e) `MemAvailable = 15 GiB` -> dynamically throttles workers `6 -> 4`
  (f) Invalid DSL scene -> CLI exits `2` before running anything

Positive controls:
  - Clean mock `quick 24` run emits valid `dw8-bot-matrix-results/v1` that feeds
    directly into `compute_coverage_ledger.py` (schema OK) and `gen_nightly_report.py`
    (zero-external-link HTML PASS).
  - CLI `--mode quick --dry-run` validates all 24 real `quick` scenes (`exit 0`).
  - CLI `--mode nightly --dry-run` validates all 280 real scenes (`exit 0`, `50` oracle).
  - Real `build_host_cmd` emits exact `host_pc/main.c` flags (`--nav-status-json`, etc.).
"""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Dict

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
CANONICAL_IDS_PATH = REPO_ROOT / "tests" / "fixtures" / "dw8_canonical_ids.json"
SCENES_DIR = REPO_ROOT / "tests" / "bot_scenes"
RUNNER_CLI = SCRIPT_DIR / "run_y700_bot_matrix.py"

if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import bot_dsl_schema as dsl  # noqa: E402
import compute_coverage_ledger as ccl  # noqa: E402
import gen_nightly_report as gnr  # noqa: E402
import run_y700_bot_matrix as bm  # noqa: E402


def _make_clean_outcome(scene: dict) -> bm.AttemptOutcome:
    return bm.AttemptOutcome(
        returncode=0,
        timed_out=False,
        elapsed_s=1.2,
        stdout_log="[nav-bot] verdict=PASS\n",
        stderr_log="",
        nav_status={"verdict": "PASS"},
        combat_status={"audio_true_peak_dbtp": -2.5, "audio_clipped_samples": 0, "rss_peak_mib": 2100.0},
        oracle_result={"verdict": "PASS", "ssim": 0.996, "psnr_db": 45.2, "min_patch_ssim": 0.90},
        rss_peak_mib=2100.0,
        audio_true_peak_dbtp=-2.5,
        audio_clipped_samples=0,
        overlay_316869e_loaded=bool(scene.get("overlay_316869e_check")),
        dlc_ids_visible=list(scene.get("dlc_ids") or []),
        asset_families_touched=["mesh", "tex", "shader"],
    )


class TestBotMatrixRunnerDoubleBlind(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.canonical = json.loads(CANONICAL_IDS_PATH.read_text(encoding="utf-8"))
        cls.quick_scenes, _, errs = bm.load_all_validated_scenes(SCENES_DIR, CANONICAL_IDS_PATH, mode="quick")
        assert not errs, errs
        assert len(cls.quick_scenes) == 24

    def test_dry_run_quick_24_and_nightly_280(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            rq = subprocess.run(
                [sys.executable, str(RUNNER_CLI), "--mode", "quick", "--dry-run", "--out-dir", str(d / "q")],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(rq.returncode, 0, rq.stderr + rq.stdout)
            mq = json.loads((d / "q" / "matrix_results.json").read_text(encoding="utf-8"))
            self.assertEqual(len(mq["scenes"]), 24)
            self.assertTrue(all(s["dxvk_oracle"] for s in mq["scenes"]))

            rn = subprocess.run(
                [sys.executable, str(RUNNER_CLI), "--mode", "nightly", "--dry-run", "--out-dir", str(d / "n")],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(rn.returncode, 0, rn.stderr + rn.stdout)
            mn = json.loads((d / "n" / "matrix_results.json").read_text(encoding="utf-8"))
            self.assertEqual(len(mn["scenes"]), 280)
            self.assertEqual(sum(1 for s in mn["scenes"] if s["dxvk_oracle"]), 50)

    def test_fault_a_unreachable_nav_isolated_as_nav_fail(self) -> None:
        sc = self.quick_scenes[0]
        calls: Dict[str, int] = {}

        def exec_nav_fail(scene: dict, attempt: int, worker_id: int, cfg: dict) -> bm.AttemptOutcome:
            calls[scene["scene_id"]] = calls.get(scene["scene_id"], 0) + 1
            return bm.AttemptOutcome(
                returncode=1,
                timed_out=False,
                elapsed_s=2.0,
                nav_status={"verdict": "NAV_FAIL", "reason": "prep screen unreachable"},
            )

        with tempfile.TemporaryDirectory() as td:
            payload = bm.run_bot_matrix([sc], Path(td), mode="quick", workers=1, executor_fn=exec_nav_fail)
            self.assertEqual(calls[sc["scene_id"]], 2)  # 1 initial + 1 automatic retry
            rec = payload["scenes"][0]
            self.assertEqual(rec["verdict"], "NAV_FAIL")
            self.assertIsNone(rec["fail_class"])
            self.assertEqual(payload["verdict_counts"]["NAV_FAIL"], 1)
            self.assertEqual(payload["verdict_counts"]["FAIL"], 0)
            self.assertTrue(rec["diag_zip_path"] and (Path(td) / rec["diag_zip_path"]).is_file())

    def test_fault_b_fail_once_then_pass_classified_flaky(self) -> None:
        sc = self.quick_scenes[1]

        def exec_flaky(scene: dict, attempt: int, worker_id: int, cfg: dict) -> bm.AttemptOutcome:
            if attempt == 1:
                return bm.AttemptOutcome(
                    returncode=1,
                    timed_out=False,
                    elapsed_s=1.5,
                    nav_status={"verdict": "NAV_FAIL", "reason": "transient dialog"},
                )
            return _make_clean_outcome(scene)

        with tempfile.TemporaryDirectory() as td:
            payload = bm.run_bot_matrix([sc], Path(td), mode="quick", workers=1, executor_fn=exec_flaky)
            rec = payload["scenes"][0]
            self.assertEqual(rec["verdict"], "FLAKY")
            self.assertTrue(rec["retried"])
            self.assertEqual(payload["verdict_counts"]["FLAKY"], 1)
            self.assertEqual(payload["verdict_counts"]["PASS"], 0)

    def test_fault_c_sim_violation_and_wave2_pso_miss(self) -> None:
        sc = self.quick_scenes[2]
        out_viol = _make_clean_outcome(sc)
        out_viol.stderr_log = "[Y700_SIM VIOLATION #1] forbidden extension"
        v1, fc1, _ = bm.classify_attempt(sc, out_viol, wave=1)
        self.assertEqual((v1, fc1), ("FAIL", "VVL_OR_SIM_VIOLATION"))

        out_w2 = _make_clean_outcome(sc)
        out_w2.stdout_log = "pso_misses=3\n"
        v2, fc2, _ = bm.classify_attempt(sc, out_w2, wave=2)
        self.assertEqual((v2, fc2), ("FAIL", "VVL_OR_SIM_VIOLATION"))

    def test_fault_d_visual_artifact_fail(self) -> None:
        sc = self.quick_scenes[3]
        out_vis = _make_clean_outcome(sc)
        out_vis.oracle_result = {"verdict": "VISUAL_ARTIFACT_FAIL", "ssim": 0.94, "psnr_db": 29.0}
        v, fc, _ = bm.classify_attempt(sc, out_vis, wave=1)
        self.assertEqual((v, fc), ("FAIL", "VISUAL_ARTIFACT_FAIL"))

    def test_fault_e_low_mem_throttles_workers_6_to_4(self) -> None:
        eff, note = bm.resolve_effective_workers(6, mem_available_gib=15.0)
        self.assertEqual(eff, 4)
        self.assertIsNotNone(note)
        self.assertIn("6 -> 4", note)

        eff_ok, note_ok = bm.resolve_effective_workers(6, mem_available_gib=24.0)
        self.assertEqual(eff_ok, 6)
        self.assertIsNone(note_ok)

    def test_fault_f_invalid_dsl_exits_2_before_running(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            bad_scenes = d / "bad_scenes"
            shutil.copytree(SCENES_DIR, bad_scenes)
            p = bad_scenes / "01_officers.json"
            data = json.loads(p.read_text(encoding="utf-8"))
            data["scenes"][0]["officer_id"] = 9999  # illegal canonical ID
            p.write_text(json.dumps(data), encoding="utf-8")

            r = subprocess.run(
                [sys.executable, str(RUNNER_CLI), "--mode", "quick", "--scenes-dir", str(bad_scenes), "--out-dir", str(d / "out")],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(r.returncode, 2)
            self.assertFalse((d / "out" / "matrix_results.json").exists())

    def test_positive_control_quick_24_integrates_with_m311(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            payload = bm.run_bot_matrix(
                self.quick_scenes,
                d / "run",
                mode="quick",
                wave=2,
                workers=6,
                mem_available_gib=32.0,
                asset_families_total=["mesh", "tex", "shader"],
                executor_fn=lambda sc, a, w, cfg: _make_clean_outcome(sc),
            )
            self.assertEqual(payload["verdict_counts"]["PASS"], 24)
            self.assertEqual(payload["verdict_counts"]["FAIL"], 0)
            self.assertEqual(payload["verdict_counts"]["NAV_FAIL"], 0)
            self.assertEqual(payload["effective_workers"], 6)
            self.assertEqual(payload["wave2_pso_misses"], 0)

            offline_stub = {
                "ok": True,
                "total_corrupt": 0,
                "sections": {
                    "linkdata": {"ok": True, "nonempty_entries": 10144, "corrupt": 0},
                    "dpk": {"ok": True, "entries_total": 12137, "dlc_manifests_unique": 21, "overlay_316869e": {"ok": True}, "corrupt": 0},
                    "fmv": {"ok": True, "files_total": 125, "pts_dts_regressions_total": 0, "corrupt": 0},
                    "bgm": {"ok": True, "bgm_files": 110, "total_kovs_streams": 128, "corrupt": 0},
                },
            }
            ledger = ccl.compute_coverage_ledger(self.canonical, offline_stub, payload)
            self.assertEqual(ledger["schema_version"], "dw8-coverage-ledger/v1")
            self.assertTrue(ledger["runtime"]["overlay_316869e"]["loaded"])
            html_doc = gnr.build_nightly_report_html(payload, ledger)
            self.assertEqual(gnr.verify_html_self_contained(html_doc), [])
            self.assertIn("OFF_00", html_doc)

    def test_build_host_cmd_uses_real_main_c_flags(self) -> None:
        sc = self.quick_scenes[0]
        cmd = bm.build_host_cmd(
            scene=sc,
            host_bin=Path("/bin/dw8_host_y700"),
            game_dir=Path("/data/DW8_Canonical"),
            scene_dir=Path("/tmp/sc"),
            save_fixture=Path("/data/unlocked.dat"),
            guest_symbols=Path("/data/syms.json"),
            oracle_dump_ppm=Path("/tmp/sc/vk.ppm"),
        )
        for flag in (
            "--deterministic",
            "--rng-seed",
            "--det-trace",
            "--save-fixture",
            "--writable-dir",
            "--guest-symbols",
            "--nav-goal",
            "--nav-stage",
            "--nav-officer",
            "--nav-weapons",
            "--nav-timeout",
            "--nav-status-json",
            "--combat-bot",
            "--combat-frames",
            "--combat-status-json",
            "--dump-frame",
        ):
            self.assertIn(flag, cmd, f"missing flag {flag}")

    def test_oracle_res_mismatch_fails_closed(self) -> None:
        sc = self.quick_scenes[0]
        out = _make_clean_outcome(sc)
        out.oracle_result = {"verdict": "RESOLUTION_MISMATCH", "ssim": None, "psnr_db": None}
        v, fc, reason = bm.classify_attempt(sc, out, wave=1, require_oracle=True)
        self.assertEqual((v, fc), ("FAIL", "VISUAL_ARTIFACT_FAIL"))
        self.assertIn("RESOLUTION_MISMATCH", reason)

        # Missing oracle result when dxvk_oracle=True MUST also fail-closed!
        out_missing = _make_clean_outcome(sc)
        out_missing.oracle_result = {}
        vm, fcm, rm = bm.classify_attempt(sc, out_missing, wave=1, require_oracle=True)
        self.assertEqual((vm, fcm), ("FAIL", "VISUAL_ARTIFACT_FAIL"))
        self.assertIn("missing", rm)

    def test_real_env_vars_and_live_log_regexes(self) -> None:
        sc = self.quick_scenes[0]
        with tempfile.TemporaryDirectory() as td:
            dzn_icd = Path(td) / "dzn_icd.json"
            dzn_icd.write_text("{}", encoding="utf-8")
            env = bm._build_worker_env(
                scene=sc,
                display=":99",
                dzn_icd=dzn_icd,
                cache_dir=Path(td) / "cache",
                rng_seed="0xC0DEC0DE",
                oracle_1200p=True,
                is_dxvk=False,
                wave=1,
            )
            for req_key in (
                "DW8_PREWARM_DIR",
                "DW8_VK_PREWARM_DIR",
                "DW8_VK_CACHE_DIR",
                "DW8_VK_MIP_LOD_BIAS",
                "Y700_SIM",
                "Y700_SIM_TOPO",
                "Y700_SIM_TIER",
                "Y700_SIM_WORKER_SLOT",
                "Y700_SIM_TOTAL_WORKERS",
                "Y700_SIM_ALLOWLIST",
                "DW8_Y700_SIM_ALLOWLIST",
                "LD_LIBRARY_PATH",
                "DW8_HEADLESS_OFFSCREEN",
                "DW8_FORCE_WINDOWED",
                "SDL_VIDEODRIVER",
                "SDL_AUDIODRIVER",
            ):
                self.assertIn(req_key, env, f"missing env {req_key}")
            self.assertEqual(env["Y700_SIM_TIER"], "throughput")
            self.assertEqual(env["DW8_VK_MIP_LOD_BIAS"], "0")
            self.assertFalse((Path(env["DW8_PREWARM_DIR"]) / "shaders_v1.dw8spv").exists())
            for dead_key in ("DW8_SHADER_CACHE_DIR", "DW8_PIPELINE_CACHE_DIR", "DW8_PREWARM_WAVE"):
                self.assertNotIn(dead_key, env, f"dead env still set: {dead_key}")

        # Verify live log regexes against real host output formats
        out = bm.AttemptOutcome(
            returncode=0,
            timed_out=False,
            elapsed_s=1.0,
            stderr_log=(
                '[y700_host_metrics] frames=900 rss_mb=1195.5 avg_ms=16.6 sim_viol=0 vuid=0\n'
                '[faudio] Mastering: enabled=1 blocks=100 peak_pre_limiter=0.5000 peak_post_limiter=0.5000 limiter_active_blocks=0 clipped_samples=4\n'
                '[file] CreateFile("Z:\\DW8\\RES\\316869E.bin" -> "/data/DW8_Canonical/RES/316869E.bin")\n'
                '[steam_api] BIsDlcInstalled(316869 -> 316869) -> 1 (payload=1, manifest=1)\n'
                '[steam_api] BIsDlcInstalled(349930 -> 316440) -> 1 (payload=1, manifest=1)\n'
            ),
        )
        v, fc, reason = bm.classify_attempt(sc, out, wave=1)
        self.assertEqual((v, fc), ("FAIL", "AUDIO_CLIP_OR_SILENT"))
        self.assertEqual(out.rss_peak_mib, 1195.5)
        self.assertEqual(out.audio_clipped_samples, 4)
        self.assertTrue(out.overlay_316869e_loaded)
        self.assertEqual(out.dlc_ids_visible, [316440, 316869])
        self.assertIn("clipped=4", reason)

        # Verify 2P, S3b, and Ambition Camp flags are wired cleanly
        sc_2p = next(s for s in self.quick_scenes if s["mode"] == "2p")
        cmd_2p = bm.build_host_cmd(
            scene=sc_2p,
            host_bin=Path("/bin/dw8_host_y700"),
            game_dir=Path("/data/DW8_Canonical"),
            scene_dir=Path("/tmp/sc2p"),
            save_fixture=Path("/data/unlocked.dat"),
            guest_symbols=Path("/data/syms.json"),
        )
        self.assertIn("--nav-2p", cmd_2p)

        sc_amb = next(s for s in self.quick_scenes if s["mode"] == "ambition")
        cmd_amb = bm.build_host_cmd(
            scene=sc_amb,
            host_bin=Path("/bin/dw8_host_y700"),
            game_dir=Path("/data/DW8_Canonical"),
            scene_dir=Path("/tmp/scamb"),
            save_fixture=Path("/data/unlocked.dat"),
            guest_symbols=Path("/data/syms.json"),
        )
        self.assertIn("--camp-tour", cmd_amb)

        sc_s3b = next(s for s in self.quick_scenes if s["mode"] == "s3b")
        with tempfile.TemporaryDirectory() as td2:
            env_s3b = bm._build_worker_env(
                scene=sc_s3b,
                display=":99",
                dzn_icd=None,
                cache_dir=Path(td2) / "c",
                rng_seed="0xC0DEC0DE",
                oracle_1200p=True,
                is_dxvk=False,
                wave=1,
            )
            self.assertEqual(env_s3b["DW8_KTGL_FORCE_OMP"], "1")
            self.assertEqual(env_s3b["OMP_NUM_THREADS"], "1")

            # Verify Wave 2 isolates --prewarm-dir read-only per worker and disables user_learned.dw8vk
            ro_pw = Path(td2) / "ro_prewarm"
            ro_pw.mkdir(parents=True, exist_ok=True)
            (ro_pw / "shaders_v1.dw8spv").write_bytes(b"8SPV_MOCK")
            (ro_pw / "pso_manifest_0x8034A01F.dw8vk").write_bytes(b"D8V2_MOCK")
            env_w2 = bm._build_worker_env(
                scene=sc,
                display=":99",
                dzn_icd=None,
                cache_dir=Path(td2) / "w2_cache",
                rng_seed="0xC0DEC0DE",
                oracle_1200p=False,
                is_dxvk=False,
                wave=2,
                prewarm_override=ro_pw,
            )
            self.assertEqual(env_w2["DW8_VK_OUT_W"], "3040")
            self.assertEqual(env_w2["DW8_VK_OUT_H"], "1904")
            self.assertEqual(env_w2["DW8_PSO_USER_LEARNED"], "0")
            self.assertNotEqual(Path(env_w2["DW8_VK_PREWARM_DIR"]), ro_pw)
            self.assertNotEqual(Path(env_w2["DW8_VK_SAVE_PREWARM_DIR"]), ro_pw)
            self.assertTrue((Path(env_w2["DW8_VK_PREWARM_DIR"]) / "shaders_v1.dw8spv").is_file())
            self.assertTrue((Path(env_w2["DW8_VK_PREWARM_DIR"]) / "pso_manifest_0x8034A01F.dw8vk").is_file())

        # Verify canonical runtime asset family extraction (fail-closed on empty log, 20/20 on full log)
        empty_out = bm.AttemptOutcome(returncode=0, timed_out=False, elapsed_s=0.1)
        bm._extract_metrics_from_text(empty_out, "")
        self.assertEqual(empty_out.asset_families_touched, [])
        self.assertEqual(len(bm.CANONICAL_RUNTIME_ASSET_FAMILIES), 20)


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
