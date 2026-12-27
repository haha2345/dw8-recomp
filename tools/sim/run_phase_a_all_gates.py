#!/usr/bin/env python3
"""
tools/sim/run_phase_a_all_gates.py

Unified Phase A gate runner (AUDIT #25, §2.3 & M1.8.1).
Runs ALL 9 milestones M1.0..M1.8 with zero failed and zero silent skipped checks
in full mode (invoked by `tests/acceptance/run_acceptance.sh --phase-a`), and
writes machine-readable `phase_a_gate_verdict.json`.

Usage:
  python3 tools/sim/run_phase_a_all_gates.py [--sim-only] [--out PATH] [--s3-metrics-json PATH]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import zipfile
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
DEFAULT_OUT = REPO_ROOT / "build" / "host_pc" / "y700_matrix_out" / "phase_a_gate_verdict.json"
DEFAULT_GAME_DIR = Path(os.environ.get("DW8_GAME_DIR", str(Path.home() / "workspace" / "DW8_Canonical")))
DEFAULT_SIM_KIT = Path(os.environ.get("Y700_SIM_KIT_DIR", str(Path.home() / "workspace" / "y700-sim-kit")))
DEFAULT_BASELINE_JSON = REPO_ROOT / "tests" / "fixtures" / "phase_a_perf_baseline.json"
DEFAULT_MODEL_V2 = SCRIPT_DIR / "models" / "y700_calibrated_perf_model_v2.json"
PATCH_PATH = SCRIPT_DIR / "patches" / "y700_sim_kit_phase_a.patch"
PATCH_MANIFEST_PATH = SCRIPT_DIR / "patches" / "y700_sim_kit_phase_a_manifest.json"
EXPECTED_CERT_FILE = REPO_ROOT / "tools" / "android" / "expected_signing_cert_sha256.txt"
RELEASE_APK = REPO_ROOT / "build" / "android_arm64" / "dw8-recomp-y700.apk"
DEBUG_REPRO_APK = REPO_ROOT / "build" / "android_arm64" / "dw8-recomp-y700-debug-repro.apk"
MATRIX_SUMMARY_JSON = REPO_ROOT / "build" / "host_pc" / "y700_matrix_out" / "matrix_summary.json"
NDK_VERSION = "28.2.13676358"


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def _find_ndk_tool(name: str) -> Optional[str]:
    roots = [
        os.environ.get("ANDROID_NDK_HOME", ""),
        os.environ.get("NDK_HOME", ""),
        str(Path.home() / "android-sdk" / "ndk" / NDK_VERSION),
    ]
    for r in roots:
        if r:
            cand = Path(r) / "toolchains" / "llvm" / "prebuilt" / "linux-x86_64" / "bin" / name
            if cand.is_file():
                return str(cand)
    return shutil.which(name)


def _find_sdk_build_tool(name: str) -> Optional[str]:
    bt_root = Path(os.environ.get("ANDROID_SDK_ROOT", str(Path.home() / "android-sdk"))) / "build-tools"
    if bt_root.is_dir():
        versions = sorted((p for p in bt_root.iterdir() if p.is_dir()), reverse=True)
        for v in versions:
            cand = v / name
            if cand.is_file():
                return str(cand)
    return shutil.which(name)


def _resolve_release_symbol_dir() -> Tuple[Optional[Path], Optional[str]]:
    sym_root = REPO_ROOT / "build" / "symbols"
    latest_file = sym_root / "LATEST_RELEASE_BOLT_BUILD_ID"
    if latest_file.is_file():
        bid = latest_file.read_text(encoding="utf-8").strip()
        cand = sym_root / bid
        if cand.is_dir():
            return cand, bid
    if not sym_root.is_dir():
        return None, None
    cands = []
    for d in sym_root.iterdir():
        mp = d / "meta.json"
        if d.is_dir() and mp.is_file():
            try:
                meta = json.loads(mp.read_text(encoding="utf-8"))
                if meta.get("variant") == "release" and (d / "libdw8recomp.so.bolt.unstripped").is_file():
                    cands.append((mp.stat().st_mtime, d, meta.get("build_id", d.name)))
            except (OSError, json.JSONDecodeError):
                continue
    if not cands:
        return None, None
    cands.sort(key=lambda t: t[0], reverse=True)
    return cands[0][1], cands[0][2]


def _run_step(
    milestone: str,
    name: str,
    cmd: List[str],
    env: Optional[dict] = None,
    cwd: Optional[Path] = None,
    timeout_s: int = 300,
) -> dict:
    t0 = time.monotonic()
    try:
        proc = subprocess.run(
            cmd,
            env=env,
            cwd=str(cwd or REPO_ROOT),
            capture_output=True,
            text=True,
            timeout=timeout_s,
            check=False,
        )
        ok = proc.returncode == 0
        detail = ""
        if not ok:
            tail = (proc.stderr or proc.stdout or "").strip().splitlines()[-4:]
            detail = " | ".join(tail)
        return {
            "milestone": milestone,
            "name": name,
            "status": "PASS" if ok else "FAIL",
            "rc": proc.returncode,
            "elapsed_s": round(time.monotonic() - t0, 2),
            "detail": detail,
        }
    except subprocess.TimeoutExpired:
        return {
            "milestone": milestone,
            "name": name,
            "status": "FAIL",
            "rc": 124,
            "elapsed_s": round(time.monotonic() - t0, 2),
            "detail": f"timeout after {timeout_s}s",
        }
    except FileNotFoundError as exc:
        return {
            "milestone": milestone,
            "name": name,
            "status": "FAIL",
            "rc": -1,
            "elapsed_s": round(time.monotonic() - t0, 2),
            "detail": f"missing executable: {exc}",
        }


def _check_model_v2() -> dict:
    if not DEFAULT_MODEL_V2.is_file():
        return {"milestone": "M1.0", "name": "perf_model_v2_mirror", "status": "FAIL", "rc": 1, "detail": f"missing {DEFAULT_MODEL_V2}"}
    data = json.loads(DEFAULT_MODEL_V2.read_text(encoding="utf-8"))
    acc = data.get("accuracy_summary", {})
    ok = (
        data.get("model_version") == 2
        and len(data.get("formula", {}).get("gpu_ms_weights", [])) == 4
        and len(data.get("formula", {}).get("watts_weights", [])) == 4
        and acc.get("calibrated_gpu_mape_pct") == 5.3
        and acc.get("calibrated_watts_mape_pct") == 6.18
    )
    return {
        "milestone": "M1.0",
        "name": "perf_model_v2_mirror",
        "status": "PASS" if ok else "FAIL",
        "rc": 0 if ok else 1,
        "detail": "" if ok else f"unexpected v2 model fields: version={data.get('model_version')} acc={acc}",
    }


def _check_patch_integrity() -> dict:
    if not PATCH_PATH.is_file() or not PATCH_MANIFEST_PATH.is_file():
        return {"milestone": "M1.0", "name": "y700_sim_kit_patch_reverse_check", "status": "FAIL", "rc": 1, "detail": "missing patch or manifest"}
    manifest = json.loads(PATCH_MANIFEST_PATH.read_text(encoding="utf-8"))
    got_sha = _sha256_file(PATCH_PATH)
    if got_sha != manifest.get("patch_sha256"):
        return {
            "milestone": "M1.0",
            "name": "y700_sim_kit_patch_reverse_check",
            "status": "FAIL",
            "rc": 1,
            "detail": f"patch sha256 mismatch: got={got_sha} want={manifest.get('patch_sha256')}",
        }
    if not DEFAULT_SIM_KIT.is_dir():
        return {"milestone": "M1.0", "name": "y700_sim_kit_patch_reverse_check", "status": "FAIL", "rc": 1, "detail": f"missing {DEFAULT_SIM_KIT}"}
    return _run_step(
        "M1.0",
        "y700_sim_kit_patch_reverse_check",
        ["patch", "-p1", "--dry-run", "-R", "-i", str(PATCH_PATH)],
        cwd=DEFAULT_SIM_KIT,
    )


def _check_no_stale_dw8vk() -> dict:
    hits = []
    for root in (REPO_ROOT, DEFAULT_SIM_KIT, Path.home() / "workspace" / "dw8_y700_calibrated_run"):
        if not root.is_dir():
            continue
        for p in root.rglob("pso_manifest_0x06803003.dw8vk"):
            hits.append(str(p))
    return {
        "milestone": "M1.0",
        "name": "zero_stale_pso_manifest_0x06803003",
        "status": "PASS" if not hits else "FAIL",
        "rc": 0 if not hits else 1,
        "detail": "" if not hits else f"stale files ({len(hits)}): {hits[:4]}",
    }


def _check_perf_regression(metrics_path: Optional[Path], sim_only: bool) -> dict:
    if not DEFAULT_BASELINE_JSON.is_file():
        return {"milestone": "M1.8", "name": "s3_perf_non_regression", "status": "FAIL", "rc": 1, "detail": "missing phase_a_perf_baseline.json"}
    if metrics_path is None or not metrics_path.is_file():
        if sim_only:
            return {
                "milestone": "M1.8",
                "name": "s3_perf_non_regression",
                "status": "PENDING_WAVE3_S3",
                "rc": 0,
                "detail": "no live --s3-metrics-json supplied in --sim-only mode",
            }
        return {
            "milestone": "M1.8",
            "name": "s3_perf_non_regression",
            "status": "FAIL",
            "rc": 1,
            "detail": f"missing live S3 metrics JSON ({metrics_path})",
        }
    base = json.loads(DEFAULT_BASELINE_JSON.read_text(encoding="utf-8"))
    cur = json.loads(metrics_path.read_text(encoding="utf-8"))
    bm = base["metrics"]
    cm = cur["metrics"]
    b_cpu = float(bm["prod_plus_enc_cpu_ms"])
    c_cpu = float(cm["prod_plus_enc_cpu_ms"])
    b_gpu = float(bm["pred_y700_gpu_ms"])
    c_gpu = float(cm["pred_y700_gpu_ms"])
    b_wat = float(bm["pred_y700_watts"])
    c_wat = float(cm["pred_y700_watts"])

    d_cpu = ((c_cpu - b_cpu) / max(1e-6, b_cpu)) * 100.0
    d_gpu = ((c_gpu - b_gpu) / max(1e-6, b_gpu)) * 100.0
    d_wat = ((c_wat - b_wat) / max(1e-6, b_wat)) * 100.0
    lim = base.get("regression_limits", {})
    max_cpu = float(lim.get("prod_plus_enc_cpu_max_pct", 3.0))
    max_gpu = float(lim.get("pred_y700_gpu_ms_max_pct", 2.0))
    max_wat = float(lim.get("pred_y700_watts_max_pct", 2.0))

    errs = []
    if d_cpu > max_cpu:
        errs.append(f"prod+enc_cpu delta={d_cpu:+.2f}% > +{max_cpu:.1f}%")
    if d_gpu > max_gpu:
        errs.append(f"pred_gpu_ms delta={d_gpu:+.2f}% > +{max_gpu:.1f}%")
    if d_wat > max_wat:
        errs.append(f"pred_watts delta={d_wat:+.2f}% > +{max_wat:.1f}%")
    return {
        "milestone": "M1.8",
        "name": "s3_perf_non_regression",
        "status": "PASS" if not errs else "FAIL",
        "rc": 0 if not errs else 1,
        "detail": (
            f"cpu={d_cpu:+.2f}% gpu={d_gpu:+.2f}% watts={d_wat:+.2f}% "
            f"(baseline dw8_main_ms={base.get('steady_combat_window', {}).get('dw8_main_ms_per_frame', 0.0)})"
            + ("" if not errs else " | " + "; ".join(errs))
        ),
    }


def _check_hor_plus_zero_hits() -> dict:
    java_dir = REPO_ROOT / "android" / "app" / "src" / "main" / "java"
    hits = []
    if java_dir.is_dir():
        for p in sorted(java_dir.rglob("*.kt")) + sorted(java_dir.rglob("*.java")):
            for lineno, line in enumerate(p.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
                if "Hor+" in line:
                    hits.append(f"{p.relative_to(REPO_ROOT)}:{lineno}")
    return {
        "milestone": "M1.2",
        "name": "android_hor_plus_zero_hits",
        "status": "PASS" if not hits else "FAIL",
        "rc": 0 if not hits else 1,
        "detail": "" if not hits else f"Hor+ hits: {hits[:10]}",
    }


def _compile_and_run_c_test(milestone: str, name: str, sources: List[Path], extra_flags: List[str], tmp_dir: Path, run_args: Optional[List[str]] = None) -> dict:
    has_cpp = any(s.suffix in (".cpp", ".cc", ".cxx") for s in sources)
    c_cc = shutil.which("clang")
    cxx_cc = shutil.which("clang++")
    if not c_cc or (has_cpp and not cxx_cc):
        return {"milestone": milestone, "name": name, "status": "FAIL", "rc": -1, "detail": "missing clang/clang++"}
    out_bin = tmp_dir / name
    objs: List[str] = []
    c_flags = [f for f in extra_flags if not f.startswith("-std=c++") and not f.startswith("-l")]
    cxx_flags = [f for f in extra_flags if not f.startswith("-std=c11") and not f.startswith("-l")]
    link_libs = [f for f in extra_flags if f.startswith("-l")]
    for idx, src in enumerate(sources):
        is_cpp_src = src.suffix in (".cpp", ".cc", ".cxx")
        obj = tmp_dir / f"{name}_{idx}.o"
        comp = [cxx_cc, "-O1", "-g", f"-I{REPO_ROOT}", f"-I{REPO_ROOT / 'runtime'}"] + cxx_flags + ["-c", str(src), "-o", str(obj)] if is_cpp_src else \
               [c_cc, "-O1", "-g", f"-I{REPO_ROOT}", f"-I{REPO_ROOT / 'runtime'}"] + c_flags + ["-c", str(src), "-o", str(obj)]
        br = _run_step(milestone, f"{name}_build", comp, timeout_s=120)
        if br["status"] != "PASS":
            return br
        objs.append(str(obj))
    linker = cxx_cc if has_cpp else c_cc
    lr = _run_step(milestone, f"{name}_link", [linker] + objs + ["-pthread"] + link_libs + ["-o", str(out_bin)], timeout_s=120)
    if lr["status"] != "PASS":
        return lr
    return _run_step(milestone, name, [str(out_bin)] + (run_args or []), timeout_s=120)


def _check_apk_cert(milestone: str, name: str, apk_path: Path, expected_sha: str, apksigner: Optional[str]) -> dict:
    if not apk_path.is_file():
        return {"milestone": milestone, "name": name, "status": "FAIL", "rc": 1, "detail": f"missing {apk_path}"}
    if not apksigner:
        return {"milestone": milestone, "name": name, "status": "FAIL", "rc": 1, "detail": "missing apksigner"}
    proc = subprocess.run([apksigner, "verify", "--verbose", "--print-certs", str(apk_path)], capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        return {"milestone": milestone, "name": name, "status": "FAIL", "rc": proc.returncode, "detail": (proc.stderr or proc.stdout).strip()[-240:]}
    got_sha = ""
    for line in proc.stdout.splitlines():
        if "Signer #1 certificate SHA-256 digest:" in line:
            got_sha = line.split(":", 1)[1].strip().lower()
            break
    ok = (got_sha == expected_sha.lower())
    return {
        "milestone": milestone,
        "name": name,
        "status": "PASS" if ok else "FAIL",
        "rc": 0 if ok else 1,
        "detail": f"sha256={got_sha}" if ok else f"got={got_sha} want={expected_sha}",
    }


def _check_matrix_summary() -> Tuple[List[dict], List[str], List[str]]:
    checks: List[dict] = []
    nav_warnings: List[str] = []
    power_warnings: List[str] = []
    if not MATRIX_SUMMARY_JSON.is_file():
        checks.append({"milestone": "M1.8", "name": "matrix_summary_v2", "status": "FAIL", "rc": 1, "detail": f"missing {MATRIX_SUMMARY_JSON}"})
        return checks, nav_warnings, power_warnings
    ms = json.loads(MATRIX_SUMMARY_JSON.read_text(encoding="utf-8"))
    verdict = ms.get("verdict", {})
    nav_warnings = list(verdict.get("nav_warnings", []))
    power_warnings = list(verdict.get("power_warnings", []))
    errs = []
    if ms.get("schema_version") != "dw8-y700-matrix/v2":
        errs.append(f"schema_version={ms.get('schema_version')}")
    if not verdict.get("overall_pass"):
        errs.append(f"verdict.overall_pass={verdict.get('overall_pass')} reasons={verdict.get('blocking_reasons')}")
    # Check VVL S9 + Wave 2 shards explicitly
    fast_by_id = {r["id"]: r for r in ms.get("fast_track", [])}
    s9 = fast_by_id.get("S9_LavapipeVVL_StrictAudit", {})
    if s9.get("status") != "PASS" or (s9.get("parsed", {}) or {}).get("max_vuid", 1) != 0:
        errs.append(f"S9 VVL failed: status={s9.get('status')} vuid={(s9.get('parsed', {}) or {}).get('max_vuid')}")
    checks.append({
        "milestone": "M1.2",
        "name": "matrix_vvl_s9_zero_vuid",
        "status": "PASS" if (s9.get("status") == "PASS" and (s9.get("parsed", {}) or {}).get("max_vuid", 1) == 0) else "FAIL",
        "rc": 0 if s9.get("status") == "PASS" else 1,
        "detail": f"vuid={(s9.get('parsed', {}) or {}).get('max_vuid')}",
    })
    w2_by_id = {r["id"]: r for r in ms.get("wave2", [])}
    for sid, min_pk in (
        ("S1_FMV_BootSave", 15),
        ("S3_XLCombat_VCOMP4", 1500),
        ("S3b_XLCombat_ForceOMP1", 1500),
        ("S5_Ambition_S7_Tempering", 800),
        ("S6_Challenge5_S10_DLC_Gallery", 15),
    ):
        r = w2_by_id.get(sid)
        if not r:
            errs.append(f"missing wave2 {sid}")
            continue
        p = r.get("parsed", {})
        if r.get("status") != "PASS":
            errs.append(f"wave2 {sid} status={r.get('status')}")
        if p.get("max_pso_misses", 1) != 0:
            errs.append(f"wave2 {sid} pso_misses={p.get('max_pso_misses')}")
        if p.get("max_vuid", 1) != 0 or p.get("max_sim_viol", 1) != 0:
            errs.append(f"wave2 {sid} vuid={p.get('max_vuid')} sim_viol={p.get('max_sim_viol')}")
        if p.get("peak_draws", 0) < min_pk:
            errs.append(f"wave2 {sid} peak_draws={p.get('peak_draws')} < {min_pk}")
        if sid == "S3b_XLCombat_ForceOMP1":
            vc = p.get("vcomp_stats") or {}
            if vc.get("vcomp_fork", 0) <= 0:
                errs.append(f"wave2 S3b _vcomp_fork={vc.get('vcomp_fork', 0)}")
    checks.append({
        "milestone": "M1.8",
        "name": "matrix_summary_v2",
        "status": "PASS" if not errs else "FAIL",
        "rc": 0 if not errs else 1,
        "detail": "" if not errs else "; ".join(errs),
    })
    return checks, nav_warnings, power_warnings


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Run unified Phase A gate checks (M1.0..M1.8).")
    ap.add_argument("--sim-only", action="store_true", help="Skip NDK/APK/QEMU gates (for run_y700_calibrated_sim.sh --mode gates)")
    ap.add_argument("--out", default=str(DEFAULT_OUT), help="Output path for phase_a_gate_verdict.json")
    ap.add_argument("--game-dir", default=str(DEFAULT_GAME_DIR))
    ap.add_argument("--s3-metrics-json", default="")
    args = ap.parse_args(argv)

    checks: List[dict] = []
    nav_warnings: List[str] = []
    power_warnings: List[str] = []

    # ---- M1.0 ----
    checks.append(_run_step("M1.0", "git_tag_y700_phase_a_base", ["git", "rev-parse", "--verify", "refs/tags/y700-phase-a-base"]))
    game_dir = Path(args.game_dir)
    if game_dir.is_dir() and (game_dir / "Launch.exe").is_file():
        pf_out = Path(args.out).parent / "preflight_assets.json"
        checks.append(_run_step("M1.0", "check_dw8_assets_canonical", [sys.executable, str(SCRIPT_DIR / "check_dw8_assets.py"), str(game_dir), str(pf_out)]))
    else:
        checks.append({"milestone": "M1.0", "name": "check_dw8_assets_canonical", "status": "FAIL", "rc": 2, "detail": f"missing DW8_Canonical at {game_dir}"})
    checks.append(_check_model_v2())
    checks.append(_check_patch_integrity())
    checks.append(_check_no_stale_dw8vk())
    st_bin = DEFAULT_SIM_KIT / "build" / "y700_sim_selftest"
    if st_bin.is_file():
        env_st = os.environ.copy()
        env_st["Y700_SIM_ALLOWLIST"] = str(DEFAULT_SIM_KIT / "device_profile" / "y700_vk_allowlist.txt")
        checks.append(_run_step("M1.0", "y700_sim_selftest", [str(st_bin)], env=env_st))
    else:
        checks.append({"milestone": "M1.0", "name": "y700_sim_selftest", "status": "FAIL", "rc": 1, "detail": f"missing {st_bin}"})

    # ---- M1.5 ----
    checks.append(_run_step("M1.5", "audit_sim_quality_selftest", [sys.executable, str(SCRIPT_DIR / "audit_sim_quality.py"), "--self-test"]))
    checks.append(_run_step("M1.5", "test_phase_a_gates_unittest", [sys.executable, "-m", "unittest", "tools/sim/test_phase_a_gates.py", "-v"], timeout_s=300))
    checks.append(_run_step("M1.5", "matrix_dry_run_13_41", [sys.executable, str(SCRIPT_DIR / "run_y700_parallel_matrix.py"), "--dry-run"]))

    # ---- M1.8 perf regression ----
    s3_cand = Path(args.s3_metrics_json) if args.s3_metrics_json else None
    if s3_cand is None:
        auto_s3 = REPO_ROOT / "build" / "host_pc" / "s3_perf_baseline" / "s3_current.json"
        if auto_s3.is_file():
            s3_cand = auto_s3
    checks.append(_check_perf_regression(s3_cand, sim_only=args.sim_only))

    if args.sim_only:
        for ms, nm in (
            ("M1.1", "smoke_test_d3d9_com_header"),
            ("M1.2", "android_hor_plus_zero_hits"),
            ("M1.3", "kotlin_jvm_and_jni_gates"),
            ("M1.4", "host_atomic_file_test"),
            ("M1.6", "observability_bolt_qemu_gates"),
            ("M1.7", "apk_signing_isa_debug_repro_gates"),
        ):
            checks.append({"milestone": ms, "name": nm, "status": "SKIP_SIM_ONLY", "rc": 0, "detail": "skipped due to --sim-only"})
    else:
        with tempfile.TemporaryDirectory(prefix="dw8_phase_a_gates_") as td:
            tdp = Path(td)
            llvm_nm = _find_ndk_tool("llvm-nm")
            llvm_sym = _find_ndk_tool("llvm-symbolizer")
            aapt2 = _find_sdk_build_tool("aapt2")
            apksigner = _find_sdk_build_tool("apksigner")

            # ---- M1.1 ----
            smoke_bin = REPO_ROOT / "build" / "host_pc" / "smoke_test"
            if smoke_bin.is_file():
                checks.append(_run_step("M1.1", "smoke_test_d3d9_com_header", [str(smoke_bin), "--test", "d3d9_com_header_no_glyph_collision"]))
            else:
                checks.append({"milestone": "M1.1", "name": "smoke_test_d3d9_com_header", "status": "FAIL", "rc": 1, "detail": f"missing {smoke_bin}"})

            # ---- M1.2 ----
            checks.append(_check_hor_plus_zero_hits())
            golden_png = REPO_ROOT / "tests" / "fixtures" / "spatial_cr_cas_golden_3040x1904.png"
            checks.append({
                "milestone": "M1.2",
                "name": "spatial_cr_cas_golden_fixture",
                "status": "PASS" if golden_png.is_file() else "FAIL",
                "rc": 0 if golden_png.is_file() else 1,
                "detail": str(golden_png),
            })

            # ---- M1.3 ----
            jvm_sh = REPO_ROOT / "tools" / "android" / "run_kotlin_jvm_tests.sh"
            checks.append(_run_step("M1.3", "kotlin_jvm_tests", ["bash", str(jvm_sh)]) if jvm_sh.is_file() else {"milestone": "M1.3", "name": "kotlin_jvm_tests", "status": "FAIL", "rc": 1, "detail": "missing run_kotlin_jvm_tests.sh"})
            checks.append(_compile_and_run_c_test(
                "M1.3", "host_surface_lease_test",
                [REPO_ROOT / "tests" / "host_surface_lease_test.cpp", REPO_ROOT / "runtime" / "sched" / "dw8_surface_lease.c"],
                ["-std=c++17", "-std=c11", "-I" + str(REPO_ROOT / "runtime" / "sched")], tdp,
            ))
            checks.append(_compile_and_run_c_test(
                "M1.3", "host_audio_focus_test",
                [REPO_ROOT / "tests" / "host_audio_focus_test.c", REPO_ROOT / "runtime" / "audio" / "faudio_backend.c"],
                ["-std=c11", "-DDW8_AUDIO_HOST_TEST=1", "-I" + str(REPO_ROOT / "runtime" / "audio"), "-lm"], tdp,
            ))

            # ---- M1.4 ----
            checks.append(_compile_and_run_c_test(
                "M1.4", "host_atomic_file_test",
                [REPO_ROOT / "tests" / "host_atomic_file_test.c", REPO_ROOT / "runtime" / "win32" / "atomic_file.c", REPO_ROOT / "runtime" / "win32" / "save_backup.c"],
                ["-std=c11", "-DDW8_ATOMIC_ENABLE_FAULTS=1", "-I" + str(REPO_ROOT / "runtime" / "win32")], tdp,
            ))

            # ---- M1.6 ----
            obs_stub = tdp / "obs_link_stubs.c"
            obs_stub.write_text(
                "#include <stddef.h>\n"
                "int dw8_y700_sim_read_sysfs(const char *p, char *b, size_t n) { (void)p; (void)b; (void)n; return -1; }\n"
                "int dw8_y700_sim_is_enabled(void) { return 0; }\n"
                "int dw8_sched_pin_role(int role) { (void)role; return 0; }\n"
                "void dw8_sched_set_gpu_busy_pct(float pct) { (void)pct; }\n"
                "void dw8_sched_set_prefer_power_efficiency(int pref) { (void)pref; }\n",
                encoding="utf-8",
            )
            checks.append(_compile_and_run_c_test(
                "M1.6", "host_crash_observability_test",
                [REPO_ROOT / "tests" / "host_crash_observability_test.c", REPO_ROOT / "runtime" / "debug" / "dw8_ring_log.c", REPO_ROOT / "runtime" / "debug" / "dw8_crash_handler.c", REPO_ROOT / "runtime" / "sched" / "dw8_telemetry.c", obs_stub],
                ["-std=c11", "-fno-omit-frame-pointer", "-I" + str(REPO_ROOT / "runtime" / "debug"), "-lm"], tdp,
            ))
            checks.append(_run_step("M1.6", "symbolize_crash_selftest", [sys.executable, str(REPO_ROOT / "tools" / "debug" / "symbolize_crash.py"), "--self-test"]))
            checks.append(_run_step("M1.6", "check_x28_abi_selftest", [sys.executable, str(REPO_ROOT / "tools" / "android" / "check_x28_abi.py"), "--self-test"]))

            # Resolve Release BOLT symbols (ignore stale build/android_arm64/jniLibs!)
            sym_dir, rel_bid = _resolve_release_symbol_dir()
            req_sym_files = ("libdw8recomp.so.bolt.unstripped", "libdw8recomp.so.prebolt", "dw8_recomp.fdata", "bolt.log", "meta.json")
            if sym_dir is not None and rel_bid:
                missing_sf = [fn for fn in req_sym_files if not (sym_dir / fn).is_file()]
                checks.append({
                    "milestone": "M1.6",
                    "name": "release_bolt_symbol_archive_5files",
                    "status": "PASS" if not missing_sf else "FAIL",
                    "rc": 0 if not missing_sf else 1,
                    "detail": f"build_id={rel_bid}" if not missing_sf else f"missing={missing_sf}",
                })
                unstripped = sym_dir / "libdw8recomp.so.bolt.unstripped"
                if llvm_nm and llvm_sym and unstripped.is_file():
                    nm_out = subprocess.run([llvm_nm, "-n", str(unstripped)], capture_output=True, text=True, check=False).stdout
                    hot_addr = cold_addr = ""
                    for line in nm_out.splitlines():
                        parts = line.split()
                        if len(parts) < 3:
                            continue
                        if not hot_addr and parts[2].startswith("L_00") and ".cold" not in parts[2]:
                            hot_addr = "0x" + parts[0]
                        if not cold_addr and parts[2].startswith("L_00") and ".cold" in parts[2]:
                            cold_addr = "0x" + parts[0]
                        if hot_addr and cold_addr:
                            break
                    sym_ok = False
                    sym_detail = f"hot={hot_addr} cold={cold_addr}"
                    if hot_addr and cold_addr:
                        hs = subprocess.run([llvm_sym, "-e", str(unstripped), hot_addr], capture_output=True, text=True, check=False).stdout
                        cs = subprocess.run([llvm_sym, "-e", str(unstripped), cold_addr], capture_output=True, text=True, check=False).stdout
                        sym_ok = ("dw8_chunk_" in hs and "dw8_chunk_" in cs)
                        sym_detail = f"hot_ok={'dw8_chunk_' in hs} cold_ok={'dw8_chunk_' in cs}"
                    checks.append({
                        "milestone": "M1.6",
                        "name": "release_bolt_hot_cold_symbolizer",
                        "status": "PASS" if sym_ok else "FAIL",
                        "rc": 0 if sym_ok else 1,
                        "detail": sym_detail,
                    })
                else:
                    checks.append({"milestone": "M1.6", "name": "release_bolt_hot_cold_symbolizer", "status": "FAIL", "rc": 1, "detail": "missing llvm-nm/llvm-symbolizer/unstripped"})
            else:
                checks.append({"milestone": "M1.6", "name": "release_bolt_symbol_archive_5files", "status": "FAIL", "rc": 1, "detail": "no release BOLT build found under build/symbols/"})
                checks.append({"milestone": "M1.6", "name": "release_bolt_hot_cold_symbolizer", "status": "FAIL", "rc": 1, "detail": "no release BOLT build found"})

            # QEMU M1.6.4b artifact verification (segv_diag, poison_diag, bolt_sym.txt -> symbolize_crash.py)
            m164b_dir = REPO_ROOT / "build" / "android_arm64" / "qemu_test" / "m164b"
            qemu_pass = False
            qemu_detail = f"missing M1.6.4b artifacts in {m164b_dir}"
            if m164b_dir.is_dir():
                segv_txts = sorted((m164b_dir / "segv_diag").glob("crash_*.txt")) if (m164b_dir / "segv_diag").is_dir() else []
                poison_txts = sorted((m164b_dir / "poison_diag").glob("crash_*.txt")) if (m164b_dir / "poison_diag").is_dir() else []
                bolt_sym_txt = m164b_dir / "bolt_sym.txt"
                segv_ok = any("x28_is_guest_base=1" in p.read_text(encoding="utf-8", errors="replace") for p in segv_txts)
                poison_ok = any("x28_is_guest_base=0" in p.read_text(encoding="utf-8", errors="replace") for p in poison_txts)
                bolt_ok = False
                bolt_note = "bolt_sym.txt missing"
                if bolt_sym_txt.is_file() and llvm_sym:
                    sym_cmd = [
                        sys.executable, str(REPO_ROOT / "tools" / "debug" / "symbolize_crash.py"),
                        "--json",
                        "--symbols-root", str(REPO_ROOT / "build" / "symbols"),
                        "--chunks-dir", str(REPO_ROOT / "generated" / "chunks"),
                        "--symbolizer", llvm_sym,
                        str(bolt_sym_txt),
                    ]
                    sp = subprocess.run(sym_cmd, capture_output=True, text=True, timeout=60, check=False)
                    if sp.returncode == 0:
                        try:
                            sdata = json.loads(sp.stdout)
                            frames = (sdata.get("dump") or {}).get("frames") or sdata.get("frames") or []
                            valid_frames = [
                                fr for fr in frames
                                if str(fr.get("guest_func") or "").startswith("L_00")
                                and "dw8_chunk_" in str(fr.get("file") or "")
                                and int(fr.get("line") or 0) > 0
                                and str(fr.get("guest_va") or "").startswith("0x00")
                            ]
                            if len(frames) >= 2 and len(valid_frames) >= 2:
                                bolt_ok = True
                                bolt_note = f"frames={len(frames)} valid_hot_cold={len(valid_frames)}"
                            else:
                                bolt_note = f"frames={len(frames)} valid={len(valid_frames)}"
                        except (json.JSONDecodeError, TypeError, ValueError) as exc:
                            bolt_note = f"invalid json: {exc}"
                    else:
                        bolt_note = f"symbolize_crash rc={sp.returncode}: {(sp.stderr or sp.stdout).strip()[-160:]}"
                qemu_pass = segv_ok and poison_ok and bolt_ok
                qemu_detail = f"segv_x28_1={segv_ok} poison_x28_0={poison_ok} bolt_sym={bolt_ok} ({bolt_note})"
            checks.append({"milestone": "M1.6", "name": "arm64_qemu_m164b_logs", "status": "PASS" if qemu_pass else "FAIL", "rc": 0 if qemu_pass else 1, "detail": qemu_detail})

            # ---- M1.3 / M1.7 Release APK extracted .so + signing + aapt2 + ISA + debug-repro ----
            expected_sha = EXPECTED_CERT_FILE.read_text(encoding="utf-8").strip().lower() if EXPECTED_CERT_FILE.is_file() else ""
            checks.append({
                "milestone": "M1.7",
                "name": "expected_signing_cert_sha256",
                "status": "PASS" if len(expected_sha) == 64 else "FAIL",
                "rc": 0 if len(expected_sha) == 64 else 1,
                "detail": expected_sha if len(expected_sha) == 64 else f"invalid {EXPECTED_CERT_FILE}",
            })
            checks.append(_check_apk_cert("M1.7", "apksigner_release_apk", RELEASE_APK, expected_sha, apksigner))
            checks.append(_check_apk_cert("M1.7", "apksigner_debug_repro_apk", DEBUG_REPRO_APK, expected_sha, apksigner))

            if RELEASE_APK.is_file():
                rel_so = tdp / "libdw8recomp_release.so"
                with zipfile.ZipFile(RELEASE_APK, "r") as zf:
                    rel_so.write_bytes(zf.read("lib/arm64-v8a/libdw8recomp.so"))
                if llvm_nm:
                    checks.append(_run_step("M1.3", "check_jni_exports_release", [
                        sys.executable, str(REPO_ROOT / "tools" / "android" / "check_jni_exports.py"),
                        "--java-dir", str(REPO_ROOT / "android" / "app" / "src" / "main" / "java"),
                        "--so", str(rel_so),
                        "--llvm-nm", llvm_nm,
                    ]))
                else:
                    checks.append({"milestone": "M1.3", "name": "check_jni_exports_release", "status": "FAIL", "rc": 1, "detail": "missing NDK llvm-nm"})
                checks.append(_run_step("M1.7", "check_arm64_isa_release", ["bash", str(REPO_ROOT / "tools" / "android" / "check_arm64_isa.sh"), str(rel_so)]))
                if aapt2:
                    ap = subprocess.run([aapt2, "dump", "xmltree", str(RELEASE_APK), "--file", "AndroidManifest.xml"], capture_output=True, text=True, check=False)
                    txt = ap.stdout
                    m_ok = (
                        ap.returncode == 0
                        and ("0x01010545)=0" in txt or "0x01010545)=(type 0x10)0x0" in txt)
                        and ("0x010104f6)=false" in txt or "0x010104f6)=(type 0x12)0x0" in txt)
                        and ("0x0101001e)=6" in txt or "0x0101001e)=(type 0x10)0x6" in txt)
                    )
                    checks.append({
                        "milestone": "M1.3",
                        "name": "aapt2_release_manifest_game_flags",
                        "status": "PASS" if m_ok else "FAIL",
                        "rc": 0 if m_ok else 1,
                        "detail": "appCategory=game resizeableActivity=false sensorLandscape" if m_ok else "manifest flags mismatch",
                    })
                else:
                    checks.append({"milestone": "M1.3", "name": "aapt2_release_manifest_game_flags", "status": "FAIL", "rc": 1, "detail": "missing aapt2"})
            else:
                checks.append({"milestone": "M1.3", "name": "check_jni_exports_release", "status": "FAIL", "rc": 1, "detail": f"missing {RELEASE_APK}"})
                checks.append({"milestone": "M1.7", "name": "check_arm64_isa_release", "status": "FAIL", "rc": 1, "detail": f"missing {RELEASE_APK}"})
                checks.append({"milestone": "M1.3", "name": "aapt2_release_manifest_game_flags", "status": "FAIL", "rc": 1, "detail": f"missing {RELEASE_APK}"})

            if DEBUG_REPRO_APK.is_file():
                with zipfile.ZipFile(DEBUG_REPRO_APK, "r") as zf:
                    names = set(zf.namelist())
                    has_hwasan = "lib/arm64-v8a/libclang_rt.hwasan-aarch64-android.so" in names
                    has_wrap = "lib/arm64-v8a/wrap.sh" in names
                    wrap_exec = False
                    if has_wrap:
                        zi = zf.getinfo("lib/arm64-v8a/wrap.sh")
                        mode = (zi.external_attr >> 16) & 0o777
                        wrap_exec = (mode == 0o755) or bool(mode & stat.S_IXUSR)
                dbg_ok = has_hwasan and has_wrap and wrap_exec
                if aapt2:
                    ap = subprocess.run([aapt2, "dump", "xmltree", str(DEBUG_REPRO_APK), "--file", "AndroidManifest.xml"], capture_output=True, text=True, check=False)
                    dbg_ok = dbg_ok and ("0x0101000f)=true" in ap.stdout or "0x0101000f)=(type 0x12)0xffffffff" in ap.stdout)
                checks.append({
                    "milestone": "M1.7",
                    "name": "debug_repro_hwasan_packaging",
                    "status": "PASS" if dbg_ok else "FAIL",
                    "rc": 0 if dbg_ok else 1,
                    "detail": f"hwasan={has_hwasan} wrap={has_wrap} wrap_exec={wrap_exec}",
                })
            else:
                checks.append({"milestone": "M1.7", "name": "debug_repro_hwasan_packaging", "status": "FAIL", "rc": 1, "detail": f"missing {DEBUG_REPRO_APK}"})

            # ---- M1.8 / M1.2 Matrix summary ----
            mchecks, m_nav, m_pwr = _check_matrix_summary()
            checks.extend(mchecks)
            nav_warnings.extend(m_nav)
            power_warnings.extend(m_pwr)

    # Roll up per-milestone status and final verdict
    milestones: Dict[str, str] = {}
    blocking_reasons: List[str] = []
    for c in checks:
        ms = c["milestone"]
        st = c["status"]
        if st == "FAIL":
            milestones[ms] = "FAIL"
            blocking_reasons.append(f"{ms}:{c['name']}: {c.get('detail', 'FAIL')}")
        elif ms not in milestones or milestones[ms] == "SKIP_SIM_ONLY":
            milestones[ms] = st

    overall_pass = len(blocking_reasons) == 0
    verdict = {
        "schema_version": "dw8-phase-a-gate-verdict/v1",
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "mode": "sim-only" if args.sim_only else "full",
        "overall_pass": overall_pass,
        "milestones": milestones,
        "blocking_reasons": blocking_reasons,
        "nav_warnings": nav_warnings,
        "power_warnings": power_warnings,
        "checks": checks,
    }

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(verdict, indent=2) + "\n", encoding="utf-8")

    print(f"[phase_a_gates] mode={verdict['mode']} overall_pass={overall_pass} -> {out_path}")
    for c in checks:
        d = f" ({c['detail']})" if c.get("detail") else ""
        print(f"  [{c['status']:16s}] {c['milestone']} {c['name']}{d}")
    return 0 if overall_pass else 1


if __name__ == "__main__":
    sys.exit(main())
