#!/usr/bin/env python3
"""
tools/sim/gate_common.py

Shared gate execution, binary/APK inspection, matrix verification, and verdict
I/O utilities reused by `run_phase_a_all_gates.py` and `run_phase_b_all_gates.py`.
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
MATRIX_SUMMARY_JSON = REPO_ROOT / "build" / "host_pc" / "y700_matrix_out" / "matrix_summary.json"
NDK_VERSION = "28.2.13676358"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def find_ndk_tool(name: str) -> Optional[str]:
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


def find_sdk_build_tool(name: str) -> Optional[str]:
    bt_root = Path(os.environ.get("ANDROID_SDK_ROOT", str(Path.home() / "android-sdk"))) / "build-tools"
    if bt_root.is_dir():
        versions = sorted((p for p in bt_root.iterdir() if p.is_dir()), reverse=True)
        for v in versions:
            cand = v / name
            if cand.is_file():
                return str(cand)
    return shutil.which(name)


def resolve_release_symbol_dir(repo_root: Path = REPO_ROOT) -> Tuple[Optional[Path], Optional[str]]:
    sym_root = repo_root / "build" / "symbols"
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


def make_check(
    milestone: str,
    name: str,
    ok: bool,
    detail: str = "",
    rc: Optional[int] = None,
    elapsed_s: Optional[float] = None,
    scope_tier: Optional[str] = None,
    status: Optional[str] = None,
) -> dict:
    item: dict = {
        "milestone": milestone,
        "name": name,
        "status": status if status is not None else ("PASS" if ok else "FAIL"),
        "rc": rc if rc is not None else (0 if ok else 1),
        "detail": detail,
    }
    if elapsed_s is not None:
        item["elapsed_s"] = round(elapsed_s, 2)
    if scope_tier is not None:
        item["scope_tier"] = scope_tier
    return item


def _run_step(
    milestone: str,
    name: str,
    cmd: List[str],
    env: Optional[dict] = None,
    cwd: Optional[Path] = None,
    timeout_s: int = 300,
    scope_tier: Optional[str] = None,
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
        return make_check(
            milestone=milestone,
            name=name,
            ok=ok,
            detail=detail,
            rc=proc.returncode,
            elapsed_s=time.monotonic() - t0,
            scope_tier=scope_tier,
        )
    except subprocess.TimeoutExpired:
        return make_check(
            milestone=milestone,
            name=name,
            ok=False,
            detail=f"timeout after {timeout_s}s",
            rc=124,
            elapsed_s=time.monotonic() - t0,
            scope_tier=scope_tier,
        )
    except FileNotFoundError as exc:
        return make_check(
            milestone=milestone,
            name=name,
            ok=False,
            detail=f"missing executable: {exc}",
            rc=-1,
            elapsed_s=time.monotonic() - t0,
            scope_tier=scope_tier,
        )


def _compile_and_run_c_test(
    milestone: str,
    name: str,
    sources: List[Path],
    extra_flags: List[str],
    tmp_dir: Path,
    run_args: Optional[List[str]] = None,
    repo_root: Path = REPO_ROOT,
    scope_tier: Optional[str] = None,
) -> dict:
    has_cpp = any(s.suffix in (".cpp", ".cc", ".cxx") for s in sources)
    c_cc = shutil.which("clang")
    cxx_cc = shutil.which("clang++")
    if not c_cc or (has_cpp and not cxx_cc):
        return make_check(milestone, name, False, detail="missing clang/clang++", rc=-1, scope_tier=scope_tier)
    out_bin = tmp_dir / name
    objs: List[str] = []
    c_flags = [f for f in extra_flags if not f.startswith("-std=c++") and not f.startswith("-l")]
    cxx_flags = [f for f in extra_flags if not f.startswith("-std=c11") and not f.startswith("-l")]
    link_libs = [f for f in extra_flags if f.startswith("-l")]
    for idx, src in enumerate(sources):
        is_cpp_src = src.suffix in (".cpp", ".cc", ".cxx")
        obj = tmp_dir / f"{name}_{idx}.o"
        comp = (
            [cxx_cc, "-O1", "-g", f"-I{repo_root}", f"-I{repo_root / 'runtime'}"] + cxx_flags + ["-c", str(src), "-o", str(obj)]
            if is_cpp_src
            else [c_cc, "-O1", "-g", f"-I{repo_root}", f"-I{repo_root / 'runtime'}"] + c_flags + ["-c", str(src), "-o", str(obj)]
        )
        br = _run_step(milestone, f"{name}_build", comp, cwd=repo_root, timeout_s=120, scope_tier=scope_tier)
        if br["status"] != "PASS":
            return br
        objs.append(str(obj))
    linker = cxx_cc if has_cpp else c_cc
    lr = _run_step(
        milestone,
        f"{name}_link",
        [linker] + objs + ["-pthread"] + link_libs + ["-o", str(out_bin)],
        cwd=repo_root,
        timeout_s=120,
        scope_tier=scope_tier,
    )
    if lr["status"] != "PASS":
        return lr
    return _run_step(milestone, name, [str(out_bin)] + (run_args or []), cwd=repo_root, timeout_s=120, scope_tier=scope_tier)


def _check_apk_cert(
    milestone: str,
    name: str,
    apk_path: Path,
    expected_sha: str,
    apksigner: Optional[str],
    scope_tier: Optional[str] = None,
) -> dict:
    if not apk_path.is_file():
        return make_check(milestone, name, False, detail=f"missing {apk_path}", scope_tier=scope_tier)
    if not apksigner:
        return make_check(milestone, name, False, detail="missing apksigner", scope_tier=scope_tier)
    proc = subprocess.run([apksigner, "verify", "--verbose", "--print-certs", str(apk_path)], capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        return make_check(
            milestone,
            name,
            False,
            detail=(proc.stderr or proc.stdout).strip()[-240:],
            rc=proc.returncode,
            scope_tier=scope_tier,
        )
    got_sha = ""
    for line in proc.stdout.splitlines():
        if "Signer #1 certificate SHA-256 digest:" in line:
            got_sha = line.split(":", 1)[1].strip().lower()
            break
    ok = got_sha == expected_sha.lower()
    return make_check(
        milestone,
        name,
        ok,
        detail=f"sha256={got_sha}" if ok else f"got={got_sha} want={expected_sha}",
        scope_tier=scope_tier,
    )


def _check_matrix_summary(
    matrix_summary_json: Optional[Path] = None,
    vvl_scenario_id: str = "S9_LavapipeVVL_StrictAudit",
) -> Tuple[List[dict], List[str], List[str]]:
    checks: List[dict] = []
    nav_warnings: List[str] = []
    power_warnings: List[str] = []
    summary_path = matrix_summary_json if matrix_summary_json is not None else MATRIX_SUMMARY_JSON
    if not summary_path.is_file():
        checks.append(make_check("M1.8", "matrix_summary_v2", False, detail=f"missing {summary_path}"))
        return checks, nav_warnings, power_warnings
    try:
        ms = json.loads(summary_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        checks.append(make_check("M1.8", "matrix_summary_v2", False, detail=f"invalid JSON {summary_path}: {exc}"))
        return checks, nav_warnings, power_warnings
    verdict = ms.get("verdict", {})
    nav_warnings = list(verdict.get("nav_warnings", []))
    power_warnings = list(verdict.get("power_warnings", []))
    errs = []
    if ms.get("schema_version") != "dw8-y700-matrix/v2":
        errs.append(f"schema_version={ms.get('schema_version')}")
    if not verdict.get("overall_pass"):
        errs.append(f"verdict.overall_pass={verdict.get('overall_pass')} reasons={verdict.get('blocking_reasons')}")
    fast_by_id = {r["id"]: r for r in ms.get("fast_track", []) if isinstance(r, dict) and "id" in r}
    s9 = fast_by_id.get(vvl_scenario_id, {})
    s9_vuid = (s9.get("parsed", {}) or {}).get("max_vuid", 1)
    s9_ok = s9.get("status") == "PASS" and s9_vuid == 0
    if not s9_ok:
        errs.append(f"S9 VVL failed: status={s9.get('status')} vuid={s9_vuid}")
    checks.append(make_check("M1.2", "matrix_vvl_s9_zero_vuid", s9_ok, detail=f"vuid={(s9.get('parsed', {}) or {}).get('max_vuid')}"))
    w2_by_id = {r["id"]: r for r in ms.get("wave2", []) if isinstance(r, dict) and "id" in r}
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
    checks.append(make_check("M1.8", "matrix_summary_v2", not errs, detail="" if not errs else "; ".join(errs)))
    return checks, nav_warnings, power_warnings


def rollup_milestones(checks: List[dict]) -> Tuple[Dict[str, str], List[str]]:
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
    return milestones, blocking_reasons


def load_verdict_json(path: Path) -> dict:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ValueError(f"verdict JSON must be an object: {path}")
    return data


def write_verdict_json(out_path: Path, verdict: dict) -> None:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(verdict, indent=2) + "\n", encoding="utf-8")


def print_verdict_summary(tag: str, verdict: dict, out_path: Path) -> None:
    print(f"[{tag}] mode={verdict['mode']} overall_pass={verdict['overall_pass']} -> {out_path}")
    for c in verdict["checks"]:
        tier = f" [{c['scope_tier']}]" if c.get("scope_tier") else ""
        d = f" ({c['detail']})" if c.get("detail") else ""
        print(f"  [{c['status']:16s}] {c['milestone']} {c['name']}{tier}{d}")


# Public aliases (non-underscored) matching helper semantics
run_step = _run_step
compile_and_run_c_test = _compile_and_run_c_test
check_apk_cert = _check_apk_cert
check_matrix_summary = _check_matrix_summary
