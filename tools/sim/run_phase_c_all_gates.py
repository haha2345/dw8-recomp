#!/usr/bin/env python3
"""
tools/sim/run_phase_c_all_gates.py

Unified Phase C gate runner (M3.0 WP-C0, extensible for M3.1..M3.12).
Writes machine-readable `phase_c_gate_verdict.json` with schema
`dw8-phase-c-gate-verdict/v1` and explicit `scope_tier` (`core|rescoped|stretch`).

Usage:
  python3 tools/sim/run_phase_c_all_gates.py [--stage m3.0] [--milestone M3.0]
      [--milestones M3.0] [--all] [--out PATH] [--repo-root PATH]
      [--sim-kit PATH] [--phase-a-verdict PATH] [--phase-b-verdict PATH]
      [--so PATH] [--skip-unittest]
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Callable, Dict, List, Optional, Set, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from gate_common import (  # noqa: E402
    REPO_ROOT,
    find_ndk_tool,
    load_verdict_json,
    make_check,
    print_verdict_summary,
    resolve_release_symbol_dir,
    rollup_milestones,
    run_step,
    sha256_file,
    write_verdict_json,
)
import run_phase_b_all_gates as pb_gates  # noqa: E402

PHASE_C_VERDICT_SCHEMA = "dw8-phase-c-gate-verdict/v1"
PHASE_A_VERDICT_SCHEMA = "dw8-phase-a-gate-verdict/v1"
PHASE_B_VERDICT_SCHEMA = "dw8-phase-b-gate-verdict/v1"
PHASE_A_EXPECTED_CHECK_COUNT = 32
PHASE_B_EXPECTED_CHECK_COUNT = 48
VALID_SCOPE_TIERS = ("core", "rescoped", "stretch")

EXPECTED_BRANCH = "y700-phase-c"
EXPECTED_BASE_TAG = "y700-phase-c-base"

# RT-C08: single global macro & forbidden Host-only test automation symbols/modules
DEPRECATED_AUTOMATION_MACROS = (
    "DW8_HOST_TEST_AUTOMATION",
    "DW8_ENABLE_TEST_AUTOMATION",
)
FORBIDDEN_TEST_SYMBOL_PREFIXES = (
    "dw8_det_",
    "dw8_mem_scan_",
    "dw8_nav_",
    "dw8_cheat_",
    "dw8_combat_",
)
FORBIDDEN_TEST_SYMBOL_RE = re.compile(
    r"^(?:_?|_Z\d+)(" + "|".join(re.escape(p) for p in FORBIDDEN_TEST_SYMBOL_PREFIXES) + r")"
)
ALLOWED_ANDROID_HOST_PC_FILES: Set[str] = {
    "host_pc/dw8_pgo_harness.c",
}
HOST_PC_DW8_SRC_RE = re.compile(r"host_pc/dw8_[A-Za-z0-9_]+\.(?:c|cc|cpp|cxx)")

PHASE_C_ALL_MILESTONES = (
    "M3.0",
    "M3.1",
    "M3.2",
    "M3.3",
    "M3.4",
    "M3.5",
    "M3.6",
    "M3.7",
    "M3.8",
    "M3.9",
    "M3.10",
    "M3.11",
    "M3.12",
)

DEFAULT_OUT = REPO_ROOT / "build" / "host_pc" / "y700_matrix_out" / "phase_c_gate_verdict.json"
DEFAULT_PHASE_A_VERDICT = REPO_ROOT / "build" / "host_pc" / "y700_matrix_out" / "phase_a_gate_verdict.json"
DEFAULT_PHASE_B_VERDICT = REPO_ROOT / "build" / "host_pc" / "y700_matrix_out" / "phase_b_gate_verdict.json"
DEFAULT_SIM_KIT = Path(os.environ.get("Y700_SIM_KIT_DIR", str(Path.home() / "workspace" / "y700-sim-kit")))


def _canonical_milestone(raw: str) -> str:
    s = raw.strip()
    if s.lower().startswith("m"):
        return "M" + s[1:]
    return s.upper()


def _find_nm_tool() -> Optional[str]:
    return find_ndk_tool("llvm-nm") or shutil.which("llvm-nm") or shutil.which("nm")


def _resolve_android_so_candidates(repo_root: Path) -> List[Path]:
    cands: List[Path] = []
    sym_dir, _ = resolve_release_symbol_dir(repo_root)
    if sym_dir is not None:
        for name in ("libdw8recomp.so.bolt.unstripped", "libdw8recomp.so.unstripped", "libdw8recomp.so.prebolt"):
            p = sym_dir / name
            if p.is_file():
                cands.append(p)
                break
    for rel in (
        "build/android_arm64/cmake_arm64/libdw8recomp.so",
        "build/android_arm64/cmake_arm64/libdw8recomp.so.prebolt",
        "build/android_arm64/jniLibs/arm64-v8a/libdw8recomp.so",
        "build/android_arm64/release_staged/libdw8recomp.so",
    ):
        p = repo_root / rel
        if p.is_file():
            cands.append(p)
    # Deduplicate by resolved path while preserving order
    seen: Set[Path] = set()
    uniq: List[Path] = []
    for p in cands:
        rp = p.resolve()
        if rp not in seen:
            seen.add(rp)
            uniq.append(p)
    return uniq


def scan_symbol_lines_for_forbidden_test_symbols(nm_output: str) -> Tuple[List[str], int]:
    """Return (unique_sorted_forbidden_symbols, total_symbol_count) from nm/llvm-nm stdout."""
    total = 0
    hits: Set[str] = set()
    for raw_line in nm_output.splitlines():
        line = raw_line.strip()
        if not line or line.endswith(":"):
            continue
        parts = line.split()
        if not parts:
            continue
        sym = parts[-1]
        # Skip nm status noise lines like "no symbols"
        if line.lower().endswith("no symbols"):
            continue
        total += 1
        if FORBIDDEN_TEST_SYMBOL_RE.match(sym):
            hits.add(sym)
    return sorted(hits), total


# ---------------------------------------------------------------------------
# M3.0 Check (a): Git branch y700-phase-c & tag y700-phase-c-base
# ---------------------------------------------------------------------------

def check_git_branch_and_base_tag(repo_root: Path, git_repo: Optional[Path] = None) -> dict:
    target_repo = git_repo if git_repo is not None else repo_root
    errs: List[str] = []
    branch = ""
    head_sha = ""
    tag_sha = ""

    br = subprocess.run(
        ["git", "-C", str(target_repo), "rev-parse", "--abbrev-ref", "HEAD"],
        capture_output=True, text=True, check=False,
    )
    if br.returncode != 0:
        errs.append(f"git rev-parse branch failed ({target_repo}): {(br.stderr or br.stdout).strip()}")
    else:
        branch = br.stdout.strip()
        if branch != EXPECTED_BRANCH:
            errs.append(f"current branch={branch!r} != {EXPECTED_BRANCH!r} (repo={target_repo})")

    hr = subprocess.run(
        ["git", "-C", str(target_repo), "rev-parse", "HEAD"],
        capture_output=True, text=True, check=False,
    )
    if hr.returncode == 0:
        head_sha = hr.stdout.strip()

    tr = subprocess.run(
        ["git", "-C", str(target_repo), "rev-parse", "--verify", f"refs/tags/{EXPECTED_BASE_TAG}"],
        capture_output=True, text=True, check=False,
    )
    if tr.returncode != 0:
        errs.append(f"missing git tag refs/tags/{EXPECTED_BASE_TAG} (repo={target_repo})")
    else:
        tag_sha = tr.stdout.strip()
        anc = subprocess.run(
            ["git", "-C", str(target_repo), "merge-base", "--is-ancestor", EXPECTED_BASE_TAG, "HEAD"],
            capture_output=True, text=True, check=False,
        )
        if anc.returncode != 0:
            errs.append(f"tag {EXPECTED_BASE_TAG} ({tag_sha[:10]}) is not an ancestor of HEAD ({head_sha[:10]})")

    ok = len(errs) == 0
    return make_check(
        "M3.0",
        "git_branch_and_base_tag",
        ok,
        detail=f"branch={branch} tag={EXPECTED_BASE_TAG}({tag_sha[:8]}) head={head_sha[:8]}" if ok else "; ".join(errs),
        scope_tier="core",
    )


# ---------------------------------------------------------------------------
# M3.0 Check (b): Phase A 32/32 PASS & Phase B 48/48 PASS prerequisites
# ---------------------------------------------------------------------------

def _check_verdict_prerequisite(
    name: str,
    verdict_path: Path,
    expected_schema: str,
    expected_count: int,
    require_mode: Optional[str] = None,
) -> dict:
    if not verdict_path.is_file():
        return make_check("M3.0", name, False, detail=f"missing verdict: {verdict_path}", scope_tier="core")
    try:
        data = load_verdict_json(verdict_path)
    except (OSError, json.JSONDecodeError, ValueError) as exc:
        return make_check("M3.0", name, False, detail=f"invalid verdict JSON: {exc}", scope_tier="core")

    errs: List[str] = []
    if data.get("schema_version") != expected_schema:
        errs.append(f"schema_version={data.get('schema_version')!r} != {expected_schema!r}")
    if require_mode is not None and data.get("mode") != require_mode:
        errs.append(f"mode={data.get('mode')!r} != {require_mode!r}")
    if data.get("overall_pass") is not True:
        errs.append(f"overall_pass={data.get('overall_pass')!r}")
    blocking = data.get("blocking_reasons")
    if not isinstance(blocking, list) or len(blocking) != 0:
        errs.append(f"blocking_reasons={blocking!r}")
    checks = data.get("checks")
    passed_n = 0
    total_n = 0
    if not isinstance(checks, list):
        errs.append("checks is not a list")
    else:
        total_n = len(checks)
        passed_n = sum(1 for c in checks if isinstance(c, dict) and c.get("status") == "PASS")
        if total_n != expected_count or passed_n != expected_count:
            errs.append(f"checks passed={passed_n}/{total_n} (expected {expected_count}/{expected_count})")

    ok = len(errs) == 0
    return make_check(
        "M3.0",
        name,
        ok,
        detail=f"{passed_n}/{total_n} PASS" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_phase_a_and_b_prerequisites(phase_a_path: Path, phase_b_path: Path) -> List[dict]:
    return [
        _check_verdict_prerequisite(
            "phase_a_prerequisite_32_of_32",
            phase_a_path,
            PHASE_A_VERDICT_SCHEMA,
            PHASE_A_EXPECTED_CHECK_COUNT,
            require_mode="full",
        ),
        _check_verdict_prerequisite(
            "phase_b_prerequisite_48_of_48",
            phase_b_path,
            PHASE_B_VERDICT_SCHEMA,
            PHASE_B_EXPECTED_CHECK_COUNT,
            require_mode="phase-b",
        ),
    ]


# ---------------------------------------------------------------------------
# M3.0 Check (c): Three-way source-table parity + zero Phase C host_pc modules
# ---------------------------------------------------------------------------

def _extract_cmake_android_blocks(cmake_text: str) -> List[Tuple[int, str]]:
    """Return (lineno, stripped_line) for all non-comment lines inside if(ANDROID)...endif() blocks."""
    out: List[Tuple[int, str]] = []
    depth = 0
    for lineno, raw in enumerate(cmake_text.splitlines(), 1):
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if depth == 0:
            if re.match(r"^if\s*\(\s*ANDROID\b", stripped, flags=re.IGNORECASE):
                depth = 1
                out.append((lineno, stripped))
            continue
        out.append((lineno, stripped))
        if re.match(r"^if\s*\(", stripped, flags=re.IGNORECASE):
            depth += 1
        elif re.match(r"^endif\s*\(", stripped, flags=re.IGNORECASE):
            depth -= 1
    return out


def check_phase_c_three_way_source_table(repo_root: Path) -> dict:
    base = pb_gates.check_three_way_source_table(repo_root)
    errs: List[str] = []
    if base["status"] != "PASS":
        errs.append(base["detail"])

    # Enforce RT-C08 narrowly:
    #   (1) Parsed 3-way runtime source sets (CMake DW8_RUNTIME_*, build_host.sh C_SOURCES/CXX_SOURCES/DEBUG_C_SOURCES,
    #       build_apk.sh PGO_*_SRCS) must contain ZERO Phase C host_pc/dw8_*.c test modules.
    #   (2) Shared modular fragments (cmake/m1..m4_sources.cmake, host_pc/modules.d/m1..m4.sh) and
    #       ALL Android build files (build_apk.sh, android/app/src/main/cpp/CMakeLists.txt, and
    #       if(ANDROID) blocks in root CMakeLists.txt) must contain ZERO host_pc/dw8_*.c test modules.
    #   (Host-only executable targets in build_host.sh and non-Android CMakeLists.txt MAY reference
    #    host_pc/dw8_*.c when gated by DW8_TEST_AUTOMATION=1.)
    forbidden_hits: List[str] = []

    root_cmake = repo_root / "CMakeLists.txt"
    if root_cmake.is_file():
        cm_txt = root_cmake.read_text(encoding="utf-8", errors="replace")
        cm_srcs, _ = pb_gates._extract_cmake_sources(
            cm_txt,
            {"DW8_RUNTIME_C_SOURCES", "DW8_RUNTIME_CXX_SOURCES", "DW8_DEBUG_C_SOURCES", "DW8_MOD_RUNTIME_SOURCES"},
        )
        for src in cm_srcs:
            if HOST_PC_DW8_SRC_RE.fullmatch(src) and src not in ALLOWED_ANDROID_HOST_PC_FILES:
                forbidden_hits.append(f"CMakeLists.txt:runtime_set:{src}")
        for lineno, stripped in _extract_cmake_android_blocks(cm_txt):
            for hit in HOST_PC_DW8_SRC_RE.findall(stripped):
                if hit not in ALLOWED_ANDROID_HOST_PC_FILES:
                    forbidden_hits.append(f"CMakeLists.txt:{lineno}(if(ANDROID)):{hit}")

    host_build = repo_root / "host_pc" / "build_host.sh"
    if host_build.is_file():
        bh_txt = host_build.read_text(encoding="utf-8", errors="replace")
        bh_srcs, _ = pb_gates._extract_bash_array_sources(
            bh_txt,
            {"C_SOURCES", "CXX_SOURCES", "DEBUG_C_SOURCES", "MOD_C_SOURCES", "MOD_CXX_SOURCES"},
        )
        for src in bh_srcs:
            if HOST_PC_DW8_SRC_RE.fullmatch(src) and src not in ALLOWED_ANDROID_HOST_PC_FILES:
                forbidden_hits.append(f"host_pc/build_host.sh:runtime_set:{src}")

    strict_files = [
        repo_root / "tools" / "android" / "build_apk.sh",
        repo_root / "android" / "app" / "src" / "main" / "cpp" / "CMakeLists.txt",
    ]
    for m_idx in (1, 2, 3, 4):
        strict_files.append(repo_root / "cmake" / f"m{m_idx}_sources.cmake")
        strict_files.append(repo_root / "host_pc" / "modules.d" / f"m{m_idx}.sh")

    for rf in strict_files:
        if not rf.is_file():
            continue
        txt = rf.read_text(encoding="utf-8", errors="replace")
        for lineno, line in enumerate(txt.splitlines(), 1):
            stripped = line.strip()
            if stripped.startswith("#"):
                continue
            for hit in HOST_PC_DW8_SRC_RE.findall(stripped):
                if hit not in ALLOWED_ANDROID_HOST_PC_FILES:
                    rel = rf.relative_to(repo_root)
                    forbidden_hits.append(f"{rel}:{lineno}:{hit}")

    if forbidden_hits:
        errs.append(f"forbidden host_pc/dw8_*.c in runtime/Android tables: {sorted(set(forbidden_hits))}")

    ok = len(errs) == 0
    return make_check(
        "M3.0",
        "three_way_source_table_guard",
        ok,
        detail=f"{base['detail']} host_pc_test_leaks=0" if ok else "; ".join(errs),
        scope_tier="core",
    )


# ---------------------------------------------------------------------------
# M3.0 Check (d): y700-sim-kit Phase A patch reverse dry-run + SHA-256 lock
# ---------------------------------------------------------------------------

def check_sim_kit_phase_a_patch_reverse(repo_root: Path, sim_kit: Path) -> dict:
    patch_path = repo_root / "tools" / "sim" / "patches" / "y700_sim_kit_phase_a.patch"
    manifest_path = repo_root / "tools" / "sim" / "patches" / "y700_sim_kit_phase_a_manifest.json"
    if not patch_path.is_file() or not manifest_path.is_file():
        return make_check(
            "M3.0",
            "y700_sim_kit_phase_a_patch_reverse",
            False,
            detail=f"missing patch or manifest under {patch_path.parent}",
            scope_tier="core",
        )
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return make_check("M3.0", "y700_sim_kit_phase_a_patch_reverse", False, detail=f"bad manifest: {exc}", scope_tier="core")

    got_sha = sha256_file(patch_path)
    want_sha = manifest.get("patch_sha256")
    if got_sha != want_sha:
        return make_check(
            "M3.0",
            "y700_sim_kit_phase_a_patch_reverse",
            False,
            detail=f"patch sha256 mismatch: got={got_sha} want={want_sha}",
            scope_tier="core",
        )
    if not sim_kit.is_dir():
        return make_check(
            "M3.0",
            "y700_sim_kit_phase_a_patch_reverse",
            False,
            detail=f"missing sim-kit directory: {sim_kit}",
            scope_tier="core",
        )
    res = run_step(
        "M3.0",
        "y700_sim_kit_phase_a_patch_reverse",
        ["patch", "-p1", "-R", "--dry-run", "-i", str(patch_path)],
        cwd=sim_kit,
        scope_tier="core",
    )
    if res["status"] == "PASS":
        res["detail"] = f"sha256={got_sha[:12]} reverse_dry_run=PASS"
    return res


# ---------------------------------------------------------------------------
# M3.0 Check (e): Single global macro DW8_TEST_AUTOMATION & isolation (RT-C08)
# ---------------------------------------------------------------------------

def _scan_deprecated_macros(repo_root: Path) -> List[str]:
    hits: List[str] = []
    self_names = {"run_phase_c_all_gates.py", "test_phase_c_gates.py"}
    scan_paths = [
        repo_root / "CMakeLists.txt",
        repo_root / "host_pc" / "build_host.sh",
        repo_root / "tools" / "android" / "build_apk.sh",
        repo_root / "android" / "app" / "src" / "main" / "cpp" / "CMakeLists.txt",
    ]
    for d_rel in ("runtime", "host_pc", "tools/android", "tools/sim"):
        d = repo_root / d_rel
        if not d.is_dir():
            continue
        for p in sorted(d.rglob("*")):
            if p.is_file() and p.suffix in (".c", ".cc", ".cpp", ".h", ".hpp", ".sh", ".py", ".cmake"):
                if p.name in self_names:
                    continue
                scan_paths.append(p)
    seen: Set[Path] = set()
    for p in scan_paths:
        if not p.is_file():
            continue
        rp = p.resolve()
        if rp in seen:
            continue
        seen.add(rp)
        txt = p.read_text(encoding="utf-8", errors="replace")
        for macro in DEPRECATED_AUTOMATION_MACROS:
            if macro in txt:
                hits.append(f"{p.relative_to(repo_root)}:{macro}")
    return hits


def check_dw8_test_automation_guard(repo_root: Path, run_cli_probe: bool = True) -> dict:
    errs: List[str] = []
    root_cmake = repo_root / "CMakeLists.txt"
    android_cmake = repo_root / "android" / "app" / "src" / "main" / "cpp" / "CMakeLists.txt"
    build_host = repo_root / "host_pc" / "build_host.sh"
    build_apk = repo_root / "tools" / "android" / "build_apk.sh"

    for f in (root_cmake, android_cmake, build_host, build_apk):
        if not f.is_file():
            errs.append(f"missing {f.relative_to(repo_root)}")
    if errs:
        return make_check("M3.0", "dw8_test_automation_guard", False, detail="; ".join(errs), scope_tier="core")

    cm_txt = root_cmake.read_text(encoding="utf-8", errors="replace")
    ac_txt = android_cmake.read_text(encoding="utf-8", errors="replace")
    bh_txt = build_host.read_text(encoding="utf-8", errors="replace")
    ba_txt = build_apk.read_text(encoding="utf-8", errors="replace")

    # 1. Root CMakeLists.txt: default Host=1, Android=0, FATAL_ERROR on Android non-0
    if "DW8_TEST_AUTOMATION" not in cm_txt:
        errs.append("CMakeLists.txt missing DW8_TEST_AUTOMATION")
    if "FATAL_ERROR" not in cm_txt or "RT-C08" not in cm_txt:
        errs.append("CMakeLists.txt missing Android RT-C08 FATAL_ERROR guard")
    if 'set(DW8_TEST_AUTOMATION "1"' not in cm_txt or 'set(DW8_TEST_AUTOMATION "0"' not in cm_txt:
        errs.append("CMakeLists.txt missing explicit Host=1 / Android=0 defaults for DW8_TEST_AUTOMATION")
    if "DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}" not in cm_txt:
        errs.append("CMakeLists.txt does not propagate DW8_TEST_AUTOMATION compile definition")

    # 2. Android CMakeLists.txt: zero host_pc/dw8_*.c and zero non-zero DW8_TEST_AUTOMATION
    for hit in HOST_PC_DW8_SRC_RE.findall(ac_txt):
        errs.append(f"android CMakeLists.txt references forbidden {hit}")
    if re.search(r"DW8_TEST_AUTOMATION\s*=\s*(?!0\b)\S+", ac_txt):
        errs.append("android CMakeLists.txt sets non-zero DW8_TEST_AUTOMATION")

    # 3. host_pc/build_host.sh: default 1, overridable via 0, passes -DDW8_TEST_AUTOMATION=
    if 'DW8_TEST_AUTOMATION="${DW8_TEST_AUTOMATION:-1}"' not in bh_txt:
        errs.append("host_pc/build_host.sh missing DW8_TEST_AUTOMATION default=1")
    if "-DDW8_TEST_AUTOMATION=${DW8_TEST_AUTOMATION}" not in bh_txt:
        errs.append("host_pc/build_host.sh does not pass -DDW8_TEST_AUTOMATION=${DW8_TEST_AUTOMATION}")

    # 4. tools/android/build_apk.sh: hard reject !=0, passes -DDW8_TEST_AUTOMATION=0, 5-prefix symbol audit
    if 'DW8_TEST_AUTOMATION="${DW8_TEST_AUTOMATION:-0}"' not in ba_txt:
        errs.append("build_apk.sh missing DW8_TEST_AUTOMATION default=0")
    if 'if [[ "$DW8_TEST_AUTOMATION" != "0" ]]' not in ba_txt:
        errs.append("build_apk.sh missing hard-fail guard for DW8_TEST_AUTOMATION != 0")
    if "-DDW8_TEST_AUTOMATION=0" not in ba_txt:
        errs.append("build_apk.sh missing -DDW8_TEST_AUTOMATION=0")
    for pfx in FORBIDDEN_TEST_SYMBOL_PREFIXES:
        if pfx not in ba_txt:
            errs.append(f"build_apk.sh symbol audit missing forbidden prefix '{pfx}'")

    # 5. Deprecated macro names banned repo-wide
    dep_hits = _scan_deprecated_macros(repo_root)
    if dep_hits:
        errs.append(f"deprecated test macros found: {dep_hits[:10]}")

    # 6. Live CLI probe against build_apk.sh (if requested and bash exists)
    cli_note = "cli_probe=skipped"
    if run_cli_probe:
        bash = shutil.which("bash")
        if not bash:
            errs.append("bash not found for build_apk.sh CLI probe")
        else:
            for variant in ("release", "debug-repro"):
                env_bad = dict(os.environ)
                env_bad["DW8_TEST_AUTOMATION"] = "1"
                rb = subprocess.run(
                    [bash, str(build_apk), "--variant", variant, "--check-automation-guard"],
                    env=env_bad, cwd=str(repo_root), capture_output=True, text=True, check=False,
                )
                if rb.returncode == 0:
                    errs.append(f"build_apk.sh --variant {variant} failed to reject DW8_TEST_AUTOMATION=1")
                env_ok = dict(os.environ)
                env_ok["DW8_TEST_AUTOMATION"] = "0"
                ro = subprocess.run(
                    [bash, str(build_apk), "--variant", variant, "--check-automation-guard"],
                    env=env_ok, cwd=str(repo_root), capture_output=True, text=True, check=False,
                )
                if ro.returncode != 0:
                    errs.append(
                        f"build_apk.sh --variant {variant} rejected clean DW8_TEST_AUTOMATION=0: "
                        f"{(ro.stderr or ro.stdout).strip()[-200:]}"
                    )
            cli_note = "cli_probe=release+debug-repro(1->FAIL,0->PASS)"

    ok = len(errs) == 0
    return make_check(
        "M3.0",
        "dw8_test_automation_guard",
        ok,
        detail=f"macro=DW8_TEST_AUTOMATION prefixes=5 deprecated=0 {cli_note}" if ok else "; ".join(errs),
        scope_tier="core",
    )


# ---------------------------------------------------------------------------
# M3.0 Check (f): Android .so 0 forbidden test symbols audit (RT-C08)
# ---------------------------------------------------------------------------

def check_android_so_zero_test_symbols(
    so_path: Optional[Path] = None,
    repo_root: Path = REPO_ROOT,
    nm_bin: Optional[str] = None,
) -> dict:
    nm = nm_bin or _find_nm_tool()
    if not nm:
        return make_check("M3.0", "android_so_zero_test_symbols", False, detail="missing llvm-nm/nm", scope_tier="core")

    targets = [so_path] if so_path is not None else _resolve_android_so_candidates(repo_root)
    if not targets:
        return make_check(
            "M3.0",
            "android_so_zero_test_symbols",
            False,
            detail=f"no Android libdw8recomp.so found under {repo_root}/build/",
            scope_tier="core",
        )

    errs: List[str] = []
    summaries: List[str] = []
    for target in targets:
        if not target.is_file():
            errs.append(f"missing .so: {target}")
            continue
        r = subprocess.run([nm, str(target)], capture_output=True, text=True, check=False)
        if r.returncode != 0:
            errs.append(f"nm failed on {target.name}: {(r.stderr or r.stdout).strip()[:160]}")
            continue
        hits, total = scan_symbol_lines_for_forbidden_test_symbols(r.stdout)
        # If stripped .so yields 0 symbols with default nm, retry with -D (dynamic symbols)
        mode_tag = "sym"
        if total == 0:
            rd = subprocess.run([nm, "-D", str(target)], capture_output=True, text=True, check=False)
            if rd.returncode == 0:
                hits, total = scan_symbol_lines_for_forbidden_test_symbols(rd.stdout)
                mode_tag = "dyn"
        if total == 0:
            errs.append(f"0 symbols parsed from {target.name} (refusing silent pass)")
            continue
        if hits:
            errs.append(f"{target.name} contains forbidden test symbol(s): {hits[:20]}")
        else:
            summaries.append(f"{target.name}({mode_tag}={total},hits=0)")

    ok = len(errs) == 0
    return make_check(
        "M3.0",
        "android_so_zero_test_symbols",
        ok,
        detail="; ".join(summaries) if ok else "; ".join(errs),
        scope_tier="core",
    )


# ---------------------------------------------------------------------------
# M3.0 Check (g): docs links & size budgets (check_docs_links.py)
# ---------------------------------------------------------------------------

def check_docs_links(repo_root: Path) -> dict:
    script = repo_root / "tools" / "docs" / "check_docs_links.py"
    if not script.is_file():
        return make_check("M3.0", "docs_links_and_size_budgets", False, detail=f"missing {script}", scope_tier="core")
    r = run_step(
        "M3.0",
        "docs_links_and_size_budgets",
        [sys.executable, str(script), "--repo", str(repo_root)],
        cwd=repo_root,
        timeout_s=60,
        scope_tier="core",
    )
    if r["status"] == "PASS":
        r["detail"] = "broken_links=0 size_violations=0"
    return r


def _run_m3_0_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    git_repo: Path = ctx.get("git_repo") or repo_root
    sim_kit: Path = ctx["sim_kit"]
    pa_path: Path = ctx["phase_a_verdict"]
    pb_path: Path = ctx["phase_b_verdict"]
    so_path: Optional[Path] = ctx.get("so_path")
    skip_unittest: bool = bool(ctx.get("skip_unittest"))

    checks: List[dict] = [
        check_git_branch_and_base_tag(repo_root, git_repo=git_repo),
        *check_phase_a_and_b_prerequisites(pa_path, pb_path),
        check_phase_c_three_way_source_table(repo_root),
        check_sim_kit_phase_a_patch_reverse(repo_root, sim_kit),
        check_dw8_test_automation_guard(repo_root, run_cli_probe=True),
        check_android_so_zero_test_symbols(so_path=so_path, repo_root=repo_root),
        check_docs_links(repo_root),
    ]
    if not skip_unittest:
        test_py = repo_root / "tools" / "sim" / "test_phase_c_gates.py"
        if test_py.is_file():
            checks.append(
                run_step(
                    "M3.0",
                    "test_phase_c_gates_unittest",
                    [sys.executable, str(test_py)],
                    cwd=repo_root,
                    timeout_s=120,
                    scope_tier="core",
                )
            )
        else:
            checks.append(make_check("M3.0", "test_phase_c_gates_unittest", False, detail=f"missing {test_py}", scope_tier="core"))
    return checks


MILESTONE_HOOKS: Dict[str, Callable[[dict], List[dict]]] = {
    "M3.0": _run_m3_0_checks,
}


def run_phase_c_gates(
    repo_root: Path,
    phase_a_verdict_path: Path,
    phase_b_verdict_path: Path,
    out_path: Path,
    milestones_requested: Optional[List[str]] = None,
    sim_kit: Optional[Path] = None,
    git_repo: Optional[Path] = None,
    so_path: Optional[Path] = None,
    skip_unittest: bool = False,
    mode: str = "stage",
) -> dict:
    requested = [_canonical_milestone(m) for m in (milestones_requested or ["M3.0"])]
    eff_sim_kit = sim_kit if sim_kit is not None else DEFAULT_SIM_KIT
    ctx = {
        "repo_root": repo_root,
        "git_repo": git_repo if git_repo is not None else repo_root,
        "phase_a_verdict": phase_a_verdict_path,
        "phase_b_verdict": phase_b_verdict_path,
        "sim_kit": eff_sim_kit,
        "so_path": so_path,
        "skip_unittest": skip_unittest,
    }
    checks: List[dict] = []
    for ms in requested:
        hook = MILESTONE_HOOKS.get(ms)
        if hook is None:
            checks.append(
                make_check(
                    ms,
                    f"{ms.lower()}_not_implemented",
                    False,
                    detail=f"milestone {ms} is not yet implemented",
                    rc=2,
                    scope_tier="core",
                    status="NOT_IMPLEMENTED",
                )
            )
            continue
        checks.extend(hook(ctx))

    for c in checks:
        if c.get("scope_tier") not in VALID_SCOPE_TIERS:
            c["status"] = "FAIL"
            c["rc"] = 1
            c["detail"] = f"invalid scope_tier={c.get('scope_tier')!r}; " + c.get("detail", "")

    milestones_map: Dict[str, str] = {}
    blocking_reasons: List[str] = []
    for c in checks:
        ms = c["milestone"]
        st = c["status"]
        if st in ("FAIL", "NOT_IMPLEMENTED"):
            milestones_map[ms] = st if milestones_map.get(ms) != "FAIL" else "FAIL"
            blocking_reasons.append(f"{ms}:{c['name']}: {c.get('detail', st)}")
        elif ms not in milestones_map:
            milestones_map[ms] = st

    unimplemented = [m for m in PHASE_C_ALL_MILESTONES if m not in MILESTONE_HOOKS]
    verdict = {
        "schema_version": PHASE_C_VERDICT_SCHEMA,
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "mode": mode,
        "milestones_requested": requested,
        "unimplemented_milestones": unimplemented,
        "overall_pass": len(blocking_reasons) == 0,
        "milestones": milestones_map,
        "blocking_reasons": blocking_reasons,
        "checks": checks,
    }
    write_verdict_json(out_path, verdict)
    return verdict


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Run unified Phase C gate checks (M3.0..M3.12).")
    ap.add_argument("--stage", default="", help="Single stage/milestone to run (e.g. m3.0)")
    ap.add_argument("--milestone", default="", help="Alias for --stage (e.g. m3.0 / M3.0)")
    ap.add_argument("--milestones", default="", help="Comma-separated Phase C milestones (e.g. M3.0,M3.1)")
    ap.add_argument("--all", action="store_true", help="Evaluate all M3.0..M3.12 (unimplemented honestly fail as NOT_IMPLEMENTED)")
    ap.add_argument("--repo-root", default=str(REPO_ROOT), help="Repository root path")
    ap.add_argument("--git-repo", default="", help="Authoritative git repository path (defaults to --repo-root)")
    ap.add_argument("--out", default="", help="Output path for phase_c_gate_verdict.json")
    ap.add_argument("--phase-a-verdict", default="", help="Path to phase_a_gate_verdict.json")
    ap.add_argument("--phase-b-verdict", default="", help="Path to phase_b_gate_verdict.json")
    ap.add_argument("--sim-kit", default=str(DEFAULT_SIM_KIT), help="Path to y700-sim-kit root")
    ap.add_argument("--so", default="", help="Optional override path for Android libdw8recomp.so symbol audit")
    ap.add_argument("--skip-unittest", action="store_true", help="Skip running test_phase_c_gates.py inside M3.0")
    args = ap.parse_args(argv)

    repo_root = Path(args.repo_root).resolve()
    git_repo = Path(args.git_repo).resolve() if args.git_repo else repo_root
    out_path = Path(args.out) if args.out else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "phase_c_gate_verdict.json")
    pa_path = Path(args.phase_a_verdict) if args.phase_a_verdict else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "phase_a_gate_verdict.json")
    pb_path = Path(args.phase_b_verdict) if args.phase_b_verdict else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "phase_b_gate_verdict.json")
    sim_kit_path = Path(args.sim_kit) if args.sim_kit else DEFAULT_SIM_KIT
    so_path = Path(args.so) if args.so else None

    if args.all:
        requested = list(PHASE_C_ALL_MILESTONES)
        mode = "all"
    elif args.milestones:
        requested = [m.strip() for m in args.milestones.split(",") if m.strip()]
        mode = "milestones"
    elif args.stage or args.milestone:
        target = args.stage or args.milestone
        requested = [target]
        mode = f"stage:{_canonical_milestone(target)}"
    else:
        requested = list(PHASE_C_ALL_MILESTONES)
        mode = "all"

    verdict = run_phase_c_gates(
        repo_root=repo_root,
        phase_a_verdict_path=pa_path,
        phase_b_verdict_path=pb_path,
        out_path=out_path,
        milestones_requested=requested,
        sim_kit=sim_kit_path,
        git_repo=git_repo,
        so_path=so_path,
        skip_unittest=args.skip_unittest,
        mode=mode,
    )
    print_verdict_summary("phase_c_gates", verdict, out_path)
    return 0 if verdict["overall_pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
