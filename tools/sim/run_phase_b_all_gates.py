#!/usr/bin/env python3
"""
tools/sim/run_phase_b_all_gates.py

Unified Phase B gate runner (M2.0 WP-B0, extensible for M2.1..M2.11).
Writes machine-readable `phase_b_gate_verdict.json` with schema
`dw8-phase-b-gate-verdict/v1` and explicit `scope_tier` (`core|rescoped|stretch`)
on every check.

Usage:
  python3 tools/sim/run_phase_b_all_gates.py [--phase-a] [--phase-b] [--all]
      [--milestones M2.0] [--out PATH] [--phase-a-verdict PATH]
      [--repo-root PATH] [--sim-kit PATH] [--vvl-summary PATH]
      [--phase-b-sim-kit-patch PATH]
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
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
    _run_step,
    load_verdict_json,
    make_check,
    print_verdict_summary,
    rollup_milestones,
    write_verdict_json,
)

PHASE_B_VERDICT_SCHEMA = "dw8-phase-b-gate-verdict/v1"
PHASE_A_VERDICT_SCHEMA = "dw8-phase-a-gate-verdict/v1"
PHASE_A_EXPECTED_CHECK_COUNT = 32
VALID_SCOPE_TIERS = ("core", "rescoped", "stretch")

EXPECTED_VVL_SIM_KIT_PROFILE_ID = "S7_LavapipeVVL_StrictAudit"
EXPECTED_VVL_MATRIX_SCENARIO_ID = "S9_LavapipeVVL_StrictAudit"

# Minimal, explicitly justified platform-exclusive allowlist for the three-way
# source-table guard. Every entry MUST have a concrete platform/binary reason.
PLATFORM_EXCLUSIVE_ALLOWLIST: Dict[str, str] = {
    "host_pc/dw8_pgo_harness.c": (
        "Android ARM64 PGO harness main() entry point only; "
        "compiled solely into dw8_pgo_harness_arm64 inside build_apk.sh, not dw8_runtime."
    ),
}

SRC_EXTENSIONS = (".c", ".cc", ".cpp", ".cxx")

DEFAULT_OUT = REPO_ROOT / "build" / "host_pc" / "y700_matrix_out" / "phase_b_gate_verdict.json"
DEFAULT_PHASE_A_VERDICT = REPO_ROOT / "build" / "host_pc" / "y700_matrix_out" / "phase_a_gate_verdict.json"
DEFAULT_SIM_KIT = Path(os.environ.get("Y700_SIM_KIT_DIR", str(Path.home() / "workspace" / "y700-sim-kit")))


def _is_finite_number(val: object) -> bool:
    if isinstance(val, bool) or not isinstance(val, (int, float)):
        return False
    return math.isfinite(float(val))


def _norm_rel_path(raw: str) -> str:
    p = raw.strip().strip('"').strip("'").replace("\\", "/")
    for prefix in (
        "${DW8_REPO_ROOT}/",
        "${CMAKE_CURRENT_SOURCE_DIR}/",
        "$REPO_ROOT/",
        "${REPO_ROOT}/",
    ):
        if p.startswith(prefix):
            p = p[len(prefix):]
    if p.startswith("${DW8_RUNTIME_DIR}/"):
        p = "runtime/" + p[len("${DW8_RUNTIME_DIR}/"):]
    while p.startswith("./"):
        p = p[2:]
    return re.sub(r"/{2,}", "/", p)


def _strip_hash_comment(line: str) -> str:
    in_squote = False
    in_dquote = False
    i = 0
    while i < len(line):
        ch = line[i]
        if ch == "\\" and in_dquote and i + 1 < len(line):
            i += 2
            continue
        if ch == "'" and not in_dquote:
            in_squote = not in_squote
        elif ch == '"' and not in_squote:
            in_dquote = not in_dquote
        elif ch == "#" and not in_squote and not in_dquote:
            return line[:i]
        i += 1
    return line


def _extract_cmake_sources(cmake_text: str, target_vars: Set[str]) -> Tuple[List[str], List[str]]:
    """Extract concrete C/C++ source paths assigned via set() or list(APPEND) to target_vars."""
    cleaned_lines = [_strip_hash_comment(ln) for ln in cmake_text.splitlines()]
    cleaned = "\n".join(cleaned_lines)
    found: List[str] = []
    # Match set(VAR ...) and list(APPEND VAR ...)
    for m in re.finditer(r"\b(?:set\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)|list\s*\(\s*APPEND\s+([A-Za-z_][A-Za-z0-9_]*))\b([^)]*)\)", cleaned, flags=re.DOTALL):
        var = m.group(1) or m.group(2)
        if var not in target_vars:
            continue
        body = m.group(3)
        for tok in re.findall(r'"[^"]+"|[^\s;()]+', body):
            if "$(" in tok or tok.startswith("PROPERTIES"):
                continue
            norm = _norm_rel_path(tok)
            if "$" in norm:
                continue
            if norm.endswith(SRC_EXTENSIONS):
                found.append(norm)
    dups = sorted({p for p in found if found.count(p) > 1})
    return found, dups


def _extract_bash_array_sources(sh_text: str, target_vars: Set[str]) -> Tuple[List[str], List[str]]:
    """Extract concrete C/C++ source paths from bash VAR=(...) / VAR+=(...) assignments."""
    cleaned_lines = [_strip_hash_comment(ln) for ln in sh_text.splitlines()]
    cleaned = "\n".join(cleaned_lines)
    found: List[str] = []
    for m in re.finditer(r"(?m)^\s*([A-Za-z_][A-Za-z0-9_]*)\s*\+?=\s*\((.*?)\)", cleaned, flags=re.DOTALL):
        var = m.group(1)
        if var not in target_vars:
            continue
        body = m.group(2)
        for tok in re.findall(r'"[^"]+"|\'[^\']+\'|[^\s]+', body):
            norm = _norm_rel_path(tok)
            if "$" in norm:
                continue
            if norm.endswith(SRC_EXTENSIONS):
                found.append(norm)
    dups = sorted({p for p in found if found.count(p) > 1})
    return found, dups


# ---------------------------------------------------------------------------
# M2.0 Check (a): Phase A Prerequisite Gate (32/32 PASS, mode=full)
# ---------------------------------------------------------------------------

def check_phase_a_prerequisite(phase_a_verdict_path: Path) -> dict:
    if not phase_a_verdict_path.is_file():
        return make_check(
            "M2.0",
            "phase_a_prerequisite_32_of_32",
            False,
            detail=f"missing Phase A verdict: {phase_a_verdict_path}",
            scope_tier="core",
        )
    try:
        data = load_verdict_json(phase_a_verdict_path)
    except (OSError, json.JSONDecodeError, ValueError) as exc:
        return make_check(
            "M2.0",
            "phase_a_prerequisite_32_of_32",
            False,
            detail=f"invalid Phase A verdict JSON: {exc}",
            scope_tier="core",
        )
    errs: List[str] = []
    if data.get("schema_version") != PHASE_A_VERDICT_SCHEMA:
        errs.append(f"schema_version={data.get('schema_version')!r} != {PHASE_A_VERDICT_SCHEMA!r}")
    if data.get("mode") != "full":
        errs.append(f"mode={data.get('mode')!r} != 'full'")
    if data.get("overall_pass") is not True:
        errs.append(f"overall_pass={data.get('overall_pass')!r}")
    blocking = data.get("blocking_reasons")
    if not isinstance(blocking, list) or len(blocking) != 0:
        errs.append(f"blocking_reasons={blocking!r}")
    checks = data.get("checks")
    if not isinstance(checks, list):
        errs.append("checks is not a list")
        passed_n = 0
        total_n = 0
    else:
        total_n = len(checks)
        passed_n = sum(1 for c in checks if isinstance(c, dict) and c.get("status") == "PASS")
        if total_n != PHASE_A_EXPECTED_CHECK_COUNT or passed_n != PHASE_A_EXPECTED_CHECK_COUNT:
            errs.append(f"checks passed={passed_n}/{total_n} (expected {PHASE_A_EXPECTED_CHECK_COUNT}/{PHASE_A_EXPECTED_CHECK_COUNT})")
    ok = len(errs) == 0
    return make_check(
        "M2.0",
        "phase_a_prerequisite_32_of_32",
        ok,
        detail=f"{passed_n}/{total_n} PASS" if ok else "; ".join(errs),
        scope_tier="core",
    )


# ---------------------------------------------------------------------------
# M2.0 Check (b): Three-Way Source-Table Static Guard (RT-03 / NEW-B16)
# ---------------------------------------------------------------------------

def check_three_way_source_table(
    repo_root: Path,
    allowlist: Optional[Dict[str, str]] = None,
) -> dict:
    eff_allow = PLATFORM_EXCLUSIVE_ALLOWLIST if allowlist is None else allowlist
    cmake_root_file = repo_root / "CMakeLists.txt"
    host_build_file = repo_root / "host_pc" / "build_host.sh"
    build_apk_file = repo_root / "tools" / "android" / "build_apk.sh"

    errs: List[str] = []
    for req in (cmake_root_file, host_build_file, build_apk_file):
        if not req.is_file():
            errs.append(f"missing registry file: {req}")
    if errs:
        return make_check("M2.0", "three_way_source_table_guard", False, detail="; ".join(errs), scope_tier="core")

    cmake_list, cmake_dups = _extract_cmake_sources(
        cmake_root_file.read_text(encoding="utf-8", errors="replace"),
        {"DW8_RUNTIME_C_SOURCES", "DW8_RUNTIME_CXX_SOURCES", "DW8_DEBUG_C_SOURCES"},
    )
    host_list, host_dups = _extract_bash_array_sources(
        host_build_file.read_text(encoding="utf-8", errors="replace"),
        {"C_SOURCES", "CXX_SOURCES", "DEBUG_C_SOURCES"},
    )
    pgo_list, pgo_dups = _extract_bash_array_sources(
        build_apk_file.read_text(encoding="utf-8", errors="replace"),
        {"PGO_C_SRCS", "PGO_NO_X28_C_SRCS", "PGO_CXX_SRCS"},
    )

    if cmake_dups:
        errs.append(f"CMakeLists.txt duplicates: {cmake_dups}")
    if host_dups:
        errs.append(f"build_host.sh duplicates: {host_dups}")
    if pgo_dups:
        errs.append(f"build_apk.sh duplicates: {pgo_dups}")

    cmake_set: Set[str] = set(cmake_list)
    host_set: Set[str] = set(host_list)
    pgo_set: Set[str] = set(pgo_list)

    # Parse m1..m4 fragments and verify per-milestone parity too
    for m_idx in (1, 2, 3, 4):
        cm_f = repo_root / "cmake" / f"m{m_idx}_sources.cmake"
        sh_f = repo_root / "host_pc" / "modules.d" / f"m{m_idx}.sh"
        if not cm_f.is_file():
            errs.append(f"missing {cm_f.relative_to(repo_root)}")
            continue
        if not sh_f.is_file():
            errs.append(f"missing {sh_f.relative_to(repo_root)}")
            continue
        cm_srcs, cm_d = _extract_cmake_sources(cm_f.read_text(encoding="utf-8", errors="replace"), {"DW8_MOD_RUNTIME_SOURCES"})
        sh_srcs, sh_d = _extract_bash_array_sources(sh_f.read_text(encoding="utf-8", errors="replace"), {"MOD_C_SOURCES", "MOD_CXX_SOURCES"})
        if cm_d:
            errs.append(f"m{m_idx}_sources.cmake duplicates: {cm_d}")
        if sh_d:
            errs.append(f"m{m_idx}.sh duplicates: {sh_d}")
        cm_s, sh_s = set(cm_srcs), set(sh_srcs)
        if cm_s != sh_s:
            errs.append(
                f"m{m_idx} parity mismatch: only_cmake={sorted(cm_s - sh_s)} only_sh={sorted(sh_s - cm_s)}"
            )
        cmake_set.update(cm_s)
        host_set.update(sh_s)

    if not cmake_set or not host_set or not pgo_set:
        errs.append(f"empty registry parsed: cmake={len(cmake_set)} host={len(host_set)} pgo={len(pgo_set)}")

    # Verify every concrete file referenced in any registry exists on disk
    all_raw = cmake_set | host_set | pgo_set
    missing_on_disk = sorted(p for p in all_raw if not (repo_root / p).is_file())
    if missing_on_disk:
        errs.append(f"missing on disk: {missing_on_disk}")

    # Apply strictly justified platform-exclusive allowlist
    allow_keys = set(eff_allow.keys())
    cmake_eff = cmake_set - allow_keys
    host_eff = host_set - allow_keys
    pgo_eff = pgo_set - allow_keys

    diff_ch = sorted(cmake_eff ^ host_eff)
    diff_cp = sorted(cmake_eff ^ pgo_eff)
    diff_hp = sorted(host_eff ^ pgo_eff)
    if diff_ch:
        errs.append(f"cmake^host_sh={diff_ch} (only_cmake={sorted(cmake_eff - host_eff)}, only_host={sorted(host_eff - cmake_eff)})")
    if diff_cp:
        errs.append(f"cmake^pgo={diff_cp} (only_cmake={sorted(cmake_eff - pgo_eff)}, only_pgo={sorted(pgo_eff - cmake_eff)})")
    if diff_hp:
        errs.append(f"host_sh^pgo={diff_hp} (only_host={sorted(host_eff - pgo_eff)}, only_pgo={sorted(pgo_eff - host_eff)})")

    ok = len(errs) == 0
    detail = (
        f"synced={len(cmake_eff)} allowlisted={sorted(all_raw & allow_keys)}"
        if ok
        else "; ".join(errs)
    )
    return make_check("M2.0", "three_way_source_table_guard", ok, detail=detail, scope_tier="core")


# ---------------------------------------------------------------------------
# M2.0 Check (c): Kotlin JVM SRC_FILES Static Guard (RT-03)
# ---------------------------------------------------------------------------

def _strip_kotlin_comments_and_strings(text: str) -> str:
    out: List[str] = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "/" and nxt == "*":
            i += 2
            depth = 1
            while i < n and depth > 0:
                if i + 1 < n and text[i:i + 2] == "/*":
                    depth += 1
                    i += 2
                elif i + 1 < n and text[i:i + 2] == "*/":
                    depth -= 1
                    i += 2
                else:
                    if text[i] == "\n":
                        out.append("\n")
                    i += 1
            continue
        if text.startswith('"""', i):
            i += 3
            while i < n and not text.startswith('"""', i):
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            i += 3
            out.append('""')
            continue
        if ch == '"':
            i += 1
            while i < n and text[i] != '"':
                if text[i] == "\\" and i + 1 < n:
                    i += 2
                    continue
                i += 1
            i += 1
            out.append('""')
            continue
        if ch == "'":
            i += 1
            while i < n and text[i] != "'":
                if text[i] == "\\" and i + 1 < n:
                    i += 2
                    continue
                i += 1
            i += 1
            out.append("''")
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _extract_kt_src_files(sh_text: str) -> List[str]:
    """Extract SRC_FILES candidate entries from tools/android/run_kotlin_jvm_tests.sh."""
    cleaned = "\n".join(_strip_hash_comment(ln) for ln in sh_text.splitlines())
    found: List[str] = []
    # Match `for candidate in ...; do`
    for m in re.finditer(r"(?m)^\s*for\s+candidate\s+in\s+(.*?);\s*do\b", cleaned, flags=re.DOTALL):
        body = m.group(1).replace("\\\n", " ")
        for tok in re.findall(r'"[^"]+"|\'[^\']+\'|[^\s]+', body):
            t = tok.strip('"').strip("'")
            t = t.replace("${SRC_DIR}/", "").replace("$SRC_DIR/", "")
            if t.endswith(".kt"):
                found.append(t)
    # Also support direct SRC_FILES+=(...) additions
    for m in re.finditer(r"(?m)^\s*SRC_FILES\s*\+?=\s*\((.*?)\)", cleaned, flags=re.DOTALL):
        body = m.group(1)
        for tok in re.findall(r'"[^"]+"|\'[^\']+\'|[^\s]+', body):
            t = tok.strip('"').strip("'")
            t = t.replace("${SRC_DIR}/", "").replace("$SRC_DIR/", "")
            if t.endswith(".kt"):
                found.append(t)
    return found


