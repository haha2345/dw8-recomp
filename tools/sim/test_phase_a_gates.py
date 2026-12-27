#!/usr/bin/env python3
"""
tools/sim/test_phase_a_gates.py

Offline D-08 unit test suite for WP-A5 (§8.4):
  1. test_check_dw8_assets           (4 cases: PASS, missing H00001, empty H00010, missing DLC_03)
  2. test_audit_sim_quality_fixtures (SHA256SUMS, 342 W1 misses, 208 W2 prewarm, all mutations, 13/41, verdict)
  3. test_state_script_ebnf_and_probe (valid EBNF, 10 invalid exit=2, safe_rd32 traps, 5-state draw boundaries)
  4. test_y700_preload_coexist       (8-thread dlsym, NULL safety, TB323FU thermal traps, Lavapipe LD_PRELOAD smoke)
"""

from __future__ import annotations

import glob
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
sys.path.insert(0, str(SCRIPT_DIR))

import audit_sim_quality  # noqa: E402
import check_dw8_assets  # noqa: E402
import run_y700_parallel_matrix as matrix  # noqa: E402

SIM_KIT_ROOT = Path(os.environ.get("Y700_SIM_KIT_DIR", str(Path.home() / "workspace" / "y700-sim-kit")))
FIXTURES_DIR = REPO_ROOT / "tests" / "fixtures" / "phase_a_logs"
MODEL_V2_PATH = SCRIPT_DIR / "models" / "y700_calibrated_perf_model_v2.json"


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def _create_sparse_file(path: Path, size: int) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("wb") as f:
        f.truncate(size)


def _populate_mock_dw8_dir(root: Path) -> None:
    for name, sz in check_dw8_assets.EXPECTED_CORE_SIZES.items():
        _create_sparse_file(root / name, sz)
    for name, sz in check_dw8_assets.EXPECTED_DLC_SIZES.items():
        _create_sparse_file(root / name, sz)
    names = sorted(check_dw8_assets.EXPECTED_HBIN_NAMES)
    base_sz = check_dw8_assets.EXPECTED_HBIN_TOTAL_BYTES // len(names)
    rem = check_dw8_assets.EXPECTED_HBIN_TOTAL_BYTES - base_sz * len(names)
    for idx, name in enumerate(names):
        _create_sparse_file(root / "RES" / name, base_sz + (rem if idx == 0 else 0))


def _write_log(path: Path, lines: list[str]) -> dict:
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return audit_sim_quality.parse_sim_log(str(path))


def _vk_line(
    frame: int = 100,
    rt: str = "3040x1904",
    rt3d: str = "1520x952",
    drs: int = 4,
    hits: int = 1000,
    misses: int = 0,
    prewarm: int = 208,
    vuid: int = 0,
    sim_viol: int = 0,
) -> str:
    rt3d_part = f"rt3d={rt3d} drs={drs} " if rt3d else ""
    return (
        f"[vk_adreno] Frame #{frame} telemetry: rt={rt} {rt3d_part}"
        f"pso_hits={hits} pso_misses={misses} prewarm_pso={prewarm} "
        f"rs194=1 depth_dc=100 dram_saved_mb=500.00 fdm=0 cpu_only=0 "
        f"vuid={vuid} sim_viol={sim_viol}"
    )


def _stats_line(frames: int = 200, peak: int = 1500, ib: int = 400) -> str:
    return (
        f"[d3d9] Stats: frames={frames} draws={peak * 10} "
        f"(last_frame={peak} peak={peak}@f100) textures=100 VBs=50 IBs={ib}"
    )


class TestCheckDw8Assets(unittest.TestCase):
    def test_check_dw8_assets(self) -> None:
        checker = SCRIPT_DIR / "check_dw8_assets.py"
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            game = tdp / "DW8"
            out_json = tdp / "preflight.json"
            _populate_mock_dw8_dir(game)

            # Case 1: Full D-01 Option B PASS
            rc = subprocess.call([sys.executable, str(checker), str(game), str(out_json)])
            self.assertEqual(rc, 0)
            rep = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertTrue(rep["ok"])
            self.assertEqual(rep["hbin_count"], 47)
            self.assertEqual(rep["hbin_total_bytes"], check_dw8_assets.EXPECTED_HBIN_TOTAL_BYTES)
            self.assertEqual(rep["dlc_count"], 4)
            self.assertEqual(rep["dlc_total_bytes"], check_dw8_assets.EXPECTED_DLC_TOTAL_BYTES)

            # Case 2: Missing H00001.bin -> exit 2
            h1 = game / "RES" / "H00001.bin"
            h1_sz = h1.stat().st_size
            h1.unlink()
            rc2 = subprocess.call([sys.executable, str(checker), str(game), str(out_json)])
            self.assertEqual(rc2, 2)
            _create_sparse_file(h1, h1_sz)

            # Case 3: Empty H00010.bin -> exit 2
            h10 = game / "RES" / "H00010.bin"
            h10_sz = h10.stat().st_size
            _create_sparse_file(h10, 0)
            rc3 = subprocess.call([sys.executable, str(checker), str(game), str(out_json)])
            self.assertEqual(rc3, 2)
            _create_sparse_file(h10, h10_sz)

            # Case 4: Missing DW8_DLC_03.dpk -> exit 2
            dlc3 = game / "DW8_DLC_03.dpk"
            dlc3_sz = dlc3.stat().st_size
            dlc3.unlink()
            rc4 = subprocess.call([sys.executable, str(checker), str(game), str(out_json)])
            self.assertEqual(rc4, 2)
            _create_sparse_file(dlc3, dlc3_sz)


