#!/usr/bin/env python3
"""
tools/sim/test_phase_c_gates.py

Double-blind D-08 unit test suite for Phase C M3.0 gate infrastructure:
  - Fault Injection (100% caught -> FAIL / non-zero exit):
      (a) All 5 forbidden test symbol prefixes (dw8_det_, dw8_mem_scan_,
          dw8_nav_, dw8_cheat_, dw8_combat_) in symbol lists AND real
          compiled ELF .so files.
      (b) DW8_TEST_AUTOMATION=1 / non-0 passed to tools/android/build_apk.sh
          (--variant release and --variant debug-repro), deprecated macro
          aliases, missing CMakeLists.txt Android guard, and invalid Host value.
      (c) Tampered three-way source tables (dropped source, rogue
          host_pc/dw8_*.c synced to all 3 tables, rogue entry in PGO_C_SRCS).
      (d) Unimplemented milestones M3.1..M3.12 honestly fail as NOT_IMPLEMENTED.
  - Positive Control (0 false positives -> PASS):
      - Clean synthetic ELF .so -> PASS.
      - Real existing Android .so under ~/workspace/dw8-recomp/build/ -> PASS.
      - Clean DW8_TEST_AUTOMATION=0 -> PASS on both release & debug-repro.
      - Real repository three-way source table & RT-C08 guard -> PASS.
"""

from __future__ import annotations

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
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import run_phase_b_all_gates as pb  # noqa: E402
import run_phase_c_all_gates as pc  # noqa: E402


def _copy_if_exists(src: Path, dst: Path) -> None:
    if src.is_file():
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)


def _stage_source_table_fixture(root: Path) -> None:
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
        "android/app/src/main/cpp/CMakeLists.txt",
    ]
    for rel in files:
        _copy_if_exists(REPO_ROOT / rel, root / rel)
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


class TestForbiddenSymbolAudit(unittest.TestCase):
    def test_all_five_prefixes_caught_in_nm_output(self) -> None:
        base_nm = (
            "0000000000001000 T dw8_runtime_init\n"
            "0000000000001040 t helper_internal\n"
            "                 U malloc\n"
        )
        hits0, total0 = pc.scan_symbol_lines_for_forbidden_test_symbols(base_nm)
        self.assertEqual(hits0, [])
        self.assertEqual(total0, 3)

        for sym_type, pfx in zip(("T", "D", "t", "W", "U"), pc.FORBIDDEN_TEST_SYMBOL_PREFIXES):
            bad_sym = f"{pfx}fault_probe"
            addr = "                " if sym_type == "U" else "0000000000002000"
            mutated = base_nm + f"{addr} {sym_type} {bad_sym}\n"
            hits, total = pc.scan_symbol_lines_for_forbidden_test_symbols(mutated)
            self.assertEqual(hits, [bad_sym], f"failed to catch {bad_sym}")
            self.assertEqual(total, 4)

    def test_mangled_and_underscored_symbols_caught(self) -> None:
        nm_out = (
            "0000000000001000 T _dw8_det_tick\n"
            "0000000000001100 T _Z15dw8_combat_stepv\n"
            "0000000000001200 T benign_symbol\n"
        )
        hits, total = pc.scan_symbol_lines_for_forbidden_test_symbols(nm_out)
        self.assertEqual(total, 3)
        self.assertEqual(hits, ["_Z15dw8_combat_stepv", "_dw8_det_tick"])

    def test_empty_nm_output_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fake_so = Path(td) / "empty.so"
            fake_so.write_bytes(b"\x7fELF")
            fake_nm = Path(td) / "fake_nm.sh"
            fake_nm.write_text("#!/usr/bin/env bash\nexit 0\n", encoding="utf-8")
            fake_nm.chmod(0o755)
            res = pc.check_android_so_zero_test_symbols(so_path=fake_so, nm_bin=str(fake_nm))
            self.assertEqual(res["status"], "FAIL")
            self.assertIn("0 symbols", res["detail"])

    def test_real_compiled_elf_so_injection_and_clean_control(self) -> None:
        clang = shutil.which("clang")
        nm = pc._find_nm_tool()
        if not clang or not nm:
            self.skipTest("clang or llvm-nm/nm not available")

        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            clean_c = d / "clean.c"
            clean_so = d / "libclean.so"
            clean_c.write_text("int dw8_ok_entry(int x) { return x + 1; }\n", encoding="utf-8")
            subprocess.run([clang, "-shared", "-fPIC", str(clean_c), "-o", str(clean_so)], check=True)
            ok_res = pc.check_android_so_zero_test_symbols(so_path=clean_so, nm_bin=nm)
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            for pfx in pc.FORBIDDEN_TEST_SYMBOL_PREFIXES:
                fn = f"{pfx}injected"
                bad_c = d / f"{fn}.c"
                bad_so = d / f"lib{fn}.so"
                bad_c.write_text(f"int {fn}(void) {{ return 42; }}\n", encoding="utf-8")
                subprocess.run([clang, "-shared", "-fPIC", str(bad_c), "-o", str(bad_so)], check=True)
                bad_res = pc.check_android_so_zero_test_symbols(so_path=bad_so, nm_bin=nm)
                self.assertEqual(bad_res["status"], "FAIL", f"{fn} slipped past symbol audit")
                self.assertIn(fn, bad_res["detail"])

    def test_real_existing_android_so_positive_control(self) -> None:
        cands = pc._resolve_android_so_candidates(REPO_ROOT)
        if not cands:
            self.skipTest("no built Android libdw8recomp.so present in this workspace")
        res = pc.check_android_so_zero_test_symbols(repo_root=REPO_ROOT)
        self.assertEqual(res["status"], "PASS", res["detail"])
        self.assertIn("hits=0", res["detail"])