def _extract_kt_top_level_decls(clean_kt: str) -> Tuple[Set[str], Set[str]]:
    """Return (type_decls, all_decls) at brace depth 0."""
    type_decls: Set[str] = set()
    all_decls: Set[str] = set()
    depth = 0
    for line in clean_kt.splitlines():
        if depth == 0:
            tm = re.match(
                r"^\s*(?:(?:public|internal|private|open|abstract|final|sealed|data|enum|value|inline|annotation)\s+)*"
                r"(?:class|interface|object|typealias)\s+([A-Za-z_][A-Za-z0-9_]*)\b",
                line,
            )
            if tm:
                sym = tm.group(1)
                type_decls.add(sym)
                all_decls.add(sym)
            fm = re.match(
                r"^\s*(?:(?:public|internal|private|inline|suspend|operator|infix|tailrec)\s+)*"
                r"(?:fun|val|var)\s+(?:<[^>]+>\s*)?(?:[A-Za-z_][A-Za-z0-9_.]*\.)?([A-Za-z_][A-Za-z0-9_]*)\b",
                line,
            )
            if fm:
                all_decls.add(fm.group(1))
        depth += line.count("{") - line.count("}")
        if depth < 0:
            depth = 0
    return type_decls, all_decls


def check_kotlin_jvm_src_files(repo_root: Path) -> dict:
    runner_sh = repo_root / "tools" / "android" / "run_kotlin_jvm_tests.sh"
    src_dir = repo_root / "android" / "app" / "src" / "main" / "java" / "com" / "dw8recomp"
    test_dir = repo_root / "tests" / "kotlin"

    errs: List[str] = []
    if not runner_sh.is_file():
        return make_check("M2.0", "kotlin_jvm_src_files_guard", False, detail=f"missing {runner_sh}", scope_tier="core")
    if not src_dir.is_dir():
        return make_check("M2.0", "kotlin_jvm_src_files_guard", False, detail=f"missing {src_dir}", scope_tier="core")
    if not test_dir.is_dir():
        return make_check("M2.0", "kotlin_jvm_src_files_guard", False, detail=f"missing {test_dir}", scope_tier="core")

    listed_entries = _extract_kt_src_files(runner_sh.read_text(encoding="utf-8", errors="replace"))
    if not listed_entries:
        return make_check("M2.0", "kotlin_jvm_src_files_guard", False, detail="no SRC_FILES parsed from run_kotlin_jvm_tests.sh", scope_tier="core")

    listed_set: Set[str] = set(listed_entries)
    missing_on_disk = sorted(name for name in listed_set if not (src_dir / name).is_file())
    if missing_on_disk:
        errs.append(f"SRC_FILES missing on disk: {missing_on_disk}")

    # Build symbol -> defining .kt file index for com.dw8recomp
    type_sym_to_files: Dict[str, Set[str]] = {}
    any_sym_to_files: Dict[str, Set[str]] = {}
    for kt_file in sorted(src_dir.glob("*.kt")):
        clean = _strip_kotlin_comments_and_strings(kt_file.read_text(encoding="utf-8", errors="replace"))
        tdecls, adecls = _extract_kt_top_level_decls(clean)
        for s in tdecls:
            type_sym_to_files.setdefault(s, set()).add(kt_file.name)
        for s in adecls:
            any_sym_to_files.setdefault(s, set()).add(kt_file.name)

    test_files = sorted(test_dir.rglob("*.kt"))
    if not test_files:
        errs.append(f"no Kotlin test files found under {test_dir}")

    referenced_files: Dict[str, Set[str]] = {}
    for tf in test_files:
        raw = tf.read_text(encoding="utf-8", errors="replace")
        clean = _strip_kotlin_comments_and_strings(raw)
        pkg_m = re.search(r"(?m)^\s*package\s+([A-Za-z0-9_.]+)", clean)
        pkg = pkg_m.group(1) if pkg_m else ""
        _, local_decls = _extract_kt_top_level_decls(clean)

        # 1. Explicit imports from com.dw8recomp
        for im in re.finditer(r"(?m)^\s*import\s+com\.dw8recomp\.([A-Za-z_][A-Za-z0-9_]*)", clean):
            sym = im.group(1)
            for fname in any_sym_to_files.get(sym, ()):
                referenced_files.setdefault(fname, set()).add(f"{tf.name}:{sym}")

        # 2. Same-package identifier references to top-level types
        if pkg == "com.dw8recomp":
            # Strip import/package lines so only code body is scanned
            body = re.sub(r"(?m)^\s*(?:package|import)\s+.*$", "", clean)
            idents = set(re.findall(r"\b([A-Za-z_][A-Za-z0-9_]*)\b", body))
            for sym in idents:
                if sym in local_decls:
                    continue
                for fname in type_sym_to_files.get(sym, ()):
                    referenced_files.setdefault(fname, set()).add(f"{tf.name}:{sym}")

    missing_from_src_files = sorted(f for f in referenced_files if f not in listed_set)
    if missing_from_src_files:
        details = [f"{f} (used by {sorted(referenced_files[f])[:3]})" for f in missing_from_src_files]
        errs.append("referenced pure .kt missing from SRC_FILES: " + ", ".join(details))

    ok = len(errs) == 0
    return make_check(
        "M2.0",
        "kotlin_jvm_src_files_guard",
        ok,
        detail=(
            f"src_files={len(listed_set)} referenced={sorted(referenced_files.keys())} tests={len(test_files)}"
            if ok
            else "; ".join(errs)
        ),
        scope_tier="core",
    )