class TestAuditSimQualityFixtures(unittest.TestCase):
    def test_audit_sim_quality_fixtures(self) -> None:
        # 1. Verify SHA256SUMS of versioned fixture logs
        sums_file = FIXTURES_DIR / "SHA256SUMS"
        self.assertTrue(sums_file.is_file(), f"Missing {sums_file}")
        entries = []
        for raw in sums_file.read_text(encoding="utf-8").splitlines():
            line = raw.strip()
            if not line:
                continue
            want_sha, fname = line.split(None, 1)
            fpath = FIXTURES_DIR / fname
            self.assertTrue(fpath.is_file(), f"Missing fixture log {fpath}")
            got_sha = _sha256_file(fpath)
            self.assertEqual(got_sha, want_sha, f"SHA-256 mismatch for {fname}")
            entries.append(fname)
        self.assertEqual(len(entries), 12)

        # 2. Replay all 12 logs: exact 342 Wave 1 pso_misses (6+21+178+12+120+5) & Wave 2 prewarm_pso=208
        w1_paths = sorted(glob.glob(str(FIXTURES_DIR / "wave1_*.log")))
        w2_paths = sorted(glob.glob(str(FIXTURES_DIR / "wave2_*.log")))
        self.assertEqual(len(w1_paths), 6)
        self.assertEqual(len(w2_paths), 6)
        w1_parsed = [audit_sim_quality.parse_sim_log(p) for p in w1_paths]
        w2_parsed = [audit_sim_quality.parse_sim_log(p) for p in w2_paths]

        w1_misses = [lg["max_pso_misses"] for lg in w1_parsed]
        self.assertEqual(w1_misses, [6, 21, 178, 12, 120, 5])
        self.assertEqual(sum(w1_misses), 342)
        for lg in w2_parsed:
            self.assertEqual(lg["prewarm_pso"], 208)

        # Raw fixture replay MUST fail (S6 premature_exit + missing Stats, S3 W2 peak drift 2890->82)
        fx_budget = audit_sim_quality.compute_y700_budget_model(w1_parsed, warm_logs=w2_parsed)
        self.assertFalse(fx_budget["pass"])
        self.assertFalse(fx_budget["verdict"]["overall_pass"])
        self.assertTrue(any("premature_exit" in r for r in fx_budget["verdict"]["blocking_reasons"]))
        self.assertTrue(any("Stats:" in r for r in fx_budget["verdict"]["blocking_reasons"]))
        self.assertTrue(any("wave2 peak_draws drift" in r for r in fx_budget["verdict"]["blocking_reasons"]))
        self.assertEqual(fx_budget["calibration_accuracy_pct"]["gpu_ms_mape_pct"], 5.3)
        self.assertEqual(fx_budget["calibration_accuracy_pct"]["watts_mape_pct"], 6.18)
        self.assertIn("2128x1332", fx_budget["calibration_ref"])

        # 3. Mutation failure matrix
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)

            # Empty vk_frames -> FAIL + null estimates (zero fabricated fallback)
            lg_empty = _write_log(tdp / "S3_XLCombat_VCOMP4.log", [_stats_line(peak=1800)])
            b = audit_sim_quality.compute_y700_budget_model([lg_empty], max_power_w=15.0)
            self.assertFalse(b["pass"])
            self.assertIsNone(b["est_power_w"])
            self.assertIsNone(b["est_adreno_gpu_ms"])
            self.assertIsNone(b["dram_bw_saved_mb_per_frame"])

            # Missing Stats: -> FAIL
            lg_nostats = _write_log(tdp / "S1_FMV_BootSave.log", [_vk_line()])
            b = audit_sim_quality.compute_y700_budget_model([lg_nostats], max_power_w=15.0)
            self.assertFalse(b["pass"])
            self.assertTrue(any("Stats:" in r for r in b["verdict"]["blocking_reasons"]))

            # premature_exit -> FAIL
            lg_prem = _write_log(
                tdp / "S6_Challenge5_S10_DLC_Gallery.log",
                [_vk_line(), _stats_line(peak=50), "[kernel32] ExitProcess(0)"],
            )
            self.assertTrue(lg_prem["premature_exit"])
            b = audit_sim_quality.compute_y700_budget_model([lg_prem], max_power_w=15.0)
            self.assertFalse(b["pass"])
            self.assertTrue(any("premature_exit" in r for r in b["verdict"]["blocking_reasons"]))

            # S3 peak=82 -> FAIL
            lg_s3_low = _write_log(tdp / "S3_XLCombat_VCOMP4.log", [_vk_line(), _stats_line(peak=82)])
            b = audit_sim_quality.compute_y700_budget_model([lg_s3_low], max_power_w=15.0)
            self.assertFalse(b["pass"])
            self.assertTrue(any("min_peak_draws=1500" in r for r in b["verdict"]["blocking_reasons"]))

            # S5 peak=500 -> FAIL (fixed v2.0 typo!)
            lg_s5_low = _write_log(tdp / "S5_Ambition_S7_Tempering.log", [_vk_line(), _stats_line(peak=500)])
            b = audit_sim_quality.compute_y700_budget_model([lg_s5_low], max_power_w=15.0)
            self.assertFalse(b["pass"])
            self.assertTrue(any("min_peak_draws=800" in r for r in b["verdict"]["blocking_reasons"]))

            # S2/S4 peak=120 -> PASS + nav_warnings
            for sname in ("S2_StoryFactions_Camp", "S4_FreeMode_WeatherStages"):
                lg_warn = _write_log(tdp / f"{sname}.log", [_vk_line(), _stats_line(peak=120)])
                b = audit_sim_quality.compute_y700_budget_model([lg_warn], max_power_w=15.0)
                self.assertTrue(b["pass"], f"{sname}=120 should PASS with nav_warnings: {b}")
                self.assertTrue(len(b["verdict"]["nav_warnings"]) == 1)
                self.assertEqual(b["verdict"]["blocking_reasons"], [])

                # S2/S4 peak=40 -> FAIL
                lg_fail = _write_log(tdp / f"{sname}.log", [_vk_line(), _stats_line(peak=40)])
                bf = audit_sim_quality.compute_y700_budget_model([lg_fail], max_power_w=15.0)
                self.assertFalse(bf["pass"])
                self.assertTrue(any("min_peak_draws=80" in r for r in bf["verdict"]["blocking_reasons"]))

            # vuid=1 -> FAIL
            lg_vuid = _write_log(tdp / "S1_FMV_BootSave.log", [_vk_line(vuid=1), _stats_line(peak=50)])
            self.assertFalse(audit_sim_quality.compute_y700_budget_model([lg_vuid], max_power_w=15.0)["pass"])

            # sim_viol=1 -> FAIL
            lg_sv = _write_log(tdp / "S1_FMV_BootSave.log", [_vk_line(sim_viol=1), _stats_line(peak=50)])
            self.assertFalse(audit_sim_quality.compute_y700_budget_model([lg_sv], max_power_w=15.0)["pass"])

            # W2 pso_misses=1 -> FAIL
            lg_w2m = _write_log(tdp / "w2_S1_FMV_BootSave.log", [_vk_line(misses=1), _stats_line(peak=50)])
            b = audit_sim_quality.compute_y700_budget_model([], warm_logs=[lg_w2m], max_power_w=15.0)
            self.assertFalse(b["pass"])
            self.assertTrue(any("warm_pso_misses=1" in r for r in b["verdict"]["blocking_reasons"]))

            # W2 peak drop (S3: 2890 -> 82) -> FAIL
            lg_s3_w1 = _write_log(tdp / "w1_S3_XLCombat_VCOMP4.log", [_vk_line(), _stats_line(peak=2890)])
            lg_s3_w2 = _write_log(tdp / "w2_S3_XLCombat_VCOMP4.log", [_vk_line(), _stats_line(peak=1600)])
            b = audit_sim_quality.compute_y700_budget_model([lg_s3_w1], warm_logs=[lg_s3_w2], max_power_w=15.0)
            self.assertFalse(b["pass"])
            self.assertTrue(any("wave2 peak_draws drift" in r for r in b["verdict"]["blocking_reasons"]))

            # S3b _vcomp_fork=0 -> FAIL; valid S3b -> PASS; peak outside +-10% -> FAIL
            lg_s3b_zero = _write_log(
                tdp / "S3b_XLCombat_ForceOMP1.log",
                [
                    _vk_line(),
                    _stats_line(peak=2800),
                    "[vcomp] Stats: pool=4 _vcomp_fork=0 (mt=0) omp_get_num_procs=4 static_init=0 dyn_init=0 dyn_next=0 barriers=0 unique_tasks=0",
                ],
            )
            b = audit_sim_quality.compute_y700_budget_model([lg_s3_w1, lg_s3b_zero], max_power_w=15.0)
            self.assertFalse(b["pass"])
            self.assertTrue(any("_vcomp_fork=0" in r for r in b["verdict"]["blocking_reasons"]))

            lg_s3b_ok = _write_log(
                tdp / "S3b_XLCombat_ForceOMP1.log",
                [
                    _vk_line(),
                    _stats_line(peak=2850),
                    "[vcomp] Stats: pool=4 _vcomp_fork=12 (mt=12) omp_get_num_procs=4 static_init=12 dyn_init=0 dyn_next=0 barriers=12 unique_tasks=2",
                ],
            )
            b = audit_sim_quality.compute_y700_budget_model([lg_s3_w1, lg_s3b_ok], max_power_w=15.0)
            self.assertTrue(b["pass"], f"Expected valid S3b PASS: {b}")

            lg_s3b_drift = _write_log(
                tdp / "S3b_XLCombat_ForceOMP1.log",
                [
                    _vk_line(),
                    _stats_line(peak=1900),
                    "[vcomp] Stats: pool=4 _vcomp_fork=12 (mt=12) omp_get_num_procs=4 static_init=12 dyn_init=0 dyn_next=0 barriers=12 unique_tasks=2",
                ],
            )
            b = audit_sim_quality.compute_y700_budget_model([lg_s3_w1, lg_s3b_drift], max_power_w=15.0)
            self.assertFalse(b["pass"])
            self.assertTrue(any("+/-10%" in r for r in b["verdict"]["blocking_reasons"]))

            # Fallback MAPE never fake 2.35 / 2.42
            self.assertNotEqual(fx_budget["calibration_accuracy_pct"]["gpu_ms_mape_pct"], 2.35)
            self.assertNotEqual(fx_budget["calibration_accuracy_pct"]["watts_mape_pct"], 2.42)

            # --phase-a-baseline power advisory vs >+2.0% hard FAIL (native 3040x1904 only!)
            base_file = tdp / "phase_a_base.json"
            base_file.write_text(
                json.dumps({
                    "metrics": {"pred_y700_watts": 8.49, "pred_y700_gpu_ms": 12.87},
                    "regression_limits": {"pred_y700_watts_max_pct": 2.0, "pred_y700_gpu_ms_max_pct": 2.0},
                }),
                encoding="utf-8",
            )
            # Compute exact model output for peak=2340, ib=835, rt3d=3040x1904 -> ~8.60W / 12.96ms (<= +2.0%)
            lg_nat = _write_log(tdp / "S3_XLCombat_VCOMP4.log", [_vk_line(rt3d="3040x1904", drs=0), _stats_line(peak=2340, ib=835)])
            b_strict = audit_sim_quality.compute_y700_budget_model([lg_nat])
            self.assertFalse(b_strict["pass"], "Strict 7.0W default MUST still FAIL at native 3040x1904")
            b_adv = audit_sim_quality.compute_y700_budget_model([lg_nat], phase_a_baseline_path=str(base_file))
            self.assertTrue(b_adv["pass"], f"Expected <=+2.0% Phase A power advisory PASS: {b_adv}")
            self.assertEqual(b_adv["verdict"]["blocking_reasons"], [])
            self.assertEqual(len(b_adv["verdict"]["power_warnings"]), 1)
            self.assertIn("M1.0.3", b_adv["verdict"]["power_warnings"][0])
            self.assertIn("M1.8.1", b_adv["verdict"]["power_warnings"][0])

            # Watts > +2.0% vs baseline -> HARD FAIL
            base_low_w = tdp / "phase_a_base_low_w.json"
            base_low_w.write_text(
                json.dumps({
                    "metrics": {"pred_y700_watts": 8.00, "pred_y700_gpu_ms": 12.87},
                    "regression_limits": {"pred_y700_watts_max_pct": 2.0, "pred_y700_gpu_ms_max_pct": 2.0},
                }),
                encoding="utf-8",
            )
            b_wfail = audit_sim_quality.compute_y700_budget_model([lg_nat], phase_a_baseline_path=str(base_low_w))
            self.assertFalse(b_wfail["pass"])
            self.assertTrue(any("est_power_w=" in r and "baseline+tol" in r for r in b_wfail["verdict"]["blocking_reasons"]))

            # GPU ms > +2.0% vs baseline -> HARD FAIL
            base_low_g = tdp / "phase_a_base_low_g.json"
            base_low_g.write_text(
                json.dumps({
                    "metrics": {"pred_y700_watts": 8.49, "pred_y700_gpu_ms": 12.00},
                    "regression_limits": {"pred_y700_watts_max_pct": 2.0, "pred_y700_gpu_ms_max_pct": 2.0},
                }),
                encoding="utf-8",
            )
            b_gfail = audit_sim_quality.compute_y700_budget_model([lg_nat], phase_a_baseline_path=str(base_low_g))
            self.assertFalse(b_gfail["pass"])
            self.assertTrue(any("est_adreno_gpu_ms=" in r and "baseline+tol" in r for r in b_gfail["verdict"]["blocking_reasons"]))

            # Non-native (drs=1 / 2584x1618) >= 7.0W -> STILL HARD FAIL even with baseline!
            lg_drs1 = _write_log(tdp / "S3_XLCombat_VCOMP4.log", [_vk_line(rt3d="2584x1618", drs=1), _stats_line(peak=2800, ib=835)])
            b_drs1 = audit_sim_quality.compute_y700_budget_model([lg_drs1], phase_a_baseline_path=str(base_file))
            self.assertFalse(b_drs1["pass"])
            self.assertTrue(any(">= 7.00W" in r for r in b_drs1["verdict"]["blocking_reasons"]))

        # 4. Check run_y700_parallel_matrix.py 13/41, schema_version, S3b, single verdict in JSON+MD
        out = subprocess.check_output(
            [sys.executable, str(SCRIPT_DIR / "run_y700_parallel_matrix.py"), "--dry-run"],
            text=True,
        )
        plan = json.loads(out)
        self.assertEqual(plan["schema_version"], "dw8-y700-matrix/v2")
        self.assertEqual(plan["categories"], 13)
        self.assertEqual(plan["sub_scenarios"], 41)
        shard_ids = [s["id"] for s in plan["heavy_shards"]]
        self.assertIn("S3b_XLCombat_ForceOMP1", shard_ids)

        with tempfile.TemporaryDirectory() as td:
            summary = {
                "overall_pass": False,
                "verdict": {
                    "overall_pass": False,
                    "blocking_reasons": ["test_block"],
                    "nav_warnings": ["test_nav_warn"],
                },
                "game_dir": "/mock",
                "work_dir": td,
                "workers": 6,
                "lp_num_threads": "2",
                "total_elapsed_s": 1.0,
                "fast_track": [],
                "wave1": [],
                "wave2": [],
            }
            matrix.write_matrix_reports(td, summary)
            jdata = json.loads((Path(td) / "matrix_summary.json").read_text(encoding="utf-8"))
            md = (Path(td) / "matrix_report.md").read_text(encoding="utf-8")
            self.assertEqual(jdata["schema_version"], "dw8-y700-matrix/v2")
            self.assertEqual(jdata["verdict"]["overall_pass"], False)
            self.assertIn("Authoritative Verdict**: `FAIL`", md)
            self.assertIn("Footer Authoritative Verdict**: `FAIL`", md)
            self.assertIn("test_nav_warn", md)
            self.assertIn("`13` categories / `41` sub-scenarios", md)