class TestAutomationMacroGuard(unittest.TestCase):
    def test_build_apk_hard_rejects_nonzero_and_accepts_zero(self) -> None:
        bash = shutil.which("bash")
        if not bash:
            self.skipTest("bash not available")
        build_apk = REPO_ROOT / "tools" / "android" / "build_apk.sh"

        # Real full invocation without --check-automation-guard MUST fail immediately on DW8_TEST_AUTOMATION=1
        env1 = dict(os.environ)
        env1["DW8_TEST_AUTOMATION"] = "1"
        r_direct = subprocess.run(
            [bash, str(build_apk), "--variant", "release"],
            env=env1, cwd=str(REPO_ROOT), capture_output=True, text=True, check=False,
        )
        self.assertNotEqual(r_direct.returncode, 0)
        self.assertIn("RT-C08", r_direct.stderr)

        for variant in ("release", "debug-repro"):
            for bad_val in ("1", "on", "true", "yes"):
                env_bad = dict(os.environ)
                env_bad["DW8_TEST_AUTOMATION"] = bad_val
                rb = subprocess.run(
                    [bash, str(build_apk), "--variant", variant, "--check-automation-guard"],
                    env=env_bad, cwd=str(REPO_ROOT), capture_output=True, text=True, check=False,
                )
                self.assertNotEqual(rb.returncode, 0, f"{variant} accepted DW8_TEST_AUTOMATION={bad_val}")
                self.assertIn("RT-C08", rb.stderr)

            env_ok = dict(os.environ)
            env_ok["DW8_TEST_AUTOMATION"] = "0"
            ro = subprocess.run(
                [bash, str(build_apk), "--variant", variant, "--check-automation-guard"],
                env=env_ok, cwd=str(REPO_ROOT), capture_output=True, text=True, check=False,
            )
            self.assertEqual(ro.returncode, 0, ro.stderr + ro.stdout)
            self.assertIn("PASS", ro.stdout)

    def test_build_host_rejects_invalid_macro_value(self) -> None:
        bash = shutil.which("bash")
        if not bash:
            self.skipTest("bash not available")
        build_host = REPO_ROOT / "host_pc" / "build_host.sh"
        # Syntax check
        rs = subprocess.run([bash, "-n", str(build_host)], capture_output=True, text=True, check=False)
        self.assertEqual(rs.returncode, 0, rs.stderr)
        # Invalid value fails fast before compiling
        env_bad = dict(os.environ)
        env_bad["DW8_TEST_AUTOMATION"] = "2"
        rb = subprocess.run([bash, str(build_host)], env=env_bad, cwd=str(REPO_ROOT), capture_output=True, text=True, check=False)
        self.assertNotEqual(rb.returncode, 0)
        self.assertIn("DW8_TEST_AUTOMATION", rb.stderr)

    def test_cmake_android_hard_rejects_dw8_test_automation_1(self) -> None:
        cmake = shutil.which("cmake")
        if not cmake:
            self.skipTest("cmake not available")
        ndk_cands = [
            os.environ.get("ANDROID_NDK_HOME", ""),
            str(Path.home() / "android-sdk" / "ndk" / "28.2.13676358"),
            "/opt/android-ndk/current",
        ]
        toolchain = None
        for cand in ndk_cands:
            if cand:
                tc = Path(cand) / "build" / "cmake" / "android.toolchain.cmake"
                if tc.is_file():
                    toolchain = tc
                    break
        if toolchain is None:
            self.skipTest("Android NDK toolchain.cmake not available")
        with tempfile.TemporaryDirectory() as td:
            cmd = [
                cmake,
                "-S", str(REPO_ROOT),
                "-B", str(Path(td) / "b"),
                f"-DCMAKE_TOOLCHAIN_FILE={toolchain}",
                "-DANDROID_ABI=arm64-v8a",
                "-DANDROID_PLATFORM=android-29",
                "-DDW8_TEST_AUTOMATION=1",
            ]
            if shutil.which("ninja"):
                cmd[1:1] = ["-G", "Ninja"]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("RT-C08", res.stderr + res.stdout)

    def test_static_guard_catches_tampering_and_deprecated_macro(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_source_table_fixture(root)
            self.assertEqual(pc.check_dw8_test_automation_guard(root, run_cli_probe=False)["status"], "PASS")

            # Fault 1: inject deprecated macro alias
            bh = root / "host_pc" / "build_host.sh"
            orig_bh = bh.read_text(encoding="utf-8")
            bh.write_text(orig_bh + "\n# DW8_HOST_TEST_AUTOMATION\n", encoding="utf-8")
            bad1 = pc.check_dw8_test_automation_guard(root, run_cli_probe=False)
            self.assertEqual(bad1["status"], "FAIL")
            self.assertIn("DW8_HOST_TEST_AUTOMATION", bad1["detail"])
            bh.write_text(orig_bh, encoding="utf-8")

            # Fault 2: remove RT-C08 FATAL_ERROR guard from CMakeLists.txt
            cm = root / "CMakeLists.txt"
            orig_cm = cm.read_text(encoding="utf-8")
            cm.write_text(orig_cm.replace("RT-C08", "removed"), encoding="utf-8")
            bad2 = pc.check_dw8_test_automation_guard(root, run_cli_probe=False)
            self.assertEqual(bad2["status"], "FAIL")
            cm.write_text(orig_cm, encoding="utf-8")

            # Fault 3: reference forbidden host_pc/dw8_det_runtime.c in android CMakeLists.txt
            ac = root / "android" / "app" / "src" / "main" / "cpp" / "CMakeLists.txt"
            orig_ac = ac.read_text(encoding="utf-8")
            ac.write_text(orig_ac + "\n# host_pc/dw8_det_runtime.c\n", encoding="utf-8")
            bad3 = pc.check_dw8_test_automation_guard(root, run_cli_probe=False)
            self.assertEqual(bad3["status"], "FAIL")
            self.assertIn("dw8_det_runtime.c", bad3["detail"])
            ac.write_text(orig_ac, encoding="utf-8")


class TestThreeWaySourceTablePhaseC(unittest.TestCase):
    def test_real_repo_passes(self) -> None:
        res = pc.check_phase_c_three_way_source_table(REPO_ROOT)
        self.assertEqual(res["status"], "PASS", res["detail"])

    def test_tampered_drop_caught(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_source_table_fixture(root)
            m1_sh = root / "host_pc" / "modules.d" / "m1.sh"
            m1_sh.write_text(m1_sh.read_text(encoding="utf-8").replace('"runtime/win32/save_backup.c"\n', ""), encoding="utf-8")
            res = pc.check_phase_c_three_way_source_table(root)
            self.assertEqual(res["status"], "FAIL")
            self.assertIn("save_backup.c", res["detail"])

    def test_phase_c_bot_synced_to_all_three_tables_still_caught(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_source_table_fixture(root)
            rel = "host_pc/dw8_det_runtime.c"
            bot = root / rel
            bot.parent.mkdir(parents=True, exist_ok=True)
            bot.write_text("/* forbidden in android */\n", encoding="utf-8")
            m1_cm = root / "cmake" / "m1_sources.cmake"
            m1_cm.write_text(
                m1_cm.read_text(encoding="utf-8") + f'\nlist(APPEND DW8_MOD_RUNTIME_SOURCES "${{DW8_REPO_ROOT}}/{rel}")\n',
                encoding="utf-8",
            )
            m1_sh = root / "host_pc" / "modules.d" / "m1.sh"
            m1_sh.write_text(m1_sh.read_text(encoding="utf-8") + f'\nMOD_C_SOURCES+=(\n    "{rel}"\n)\n', encoding="utf-8")
            apk_sh = root / "tools" / "android" / "build_apk.sh"
            apk_sh.write_text(
                apk_sh.read_text(encoding="utf-8").replace('"runtime/core/mem.c"', f'"runtime/core/mem.c"\n        "{rel}"', 1),
                encoding="utf-8",
            )
            res = pc.check_phase_c_three_way_source_table(root)
            self.assertEqual(res["status"], "FAIL")
            self.assertIn("dw8_det_runtime.c", res["detail"])

    def test_host_only_det_runtime_allowed_but_runtime_and_android_leaks_caught(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _stage_source_table_fixture(root)
            rel = "host_pc/dw8_det_runtime.c"
            det = root / rel
            det.parent.mkdir(parents=True, exist_ok=True)
            det.write_text("/* host-only under DW8_TEST_AUTOMATION=1 */\n", encoding="utf-8")

            # Positive control: referenced ONLY on Host executable targets (non-Android)
            bh = root / "host_pc" / "build_host.sh"
            orig_bh = bh.read_text(encoding="utf-8")
            bh.write_text(
                orig_bh + f'\nHOST_DET_SRCS=()\nif [[ "${{DW8_TEST_AUTOMATION}}" == "1" ]]; then HOST_DET_SRCS+=("{rel}"); fi\n',
                encoding="utf-8",
            )
            cm = root / "CMakeLists.txt"
            orig_cm = cm.read_text(encoding="utf-8")
            cm.write_text(
                orig_cm + f'\nif(_DW8_TEST_AUTOMATION_INT EQUAL 1)\n    target_sources(dw8_host_y700 PRIVATE {rel})\nendif()\n',
                encoding="utf-8",
            )
            ok_res = pc.check_phase_c_three_way_source_table(root)
            self.assertEqual(ok_res["status"], "PASS", ok_res["detail"])

            # Restore clean before individual fault injections
            bh.write_text(orig_bh, encoding="utf-8")
            cm.write_text(orig_cm, encoding="utf-8")

            # Fault 1: added into CMakeLists.txt DW8_RUNTIME_C_SOURCES
            cm.write_text(orig_cm.replace('"runtime/core/mem.c"', f'"runtime/core/mem.c"\n    "{rel}"', 1).replace("runtime/core/mem.c", f"runtime/core/mem.c\n    {rel}", 1), encoding="utf-8")
            r1 = pc.check_phase_c_three_way_source_table(root)
            self.assertEqual(r1["status"], "FAIL")
            self.assertIn("dw8_det_runtime.c", r1["detail"])
            cm.write_text(orig_cm, encoding="utf-8")

            # Fault 2: added into host_pc/modules.d/m1.sh
            m1_sh = root / "host_pc" / "modules.d" / "m1.sh"
            orig_m1 = m1_sh.read_text(encoding="utf-8")
            m1_sh.write_text(orig_m1 + f'\nMOD_C_SOURCES+=("{rel}")\n', encoding="utf-8")
            r2 = pc.check_phase_c_three_way_source_table(root)
            self.assertEqual(r2["status"], "FAIL")
            self.assertIn("dw8_det_runtime.c", r2["detail"])
            m1_sh.write_text(orig_m1, encoding="utf-8")

            # Fault 3: added into tools/android/build_apk.sh
            apk = root / "tools" / "android" / "build_apk.sh"
            orig_apk = apk.read_text(encoding="utf-8")
            apk.write_text(orig_apk + f'\nEXTRA_ANDROID="{rel}"\n', encoding="utf-8")
            r3 = pc.check_phase_c_three_way_source_table(root)
            self.assertEqual(r3["status"], "FAIL")
            self.assertIn("dw8_det_runtime.c", r3["detail"])
            apk.write_text(orig_apk, encoding="utf-8")

            # Fault 4: added into android/app/src/main/cpp/CMakeLists.txt
            ac = root / "android" / "app" / "src" / "main" / "cpp" / "CMakeLists.txt"
            orig_ac = ac.read_text(encoding="utf-8")
            ac.write_text(orig_ac + f'\ntarget_sources(dw8recomp PRIVATE "${{DW8_REPO_ROOT}}/{rel}")\n', encoding="utf-8")
            r4 = pc.check_phase_c_three_way_source_table(root)
            self.assertEqual(r4["status"], "FAIL")
            self.assertIn("dw8_det_runtime.c", r4["detail"])
            ac.write_text(orig_ac, encoding="utf-8")

            # Fault 5: added inside if(ANDROID) block in root CMakeLists.txt
            cm.write_text(
                orig_cm.replace(
                    "add_subdirectory(android/app/src/main/cpp)",
                    f'set(_BAD_ANDROID_SRC "{rel}")\n    add_subdirectory(android/app/src/main/cpp)',
                    1,
                ),
                encoding="utf-8",
            )
            r5 = pc.check_phase_c_three_way_source_table(root)
            self.assertEqual(r5["status"], "FAIL")
            self.assertIn("if(ANDROID)", r5["detail"])
            cm.write_text(orig_cm, encoding="utf-8")


class TestVerdictSemantics(unittest.TestCase):
    def test_unimplemented_milestone_honestly_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_p = Path(td) / "verdict.json"
            v = pc.run_phase_c_gates(
                repo_root=REPO_ROOT,
                phase_a_verdict_path=Path(td) / "missing_a.json",
                phase_b_verdict_path=Path(td) / "missing_b.json",
                out_path=out_p,
                milestones_requested=["M3.1"],
                skip_unittest=True,
                mode="stage:M3.1",
            )
            self.assertFalse(v["overall_pass"])
            self.assertEqual(v["milestones"]["M3.1"], "NOT_IMPLEMENTED")
            self.assertEqual(json.loads(out_p.read_text(encoding="utf-8"))["overall_pass"], False)


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
