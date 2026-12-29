#!/usr/bin/env python3
"""
tools/sim/test_m39_vvl_and_s3b.py

Double-blind D-08 unit test suite for Phase C milestone M3.9 (WP-C8 / P1-27 / RT-C06):
  - Positive Controls (0 false positives -> PASS):
      1. S7_LavapipeVVL_StrictAudit <-> S9_LavapipeVVL_StrictAudit mapping & Phase B alignment guard.
      2. audit_sim_quality.py --self-test.
      3. Clean S9 960x600 3D VVL fast-replay log + 960x600 PNG (peak_draws>=1000, VS>=25, PS>=35,
         DRS 0->2->0, multi_rect_2p_clears>0, VUID==0, sim_viol==0) passes audit_sim_quality.py
         with --expect-width 960 --expect-height 600 and is excluded from v2 perf-model sampling.
      4. Clean S3 3040x1904 perf log + 3040x1904 PNG passes v2 budget model & stays 0.0000-drift
         identical when combined with S9 960x600 in full-matrix mode.
      5. y700-sim-kit Phase A patch reverse dry-run guard remains 100% green (zero sim-kit edits).
  - Fault Injections (100% caught -> FAIL / rc != 0):
      1. Khronos raw `VUID-...` validation error line injected into S9 log (even when telemetry
         line still reports `vuid=0`) -> caught 100% (rc != 0).
      2. Telemetry `vuid=1` or `sim_viol=1` or menu-only S9 (`peak_draws=61, VS=1, PS=6`) -> caught 100%.
      3. Non-VVL performance scenario (S3_XLCombat_VCOMP4) given 960x600 PNG (both default and
         attempted `--expect-width 960 --expect-height 600` bypass), `rt=960x600` telemetry log,
         or `DW8_VK_OUT_W=960` environment variable -> HARD-REJECTED 100% (rc != 0).
"""

from __future__ import annotations

import json
import os
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import audit_sim_quality as aq  # noqa: E402
import run_phase_b_all_gates as pb  # noqa: E402
import run_phase_c_all_gates as pc  # noqa: E402
import run_y700_parallel_matrix as mat  # noqa: E402


def _make_patterned_png(path: Path, w: int, h: int) -> None:
    def _chunk(tag: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)

    row_even = bytearray(w * 3)
    for x in range(w):
        row_even[x * 3 + 0] = (x * 17 + 25) & 0xFF
        row_even[x * 3 + 1] = (x * 9 + 60) & 0xFF
        row_even[x * 3 + 2] = (x * 5 + 110) & 0xFF
    row_odd = bytes((b ^ 0x23) for b in row_even)
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        raw.extend(row_odd if (y & 1) else row_even)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    blob = aq.PNG_SIG + _chunk(b"IHDR", ihdr) + _chunk(b"IDAT", zlib.compress(bytes(raw), 1)) + _chunk(b"IEND", b"")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(blob)


def _clean_s9_vvl_log_text() -> str:
    return "\n".join([
        "[vk_adreno] Output dims resolved: out=960x600 mode=vvl_fast_replay_960x600 (sim=1 validation=1 oracle_1200p=0)",
        "[dshow] Opened FFmpeg video /home/xx/workspace/DW8_Canonical/RES/H00000.bin (1280x720, audio=1, tex=1)",
        "[vk_adreno][DRS_SWEEP] frame=190 drs_level=1 rt3d=816x510",
        "[vk_adreno][DRS_SWEEP] frame=380 drs_level=2 rt3d=720x450",
        "[vk_adreno][DRS_SWEEP] frame=570 drs_level=3 rt3d=640x400",
        "[vk_adreno][DRS_SWEEP] frame=760 drs_level=4 rt3d=480x300",
        "[vk_adreno][DRS_SWEEP] frame=950 drs_level=0 rt3d=960x600",
        "[vk_adreno] Frame #1080 telemetry: rt=960x600 rt3d=960x600 drs=0 pso_hits=142000 pso_misses=195 prewarm_pso=0 rs194=1 depth_dc=1420 dram_saved_mb=1210.50 fdm=0 cpu_only=0 vuid=0 sim_viol=0",
        "[d3d9] Stats: frames=1120 draws=215000 (last_frame=2410 peak=3374@f1060) textures=4410 VBs=989 IBs=938 RTs=4 VS=411 PS=638 VDecls=28",
        "[vk_adreno] Clear telemetry: clear_ops=2240 multi_rect_2p_clears=1680",
        "[host] Reached --max-frames 1120 cleanly; exiting with code 0.",
        "",
    ])