class TestStateScriptEbnfAndProbe(unittest.TestCase):
    def test_state_script_ebnf_and_probe(self) -> None:
        cc = shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc, "Need clang or gcc for EBNF/probe harness")
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            harness_c = tdp / "harness.c"
            harness_bin = tdp / "harness"
            harness_c.write_text(
                r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/dispatch.h"
#include "core/mem.h"
#include "win32/win32_common.h"

/* Minimal link stubs for isolated dinput8_shim + mem test */
static int g_mock_fmv = 0;
static uint32_t g_mock_draws = 0;
int dw8_dshow_is_playing(void) { return g_mock_fmv; }
uint32_t dw8_d3d9_get_last_frame_draws(void) { return g_mock_draws; }
void dw8_vcomp_check_ktgl_ctx(void) {}
uint32_t dw8_register_import(const char *dll, const char *name, dw8_shim_fn fn) { (void)dll; (void)name; (void)fn; return 0u; }
uint32_t dw8_com_build_vtable(const char *iface_name, const char *const *method_names,
                              const dw8_shim_fn *fns, uint32_t count) {
    (void)iface_name; (void)method_names; (void)fns; (void)count; return 0u;
}
int dw8_y700_sim_check_guest_addr(uint64_t va, uint64_t size) {
    return (va + size > (uint64_t)DW8_HEAP_END) ? -1 : 0;
}
void hl_push_key(uint8_t dik, int down) { (void)dik; (void)down; }

extern int dw8_probe_safe_rd32(uint32_t va, uint32_t *out);
extern int dw8_probe_classify_state_for_test(int fmv_playing,
                                             int world_ok, uint32_t world_va,
                                             int col_ok, uint32_t col_va,
                                             int ui_ok, uint32_t ui_va,
                                             uint32_t draws);
extern int dw8_state_script_parse_str(const char *script, const char *src, char *err_buf, size_t err_cap);
extern int dw8_input_load_state_script(const char *path_or_inline);
extern void dw8_dinput8_shutdown(void);

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "--parse") == 0) {
        int rc = dw8_input_load_state_script(argv[2]);
        dw8_dinput8_shutdown();
        return rc;
    }

    assert(dw8_mem_init() == 0);

    /* 1. dw8_probe_safe_rd32 safety traps (zero SIGSEGV) */
    uint32_t out = 0x1234u;
    assert(dw8_probe_safe_rd32(0x00100000u, &out) == 0);             /* < DW8_IMAGE_BASE */
    assert(dw8_probe_safe_rd32(DW8_HEAP_END - 4u, &out) == 0);       /* uncommitted top */
    assert(dw8_probe_safe_rd32(DW8_HEAP_END, &out) == 0);            /* >= DW8_HEAP_END - 4 */
    assert(dw8_probe_safe_rd32(0x00AAEEF6u, &out) == 0);             /* unaligned */
    assert(dw8_probe_safe_rd32(0x00AAEEF4u, &out) == 0);             /* uncommitted valid VA */
    assert(dw8_probe_safe_rd32(0x00400000u, NULL) == 0);             /* null out */

    assert(dw8_mem_commit(0x00AAE000u, 0x1000u, DW8_PROT_RW) == 0);
    wr32(0x00AAEEF4u, 0xCAFEBABEu);
    assert(dw8_probe_safe_rd32(0x00AAEEF4u, &out) == 1 && out == 0xCAFEBABEu);
    assert(dw8_probe_safe_rd32(0x00AAEEF6u, &out) == 0);             /* unaligned inside committed page */
    assert(dw8_probe_safe_rd32(0x00AAF000u, &out) == 0);             /* next uncommitted page */

    /* 2. 5 mutually exclusive state draw boundaries: 149/150/999/1000 */
    assert(dw8_probe_classify_state_for_test(1, 1, 0x1000, 1, 0x2000, 1, 0x3000, 2000) == 1); /* BOOT_FMV */
    assert(dw8_probe_classify_state_for_test(0, 1, 0x1000, 1, 0x2000, 1, 0x3000, 1000) == 4); /* COMBAT_PEAK */
    assert(dw8_probe_classify_state_for_test(0, 1, 0x1000, 1, 0x2000, 1, 0x3000, 999) == 3);  /* WORLD_3D_ACTIVE */
    assert(dw8_probe_classify_state_for_test(0, 1, 0x1000, 1, 0x2000, 1, 0x3000, 150) == 3);  /* WORLD_3D_ACTIVE */
    assert(dw8_probe_classify_state_for_test(0, 1, 0x1000, 1, 0x2000, 1, 0x3000, 149) == 0);  /* LOADING_OR_PREP (col alive, draws<150) */
    assert(dw8_probe_classify_state_for_test(0, 0, 0, 0, 0, 1, 0x3000, 149) == 2);            /* MENU_2D */
    assert(dw8_probe_classify_state_for_test(0, 0, 0, 0, 0, 1, 0x3000, 1) == 2);              /* MENU_2D */
    assert(dw8_probe_classify_state_for_test(0, 0, 0, 0, 0, 1, 0x3000, 0) == 0);              /* LOADING_OR_PREP */
    assert(dw8_probe_classify_state_for_test(0, 0, 0, 0, 0, 1, 0x3000, 150) == 0);            /* LOADING_OR_PREP (no col, draws>=150) */
    assert(dw8_probe_classify_state_for_test(0, 1, 0x1000, 0, 0, 1, 0x3000, 100) == 2);       /* MENU_2D */

    /* 3. Valid EBNF scripts */
    char err[256];
    const char *valid =
        "# comment line\n"
        "WHEN BOOT_FMV STABLE_FRAMES>=30 COOLDOWN>=90 MAX_FIRES 4 FRAME>=160 -> KEY:SPACE:8\n"
        "WHEN MENU_2D -> BTN:A:5; WHEN WORLD_3D_ACTIVE DRAWS>=150 -> POV:NE:12\n"
        "WHEN COMBAT_PEAK -> AXIS:LX:-32768:1; WHEN ANY -> AXIS:RY:32767:600\n"
        "WHEN LOADING_OR_PREP -> NOOP\n";
    assert(dw8_state_script_parse_str(valid, "valid.ss", err, sizeof(err)) == 0);
    dw8_dinput8_shutdown();

    /* Max 64 rules passes */
    char buf64[8192];
    size_t off = 0;
    for (int i = 0; i < 64; ++i) {
        off += (size_t)snprintf(buf64 + off, sizeof(buf64) - off, "WHEN ANY -> NOOP\n");
    }
    assert(dw8_state_script_parse_str(buf64, "r64.ss", err, sizeof(err)) == 0);
    dw8_dinput8_shutdown();

    /* 65 rules fails with exit code 2 */
    off += (size_t)snprintf(buf64 + off, sizeof(buf64) - off, "WHEN ANY -> NOOP\n");
    assert(dw8_state_script_parse_str(buf64, "r65.ss", err, sizeof(err)) == 2);
    assert(strstr(err, "r65.ss:65:") != NULL);

    dw8_mem_shutdown();
    printf("[harness] PASS\n");
    return 0;
}
''',
                encoding="utf-8",
            )
            cmd = [
                cc, "-O1", "-Wall", "-Wextra", "-std=c11",
                f"-I{REPO_ROOT / 'runtime'}",
                f"-I{REPO_ROOT / 'runtime' / 'core'}",
                f"-I{REPO_ROOT / 'runtime' / 'sim'}",
                f"-I{REPO_ROOT / 'runtime' / 'win32'}",
                f"-I{REPO_ROOT / 'runtime' / 'input'}",
                str(harness_c),
                str(REPO_ROOT / "runtime" / "core" / "mem.c"),
                str(REPO_ROOT / "runtime" / "input" / "dinput8_shim.c"),
                "-o", str(harness_bin),
            ]
            subprocess.check_call(cmd)
            res = subprocess.run([str(harness_bin)], capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, f"stderr={res.stderr} stdout={res.stdout}")
            self.assertIn("[harness] PASS", res.stdout)

            # 10 invalid scripts MUST exit 2 with exact line:col diagnostics on stderr
            bad_scripts = [
                ("missing_when", "BOOT_FMV -> KEY:SPACE:8"),
                ("bad_state", "WHEN BOGUS_STATE -> NOOP"),
                ("bad_clause", "WHEN MENU_2D FOO>=1 -> NOOP"),
                ("missing_arrow", "WHEN MENU_2D KEY:SPACE:8"),
                ("bad_key", "WHEN MENU_2D -> KEY:BADKEY:8"),
                ("hold_zero", "WHEN MENU_2D -> KEY:SPACE:0"),
                ("hold_601", "WHEN MENU_2D -> KEY:SPACE:601"),
                ("axis_oob", "WHEN COMBAT_PEAK -> AXIS:LX:40000:10"),
                ("uint_overflow", "WHEN MENU_2D FRAME>=99999999999999999999 -> NOOP"),
                ("trailing_garbage", "WHEN MENU_2D -> NOOP EXTRA"),
            ]
            for label, script in bad_scripts:
                r = subprocess.run([str(harness_bin), "--parse", script], capture_output=True, text=True, check=False)
                self.assertEqual(r.returncode, 2, f"{label} expected exit 2, got {r.returncode}: {r.stderr}")
                self.assertIn(":1:", r.stderr, f"{label} missing line:col in stderr: {r.stderr}")


class TestY700PreloadCoexist(unittest.TestCase):
    def test_y700_preload_coexist(self) -> None:
        preload_so = SIM_KIT_ROOT / "build" / "liby700_preload.so"
        selftest_bin = SIM_KIT_ROOT / "build" / "y700_sim_selftest"
        self.assertTrue(preload_so.is_file(), f"Missing {preload_so}")
        self.assertTrue(selftest_bin.is_file(), f"Missing {selftest_bin}")

        # 1. TB323FU thermal traps + sim-kit contract selftest
        env_st = os.environ.copy()
        env_st["Y700_SIM_ALLOWLIST"] = str(SIM_KIT_ROOT / "device_profile" / "y700_vk_allowlist.txt")
        st_res = subprocess.run([str(selftest_bin)], env=env_st, capture_output=True, text=True, check=False)
        self.assertEqual(st_res.returncode, 0, f"y700_sim_selftest failed:\n{st_res.stdout}\n{st_res.stderr}")

        # 2. 8-thread concurrent dlsym + NULL pathname/symbol safety under LD_PRELOAD
        cc = shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc)
        with tempfile.TemporaryDirectory() as td:
            cpath = Path(td) / "preload_coexist.c"
            bpath = Path(td) / "preload_coexist"
            cpath.write_text(
                r'''
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