# ---------------------------------------------------------------------------
# M2.0 Check (d): VVL S7/S9 Alignment Guard (NEW-B17 / ERR-B25)
# ---------------------------------------------------------------------------

def check_vvl_s7_s9_alignment(
    repo_root: Path,
    sim_kit: Optional[Path] = None,
    vvl_summary_path: Optional[Path] = None,
) -> dict:
    sim_sh = repo_root / "tools" / "sim" / "run_y700_calibrated_sim.sh"
    mat_py = repo_root / "tools" / "sim" / "run_y700_parallel_matrix.py"
    errs: List[str] = []

    if not sim_sh.is_file():
        return make_check("M2.0", "vvl_s7_s9_alignment_guard", False, detail=f"missing {sim_sh}", scope_tier="core")
    if not mat_py.is_file():
        return make_check("M2.0", "vvl_s7_s9_alignment_guard", False, detail=f"missing {mat_py}", scope_tier="core")

    sh_txt = sim_sh.read_text(encoding="utf-8", errors="replace")
    py_txt = mat_py.read_text(encoding="utf-8", errors="replace")

    sh_prof_m = re.search(r'(?m)^\s*(?:export\s+)?VVL_SIM_KIT_PROFILE_ID="([^"]+)"', sh_txt)
    sh_mat_m = re.search(r'(?m)^\s*(?:export\s+)?VVL_MATRIX_SCENARIO_ID="([^"]+)"', sh_txt)
    py_prof_m = re.search(r'(?m)^\s*VVL_SIM_KIT_PROFILE_ID\s*=\s*["\']([^"\']+)["\']', py_txt)
    py_mat_m = re.search(r'(?m)^\s*VVL_MATRIX_SCENARIO_ID\s*=\s*["\']([^"\']+)["\']', py_txt)

    sh_prof = sh_prof_m.group(1) if sh_prof_m else None
    sh_mat = sh_mat_m.group(1) if sh_mat_m else None
    py_prof = py_prof_m.group(1) if py_prof_m else None
    py_mat = py_mat_m.group(1) if py_mat_m else None

    if sh_prof != EXPECTED_VVL_SIM_KIT_PROFILE_ID:
        errs.append(f"run_y700_calibrated_sim.sh VVL_SIM_KIT_PROFILE_ID={sh_prof!r} != {EXPECTED_VVL_SIM_KIT_PROFILE_ID!r}")
    if sh_mat != EXPECTED_VVL_MATRIX_SCENARIO_ID:
        errs.append(f"run_y700_calibrated_sim.sh VVL_MATRIX_SCENARIO_ID={sh_mat!r} != {EXPECTED_VVL_MATRIX_SCENARIO_ID!r}")
    if py_prof != EXPECTED_VVL_SIM_KIT_PROFILE_ID:
        errs.append(f"run_y700_parallel_matrix.py VVL_SIM_KIT_PROFILE_ID={py_prof!r} != {EXPECTED_VVL_SIM_KIT_PROFILE_ID!r}")
    if py_mat != EXPECTED_VVL_MATRIX_SCENARIO_ID:
        errs.append(f"run_y700_parallel_matrix.py VVL_MATRIX_SCENARIO_ID={py_mat!r} != {EXPECTED_VVL_MATRIX_SCENARIO_ID!r}")

    if sh_prof and sh_prof != py_prof:
        errs.append(f"sim_kit_profile_id mismatch: sh={sh_prof!r} py={py_prof!r}")
    if sh_mat and sh_mat != py_mat:
        errs.append(f"matrix_scenario_id mismatch: sh={sh_mat!r} py={py_mat!r}")

    # Verify --mode vvl uses ${VVL_SIM_KIT_PROFILE_ID} (or exact aligned literal)
    vvl_case_m = re.search(r'(?ms)^\s*vvl\)(.*?);;', sh_txt)
    if not vvl_case_m:
        errs.append("run_y700_calibrated_sim.sh missing vvl) case handler")
    else:
        vvl_body = vvl_case_m.group(1)
        if '--scenes "${VVL_SIM_KIT_PROFILE_ID}"' not in vvl_body and f'--scenes "{EXPECTED_VVL_SIM_KIT_PROFILE_ID}"' not in vvl_body:
            errs.append("run_y700_calibrated_sim.sh vvl) case does not pass aligned VVL_SIM_KIT_PROFILE_ID via --scenes")

    if "vvl_scenario_mapping" not in py_txt:
        errs.append("run_y700_parallel_matrix.py missing vvl_scenario_mapping export")

    # Cross-check sim-kit profile JSON if present
    if sim_kit is not None:
        prof_json = sim_kit / "profiles" / "dw8_y700_matrix.json"
        if prof_json.is_file():
            try:
                pdata = json.loads(prof_json.read_text(encoding="utf-8"))
                prof_ids = {s.get("id") or s.get("name") for s in pdata.get("scenes", []) if isinstance(s, dict)}
                if EXPECTED_VVL_SIM_KIT_PROFILE_ID not in prof_ids and EXPECTED_VVL_SIM_KIT_PROFILE_ID not in prof_json.read_text(encoding="utf-8"):
                    errs.append(f"{EXPECTED_VVL_SIM_KIT_PROFILE_ID} missing from {prof_json}")
            except (OSError, json.JSONDecodeError) as exc:
                errs.append(f"invalid sim-kit profile JSON {prof_json}: {exc}")

    # Check VVL artifact VUID == 0 if summary exists
    sum_path = vvl_summary_path if vvl_summary_path is not None else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "matrix_summary.json")
    vuid_note = "no_summary_yet"
    if sum_path.is_file():
        try:
            ms = json.loads(sum_path.read_text(encoding="utf-8"))
            mapping = ms.get("vvl_scenario_mapping")
            if isinstance(mapping, dict):
                if mapping.get("sim_kit_profile_id") != EXPECTED_VVL_SIM_KIT_PROFILE_ID:
                    errs.append(f"summary vvl_scenario_mapping.sim_kit_profile_id={mapping.get('sim_kit_profile_id')!r}")
                if mapping.get("matrix_scenario_id") != EXPECTED_VVL_MATRIX_SCENARIO_ID:
                    errs.append(f"summary vvl_scenario_mapping.matrix_scenario_id={mapping.get('matrix_scenario_id')!r}")
            fast_by_id = {r["id"]: r for r in ms.get("fast_track", []) if isinstance(r, dict) and "id" in r}
            entry = fast_by_id.get(EXPECTED_VVL_MATRIX_SCENARIO_ID)
            if not entry:
                errs.append(f"summary missing {EXPECTED_VVL_MATRIX_SCENARIO_ID}")
            else:
                max_vuid = (entry.get("parsed") or {}).get("max_vuid", 1)
                if entry.get("status") != "PASS" or max_vuid != 0:
                    errs.append(f"{EXPECTED_VVL_MATRIX_SCENARIO_ID} status={entry.get('status')} max_vuid={max_vuid}")
                vuid_note = f"vuid={max_vuid}"
        except (OSError, json.JSONDecodeError) as exc:
            errs.append(f"invalid VVL summary JSON {sum_path}: {exc}")

    ok = len(errs) == 0
    return make_check(
        "M2.0",
        "vvl_s7_s9_alignment_guard",
        ok,
        detail=(
            f"profile={sh_prof} matrix={py_mat} ({vuid_note})"
            if ok
            else "; ".join(errs)
        ),
        scope_tier="core",
    )


