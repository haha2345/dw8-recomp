#!/usr/bin/env python3
"""
tools/sim/run_phase_a_all_gates.py

Unified Phase A gate runner (AUDIT #25, §2.3 & M1.8.1).
Runs all automated Phase A verification checks and emits a machine-readable
phase_a_gate_verdict.json with explicit per-milestone status and zero silent skips.

Usage:
  python3 tools/sim/run_phase_a_all_gates.py [--sim-only] [--out PATH] [--s3-metrics-json PATH]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Optional

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
DEFAULT_OUT = REPO_ROOT / "build" / "host_pc" / "y700_matrix_out" / "phase_a_gate_verdict.json"
DEFAULT_GAME_DIR = Path(os.environ.get("DW8_GAME_DIR", str(Path.home() / "workspace" / "DW8_Canonical")))
DEFAULT_SIM_KIT = Path(os.environ.get("Y700_SIM_KIT_DIR", str(Path.home() / "workspace" / "y700-sim-kit")))
DEFAULT_BASELINE_JSON = REPO_ROOT / "tests" / "fixtures" / "phase_a_perf_baseline.json"
DEFAULT_MODEL_V2 = SCRIPT_DIR / "models" / "y700_calibrated_perf_model_v2.json"
PATCH_PATH = SCRIPT_DIR / "patches" / "y700_sim_kit_phase_a.patch"
PATCH_MANIFEST_PATH = SCRIPT_DIR / "patches" / "y700_sim_kit_phase_a_manifest.json"


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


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
        return {
            "milestone": "M1.0",
            "name": "y700_sim_kit_patch_reverse_check",
            "status": "SKIP_MISSING_KIT",
            "rc": 0,
            "detail": f"{DEFAULT_SIM_KIT} not present",
        }
    return _run_step(
        "M1.0",
        "y700_sim_kit_patch_reverse_check",
        ["patch", "-p1", "--dry-run", "-R", "-i", str(PATCH_PATH)],
        cwd=DEFAULT_SIM_KIT,
    )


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
    # Apples-to-apples note: baseline JSON records dw8_main_ms_per_frame=0.0; compare prod+enc directly.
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


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Run unified Phase A gate checks.")
    ap.add_argument("--sim-only", action="store_true", help="Skip NDK/APK/QEMU gates (for run_y700_calibrated_sim.sh --mode gates)")
    ap.add_argument("--out", default=str(DEFAULT_OUT), help="Output path for phase_a_gate_verdict.json")
    ap.add_argument("--game-dir", default=str(DEFAULT_GAME_DIR))
    ap.add_argument("--s3-metrics-json", default="")
    args = ap.parse_args(argv)

    checks: List[dict] = []

    # M1.0: Asset preflight, fixtures SHA256SUMS, v2 model mirror, patch reverse-check
    game_dir = Path(args.game_dir)
    if game_dir.is_dir() and (game_dir / "Launch.exe").is_file():
        pf_out = Path(args.out).parent / "preflight_assets.json"
        checks.append(_run_step("M1.0", "check_dw8_assets_canonical", [sys.executable, str(SCRIPT_DIR / "check_dw8_assets.py"), str(game_dir), str(pf_out)]))
    else:
        checks.append({"milestone": "M1.0", "name": "check_dw8_assets_canonical", "status": "FAIL", "rc": 2, "detail": f"missing DW8_Canonical at {game_dir}"})
    checks.append(_check_model_v2())
    checks.append(_check_patch_integrity())

    # M1.5: audit_sim_quality self-test, test_phase_a_gates.py, matrix dry-run 13/41
    checks.append(_run_step("M1.5", "audit_sim_quality_selftest", [sys.executable, str(SCRIPT_DIR / "audit_sim_quality.py"), "--self-test"]))
    checks.append(_run_step("M1.5", "test_phase_a_gates_unittest", [sys.executable, "-m", "unittest", "tools/sim/test_phase_a_gates.py", "-v"], timeout_s=300))
    dr = _run_step("M1.5", "matrix_dry_run_13_41", [sys.executable, str(SCRIPT_DIR / "run_y700_parallel_matrix.py"), "--dry-run"])
    checks.append(dr)

    # Sim-kit selftest + twin selftest if present
    st_bin = DEFAULT_SIM_KIT / "build" / "y700_sim_selftest"
    if st_bin.is_file():
        env_st = os.environ.copy()
        env_st["Y700_SIM_ALLOWLIST"] = str(DEFAULT_SIM_KIT / "device_profile" / "y700_vk_allowlist.txt")
        checks.append(_run_step("M1.0", "y700_sim_selftest", [str(st_bin)], env=env_st))
    else:
        checks.append({"milestone": "M1.0", "name": "y700_sim_selftest", "status": "FAIL", "rc": 1, "detail": f"missing {st_bin}"})

    # M1.8 perf regression check
    s3_cand = Path(args.s3_metrics_json) if args.s3_metrics_json else None
    if s3_cand is None:
        auto_s3 = REPO_ROOT / "build" / "host_pc" / "s3_perf_baseline" / "s3_current.json"
        if auto_s3.is_file():
            s3_cand = auto_s3
    checks.append(_check_perf_regression(s3_cand, sim_only=args.sim_only))

    if args.sim_only:
        for ms, nm in (
            ("M1.2", "android_hor_plus_zero_hits"),
            ("M1.3", "kotlin_jvm_tests"),
            ("M1.6", "arm64_qemu_m164b"),
            ("M1.7", "ndk_apk_static_gates"),
        ):
            checks.append({"milestone": ms, "name": nm, "status": "SKIP_SIM_ONLY", "rc": 0, "detail": "skipped due to --sim-only"})
    else:
        checks.append(_check_hor_plus_zero_hits())
        jvm_sh = REPO_ROOT / "tools" / "android" / "run_kotlin_jvm_tests.sh"
        checks.append(_run_step("M1.3", "kotlin_jvm_tests", ["bash", str(jvm_sh)]) if jvm_sh.is_file() else {"milestone": "M1.3", "name": "kotlin_jvm_tests", "status": "FAIL", "rc": 1, "detail": "missing run_kotlin_jvm_tests.sh"})
        cert_txt = REPO_ROOT / "tools" / "android" / "expected_signing_cert_sha256.txt"
        checks.append({"milestone": "M1.7", "name": "expected_signing_cert_sha256", "status": "PASS" if cert_txt.is_file() and len(cert_txt.read_text(encoding="utf-8").strip()) == 64 else "FAIL", "rc": 0 if cert_txt.is_file() else 1, "detail": str(cert_txt)})
        for script_name, ms in (("check_x28_abi.py", "M1.6"), ("check_jni_exports.py", "M1.3"), ("check_arm64_isa.sh", "M1.7")):
            sp = REPO_ROOT / "tools" / "android" / script_name
            checks.append({"milestone": ms, "name": f"exists_{script_name}", "status": "PASS" if sp.is_file() else "FAIL", "rc": 0 if sp.is_file() else 1, "detail": "" if sp.is_file() else f"missing {sp}"})

        # Verify built ARM64 APK / QEMU artifacts if available
        arm64_so = REPO_ROOT / "build" / "android_arm64" / "jniLibs" / "arm64-v8a" / "libdw8recomp.so"
        if arm64_so.is_file():
            checks.append(_run_step("M1.3", "check_jni_exports", [sys.executable, str(REPO_ROOT / "tools" / "android" / "check_jni_exports.py"), str(arm64_so)]))
            checks.append(_run_step("M1.7", "check_arm64_isa", ["bash", str(REPO_ROOT / "tools" / "android" / "check_arm64_isa.sh"), str(arm64_so)]))
        else:
            checks.append({"milestone": "M1.7", "name": "built_arm64_so_present", "status": "FAIL", "rc": 1, "detail": f"missing {arm64_so}"})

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
        "nav_warnings": [],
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