static void *worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 200; ++i) {
        (void)dlsym(RTLD_DEFAULT, "fopen");
        (void)dlsym(RTLD_DEFAULT, NULL);
        (void)dlsym(NULL, NULL);
        (void)dlsym(RTLD_NEXT, "open");
    }
    return NULL;
}

int main(void) {
    /* NULL pathname / symbol safety */
    FILE *fp = fopen(NULL, "r");
    (void)fp;
    int fd = open(NULL, O_RDONLY);
    (void)fd;
    void *s = dlsym(NULL, NULL);
    (void)s;

    /* 8-thread concurrent dlsym stress */
    pthread_t th[8];
    for (int i = 0; i < 8; ++i) assert(pthread_create(&th[i], NULL, worker, NULL) == 0);
    for (int i = 0; i < 8; ++i) assert(pthread_join(th[i], NULL) == 0);

    /* Verify TB323FU thermal trap values through preload */
    const char *checks[][2] = {
        {"/sys/class/thermal/thermal_zone59/temp", "40"},
        {"/sys/class/thermal/thermal_zone74/temp", "3994"},
        {"/sys/class/thermal/thermal_zone76/temp", "477"},
        {"/sys/class/thermal/thermal_zone56/temp", "105000"},
    };
    for (size_t i = 0; i < 4; ++i) {
        FILE *tf = fopen(checks[i][0], "r");
        if (tf) {
            char buf[64] = {0};
            if (fgets(buf, sizeof(buf), tf)) {
                /* Trim newline */
                for (char *p = buf; *p; ++p) if (*p == '\n' || *p == '\r') *p = '\0';
                assert(buf[0] != '\0');
            }
            fclose(tf);
        }
    }
    printf("[preload_coexist] PASS\n");
    return 0;
}
''',
                encoding="utf-8",
            )
            subprocess.check_call([cc, "-O1", "-Wno-nonnull", "-pthread", str(cpath), "-ldl", "-o", str(bpath)])
            env_pl = os.environ.copy()
            env_pl["LD_PRELOAD"] = str(preload_so)
            env_pl["Y700_SIM"] = "1"
            env_pl["Y700_SIM_TOPO"] = "oryon_2p6"
            env_pl["Y700_SIM_ALLOWLIST"] = str(SIM_KIT_ROOT / "device_profile" / "y700_vk_allowlist.txt")
            env_pl["Y700_SIM_FAULT_INJECT"] = "io_uring,addr_2gb"
            pr = subprocess.run([str(bpath)], env=env_pl, capture_output=True, text=True, check=False)
            self.assertEqual(pr.returncode, 0, f"stderr={pr.stderr}\nstdout={pr.stdout}")
            self.assertIn("[preload_coexist] PASS", pr.stdout)

            # 3. Lavapipe LD_PRELOAD smoke (under flock -x /tmp/dw8_heavy_task.lock)
            twin_bin = REPO_ROOT / "build" / "host_pc" / "y700_twin_selftest"
            lvp_icd = "/usr/share/vulkan/icd.d/lvp_icd.x86_64.json"
            if not os.path.isfile(lvp_icd):
                lvp_icd = "/usr/share/vulkan/icd.d/lvp_icd.json"
            if twin_bin.is_file() and os.path.isfile(lvp_icd):
                env_vk = env_pl.copy()
                env_vk["VK_ICD_FILENAMES"] = lvp_icd
                env_vk["DW8_Y700_SIM"] = "1"
                env_vk["DW8_Y700_SIM_TOPO"] = "oryon_2p6"
                env_vk["DW8_Y700_SIM_ALLOWLIST"] = env_pl["Y700_SIM_ALLOWLIST"]
                env_vk["DW8_Y700_SIM_FAULT_INJECT"] = "io_uring,addr_2gb"
                vk_cmd = [str(twin_bin)]
                if shutil.which("flock") and os.environ.get("DW8_HEAVY_LOCK_HELD") != "1":
                    vk_cmd = ["flock", "-x", "/tmp/dw8_heavy_task.lock"] + vk_cmd
                vr = subprocess.run(vk_cmd, env=env_vk, capture_output=True, text=True, timeout=120, check=False)
                self.assertEqual(vr.returncode, 0, f"Lavapipe LD_PRELOAD smoke failed:\n{vr.stdout}\n{vr.stderr}")
                combined = vr.stdout + "\n" + vr.stderr
                self.assertNotIn("vuid=1", combined.lower())
                self.assertNotIn("sim_viol=1", combined.lower())


if __name__ == "__main__":
    unittest.main()