# ---------------------------------------------------------------------------
# M2.0 Check (e): Canonical Data Path Guard (NEW-B13 / RT-10)
# ---------------------------------------------------------------------------

def check_canonical_data_path(repo_root: Path) -> dict:
    acc_sh = repo_root / "tests" / "acceptance" / "run_acceptance.sh"
    if not acc_sh.is_file():
        return make_check("M2.0", "canonical_data_path_guard", False, detail=f"missing {acc_sh}", scope_tier="core")
    lines = [_strip_hash_comment(ln) for ln in acc_sh.read_text(encoding="utf-8", errors="replace").splitlines()]
    active = "\n".join(lines)

    errs: List[str] = []
    if "DW8_RP6_Test/DW8" in active:
        errs.append("run_acceptance.sh still references legacy DW8_RP6_Test/DW8")
    gm = re.search(r'(?m)^\s*GAME_DIR="\$\{DW8_GAME_DIR:-(.+)\}"\s*$', active)
    if not gm:
        errs.append("missing GAME_DIR=\"${DW8_GAME_DIR:-...}\" default assignment")
    else:
        default_dir = gm.group(1)
        if "DW8_Canonical" not in default_dir:
            errs.append(f"GAME_DIR default={default_dir!r} does not point to DW8_Canonical")

    ok = len(errs) == 0
    return make_check(
        "M2.0",
        "canonical_data_path_guard",
        ok,
        detail=f"default={gm.group(1)}" if ok and gm else "; ".join(errs),
        scope_tier="core",
    )


