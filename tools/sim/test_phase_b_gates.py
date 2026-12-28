#!/usr/bin/env python3
"""
tools/sim/test_phase_b_gates.py

Double-blind D-08 unit test suite for Phase B M2.0 gate infrastructure:
  - Fault Injection (100% caught -> FAIL)
  - Positive Control (0 false positives -> PASS)
for every M2.0 gate in `tools/sim/run_phase_b_all_gates.py`.
"""

from __future__ import annotations

import json
import re
import shutil
import struct
import tempfile
import unittest
from pathlib import Path
import sys

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import run_phase_b_all_gates as pb  # noqa: E402


def _copy_if_exists(src: Path, dst: Path) -> None:
    if src.is_file():
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)


def _stage_source_table_fixture(root: Path) -> None:
    """Copy real source-table registries and touch placeholder source files."""
    files = [
        "CMakeLists.txt",
        "cmake/m1_sources.cmake",
        "cmake/m2_sources.cmake",
        "cmake/m3_sources.cmake",
        "cmake/m4_sources.cmake",
        "host_pc/build_host.sh",
        "host_pc/modules.d/m1.sh",
        "host_pc/modules.d/m2.sh",
        "host_pc/modules.d/m3.sh",
        "host_pc/modules.d/m4.sh",
        "tools/android/build_apk.sh",
    ]
    for rel in files:
        _copy_if_exists(REPO_ROOT / rel, root / rel)
    # Create empty placeholder files for every source referenced by real registries
    cm_srcs, _ = pb._extract_cmake_sources(
        (root / "CMakeLists.txt").read_text(encoding="utf-8"),
        {"DW8_RUNTIME_C_SOURCES", "DW8_RUNTIME_CXX_SOURCES", "DW8_DEBUG_C_SOURCES"},
    )
    for m_idx in (1, 2, 3, 4):
        ms, _ = pb._extract_cmake_sources(
            (root / "cmake" / f"m{m_idx}_sources.cmake").read_text(encoding="utf-8"),
            {"DW8_MOD_RUNTIME_SOURCES"},
        )
        cm_srcs.extend(ms)
    pgo_srcs, _ = pb._extract_bash_array_sources(
        (root / "tools" / "android" / "build_apk.sh").read_text(encoding="utf-8"),
        {"PGO_C_SRCS", "PGO_NO_X28_C_SRCS", "PGO_CXX_SRCS"},
    )
    for rel in set(cm_srcs) | set(pgo_srcs):
        p = root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text("/* stub */\n", encoding="utf-8")


def _stage_kotlin_fixture(root: Path) -> None:
    _copy_if_exists(REPO_ROOT / "tools" / "android" / "run_kotlin_jvm_tests.sh", root / "tools" / "android" / "run_kotlin_jvm_tests.sh")
    src_dir = REPO_ROOT / "android" / "app" / "src" / "main" / "java" / "com" / "dw8recomp"
    dst_src = root / "android" / "app" / "src" / "main" / "java" / "com" / "dw8recomp"
    dst_src.mkdir(parents=True, exist_ok=True)
    for p in src_dir.glob("*.kt"):
        shutil.copy2(p, dst_src / p.name)
    test_dir = REPO_ROOT / "tests" / "kotlin"
    dst_test = root / "tests" / "kotlin"
    dst_test.mkdir(parents=True, exist_ok=True)
    for p in test_dir.glob("*.kt"):
        shutil.copy2(p, dst_test / p.name)


def _valid_phase_a_verdict(passed: int = 32, total: int = 32, overall_pass: bool = True, mode: str = "full") -> dict:
    checks = []
    for i in range(total):
        ok = i < passed
        checks.append({
            "milestone": "M1.0",
            "name": f"chk_{i}",
            "status": "PASS" if ok else "FAIL",
            "rc": 0 if ok else 1,
            "detail": "",
        })
    return {
        "schema_version": "dw8-phase-a-gate-verdict/v1",
        "timestamp_utc": "2026-12-27T00:00:00Z",
        "mode": mode,
        "overall_pass": overall_pass,
        "milestones": {"M1.0": "PASS" if overall_pass else "FAIL"},
        "blocking_reasons": [] if overall_pass else ["M1.0:chk_fail"],
        "nav_warnings": [],
        "power_warnings": [],
        "checks": checks,
    }


def _valid_perf_baseline() -> dict:
    return {
        "schema": "dw8-phase-b-perf-baseline/v1",
        "baseline_tag": "y700-phase-b-base",
        "git_commit": "a269d22",
        "source_verdict": "build/host_pc/y700_matrix_out/phase_a_gate_verdict.json",
        "source_matrix_summary": "build/host_pc/y700_matrix_out/matrix_summary.json",
        "s3_reference": {
            "prod_cpu_ms": 40.0,
            "enc_cpu_ms": 17.75,
            "prod_plus_enc_cpu_ms": 57.75,
            "active_draws": 1800,
            "peak_draws": 2340,
            "pred_y700_gpu_ms": 12.96,
            "pred_y700_watts": 8.60,
            "p99_ms": 14.96,
            "rss_mb": 2048.0,
            "vuid_errors": 0,
            "sim_violations": 0,
        },
        "matrix_budget": {"overall_pass": True},
        "scenarios": {
            "fast_track": [{"id": "S9_LavapipeVVL_StrictAudit"}],
            "wave1": [{"id": "S3_XLCombat_VCOMP4"}],
            "wave2": [{"id": "S3_XLCombat_VCOMP4"}],
        },
        "regression_limits": {
            "prod_plus_enc_cpu_max_pct": 3.0,
            "pred_y700_gpu_ms_max_pct": 2.0,
            "pred_y700_watts_max_pct": 2.0,
            "battery_drs2_max_watts": 7.0,
            "max_p99_ms": 17.5,
            "wave2_min_peak_ratio": 0.70,
        },
        "d13_drs2_target": {"watts_estimate": 6.73, "resolution": "2280x1428"},
    }


def _valid_build_time_baseline() -> dict:
    return {
        "schema": "dw8-phase-b-build-time-baseline/v1",
        "baseline_tag": "y700-phase-b-base",
        "git_commit": "a269d22",
        "timestamp_utc": "2026-12-27T13:20:00Z",
        "environment": {
            "compiler": "clang 18.1.3",
            "opt_level": "-O2",
            "std": "c11",
            "jobs": 8,
            "arch": "x86_64",
            "ar_bin": "ar",
            "isolated_build_dir": "/tmp/dw8_b0_build_baseline",
        },
        "chunks": {
            "tu_count": 1000,
            "chunk_file_count": 1000,
            "total_tu_bytes": 169000000,
            "max_tu_bytes": 22124953,
            "max_tu_file": "dw8_chunk_000.c",
            "min_tu_bytes": 512,
            "decls_header_bytes": 8900000,
        },
        "timings_ms": {
            "compile_ms": 100000,
            "link_ms": 5000,
            "total_ms": 105000,
            "link_share_pct": 4.76,
        },
        "archive": {
            "size_bytes": 123456789,
            "object_count": 1000,
        },
        "targets": {
            "min_speedup_x": 2.0,
            "max_link_share_pct_before_thinlto_cache": 70.0,
            "max_tu_bytes_target": 3145728,
        },
    }


class TestThreeWaySourceTableGuard(unittest.TestCase):
    def test_real_repo_passes(self) -> None:
        res = pb.check_three_way_source_table(REPO_ROOT)
        self.assertEqual(res["status"], "PASS", res["detail"])
        self.assertEqual(res["scope_tier"], "core")

    def test_drop_file_from_m1_sh_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_source_table_fixture(root)
            m1_sh = root / "host_pc" / "modules.d" / "m1.sh"
            txt = m1_sh.read_text(encoding="utf-8").replace('"runtime/win32/save_backup.c"\n', "")
            m1_sh.write_text(txt, encoding="utf-8")
            res = pb.check_three_way_source_table(root)
            self.assertEqual(res["status"], "FAIL")
            self.assertIn("save_backup.c", res["detail"])

    def test_drop_file_from_pgo_cxx_srcs_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_source_table_fixture(root)
            apk_sh = root / "tools" / "android" / "build_apk.sh"
            txt = apk_sh.read_text(encoding="utf-8").replace('"tools/shader_lift/sm3_ir.cpp"\n', "")
            apk_sh.write_text(txt, encoding="utf-8")
            res = pb.check_three_way_source_table(root)
            self.assertEqual(res["status"], "FAIL")
            self.assertIn("sm3_ir.cpp", res["detail"])

    def test_add_unsynced_file_to_cmake_m2_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_source_table_fixture(root)
            new_src = root / "runtime" / "d3d9_bridge" / "d3d9_mock_sync_probe.c"
            new_src.parent.mkdir(parents=True, exist_ok=True)
            new_src.write_text("/* stub */\n", encoding="utf-8")
            m2_cm = root / "cmake" / "m2_sources.cmake"
            m2_cm.write_text(
                m2_cm.read_text(encoding="utf-8")
                + '\nlist(APPEND DW8_MOD_RUNTIME_SOURCES "${DW8_REPO_ROOT}/runtime/d3d9_bridge/d3d9_mock_sync_probe.c")\n',
                encoding="utf-8",
            )
            res = pb.check_three_way_source_table(root)
            self.assertEqual(res["status"], "FAIL")
            self.assertIn("d3d9_mock_sync_probe.c", res["detail"])

    def test_add_synced_file_across_all_three_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_source_table_fixture(root)
            rel = "runtime/d3d9_bridge/d3d9_mock_sync_probe.c"
            new_src = root / rel
            new_src.parent.mkdir(parents=True, exist_ok=True)
            new_src.write_text("/* stub */\n", encoding="utf-8")
            m2_cm = root / "cmake" / "m2_sources.cmake"
            m2_cm.write_text(
                m2_cm.read_text(encoding="utf-8")
                + f'\nlist(APPEND DW8_MOD_RUNTIME_SOURCES "${{DW8_REPO_ROOT}}/{rel}")\n',
                encoding="utf-8",
            )
            m2_sh = root / "host_pc" / "modules.d" / "m2.sh"
            m2_sh.write_text(
                m2_sh.read_text(encoding="utf-8")
                + f'\nMOD_C_SOURCES+=(\n    "{rel}"\n)\n',
                encoding="utf-8",
            )
            apk_sh = root / "tools" / "android" / "build_apk.sh"
            apk_sh.write_text(
                apk_sh.read_text(encoding="utf-8").replace(
                    '"runtime/d3d9_bridge/d3d9_ctab.c"',
                    f'"runtime/d3d9_bridge/d3d9_ctab.c"\n        "{rel}"',
                    1,
                ),
                encoding="utf-8",
            )
            res = pb.check_three_way_source_table(root)
            self.assertEqual(res["status"], "PASS", res["detail"])

    def test_synced_but_missing_on_disk_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_source_table_fixture(root)
            (root / "runtime" / "win32" / "save_backup.c").unlink()
            res = pb.check_three_way_source_table(root)
            self.assertEqual(res["status"], "FAIL")
            self.assertIn("missing on disk", res["detail"])


class TestKotlinSrcFilesGuard(unittest.TestCase):
    def test_real_repo_passes(self) -> None:
        res = pb.check_kotlin_jvm_src_files(REPO_ROOT)
        self.assertEqual(res["status"], "PASS", res["detail"])
        self.assertEqual(res["scope_tier"], "core")

    def test_imported_pure_kt_omitted_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_kotlin_fixture(root)
            (root / "android" / "app" / "src" / "main" / "java" / "com" / "dw8recomp" / "DummyUnregisteredPolicy.kt").write_text(
                "package com.dw8recomp\nobject DummyUnregisteredPolicy { fun pick(): Int = 1 }\n",
                encoding="utf-8",
            )
            (root / "tests" / "kotlin" / "DummyUnregisteredPolicyJvmTests.kt").write_text(
                "package com.dw8recomp.tests\nimport com.dw8recomp.DummyUnregisteredPolicy\nfun main() { DummyUnregisteredPolicy.pick() }\n",
                encoding="utf-8",
            )
            res = pb.check_kotlin_jvm_src_files(root)
            self.assertEqual(res["status"], "FAIL")
            self.assertIn("DummyUnregisteredPolicy.kt", res["detail"])

    def test_imported_pure_kt_included_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_kotlin_fixture(root)
            (root / "android" / "app" / "src" / "main" / "java" / "com" / "dw8recomp" / "DisplayModePolicy.kt").write_text(
                "package com.dw8recomp\nobject DisplayModePolicy { fun pick(): Int = 1 }\n",
                encoding="utf-8",
            )
            (root / "tests" / "kotlin" / "DisplayModePolicyJvmTests.kt").write_text(
                "package com.dw8recomp.tests\nimport com.dw8recomp.DisplayModePolicy\nfun main() { DisplayModePolicy.pick() }\n",
                encoding="utf-8",
            )
            sh = root / "tools" / "android" / "run_kotlin_jvm_tests.sh"
            sh.write_text(
                sh.read_text(encoding="utf-8").replace(
                    '"${SRC_DIR}/DiagnosticsExporter.kt"',
                    '"${SRC_DIR}/DiagnosticsExporter.kt" \\\n    "${SRC_DIR}/DisplayModePolicy.kt"',
                    1,
                ),
                encoding="utf-8",
            )
            res = pb.check_kotlin_jvm_src_files(root)
            self.assertEqual(res["status"], "PASS", res["detail"])

    def test_same_package_reference_omitted_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_kotlin_fixture(root)
            (root / "android" / "app" / "src" / "main" / "java" / "com" / "dw8recomp" / "UnregisteredPolicy.kt").write_text(
                "package com.dw8recomp\nclass UnregisteredPolicy\n",
                encoding="utf-8",
            )
            (root / "tests" / "kotlin" / "UnregisteredPolicyJvmTests.kt").write_text(
                "package com.dw8recomp\nfun main() { val p = UnregisteredPolicy() }\n",
                encoding="utf-8",
            )
            res = pb.check_kotlin_jvm_src_files(root)
            self.assertEqual(res["status"], "FAIL")
            self.assertIn("UnregisteredPolicy.kt", res["detail"])

    def test_listed_missing_kt_file_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_kotlin_fixture(root)
            sh = root / "tools" / "android" / "run_kotlin_jvm_tests.sh"
            sh.write_text(
                sh.read_text(encoding="utf-8").replace(
                    '"${SRC_DIR}/DiagnosticsExporter.kt"',
                    '"${SRC_DIR}/DiagnosticsExporter.kt" \\\n    "${SRC_DIR}/NonExistentPolicy.kt"',
                    1,
                ),
                encoding="utf-8",
            )
            res = pb.check_kotlin_jvm_src_files(root)
            self.assertEqual(res["status"], "FAIL")
            self.assertIn("NonExistentPolicy.kt", res["detail"])