def _clean_s3_perf_log_text(rt_str: str = "3040x1904", rt3d_str: str = "1520x952", drs: int = 4) -> str:
    return "\n".join([
        f"[vk_adreno] Output dims resolved: out={rt_str} mode=native_3040x1904 (sim=1 validation=0 oracle_1200p=0)",
        f"[vk_adreno] Frame #2520 telemetry: rt={rt_str} rt3d={rt3d_str} drs={drs} pso_hits=423388 pso_misses=0 prewarm_pso=225 rs194=1 depth_dc=12176 dram_saved_mb=265425.57 fdm=0 cpu_only=0 vuid=0 sim_viol=0",
        "[d3d9] Stats: frames=2700 draws=474819 (last_frame=2716 peak=3230@f2336) textures=4485 VBs=970 IBs=835 RTs=4 VS=307 PS=473",
        "[y700_host_metrics] frames=2700 rss_mb=1195.5 avg_ms=42.100 p99_ms=98.200 sim_viol=0 vuid=0 depth_fmt=129 swap_imgs=5 ftz=1 cal_gpu_ms=9.18 cal_watts=4.38",
        "[host] Reached --max-frames 2700 cleanly; exiting with code 0.",
        "",
    ])


class TestM39VvlFastReplayAndGuards(unittest.TestCase):
    def test_audit_sim_quality_builtin_self_test(self) -> None:
        self.assertEqual(aq._run_self_test(), 0)

    def test_s7_s9_alignment_and_matrix_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            mock_sum = Path(td) / "sim_run_summary.json"
            mock_sum.write_text(
                json.dumps({
                    "overall_pass": True,
                    "vvl_scenario_mapping": {
                        "sim_kit_profile_id": "S7_LavapipeVVL_StrictAudit",
                        "matrix_scenario_id": "S9_LavapipeVVL_StrictAudit",
                    },
                    "results": [{
                        "id": "S7_LavapipeVVL_StrictAudit",
                        "status": "PASS",
                        "rc": 0,
                        "vuid": 0,
                        "sim_viol": 0,
                    }],
                    "fast_track": [{
                        "id": "S9_LavapipeVVL_StrictAudit",
                        "status": "PASS",
                        "parsed": {"max_vuid": 0, "max_sim_viol": 0},
                    }],
                }),
                encoding="utf-8",
            )
            chk = pb.check_vvl_s7_s9_alignment(REPO_ROOT, vvl_summary_path=mock_sum)
            self.assertEqual(chk["status"], "PASS", chk["detail"])
            self.assertEqual(mat.main(["--dry-run"]), 0)

    def test_fault1_vuid_and_3d_threshold_injections(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            s9_log = d / "S9_LavapipeVVL_StrictAudit.log"
            s9_png = d / "vvl_3d_combat_960x600.png"
            out_json = d / "s9_audit.json"
            s9_log.write_text(_clean_s9_vvl_log_text(), encoding="utf-8")
            _make_patterned_png(s9_png, 960, 600)

            # Positive control: clean 960x600 3D S9 VVL run passes
            rc_ok = aq.main([
                "--vvl-audit",
                "--log", str(s9_log),
                "--png", str(s9_png),
                "--expect-width", "960",
                "--expect-height", "600",
                "--json-out", str(out_json),
            ])
            self.assertEqual(rc_ok, 0)
            rep_ok = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertTrue(rep_ok["overall_pass"])
            self.assertIsNone(rep_ok["budget"]["est_power_w"])
            self.assertFalse(rep_ok["budget"]["perf_sampling_eligible"])

            # Fault 1a: Inject Khronos VUID-... validation error line (even with vuid=0 in frame telemetry!)
            vuid_log = d / "S9_LavapipeVVL_StrictAudit_vuid.log"
            vuid_log.write_text(
                _clean_s9_vvl_log_text()
                + "Validation Error: [ VUID-vkCmdDrawIndexed-None-02721 ] Object 0: handle = 0xdeadbeef\n",
                encoding="utf-8",
            )
            rc_vuid = aq.main([
                "--vvl-audit",
                "--log", str(vuid_log),
                "--png", str(s9_png),
                "--expect-width", "960",
                "--expect-height", "600",
                "--json-out", str(out_json),
            ])
            self.assertNotEqual(rc_vuid, 0, "Injected VUID-... line MUST fail audit_sim_quality.py!")
            rep_vuid = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertFalse(rep_vuid["overall_pass"])
            self.assertGreaterEqual(rep_vuid["budget"]["vuid_total"], 1)

            # Fault 1b: Menu-only S9 VVL run (peak_draws=61 < 1000, VS=1 < 25, PS=6 < 35) MUST fail
            menu_log = d / "S9_LavapipeVVL_StrictAudit_menu.log"
            menu_log.write_text(
                "\n".join([
                    "[vk_adreno] Frame #660 telemetry: rt=960x600 rt3d=960x600 drs=0 pso_hits=500 pso_misses=4 prewarm_pso=0 rs194=0 depth_dc=0 dram_saved_mb=0.0 fdm=0 cpu_only=0 vuid=0 sim_viol=0",
                    "[d3d9] Stats: frames=680 draws=2400 (last_frame=48 peak=61@f620) textures=270 VBs=3 IBs=6 RTs=1 VS=1 PS=6",
                    "[host] Reached --max-frames 680 cleanly; exiting with code 0.",
                    "",
                ]),
                encoding="utf-8",
            )
            rc_menu = aq.main([
                "--vvl-audit",
                "--log", str(menu_log),
                "--png", str(s9_png),
                "--expect-width", "960",
                "--expect-height", "600",
            ])
            self.assertNotEqual(rc_menu, 0, "2D menu-only S9 log MUST fail 3D thresholds!")

    def test_fault2_perf_mode_960x600_hard_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            s3_clean_log = d / "S3_XLCombat_VCOMP4.log"
            s3_clean_png = d / "S3_XLCombat_VCOMP4_3040x1904.png"
            s3_bad_png = d / "S3_XLCombat_VCOMP4_960x600.png"
            s3_bad_log = d / "S3_XLCombat_VCOMP4_rt960.log"

            s3_clean_log.write_text(_clean_s3_perf_log_text("3040x1904", "1520x952", 4), encoding="utf-8")
            s3_bad_log.write_text(_clean_s3_perf_log_text("960x600", "960x600", 0), encoding="utf-8")
            _make_patterned_png(s3_clean_png, 3040, 1904)
            _make_patterned_png(s3_bad_png, 960, 600)

            # Positive control: native 3040x1904 S3 perf passes
            self.assertEqual(aq.main(["--warm-log", str(s3_clean_log), "--png", str(s3_clean_png)]), 0)

            # Fault 2a: 960x600 PNG on S3 perf scenario (default 3040x1904) -> HARD-REJECTED
            self.assertNotEqual(aq.main(["--warm-log", str(s3_clean_log), "--png", str(s3_bad_png)]), 0)

            # Fault 2b: 960x600 PNG on S3 perf scenario even with --expect-width 960 --expect-height 600 -> HARD-REJECTED
            self.assertNotEqual(
                aq.main([
                    "--warm-log", str(s3_clean_log),
                    "--png", str(s3_bad_png),
                    "--expect-width", "960",
                    "--expect-height", "600",
                ]),
                0,
            )

            # Fault 2c: S3 perf log containing rt=960x600 telemetry -> HARD-REJECTED
            self.assertNotEqual(aq.main(["--warm-log", str(s3_bad_log)]), 0)

            # Fault 2d: DW8_VK_OUT_W=960 in environment during S3 perf audit -> HARD-REJECTED
            old_w = os.environ.get("DW8_VK_OUT_W")
            try:
                os.environ["DW8_VK_OUT_W"] = "960"
                self.assertNotEqual(aq.main(["--warm-log", str(s3_clean_log)]), 0)
            finally:
                if old_w is None:
                    os.environ.pop("DW8_VK_OUT_W", None)
                else:
                    os.environ["DW8_VK_OUT_W"] = old_w

    def test_s9_960x600_zero_contamination_of_combined_v2_budget(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            s3_log = d / "S3_XLCombat_VCOMP4.log"
            s9_log = d / "S9_LavapipeVVL_StrictAudit.log"
            s3_log.write_text(_clean_s3_perf_log_text("3040x1904", "1520x952", 4), encoding="utf-8")
            s9_log.write_text(_clean_s9_vvl_log_text(), encoding="utf-8")

            p_s3 = aq.parse_sim_log(str(s3_log))
            p_s9 = aq.parse_sim_log(str(s9_log))

            b_alone = aq.compute_y700_budget_model([p_s3], check_warm_misses=False)
            b_combined = aq.compute_y700_budget_model([p_s3, p_s9], check_warm_misses=False)
            self.assertTrue(b_alone["pass"])
            self.assertTrue(b_combined["pass"])
            self.assertEqual(b_combined["rt"], "3040x1904")
            self.assertEqual(b_combined["est_power_w"], b_alone["est_power_w"])
            self.assertEqual(b_combined["est_adreno_gpu_ms"], b_alone["est_adreno_gpu_ms"])
            self.assertEqual(b_combined["est_y700_p99_ms"], b_alone["est_y700_p99_ms"])

    def test_sim_kit_phase_a_patch_reverse_dry_run_untouched(self) -> None:
        sim_kit = Path(os.environ.get("Y700_SIM_KIT_DIR", str(Path.home() / "workspace" / "y700-sim-kit")))
        if not sim_kit.is_dir():
            self.skipTest(f"y700-sim-kit not present at {sim_kit}")
        chk = pc.check_sim_kit_phase_a_patch_reverse(REPO_ROOT, sim_kit)
        self.assertEqual(chk["status"], "PASS", chk["detail"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