# ---------------------------------------------------------------------------
# M2.0 Check (f): No Fake VK_GOOGLE_display_timing & Patch Zero-Overlap (RT-05)
# ---------------------------------------------------------------------------

def _parse_patch_hunks(patch_path: Path) -> Dict[str, List[Tuple[int, int]]]:
    """Return mapping file_path -> list of (start_line, end_line_inclusive) in original ('--- a/') coordinates."""
    hunks: Dict[str, List[Tuple[int, int]]] = {}
    cur_file: Optional[str] = None
    for line in patch_path.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("--- a/"):
            cur_file = line[len("--- a/"):].strip()
        elif line.startswith("--- "):
            raw = line[4:].strip()
            cur_file = raw[2:] if raw.startswith("a/") else raw
        elif line.startswith("@@ ") and cur_file:
            m = re.match(r"@@ -(\d+)(?:,(\d+))? \+\d+(?:,\d+)? @@", line)
            if m:
                start = int(m.group(1))
                count = int(m.group(2)) if m.group(2) is not None else 1
                end = start + max(count, 1) - 1
                hunks.setdefault(cur_file, []).append((start, end))
    return hunks


def _is_legitimate_allowlist_entry(path: Path, lines: List[str], lineno: int) -> bool:
    """Permit static Y700 Adreno 840 Vulkan allowlist tables (never preload/hooks)."""
    if path.name not in ("y700_sim.c", "y700_twin_selftest.c"):
        return False
    if path.name == "y700_sim.c":
        # Walk backward from lineno to verify we are strictly inside k_builtin_allow_183 / allowlist array
        for i in range(lineno - 1, max(-1, lineno - 220), -1):
            ln = lines[i]
            if re.search(r"^\s*\}\s*;", ln):
                return False
            if re.search(r"(?:k_builtin_allow_\d+|allowlist)\s*\[\s*\d*\s*\]\s*=", ln, flags=re.IGNORECASE):
                return True
        return False
    # In y700_twin_selftest.c, only permit inside good_exts[] allowlist unit test
    near = "\n".join(lines[max(0, lineno - 10):min(len(lines), lineno + 10)])
    return "good_exts[]" in near and "dw8_y700_sim_check_device_extensions" in near