class TestPhaseAPrerequisiteGuard(unittest.TestCase):
    def test_real_repo_phase_a_verdict_passes(self) -> None:
        vp = REPO_ROOT / "build" / "host_pc" / "y700_matrix_out" / "phase_a_gate_verdict.json"
        if not vp.is_file():
            self.skipTest("real phase_a_gate_verdict.json not present")
        res = pb.check_phase_a_prerequisite(vp)
        self.assertEqual(res["status"], "PASS", res["detail"])

    def test_mutations_and_positive_control(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            vp = Path(td) / "phase_a_gate_verdict.json"
            # Missing
            self.assertEqual(pb.check_phase_a_prerequisite(vp)["status"], "FAIL")
            # overall_pass False
            vp.write_text(json.dumps(_valid_phase_a_verdict(overall_pass=False)), encoding="utf-8")
            self.assertEqual(pb.check_phase_a_prerequisite(vp)["status"], "FAIL")
            # 31/32
            vp.write_text(json.dumps(_valid_phase_a_verdict(passed=31, total=32, overall_pass=True)), encoding="utf-8")
            self.assertEqual(pb.check_phase_a_prerequisite(vp)["status"], "FAIL")
            # sim-only mode rejected
            vp.write_text(json.dumps(_valid_phase_a_verdict(mode="sim-only")), encoding="utf-8")
            self.assertEqual(pb.check_phase_a_prerequisite(vp)["status"], "FAIL")
            # Valid 32/32 full PASS
            vp.write_text(json.dumps(_valid_phase_a_verdict()), encoding="utf-8")
            self.assertEqual(pb.check_phase_a_prerequisite(vp)["status"], "PASS")


class TestVvlAlignmentGuard(unittest.TestCase):
    def _write_aligned_pair(self, root: Path) -> None:
        sim_dir = root / "tools" / "sim"
        sim_dir.mkdir(parents=True, exist_ok=True)
        (sim_dir / "run_y700_calibrated_sim.sh").write_text(
            'VVL_SIM_KIT_PROFILE_ID="S7_LavapipeVVL_StrictAudit"\n'
            'VVL_MATRIX_SCENARIO_ID="S9_LavapipeVVL_StrictAudit"\n'
            'case "${MODE}" in\n'
            '    vvl)\n'
            '        python3 runner.py --scenes "${VVL_SIM_KIT_PROFILE_ID}"\n'
            '        ;;\n'
            'esac\n',
            encoding="utf-8",
        )
        (sim_dir / "run_y700_parallel_matrix.py").write_text(
            'VVL_SIM_KIT_PROFILE_ID = "S7_LavapipeVVL_StrictAudit"\n'
            'VVL_MATRIX_SCENARIO_ID = "S9_LavapipeVVL_StrictAudit"\n'
            'vvl_scenario_mapping = {\n'
            '    "sim_kit_profile_id": VVL_SIM_KIT_PROFILE_ID,\n'
            '    "matrix_scenario_id": VVL_MATRIX_SCENARIO_ID,\n'
            '}\n',
            encoding="utf-8",
        )

    def test_aligned_and_broken_mappings(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._write_aligned_pair(root)
            sum_p = root / "matrix_summary.json"
            sum_p.write_text(
                json.dumps({
                    "vvl_scenario_mapping": {
                        "sim_kit_profile_id": "S7_LavapipeVVL_StrictAudit",
                        "matrix_scenario_id": "S9_LavapipeVVL_StrictAudit",
                    },
                    "fast_track": [{
                        "id": "S9_LavapipeVVL_StrictAudit",
                        "status": "PASS",
                        "parsed": {"max_vuid": 0},
                    }],
                }),
                encoding="utf-8",
            )
            # Positive control
            self.assertEqual(pb.check_vvl_s7_s9_alignment(root, vvl_summary_path=sum_p)["status"], "PASS")

            # Fault: non-zero VUID
            sum_p.write_text(
                json.dumps({
                    "fast_track": [{
                        "id": "S9_LavapipeVVL_StrictAudit",
                        "status": "PASS",
                        "parsed": {"max_vuid": 2},
                    }],
                }),
                encoding="utf-8",
            )
            self.assertEqual(pb.check_vvl_s7_s9_alignment(root, vvl_summary_path=sum_p)["status"], "FAIL")

            # Fault: break shell profile ID
            sh = root / "tools" / "sim" / "run_y700_calibrated_sim.sh"
            sh.write_text(sh.read_text(encoding="utf-8").replace("S7_LavapipeVVL_StrictAudit", "S99_BROKEN", 1), encoding="utf-8")
            self.assertEqual(pb.check_vvl_s7_s9_alignment(root)["status"], "FAIL")

            # Fault: break Python matrix ID
            self._write_aligned_pair(root)
            py = root / "tools" / "sim" / "run_y700_parallel_matrix.py"
            py.write_text(py.read_text(encoding="utf-8").replace("S9_LavapipeVVL_StrictAudit", "S8_MISMATCH", 1), encoding="utf-8")
            self.assertEqual(pb.check_vvl_s7_s9_alignment(root)["status"], "FAIL")


class TestCanonicalDataPathGuard(unittest.TestCase):
    def test_canonical_vs_legacy_dw8(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            acc = root / "tests" / "acceptance" / "run_acceptance.sh"
            acc.parent.mkdir(parents=True, exist_ok=True)
            # Fault: legacy DW8_RP6_Test/DW8
            acc.write_text('GAME_DIR="${DW8_GAME_DIR:-/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_RP6_Test/DW8}"\n', encoding="utf-8")
            self.assertEqual(pb.check_canonical_data_path(root)["status"], "FAIL")
            # Positive control: DW8_Canonical
            acc.write_text('GAME_DIR="${DW8_GAME_DIR:-${HOME}/workspace/DW8_Canonical}"\n', encoding="utf-8")
            self.assertEqual(pb.check_canonical_data_path(root)["status"], "PASS")
            # Fault: DW8_Canonical default but legacy fallback left behind
            acc.write_text(
                'GAME_DIR="${DW8_GAME_DIR:-${HOME}/workspace/DW8_Canonical}"\n'
                'if [[ ! -d "${GAME_DIR}" ]]; then GAME_DIR="/mnt/d/wushuang7/DW8_RP6_Test/DW8"; fi\n',
                encoding="utf-8",
            )
            self.assertEqual(pb.check_canonical_data_path(root)["status"], "FAIL")


class TestNoFakeExtensionAndPatchGuard(unittest.TestCase):
    def test_clean_and_injected_cases(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sim_kit = root / "y700-sim-kit"
            (root / "tools" / "sim" / "patches").mkdir(parents=True, exist_ok=True)
            (sim_kit / "src").mkdir(parents=True, exist_ok=True)
            (sim_kit / "src" / "y700_preload.c").write_text("int ok(void) { return 0; }\n", encoding="utf-8")

            # Clean baseline (including static allowlist table in y700_sim.c)
            (sim_kit / "src" / "y700_sim.c").write_text(
                'static const char *const k_builtin_allow_183[183] = {\n'
                '    "VK_GOOGLE_display_timing",\n'
                '};\n',
                encoding="utf-8",
            )
            self.assertEqual(pb.check_no_fake_extension_and_sim_kit_patch(root, sim_kit=sim_kit)["status"], "PASS")

            # Fault: VK_GOOGLE_display_timing AFTER closing }; of allowlist -> MUST FAIL
            (sim_kit / "src" / "y700_sim.c").write_text(
                'static const char *const k_builtin_allow_183[183] = {\n'
                '    "VK_KHR_maintenance5",\n'
                '};\n'
                'const char *injected = "VK_GOOGLE_display_timing";\n',
                encoding="utf-8",
            )
            self.assertEqual(pb.check_no_fake_extension_and_sim_kit_patch(root, sim_kit=sim_kit)["status"], "FAIL")

            # Fault: inject vkGetPastPresentationTimingGOOGLE inside y700_sim.c -> STILL caught
            (sim_kit / "src" / "y700_sim.c").write_text(
                'int vkGetPastPresentationTimingGOOGLE(void) { return 0; }\n',
                encoding="utf-8",
            )
            self.assertEqual(pb.check_no_fake_extension_and_sim_kit_patch(root, sim_kit=sim_kit)["status"], "FAIL")
            (sim_kit / "src" / "y700_sim.c").unlink()

            # Inject VK_GOOGLE_display_timing fake into preload
            (sim_kit / "src" / "y700_preload.c").write_text(
                'const char *fake_ext = "VK_GOOGLE_display_timing";\n',
                encoding="utf-8",
            )
            res = pb.check_no_fake_extension_and_sim_kit_patch(root, sim_kit=sim_kit)
            self.assertEqual(res["status"], "FAIL")
            self.assertIn("VK_GOOGLE_display_timing", res["detail"])

            # Restore clean preload and inject into tools/sim/
            (sim_kit / "src" / "y700_preload.c").write_text("int ok(void) { return 0; }\n", encoding="utf-8")
            (root / "tools" / "sim" / "fake_hook.c").write_text("void vkGetPastPresentationTimingGOOGLE(void) {}\n", encoding="utf-8")
            res2 = pb.check_no_fake_extension_and_sim_kit_patch(root, sim_kit=sim_kit)
            self.assertEqual(res2["status"], "FAIL")
            self.assertIn("vkGetPastPresentationTimingGOOGLE", res2["detail"])
            (root / "tools" / "sim" / "fake_hook.c").unlink()

            # Overlapping vs non-overlapping Phase B patch against real Phase A patch
            real_patch_a = REPO_ROOT / "tools" / "sim" / "patches" / "y700_sim_kit_phase_a.patch"
            shutil.copy2(real_patch_a, root / "tools" / "sim" / "patches" / "y700_sim_kit_phase_a.patch")
            pb_overlap = root / "overlap.patch"
            pb_overlap.write_text(
                "--- a/src/y700_preload.c\n"
                "+++ b/src/y700_preload.c\n"
                "@@ -1090,4 +1090,5 @@\n"
                " line\n",
                encoding="utf-8",
            )
            res3 = pb.check_no_fake_extension_and_sim_kit_patch(root, sim_kit=None, phase_b_patch=pb_overlap)
            self.assertEqual(res3["status"], "FAIL")
            self.assertIn("overlaps", res3["detail"])

            pb_clean = root / "clean.patch"
            pb_clean.write_text(
                "--- a/src/y700_preload.c\n"
                "+++ b/src/y700_preload.c\n"
                "@@ -50,2 +50,3 @@\n"
                " line\n",
                encoding="utf-8",
            )
            res4 = pb.check_no_fake_extension_and_sim_kit_patch(root, sim_kit=None, phase_b_patch=pb_clean)
            self.assertEqual(res4["status"], "PASS", res4["detail"])


class TestBaselineFixturesGuard(unittest.TestCase):
    def test_valid_and_corrupted_fixtures(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            fx = root / "tests" / "fixtures"
            fx.mkdir(parents=True, exist_ok=True)
            perf_f = fx / "phase_b_perf_baseline.json"
            build_f = fx / "phase_b_build_time_baseline.json"

            perf_f.write_text(json.dumps(_valid_perf_baseline()), encoding="utf-8")
            build_f.write_text(json.dumps(_valid_build_time_baseline()), encoding="utf-8")
            self.assertEqual(pb.check_phase_b_baseline_fixtures(root)["status"], "PASS")

            # Fault: battery_drs2_max_watts > 7.0
            bad_perf = _valid_perf_baseline()
            bad_perf["regression_limits"]["battery_drs2_max_watts"] = 8.5
            perf_f.write_text(json.dumps(bad_perf), encoding="utf-8")
            self.assertEqual(pb.check_phase_b_baseline_fixtures(root)["status"], "FAIL")

            # Fault: vuid_errors != 0
            bad_perf2 = _valid_perf_baseline()
            bad_perf2["s3_reference"]["vuid_errors"] = 1
            perf_f.write_text(json.dumps(bad_perf2), encoding="utf-8")
            self.assertEqual(pb.check_phase_b_baseline_fixtures(root)["status"], "FAIL")

            # Restore perf, corrupt build_time
            perf_f.write_text(json.dumps(_valid_perf_baseline()), encoding="utf-8")
            bad_build = _valid_build_time_baseline()
            del bad_build["timings_ms"]["compile_ms"]
            build_f.write_text(json.dumps(bad_build), encoding="utf-8")
            self.assertEqual(pb.check_phase_b_baseline_fixtures(root)["status"], "FAIL")

            bad_build2 = _valid_build_time_baseline()
            bad_build2["targets"]["min_speedup_x"] = 1.2
            build_f.write_text(json.dumps(bad_build2), encoding="utf-8")
            self.assertEqual(pb.check_phase_b_baseline_fixtures(root)["status"], "FAIL")


class TestM21GatesDoubleBlind(unittest.TestCase):
    def _write_mock_chunks(self, chunks_dir: Path, num_chunks: int = 3, mutate_fn: bool = False) -> None:
        chunks_dir.mkdir(parents=True, exist_ok=True)
        fns = [
            (
                "L_00401000",
                "void L_00401000(CPU * __restrict c)\n{\n"
                "    { uint32_t _ct = c->eax; push32(c, 0x00401005u); "
                "static dw8_ic_bimorphic_t _ic_c77 = {{0u, 0u, NULL}, {0u, 0u, NULL}}; "
                "dw8_ic2_call(c, &_ic_c77, _ct); } /* 00401000: call eax */\n"
                "    default: { static dw8_ic_bimorphic_t _ic_sw12 = {{0u, 0u, NULL}, {0u, 0u, NULL}}; "
                "dw8_ic2_call(c, &_ic_sw12, _jt); return; } /* 00401002: jmp [eax*4] */\n}\n",
            ),
            (
                "L_005158A0",
                "void L_005158A0(CPU * __restrict c)\n{\n"
                "    push32(c, 0x005158A8u); L_00515A60(c); /* 005158A3: call 0x515a60 */\n"
                "    c->esp += 4u; return; /* 005158A8: ret */\n}\n",
            ),
            (
                "L_00515A60",
                "void L_00515A60(CPU * __restrict c)\n{\n"
                f"    c->eax += {'99u' if mutate_fn else '1u'}; /* 00515A60: add eax, 1 */\n"
                "    c->esp += 4u; return; /* 00515A63: ret */\n}\n",
            ),
        ]
        if num_chunks == 1:
            body = "\n".join(b.replace("_ic_c77", "_ic_c1").replace("_ic_sw12", "_ic_sw1") for _, b in fns)
            (chunks_dir / "dw8_chunk_000.c").write_text(body, encoding="utf-8")
        else:
            for idx, (_, b) in enumerate(fns):
                (chunks_dir / f"dw8_chunk_{idx:03d}.c").write_text(b, encoding="utf-8")
        (chunks_dir / "dw8_lifted_table.c").write_text(
            '#include "cpu.h"\nconst dw8_func_entry_t g_dw8_lifted_funcs[] = {\n'
            "    { 0x00401000u, L_00401000 },\n"
            "    { 0x005158A0u, L_005158A0 },\n"
            "    { 0x00515A60u, L_00515A60 },\n};\n",
            encoding="utf-8",
        )

    def test_chunk_packing_and_speedup_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _copy_if_exists(
                REPO_ROOT / "tools" / "lift" / "dw8_opt_pass" / "cg_cluster.py",
                root / "tools" / "lift" / "dw8_opt_pass" / "cg_cluster.py",
            )
            _copy_if_exists(
                REPO_ROOT / "tools" / "lift" / "verify_chunk_equivalence.py",
                root / "tools" / "lift" / "verify_chunk_equivalence.py",
            )
            self._write_mock_chunks(root / "generated" / "chunks", num_chunks=1)
            fx = root / "tests" / "fixtures"
            fx.mkdir(parents=True, exist_ok=True)
            base = _valid_build_time_baseline()
            base["timings_ms"]["total_ms"] = 270228.61
            (fx / "phase_b_build_time_baseline.json").write_text(json.dumps(base), encoding="utf-8")

            rep_p = root / "build" / "lifted" / "m21_build_time_report.json"
            rep_p.parent.mkdir(parents=True, exist_ok=True)
            rep_p.write_text(
                json.dumps({
                    "chunks": {"tu_count": 2, "max_tu_bytes": 512},
                    "timings_ms": {"compile_ms": 40000.0, "link_ms": 500.0, "total_ms": 40500.0},
                }),
                encoding="utf-8",
            )

            # Positive control: TU count in range, max_chunk <= 3.5MB, speedup = 6.67x >= 2.0x -> PASS
            ok_res = pb.check_m21_ir_chunk_packing_and_speedup(
                root, build_report_path=rep_p, expected_funcs=3, min_tu_count=1, max_tu_count=10, max_chunk_bytes=3_500_000
            )
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            # Fault 1: TU count outside [70, 150] -> FAIL
            bad_tu = pb.check_m21_ir_chunk_packing_and_speedup(
                root, build_report_path=rep_p, expected_funcs=3, min_tu_count=70, max_tu_count=150
            )
            self.assertEqual(bad_tu["status"], "FAIL")
            self.assertIn("tu_count", bad_tu["detail"])

            # Fault 2: Single chunk exceeds max_chunk_bytes -> FAIL
            bad_sz = pb.check_m21_ir_chunk_packing_and_speedup(
                root, build_report_path=rep_p, expected_funcs=3, min_tu_count=1, max_tu_count=10, max_chunk_bytes=100
            )
            self.assertEqual(bad_sz["status"], "FAIL")
            self.assertIn("max_chunk_bytes", bad_sz["detail"])

            # Fault 3: Build speedup < 2.0x (e.g. 200,000 ms vs 270,228.61 ms = 1.35x) -> FAIL
            rep_p.write_text(
                json.dumps({
                    "chunks": {"tu_count": 2, "max_tu_bytes": 512},
                    "timings_ms": {"compile_ms": 195000.0, "link_ms": 5000.0, "total_ms": 200000.0},
                }),
                encoding="utf-8",
            )
            bad_spd = pb.check_m21_ir_chunk_packing_and_speedup(
                root, build_report_path=rep_p, expected_funcs=3, min_tu_count=1, max_tu_count=10
            )
            self.assertEqual(bad_spd["status"], "FAIL")
            self.assertIn("speedup", bad_spd["detail"])

            # Fault 4: cg_cluster.py references DIRECT_CALL_WRAPPERS in code EVEN WHEN """docstring""" exists -> FAIL
            rep_p.write_text(
                json.dumps({
                    "chunks": {"tu_count": 2, "max_tu_bytes": 512},
                    "timings_ms": {"compile_ms": 40000.0, "link_ms": 500.0, "total_ms": 40500.0},
                }),
                encoding="utf-8",
            )
            cg_p = root / "tools" / "lift" / "dw8_opt_pass" / "cg_cluster.py"
            orig_cg = cg_p.read_text(encoding="utf-8")
            cg_p.write_text(orig_cg + "\n_BAD_REF = DIRECT_CALL_WRAPPERS\n", encoding="utf-8")
            bad_doc = pb.check_m21_ir_chunk_packing_and_speedup(
                root, build_report_path=rep_p, expected_funcs=3, min_tu_count=1, max_tu_count=10
            )
            self.assertEqual(bad_doc["status"], "FAIL")
            self.assertIn("DIRECT_CALL_WRAPPERS", bad_doc["detail"])

    def test_chunk_equivalence_double_blind(self) -> None:
        vce = pb._load_vce_module(REPO_ROOT)
        self.assertIsNotNone(vce)
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _copy_if_exists(
                REPO_ROOT / "tools" / "lift" / "verify_chunk_equivalence.py",
                root / "tools" / "lift" / "verify_chunk_equivalence.py",
            )
            base_chunks = root / "base_chunks"
            self._write_mock_chunks(base_chunks, num_chunks=3, mutate_fn=False)
            snap = vce.build_snapshot(base_chunks, archive_path=None, expected_count=3)
            snap_p = root / "pre_snap.json"
            snap_p.write_text(json.dumps(snap), encoding="utf-8")

            # Positive control: repacked from 3 chunks -> 1 chunk with renumbered _ic_c / _ic_sw -> PASS
            cur_chunks = root / "generated" / "chunks"
            self._write_mock_chunks(cur_chunks, num_chunks=1, mutate_fn=False)
            res_ok = pb.check_m21_chunk_equivalence(
                root, baseline_snapshot_path=snap_p, expected_funcs=3, require_archive=False
            )
            self.assertEqual(res_ok["status"], "PASS", res_ok["detail"])

            # Fault injection: single expression changed in L_00515A60 -> 100% caught -> FAIL
            shutil.rmtree(cur_chunks)
            self._write_mock_chunks(cur_chunks, num_chunks=1, mutate_fn=True)
            res_mut = pb.check_m21_chunk_equivalence(
                root, baseline_snapshot_path=snap_p, expected_funcs=3, require_archive=False
            )
            self.assertEqual(res_mut["status"], "FAIL")
            self.assertIn("L_00515A60", res_mut["detail"])

    def test_bolt_functions_mode_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _copy_if_exists(
                REPO_ROOT / "tools" / "debug" / "symbolize_crash.py",
                root / "tools" / "debug" / "symbolize_crash.py",
            )
            chunks_dir = root / "generated" / "chunks"
            self._write_mock_chunks(chunks_dir, num_chunks=1, mutate_fn=False)

            bid = "deadbeef01234567"
            sym_dir = root / "build" / "symbols" / bid
            sym_dir.mkdir(parents=True, exist_ok=True)
            (sym_dir / "libdw8recomp.so.bolt.unstripped").write_bytes(b"\x7fELF")
            (sym_dir / "dw8_recomp.fdata").write_text("1 L_00401000 0 10\n1 L_005158A0 0 20\n", encoding="utf-8")

            # Create tiny cross-platform Python wrapper executables for mock llvm-nm and llvm-symbolizer
            mock_nm_py = root / "mock_nm.py"
            mock_nm_py.write_text(
                "import sys\n"
                "print('0000000000101000 T L_00401000')\n"
                "print('0000000000102000 T L_005158A0')\n"
                "print('0000000000103000 T L_00515A60')\n",
                encoding="utf-8",
            )
            mock_sym_py = root / "mock_sym.py"
            chunk0_str = str((chunks_dir / "dw8_chunk_000.c").resolve()).replace("\\", "/")
            mock_sym_py.write_text(
                "import sys\n"
                "addrs = [a for a in sys.argv[1:] if a.startswith('0x')]\n"
                "if not addrs:\n"
                "    addrs = [ln.strip() for ln in sys.stdin.read().splitlines() if ln.strip()]\n"
                "blocks = []\n"
                "for a in addrs:\n"
                "    fn = 'L_00401000' if '101000' in a else 'L_005158A0'\n"
                "    ln = 3 if '101000' in a else 9\n"
                f"    blocks.append(f'{{fn}}\\n{chunk0_str}:{{ln}}:5')\n"
                "print('\\n\\n'.join(blocks))\n",
                encoding="utf-8",
            )
            if sys.platform == "win32":
                nm_cmd = root / "mock_nm.cmd"
                nm_cmd.write_text(f'@"{sys.executable}" "{mock_nm_py}" %*\r\n', encoding="utf-8")
                sym_cmd = root / "mock_sym.cmd"
                sym_cmd.write_text(f'@"{sys.executable}" "{mock_sym_py}" %*\r\n', encoding="utf-8")
            else:
                nm_cmd = root / "mock_nm.sh"
                nm_cmd.write_text(f'#!/usr/bin/env bash\nexec "{sys.executable}" "{mock_nm_py}" "$@"\n', encoding="utf-8")
                nm_cmd.chmod(0o755)
                sym_cmd = root / "mock_sym.sh"
                sym_cmd.write_text(f'#!/usr/bin/env bash\nexec "{sys.executable}" "{mock_sym_py}" "$@"\n', encoding="utf-8")
                sym_cmd.chmod(0o755)

            m164b_dir = root / "build" / "android_arm64" / "qemu_test" / "m164b"
            m164b_dir.mkdir(parents=True, exist_ok=True)
            (m164b_dir / "bolt_sym.txt").write_text(
                f"dw8_dump_kind=crash\nbuild_id={bid}\n"
                "sig=11 si_code=1 si_addr=0xdead0010 si_in_guest=1\n"
                "tid=1234 thread_name=DW8_Main\nx28_is_guest_base=1\n"
                "backtrace:\n  #0 pc 0x101000\n  #1 pc 0x102000\n",
                encoding="utf-8",
            )

            # Fault 1: bolt_mode == "full" instead of "functions" -> FAIL
            (sym_dir / "meta.json").write_text(
                json.dumps({"build_id": bid, "bolt_enabled": True, "bolt_mode": "full"}),
                encoding="utf-8",
            )
            (sym_dir / "bolt.log").write_text(
                "  74237220 : executed instructions\n  74002626 : executed instructions (-0.3%)\n",
                encoding="utf-8",
            )
            r_mode = pb.check_m21_bolt_functions_and_m164b(
                root, sym_dir_override=sym_dir, llvm_nm_bin=str(nm_cmd), llvm_sym_bin=str(sym_cmd)
            )
            self.assertEqual(r_mode["status"], "FAIL")
            self.assertIn("bolt_mode", r_mode["detail"])

            # Fault 2: bolt_mode == "functions", but post executed instructions > prebolt -> FAIL
            (sym_dir / "meta.json").write_text(
                json.dumps({"build_id": bid, "bolt_enabled": True, "bolt_mode": "functions"}),
                encoding="utf-8",
            )
            (sym_dir / "bolt.log").write_text(
                "  74237220 : executed instructions\n  75662590 : executed instructions (+1.9%)\n",
                encoding="utf-8",
            )
            r_insns = pb.check_m21_bolt_functions_and_m164b(
                root, sym_dir_override=sym_dir, llvm_nm_bin=str(nm_cmd), llvm_sym_bin=str(sym_cmd)
            )
            self.assertEqual(r_insns["status"], "FAIL")
            self.assertIn("executed instructions regression", r_insns["detail"])

            # Positive Control: bolt_mode == "functions", post <= prebolt, 2 hot symbols + m164b aligned -> PASS
            (sym_dir / "bolt.log").write_text(
                "  74237220 : executed instructions\n  74002626 : executed instructions (-0.3%)\n",
                encoding="utf-8",
            )
            r_ok = pb.check_m21_bolt_functions_and_m164b(
                root, sym_dir_override=sym_dir, llvm_nm_bin=str(nm_cmd), llvm_sym_bin=str(sym_cmd)
            )
            self.assertEqual(r_ok["status"], "PASS", r_ok["detail"])

            # Fault 3: stale m164b build_id -> FAIL
            (m164b_dir / "bolt_sym.txt").write_text(
                "dw8_dump_kind=crash\nbuild_id=00000000stalebid\nbacktrace:\n  #0 pc 0x101000\n  #1 pc 0x102000\n",
                encoding="utf-8",
            )
            r_stale = pb.check_m21_bolt_functions_and_m164b(
                root, sym_dir_override=sym_dir, llvm_nm_bin=str(nm_cmd), llvm_sym_bin=str(sym_cmd)
            )
            self.assertEqual(r_stale["status"], "FAIL")
            self.assertIn("build_id stale", r_stale["detail"])

    def test_mops_regex_lock_double_blind(self) -> None:
        # 1. Real repo + real ELF double-blind check (runs ELF assembly when NDK/clang available)
        real_res = pb.check_m21_mops_regex_and_double_blind(REPO_ROOT, sim_kit=None)
        self.assertEqual(real_res["status"], "PASS", real_res["detail"])

        # 2. Fault injection: revert check_arm64_isa.sh back to legacy (cpy|setg) regex -> MUST FAIL
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            isa_sh = root / "tools" / "android" / "check_arm64_isa.sh"
            _copy_if_exists(REPO_ROOT / "tools" / "android" / "check_arm64_isa.sh", isa_sh)
            isa_sh.write_text(
                isa_sh.read_text(encoding="utf-8").replace(
                    pb.LOCKED_MOPS_REGEX,
                    r"^[[:space:]]*(cpy|setg)[a-z0-9]*([[:space:]]|$)",
                ),
                encoding="utf-8",
            )
            bad_res = pb.check_m21_mops_regex_and_double_blind(root, sim_kit=None, run_elf_probe=False)
            self.assertEqual(bad_res["status"], "FAIL")
            self.assertIn("missing locked MOPS regex", bad_res["detail"])

            # Fault injection: sim-kit script missing locked regex -> MUST FAIL
            _copy_if_exists(REPO_ROOT / "tools" / "android" / "check_arm64_isa.sh", isa_sh)
            sk = root / "y700-sim-kit"
            (sk / "tools").mkdir(parents=True, exist_ok=True)
            (sk / "tools" / "check_y700_arm64_isa.sh").write_text("#!/usr/bin/env bash\nexit 0\n", encoding="utf-8")
            bad_sk = pb.check_m21_mops_regex_and_double_blind(root, sim_kit=sk, run_elf_probe=False)
            self.assertEqual(bad_sk["status"], "FAIL")
            self.assertIn("check_y700_arm64_isa.sh", bad_sk["detail"])


class TestM22GatesDoubleBlind(unittest.TestCase):
    def _build_synthetic_spv(self, emit_f16_type: bool = False, emit_relaxed: bool = False) -> bytes:
        words = [0x07230203, 0x00010500, 0, 16, 0]
        # OpCapability Shader (op=17, wc=2)
        words.extend([(2 << 16) | 17, 1])
        if emit_relaxed:
            # OpDecorate %5 RelaxedPrecision(0) (op=71, wc=3)
            words.extend([(3 << 16) | 71, 5, 0])
        if emit_f16_type:
            # OpTypeFloat %3 16 (op=22, wc=3) -> FORBIDDEN on Adreno 840!
            words.extend([(3 << 16) | 22, 3, 16])
        else:
            # OpTypeFloat %3 32 (op=22, wc=3)
            words.extend([(3 << 16) | 22, 3, 32])
        return struct.pack(f"<{len(words)}I", *words)

    def _build_mock_dw8spv(
        self,
        opt_hash: int = 0xA5B6C7D8,
        version: int = 2,
        cube_ps_count: int = 2,
        cube_relaxed: bool = False,
        f16_type: bool = False,
    ) -> bytes:
        entries = []
        blobs = []
        # 1 VS + cube_ps_count cube PS
        total = 1 + cube_ps_count
        cur_off = pb.M22_HDR_STRUCT.size + total * pb.M22_ENT_STRUCT.size
        vs_spv = self._build_synthetic_spv(emit_f16_type=f16_type, emit_relaxed=False)
        entries.append(
            pb.M22_ENT_STRUCT.pack(
                0x0000000000001000, opt_hash, 0, 1, 1, 0, 0, 0, 4, 1, 0, 0, cur_off, len(vs_spv) // 4
            )
        )
        blobs.append(vs_spv)
        cur_off += len(vs_spv)
        for i in range(cube_ps_count):
            ps_spv = self._build_synthetic_spv(emit_f16_type=False, emit_relaxed=(cube_relaxed and i == 0))
            entries.append(
                pb.M22_ENT_STRUCT.pack(
                    0x0000000000002000 + i, opt_hash, 1, 1, 1, 0x3, 0x2, 0, 4, 0, 1, 0, cur_off, len(ps_spv) // 4
                )
            )
            blobs.append(ps_spv)
            cur_off += len(ps_spv)
        hdr = pb.M22_HDR_STRUCT.pack(pb.M22_SPV_MAGIC, version, pb.M22_DRIVER_VERSION, total)
        return b"".join([hdr, *entries, *blobs])

    def test_m3_sh_mtime_and_apk_step5_double_blind(self) -> None:
        # Positive control on real repo
        real_res = pb.check_m22_m3_sh_mtime_and_apk_step5_guard(REPO_ROOT)
        self.assertEqual(real_res["status"], "PASS", real_res["detail"])

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            m3_dst = root / "host_pc" / "modules.d" / "m3.sh"
            apk_dst = root / "tools" / "android" / "build_apk.sh"
            _copy_if_exists(REPO_ROOT / "host_pc" / "modules.d" / "m3.sh", m3_dst)
            _copy_if_exists(REPO_ROOT / "tools" / "android" / "build_apk.sh", apk_dst)
            self.assertEqual(pb.check_m22_m3_sh_mtime_and_apk_step5_guard(root)["status"], "PASS")

            # Fault 1: remove sm3_ir.cpp from m3.sh -nt check -> MUST FAIL
            orig_m3 = m3_dst.read_text(encoding="utf-8")
            m3_dst.write_text(
                "\n".join(ln for ln in orig_m3.splitlines() if "sm3_ir.cpp\" -nt" not in ln) + "\n",
                encoding="utf-8",
            )
            r1 = pb.check_m22_m3_sh_mtime_and_apk_step5_guard(root)
            self.assertEqual(r1["status"], "FAIL")
            self.assertIn("sm3_ir.cpp", r1["detail"])

            # Fault 2: remove sm3_spv_emit.h from m3.sh -nt check -> MUST FAIL
            m3_dst.write_text(
                "\n".join(ln for ln in orig_m3.splitlines() if "sm3_spv_emit.h\" -nt" not in ln) + "\n",
                encoding="utf-8",
            )
            r2 = pb.check_m22_m3_sh_mtime_and_apk_step5_guard(root)
            self.assertEqual(r2["status"], "FAIL")
            self.assertIn("sm3_spv_emit.h", r2["detail"])

            # Fault 3: revert build_apk.sh Step [5/8] to skip --check-cache -> MUST FAIL
            m3_dst.write_text(orig_m3, encoding="utf-8")
            apk_dst.write_text(
                apk_dst.read_text(encoding="utf-8").replace("--check-cache", "--legacy-noop"),
                encoding="utf-8",
            )
            r3 = pb.check_m22_m3_sh_mtime_and_apk_step5_guard(root)
            self.assertEqual(r3["status"], "FAIL")
            self.assertIn("--check-cache", r3["detail"])

    def test_frozen_dw8spv_v2_dual_key_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _copy_if_exists(REPO_ROOT / "tools" / "shader_lift" / "sm3_spv_emit.h", root / "tools" / "shader_lift" / "sm3_spv_emit.h")
            _copy_if_exists(REPO_ROOT / "tools" / "sim" / "merge_prewarm_caches.py", root / "tools" / "sim" / "merge_prewarm_caches.py")
            spv_p = root / "build" / "android_arm64" / "prewarm" / "shaders_v1.dw8spv"
            spv_p.parent.mkdir(parents=True, exist_ok=True)

            # Positive control: frozen v2, non-zero opt_hash, 0 OpTypeFloat 16, 0 RelaxedPrecision on cube PS
            spv_p.write_bytes(self._build_mock_dw8spv(opt_hash=0x12345678, version=2, cube_ps_count=2))
            ok_res = pb.check_m22_frozen_dw8spv_v2_dual_key(root, spv_cache_path=spv_p, expected_min_cube_ps=2)
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            # Fault 1: tampered options_hash32 == 0 -> MUST FAIL
            spv_p.write_bytes(self._build_mock_dw8spv(opt_hash=0, version=2, cube_ps_count=2))
            r_zero = pb.check_m22_frozen_dw8spv_v2_dual_key(root, spv_cache_path=spv_p, expected_min_cube_ps=2)
            self.assertEqual(r_zero["status"], "FAIL")
            self.assertIn("options_hash32 == 0", r_zero["detail"])

            # Fault 2: bumped binary cache version to 3 -> MUST FAIL (RT-02 frozen v2!)
            spv_p.write_bytes(self._build_mock_dw8spv(opt_hash=0x12345678, version=3, cube_ps_count=2))
            r_v3 = pb.check_m22_frozen_dw8spv_v2_dual_key(root, spv_cache_path=spv_p, expected_min_cube_ps=2)
            self.assertEqual(r_v3["status"], "FAIL")
            self.assertIn("version=3", r_v3["detail"])

            # Fault 3: OpTypeFloat 16 emitted -> MUST FAIL
            spv_p.write_bytes(self._build_mock_dw8spv(opt_hash=0x12345678, version=2, cube_ps_count=2, f16_type=True))
            r_f16 = pb.check_m22_frozen_dw8spv_v2_dual_key(root, spv_cache_path=spv_p, expected_min_cube_ps=2)
            self.assertEqual(r_f16["status"], "FAIL")
            self.assertIn("OpTypeFloat 16", r_f16["detail"])

            # Fault 4: Cube PS has RelaxedPrecision decoration -> MUST FAIL
            spv_p.write_bytes(self._build_mock_dw8spv(opt_hash=0x12345678, version=2, cube_ps_count=2, cube_relaxed=True))
            r_cube = pb.check_m22_frozen_dw8spv_v2_dual_key(root, spv_cache_path=spv_p, expected_min_cube_ps=2)
            self.assertEqual(r_cube["status"], "FAIL")
            self.assertIn("RelaxedPrecision", r_cube["detail"])

            # Fault 5: header struct adds forbidden uuid[16] field -> MUST FAIL
            spv_p.write_bytes(self._build_mock_dw8spv(opt_hash=0x12345678, version=2, cube_ps_count=2))
            hdr_p = root / "tools" / "shader_lift" / "sm3_spv_emit.h"
            hdr_p.write_text(
                hdr_p.read_text(encoding="utf-8").replace(
                    "uint32_t entry_count;",
                    "uint32_t entry_count;\n    uint8_t uuid[16];",
                ),
                encoding="utf-8",
            )
            r_uuid = pb.check_m22_frozen_dw8spv_v2_dual_key(root, spv_cache_path=spv_p, expected_min_cube_ps=2)
            self.assertEqual(r_uuid["status"], "FAIL")
            self.assertIn("uuid", r_uuid["detail"])

    def test_taint_5cat_selftest_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            for rel in (
                "tools/shader_lift/sm3_ir.h",
                "tools/shader_lift/sm3_ir.cpp",
                "tools/shader_lift/sm3_spv_emit.cpp",
            ):
                _copy_if_exists(REPO_ROOT / rel, root / rel)

            # Create cross-platform mock CLI script to test 5-category output & --check-cache double-blind
            mock_cli_py = root / "mock_cli.py"
            mock_cli_py.write_text(
                "import struct, sys\n"
                "args = sys.argv[1:]\n"
                "if '--print-default-options-hash' in args:\n"
                "    print('0x12345678')\n"
                "    sys.exit(0)\n"
                "if '--check-cache' in args:\n"
                "    p = args[args.index('--check-cache') + 1]\n"
                "    raw = open(p, 'rb').read()\n"
                "    opt_h = struct.unpack_from('<I', raw, 24)[0]\n"
                "    sys.exit(0 if opt_h == 0x12345678 else 6)\n"
                "if '--self-test' in args:\n"
                "    for m in (\n"
                "        'cat1_reverse_taint_precise: PASS',\n"
                "        'cat2_loop_rep_fixed_point: PASS',\n"
                "        'cat3_call_rel_addr_conservative_fp32: PASS',\n"
                "        'cat4_water_2d_samp_mask: PASS',\n"
                "        'cat5_tampered_options_hash32_jit_fallback: PASS',\n"
                "    ):\n"
                "        print('[self-test] ' + m)\n"
                "    sys.exit(0)\n",
                encoding="utf-8",
            )
            if sys.platform == "win32":
                cli_wrap = root / "mock_cli.cmd"
                cli_wrap.write_text(f'@"{sys.executable}" "{mock_cli_py}" %*\r\n', encoding="utf-8")
            else:
                cli_wrap = root / "mock_cli.sh"
                cli_wrap.write_text(f'#!/usr/bin/env bash\nexec "{sys.executable}" "{mock_cli_py}" "$@"\n', encoding="utf-8")
                cli_wrap.chmod(0o755)

            spv_p = root / "build" / "android_arm64" / "prewarm" / "shaders_v1.dw8spv"
            spv_p.parent.mkdir(parents=True, exist_ok=True)
            spv_p.write_bytes(self._build_mock_dw8spv(opt_hash=0x12345678, version=2, cube_ps_count=1))

            # Positive control
            ok_res = pb.check_m22_taint_5cat_selftest(root, cli_bin=cli_wrap, run_cli=True)
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            # Fault 1: CLI self-test omits cat4_water_2d_samp_mask -> MUST FAIL
            mock_cli_py.write_text(
                mock_cli_py.read_text(encoding="utf-8").replace("cat4_water_2d_samp_mask: PASS", "cat4_skipped"),
                encoding="utf-8",
            )
            bad_cat = pb.check_m22_taint_5cat_selftest(root, cli_bin=cli_wrap, run_cli=True)
            self.assertEqual(bad_cat["status"], "FAIL")
            self.assertIn("cat4_water_2d_samp_mask", bad_cat["detail"])

            # Fault 2: CLI --check-cache silently accepts tampered options_hash32 == 0 -> MUST FAIL
            mock_cli_py.write_text(
                mock_cli_py.read_text(encoding="utf-8")
                .replace("cat4_skipped", "cat4_water_2d_samp_mask: PASS")
                .replace("sys.exit(0 if opt_h == 0x12345678 else 6)", "sys.exit(0)"),
                encoding="utf-8",
            )
            bad_tamper = pb.check_m22_taint_5cat_selftest(root, cli_bin=cli_wrap, run_cli=True)
            self.assertEqual(bad_tamper["status"], "FAIL")
            self.assertIn("tampered options_hash32 == 0", bad_tamper["detail"])

    def test_vk_strict_options_and_vvl_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            for rel in (
                "runtime/vk_adreno/vk_adreno_internal.h",
                "runtime/vk_adreno/vk_adreno_core.cpp",
                "runtime/vk_adreno/vk_adreno_ops.cpp",
            ):
                _copy_if_exists(REPO_ROOT / rel, root / rel)
            vvl_sum = root / "vvl_summary.json"
            vvl_sum.write_text(
                json.dumps({"results": [{"id": "S7_LavapipeVVL_StrictAudit", "pass": True, "vuid_errors": 0, "sim_violations": 0}]}),
                encoding="utf-8",
            )
            # Positive control
            ok_res = pb.check_m22_vk_strict_options_and_vvl(root, vvl_summary_path=vvl_sum, run_live_vk_probe=False)
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            # Fault 1: VVL reports vuid_errors > 0 -> MUST FAIL
            vvl_sum.write_text(
                json.dumps({"results": [{"id": "S7_LavapipeVVL_StrictAudit", "pass": True, "vuid_errors": 1, "sim_violations": 0}]}),
                encoding="utf-8",
            )
            r_vuid = pb.check_m22_vk_strict_options_and_vvl(root, vvl_summary_path=vvl_sum, run_live_vk_probe=False)
            self.assertEqual(r_vuid["status"], "FAIL")
            self.assertIn("vuids=1", r_vuid["detail"])

            # Fault 2: revert SpvCacheKey back to single-key uint64_t -> MUST FAIL
            vvl_sum.write_text(
                json.dumps({"results": [{"id": "S7_LavapipeVVL_StrictAudit", "pass": True, "vuid_errors": 0, "sim_violations": 0}]}),
                encoding="utf-8",
            )
            vk_h = root / "runtime" / "vk_adreno" / "vk_adreno_internal.h"
            vk_h.write_text(
                vk_h.read_text(encoding="utf-8").replace(
                    "std::unordered_map<SpvCacheKey, CachedSpvEntry, SpvCacheKeyHash> prewarm_spv;",
                    "std::unordered_map<uint64_t, CachedSpvEntry> prewarm_spv;",
                ),
                encoding="utf-8",
            )
            r_single = pb.check_m22_vk_strict_options_and_vvl(root, vvl_summary_path=vvl_sum, run_live_vk_probe=False)
            self.assertEqual(r_single["status"], "FAIL")
            self.assertIn("SpvCacheKey", r_single["detail"])


class TestM26aGatesDoubleBlind(unittest.TestCase):
    def _stage_m26a_fixture(self, root: Path) -> None:
        _stage_source_table_fixture(root)
        for rel in (
            "runtime/d3d9_bridge/d3d9_fmt_table.h",
            "runtime/d3d9_bridge/d3d9_fmt_table.c",
            "runtime/d3d9_bridge/d3d9_shim.c",
            "runtime/vk_adreno/vk_adreno_internal.h",
            "runtime/vk_adreno/vk_adreno_core.cpp",
            "runtime/vk_adreno/vk_adreno_ops.cpp",
        ):
            _copy_if_exists(REPO_ROOT / rel, root / rel)

    def _valid_bc_report(self, **overrides: object) -> dict:
        rep: dict = {
            "status": "PASS",
            "fmt_count": 57,
            "has_texture_compression_bc": 1,
            "psnr_db": {
                "BC1_DXT1": 52.40,
                "BC3_DXT5": 51.80,
                "BC4_ATI1": 58.10,
                "BC5_ATI2": 57.90,
            },
            "post_device_lost_psnr_db": {
                "BC1_DXT1": 99.00,
                "BC3_DXT5": 99.00,
                "BC4_ATI1": 99.00,
                "BC5_ATI2": 99.00,
            },
            "shadow_bytes_soft": 1048576,
            "shadow_bytes_native": 196608,
            "shadow_reduction_pct": 81.25,
            "gpu_bytes_soft": 1048576,
            "gpu_bytes_native": 196608,
            "gpu_reduction_pct": 81.25,
            "device_lost_recoveries": 1,
            "vuid_errors": 0,
            "sim_violations": 0,
        }
        rep.update(overrides)
        return rep

    def test_unified_fmt_table_and_three_way_sync_double_blind(self) -> None:
        # Positive control on real repo
        real_res = pb.check_m26a_unified_fmt_table_and_three_way_sync(REPO_ROOT)
        self.assertEqual(real_res["status"], "PASS", real_res["detail"])
        self.assertIn("synced=38", real_res["detail"])

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m26a_fixture(root)
            self.assertEqual(pb.check_m26a_unified_fmt_table_and_three_way_sync(root)["status"], "PASS")

            # Fault 1: drop d3d9_fmt_table.c from host_pc/modules.d/m2.sh -> MUST FAIL
            m2_sh = root / "host_pc" / "modules.d" / "m2.sh"
            orig_m2_sh = m2_sh.read_text(encoding="utf-8")
            m2_sh.write_text(orig_m2_sh.replace('"runtime/d3d9_bridge/d3d9_fmt_table.c"', ""), encoding="utf-8")
            r1 = pb.check_m26a_unified_fmt_table_and_three_way_sync(root)
            self.assertEqual(r1["status"], "FAIL")
            self.assertIn("m2.sh", r1["detail"])
            m2_sh.write_text(orig_m2_sh, encoding="utf-8")

            # Fault 2: revert G16R16F from 4B back to 2B in d3d9_fmt_table.c -> MUST FAIL
            fmt_c = root / "runtime" / "d3d9_bridge" / "d3d9_fmt_table.c"
            orig_fmt_c = fmt_c.read_text(encoding="utf-8")
            fmt_c.write_text(
                orig_fmt_c.replace(
                    '{ DW8_D3DFMT_G16R16F,       "G16R16F",       1, 1,  4,',
                    '{ DW8_D3DFMT_G16R16F,       "G16R16F",       1, 1,  2,',
                ),
                encoding="utf-8",
            )
            r2 = pb.check_m26a_unified_fmt_table_and_three_way_sync(root)
            self.assertEqual(r2["status"], "FAIL")
            self.assertIn("DW8_D3DFMT_G16R16F", r2["detail"])

            # Fault 3: revert R16F from 2B back to 4B in d3d9_fmt_table.c -> MUST FAIL
            fmt_c.write_text(
                orig_fmt_c.replace(
                    '{ DW8_D3DFMT_R16F,          "R16F",          1, 1,  2,',
                    '{ DW8_D3DFMT_R16F,          "R16F",          1, 1,  4,',
                ),
                encoding="utf-8",
            )
            r3 = pb.check_m26a_unified_fmt_table_and_three_way_sync(root)
            self.assertEqual(r3["status"], "FAIL")
            self.assertIn("DW8_D3DFMT_R16F", r3["detail"])
            fmt_c.write_text(orig_fmt_c, encoding="utf-8")

            # Fault 4: strip dw8_d3d9_fmt_lookup from vk_adreno_ops.cpp -> MUST FAIL
            ops_p = root / "runtime" / "vk_adreno" / "vk_adreno_ops.cpp"
            ops_p.write_text(ops_p.read_text(encoding="utf-8").replace("dw8_d3d9_fmt_lookup", "legacy_fmt_guess"), encoding="utf-8")
            r4 = pb.check_m26a_unified_fmt_table_and_three_way_sync(root)
            self.assertEqual(r4["status"], "FAIL")
            self.assertIn("dw8_d3d9_fmt_lookup", r4["detail"])

    def test_subres_parent_lock_offsets_and_com_header_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m26a_fixture(root)

            mock_smoke_py = root / "mock_smoke.py"
            mock_smoke_py.write_text(
                "import sys\n"
                "print('=== WP-A1: test_d3d9_com_header_no_glyph_collision ===')\n"
                "print('=== ALL SMOKE TESTS PASSED ===')\n"
                "sys.exit(0)\n",
                encoding="utf-8",
            )
            if sys.platform == "win32":
                smoke_wrap = root / "mock_smoke.cmd"
                smoke_wrap.write_text(f'@"{sys.executable}" "{mock_smoke_py}" %*\r\n', encoding="utf-8")
            else:
                smoke_wrap = root / "mock_smoke.sh"
                smoke_wrap.write_text(f'#!/usr/bin/env bash\nexec "{sys.executable}" "{mock_smoke_py}" "$@"\n', encoding="utf-8")
                smoke_wrap.chmod(0o755)

            # Positive control
            ok_res = pb.check_m26a_subres_parent_lock_offsets_and_com_header(root, smoke_bin=smoke_wrap, run_smoke=True)
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            shim_p = root / "runtime" / "d3d9_bridge" / "d3d9_shim.c"
            orig_shim = shim_p.read_text(encoding="utf-8")

            # Fault 1: expand frozen 32B COM header to 36B -> MUST FAIL
            shim_p.write_text(orig_shim.replace("dw8_com_alloc(32u)", "dw8_com_alloc(36u)", 1), encoding="utf-8")
            r1 = pb.check_m26a_subres_parent_lock_offsets_and_com_header(root, smoke_bin=smoke_wrap, run_smoke=True)
            self.assertEqual(r1["status"], "FAIL")
            self.assertIn("32u", r1["detail"])

            # Fault 2: drop d3d9_subres_parent_get from vol_GetContainer -> MUST FAIL
            shim_p.write_text(
                orig_shim.replace(
                    "if (is_valid_guest_com_va_c(self) && d3d9_subres_parent_get(self, &sp) &&",
                    "if (0 &&",
                    1,
                ),
                encoding="utf-8",
            )
            r2 = pb.check_m26a_subres_parent_lock_offsets_and_com_header(root, smoke_bin=smoke_wrap, run_smoke=True)
            self.assertEqual(r2["status"], "FAIL")
            self.assertIn("vol_GetContainer", r2["detail"])

            # Fault 3: drop pBox byte offset from stub_lock_box_fallback -> MUST FAIL
            shim_p.write_text(
                orig_shim.replace(
                    "uint32_t pbits = d3d9_apply_box_offset(buf, sz, fmt, mw, mh, md, row_pitch, slice_pitch, box);",
                    "uint32_t pbits = buf;",
                    1,
                ),
                encoding="utf-8",
            )
            r3 = pb.check_m26a_subres_parent_lock_offsets_and_com_header(root, smoke_bin=smoke_wrap, run_smoke=True)
            self.assertEqual(r3["status"], "FAIL")
            self.assertIn("LockBox", r3["detail"])
            shim_p.write_text(orig_shim, encoding="utf-8")

            # Fault 4: re-introduce level != 0 rejection in dw8_vk_upload_volume_box -> MUST FAIL
            ops_p = root / "runtime" / "vk_adreno" / "vk_adreno_ops.cpp"
            orig_ops = ops_p.read_text(encoding="utf-8")
            ops_p.write_text(
                orig_ops.replace(
                    "uint32_t w, uint32_t h, uint32_t depth, uint32_t d3d_fmt) {\n    using namespace dw8::vk;",
                    "uint32_t w, uint32_t h, uint32_t depth, uint32_t d3d_fmt) {\n    using namespace dw8::vk;\n    if (level != 0u) return 0;",
                    1,
                ),
                encoding="utf-8",
            )
            r4 = pb.check_m26a_subres_parent_lock_offsets_and_com_header(root, smoke_bin=smoke_wrap, run_smoke=True)
            self.assertEqual(r4["status"], "FAIL")
            self.assertIn("level != 0", r4["detail"])
            ops_p.write_text(orig_ops, encoding="utf-8")

            # Fault 5: smoke_test COM header collision failure -> MUST FAIL
            mock_smoke_py.write_text("import sys\nprint('FAIL glyph collision')\nsys.exit(1)\n", encoding="utf-8")
            r5 = pb.check_m26a_subres_parent_lock_offsets_and_com_header(root, smoke_bin=smoke_wrap, run_smoke=True)
            self.assertEqual(r5["status"], "FAIL")
            self.assertIn("smoke_test failed", r5["detail"])

    def test_native_bc_swizzle_psnr_and_vvl_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m26a_fixture(root)
            rep_p = root / "bc_report.json"
            vvl_p = root / "vvl_summary.json"
            rep_p.write_text(json.dumps(self._valid_bc_report()), encoding="utf-8")
            vvl_p.write_text(
                json.dumps({"results": [{"id": "S7_LavapipeVVL_StrictAudit", "pass": True, "vuid_errors": 0, "sim_violations": 0}]}),
                encoding="utf-8",
            )

            # Positive control
            ok_res = pb.check_m26a_native_bc_swizzle_psnr_and_vvl(
                root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_bc_test=False
            )
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            core_p = root / "runtime" / "vk_adreno" / "vk_adreno_core.cpp"
            orig_core = core_p.read_text(encoding="utf-8")

            # Fault 1: drop textureCompressionBC probe -> MUST FAIL
            core_p.write_text(orig_core.replace("textureCompressionBC", "shaderInt16"), encoding="utf-8")
            r1 = pb.check_m26a_native_bc_swizzle_psnr_and_vvl(
                root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_bc_test=False
            )
            self.assertEqual(r1["status"], "FAIL")
            self.assertIn("textureCompressionBC", r1["detail"])

            # Fault 2: swap ATI2 swizzle from {G, R, ONE, ONE} to {R, G, ONE, ONE} -> MUST FAIL
            core_p.write_text(
                orig_core.replace(
                    "ivci.components = {VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R,\n"
                    "                           VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};",
                    "ivci.components = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,\n"
                    "                           VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};",
                ),
                encoding="utf-8",
            )
            r2 = pb.check_m26a_native_bc_swizzle_psnr_and_vvl(
                root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_bc_test=False
            )
            self.assertEqual(r2["status"], "FAIL")
            self.assertIn("ATI2", r2["detail"])

            # Fault 3: re-introduce w*h*4 shadow size in dw8_vk_handle_device_lost -> MUST FAIL
            core_p.write_text(
                orig_core.replace(
                    "const uint64_t need64 = vk_fmt_level_bytes(tex.vk_fmt, lw, lh, ld);",
                    "const uint64_t need64 = static_cast<uint64_t>(tex.width * tex.height * 4u);",
                ),
                encoding="utf-8",
            )
            r3 = pb.check_m26a_native_bc_swizzle_psnr_and_vvl(
                root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_bc_test=False
            )
            self.assertEqual(r3["status"], "FAIL")
            self.assertIn("dw8_vk_handle_device_lost", r3["detail"])
            core_p.write_text(orig_core, encoding="utf-8")

            # Fault 4: BC5_ATI2 PSNR < 40 dB -> MUST FAIL
            bad_psnr = self._valid_bc_report()
            bad_psnr["psnr_db"]["BC5_ATI2"] = 35.2
            rep_p.write_text(json.dumps(bad_psnr), encoding="utf-8")
            r4 = pb.check_m26a_native_bc_swizzle_psnr_and_vvl(
                root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_bc_test=False
            )
            self.assertEqual(r4["status"], "FAIL")
            self.assertIn("BC5_ATI2", r4["detail"])

            # Fault 5: BC memory savings < 50% -> MUST FAIL
            rep_p.write_text(json.dumps(self._valid_bc_report(shadow_reduction_pct=42.0)), encoding="utf-8")
            r5 = pb.check_m26a_native_bc_swizzle_psnr_and_vvl(
                root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_bc_test=False
            )
            self.assertEqual(r5["status"], "FAIL")
            self.assertIn("shadow_reduction_pct", r5["detail"])

            # Fault 6: non-zero VUID errors -> MUST FAIL
            rep_p.write_text(json.dumps(self._valid_bc_report(vuid_errors=2)), encoding="utf-8")
            r6 = pb.check_m26a_native_bc_swizzle_psnr_and_vvl(
                root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_bc_test=False
            )
            self.assertEqual(r6["status"], "FAIL")
            self.assertIn("vuid_errors", r6["detail"])

            # Fault 7: unchecked vkWaitForFences on dump_buf (VUID-00922 regression) -> MUST FAIL
            rep_p.write_text(json.dumps(self._valid_bc_report()), encoding="utf-8")
            ops_p = root / "runtime" / "vk_adreno" / "vk_adreno_ops.cpp"
            ops_p.write_text(
                ops_p.read_text(encoding="utf-8").replace("fs.deferred_buffers.push_back(dump_buf);", ""),
                encoding="utf-8",
            )
            r7 = pb.check_m26a_native_bc_swizzle_psnr_and_vvl(
                root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_bc_test=False
            )
            self.assertEqual(r7["status"], "FAIL")
            self.assertIn("VUID-00922", r7["detail"])


class TestM26bGatesDoubleBlind(unittest.TestCase):
    def _stage_m26b_fixture(self, root: Path) -> None:
        for rel in (
            "runtime/d3d9_bridge/d3d9_shim.c",
            "runtime/d3d9_bridge/d3d9_ctab.c",
            "runtime/ktgl_hook/ktgl_hook.h",
            "runtime/ktgl_hook/ktgl_hook.cpp",
            "runtime/vk_adreno/vk_adreno_internal.h",
            "runtime/vk_adreno/vk_adreno_core.cpp",
            "runtime/vk_adreno/vk_adreno_ops.cpp",
        ):
            _copy_if_exists(REPO_ROOT / rel, root / rel)

    def _valid_state_report(self, **overrides: object) -> dict:
        rep: dict = {
            "status": "PASS",
            "sizeof_pso_key": 64,
            "prewarm_magic_hex": "0x32563844",
            "gamma_spv_fp16_types": 0,
            "stateblock_rounds": 300,
            "stateblock_mismatches": 0,
            "split_screen_2p_clear_isolated": True,
            "two_sided_stencil_d8v2_64b": True,
            "post_cas_gamma_lut_256x3": True,
            "lazy_color_rt_snapshot": True,
            "depth_bias_d16_d24_d32f": True,
            "ctab_set_int_array_asan_guard": True,
            "synthetic_psnr_db": 52.30,
            "dxvk_ref_psnr_db": 46.80,
            "vuid_errors": 0,
            "sim_violations": 0,
        }
        rep.update(overrides)
        return rep

    def test_stateblock_1920_ibuffer_and_ctab_double_blind(self) -> None:
        real_res = pb.check_m26b_stateblock_1920_ibuffer_and_ctab_guard(REPO_ROOT)
        self.assertEqual(real_res["status"], "PASS", real_res["detail"])

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m26b_fixture(root)
            self.assertEqual(pb.check_m26b_stateblock_1920_ibuffer_and_ctab_guard(root)["status"], "PASS")

            shim_p = root / "runtime" / "d3d9_bridge" / "d3d9_shim.c"
            orig_shim = shim_p.read_text(encoding="utf-8")

            # Fault 1: re-introduce hardcoded 1920 / 1200 fallback inside dev_GetDisplayMode -> MUST FAIL
            shim_p.write_text(
                orig_shim.replace(
                    "d3d9_get_active_bb_dims(self, &w, &h);",
                    "w = 1920u; h = 1200u;",
                    1,
                ),
                encoding="utf-8",
            )
            r1 = pb.check_m26b_stateblock_1920_ibuffer_and_ctab_guard(root)
            self.assertEqual(r1["status"], "FAIL")
            self.assertIn("1920", r1["detail"])

            # Fault 2: revert DW8_D3D9_KIND_IBUFFER back to get_buffer_vtbl() -> MUST FAIL
            shim_p.write_text(
                orig_shim.replace(
                    "vtbl = get_ibuffer_vtbl(fmt == 102u);",
                    "vtbl = get_buffer_vtbl();",
                    1,
                ),
                encoding="utf-8",
            )
            r2 = pb.check_m26b_stateblock_1920_ibuffer_and_ctab_guard(root)
            self.assertEqual(r2["status"], "FAIL")
            self.assertIn("DW8_D3D9_KIND_IBUFFER", r2["detail"])

            # Fault 3: drop dw8_ktgl_reset_constants() from dev_Reset -> MUST FAIL
            shim_p.write_text(
                orig_shim.replace("dw8_ktgl_reset_constants();", "/* dropped */", 2),
                encoding="utf-8",
            )
            r3 = pb.check_m26b_stateblock_1920_ibuffer_and_ctab_guard(root)
            self.assertEqual(r3["status"], "FAIL")
            self.assertIn("dw8_ktgl_reset_constants", r3["detail"])
            shim_p.write_text(orig_shim, encoding="utf-8")

            # Fault 4: revert ctab_SetIntArray to pass raw unpadded DW8_PTR(pn) -> MUST FAIL
            ctab_p = root / "runtime" / "d3d9_bridge" / "d3d9_ctab.c"
            orig_ctab = ctab_p.read_text(encoding="utf-8")
            ctab_p.write_text(
                orig_ctab.replace(
                    "dw8_d3d9_set_shader_const_i((int)is_ps, n->reg_index, staging, regs);",
                    "dw8_d3d9_set_shader_const_i((int)is_ps, n->reg_index, (const int32_t *)DW8_PTR(pn), regs);",
                    1,
                ),
                encoding="utf-8",
            )
            r4 = pb.check_m26b_stateblock_1920_ibuffer_and_ctab_guard(root)
            self.assertEqual(r4["status"], "FAIL")
            self.assertIn("DW8_PTR(pn)", r4["detail"])

    def test_frozen_d8v2_64b_clear_gamma_rtsnap_depthbias_double_blind(self) -> None:
        real_res = pb.check_m26b_frozen_d8v2_64b_clear_gamma_rtsnap_depthbias(REPO_ROOT)
        self.assertEqual(real_res["status"], "PASS", real_res["detail"])

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m26b_fixture(root)
            self.assertEqual(pb.check_m26b_frozen_d8v2_64b_clear_gamma_rtsnap_depthbias(root)["status"], "PASS")

            vk_h = root / "runtime" / "vk_adreno" / "vk_adreno_internal.h"
            orig_h = vk_h.read_text(encoding="utf-8")

            # Fault 1: bump prewarm magic to "D8V3" (0x33563844u) -> MUST FAIL
            vk_h.write_text(orig_h.replace("0x32563844u", "0x33563844u", 1), encoding="utf-8")
            r1 = pb.check_m26b_frozen_d8v2_64b_clear_gamma_rtsnap_depthbias(root)
            self.assertEqual(r1["status"], "FAIL")
            self.assertIn("kPrewarmMagicDw8Vk", r1["detail"])

            # Fault 2: add extra field to PsoKey breaking frozen 64B layout -> MUST FAIL
            vk_h.write_text(
                orig_h.replace("uint32_t _pad = 0;", "uint32_t _pad = 0;\n    uint32_t extra_back_stencil = 0;", 1),
                encoding="utf-8",
            )
            r2 = pb.check_m26b_frozen_d8v2_64b_clear_gamma_rtsnap_depthbias(root)
            self.assertEqual(r2["status"], "FAIL")
            self.assertIn("64B", r2["detail"])
            vk_h.write_text(orig_h, encoding="utf-8")

            # Fault 3: inject forbidden VK_EXT_attachment_feedback_loop_layout or OpTypeFloat 16 -> MUST FAIL
            vk_core = root / "runtime" / "vk_adreno" / "vk_adreno_core.cpp"
            orig_core = vk_core.read_text(encoding="utf-8")
            vk_core.write_text(
                orig_core + '\nconst char *kBadExt = "VK_EXT_attachment_feedback_loop_layout";\n',
                encoding="utf-8",
            )
            r3 = pb.check_m26b_frozen_d8v2_64b_clear_gamma_rtsnap_depthbias(root)
            self.assertEqual(r3["status"], "FAIL")
            self.assertIn("VK_EXT_attachment_feedback_loop_layout", r3["detail"])

            vk_core.write_text(
                orig_core.replace("opw(22u /* OpTypeFloat */, 3u), 8u, 32u,", "opw(22u, 3u), 8u, 16u,", 1),
                encoding="utf-8",
            )
            r4 = pb.check_m26b_frozen_d8v2_64b_clear_gamma_rtsnap_depthbias(root)
            self.assertEqual(r4["status"], "FAIL")
            self.assertIn("OpTypeFloat", r4["detail"])
            vk_core.write_text(orig_core, encoding="utf-8")

            # Fault 4: hardcode stencil_compare_mask = 0xFFu in prepare_draw_packet -> MUST FAIL
            vk_ops = root / "runtime" / "vk_adreno" / "vk_adreno_ops.cpp"
            orig_ops = vk_ops.read_text(encoding="utf-8")
            vk_ops.write_text(
                orig_ops.replace("pkt.stencil_compare_mask = b.render_states[58];", "pkt.stencil_compare_mask = 0xFFu;", 1),
                encoding="utf-8",
            )
            r5 = pb.check_m26b_frozen_d8v2_64b_clear_gamma_rtsnap_depthbias(root)
            self.assertEqual(r5["status"], "FAIL")
            self.assertIn("stencil", r5["detail"])
            vk_ops.write_text(orig_ops, encoding="utf-8")

    def test_live_state_psnr_and_vvl_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            rep_p = root / "m26b_report.json"
            vvl_p = root / "vvl_summary.json"
            rep_p.write_text(json.dumps(self._valid_state_report()), encoding="utf-8")
            vvl_p.write_text(
                json.dumps({"results": [{"id": "S7_LavapipeVVL_StrictAudit", "pass": True, "vuid_errors": 0, "sim_violations": 0}]}),
                encoding="utf-8",
            )

            # Positive control
            ok_res = pb.check_m26b_live_state_psnr_and_vvl(
                root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_state_test=False
            )
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            # Fault 1: stateblock_mismatches > 0 -> MUST FAIL
            rep_p.write_text(json.dumps(self._valid_state_report(stateblock_mismatches=1)), encoding="utf-8")
            self.assertEqual(
                pb.check_m26b_live_state_psnr_and_vvl(root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_state_test=False)["status"],
                "FAIL",
            )

            # Fault 2: sizeof_pso_key != 64 or prewarm_magic_hex != 0x32563844 -> MUST FAIL
            rep_p.write_text(json.dumps(self._valid_state_report(sizeof_pso_key=68)), encoding="utf-8")
            self.assertEqual(
                pb.check_m26b_live_state_psnr_and_vvl(root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_state_test=False)["status"],
                "FAIL",
            )
            rep_p.write_text(json.dumps(self._valid_state_report(prewarm_magic_hex="0x33563844")), encoding="utf-8")
            self.assertEqual(
                pb.check_m26b_live_state_psnr_and_vvl(root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_state_test=False)["status"],
                "FAIL",
            )

            # Fault 3: synthetic_psnr_db < 35.0 or dxvk_ref_psnr_db < 35.0 -> MUST FAIL
            rep_p.write_text(json.dumps(self._valid_state_report(synthetic_psnr_db=31.5)), encoding="utf-8")
            self.assertEqual(
                pb.check_m26b_live_state_psnr_and_vvl(root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_state_test=False)["status"],
                "FAIL",
            )
            rep_p.write_text(json.dumps(self._valid_state_report(dxvk_ref_psnr_db=34.8)), encoding="utf-8")
            self.assertEqual(
                pb.check_m26b_live_state_psnr_and_vvl(root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_state_test=False)["status"],
                "FAIL",
            )

            # Fault 4: vuid_errors > 0 -> MUST FAIL
            rep_p.write_text(json.dumps(self._valid_state_report(vuid_errors=1)), encoding="utf-8")
            self.assertEqual(
                pb.check_m26b_live_state_psnr_and_vvl(root, report_json_path=rep_p, vvl_summary_path=vvl_p, run_live_state_test=False)["status"],
                "FAIL",
            )


class TestM23GatesDoubleBlind(unittest.TestCase):
    def _stage_m23_fixture(self, root: Path) -> None:
        for rel in (
            "tools/shader_lift/extract_dw8_shaders.py",
            "tools/shader_lift/test_extractor.py",
            "tools/pack_dlc.py",
        ):
            _copy_if_exists(REPO_ROOT / rel, root / rel)

    def _valid_m23_report(self, **overrides: object) -> dict:
        rep: dict = {
            "schema_version": "dw8-m23-extractor-report/v1",
            "timestamp_utc": "2026-12-27T19:25:00Z",
            "status": "PASS",
            "unique_shaders": 1037,
            "vs_count": 380,
            "ps_count": 657,
            "explosion_ratio_vs_950": 1.0916,
            "false_positives_rejected": 251076,
            "truncated_rejected": 5,
            "corrupt_chunks": 0,
            "dpk_errors": [],
            "linkdata_entries_total": 40827,
            "linkdata_entries_scanned": 10144,
            "linkdata_large_entries_scanned": 102,
            "linkdata_skipped": 0,
            "linkdata_empty_slots": 30683,
            "linkdata_per_bin_skipped": {"0": 0, "1": 0, "2": 0, "3": 0},
            "dpk_archives_scanned": 4,
            "dpk_entries_scanned": 12137,
            "dpk_koei_decompressed": 0,
            "loose_files_scanned": 0,
            "loose_koei_decompressed": 0,
            "peak_rss_bytes": 42749952,
            "peak_rss_mib": 40.77,
            "spirv_val_total": 1037,
            "spirv_val_ok": 1037,
            "spirv_val_errors": 0,
            "total_insns": 49188,
            "fp16_relaxed_insns": 11266,
            "fp32_exempt_insns": 13931,
            "op_type_float16": 0,
        }
        rep.update(overrides)
        return rep

    def test_streaming_dpk_static_guard_double_blind(self) -> None:
        self.assertEqual(pb.check_m23_streaming_dpk_static_guard(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m23_fixture(root)
            self.assertEqual(pb.check_m23_streaming_dpk_static_guard(root)["status"], "PASS")

            ex_p = root / "tools" / "shader_lift" / "extract_dw8_shaders.py"
            orig = ex_p.read_text(encoding="utf-8")

            # Fault 1: drop zlib.decompressobj streaming
            ex_p.write_text(orig.replace("zlib.decompressobj(", "zlib.decompress("), encoding="utf-8")
            self.assertEqual(pb.check_m23_streaming_dpk_static_guard(root)["status"], "FAIL")

            # Fault 2: shrink sliding window below 64 KiB
            ex_p.write_text(orig.replace("WINDOW_OVERLAP = 65536", "WINDOW_OVERLAP = 4096"), encoding="utf-8")
            self.assertEqual(pb.check_m23_streaming_dpk_static_guard(root)["status"], "FAIL")

            # Fault 3: re-introduce 16 MiB default cap
            ex_p.write_text(orig.replace("default=0,", "default=16,"), encoding="utf-8")
            self.assertEqual(pb.check_m23_streaming_dpk_static_guard(root)["status"], "FAIL")

            # Fault 4: drop pack_dlc reuse
            ex_p.write_text(orig.replace("import pack_dlc", "# removed"), encoding="utf-8")
            self.assertEqual(pb.check_m23_streaming_dpk_static_guard(root)["status"], "FAIL")

    def test_extractor_double_blind_suite_guard(self) -> None:
        real_res = pb.check_m23_extractor_double_blind_suite(REPO_ROOT)
        self.assertEqual(real_res["status"], "PASS", real_res["detail"])
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            t_p = root / "tools" / "shader_lift" / "test_extractor.py"
            t_p.parent.mkdir(parents=True, exist_ok=True)
            t_p.write_text("import sys; sys.exit(1)\n", encoding="utf-8")
            self.assertEqual(pb.check_m23_extractor_double_blind_suite(root)["status"], "FAIL")

    def test_canonical_report_and_spirv_val_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            rep_p = Path(td) / "m23_extractor_report.json"
            rep_p.write_text(json.dumps(self._valid_m23_report()), encoding="utf-8")
            ok_res = pb.check_m23_canonical_report_and_spirv_val(REPO_ROOT, report_json_path=rep_p)
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            fault_cases = [
                {"linkdata_skipped": 1},
                {"linkdata_per_bin_skipped": {"0": 0, "1": 1, "2": 0, "3": 0}},
                {"linkdata_large_entries_scanned": 50},
                {"dpk_entries_scanned": 12000},
                {"dpk_errors": ["DW8_DLC_00.dpk: bad magic"]},
                {"corrupt_chunks": 1},
                {"unique_shaders": 900, "spirv_val_ok": 900},
                {"unique_shaders": 5000, "spirv_val_ok": 5000},
                {"spirv_val_errors": 1, "spirv_val_ok": 1036},
                {"op_type_float16": 2},
                {"peak_rss_mib": 2100.0},
                {"false_positives_rejected": 0},
            ]
            for patch in fault_cases:
                rep_p.write_text(json.dumps(self._valid_m23_report(**patch)), encoding="utf-8")
                res = pb.check_m23_canonical_report_and_spirv_val(REPO_ROOT, report_json_path=rep_p)
                self.assertEqual(res["status"], "FAIL", f"Expected FAIL for {patch}, got {res}")


class TestM27PowerPacerGates(unittest.TestCase):
    def _stage_m27_fixture(self, root: Path) -> None:
        rels = [
            "runtime/sched/dw8_telemetry.c",
            "runtime/vk_adreno/vk_adreno_core.cpp",
            "runtime/vk_adreno/vk_adreno_ops.cpp",
            "runtime/win32/misc_win32_shim.c",
            "runtime/sched/dw8_present_pacer.c",
            "runtime/sched/dw8_frame_step_gov.c",
            "android/app/src/main/cpp/jni_bridge.cpp",
            "android/app/src/main/java/com/dw8recomp/DisplayModePolicy.kt",
            "android/app/src/main/java/com/dw8recomp/PowerPolicy.kt",
            "android/app/src/main/java/com/dw8recomp/MainActivity.kt",
            "tests/kotlin/DisplayModePolicyJvmTests.kt",
            "tools/sim/models/y700_calibrated_perf_model_v2.json",
            "tests/host_pacer_power_test.c",
        ]
        for rel in rels:
            _copy_if_exists(REPO_ROOT / rel, root / rel)

    def test_m27_telemetry_fdm_tls_pacer_double_blind(self) -> None:
        self.assertEqual(pb.check_m27_telemetry_fdm_tls_and_pacer_guards(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m27_fixture(root)
            self.assertEqual(pb.check_m27_telemetry_fdm_tls_and_pacer_guards(root)["status"], "PASS")

            # Fault 1: re-introduce hardcoded prefer_power_efficiency=1
            tel = root / "runtime/sched/dw8_telemetry.c"
            orig_tel = tel.read_text(encoding="utf-8")
            tel.write_text(orig_tel + "\nnext.prefer_power_efficiency = 1; /* Default */\n", encoding="utf-8")
            self.assertEqual(pb.check_m27_telemetry_fdm_tls_and_pacer_guards(root)["status"], "FAIL")
            tel.write_text(orig_tel, encoding="utf-8")

            # Fault 2: re-introduce forced FDM on level >= 2
            core = root / "runtime/vk_adreno/vk_adreno_core.cpp"
            orig_core = core.read_text(encoding="utf-8")
            core.write_text(orig_core.replace("const int want_fdm = b.fdm_requested ||", "const int want_fdm = b.fdm_requested || (b.thermal_level >= 2) ||"), encoding="utf-8")
            self.assertEqual(pb.check_m27_telemetry_fdm_tls_and_pacer_guards(root)["status"], "FAIL")
            core.write_text(orig_core, encoding="utf-8")

            # Fault 3: drop _Thread_local on dt clamp
            misc = root / "runtime/win32/misc_win32_shim.c"
            orig_misc = misc.read_text(encoding="utf-8")
            misc.write_text(orig_misc.replace("_Thread_local uint64_t g_dt_prev_raw_ns", "uint64_t g_dt_prev_raw_ns"), encoding="utf-8")
            self.assertEqual(pb.check_m27_telemetry_fdm_tls_and_pacer_guards(root)["status"], "FAIL")
            misc.write_text(orig_misc, encoding="utf-8")

            # Fault 4: flip D-17 default ON
            fsg = root / "runtime/sched/dw8_frame_step_gov.c"
            orig_fsg = fsg.read_text(encoding="utf-8")
            fsg.write_text(orig_fsg.replace("return 0; /* D-17: strictly OFF by default */", "return 1;"), encoding="utf-8")
            self.assertEqual(pb.check_m27_telemetry_fdm_tls_and_pacer_guards(root)["status"], "FAIL")
            fsg.write_text(orig_fsg, encoding="utf-8")

            # Fault 5: introduce LD_PRELOAD in pacer code
            pac = root / "runtime/sched/dw8_present_pacer.c"
            orig_pac = pac.read_text(encoding="utf-8")
            pac.write_text(orig_pac + '\nstatic const char *bad = "LD_PRELOAD";\n', encoding="utf-8")
            self.assertEqual(pb.check_m27_telemetry_fdm_tls_and_pacer_guards(root)["status"], "FAIL")
            pac.write_text(orig_pac, encoding="utf-8")

    def test_m27_kotlin_policies_double_blind(self) -> None:
        self.assertEqual(pb.check_m27_kotlin_display_and_power_policies(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m27_fixture(root)
            ma = root / "android/app/src/main/java/com/dw8recomp/MainActivity.kt"
            orig_ma = ma.read_text(encoding="utf-8")
            ma.write_text(orig_ma.replace("DisplayModePolicy.selectDisplayMode", "modes.maxByOrNull { it.refreshRate }"), encoding="utf-8")
            self.assertEqual(pb.check_m27_kotlin_display_and_power_policies(root)["status"], "FAIL")

    def test_m27_d13_v2_model_watts_double_blind(self) -> None:
        self.assertEqual(pb.check_m27_d13_v2_model_watts(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m27_fixture(root)
            mp = root / "tools/sim/models/y700_calibrated_perf_model_v2.json"
            bad = json.loads(mp.read_text(encoding="utf-8"))
            bad["formula"]["watts_weights"] = [1.75, 0.0, 0.57301, 0.0]
            mp.write_text(json.dumps(bad), encoding="utf-8")
            self.assertEqual(pb.check_m27_d13_v2_model_watts(root)["status"], "FAIL")

    def test_m27_vvl_summary_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            sm = Path(td) / "matrix_summary.json"
            sm.write_text(json.dumps({"scenarios": {"S9_LavapipeVVL_StrictAudit": {"vuid_errors": 0, "sim_violations": 0}}}), encoding="utf-8")
            self.assertEqual(pb.check_m27_pacer_power_test_and_vvl(REPO_ROOT, vvl_summary_path=sm)["status"], "PASS")
            sm.write_text(json.dumps({"scenarios": {"S9_LavapipeVVL_StrictAudit": {"vuid_errors": 2, "sim_violations": 0}}}), encoding="utf-8")
            self.assertEqual(pb.check_m27_pacer_power_test_and_vvl(REPO_ROOT, vvl_summary_path=sm)["status"], "FAIL")


class TestM28MemVfsDlcGates(unittest.TestCase):
    def _stage_m28_fixture(self, root: Path) -> None:
        rels = [
            "runtime/debug/dw8_crash_handler.h",
            "runtime/debug/dw8_crash_handler.c",
            "runtime/core/dw8_level_watch.h",
            "runtime/core/dw8_level_watch.c",
            "runtime/core/mem.h",
            "runtime/core/mem.c",
            "runtime/input/dinput8_shim.c",
            "runtime/win32/archive_vfs.h",
            "runtime/win32/archive_vfs.c",
            "runtime/win32/kernel32_shim.c",
            "runtime/win32/steam_dlc_table.h",
            "runtime/win32/steam_dlc_table.c",
            "runtime/win32/steam_api_shim.c",
            "android/app/src/main/java/com/dw8recomp/TrimPolicy.kt",
            "android/app/src/main/java/com/dw8recomp/MainActivity.kt",
            "android/app/src/main/cpp/jni_bridge.cpp",
            "tests/kotlin/TrimPolicyJvmTests.kt",
            "tests/host_mem_vfs_dlc_test.c",
        ]
        for rel in rels:
            _copy_if_exists(REPO_ROOT / rel, root / rel)

    def test_m28_watchdog_and_trim_double_blind(self) -> None:
        self.assertEqual(pb.check_m28_watchdog_level_reclaim_and_trim_guards(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m28_fixture(root)
            self.assertEqual(pb.check_m28_watchdog_level_reclaim_and_trim_guards(root)["status"], "PASS")
            wd_c = root / "runtime/debug/dw8_crash_handler.c"
            wd_c.write_text(wd_c.read_text(encoding="utf-8").replace("g_wd_exempt_cap_ns[8]", "g_wd_exempt_cap_ns[7]"), encoding="utf-8")
            self.assertEqual(pb.check_m28_watchdog_level_reclaim_and_trim_guards(root)["status"], "FAIL")

    def test_m28_com_slab_and_dinput8_double_blind(self) -> None:
        self.assertEqual(pb.check_m28_com_slab_and_dinput8_lock(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m28_fixture(root)
            di = root / "runtime/input/dinput8_shim.c"
            di.write_text(di.read_text(encoding="utf-8").replace("g_di_lock", "g_di_unlocked"), encoding="utf-8")
            self.assertEqual(pb.check_m28_com_slab_and_dinput8_lock(root)["status"], "FAIL")

    def test_m28_vfs_cache_and_shutdown_double_blind(self) -> None:
        self.assertEqual(pb.check_m28_vfs_shutdown_and_lazy_path_cache(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m28_fixture(root)
            vfs = root / "runtime/win32/archive_vfs.c"
            vfs.write_text(vfs.read_text(encoding="utf-8") + "\nstatic dw8_path_cache_slot_t g_path_cache[32768];\n", encoding="utf-8")
            self.assertEqual(pb.check_m28_vfs_shutdown_and_lazy_path_cache(root)["status"], "FAIL")

    def test_m28_steam_dlc_zero_pipe_double_blind(self) -> None:
        self.assertEqual(pb.check_m28_steam_21_dlc_zero_pipe(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m28_fixture(root)
            sh = root / "runtime/win32/steam_api_shim.c"
            sh.write_text(sh.read_text(encoding="utf-8") + "\nstatic int bad_fn(void){int f[2]; return pipe(f);}\n", encoding="utf-8")
            self.assertEqual(pb.check_m28_steam_21_dlc_zero_pipe(root)["status"], "FAIL")


class TestM29AvFaudioGates(unittest.TestCase):
    def _stage_m29_fixture(self, root: Path) -> None:
        rels = [
            "third_party/FAudio/src/FAudio_platform_sdl2.c",
            "host_pc/build_host.sh",
            "tools/android/build_apk.sh",
            "runtime/audio/faudio_backend.c",
            "runtime/audio/xaudio2_shim.c",
            "runtime/video/dshow_shim.c",
            "tools/sim/audit_sim_quality.py",
            "tools/sim/eval_delta_e2000.py",
            "tests/host_dshow_setrate_test.c",
            "tests/host_fmv_colorspace_test.c",
        ]
        for rel in rels:
            _copy_if_exists(REPO_ROOT / rel, root / rel)

    def test_m29_faudio_quantum_and_dev_table_double_blind(self) -> None:
        self.assertEqual(pb.check_m29_faudio_quantum_and_dev_table(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m29_fixture(root)
            self.assertEqual(pb.check_m29_faudio_quantum_and_dev_table(root)["status"], "PASS")

            # Fault 1: stale libFAudio.a missing DW8_AUDIO_QUANTUM string -> MUST FAIL
            fake_lib = root / "build/faudio_x64/libFAudio.a"
            fake_lib.parent.mkdir(parents=True, exist_ok=True)
            fake_lib.write_bytes(b"!<arch>\nstale faudio binary\n")
            self.assertEqual(pb.check_m29_faudio_quantum_and_dev_table(root)["status"], "FAIL")
            fake_lib.write_bytes(b"!<arch>\nDW8_AUDIO_QUANTUM\n")
            self.assertEqual(pb.check_m29_faudio_quantum_and_dev_table(root)["status"], "PASS")

            # Fault 2: re-introduce hardcoded dev_id <= 16u -> MUST FAIL
            fb = root / "runtime/audio/faudio_backend.c"
            fb.write_text(fb.read_text(encoding="utf-8") + "\n// dev_id <= 16u\n", encoding="utf-8")
            self.assertEqual(pb.check_m29_faudio_quantum_and_dev_table(root)["status"], "FAIL")

    def test_m29_bs1770_and_sdl2_aaudio_guard_double_blind(self) -> None:
        self.assertEqual(pb.check_m29_bs1770_and_sdl2_aaudio_guard(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m29_fixture(root)
            self.assertEqual(pb.check_m29_bs1770_and_sdl2_aaudio_guard(root)["status"], "PASS")

            # Fault: Android libSDL2.so contains "SDL AAudio play" -> MUST FAIL
            sdl_p = root / "build/android_arm64/sdl2/lib/libSDL2.so"
            sdl_p.parent.mkdir(parents=True, exist_ok=True)
            sdl_p.write_bytes(b"\x7fELF...SDL AAudio play...\n")
            self.assertEqual(pb.check_m29_bs1770_and_sdl2_aaudio_guard(root)["status"], "FAIL")

    def test_m29_dshow_setrate_and_fmv_colorspace_double_blind(self) -> None:
        self.assertEqual(pb.check_m29_dshow_setrate_and_fmv_colorspace(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m29_fixture(root)
            self.assertEqual(pb.check_m29_dshow_setrate_and_fmv_colorspace(root)["status"], "PASS")

            # Fault: remove graph_reset_clock_anchor_locked(g) from mseek_SetRate -> MUST FAIL
            ds = root / "runtime/video/dshow_shim.c"
            ds.write_text(
                ds.read_text(encoding="utf-8").replace(
                    "graph_reset_clock_anchor_locked(g);",
                    "g->play_start_ns = dshow_now_ns();",
                ),
                encoding="utf-8",
            )
            self.assertEqual(pb.check_m29_dshow_setrate_and_fmv_colorspace(root)["status"], "FAIL")


class TestM210Checks(unittest.TestCase):
    def _stage_m210_fixture(self, root: Path) -> None:
        rels = [
            "android/app/src/main/java/com/dw8recomp/TouchLayoutMath.kt",
            "android/app/src/main/java/com/dw8recomp/TouchOverlayView.kt",
            "android/app/src/main/java/com/dw8recomp/RumbleRouter.kt",
            "android/app/src/main/java/com/dw8recomp/MainActivity.kt",
            "android/app/src/main/cpp/jni_bridge.cpp",
            "runtime/input/sdl_input_backend.h",
            "runtime/input/sdl_input_backend.c",
            "runtime/input/dinput8_shim.c",
            "runtime/d3d9_bridge/ui_glyphs.h",
            "runtime/d3d9_bridge/y700_glyphs.c",
            "runtime/d3d9_bridge/d3d9_shim.c",
            "runtime/core/dispatch.c",
            "runtime/sched/dw8_sched.h",
            "runtime/sched/dw8_sched.c",
            "tools/android/run_kotlin_jvm_tests.sh",
            "tests/host_surface_lease_test.cpp",
            "tests/host_input_rumble_test.c",
            "tests/kotlin/TouchAndRumbleJvmTests.kt",
        ]
        for rel in rels:
            _copy_if_exists(REPO_ROOT / rel, root / rel)

    def test_m210_touch_and_inset_double_blind(self) -> None:
        self.assertEqual(pb.check_m210_touch_single_deadzone_and_inset(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m210_fixture(root)
            self.assertEqual(pb.check_m210_touch_single_deadzone_and_inset(root)["status"], "PASS")
            sh = root / "tools/android/run_kotlin_jvm_tests.sh"
            sh.write_text(sh.read_text(encoding="utf-8").replace("TouchLayoutMath.kt", "Removed.kt"), encoding="utf-8")
            self.assertEqual(pb.check_m210_touch_single_deadzone_and_inset(root)["status"], "FAIL")

    def test_m210_five_glyph_and_cache_double_blind(self) -> None:
        self.assertEqual(pb.check_m210_five_glyph_table_and_256_cache(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m210_fixture(root)
            self.assertEqual(pb.check_m210_five_glyph_table_and_256_cache(root)["status"], "PASS")
            ds = root / "runtime/d3d9_bridge/d3d9_shim.c"
            ds.write_text(ds.read_text(encoding="utf-8").replace("DW8_UI_GLYPH_CACHE_CAP", "128u"), encoding="utf-8")
            self.assertEqual(pb.check_m210_five_glyph_table_and_256_cache(root)["status"], "FAIL")

    def test_m210_rumble_and_trig_z_double_blind(self) -> None:
        self.assertEqual(pb.check_m210_dual_motor_rumble_and_trig_last_wins(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m210_fixture(root)
            self.assertEqual(pb.check_m210_dual_motor_rumble_and_trig_last_wins(root)["status"], "PASS")
            jb = root / "android/app/src/main/cpp/jni_bridge.cpp"
            jb.write_text(jb.read_text(encoding="utf-8").replace("ev->pad_idx", "0"), encoding="utf-8")
            self.assertEqual(pb.check_m210_dual_motor_rumble_and_trig_last_wins(root)["status"], "FAIL")

    def test_m210_surface_resized_double_blind(self) -> None:
        self.assertEqual(pb.check_m210_same_handle_surface_resized(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m210_fixture(root)
            self.assertEqual(pb.check_m210_same_handle_surface_resized(root)["status"], "PASS")
            ma = root / "android/app/src/main/java/com/dw8recomp/MainActivity.kt"
            ma.write_text(ma.read_text(encoding="utf-8").replace("nativeSurfaceResized(width, height)", "// dropped"), encoding="utf-8")
            self.assertEqual(pb.check_m210_same_handle_surface_resized(root)["status"], "FAIL")


class TestM25VertPlusGates(unittest.TestCase):
    def _stage_m25_fixture(self, root: Path) -> None:
        rels = [
            "tests/fixtures/phase_b_cam_probe.json",
            "tools/lift/dw8_lift.py",
            "tools/lift/verify_chunk_equivalence.py",
            "runtime/ktgl_hook/ktgl_hook.h",
            "runtime/ktgl_hook/ktgl_hook.cpp",
            "host_pc/smoke_test.c",
            "tools/shader_lift/sm3_spv_emit.h",
        ]
        for rel in rels:
            _copy_if_exists(REPO_ROOT / rel, root / rel)

    def _valid_visual_report(self, **overrides: object) -> dict:
        rep: dict = {
            "schema": "dw8-m25-dzn-visual-report/v1",
            "display": "Xvfb :99 (3040x1904x24)",
            "vulkan_icd": "/home/xx/.local/y700_sim_dzn/dzn_icd.json",
            "backend": "WSL2_DZN_HW_GPU (RTX 4090 Mesa Dozen)",
            "menu_2d": {
                "S1_boot_menu": {
                    "file": "y700_S1_FMV_BootSave_boot_menu.png",
                    "resolution": "3040x1904",
                    "mean_abs_delta_y_255": 0.012,
                    "pass": True,
                }
            },
            "scene_3d_center_3040x1710": {
                "S3_cutscene_pre": {
                    "file": "y700_S3_XLCombat_VCOMP4_cutscene_pre.png",
                    "output_resolution": "3040x1904",
                    "center_crop_window": [0, 97, 3040, 1807],
                    "center_crop_size": "3040x1710",
                    "ssim_center_3040x1710": 0.985,
                    "unaligned_full_3040x1904_mad_255": 8.4,
                    "top_97px_expanded_non_black_pct": 98.5,
                    "bottom_97px_expanded_non_black_pct": 99.1,
                    "pass": True,
                }
            },
            "overall_pass": True,
        }
        rep.update(overrides)
        return rep

    def test_m25_probe_and_wrapper_wiring_double_blind(self) -> None:
        self.assertEqual(pb.check_m25_cam_probe_and_wrapper_wiring(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m25_fixture(root)
            self.assertEqual(pb.check_m25_cam_probe_and_wrapper_wiring(root)["status"], "PASS")

            # Fault 1: re-introduce obsolete hor_plus_enabled into ktgl_hook.cpp -> MUST FAIL
            kc = root / "runtime/ktgl_hook/ktgl_hook.cpp"
            orig_kc = kc.read_text(encoding="utf-8")
            kc.write_text(orig_kc + "\nstatic int hor_plus_enabled = 0;\n", encoding="utf-8")
            self.assertEqual(pb.check_m25_cam_probe_and_wrapper_wiring(root)["status"], "FAIL")
            kc.write_text(orig_kc, encoding="utf-8")

            # Fault 2: drop 0x00515A60 from DIRECT_CALL_WRAPPERS -> MUST FAIL
            lp = root / "tools/lift/dw8_lift.py"
            orig_lp = lp.read_text(encoding="utf-8")
            lp.write_text(orig_lp.replace("0x00515A60", "0x00515AF0"), encoding="utf-8")
            self.assertEqual(pb.check_m25_cam_probe_and_wrapper_wiring(root)["status"], "FAIL")
            lp.write_text(orig_lp, encoding="utf-8")

            # Fault 3: break 64B push constant redline -> MUST FAIL
            spv = root / "tools/shader_lift/sm3_spv_emit.h"
            orig_spv = spv.read_text(encoding="utf-8")
            spv.write_text(orig_spv.replace("== 64", "== 80"), encoding="utf-8")
            self.assertEqual(pb.check_m25_cam_probe_and_wrapper_wiring(root)["status"], "FAIL")
            spv.write_text(orig_spv, encoding="utf-8")

    def test_m25_relift_equivalence_double_blind(self) -> None:
        vce = pb._load_vce_module(REPO_ROOT)
        self.assertIsNotNone(vce)
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _copy_if_exists(REPO_ROOT / "tools/lift/verify_chunk_equivalence.py", root / "tools/lift/verify_chunk_equivalence.py")
            f1 = "void L_00401000(CPU * __restrict c)\n{\n    c->eax += 1u; /* 00401000: add eax, 1 */\n}\n"
            f2_base = "void L_005158A0(CPU * __restrict c)\n{\n    push32(c, 0x005159A6u); L_00515A60(c); /* 005159A1: call 0x515a60 */\n}\n"
            f2_wrap = "void L_005158A0(CPU * __restrict c)\n{\n    push32(c, 0x005159A6u); dw8_ktgl_cam_persp_wrapper(c); /* 005159A1: call 0x515a60 */\n}\n"
            f3 = "void L_00515A60(CPU * __restrict c)\n{\n    c->eax = c->esi; /* 00515A87: mov eax, esi */\n}\n"
            tbl = (
                '#include "cpu.h"\nconst dw8_func_entry_t g_dw8_lifted_funcs[] = {\n'
                "    { 0x00401000u, L_00401000 },\n"
                "    { 0x005158A0u, L_005158A0 },\n"
                "    { 0x00515A60u, L_00515A60 },\n};\n"
            )
            base_dir = root / "base_chunks"
            base_dir.mkdir()
            (base_dir / "dw8_chunk_000.c").write_text(f1, encoding="utf-8")
            (base_dir / "dw8_chunk_001.c").write_text(f2_base, encoding="utf-8")
            (base_dir / "dw8_chunk_002.c").write_text(f3, encoding="utf-8")
            (base_dir / "dw8_lifted_table.c").write_text(tbl, encoding="utf-8")
            snap_p = root / "m25_pre.json"
            snap_p.write_text(json.dumps(vce.build_snapshot(base_dir, archive_path=None, expected_count=3)), encoding="utf-8")

            cur_dir = root / "generated" / "chunks"
            cur_dir.mkdir(parents=True)
            (cur_dir / "dw8_lifted_decls.h").write_text("extern void dw8_ktgl_cam_persp_wrapper(CPU *c);\n", encoding="utf-8")
            (cur_dir / "dw8_chunk_000.c").write_text(f1, encoding="utf-8")
            (cur_dir / "dw8_chunk_001.c").write_text(f2_wrap, encoding="utf-8")
            (cur_dir / "dw8_chunk_002.c").write_text(f3, encoding="utf-8")
            (cur_dir / "dw8_lifted_table.c").write_text(tbl, encoding="utf-8")

            # Positive control: identical chunk boundaries + wrapper call site -> PASS
            ok_res = pb.check_m25_relift_25899_equivalence(
                root, baseline_snapshot_path=snap_p, expected_funcs=3, require_archive=False
            )
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            # Fault 1: chunk boundary drift (L_00401000 & L_005158A0 swapped chunks) -> MUST FAIL
            (cur_dir / "dw8_chunk_000.c").write_text(f2_wrap, encoding="utf-8")
            (cur_dir / "dw8_chunk_001.c").write_text(f1, encoding="utf-8")
            drift_res = pb.check_m25_relift_25899_equivalence(
                root, baseline_snapshot_path=snap_p, expected_funcs=3, require_archive=False
            )
            self.assertEqual(drift_res["status"], "FAIL")
            self.assertIn("chunk boundary drift", drift_res["detail"])

            # Fault 2: untouched function L_00401000 mutated -> MUST FAIL
            (cur_dir / "dw8_chunk_000.c").write_text(f1.replace("1u", "2u"), encoding="utf-8")
            (cur_dir / "dw8_chunk_001.c").write_text(f2_wrap, encoding="utf-8")
            mut_res = pb.check_m25_relift_25899_equivalence(
                root, baseline_snapshot_path=snap_p, expected_funcs=3, require_archive=False
            )
            self.assertEqual(mut_res["status"], "FAIL")
            self.assertIn("L_00401000", mut_res["detail"])

    def test_m25_dzn_ssim_menu2d_and_vvl_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            vis_p = root / "m25_dzn_visual_report.json"
            vvl_p = root / "vvl_summary.json"
            vis_p.write_text(json.dumps(self._valid_visual_report()), encoding="utf-8")
            vvl_p.write_text(
                json.dumps({"results": [{"id": "S7_LavapipeVVL_StrictAudit", "status": "PASS", "metrics": {"vuid_errors": 0, "sim_violations": 0}}]}),
                encoding="utf-8",
            )
            # Positive control
            ok_res = pb.check_m25_dzn_ssim_menu2d_and_vvl(root, visual_report_path=vis_p, vvl_summary_path=vvl_p)
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            # Fault 1: WSLg :0 instead of Xvfb :99 -> MUST FAIL
            vis_p.write_text(json.dumps(self._valid_visual_report(display=":0 (1470x923)")), encoding="utf-8")
            self.assertEqual(pb.check_m25_dzn_ssim_menu2d_and_vvl(root, visual_report_path=vis_p, vvl_summary_path=vvl_p)["status"], "FAIL")

            # Fault 2: center 3040x1710 SSIM < 0.95 -> MUST FAIL
            bad_ssim = self._valid_visual_report()
            bad_ssim["scene_3d_center_3040x1710"]["S3_cutscene_pre"]["ssim_center_3040x1710"] = 0.89
            vis_p.write_text(json.dumps(bad_ssim), encoding="utf-8")
            self.assertEqual(pb.check_m25_dzn_ssim_menu2d_and_vvl(root, visual_report_path=vis_p, vvl_summary_path=vvl_p)["status"], "FAIL")

            # Fault 3: MENU_2D |ΔY| >= 2/255 -> MUST FAIL
            bad_menu = self._valid_visual_report()
            bad_menu["menu_2d"]["S1_boot_menu"]["mean_abs_delta_y_255"] = 2.4
            vis_p.write_text(json.dumps(bad_menu), encoding="utf-8")
            self.assertEqual(pb.check_m25_dzn_ssim_menu2d_and_vvl(root, visual_report_path=vis_p, vvl_summary_path=vvl_p)["status"], "FAIL")

            # Fault 4: Vert+ no-op (unaligned_full_3040x1904_mad_255 == 0.0) or black letterbox bars -> MUST FAIL
            bad_noop = self._valid_visual_report()
            bad_noop["scene_3d_center_3040x1710"]["S3_cutscene_pre"]["unaligned_full_3040x1904_mad_255"] = 0.0
            vis_p.write_text(json.dumps(bad_noop), encoding="utf-8")
            self.assertEqual(pb.check_m25_dzn_ssim_menu2d_and_vvl(root, visual_report_path=vis_p, vvl_summary_path=vvl_p)["status"], "FAIL")

            # Fault 5: VVL VUID > 0 -> MUST FAIL
            vis_p.write_text(json.dumps(self._valid_visual_report()), encoding="utf-8")
            vvl_p.write_text(
                json.dumps({"results": [{"id": "S7_LavapipeVVL_StrictAudit", "status": "PASS", "metrics": {"vuid_errors": 1, "sim_violations": 0}}]}),
                encoding="utf-8",
            )
            self.assertEqual(pb.check_m25_dzn_ssim_menu2d_and_vvl(root, visual_report_path=vis_p, vvl_summary_path=vvl_p)["status"], "FAIL")


class TestM24PsoPrewarmGates(unittest.TestCase):
    def _stage_m24_fixture(self, root: Path) -> None:
        _stage_source_table_fixture(root)
        rels = [
            "runtime/vk_adreno/vk_pso_prewarm.h",
            "runtime/vk_adreno/vk_pso_prewarm.cpp",
            "runtime/vk_adreno/vk_adreno_internal.h",
            "runtime/vk_adreno/vk_adreno_core.cpp",
            "runtime/vk_adreno/vk_adreno_ops.cpp",
            "tools/shader_lift/sm3_spv_emit.h",
            "tools/sim/merge_prewarm_caches.py",
            "tests/host_pso_prewarm_test.cpp",
        ]
        for rel in rels:
            _copy_if_exists(REPO_ROOT / rel, root / rel)

    def _valid_m24_report(self, **overrides: object) -> dict:
        rep: dict = {
            "schema": "dw8-m24-pso-prewarm-report/v1",
            "driver_version": "0x06402008",
            "uuid_flip_self_heal_pass": True,
            "watchdog_pso_prewarm_exempt_pass": True,
            "out_of_lock_verified": True,
            "parallel_1t_ms": 210.0,
            "parallel_6t_ms": 52.0,
            "parallel_6t_speedup_x": 4.038,
            "user_learned_bad_tail_truncation_pass": True,
            "wave1_pso_misses": 4,
            "wave2_pso_misses": 0,
            "pre_compact_bytes": 8726400,
            "post_compact_bytes": 6868,
            "vuid_errors": 0,
        }
        rep.update(overrides)
        return rep

    def test_m24_registry_and_frozen_formats_double_blind(self) -> None:
        res_real = pb.check_m24_three_way_registry_and_frozen_formats(REPO_ROOT)
        self.assertEqual(res_real["status"], "PASS", res_real["detail"])
        self.assertIn("synced=38", res_real["detail"])

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._stage_m24_fixture(root)
            self.assertEqual(pb.check_m24_three_way_registry_and_frozen_formats(root)["status"], "PASS")

            # Fault 1: drop vk_pso_prewarm.cpp from build_apk.sh PGO_CXX_SRCS -> MUST FAIL (RT-03)
            apk = root / "tools/android/build_apk.sh"
            orig_apk = apk.read_text(encoding="utf-8")
            apk.write_text(orig_apk.replace('"runtime/vk_adreno/vk_pso_prewarm.cpp"\n', ""), encoding="utf-8")
            self.assertEqual(pb.check_m24_three_way_registry_and_frozen_formats(root)["status"], "FAIL")
            apk.write_text(orig_apk, encoding="utf-8")

            # Fault 2: add forbidden Stretch gen_pso_recipes.py -> MUST FAIL (RT-12)
            stretch_p = root / "tools/shader_lift/gen_pso_recipes.py"
            stretch_p.write_text("# forbidden stretch\n", encoding="utf-8")
            self.assertEqual(pb.check_m24_three_way_registry_and_frozen_formats(root)["status"], "FAIL")
            stretch_p.unlink()

            # Fault 3: bump .dw8spv version to 3u -> MUST FAIL (RT-02)
            spv_h = root / "tools/shader_lift/sm3_spv_emit.h"
            orig_spv = spv_h.read_text(encoding="utf-8")
            mut_spv = re.sub(r"(#\s*define\s+DW8_SPV_CACHE_VERSION\s+)2u\b", r"\g<1>3u", orig_spv)
            self.assertNotEqual(mut_spv, orig_spv)
            spv_h.write_text(mut_spv, encoding="utf-8")
            self.assertEqual(pb.check_m24_three_way_registry_and_frozen_formats(root)["status"], "FAIL")
            spv_h.write_text(orig_spv, encoding="utf-8")

            # Fault 4: mutate frozen 64B "D8V2" PsoKey size or magic -> MUST FAIL (RT-06)
            int_h = root / "runtime/vk_adreno/vk_adreno_internal.h"
            orig_int = int_h.read_text(encoding="utf-8")
            int_h.write_text(orig_int.replace("0x32563844u", "0x33563844u"), encoding="utf-8")
            self.assertEqual(pb.check_m24_three_way_registry_and_frozen_formats(root)["status"], "FAIL")
            int_h.write_text(orig_int, encoding="utf-8")

            # Fault 5: remove DW8_WD_EXEMPT_PSO_PREWARM or atomic_file.h from vk_pso_prewarm.cpp -> MUST FAIL
            pc = root / "runtime/vk_adreno/vk_pso_prewarm.cpp"
            orig_pc = pc.read_text(encoding="utf-8")
            pc.write_text(orig_pc.replace("DW8_WD_EXEMPT_PSO_PREWARM", "0u"), encoding="utf-8")
            self.assertEqual(pb.check_m24_three_way_registry_and_frozen_formats(root)["status"], "FAIL")
            pc.write_text(orig_pc.replace("dw8_atomic_write_file", "raw_write_forbidden"), encoding="utf-8")
            self.assertEqual(pb.check_m24_three_way_registry_and_frozen_formats(root)["status"], "FAIL")
            pc.write_text(orig_pc, encoding="utf-8")

    def test_m24_merge_prewarm_user_learned_double_blind(self) -> None:
        self.assertEqual(pb.check_m24_merge_prewarm_user_learned_crc32c(REPO_ROOT)["status"], "PASS")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            mp_dst = root / "tools/sim/merge_prewarm_caches.py"
            _copy_if_exists(REPO_ROOT / "tools/sim/merge_prewarm_caches.py", mp_dst)
            self.assertEqual(pb.check_m24_merge_prewarm_user_learned_crc32c(root)["status"], "PASS")

            # Fault 1: wrong CRC polynomial (CRC32 IEEE 0xEDB88320 instead of Castagnoli 0x82F63B78) -> MUST FAIL
            orig_mp = mp_dst.read_text(encoding="utf-8")
            mp_dst.write_text(orig_mp.replace("0x82F63B78", "0xEDB88320"), encoding="utf-8")
            self.assertEqual(pb.check_m24_merge_prewarm_user_learned_crc32c(root)["status"], "FAIL")

            # Fault 2: strict mode silently ignores bad_tail -> MUST FAIL
            mp_dst.write_text(orig_mp.replace("if strict and ul_bad_tail:", "if False:"), encoding="utf-8")
            self.assertEqual(pb.check_m24_merge_prewarm_user_learned_crc32c(root)["status"], "FAIL")
            mp_dst.write_text(orig_mp, encoding="utf-8")

    def test_m24_live_report_and_vvl_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _copy_if_exists(REPO_ROOT / "tests/host_pso_prewarm_test.cpp", root / "tests/host_pso_prewarm_test.cpp")
            rep_p = root / "m24_pso_prewarm_report.json"
            vvl_p = root / "vvl_summary.json"
            rep_p.write_text(json.dumps(self._valid_m24_report()), encoding="utf-8")
            vvl_p.write_text(
                json.dumps({"results": [{"id": "S7_LavapipeVVL_StrictAudit", "status": "PASS", "metrics": {"vuid_errors": 0, "sim_violations": 0}}]}),
                encoding="utf-8",
            )
            # Positive control
            ok_res = pb.check_m24_live_lavapipe_prewarm_speedup_and_self_heal(
                root, report_path=rep_p, vvl_summary_path=vvl_p, run_live_binary=False
            )
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            # Fault 1: 6-thread speedup < 3.0x -> MUST FAIL
            rep_p.write_text(json.dumps(self._valid_m24_report(parallel_6t_speedup_x=2.45)), encoding="utf-8")
            self.assertEqual(
                pb.check_m24_live_lavapipe_prewarm_speedup_and_self_heal(root, report_path=rep_p, vvl_summary_path=vvl_p, run_live_binary=False)["status"],
                "FAIL",
            )

            # Fault 2: Wave 2 pso_misses != 0 -> MUST FAIL
            rep_p.write_text(json.dumps(self._valid_m24_report(wave2_pso_misses=1)), encoding="utf-8")
            self.assertEqual(
                pb.check_m24_live_lavapipe_prewarm_speedup_and_self_heal(root, report_path=rep_p, vvl_summary_path=vvl_p, run_live_binary=False)["status"],
                "FAIL",
            )

            # Fault 3: UUID-flip self-heal or out-of-lock or watchdog exemption false -> MUST FAIL
            for bkey in ("uuid_flip_self_heal_pass", "watchdog_pso_prewarm_exempt_pass", "out_of_lock_verified"):
                rep_p.write_text(json.dumps(self._valid_m24_report(**{bkey: False})), encoding="utf-8")
                self.assertEqual(
                    pb.check_m24_live_lavapipe_prewarm_speedup_and_self_heal(root, report_path=rep_p, vvl_summary_path=vvl_p, run_live_binary=False)["status"],
                    "FAIL",
                )

            # Fault 4: pre_compact_bytes <= 8 MiB -> MUST FAIL
            rep_p.write_text(json.dumps(self._valid_m24_report(pre_compact_bytes=1048576)), encoding="utf-8")
            self.assertEqual(
                pb.check_m24_live_lavapipe_prewarm_speedup_and_self_heal(root, report_path=rep_p, vvl_summary_path=vvl_p, run_live_binary=False)["status"],
                "FAIL",
            )

            # Fault 5: VUID > 0 in report or VVL summary -> MUST FAIL
            rep_p.write_text(json.dumps(self._valid_m24_report(vuid_errors=1)), encoding="utf-8")
            self.assertEqual(
                pb.check_m24_live_lavapipe_prewarm_speedup_and_self_heal(root, report_path=rep_p, vvl_summary_path=vvl_p, run_live_binary=False)["status"],
                "FAIL",
            )
            rep_p.write_text(json.dumps(self._valid_m24_report()), encoding="utf-8")
            vvl_p.write_text(
                json.dumps({"results": [{"id": "S7_LavapipeVVL_StrictAudit", "status": "PASS", "metrics": {"vuid_errors": 2, "sim_violations": 0}}]}),
                encoding="utf-8",
            )
            self.assertEqual(
                pb.check_m24_live_lavapipe_prewarm_speedup_and_self_heal(root, report_path=rep_p, vvl_summary_path=vvl_p, run_live_binary=False)["status"],
                "FAIL",
            )


class TestM211JointSignoffGates(unittest.TestCase):
    def _build_minimal_spv(self, include_f16: bool = False) -> bytes:
        # Valid minimal SPIR-V header (5 words) + optional OpTypeFloat 16 (opcode=22, wc=3, id=1, width=16)
        words = [0x07230203, 0x00010600, 0, 2, 0]
        if include_f16:
            words.extend([(3 << 16) | 22, 1, 16])
        return struct.pack(f"<{len(words)}I", *words)

    def _write_prewarm_fixture(
        self,
        root: Path,
        count: int = 1037,
        opt_hash: int = 0x35B791AB,
        include_f16: bool = False,
        pso_magic: int = 0x32563844,
        cube_relaxed: int = 0,
    ) -> Tuple[Path, Path]:
        _copy_if_exists(REPO_ROOT / "tools/sim/merge_prewarm_caches.py", root / "tools/sim/merge_prewarm_caches.py")
        pw = root / "build/android_arm64/prewarm"
        pw.mkdir(parents=True, exist_ok=True)
        spv_bytes = self._build_minimal_spv(include_f16=include_f16)
        hdr = struct.pack("<IIII", 0x56505338, 2, 0x8034A01F, count)
        tbl_end = 16 + count * 64
        tbl = []
        blobs = []
        off = tbl_end
        for i in range(count):
            tbl.append(struct.pack("<Q13I4x", i + 1, opt_hash, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, off, len(spv_bytes) // 4))
            blobs.append(spv_bytes)
            off += len(spv_bytes)
        (pw / "shaders_v1.dw8spv").write_bytes(b"".join([hdr, *tbl, *blobs]))
        pk = struct.pack("<QQ12I", 0x101, 0x202, 0xAA, 3, 44, 0, 0, 0, 1, 129, 0, 0, 7, 0)
        pso = struct.pack("<III", pso_magic, 0x8034A01F, 1) + pk + struct.pack("<II", 0x52544156, 0)
        (pw / "pso_manifest_0x8034A01F.dw8vk").write_bytes(pso)
        log_p = root / "m211_shader_lift_emit.log"
        log_p.write_text(
            f"[verify-dir] dir: total={count} ok={count} errors=0 | opt_hash=0x35B791AB op_type_float16={1 if include_f16 else 0} cube_ps=68 cube_ps_relaxed={cube_relaxed}\n",
            encoding="utf-8",
        )
        return pw, log_p

    def _valid_matrix_summary(self) -> dict:
        def shard(sid: str, pk: int, miss: int, vuid: int = 0, viol: int = 0, prem: bool = False) -> dict:
            return {
                "id": sid,
                "status": "PASS",
                "reason": "",
                "parsed": {
                    "peak_draws": pk,
                    "max_pso_misses": miss,
                    "max_vuid": vuid,
                    "max_sim_viol": viol,
                    "premature_exit": prem,
                },
            }

        return {
            "overall_pass": True,
            "verdict": {"overall_pass": True, "blocking_reasons": []},
            "vvl_scenario_mapping": {
                "sim_kit_profile_id": "S7_LavapipeVVL_StrictAudit",
                "matrix_scenario_id": "S9_LavapipeVVL_StrictAudit",
            },
            "merged_cache": {"corrupt_entries": 0},
            "fast_track": [shard("S9_LavapipeVVL_StrictAudit", 61, 0)],
            "wave1": [shard("S3_XLCombat_VCOMP4", 2340, 120)],
            "wave2": [shard("S3_XLCombat_VCOMP4", 2250, 0)],
            "audit": {
                "wavs": [{"file": "S3.wav", "pass": True, "clipped_samples": 0, "true_peak_dbtp": -1.5}],
                "budget": {"est_adreno_gpu_ms": 12.96, "est_power_w": 8.60, "est_y700_p99_ms": 14.96},
            },
        }

    def test_m211_milestone_hooks_contains_all_13(self) -> None:
        expected = ["M2.0", "M2.1", "M2.2", "M2.3", "M2.4", "M2.5", "M2.6a", "M2.6b", "M2.7", "M2.8", "M2.9", "M2.10", "M2.11"]
        self.assertEqual(len(pb.MILESTONE_HOOKS), 13)
        for m in expected:
            self.assertIn(m, pb.MILESTONE_HOOKS)

    def test_m211_prewarm_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            pw, lp = self._write_prewarm_fixture(root)
            res = pb.check_m211_prewarm_v2_and_d8v2_manifests(root, prewarm_dir=pw, lift_log_path=lp)
            self.assertEqual(res["status"], "PASS", res["detail"])

            # Fault 1: shader count < 1037 -> FAIL
            pw1, lp1 = self._write_prewarm_fixture(root / "f1", count=950)
            self.assertEqual(pb.check_m211_prewarm_v2_and_d8v2_manifests(root / "f1", prewarm_dir=pw1, lift_log_path=lp1)["status"], "FAIL")

            # Fault 2: options_hash32 == 0 -> FAIL
            pw2, lp2 = self._write_prewarm_fixture(root / "f2", opt_hash=0)
            self.assertEqual(pb.check_m211_prewarm_v2_and_d8v2_manifests(root / "f2", prewarm_dir=pw2, lift_log_path=lp2)["status"], "FAIL")

            # Fault 3: OpTypeFloat 16 present -> FAIL
            pw3, lp3 = self._write_prewarm_fixture(root / "f3", include_f16=True)
            self.assertEqual(pb.check_m211_prewarm_v2_and_d8v2_manifests(root / "f3", prewarm_dir=pw3, lift_log_path=lp3)["status"], "FAIL")

            # Fault 4: legacy PSO magic instead of D8V2 -> FAIL
            pw4, lp4 = self._write_prewarm_fixture(root / "f4", pso_magic=0x31563844)
            self.assertEqual(pb.check_m211_prewarm_v2_and_d8v2_manifests(root / "f4", prewarm_dir=pw4, lift_log_path=lp4)["status"], "FAIL")

            # Fault 5: cube_ps_relaxed > 0 -> FAIL
            pw5, lp5 = self._write_prewarm_fixture(root / "f5", cube_relaxed=2)
            self.assertEqual(pb.check_m211_prewarm_v2_and_d8v2_manifests(root / "f5", prewarm_dir=pw5, lift_log_path=lp5)["status"], "FAIL")

    def test_m211_matrix_and_perf_double_blind(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            ms_p = root / "matrix_summary.json"
            pb_p = root / "phase_b_perf_baseline.json"
            s3_p = root / "s3_current.json"
            vvl_p = root / "vvl.json"
            pb_p.write_text(json.dumps(_valid_perf_baseline()), encoding="utf-8")
            s3_p.write_text(json.dumps({"prod_plus_enc_cpu_ms": 58.1}), encoding="utf-8")
            vvl_p.write_text(
                json.dumps({"results": [{"id": "S7_LavapipeVVL_StrictAudit", "status": "PASS", "metrics": {"vuid_errors": 0, "sim_violations": 0}}]}),
                encoding="utf-8",
            )
            ms_p.write_text(json.dumps(self._valid_matrix_summary()), encoding="utf-8")
            ok_res = pb.check_m211_matrix_dual_wave_and_perf_signoff(root, ms_p, pb_p, s3_p, vvl_p)
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            # Fault 1: wave2 pso_misses != 0 -> FAIL
            bad = self._valid_matrix_summary()
            bad["wave2"][0]["parsed"]["max_pso_misses"] = 1
            ms_p.write_text(json.dumps(bad), encoding="utf-8")
            self.assertEqual(pb.check_m211_matrix_dual_wave_and_perf_signoff(root, ms_p, pb_p, s3_p, vvl_p)["status"], "FAIL")

            # Fault 2: wave2 peak ratio < 0.70 -> FAIL
            bad = self._valid_matrix_summary()
            bad["wave2"][0]["parsed"]["peak_draws"] = 1500
            ms_p.write_text(json.dumps(bad), encoding="utf-8")
            self.assertEqual(pb.check_m211_matrix_dual_wave_and_perf_signoff(root, ms_p, pb_p, s3_p, vvl_p)["status"], "FAIL")

            # Fault 3: S3 gpu > +2% -> FAIL
            bad = self._valid_matrix_summary()
            bad["audit"]["budget"]["est_adreno_gpu_ms"] = 13.50
            ms_p.write_text(json.dumps(bad), encoding="utf-8")
            self.assertEqual(pb.check_m211_matrix_dual_wave_and_perf_signoff(root, ms_p, pb_p, s3_p, vvl_p)["status"], "FAIL")

            # Fault 4: WAV true peak > -1.0 dBTP -> FAIL
            bad = self._valid_matrix_summary()
            bad["audit"]["wavs"][0]["true_peak_dbtp"] = -0.5
            ms_p.write_text(json.dumps(bad), encoding="utf-8")
            self.assertEqual(pb.check_m211_matrix_dual_wave_and_perf_signoff(root, ms_p, pb_p, s3_p, vvl_p)["status"], "FAIL")

            # Fault 5: S3 prod+enc > +3% -> FAIL
            ms_p.write_text(json.dumps(self._valid_matrix_summary()), encoding="utf-8")
            s3_p.write_text(json.dumps({"prod_plus_enc_cpu_ms": 60.0}), encoding="utf-8")
            self.assertEqual(pb.check_m211_matrix_dual_wave_and_perf_signoff(root, ms_p, pb_p, s3_p, vvl_p)["status"], "FAIL")

            # Fault 6: battery DRS2 >= 7.0 W (S3 watts 8.9 -> 8.9 - 1.8651 = 7.035 W) -> FAIL
            s3_p.write_text(json.dumps({"prod_plus_enc_cpu_ms": 57.75}), encoding="utf-8")
            bad = self._valid_matrix_summary()
            bad["audit"]["budget"]["est_power_w"] = 8.90
            ms_p.write_text(json.dumps(bad), encoding="utf-8")
            self.assertEqual(pb.check_m211_matrix_dual_wave_and_perf_signoff(root, ms_p, pb_p, s3_p, vvl_p)["status"], "FAIL")

    def test_m211_dual_apks_m164b_double_blind(self) -> None:
        bid = "a" * 40
        cert = "b" * 64
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sym = root / "symbols"
            (sym / bid).mkdir(parents=True)
            (sym / "LATEST_RELEASE_BOLT_BUILD_ID").write_text(bid + "\n", encoding="utf-8")
            (sym / bid / "meta.json").write_text(
                json.dumps({"build_id": bid, "variant": "release", "bolt_enabled": True, "bolt_mode": "functions"}),
                encoding="utf-8",
            )
            qdir = root / "m164b"
            (qdir / "segv_diag").mkdir(parents=True)
            (qdir / "poison_diag").mkdir(parents=True)
            (qdir / "bolt_sym.txt").write_text(f"build_id={bid}\n", encoding="utf-8")
            (qdir / "segv_diag" / "crash_1.txt").write_text("x28_is_guest_base=1\n", encoding="utf-8")
            (qdir / "poison_diag" / "crash_2.txt").write_text("x28_is_guest_base=0\n", encoding="utf-8")
            rel_apk = root / "rel.apk"
            dbg_apk = root / "dbg.apk"
            rel_apk.write_bytes(b"APK_REL")
            dbg_apk.write_bytes(b"APK_DBG")
            cert_p = root / "cert.txt"
            cert_p.write_text(cert + "\n", encoding="utf-8")
            common_log = (
                "[gate 2/9] check_arm64_isa.sh (SVE=0 MOPS=0 CSSC=0): PASS\n"
                "[gate 3/9] check_x28_abi.py (Gate A L_* + Gate B + Gate C): PASS\n"
                "[check_jni_exports] PASS: exact 1:1 bidirectional match (36 symbol(s))\n"
                f"[gate 8/9] Signer #1 SHA-256 matches anchor: {cert}\n"
            )
            rel_log = root / "rel.log"
            dbg_log = root / "dbg.log"
            rel_log.write_text(
                common_log
                + f"[gate 6/9] NT_GNU_BUILD_ID match (bolt == staged): {bid}\n"
                + "[gate 7/9] llvm-symbolizer (functions:hot1)\n[gate 7/9] llvm-symbolizer (functions:hot2)\n",
                encoding="utf-8",
            )
            dbg_log.write_text(common_log + "[gate 9/9] debug-repro packaging integrity (HWASan + debuggable + wrap.sh 0755): PASS\n", encoding="utf-8")

            ok = pb.check_m211_dual_apks_m164b_and_docs(
                root, sym, qdir, rel_apk, dbg_apk, rel_log, dbg_log, cert_p, check_docs=False
            )
            self.assertEqual(ok["status"], "PASS", ok["detail"])

            # Fault 1: m164b build_id drift -> FAIL
            (qdir / "bolt_sym.txt").write_text("build_id=" + ("c" * 40) + "\n", encoding="utf-8")
            self.assertEqual(
                pb.check_m211_dual_apks_m164b_and_docs(root, sym, qdir, rel_apk, dbg_apk, rel_log, dbg_log, cert_p, check_docs=False)["status"],
                "FAIL",
            )
            (qdir / "bolt_sym.txt").write_text(f"build_id={bid}\n", encoding="utf-8")

            # Fault 2: bad cert SHA-256 in debug-repro log -> FAIL
            dbg_log.write_text(dbg_log.read_text(encoding="utf-8").replace(cert, "d" * 64), encoding="utf-8")
            self.assertEqual(
                pb.check_m211_dual_apks_m164b_and_docs(root, sym, qdir, rel_apk, dbg_apk, rel_log, dbg_log, cert_p, check_docs=False)["status"],
                "FAIL",
            )


class TestVerdictSchemaAndHooks(unittest.TestCase):
    def test_unimplemented_milestone_fails_not_faked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_p = Path(td) / "verdict.json"
            vp = Path(td) / "pa.json"
            vp.write_text(json.dumps(_valid_phase_a_verdict()), encoding="utf-8")
            verdict = pb.run_phase_b_gates(
                repo_root=REPO_ROOT,
                phase_a_verdict_path=vp,
                out_path=out_p,
                milestones_requested=["M2.99"],
                sim_kit=None,
            )
            self.assertEqual(verdict["schema_version"], "dw8-phase-b-gate-verdict/v1")
            self.assertIs(verdict["overall_pass"], False)
            self.assertEqual(len(verdict["checks"]), 1)
            self.assertIn(verdict["checks"][0]["scope_tier"], ("core", "rescoped", "stretch"))
            self.assertEqual(verdict["checks"][0]["status"], "FAIL")


if __name__ == "__main__":
    unittest.main()