def check_no_fake_extension_and_sim_kit_patch(
    repo_root: Path,
    sim_kit: Optional[Path] = None,
    phase_b_patch: Optional[Path] = None,
) -> dict:
    errs: List[str] = []
    self_names = {"run_phase_b_all_gates.py", "test_phase_b_gates.py", "gate_common.py"}

    scan_dirs: List[Path] = [repo_root / "tools" / "sim", repo_root / "runtime" / "sim"]
    if sim_kit is not None and sim_kit.is_dir():
        scan_dirs.extend([sim_kit / "src", sim_kit / "include", sim_kit / "tools"])

    ext_re = re.compile(r"\bVK_GOOGLE_display_timing\b")
    fn_re = re.compile(r"\bvkGetPastPresentationTimingGOOGLE\b|\bvkGetRefreshCycleDurationGOOGLE\b")
    scanned = 0
    for d in scan_dirs:
        if not d.is_dir():
            continue
        for p in sorted(d.rglob("*")):
            if not p.is_file() or p.suffix not in (".c", ".cc", ".cpp", ".h", ".hpp", ".sh", ".py"):
                continue
            if p.name in self_names:
                continue
            scanned += 1
            txt = p.read_text(encoding="utf-8", errors="replace")
            lines = txt.splitlines()
            is_preload = "preload" in p.name.lower()
            for lineno, line in enumerate(lines, 1):
                stripped = line.strip()
                if stripped.startswith(("#", "//", "/*", "*")):
                    continue
                if fn_re.search(line):
                    errs.append(f"forbidden display_timing hook in {p}:{lineno}: {stripped[:120]}")
                    continue
                if ext_re.search(line):
                    if not is_preload and _is_legitimate_allowlist_entry(p, lines, lineno):
                        continue
                    errs.append(f"forbidden display_timing reference/fake in {p}:{lineno}: {stripped[:120]}")

    # Check Phase B sim-kit patch hunk overlap with Phase A patch
    patch_a = repo_root / "tools" / "sim" / "patches" / "y700_sim_kit_phase_a.patch"
    patch_b = phase_b_patch if phase_b_patch is not None else (repo_root / "tools" / "sim" / "patches" / "y700_sim_kit_phase_b.patch")
    patch_note = "no_phase_b_patch"
    if patch_b.is_file():
        if not patch_a.is_file():
            errs.append(f"missing Phase A patch for overlap check: {patch_a}")
        else:
            ha = _parse_patch_hunks(patch_a)
            hb = _parse_patch_hunks(patch_b)
            overlaps: List[str] = []
            for fname, ranges_b in hb.items():
                for sa, ea in ha.get(fname, []):
                    for sb, eb in ranges_b:
                        if max(sa, sb) <= min(ea, eb):
                            overlaps.append(f"{fname}: A[{sa}..{ea}] overlaps B[{sb}..{eb}]")
            if overlaps:
                errs.append("Phase B sim-kit patch overlaps Phase A patch: " + "; ".join(overlaps))
            else:
                patch_note = f"phase_b_patch_zero_overlap({len(hb)}_files)"

    # If sim_kit exists and Phase A patch exists, confirm -R --dry-run stays green
    if sim_kit is not None and sim_kit.is_dir() and patch_a.is_file():
        pr = _run_step(
            "M2.0",
            "sim_kit_phase_a_patch_dry_run",
            ["patch", "-p1", "--dry-run", "-R", "-i", str(patch_a)],
            cwd=sim_kit,
            scope_tier="core",
        )
        if pr["status"] != "PASS":
            errs.append(f"Phase A sim-kit patch reverse dry-run failed: {pr.get('detail')}")

    ok = len(errs) == 0
    return make_check(
        "M2.0",
        "no_fake_display_timing_and_patch_guard",
        ok,
        detail=f"scanned_files={scanned} {patch_note}" if ok else "; ".join(errs),
        scope_tier="core",
    )


# ---------------------------------------------------------------------------
# M2.0 Check (g): Phase B Baseline Fixtures Guard
# ---------------------------------------------------------------------------

def check_phase_b_baseline_fixtures(repo_root: Path) -> dict:
    perf_path = repo_root / "tests" / "fixtures" / "phase_b_perf_baseline.json"
    build_path = repo_root / "tests" / "fixtures" / "phase_b_build_time_baseline.json"
    errs: List[str] = []

    # 1. Perf baseline
    if not perf_path.is_file():
        errs.append(f"missing {perf_path.relative_to(repo_root)}")
    else:
        try:
            pb = json.loads(perf_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            errs.append(f"invalid perf baseline JSON: {exc}")
            pb = None
        if isinstance(pb, dict):
            if pb.get("schema") != "dw8-phase-b-perf-baseline/v1":
                errs.append(f"perf.schema={pb.get('schema')!r}")
            for k in (
                "baseline_tag", "git_commit", "source_verdict", "source_matrix_summary",
                "s3_reference", "matrix_budget", "scenarios", "regression_limits", "d13_drs2_target",
            ):
                if k not in pb:
                    errs.append(f"perf missing key: {k}")
            s3 = pb.get("s3_reference")
            if isinstance(s3, dict):
                for nk in (
                    "prod_cpu_ms", "enc_cpu_ms", "prod_plus_enc_cpu_ms",
                    "active_draws", "peak_draws", "pred_y700_gpu_ms",
                    "pred_y700_watts", "p99_ms", "rss_mb",
                ):
                    if not _is_finite_number(s3.get(nk)) or float(s3[nk]) <= 0:
                        errs.append(f"perf.s3_reference.{nk}={s3.get(nk)!r} invalid")
                for zk in ("vuid_errors", "sim_violations"):
                    if s3.get(zk) != 0 or isinstance(s3.get(zk), bool):
                        errs.append(f"perf.s3_reference.{zk}={s3.get(zk)!r} != 0")
            else:
                errs.append("perf.s3_reference is not an object")
            scen = pb.get("scenarios")
            if isinstance(scen, dict):
                for sk in ("fast_track", "wave1", "wave2"):
                    if sk not in scen or not scen[sk]:
                        errs.append(f"perf.scenarios.{sk} missing or empty")
            else:
                errs.append("perf.scenarios is not an object")
            rl = pb.get("regression_limits")
            if isinstance(rl, dict):
                for rk in (
                    "prod_plus_enc_cpu_max_pct", "pred_y700_gpu_ms_max_pct",
                    "pred_y700_watts_max_pct", "battery_drs2_max_watts",
                    "max_p99_ms", "wave2_min_peak_ratio",
                ):
                    if not _is_finite_number(rl.get(rk)) or float(rl[rk]) <= 0:
                        errs.append(f"perf.regression_limits.{rk}={rl.get(rk)!r} invalid")
                if _is_finite_number(rl.get("battery_drs2_max_watts")) and float(rl["battery_drs2_max_watts"]) > 7.0:
                    errs.append(f"perf.regression_limits.battery_drs2_max_watts={rl['battery_drs2_max_watts']} > 7.0")
            else:
                errs.append("perf.regression_limits is not an object")
        elif pb is not None:
            errs.append("perf baseline root is not an object")

    # 2. Build-time baseline
    if not build_path.is_file():
        errs.append(f"missing {build_path.relative_to(repo_root)}")
    else:
        try:
            bb = json.loads(build_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            errs.append(f"invalid build_time baseline JSON: {exc}")
            bb = None
        if isinstance(bb, dict):
            if bb.get("schema") != "dw8-phase-b-build-time-baseline/v1":
                errs.append(f"build.schema={bb.get('schema')!r}")
            for k in (
                "baseline_tag", "git_commit", "timestamp_utc",
                "environment", "chunks", "timings_ms", "archive", "targets",
            ):
                if k not in bb:
                    errs.append(f"build missing key: {k}")
            env_d = bb.get("environment")
            if isinstance(env_d, dict):
                for ek in ("compiler", "opt_level", "std", "jobs", "arch", "ar_bin", "isolated_build_dir"):
                    if ek not in env_d or env_d[ek] in (None, ""):
                        errs.append(f"build.environment.{ek} missing or empty")
            else:
                errs.append("build.environment is not an object")
            ch = bb.get("chunks")
            if isinstance(ch, dict):
                for ck in ("tu_count", "chunk_file_count", "total_tu_bytes", "max_tu_bytes", "min_tu_bytes", "decls_header_bytes"):
                    if not _is_finite_number(ch.get(ck)) or float(ch[ck]) <= 0:
                        errs.append(f"build.chunks.{ck}={ch.get(ck)!r} invalid")
                if not ch.get("max_tu_file"):
                    errs.append("build.chunks.max_tu_file missing or empty")
            else:
                errs.append("build.chunks is not an object")
            tm = bb.get("timings_ms")
            if isinstance(tm, dict):
                for tk in ("compile_ms", "total_ms"):
                    if not _is_finite_number(tm.get(tk)) or float(tm[tk]) <= 0:
                        errs.append(f"build.timings_ms.{tk}={tm.get(tk)!r} invalid")
                if not _is_finite_number(tm.get("link_ms")) or float(tm["link_ms"]) < 0:
                    errs.append(f"build.timings_ms.link_ms={tm.get('link_ms')!r} invalid")
                if not _is_finite_number(tm.get("link_share_pct")) or not (0.0 <= float(tm["link_share_pct"]) <= 100.0):
                    errs.append(f"build.timings_ms.link_share_pct={tm.get('link_share_pct')!r} out of [0,100]")
                if _is_finite_number(tm.get("total_ms")) and _is_finite_number(tm.get("compile_ms")) and float(tm["total_ms"]) < float(tm["compile_ms"]):
                    errs.append("build.timings_ms.total_ms < compile_ms")
            else:
                errs.append("build.timings_ms is not an object")
            ar = bb.get("archive")
            if isinstance(ar, dict):
                for ak in ("size_bytes", "object_count"):
                    if not _is_finite_number(ar.get(ak)) or float(ar[ak]) <= 0:
                        errs.append(f"build.archive.{ak}={ar.get(ak)!r} invalid")
            else:
                errs.append("build.archive is not an object")
            tg = bb.get("targets")
            if isinstance(tg, dict):
                if not _is_finite_number(tg.get("min_speedup_x")) or float(tg["min_speedup_x"]) < 2.0:
                    errs.append(f"build.targets.min_speedup_x={tg.get('min_speedup_x')!r} < 2.0")
                for tk in ("max_link_share_pct_before_thinlto_cache", "max_tu_bytes_target"):
                    if not _is_finite_number(tg.get(tk)) or float(tg[tk]) <= 0:
                        errs.append(f"build.targets.{tk}={tg.get(tk)!r} invalid")
            else:
                errs.append("build.targets is not an object")
        elif bb is not None:
            errs.append("build baseline root is not an object")

    ok = len(errs) == 0
    return make_check(
        "M2.0",
        "phase_b_baseline_fixtures_guard",
        ok,
        detail="perf+build_time baselines schema valid" if ok else "; ".join(errs),
        scope_tier="core",
    )


# ---------------------------------------------------------------------------
# Extensible Milestone Hook Registry (M2.0 active; M2.1..M2.11 plug in here)
# ---------------------------------------------------------------------------

def _run_m2_0_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_phase_a_prerequisite(ctx["phase_a_verdict"]),
        check_three_way_source_table(repo_root),
        check_kotlin_jvm_src_files(repo_root),
        check_vvl_s7_s9_alignment(repo_root, sim_kit=ctx.get("sim_kit"), vvl_summary_path=ctx.get("vvl_summary")),
        check_canonical_data_path(repo_root),
        check_no_fake_extension_and_sim_kit_patch(
            repo_root,
            sim_kit=ctx.get("sim_kit"),
            phase_b_patch=ctx.get("phase_b_sim_kit_patch"),
        ),
        check_phase_b_baseline_fixtures(repo_root),
    ]


MILESTONE_HOOKS: Dict[str, Callable[[dict], List[dict]]] = {
    "M2.0": _run_m2_0_checks,
}


def run_phase_b_gates(
    repo_root: Path,
    phase_a_verdict_path: Path,
    out_path: Path,
    milestones_requested: Optional[List[str]] = None,
    sim_kit: Optional[Path] = None,
    vvl_summary_path: Optional[Path] = None,
    phase_b_sim_kit_patch: Optional[Path] = None,
    mode: str = "phase-b",
) -> dict:
    requested = milestones_requested or list(MILESTONE_HOOKS.keys())
    ctx = {
        "repo_root": repo_root,
        "phase_a_verdict": phase_a_verdict_path,
        "sim_kit": sim_kit,
        "vvl_summary": vvl_summary_path,
        "phase_b_sim_kit_patch": phase_b_sim_kit_patch,
    }
    checks: List[dict] = []
    for ms in requested:
        hook = MILESTONE_HOOKS.get(ms)
        if hook is None:
            checks.append(make_check(ms, f"{ms.lower()}_not_implemented", False, detail=f"milestone {ms} has no registered gate checks", scope_tier="core"))
            continue
        checks.extend(hook(ctx))

    # Enforce scope_tier invariant on every check
    for c in checks:
        if c.get("scope_tier") not in VALID_SCOPE_TIERS:
            c["status"] = "FAIL"
            c["rc"] = 1
            c["detail"] = f"invalid scope_tier={c.get('scope_tier')!r}; " + c.get("detail", "")

    milestones_map, blocking_reasons = rollup_milestones(checks)
    verdict = {
        "schema_version": PHASE_B_VERDICT_SCHEMA,
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "mode": mode,
        "milestones_requested": requested,
        "overall_pass": len(blocking_reasons) == 0,
        "milestones": milestones_map,
        "blocking_reasons": blocking_reasons,
        "checks": checks,
    }
    write_verdict_json(out_path, verdict)
    return verdict


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Run unified Phase B gate checks (M2.0..M2.11).")
    ap.add_argument("--phase-a", action="store_true", help="Run Phase A gate suite verifying 32/32 PASS")
    ap.add_argument("--phase-b", action="store_true", help="Run Phase B gate checks and write phase_b_gate_verdict.json")
    ap.add_argument("--all", action="store_true", help="Run both Phase A and Phase B gates")
    ap.add_argument("--milestones", default="", help="Comma-separated Phase B milestones (default: registered milestones, currently M2.0)")
    ap.add_argument("--repo-root", default=str(REPO_ROOT), help="Repository root path")
    ap.add_argument("--out", default="", help="Output path for phase_b_gate_verdict.json")
    ap.add_argument("--phase-a-verdict", default="", help="Path to phase_a_gate_verdict.json")
    ap.add_argument("--phase-a-sim-only", action="store_true", help="Pass --sim-only when delegating to run_phase_a_all_gates.py")
    ap.add_argument("--sim-kit", default=str(DEFAULT_SIM_KIT), help="Path to y700-sim-kit root")
    ap.add_argument("--vvl-summary", default="", help="Override path to matrix_summary.json for VVL check")
    ap.add_argument("--phase-b-sim-kit-patch", default="", help="Optional Phase B sim-kit patch to check zero overlap with Phase A patch")
    args = ap.parse_args(argv)

    repo_root = Path(args.repo_root).resolve()
    out_path = Path(args.out) if args.out else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "phase_b_gate_verdict.json")
    pa_verdict_path = Path(args.phase_a_verdict) if args.phase_a_verdict else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "phase_a_gate_verdict.json")
    sim_kit_path = Path(args.sim_kit) if args.sim_kit else None
    vvl_summary_path = Path(args.vvl_summary) if args.vvl_summary else None
    pb_patch_path = Path(args.phase_b_sim_kit_patch) if args.phase_b_sim_kit_patch else None

    run_a = args.phase_a or args.all
    run_b = args.phase_b or args.all or (not args.phase_a and not args.phase_b and not args.all)

    overall_rc = 0
    if run_a:
        pa_script = repo_root / "tools" / "sim" / "run_phase_a_all_gates.py"
        if not pa_script.is_file():
            print(f"[phase_b_gates] ERROR: missing {pa_script}", file=sys.stderr)
            return 1
        cmd = [sys.executable, str(pa_script), "--out", str(pa_verdict_path)]
        if args.phase_a_sim_only:
            cmd.append("--sim-only")
        pa_res = subprocess.run(cmd, cwd=str(repo_root), check=False)
        if pa_res.returncode != 0:
            overall_rc = 1
        if not args.phase_a_sim_only:
            chk = check_phase_a_prerequisite(pa_verdict_path)
            if chk["status"] != "PASS":
                print(f"[phase_b_gates] ERROR: Phase A prerequisite failed: {chk['detail']}", file=sys.stderr)
                overall_rc = 1

    if run_b:
        ms_list = [m.strip() for m in args.milestones.split(",") if m.strip()] if args.milestones else None
        verdict = run_phase_b_gates(
            repo_root=repo_root,
            phase_a_verdict_path=pa_verdict_path,
            out_path=out_path,
            milestones_requested=ms_list,
            sim_kit=sim_kit_path,
            vvl_summary_path=vvl_summary_path,
            phase_b_sim_kit_patch=pb_patch_path,
            mode="all" if args.all else "phase-b",
        )
        print_verdict_summary("phase_b_gates", verdict, out_path)
        if not verdict["overall_pass"]:
            overall_rc = 1

    return overall_rc


if __name__ == "__main__":
    sys.exit(main())
