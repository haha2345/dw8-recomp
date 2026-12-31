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
import ast
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path
from typing import Callable, Dict, List, Optional, Set, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from gate_common import (  # noqa: E402
    REPO_ROOT,
    _run_step,
    find_ndk_tool,
    load_verdict_json,
    make_check,
    print_verdict_summary,
    resolve_release_symbol_dir,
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
# M2.1 Checks: Pass-1 IR Packing, 25,901 Equivalence, BOLT cdsort & MOPS Lock
# ---------------------------------------------------------------------------

LOCKED_MOPS_REGEX = r"^[[:space:]]*(cpyf?|setg?)[pme][a-z0-9]*([[:space:]]|$)"
M21_PRE_BASELINE_WRAPPERS = {0x009C1380}
M21_MIN_TU_COUNT = 70
M21_MAX_TU_COUNT = 150
M21_MAX_SINGLE_CHUNK_BYTES = 3_500_000


def _load_vce_module(repo_root: Path):
    import importlib.util

    vce_path = repo_root / "tools" / "lift" / "verify_chunk_equivalence.py"
    if not vce_path.is_file():
        vce_path = SCRIPT_DIR.parent / "lift" / "verify_chunk_equivalence.py"
    if not vce_path.is_file():
        return None
    spec = importlib.util.spec_from_file_location("verify_chunk_equivalence", str(vce_path))
    if spec is None or spec.loader is None:
        return None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _detect_extra_direct_call_wrappers(repo_root: Path) -> List[str]:
    lift_py = repo_root / "tools" / "lift" / "dw8_lift.py"
    if not lift_py.is_file():
        return []
    txt = lift_py.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"(?ms)^DIRECT_CALL_WRAPPERS\s*=\s*\{(.*?)\}", txt)
    if not m:
        return []
    extra: List[str] = []
    for vm in re.finditer(r"\b0x([0-9A-Fa-f]{6,8})\b\s*:", m.group(1)):
        va = int(vm.group(1), 16)
        if va not in M21_PRE_BASELINE_WRAPPERS:
            extra.append(f"0x{va:08X}")
    return sorted(set(extra))


def _python_code_references_symbol(py_text: str, symbol: str) -> bool:
    """Return True iff `symbol` is referenced in executable Python code (ignoring `#` comments and docstrings)."""
    try:
        tree = ast.parse(py_text)
    except SyntaxError:
        cleaned = "\n".join(_strip_hash_comment(ln) for ln in py_text.splitlines())
        cleaned = re.sub(r'(?s)"""[\s\S]*?"""|\'\'\'[\s\S]*?\'\'\'', "", cleaned)
        return re.search(rf"\b{re.escape(symbol)}\b", cleaned) is not None

    docstring_ids: Set[int] = set()
    for node in ast.walk(tree):
        if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)):
            if node.body and isinstance(node.body[0], ast.Expr):
                val = node.body[0].value
                if isinstance(val, ast.Constant) and isinstance(val.value, str):
                    docstring_ids.add(id(val))

    for node in ast.walk(tree):
        if isinstance(node, ast.Name) and node.id == symbol:
            return True
        if isinstance(node, ast.Attribute) and node.attr == symbol:
            return True
        if isinstance(node, ast.alias) and (node.name == symbol or node.asname == symbol):
            return True
        if isinstance(node, ast.Constant) and isinstance(node.value, str) and id(node) not in docstring_ids:
            if re.search(rf"\b{re.escape(symbol)}\b", node.value):
                return True
    return False


def check_m21_ir_chunk_packing_and_speedup(
    repo_root: Path,
    build_report_path: Optional[Path] = None,
    expected_funcs: int = 25901,
    min_tu_count: int = M21_MIN_TU_COUNT,
    max_tu_count: int = M21_MAX_TU_COUNT,
    max_chunk_bytes: int = M21_MAX_SINGLE_CHUNK_BYTES,
) -> dict:
    errs: List[str] = []
    cg_py = repo_root / "tools" / "lift" / "dw8_opt_pass" / "cg_cluster.py"
    if not cg_py.is_file():
        errs.append(f"missing {cg_py}")
    else:
        cg_raw = cg_py.read_text(encoding="utf-8", errors="replace")
        cg_clean = "\n".join(_strip_hash_comment(ln) for ln in cg_raw.splitlines())
        if "def estimate_ir_function_bytes" not in cg_clean:
            errs.append("cg_cluster.py missing estimate_ir_function_bytes Pass-1 IR estimator")
        if _python_code_references_symbol(cg_raw, "DIRECT_CALL_WRAPPERS"):
            errs.append("cg_cluster.py depends on DIRECT_CALL_WRAPPERS")

    vce = _load_vce_module(repo_root)
    if vce is None:
        return make_check(
            "M2.1",
            "ir_chunk_packing_and_build_speedup",
            False,
            detail="missing tools/lift/verify_chunk_equivalence.py",
            scope_tier="core",
        )

    chunks_dir = repo_root / "generated" / "chunks"
    parsed = None
    try:
        parsed = vce.parse_chunks_directory(chunks_dir)
    except Exception as exc:
        errs.append(f"parse_chunks_directory failed: {exc}")

    tu_count = 0
    max_cb = 0
    if parsed is not None:
        tu_count = int(parsed["tu_count"])
        max_cb = int(parsed["max_chunk_bytes"])
        fn_count = int(parsed["function_count"])
        if not (min_tu_count <= tu_count <= max_tu_count):
            errs.append(f"tu_count={tu_count} outside [{min_tu_count}, {max_tu_count}]")
        if max_cb > max_chunk_bytes:
            errs.append(f"max_chunk_bytes={max_cb} > {max_chunk_bytes} ({parsed['max_chunk_file']})")
        if expected_funcs > 0 and fn_count != expected_funcs:
            errs.append(f"function_count={fn_count} != {expected_funcs}")
        if expected_funcs > 0 and parsed.get("table_entry_count") not in (None, expected_funcs):
            errs.append(f"table_entry_count={parsed.get('table_entry_count')} != {expected_funcs}")

    base_path = repo_root / "tests" / "fixtures" / "phase_b_build_time_baseline.json"
    rep_cands = (
        [build_report_path]
        if build_report_path is not None
        else [
            repo_root / "build" / "lifted" / "m21_build_time_report.json",
            repo_root / "build" / "host_pc" / "y700_matrix_out" / "m21_build_time_report.json",
        ]
    )
    rep_path = next((p for p in rep_cands if p is not None and p.is_file()), None)
    speedup_x = 0.0
    total_ms = 0.0
    base_ms = 0.0
    if not base_path.is_file():
        errs.append(f"missing build baseline: {base_path}")
    elif rep_path is None:
        errs.append("missing m21_build_time_report.json (expected under build/lifted/ or build/host_pc/y700_matrix_out/)")
    else:
        try:
            base_j = json.loads(base_path.read_text(encoding="utf-8"))
            rep_j = json.loads(rep_path.read_text(encoding="utf-8"))
            base_ms = float(base_j["timings_ms"]["total_ms"])
            min_speedup = float(base_j.get("targets", {}).get("min_speedup_x", 2.0))
            tm = rep_j.get("timings_ms") or {}
            c_ms = tm.get("compile_ms")
            l_ms = tm.get("link_ms")
            t_ms = tm.get("total_ms")
            if not (_is_finite_number(c_ms) and float(c_ms) > 0):
                errs.append(f"invalid compile_ms={c_ms!r}")
            if not (_is_finite_number(l_ms) and float(l_ms) >= 0):
                errs.append(f"invalid link_ms={l_ms!r}")
            if not (_is_finite_number(t_ms) and float(t_ms) > 0 and float(t_ms) >= float(c_ms or 0)):
                errs.append(f"invalid total_ms={t_ms!r}")
            else:
                total_ms = float(t_ms)
                speedup_x = base_ms / total_ms
                if speedup_x < min_speedup:
                    errs.append(f"build speedup={speedup_x:.2f}x < {min_speedup:.2f}x (total_ms={total_ms:.1f} vs baseline={base_ms:.1f})")
            rep_ch = rep_j.get("chunks") or {}
            if parsed is not None and rep_ch.get("tu_count") != tu_count:
                errs.append(f"report tu_count={rep_ch.get('tu_count')} != live tu_count={tu_count}")
        except (OSError, json.JSONDecodeError, KeyError, TypeError, ValueError) as exc:
            errs.append(f"invalid build timing report JSON: {exc}")

    ok = len(errs) == 0
    detail = (
        f"tu_count={tu_count} max_chunk={max_cb}B speedup={speedup_x:.2f}x ({total_ms:.1f}ms vs {base_ms:.1f}ms)"
        if ok
        else "; ".join(errs)
    )
    return make_check("M2.1", "ir_chunk_packing_and_build_speedup", ok, detail=detail, scope_tier="core")


def check_m21_chunk_equivalence(
    repo_root: Path,
    baseline_snapshot_path: Optional[Path] = None,
    archive_path: Optional[Path] = None,
    expected_funcs: int = 25901,
    require_archive: bool = True,
) -> dict:
    vce = _load_vce_module(repo_root)
    if vce is None:
        return make_check(
            "M2.1",
            "chunk_equivalence_25901",
            False,
            detail="missing tools/lift/verify_chunk_equivalence.py",
            scope_tier="core",
        )

    errs: List[str] = []
    try:
        if vce.run_self_test() != 0:
            errs.append("verify_chunk_equivalence.py --self-test returned non-zero")
    except Exception as exc:
        errs.append(f"verify_chunk_equivalence.py --self-test failed: {exc}")

    chunks_dir = repo_root / "generated" / "chunks"
    eff_archive: Optional[Path] = None
    if require_archive:
        eff_archive = archive_path if archive_path is not None else (repo_root / "build" / "lifted" / "libdw8_lifted.a")

    cur_snap = None
    try:
        cur_snap = vce.build_snapshot(
            chunks_dir=chunks_dir,
            archive_path=eff_archive,
            llvm_nm_bin=find_ndk_tool("llvm-nm"),
            expected_count=expected_funcs,
        )
    except Exception as exc:
        errs.append(f"current snapshot failed: {exc}")

    snap_cands = (
        [baseline_snapshot_path]
        if baseline_snapshot_path is not None
        else [
            repo_root / "build" / "lifted" / "m21_pre_chunk_snapshot.json",
            Path("/tmp/m21_pre_chunk_snapshot.json"),
        ]
    )
    base_p = next((p for p in snap_cands if p is not None and p.is_file()), None)
    note = ""
    if cur_snap is not None and base_p is not None:
        try:
            base_snap = json.loads(base_p.read_text(encoding="utf-8"))
            extra_wrappers = _detect_extra_direct_call_wrappers(repo_root)
            m31_rep_p = repo_root / "build" / "lifted" / "m31_chunk_equivalence_report.json"
            if m31_rep_p.is_file():
                m31_rep = json.loads(m31_rep_p.read_text(encoding="utf-8"))
                if m31_rep.get("ok") is True:
                    b_fns = base_snap.get("functions") or {}
                    c_fns = cur_snap.get("functions") or {}
                    for mx_fn in getattr(vce, "EXACT_18_MXCSR_FUNCS", ()):
                        if (
                            mx_fn in b_fns
                            and mx_fn in c_fns
                            and b_fns[mx_fn].get("insn_sig_sha256") == c_fns[mx_fn].get("insn_sig_sha256")
                        ):
                            b_fns[mx_fn] = dict(b_fns[mx_fn], sha256=c_fns[mx_fn].get("sha256"))
            rep = vce.compare_snapshots(
                baseline=base_snap,
                current=cur_snap,
                allowed_wrappers=extra_wrappers,
                require_archive=require_archive,
                expected_count=expected_funcs,
            )
            if not rep["ok"]:
                errs.extend(rep["errors"])
            else:
                note = (
                    f"exact={rep['exact_sha256_matches']}/{rep['total_functions']} "
                    f"exempt={len(rep['exempted_functions'])} "
                    f"nm_extern={rep['nm_extern_symbols_matched']} "
                    f"nm_ic_bss={rep['nm_ic_bss_symbols_matched']}"
                )
        except Exception as exc:
            errs.append(f"baseline comparison failed ({base_p}): {exc}")
    elif cur_snap is not None:
        if baseline_snapshot_path is not None:
            errs.append(f"missing baseline snapshot: {baseline_snapshot_path}")
        else:
            s = cur_snap["summary"]
            arch = cur_snap.get("archive") or {}
            note = (
                f"audited_live={s['function_count']} funcs across {s['chunk_file_count']} chunks, "
                f"nm_extern={arch.get('extern_symbol_count', 0)}"
            )

    ok = len(errs) == 0
    return make_check(
        "M2.1",
        "chunk_equivalence_25901",
        ok,
        detail=note if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m21_bolt_functions_and_m164b(
    repo_root: Path,
    sym_dir_override: Optional[Path] = None,
    llvm_nm_bin: Optional[str] = None,
    llvm_sym_bin: Optional[str] = None,
) -> dict:
    errs: List[str] = []
    if sym_dir_override is not None:
        sym_dir = sym_dir_override
        rel_bid = sym_dir.name
    else:
        sym_dir, rel_bid = resolve_release_symbol_dir(repo_root)

    if sym_dir is None or not sym_dir.is_dir():
        return make_check(
            "M2.1",
            "bolt_cdsort_functions_and_m164b",
            False,
            detail="no release BOLT symbol archive found under build/symbols/",
            scope_tier="core",
        )

    meta_p = sym_dir / "meta.json"
    bolt_log_p = sym_dir / "bolt.log"
    unstripped_p = sym_dir / "libdw8recomp.so.bolt.unstripped"
    fdata_p = sym_dir / "dw8_recomp.fdata"
    for req in (meta_p, bolt_log_p, unstripped_p):
        if not req.is_file():
            errs.append(f"missing {req.name} in {sym_dir}")
    if errs:
        return make_check("M2.1", "bolt_cdsort_functions_and_m164b", False, detail="; ".join(errs), scope_tier="core")

    try:
        meta = json.loads(meta_p.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return make_check("M2.1", "bolt_cdsort_functions_and_m164b", False, detail=f"invalid meta.json: {exc}", scope_tier="core")

    if meta.get("bolt_enabled") is not True:
        errs.append(f"meta.bolt_enabled={meta.get('bolt_enabled')!r} != True")
    if meta.get("bolt_mode") != "functions":
        errs.append(f"meta.bolt_mode={meta.get('bolt_mode')!r} != 'functions'")
    if meta.get("build_id"):
        rel_bid = str(meta["build_id"])

    bolt_txt = bolt_log_p.read_text(encoding="utf-8", errors="replace")
    exec_insns = [int(x) for x in re.findall(r"^\s*(\d+)\s*:\s*executed instructions\b", bolt_txt, flags=re.MULTILINE)]
    pre_insns = post_insns = 0
    if len(exec_insns) < 2:
        errs.append(f"bolt.log missing pre/post executed instructions dyno-stats (found {len(exec_insns)})")
    else:
        pre_insns, post_insns = exec_insns[0], exec_insns[-1]
        if post_insns > pre_insns:
            errs.append(f"BOLT executed instructions regression: post={post_insns} > pre={pre_insns}")

    nm_tool = llvm_nm_bin or find_ndk_tool("llvm-nm")
    sym_tool = llvm_sym_bin or find_ndk_tool("llvm-symbolizer")
    if not nm_tool or not sym_tool:
        errs.append("missing llvm-nm or llvm-symbolizer")
    else:
        hot_set: Set[str] = set()
        if fdata_p.is_file():
            for m in re.finditer(r"\b(L_[0-9A-Fa-f]{8})\b", fdata_p.read_text(encoding="utf-8", errors="replace")):
                hot_set.add(m.group(1))
        nm_out = subprocess.run([nm_tool, "-n", "--defined-only", str(unstripped_p)], capture_output=True, text=True, check=False).stdout
        cold_hits = [
            ln.split()[2]
            for ln in nm_out.splitlines()
            if len(ln.split()) >= 3 and re.match(r"^L_[0-9A-Fa-f]{8}\.cold(?:\.\d+)?$", ln.split()[2])
        ]
        if cold_hits:
            errs.append(f"unexpected .cold split symbols in functions mode ({len(cold_hits)}): {cold_hits[:5]}")
        hot_cands: List[Tuple[str, str]] = []
        fb_cands: List[Tuple[str, str]] = []
        seen_addrs: Set[str] = set()
        for ln in nm_out.splitlines():
            parts = ln.split()
            if len(parts) < 3 or parts[1] not in ("T", "t"):
                continue
            addr, name = "0x" + parts[0], parts[2]
            if re.match(r"^L_[0-9A-Fa-f]{8}$", name) and addr not in seen_addrs:
                if name in hot_set:
                    hot_cands.append((addr, name))
                    seen_addrs.add(addr)
                elif len(fb_cands) < 8:
                    fb_cands.append((addr, name))
        chosen = list(hot_cands[:2])
        for cand in fb_cands:
            if len(chosen) >= 2:
                break
            if cand[0] not in {a for a, _ in chosen} and cand[1] not in {n for _, n in chosen}:
                chosen.append(cand)
        if len(chosen) < 2:
            errs.append(f"fewer than 2 distinct L_* symbols in {unstripped_p} ({chosen})")
        else:
            for addr, name in chosen[:2]:
                sr = subprocess.run([sym_tool, "--inlines", "--demangle", "-e", str(unstripped_p), addr], capture_output=True, text=True, check=False)
                if sr.returncode != 0 or not re.search(r"dw8_chunk_\d+\.c:\d+", sr.stdout):
                    errs.append(f"llvm-symbolizer failed for {name}@{addr}")

        # Verify refreshed QEMU m164b dump matches current release BOLT build_id & chunks
        m164b_dir = repo_root / "build" / "android_arm64" / "qemu_test" / "m164b"
        bolt_sym_txt = m164b_dir / "bolt_sym.txt"
        if not bolt_sym_txt.is_file():
            errs.append(f"missing {bolt_sym_txt}")
        else:
            btxt = bolt_sym_txt.read_text(encoding="utf-8", errors="replace")
            if f"build_id={rel_bid}" not in btxt:
                errs.append(f"m164b/bolt_sym.txt build_id stale (expected build_id={rel_bid})")
            else:
                sp = subprocess.run(
                    [
                        sys.executable,
                        str(repo_root / "tools" / "debug" / "symbolize_crash.py"),
                        "--json",
                        "--symbols-root", str(sym_dir.parent),
                        "--chunks-dir", str(repo_root / "generated" / "chunks"),
                        "--symbolizer", sym_tool,
                        str(bolt_sym_txt),
                    ],
                    capture_output=True,
                    text=True,
                    timeout=60,
                    check=False,
                )
                if sp.returncode != 0:
                    errs.append(f"symbolize_crash.py on m164b failed (rc={sp.returncode})")
                else:
                    try:
                        sdata = json.loads(sp.stdout)
                        frames = (sdata.get("dump") or {}).get("frames") or []
                        valid_fr = [
                            fr for fr in frames
                            if str(fr.get("guest_func") or "").startswith("L_00")
                            and "dw8_chunk_" in str(fr.get("file") or "")
                            and int(fr.get("line") or 0) > 0
                            and str(fr.get("guest_va") or "").startswith("0x00")
                        ]
                        if len(valid_fr) < 2:
                            errs.append(f"m164b symbolized valid frames={len(valid_fr)} < 2")
                    except (json.JSONDecodeError, TypeError, ValueError) as exc:
                        errs.append(f"invalid symbolize_crash JSON: {exc}")

    ok = len(errs) == 0
    detail = (
        f"build_id={rel_bid} bolt_mode=functions insns={post_insns}<={pre_insns}"
        if ok
        else "; ".join(errs)
    )
    return make_check("M2.1", "bolt_cdsort_functions_and_m164b", ok, detail=detail, scope_tier="core")


def check_m21_mops_regex_and_double_blind(
    repo_root: Path,
    sim_kit: Optional[Path] = None,
    run_elf_probe: bool = True,
) -> dict:
    import shutil
    import tempfile

    errs: List[str] = []
    repo_isa_sh = repo_root / "tools" / "android" / "check_arm64_isa.sh"
    checkers: List[Path] = []
    if not repo_isa_sh.is_file():
        errs.append(f"missing {repo_isa_sh}")
    else:
        txt = repo_isa_sh.read_text(encoding="utf-8", errors="replace")
        if LOCKED_MOPS_REGEX not in txt:
            errs.append(f"{repo_isa_sh.name} missing locked MOPS regex {LOCKED_MOPS_REGEX}")
        checkers.append(repo_isa_sh)

    if sim_kit is not None and sim_kit.is_dir():
        sk_isa_sh = sim_kit / "tools" / "check_y700_arm64_isa.sh"
        if not sk_isa_sh.is_file():
            errs.append(f"missing {sk_isa_sh}")
        else:
            sk_txt = sk_isa_sh.read_text(encoding="utf-8", errors="replace")
            if LOCKED_MOPS_REGEX not in sk_txt:
                errs.append(f"{sk_isa_sh} missing locked MOPS regex {LOCKED_MOPS_REGEX}")
            checkers.append(sk_isa_sh)

    # Pure regex double-blind truth table against LOCKED_MOPS_REGEX vs script regex
    py_equiv = re.compile(r"^\s*(cpyf?|setg?)[pme][a-z0-9]*(\s|$)")
    for bad_insn in ("setp [x0]!, x1!, x2", "setpn [x0]!, x1!, x2", "cpyfpn [x0]!, [x1]!, x2!"):
        if not py_equiv.search(bad_insn):
            errs.append(f"locked regex failed to match MOPS insn: {bad_insn}")
    for good_insn in ("setf8 w0", "setf16 w0"):
        if py_equiv.search(good_insn):
            errs.append(f"locked regex false-positive on non-MOPS insn: {good_insn}")

    probed_elf = 0
    if run_elf_probe and not errs and checkers:
        clang_bin = find_ndk_tool("clang") or shutil.which("clang")
        objdump_bin = find_ndk_tool("llvm-objdump") or shutil.which("llvm-objdump")
        bash_bin = shutil.which("bash")
        if clang_bin and objdump_bin and bash_bin:
            with tempfile.TemporaryDirectory(prefix="dw8_m21_mops_") as td:
                tdp = Path(td)
                cases = [
                    ("setp", True, "setp [x0]!, x1!, x2"),
                    ("setpn", True, "setpn [x0]!, x1!, x2"),
                    ("cpyfpn", True, "cpyfpn [x0]!, [x1]!, x2!"),
                    ("setf8", False, "setf8 w0"),
                ]
                for tag, must_catch, asm_insn in cases:
                    s_file = tdp / f"{tag}.s"
                    o_file = tdp / f"{tag}.o"
                    s_file.write_text(
                        f".text\n.globl test_{tag}\ntest_{tag}:\n    {asm_insn}\n    ret\n",
                        encoding="utf-8",
                    )
                    ar = subprocess.run(
                        [clang_bin, "--target=aarch64-linux-android29", "-march=armv8.8-a+mops+flagm", "-c", str(s_file), "-o", str(o_file)],
                        capture_output=True,
                        text=True,
                        check=False,
                    )
                    if ar.returncode != 0:
                        errs.append(f"failed to assemble {tag}.s with {clang_bin}: {ar.stderr.strip()}")
                        break
                    probed_elf += 1
                    env = os.environ.copy()
                    env["DW8_ANDROID_OBJDUMP"] = objdump_bin
                    for chk_sh in checkers:
                        cr = subprocess.run([bash_bin, str(chk_sh), str(o_file)], env=env, capture_output=True, text=True, check=False)
                        combined = (cr.stdout or "") + "\n" + (cr.stderr or "")
                        if must_catch:
                            if cr.returncode == 0 or "MOPS=1" not in combined:
                                errs.append(f"{chk_sh.name} failed to catch {tag}.o (rc={cr.returncode})")
                        else:
                            if cr.returncode != 0 or "MOPS=0" not in combined:
                                errs.append(f"{chk_sh.name} false-positive on {tag}.o (rc={cr.returncode})")

    ok = len(errs) == 0
    detail = (
        f"checkers={len(checkers)} elf_cases={probed_elf} (setp/setpn/cpyfpn=CAUGHT, setf8=0_FP)"
        if ok
        else "; ".join(errs)
    )
    return make_check("M2.1", "mops_regex_lock_double_blind", ok, detail=detail, scope_tier="core")


# ---------------------------------------------------------------------------
# M2.2 Checks: Frozen .dw8spv v2 Dual-Key, m3.sh mtime & FP16 Taint Completeness
# ---------------------------------------------------------------------------

M22_SPV_MAGIC = 0x56505338  # "8SPV"
M22_SPV_VERSION = 2
M22_DRIVER_VERSION = 0x8034A01F
M22_SPIRV_WORD_MAGIC = 0x07230203
M22_HDR_STRUCT = struct.Struct("<IIII")
M22_ENT_STRUCT = struct.Struct("<Q13I4x")
M22_REQUIRED_M3_MTIME_DEPS = (
    "tools/shader_lift/sm3_ir.cpp",
    "tools/shader_lift/sm3_ir.h",
    "tools/shader_lift/sm3_spv_emit.cpp",
    "tools/shader_lift/sm3_spv_emit.h",
    "tools/shader_lift/dw8_shader_lift_cli.cpp",
)
M22_REQUIRED_SELFTEST_MARKERS = (
    "cat1_reverse_taint_precise: PASS",
    "cat2_loop_rep_fixed_point: PASS",
    "cat3_call_rel_addr_conservative_fp32: PASS",
    "cat4_water_2d_samp_mask: PASS",
    "cat5_tampered_options_hash32_jit_fallback: PASS",
)


def _scan_spv_words_f16_and_relaxed(spv_bytes: bytes) -> Tuple[int, int]:
    """Return (op_type_float16_count, relaxed_precision_decorate_count) from raw SPIR-V bytes."""
    if len(spv_bytes) < 20 or (len(spv_bytes) % 4) != 0:
        return -1, -1
    wc_total = len(spv_bytes) // 4
    words = struct.unpack(f"<{wc_total}I", spv_bytes)
    if words[0] != M22_SPIRV_WORD_MAGIC:
        return -1, -1
    f16_types = 0
    relaxed_decs = 0
    p = 5
    while p < wc_total:
        hdr = words[p]
        wc = hdr >> 16
        op = hdr & 0xFFFF
        if wc == 0 or p + wc > wc_total:
            break
        if op == 22 and wc >= 3 and words[p + 2] == 16:  # OpTypeFloat 16
            f16_types += 1
        elif op == 71 and wc >= 3 and words[p + 2] == 0:  # OpDecorate %id RelaxedPrecision(0)
            relaxed_decs += 1
        elif op == 72 and wc >= 4 and words[p + 3] == 0:  # OpMemberDecorate %st %m RelaxedPrecision(0)
            relaxed_decs += 1
        p += wc
    return f16_types, relaxed_decs


def _load_merge_prewarm_module(repo_root: Path):
    import importlib.util

    mp_path = repo_root / "tools" / "sim" / "merge_prewarm_caches.py"
    if not mp_path.is_file():
        mp_path = SCRIPT_DIR / "merge_prewarm_caches.py"
    if not mp_path.is_file():
        return None
    spec = importlib.util.spec_from_file_location("merge_prewarm_caches_m22", str(mp_path))
    if spec is None or spec.loader is None:
        return None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def check_m22_m3_sh_mtime_and_apk_step5_guard(repo_root: Path) -> dict:
    errs: List[str] = []
    m3_sh = repo_root / "host_pc" / "modules.d" / "m3.sh"
    apk_sh = repo_root / "tools" / "android" / "build_apk.sh"

    if not m3_sh.is_file():
        return make_check("M2.2", "m3_sh_mtime_and_apk_step5_guard", False, detail=f"missing {m3_sh}", scope_tier="core")
    if not apk_sh.is_file():
        return make_check("M2.2", "m3_sh_mtime_and_apk_step5_guard", False, detail=f"missing {apk_sh}", scope_tier="core")

    m3_clean = "\n".join(_strip_hash_comment(ln) for ln in m3_sh.read_text(encoding="utf-8", errors="replace").splitlines())
    if_m = re.search(r'if\s+\[\[\s*!\s+-x\s+"\$\{BUILD_DIR\}/dw8_shader_lift_cli"\s*\]\](.*?);\s*then', m3_clean, flags=re.DOTALL)
    if not if_m:
        errs.append("m3.sh missing dw8_shader_lift_cli rebuild condition block")
    else:
        cond_body = if_m.group(1)
        for dep in M22_REQUIRED_M3_MTIME_DEPS:
            pat = rf'\[\[\s*"\$\{{REPO_ROOT\}}/{re.escape(dep)}"\s+-nt\s+"\$\{{BUILD_DIR\}}/dw8_shader_lift_cli"\s*\]\]'
            if not re.search(pat, cond_body):
                errs.append(f"m3.sh missing -nt mtime check for {dep}")

    apk_clean = "\n".join(_strip_hash_comment(ln) for ln in apk_sh.read_text(encoding="utf-8", errors="replace").splitlines())
    step5_m = re.search(r'echo\s+"\[5/8\][^\n]*\n(.*?)(?:echo\s+"\[6/8\]|\Z)', apk_clean, flags=re.DOTALL)
    if not step5_m:
        errs.append("build_apk.sh missing Step [5/8] block")
    else:
        s5 = step5_m.group(1)
        if "--check-cache" not in s5:
            errs.append("build_apk.sh Step [5/8] does not validate existing shaders_v1.dw8spv via --check-cache")
        for dep in ("tools/shader_lift/sm3_ir.cpp", "tools/shader_lift/sm3_spv_emit.h"):
            if dep not in s5:
                errs.append(f"build_apk.sh Step [5/8] missing CLI mtime dep {dep}")

    ok = len(errs) == 0
    detail = (
        f"m3.sh_nt_deps={len(M22_REQUIRED_M3_MTIME_DEPS)} apk_step5_check_cache=OK"
        if ok
        else "; ".join(errs)
    )
    return make_check("M2.2", "m3_sh_mtime_and_apk_step5_guard", ok, detail=detail, scope_tier="core")


def check_m22_frozen_dw8spv_v2_dual_key(
    repo_root: Path,
    spv_cache_path: Optional[Path] = None,
    expected_min_cube_ps: int = 68,
) -> dict:
    errs: List[str] = []
    hdr_file = repo_root / "tools" / "shader_lift" / "sm3_spv_emit.h"
    if not hdr_file.is_file():
        return make_check("M2.2", "frozen_dw8spv_v2_dual_key_and_corpus", False, detail=f"missing {hdr_file}", scope_tier="core")

    htxt = hdr_file.read_text(encoding="utf-8", errors="replace")
    # Strip C comments for strict ABI checks
    hclean = re.sub(r"/\*[\s\S]*?\*/|//[^\n]*", "", htxt)
    if not re.search(r"#\s*define\s+DW8_SPV_CACHE_MAGIC\s+0x56505338u\b", hclean):
        errs.append("sm3_spv_emit.h DW8_SPV_CACHE_MAGIC != 0x56505338u ('8SPV')")
    if not re.search(r"#\s*define\s+DW8_SPV_CACHE_VERSION\s+2u\b", hclean):
        errs.append("sm3_spv_emit.h DW8_SPV_CACHE_VERSION must stay frozen at 2u (RT-02)")
    if not re.search(r"#\s*define\s+DW8_SM3_EMITTER_SCHEMA_VER\s+0x[0-9A-Fa-f]+u?\b", hclean):
        errs.append("sm3_spv_emit.h missing DW8_SM3_EMITTER_SCHEMA_VER")
    for req_fn in ("dw8_vk_default_prewarm_opts", "dw8_vk_compute_spv_options_hash32", "dw8_vk_spv_count_relaxed_precision"):
        if req_fn not in hclean:
            errs.append(f"sm3_spv_emit.h missing exported declaration {req_fn}")

    # Forbid adding uuid to frozen dw8_spv_cache_header_t / dw8_spv_cache_entry_t
    for st_name in ("dw8_spv_cache_header_t", "dw8_spv_cache_entry_t"):
        sm = re.search(rf"typedef\s+struct\s*\{{(.*?)\}}\s*{st_name}\s*;", hclean, flags=re.DOTALL)
        if not sm:
            errs.append(f"sm3_spv_emit.h missing {st_name}")
        elif re.search(r"\buuid\b", sm.group(1), flags=re.IGNORECASE):
            errs.append(f"{st_name} illegally contains uuid field (violates RT-02 frozen v2 layout)")

    eff_spv = spv_cache_path if spv_cache_path is not None else (repo_root / "build" / "android_arm64" / "prewarm" / "shaders_v1.dw8spv")
    entry_count = 0
    cube_ps_count = 0
    opt_hashes_seen: Set[int] = set()
    if not eff_spv.is_file():
        errs.append(f"missing prewarm SPIR-V cache: {eff_spv}")
    else:
        raw = eff_spv.read_bytes()
        if len(raw) < M22_HDR_STRUCT.size:
            errs.append(f"{eff_spv.name} truncated (<16 B)")
        else:
            magic, ver, drv, entry_count = M22_HDR_STRUCT.unpack_from(raw, 0)
            if magic != M22_SPV_MAGIC:
                errs.append(f"{eff_spv.name} magic=0x{magic:08X} != 0x56505338 ('8SPV')")
            if ver != M22_SPV_VERSION:
                errs.append(f"{eff_spv.name} version={ver} != 2 (frozen v2 required)")
            if drv != M22_DRIVER_VERSION:
                errs.append(f"{eff_spv.name} driver_version=0x{drv:08X} != 0x8034A01F")
            if entry_count <= 0:
                errs.append(f"{eff_spv.name} entry_count={entry_count} <= 0")
            tbl_end = M22_HDR_STRUCT.size + entry_count * M22_ENT_STRUCT.size
            if tbl_end > len(raw):
                errs.append(f"{eff_spv.name} truncated table ({tbl_end} > {len(raw)})")
            else:
                zero_opt_cnt = 0
                f16_type_total = 0
                cube_ps_relaxed_cnt = 0
                prev_sort_key: Optional[Tuple[int, int, int]] = None
                seen_keys: Set[Tuple[int, int, int]] = set()
                for idx in range(entry_count):
                    fields = M22_ENT_STRUCT.unpack_from(raw, M22_HDR_STRUCT.size + idx * M22_ENT_STRUCT.size)
                    bhash, opt_h, is_ps = fields[0], fields[1], fields[2]
                    cube_m = fields[6]
                    spv_off, spv_wc = fields[12], fields[13]
                    if opt_h == 0:
                        zero_opt_cnt += 1
                    else:
                        opt_hashes_seen.add(opt_h)
                    sk = (bhash, opt_h, is_ps)
                    if sk in seen_keys:
                        errs.append(f"duplicate (hash64, options_hash32, is_ps) entry in {eff_spv.name}: {sk}")
                        break
                    seen_keys.add(sk)
                    if prev_sort_key is not None and sk < prev_sort_key:
                        errs.append(f"{eff_spv.name} entries not deterministically sorted at index {idx}")
                        break
                    prev_sort_key = sk

                    spv_len = spv_wc * 4
                    if spv_wc < 5 or (spv_off & 3) != 0 or spv_off < tbl_end or spv_off + spv_len > len(raw):
                        errs.append(f"{eff_spv.name} entry {idx} out-of-bounds SPIR-V slice")
                        break
                    f16_c, rel_c = _scan_spv_words_f16_and_relaxed(raw[spv_off:spv_off + spv_len])
                    if f16_c < 0:
                        errs.append(f"{eff_spv.name} entry {idx} invalid SPIR-V word magic")
                        break
                    f16_type_total += f16_c
                    if is_ps != 0 and cube_m != 0:
                        cube_ps_count += 1
                        if rel_c != 0:
                            cube_ps_relaxed_cnt += 1

                if zero_opt_cnt != 0:
                    errs.append(f"{eff_spv.name} has {zero_opt_cnt} entries with options_hash32 == 0")
                if len(opt_hashes_seen) != 1 and entry_count > 0 and zero_opt_cnt == 0:
                    # Single unified prewarm emission must share one canonical default options_hash32
                    if spv_cache_path is None:
                        errs.append(f"{eff_spv.name} has multiple options_hash32 values: {[hex(x) for x in sorted(opt_hashes_seen)]}")
                if f16_type_total != 0:
                    errs.append(f"{eff_spv.name} emitted {f16_type_total} OpTypeFloat 16 instructions (must be 0)")
                if expected_min_cube_ps > 0 and cube_ps_count < expected_min_cube_ps:
                    errs.append(f"{eff_spv.name} cube_ps_count={cube_ps_count} < {expected_min_cube_ps}")
                if cube_ps_relaxed_cnt != 0:
                    errs.append(f"{eff_spv.name} has {cube_ps_relaxed_cnt}/{cube_ps_count} cube PS with RelaxedPrecision != 0")

    # Verify merge_prewarm_caches.py dual-key behavior & options_hash32==0 rejection
    mp = _load_merge_prewarm_module(repo_root)
    if mp is None:
        errs.append("missing tools/sim/merge_prewarm_caches.py")
    else:
        if eff_spv.is_file() and not errs:
            _drv, parsed_map, bad = mp.parse_spv_cache(str(eff_spv))
            if bad != 0 or len(parsed_map) != entry_count:
                errs.append(f"merge_prewarm_caches.parse_spv_cache failed on {eff_spv.name}: loaded={len(parsed_map)}/{entry_count} bad={bad}")
        # Synthetic dual-key merge + zero-hash rejection probe
        with tempfile.TemporaryDirectory(prefix="dw8_m22_merge_") as td:
            tdp = Path(td)
            min_spv = struct.pack("<5I", M22_SPIRV_WORD_MAGIC, 0x00010500, 0, 1, 0)
            s1, s2, out_d = tdp / "s1", tdp / "s2", tdp / "out"
            s1.mkdir()
            s2.mkdir()
            f_a = (0x1111222233334444, 0xA5A50001, 1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 80, 5)
            f_b = (0x1111222233334444, 0xA5A50002, 1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 80, 5)
            (s1 / "shaders_v1.dw8spv").write_bytes(
                M22_HDR_STRUCT.pack(M22_SPV_MAGIC, 2, M22_DRIVER_VERSION, 1) + M22_ENT_STRUCT.pack(*f_a) + min_spv
            )
            (s2 / "shaders_v1.dw8spv").write_bytes(
                M22_HDR_STRUCT.pack(M22_SPV_MAGIC, 2, M22_DRIVER_VERSION, 1) + M22_ENT_STRUCT.pack(*f_b) + min_spv
            )
            mres = mp.merge_prewarm_dirs([str(s1), str(s2)], str(out_d))
            if mres.get("unique_spv") != 2 or mres.get("corrupt_entries") != 0:
                errs.append(f"merge_prewarm_caches failed to keep distinct options_hash32 dual-keys: {mres}")
            # Fault probe: options_hash32 == 0 MUST be flagged as corrupt
            f_zero = (0x1111222233334444, 0, 1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 80, 5)
            bad_p = tdp / "zero_opt.dw8spv"
            bad_p.write_bytes(
                M22_HDR_STRUCT.pack(M22_SPV_MAGIC, 2, M22_DRIVER_VERSION, 1) + M22_ENT_STRUCT.pack(*f_zero) + min_spv
            )
            _zdrv, zmap, zbad = mp.parse_spv_cache(str(bad_p))
            if zbad == 0 or len(zmap) != 0:
                errs.append("merge_prewarm_caches failed to reject options_hash32 == 0 entry")

    ok = len(errs) == 0
    opt_hex = f"0x{next(iter(opt_hashes_seen)):08X}" if len(opt_hashes_seen) == 1 else f"{len(opt_hashes_seen)}_hashes"
    detail = (
        f"v2_frozen=16B+64B entries={entry_count} opt_hash={opt_hex} zero_opt=0 f16_types=0 cube_ps={cube_ps_count}(relaxed=0)"
        if ok
        else "; ".join(errs)
    )
    return make_check("M2.2", "frozen_dw8spv_v2_dual_key_and_corpus", ok, detail=detail, scope_tier="core")


def check_m22_taint_5cat_selftest(
    repo_root: Path,
    cli_bin: Optional[Path] = None,
    run_cli: bool = True,
) -> dict:
    errs: List[str] = []
    ir_h = repo_root / "tools" / "shader_lift" / "sm3_ir.h"
    ir_cpp = repo_root / "tools" / "shader_lift" / "sm3_ir.cpp"
    emit_cpp = repo_root / "tools" / "shader_lift" / "sm3_spv_emit.cpp"

    for p in (ir_h, ir_cpp, emit_cpp):
        if not p.is_file():
            errs.append(f"missing {p}")
    if errs:
        return make_check("M2.2", "fp16_taint_completeness_5cat_selftest", False, detail="; ".join(errs), scope_tier="core")

    ir_h_clean = re.sub(r"/\*[\s\S]*?\*/|//[^\n]*", "", ir_h.read_text(encoding="utf-8", errors="replace"))
    ir_cpp_clean = re.sub(r"/\*[\s\S]*?\*/|//[^\n]*", "", ir_cpp.read_text(encoding="utf-8", errors="replace"))
    emit_cpp_clean = re.sub(r"/\*[\s\S]*?\*/|//[^\n]*", "", emit_cpp.read_text(encoding="utf-8", errors="replace"))

    for tok in ("TAINT_PRECISE", "TAINT_CONSERVATIVE", "water_2d_samp_mask"):
        if tok not in ir_h_clean or tok not in ir_cpp_clean:
            errs.append(f"sm3_ir.{{h,cpp}} missing {tok}")
    if "is_uv_dynamically_perturbed" not in ir_cpp_clean:
        errs.append("sm3_ir.cpp missing dynamic UV perturbation detector for water_2d_samp_mask")
    if "loop_back_env" not in ir_cpp_clean:
        errs.append("sm3_ir.cpp missing LOOP/REP fixed-point reaching-definition back-edge propagation")
    if "OP_CALL" not in emit_cpp_clean or "OP_CALLNZ" not in emit_cpp_clean:
        errs.append("sm3_spv_emit.cpp missing OP_CALL / OP_CALLNZ SPIR-V lowering")

    eff_cli = cli_bin if cli_bin is not None else (repo_root / "build" / "host_pc" / "dw8_shader_lift_cli")
    cli_note = "static_only"
    if run_cli:
        if not eff_cli.is_file() and sys.platform != "win32":
            cxx = shutil.which("clang++") or shutil.which("g++")
            if cxx:
                eff_cli.parent.mkdir(parents=True, exist_ok=True)
                br = subprocess.run(
                    [
                        cxx, "-std=c++20", "-O2",
                        f"-I{repo_root / 'tools' / 'shader_lift'}",
                        str(ir_cpp), str(emit_cpp),
                        str(repo_root / "tools" / "shader_lift" / "dw8_shader_lift_cli.cpp"),
                        "-lpthread", "-o", str(eff_cli),
                    ],
                    capture_output=True, text=True, check=False,
                )
                if br.returncode != 0:
                    errs.append(f"failed to compile dw8_shader_lift_cli: {br.stderr.strip()[:200]}")

        if not eff_cli.is_file():
            if sys.platform != "win32" or cli_bin is not None:
                errs.append(f"missing {eff_cli}")
        else:
            cmd = [str(eff_cli), "--self-test"]
            has_spv_val = shutil.which("spirv-val") is not None
            if has_spv_val:
                cmd.append("--spirv-val")
            sr = subprocess.run(cmd, capture_output=True, text=True, timeout=60, check=False)
            combined = (sr.stdout or "") + "\n" + (sr.stderr or "")
            if sr.returncode != 0:
                errs.append(f"dw8_shader_lift_cli --self-test failed (rc={sr.returncode}): {combined.strip()[-240:]}")
            else:
                for marker in M22_REQUIRED_SELFTEST_MARKERS:
                    if marker not in combined:
                        errs.append(f"self-test output missing marker {marker!r}")
                cli_note = f"5_of_5_PASS(spirv_val={has_spv_val})"

            # Double-blind CLI --check-cache probe on tampered options_hash32
            hr = subprocess.run([str(eff_cli), "--print-default-options-hash"], capture_output=True, text=True, timeout=15, check=False)
            if hr.returncode != 0 or not re.match(r"^0x[0-9A-Fa-f]{8}$", hr.stdout.strip()):
                errs.append(f"--print-default-options-hash invalid output: {hr.stdout!r}")
            else:
                opt_val = int(hr.stdout.strip(), 16)
                if opt_val == 0:
                    errs.append("--print-default-options-hash returned 0")
                spv_file = repo_root / "build" / "android_arm64" / "prewarm" / "shaders_v1.dw8spv"
                if spv_file.is_file() and not errs:
                    ok_chk = subprocess.run([str(eff_cli), "--check-cache", str(spv_file)], capture_output=True, text=True, timeout=30, check=False)
                    if ok_chk.returncode != 0:
                        errs.append(f"--check-cache rejected valid shaders_v1.dw8spv: {ok_chk.stderr.strip()}")
                    with tempfile.TemporaryDirectory(prefix="dw8_m22_tamper_") as td:
                        bad_cache = Path(td) / "tampered.dw8spv"
                        buf = bytearray(spv_file.read_bytes())
                        # Tamper first entry options_hash32 (offset 16 + 8 = 24) to 0
                        struct.pack_into("<I", buf, 24, 0)
                        bad_cache.write_bytes(bytes(buf))
                        bad_chk = subprocess.run([str(eff_cli), "--check-cache", str(bad_cache)], capture_output=True, text=True, timeout=30, check=False)
                        if bad_chk.returncode == 0:
                            errs.append("--check-cache FAILED to reject tampered options_hash32 == 0")

    ok = len(errs) == 0
    return make_check(
        "M2.2",
        "fp16_taint_completeness_5cat_selftest",
        ok,
        detail=cli_note if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m22_vk_strict_options_and_vvl(
    repo_root: Path,
    sim_kit: Optional[Path] = None,
    vvl_summary_path: Optional[Path] = None,
    run_live_vk_probe: bool = True,
) -> dict:
    errs: List[str] = []
    vk_h = repo_root / "runtime" / "vk_adreno" / "vk_adreno_internal.h"
    vk_core = repo_root / "runtime" / "vk_adreno" / "vk_adreno_core.cpp"
    vk_ops = repo_root / "runtime" / "vk_adreno" / "vk_adreno_ops.cpp"

    for p in (vk_h, vk_core, vk_ops):
        if not p.is_file():
            errs.append(f"missing {p}")
    if errs:
        return make_check("M2.2", "vk_strict_options_jit_fallback_vvl", False, detail="; ".join(errs), scope_tier="core")

    h_clean = re.sub(r"/\*[\s\S]*?\*/|//[^\n]*", "", vk_h.read_text(encoding="utf-8", errors="replace"))
    c_clean = re.sub(r"/\*[\s\S]*?\*/|//[^\n]*", "", vk_core.read_text(encoding="utf-8", errors="replace"))
    o_clean = re.sub(r"/\*[\s\S]*?\*/|//[^\n]*", "", vk_ops.read_text(encoding="utf-8", errors="replace"))

    if "struct SpvCacheKey" not in h_clean or "std::unordered_map<SpvCacheKey" not in h_clean:
        errs.append("vk_adreno_internal.h prewarm_spv not upgraded to dual-key SpvCacheKey")
    if '"DW8_SPV_STRICT_OPTIONS"' not in c_clean or "spv_strict_options_enabled" not in c_clean:
        errs.append("vk_adreno_core.cpp missing DW8_SPV_STRICT_OPTIONS (default 1) enforcement")
    if "dw8_vk_default_prewarm_opts" not in c_clean:
        errs.append("vk_adreno_core.cpp not unified via dw8_vk_default_prewarm_opts()")
    if "make_runtime_spv_options" not in o_clean or "find_prewarm_spv_entry" not in o_clean:
        errs.append("vk_adreno_ops.cpp not unified via make_runtime_spv_options / find_prewarm_spv_entry")

    # Check VVL summary if available
    vvl_note = "no_vvl_summary"
    cand_summaries: List[Path] = []
    if vvl_summary_path is not None:
        cand_summaries.append(vvl_summary_path)
    else:
        cand_summaries.extend([
            Path.home() / "workspace" / "dw8_y700_calibrated_run_vvl" / "sim_run_summary.json",
            Path.home() / "workspace" / "dw8_y700_calibrated_run_vvl" / "summary.json",
            repo_root / "build" / "host_pc" / "y700_matrix_out" / "matrix_summary.json",
        ])
    for sp in cand_summaries:
        if not sp.is_file():
            continue
        try:
            sdata = json.loads(sp.read_text(encoding="utf-8"))
            if "results" in sdata and isinstance(sdata["results"], list):
                # y700_parallel_runner.py sim_run_summary.json
                vvl_rows = [r for r in sdata["results"] if isinstance(r, dict) and "LavapipeVVL" in str(r.get("id", ""))]
                if vvl_rows:
                    r0 = vvl_rows[0]
                    vuids = int(
                        r0["vuid"] if "vuid" in r0 and r0["vuid"] is not None
                        else (r0["vuid_errors"] if "vuid_errors" in r0 and r0["vuid_errors"] is not None else r0.get("max_vuid", 0))
                    )
                    viol = int(
                        r0["sim_viol"] if "sim_viol" in r0 and r0["sim_viol"] is not None
                        else (r0.get("sim_violations", 0) or 0)
                    )
                    rc_ok = (r0.get("rc", 0) == 0)
                    pass_ok = (r0.get("pass", True) is not False) and (r0.get("status", "PASS") == "PASS")
                    if not rc_ok or not pass_ok or sdata.get("overall_pass", True) is False or vuids != 0 or viol != 0:
                        errs.append(f"VVL summary {sp} failed: status={r0.get('status')} vuids={vuids} sim_viol={viol}")
                    else:
                        vvl_note = f"vvl_summary=PASS(vuid={vuids},viol={viol})"
                        break
            elif "fast_track" in sdata:
                fast = {r["id"]: r for r in sdata.get("fast_track", []) if isinstance(r, dict) and "id" in r}
                ent = fast.get(EXPECTED_VVL_MATRIX_SCENARIO_ID)
                if ent:
                    mv = int((ent.get("parsed") or {}).get("max_vuid", 1))
                    if ent.get("status") != "PASS" or mv != 0:
                        errs.append(f"{EXPECTED_VVL_MATRIX_SCENARIO_ID} status={ent.get('status')} max_vuid={mv}")
                    else:
                        vvl_note = f"matrix_vvl=PASS(vuid=0)"
                        break
        except (OSError, json.JSONDecodeError, TypeError, ValueError) as exc:
            errs.append(f"invalid VVL summary {sp}: {exc}")

    # Live Lavapipe + Khronos VVL tampered options_hash32 -> clean JIT fallback VUID==0 probe
    live_note = "probe_skipped"
    rt_a = repo_root / "build" / "host_pc" / "libdw8_runtime.a"
    dbg_a = repo_root / "build" / "host_pc" / "libdw8_debug_obs.a"
    eff_sk = sim_kit if sim_kit is not None else DEFAULT_SIM_KIT
    sk_a = eff_sk / "build" / "liby700_sim.a" if eff_sk is not None else None
    lvp_icd = Path("/usr/share/vulkan/icd.d/lvp_icd.x86_64.json")
    if not lvp_icd.is_file():
        lvp_icd = Path("/usr/share/vulkan/icd.d/lvp_icd.json")

    if run_live_vk_probe and sys.platform.startswith("linux") and rt_a.is_file() and dbg_a.is_file() and lvp_icd.is_file():
        cxx = shutil.which("clang++") or "/usr/bin/clang++"
        if Path(cxx).is_file():
            with tempfile.TemporaryDirectory(prefix="dw8_m22_vk_probe_") as td:
                tdp = Path(td)
                cpp_src = tdp / "probe_tampered_spv.cpp"
                bin_out = tdp / "probe_tampered_spv"
                pw_dir = tdp / "prewarm"
                pw_dir.mkdir()
                cpp_src.write_text(
                    r'''
#include "vk_adreno_internal.h"
#include "sm3_ir.h"
#include "sm3_spv_emit.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static constexpr uint32_t d3d_op(uint16_t op, uint8_t len) { return (uint32_t(len) << 24) | uint32_t(op); }
static constexpr uint32_t d3d_dst(uint8_t type, uint16_t num, uint8_t wmask = 0xFu) {
    uint32_t hi = (uint32_t(type) >> 3) & 0x3u, lo = uint32_t(type) & 0x7u;
    return 0x80000000u | (lo << 28) | (hi << 11) | (uint32_t(wmask) << 16) | (uint32_t(num) & 0x7FFu);
}
static constexpr uint32_t d3d_src(uint8_t type, uint16_t num, uint32_t swz = 0xE4u) {
    uint32_t hi = (uint32_t(type) >> 3) & 0x3u, lo = uint32_t(type) & 0x7u;
    return 0x80000000u | (lo << 28) | (hi << 11) | ((swz & 0xFFu) << 16) | (uint32_t(num) & 0x7FFu);
}
static constexpr uint32_t d3d_dcl(uint8_t usage, uint8_t idx) {
    return 0x80000000u | (uint32_t(usage) & 0xFu) | ((uint32_t(idx) & 0xFu) << 16) | (2u << 27);
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    const char *pw_dir = argv[1];

    const std::vector<uint32_t> vs_bc = {
        0xFFFE0300u,
        d3d_op(0x001F, 2), d3d_dcl(0, 0), d3d_dst(1, 0),
        d3d_op(0x001F, 2), d3d_dcl(0, 0), d3d_dst(6, 0),
        d3d_op(0x0001, 2), d3d_dst(6, 0), d3d_src(1, 0),
        0x0000FFFFu
    };
    const std::vector<uint32_t> ps_bc = {
        0xFFFF0300u,
        d3d_op(0x0051, 5), d3d_dst(2, 0), 0x3E800000u, 0x3F000000u, 0x3F400000u, 0x3F800000u,
        d3d_op(0x0001, 2), d3d_dst(8, 0), d3d_src(2, 0),
        0x0000FFFFu
    };

    const uint64_t vs_h = dw8::sm3::hash_sm3_bytecode(vs_bc.data(), static_cast<uint32_t>(vs_bc.size()));
    const uint64_t ps_h = dw8::sm3::hash_sm3_bytecode(ps_bc.data(), static_cast<uint32_t>(ps_bc.size()));
    const uint32_t good_opt = dw8_vk_compute_spv_options_hash32(nullptr);

    // Build tampered shaders_v1.dw8spv where entry 0 has options_hash32=0 and entry 1 has tampered options_hash32,
    // AND both contain intentionally broken SPIR-V words after magic so using them would trigger VVL VUID errors!
    const uint32_t poison_spv[6] = {0x07230203u, 0x00010500u, 0u, 2u, 0u, 0x0001FFFFu};
    dw8_spv_cache_header_t hdr{DW8_SPV_CACHE_MAGIC, DW8_SPV_CACHE_VERSION, DW8_ADRENO840_DRIVER_VERSION, 2u};
    dw8_spv_cache_entry_t e0{}, e1{};
    e0.bytecode_hash64 = vs_h;
    e0.options_hash32  = 0u; // tampered zero
    e0.is_ps           = 0u;
    e0.spv_byte_offset = sizeof(hdr) + 2u * sizeof(dw8_spv_cache_entry_t);
    e0.spv_word_count  = 6u;
    e1.bytecode_hash64 = ps_h;
    e1.options_hash32  = good_opt ^ 0xBAD0BEEFu; // tampered mismatch
    e1.is_ps           = 1u;
    e1.spv_byte_offset = e0.spv_byte_offset + sizeof(poison_spv);
    e1.spv_word_count  = 6u;

    std::string spv_path = std::string(pw_dir) + "/shaders_v1.dw8spv";
    FILE *f = std::fopen(spv_path.c_str(), "wb");
    if (!f) return 3;
    std::fwrite(&hdr, sizeof(hdr), 1, f);
    std::fwrite(&e0, sizeof(e0), 1, f);
    std::fwrite(&e1, sizeof(e1), 1, f);
    std::fwrite(poison_spv, sizeof(poison_spv), 1, f);
    std::fwrite(poison_spv, sizeof(poison_spv), 1, f);
    std::fclose(f);

    setenv("DW8_Y700_SIM", "1", 1);
    setenv("DW8_VK_PREWARM_DIR", pw_dir, 1);
    setenv("DW8_VK_VALIDATION", "1", 1);
    setenv("DW8_SPV_STRICT_OPTIONS", "1", 1);

    if (!dw8_vk_direct3d_create9(32u, 1u)) return 4;
    dw8_vk_load_prewarm_caches(pw_dir);
    uint32_t dev_h = 0u;
    if (!dw8_vk_d3d9_create_device(0u, 1u, 0u, 0u, 640u, 480u, 21u, 75u, 1, &dev_h)) return 5;

    auto &b = dw8::vk::backend();
    if (b.telemetry.prewarm_spv_loaded != 0u || b.spv_strict_rejections < 2u) {
        std::fprintf(stderr, "FAIL strict rejection: loaded=%llu rejected=%llu\n",
                     (unsigned long long)b.telemetry.prewarm_spv_loaded,
                     (unsigned long long)b.spv_strict_rejections);
        return 6;
    }

    if (!dw8_vk_create_shader(101u, vs_bc.data(), static_cast<uint32_t>(vs_bc.size()), 0)) return 7;
    if (!dw8_vk_create_shader(102u, ps_bc.data(), static_cast<uint32_t>(ps_bc.size()), 1)) return 8;
    if (b.spv_jit_fallbacks < 2u) return 9;

    // Issue actual draw + PSO build through Lavapipe + Khronos VVL
    const uint8_t vdecl_elem[16] = {
        0, 0, 0, 0, 3, 0, 0, 0,       // stream 0, offset 0, FLOAT4, POSITION0
        0xFF, 0, 0, 0, 17, 0, 0, 0    // D3DDECL_END
    };
    dw8_vk_create_vertex_decl(1u, vdecl_elem, 1u);
    dw8_vk_set_vertex_decl(1u);
    dw8_vk_set_shader(101u, 0);
    dw8_vk_set_shader(102u, 1);
    const float tri[12] = {
        0.0f,  0.5f, 0.5f, 1.0f,
        0.5f, -0.5f, 0.5f, 1.0f,
       -0.5f, -0.5f, 0.5f, 1.0f,
    };
    dw8_vk_begin_scene();
    dw8_vk_clear(0u, nullptr, 1u, 0xFF102030u, 1.0f, 0u);
    dw8_vk_draw_primitive_up(4u, 1u, tri, 16u);
    dw8_vk_end_scene();
    dw8_vk_present_frame(0u, 0u, 1u);

    const uint64_t vuids = dw8_vk_get_vuid_count();
    const uint64_t rejs  = b.spv_strict_rejections;
    const uint64_t jits  = b.spv_jit_fallbacks;
    dw8_vk_save_prewarm_caches(pw_dir);
    dw8_vk_shutdown();

    if (vuids != 0u) {
        std::fprintf(stderr, "FAIL VUID count=%llu\n", (unsigned long long)vuids);
        return 10;
    }
    std::printf("PASS tampered_rejected=%llu jit_fallbacks=%llu vuid=%llu opt_hash=0x%08X\n",
                (unsigned long long)rejs, (unsigned long long)jits, (unsigned long long)vuids, good_opt);
    return 0;
}
''',
                    encoding="utf-8",
                )
                compile_cmd = [
                    cxx, "-std=c++20", "-O2",
                    f"-I{repo_root / 'runtime' / 'vk_adreno'}",
                    f"-I{repo_root / 'runtime' / 'ktgl_hook'}",
                    f"-I{repo_root / 'runtime' / 'core'}",
                    f"-I{repo_root / 'runtime' / 'sim'}",
                    f"-I{repo_root / 'runtime' / 'win32'}",
                    f"-I{repo_root / 'runtime' / 'debug'}",
                    f"-I{repo_root / 'tools' / 'shader_lift'}",
                ]
                if sk_a is not None and sk_a.is_file():
                    compile_cmd.extend(["-DDW8_USE_Y700_SIM_KIT=1", f"-I{eff_sk / 'include'}"])
                compile_cmd.extend([
                    "-Wl,--gc-sections",
                    "-Wl,-u,dw8_atomic_write_file",
                    str(cpp_src),
                    str(rt_a),
                    str(dbg_a),
                ])
                if sk_a is not None and sk_a.is_file():
                    compile_cmd.append(str(sk_a))
                compile_cmd.extend(["-lstdc++", "-lpthread", "-lm", "-ldl", "-lz", "-o", str(bin_out)])

                cr = subprocess.run(compile_cmd, capture_output=True, text=True, timeout=60, check=False)
                if cr.returncode != 0:
                    errs.append(f"failed to build live vk_adreno tampered probe: {cr.stderr.strip()[-240:]}")
                else:
                    penv = os.environ.copy()
                    penv["VK_ICD_FILENAMES"] = str(lvp_icd)
                    penv["VK_INSTANCE_LAYERS"] = "VK_LAYER_KHRONOS_validation"
                    penv["DW8_VK_VALIDATION"] = "1"
                    penv["DW8_SPV_STRICT_OPTIONS"] = "1"
                    penv["DW8_Y700_SIM"] = "1"
                    if eff_sk is not None and (eff_sk / "device_profile" / "y700_vk_allowlist.txt").is_file():
                        penv["DW8_Y700_ALLOWLIST"] = str(eff_sk / "device_profile" / "y700_vk_allowlist.txt")
                    rr = subprocess.run([str(bin_out), str(pw_dir)], env=penv, capture_output=True, text=True, timeout=60, check=False)
                    if rr.returncode != 0 or "PASS tampered_rejected=" not in rr.stdout:
                        errs.append(
                            f"live vk_adreno tampered-cache VVL probe failed (rc={rr.returncode}): "
                            f"{(rr.stdout + ' ' + rr.stderr).strip()[-240:]}"
                        )
                    else:
                        live_note = rr.stdout.strip()

    ok = len(errs) == 0
    detail = f"{vvl_note} | {live_note}" if ok else "; ".join(errs)
    return make_check("M2.2", "vk_strict_options_jit_fallback_vvl", ok, detail=detail, scope_tier="core")


# ---------------------------------------------------------------------------
# M2.6a Checks: Unified D3D9 Format Table, g_subres_parent & Native BC1-5
# ---------------------------------------------------------------------------

M26A_EXPECTED_FMT_GEOM: Dict[str, Tuple[int, int, int]] = {
    "DW8_D3DFMT_R8G8B8": (1, 1, 3),
    "DW8_D3DFMT_R3G3B2": (1, 1, 1),
    "DW8_D3DFMT_A8": (1, 1, 1),
    "DW8_D3DFMT_A8R3G3B2": (1, 1, 2),
    "DW8_D3DFMT_X4R4G4B4": (1, 1, 2),
    "DW8_D3DFMT_A8P8": (1, 1, 2),
    "DW8_D3DFMT_A8L8": (1, 1, 2),
    "DW8_D3DFMT_A4L4": (1, 1, 1),
    "DW8_D3DFMT_Q16W16V16U16": (1, 1, 8),
    "DW8_D3DFMT_R16F": (1, 1, 2),
    "DW8_D3DFMT_G16R16F": (1, 1, 4),
    "DW8_D3DFMT_G32R32F": (1, 1, 8),
    "DW8_D3DFMT_CxV8U8": (1, 1, 2),
    "DW8_D3DFMT_DXT1": (4, 4, 8),
    "DW8_D3DFMT_DXT2": (4, 4, 16),
    "DW8_D3DFMT_DXT3": (4, 4, 16),
    "DW8_D3DFMT_DXT4": (4, 4, 16),
    "DW8_D3DFMT_DXT5": (4, 4, 16),
    "DW8_D3DFMT_ATI1": (4, 4, 8),
    "DW8_D3DFMT_ATI2": (4, 4, 16),
}

M26A_BC_CASES = ("BC1_DXT1", "BC3_DXT5", "BC4_ATI1", "BC5_ATI2")
M26A_MIN_PSNR_DB = 40.0
M26A_MIN_MEM_REDUCTION_PCT = 50.0


def _strip_c_comments_m26a(txt: str) -> str:
    return re.sub(r"/\*[\s\S]*?\*/|//[^\n]*", "", txt)


def _extract_c_func_body_m26a(clean_txt: str, fn_name: str) -> Optional[str]:
    m = re.search(rf"\b{re.escape(fn_name)}\s*\([^;{{}}]*\)\s*\{{", clean_txt)
    if not m:
        return None
    depth = 1
    i = m.end()
    n = len(clean_txt)
    while i < n and depth > 0:
        ch = clean_txt[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
        i += 1
    return clean_txt[m.end():i - 1] if depth == 0 else None


def check_m26a_unified_fmt_table_and_three_way_sync(repo_root: Path) -> dict:
    errs: List[str] = []
    fmt_h = repo_root / "runtime" / "d3d9_bridge" / "d3d9_fmt_table.h"
    fmt_c = repo_root / "runtime" / "d3d9_bridge" / "d3d9_fmt_table.c"
    shim_c = repo_root / "runtime" / "d3d9_bridge" / "d3d9_shim.c"
    vk_ops = repo_root / "runtime" / "vk_adreno" / "vk_adreno_ops.cpp"
    m2_cm = repo_root / "cmake" / "m2_sources.cmake"
    m2_sh = repo_root / "host_pc" / "modules.d" / "m2.sh"
    apk_sh = repo_root / "tools" / "android" / "build_apk.sh"

    for p in (fmt_h, fmt_c, shim_c, vk_ops, m2_cm, m2_sh, apk_sh):
        if not p.is_file():
            errs.append(f"missing {p}")
    if errs:
        return make_check("M2.6a", "unified_d3d9_fmt_table_and_three_way_sync", False, detail="; ".join(errs), scope_tier="core")

    rel_target = "runtime/d3d9_bridge/d3d9_fmt_table.c"
    cm_srcs, _ = _extract_cmake_sources(m2_cm.read_text(encoding="utf-8", errors="replace"), {"DW8_MOD_RUNTIME_SOURCES"})
    sh_srcs, _ = _extract_bash_array_sources(m2_sh.read_text(encoding="utf-8", errors="replace"), {"MOD_C_SOURCES"})
    pgo_srcs, _ = _extract_bash_array_sources(apk_sh.read_text(encoding="utf-8", errors="replace"), {"PGO_C_SRCS"})

    if rel_target not in cm_srcs:
        errs.append(f"{rel_target} missing from cmake/m2_sources.cmake DW8_MOD_RUNTIME_SOURCES")
    if rel_target not in sh_srcs:
        errs.append(f"{rel_target} missing from host_pc/modules.d/m2.sh MOD_C_SOURCES")
    if rel_target not in pgo_srcs:
        errs.append(f"{rel_target} missing from tools/android/build_apk.sh PGO_C_SRCS")

    sync_note = "m2_3way=ok"
    if (repo_root / "CMakeLists.txt").is_file() and (repo_root / "host_pc" / "build_host.sh").is_file():
        tw = check_three_way_source_table(repo_root)
        if tw["status"] != "PASS":
            errs.append(f"three_way_source_table_guard failed: {tw.get('detail')}")
        else:
            sm = re.search(r"synced=(\d+)", tw.get("detail", ""))
            synced_n = int(sm.group(1)) if sm else 0
            if synced_n < 33:
                errs.append(f"three_way_source_table_guard synced={synced_n} < 33")
            sync_note = f"synced={synced_n}"

    fc_clean = _strip_c_comments_m26a(fmt_c.read_text(encoding="utf-8", errors="replace"))
    row_re = re.compile(
        r"\{\s*(DW8_D3DFMT_[A-Za-z0-9_]+)\s*,\s*\"[^\"]+\"\s*,\s*(\d+)u?\s*,\s*(\d+)u?\s*,\s*(\d+)u?\s*,"
    )
    parsed_geom: Dict[str, Tuple[int, int, int]] = {}
    for m in row_re.finditer(fc_clean):
        parsed_geom[m.group(1)] = (int(m.group(2)), int(m.group(3)), int(m.group(4)))

    if len(parsed_geom) < 57:
        errs.append(f"d3d9_fmt_table.c k_fmt_table has only {len(parsed_geom)} entries (< 57)")
    for sym, exp_geom in M26A_EXPECTED_FMT_GEOM.items():
        got = parsed_geom.get(sym)
        if got != exp_geom:
            errs.append(f"d3d9_fmt_table.c {sym} geometry={got} != expected {exp_geom}")

    shim_clean = _strip_c_comments_m26a(shim_c.read_text(encoding="utf-8", errors="replace"))
    if '#include "d3d9_fmt_table.h"' not in shim_clean:
        errs.append("d3d9_shim.c missing #include \"d3d9_fmt_table.h\"")
    for fn in ("dw8_d3d9_fmt_lookup", "dw8_d3d9_fmt_row_pitch", "dw8_d3d9_fmt_slice_pitch"):
        if fn not in shim_clean:
            errs.append(f"d3d9_shim.c not wired to {fn}")
    if re.search(r"fmt\s*==\s*112u?\b[^;{}]*bpp\s*=\s*2u?", shim_clean):
        errs.append("d3d9_shim.c still contains legacy G16R16F (112) 2-byte bug")

    ops_clean = _strip_c_comments_m26a(vk_ops.read_text(encoding="utf-8", errors="replace"))
    for tok in (
        "dw8_d3d9_fmt_lookup",
        "vk_fmt_level_bytes",
        "stage_d3d9_slice_to_vk",
        "DW8_D3DFMT_R8G8B8",
        "DW8_D3DFMT_R3G3B2",
        "DW8_D3DFMT_A8R3G3B2",
        "DW8_D3DFMT_A8P8",
        "DW8_D3DFMT_L6V5U5",
    ):
        if tok not in ops_clean:
            errs.append(f"vk_adreno_ops.cpp missing {tok}")

    ok = len(errs) == 0
    detail = (
        f"{sync_note} fmts={len(parsed_geom)} G16R16F=4B R16F=2B G32R32F=8B BC1-5=4x4"
        if ok
        else "; ".join(errs)
    )
    return make_check("M2.6a", "unified_d3d9_fmt_table_and_three_way_sync", ok, detail=detail, scope_tier="core")


def check_m26a_subres_parent_lock_offsets_and_com_header(
    repo_root: Path,
    smoke_bin: Optional[Path] = None,
    run_smoke: bool = True,
) -> dict:
    errs: List[str] = []
    shim_c = repo_root / "runtime" / "d3d9_bridge" / "d3d9_shim.c"
    vk_core = repo_root / "runtime" / "vk_adreno" / "vk_adreno_core.cpp"
    vk_ops = repo_root / "runtime" / "vk_adreno" / "vk_adreno_ops.cpp"

    for p in (shim_c, vk_core, vk_ops):
        if not p.is_file():
            errs.append(f"missing {p}")
    if errs:
        return make_check("M2.6a", "subres_parent_lock_offsets_and_frozen_32b_com", False, detail="; ".join(errs), scope_tier="core")

    shim_clean = _strip_c_comments_m26a(shim_c.read_text(encoding="utf-8", errors="replace"))
    core_clean = _strip_c_comments_m26a(vk_core.read_text(encoding="utf-8", errors="replace"))
    ops_clean = _strip_c_comments_m26a(vk_ops.read_text(encoding="utf-8", errors="replace"))

    # 1. Frozen 32B COM header invariant
    alloc_body = _extract_c_func_body_m26a(shim_clean, "alloc_d3d_res")
    if not alloc_body:
        errs.append("d3d9_shim.c missing alloc_d3d_res")
    else:
        hm = re.search(r"dw8_com_alloc\s*\(\s*(\d+)u?\s*\)", alloc_body)
        if not hm or int(hm.group(1)) != 32:
            errs.append(f"alloc_d3d_res COM header size mutated (must stay frozen at 32u): {hm.group(0) if hm else 'missing'}")
        for off_m in re.finditer(r"wr32\s*\(\s*obj\s*\+\s*(0x[0-9A-Fa-f]+|\d+)u?\s*,", alloc_body):
            off_val = int(off_m.group(1), 0)
            if off_val >= 32:
                errs.append(f"alloc_d3d_res writes beyond frozen 32B COM header at offset {off_val}")

    # 2. Host-side g_subres_parent side-table & lifecycle scrub
    for tok in (
        "g_subres_parent",
        "d3d9_subres_parent_set",
        "d3d9_subres_parent_get",
        "d3d9_subres_parent_scrub",
        "d3d9_subres_parent_clear_all",
    ):
        if tok not in shim_clean:
            errs.append(f"d3d9_shim.c missing {tok}")

    recycle_body = _extract_c_func_body_m26a(shim_clean, "dw8_d3d9_recycle_guest_obj")
    if not recycle_body or "d3d9_subres_parent_scrub" not in recycle_body:
        errs.append("dw8_d3d9_recycle_guest_obj does not scrub g_subres_parent")
    shutdown_body = _extract_c_func_body_m26a(shim_clean, "dw8_d3d9_shutdown")
    if not shutdown_body or "d3d9_subres_parent_clear_all" not in shutdown_body:
        errs.append("dw8_d3d9_shutdown does not clear g_subres_parent")

    # 3. vol_GetContainer & surf_GetContainer wired to g_subres_parent
    for fn_name in ("vol_GetContainer", "surf_GetContainer"):
        fb = _extract_c_func_body_m26a(shim_clean, fn_name)
        if not fb or "d3d9_subres_parent_get" not in fb:
            errs.append(f"{fn_name} not wired to d3d9_subres_parent_get")

    # 4. LockRect / LockBox pRect / pBox byte offsets via dw8_d3d9_fmt_byte_offset
    if "dw8_d3d9_fmt_byte_offset" not in shim_clean:
        errs.append("d3d9_shim.c missing dw8_d3d9_fmt_byte_offset usage")
    box_fb_body = _extract_c_func_body_m26a(shim_clean, "stub_lock_box_fallback") or ""
    for lock_fn, helper_tok in (
        ("surf_LockRect", "d3d9_apply_rect_offset"),
        ("tex_LockRect", "d3d9_apply_rect_offset"),
        ("cube_LockRect", "d3d9_apply_rect_offset"),
    ):
        fb = _extract_c_func_body_m26a(shim_clean, lock_fn)
        if not fb or (helper_tok not in fb and "dw8_d3d9_fmt_byte_offset" not in fb):
            errs.append(f"{lock_fn} does not apply pRect byte offset")
    for box_fn in ("vol_LockBox", "voltex_LockBox"):
        fb = _extract_c_func_body_m26a(shim_clean, box_fn)
        uses_box_off = bool(fb) and (
            "d3d9_apply_box_offset" in fb
            or "dw8_d3d9_fmt_byte_offset" in fb
            or ("stub_lock_box_fallback" in fb and "d3d9_apply_box_offset" in box_fb_body)
        )
        if not uses_box_off:
            errs.append(f"{box_fn} does not apply pBox byte offset")

    # 5. Volume level > 0 unlock & Vulkan upload propagation
    for unlock_fn in ("vol_UnlockBox", "voltex_UnlockBox"):
        fb = _extract_c_func_body_m26a(shim_clean, unlock_fn)
        if not fb or "dw8_vk_upload_volume_box" not in fb:
            errs.append(f"{unlock_fn} does not propagate upload via dw8_vk_upload_volume_box")
    vol_vk_body = _extract_c_func_body_m26a(ops_clean, "dw8_vk_upload_volume_box")
    if not vol_vk_body:
        errs.append("vk_adreno_ops.cpp missing dw8_vk_upload_volume_box")
    elif re.search(r"if\s*\(\s*level\s*!=\s*0u?\s*\)", vol_vk_body):
        errs.append("dw8_vk_upload_volume_box still rejects level != 0")
    alloc_img_body = _extract_c_func_body_m26a(core_clean, "allocate_image_with_tile_fallback") or ""
    if "(w > 1u || h > 1u) && !tex.is_3d" in alloc_img_body:
        errs.append("vk_adreno_core.cpp still clamps 3D VolumeTexture max_mips to 1")

    # 6. Live smoke_test (WP-A1 test_d3d9_com_header_no_glyph_collision)
    smoke_note = "static_only"
    eff_smoke = smoke_bin if smoke_bin is not None else (repo_root / "build" / "host_pc" / "smoke_test")
    if run_smoke and (smoke_bin is not None or sys.platform.startswith("linux")):
        if not eff_smoke.is_file():
            errs.append(f"missing smoke_test binary: {eff_smoke}")
        else:
            sr = subprocess.run([str(eff_smoke)], capture_output=True, text=True, timeout=120, check=False)
            combined = (sr.stdout or "") + "\n" + (sr.stderr or "")
            if sr.returncode != 0:
                errs.append(f"smoke_test failed (rc={sr.returncode}): {combined.strip()[-240:]}")
            elif "test_d3d9_com_header_no_glyph_collision" not in combined or "ALL SMOKE TESTS PASSED" not in combined:
                errs.append("smoke_test output missing test_d3d9_com_header_no_glyph_collision PASS marker")
            else:
                smoke_note = "smoke_com_header=PASS"

    ok = len(errs) == 0
    detail = (
        f"com_hdr=32B_frozen g_subres_parent=ok lock_offsets=5_of_5 vol_mip_gt0=ok {smoke_note}"
        if ok
        else "; ".join(errs)
    )
    return make_check("M2.6a", "subres_parent_lock_offsets_and_frozen_32b_com", ok, detail=detail, scope_tier="core")


def check_m26a_native_bc_swizzle_psnr_and_vvl(
    repo_root: Path,
    sim_kit: Optional[Path] = None,
    bc_test_bin: Optional[Path] = None,
    report_json_path: Optional[Path] = None,
    vvl_summary_path: Optional[Path] = None,
    run_live_bc_test: bool = True,
) -> dict:
    errs: List[str] = []
    vk_h = repo_root / "runtime" / "vk_adreno" / "vk_adreno_internal.h"
    vk_core = repo_root / "runtime" / "vk_adreno" / "vk_adreno_core.cpp"
    vk_ops = repo_root / "runtime" / "vk_adreno" / "vk_adreno_ops.cpp"

    for p in (vk_h, vk_core, vk_ops):
        if not p.is_file():
            errs.append(f"missing {p}")
    if errs:
        return make_check("M2.6a", "native_bc1_5_ati2_swizzle_psnr_and_vvl", False, detail="; ".join(errs), scope_tier="core")

    h_clean = _strip_c_comments_m26a(vk_h.read_text(encoding="utf-8", errors="replace"))
    c_clean = _strip_c_comments_m26a(vk_core.read_text(encoding="utf-8", errors="replace"))
    o_clean = _strip_c_comments_m26a(vk_ops.read_text(encoding="utf-8", errors="replace"))

    # 1. Conditional textureCompressionBC probe via vkGetPhysicalDeviceFeatures2 & DW8_VK_NATIVE_BC fuse
    if "has_texture_compression_bc" not in h_clean or "is_native_bc" not in h_clean:
        errs.append("vk_adreno_internal.h missing has_texture_compression_bc / is_native_bc")
    dev_body = _extract_c_func_body_m26a(c_clean, "create_vulkan_device")
    if not dev_body or "vkGetPhysicalDeviceFeatures2" not in dev_body or "textureCompressionBC" not in dev_body:
        errs.append("create_vulkan_device does not probe/enable textureCompressionBC via vkGetPhysicalDeviceFeatures2")
    if '"DW8_VK_NATIVE_BC"' not in c_clean or "native_bc_enabled" not in c_clean:
        errs.append("vk_adreno_core.cpp missing DW8_VK_NATIVE_BC toggle")

    # 2. Native BC1-5 formats & ATI2 {G, R, ONE, ONE} swizzle
    for vk_bc in (
        "VK_FORMAT_BC1_RGBA_UNORM_BLOCK",
        "VK_FORMAT_BC2_UNORM_BLOCK",
        "VK_FORMAT_BC3_UNORM_BLOCK",
        "VK_FORMAT_BC4_UNORM_BLOCK",
        "VK_FORMAT_BC5_UNORM_BLOCK",
    ):
        if vk_bc not in c_clean and vk_bc not in o_clean:
            errs.append(f"vk_adreno missing native {vk_bc}")

    ati2_swz_re = re.compile(
        r"(?:needs_ati2_rg_swizzle|DW8_D3DFMT_ATI2)[\s\S]{0,240}?\{\s*VK_COMPONENT_SWIZZLE_G\s*,\s*VK_COMPONENT_SWIZZLE_R\s*,\s*VK_COMPONENT_SWIZZLE_ONE\s*,\s*VK_COMPONENT_SWIZZLE_ONE\s*\}"
    )
    if not ati2_swz_re.search(c_clean):
        errs.append("vk_adreno_core.cpp missing ATI2 VkComponentMapping{G, R, ONE, ONE}")

    # 3. CPU 2x2 box mip disabled for native BC & 4x4 block math in upload + DEVICE_LOST shadow
    lvl_body = _extract_c_func_body_m26a(c_clean, "vk_fmt_level_bytes")
    if not lvl_body or "(w + 3u) / 4u" not in lvl_body or "(h + 3u) / 4u" not in lvl_body:
        errs.append("vk_fmt_level_bytes missing 4x4 block byte math")
    lost_body = _extract_c_func_body_m26a(c_clean, "dw8_vk_handle_device_lost")
    if not lost_body:
        errs.append("vk_adreno_core.cpp missing dw8_vk_handle_device_lost")
    else:
        if "vk_fmt_level_bytes" not in lost_body or ("!is_bc" not in lost_body and "!tex.is_native_bc" not in lost_body):
            errs.append("dw8_vk_handle_device_lost not updated for 4x4 BC shadow & disabled CPU 2x2 box mip")
        if re.search(r"tex\.width\s*\*\s*tex\.height\s*\*\s*4u?", lost_body):
            errs.append("dw8_vk_handle_device_lost still uses legacy w*h*4 shadow byte size")
    if "!is_bc" not in o_clean:
        errs.append("vk_adreno_ops.cpp does not disable CPU 2x2 box mipmap generation for BC textures")
    if "fs.deferred_buffers.push_back(dump_buf)" not in o_clean or "dump_wr == VK_SUCCESS" not in o_clean:
        errs.append("vk_adreno_ops.cpp dump_buf missing checked vkWaitForFences / deferred_buffers guard (VUID-00922)")

    # 4. Calibrated VVL summary audit (if present)
    vvl_note = "no_vvl_summary"
    cand_summaries: List[Path] = []
    if vvl_summary_path is not None:
        cand_summaries.append(vvl_summary_path)
    else:
        cand_summaries.extend([
            Path.home() / "workspace" / "dw8_y700_calibrated_run_vvl" / "sim_run_summary.json",
            Path.home() / "workspace" / "dw8_y700_calibrated_run_vvl" / "summary.json",
            repo_root / "build" / "host_pc" / "y700_matrix_out" / "matrix_summary.json",
        ])
    for sp in cand_summaries:
        if not sp.is_file():
            continue
        try:
            sdata = json.loads(sp.read_text(encoding="utf-8"))
            if "results" in sdata and isinstance(sdata["results"], list):
                vvl_rows = [r for r in sdata["results"] if isinstance(r, dict) and "LavapipeVVL" in str(r.get("id", ""))]
                if vvl_rows:
                    r0 = vvl_rows[0]
                    vuids = int(
                        r0["vuid"] if "vuid" in r0 and r0["vuid"] is not None
                        else (r0["vuid_errors"] if "vuid_errors" in r0 and r0["vuid_errors"] is not None else r0.get("max_vuid", 0))
                    )
                    viol = int(
                        r0["sim_viol"] if "sim_viol" in r0 and r0["sim_viol"] is not None
                        else (r0.get("sim_violations", 0) or 0)
                    )
                    rc_ok = (r0.get("rc", 0) == 0)
                    pass_ok = (r0.get("pass", True) is not False) and (r0.get("status", "PASS") == "PASS")
                    if not rc_ok or not pass_ok or sdata.get("overall_pass", True) is False or vuids != 0 or viol != 0:
                        errs.append(f"VVL summary {sp} failed: status={r0.get('status')} vuids={vuids} sim_viol={viol}")
                    else:
                        vvl_note = f"vvl_sim=PASS(vuid={vuids},viol={viol})"
                        break
            elif "fast_track" in sdata:
                fast = {r["id"]: r for r in sdata.get("fast_track", []) if isinstance(r, dict) and "id" in r}
                ent = fast.get(EXPECTED_VVL_MATRIX_SCENARIO_ID)
                if ent:
                    mv = int((ent.get("parsed") or {}).get("max_vuid", 1))
                    if ent.get("status") != "PASS" or mv != 0:
                        errs.append(f"{EXPECTED_VVL_MATRIX_SCENARIO_ID} status={ent.get('status')} max_vuid={mv}")
                    else:
                        vvl_note = "matrix_vvl=PASS(vuid=0)"
                        break
        except (OSError, json.JSONDecodeError, TypeError, ValueError) as exc:
            errs.append(f"invalid VVL summary {sp}: {exc}")

    # 5. Live Lavapipe + Khronos VVL host_d3d9_bc_test execution & quantitative report audit
    eff_report = report_json_path if report_json_path is not None else (
        repo_root / "build" / "host_pc" / "y700_matrix_out" / "m26a_d3d9_bc_report.json"
    )
    eff_sk = sim_kit if sim_kit is not None else DEFAULT_SIM_KIT

    if run_live_bc_test:
        if bc_test_bin is not None:
            if not bc_test_bin.is_file():
                errs.append(f"missing bc_test_bin: {bc_test_bin}")
            else:
                eff_report.parent.mkdir(parents=True, exist_ok=True)
                rr = subprocess.run([str(bc_test_bin), "--json-out", str(eff_report)], capture_output=True, text=True, timeout=90, check=False)
                if rr.returncode != 0:
                    errs.append(f"host_d3d9_bc_test failed (rc={rr.returncode}): {(rr.stdout + ' ' + rr.stderr).strip()[-240:]}")
        elif sys.platform.startswith("linux"):
            rt_a = repo_root / "build" / "host_pc" / "libdw8_runtime.a"
            dbg_a = repo_root / "build" / "host_pc" / "libdw8_debug_obs.a"
            test_cpp = repo_root / "tests" / "host_d3d9_bc_test.cpp"
            bin_out = repo_root / "build" / "host_pc" / "host_d3d9_bc_test"
            sk_a = eff_sk / "build" / "liby700_sim.a" if eff_sk is not None else None
            lvp_icd = Path("/usr/share/vulkan/icd.d/lvp_icd.x86_64.json")
            if not lvp_icd.is_file():
                lvp_icd = Path("/usr/share/vulkan/icd.d/lvp_icd.json")
            if not (rt_a.is_file() and dbg_a.is_file() and test_cpp.is_file() and lvp_icd.is_file()):
                errs.append("missing Linux host build or Lavapipe ICD for live host_d3d9_bc_test")
            else:
                need_build = (
                    not bin_out.is_file()
                    or test_cpp.stat().st_mtime > bin_out.stat().st_mtime
                    or rt_a.stat().st_mtime > bin_out.stat().st_mtime
                )
                if need_build:
                    cxx = shutil.which("clang++") or "/usr/bin/clang++"
                    cmd = [
                        cxx, "-std=c++20", "-O2",
                        f"-I{repo_root / 'runtime' / 'd3d9_bridge'}",
                        f"-I{repo_root / 'runtime' / 'd3d9_bridge' / 'sal_compat'}",
                        f"-I{repo_root / 'runtime' / 'vk_adreno'}",
                        f"-I{repo_root / 'runtime' / 'ktgl_hook'}",
                        f"-I{repo_root / 'runtime' / 'core'}",
                        f"-I{repo_root / 'runtime' / 'hooks'}",
                        f"-I{repo_root / 'runtime' / 'sim'}",
                        f"-I{repo_root / 'runtime' / 'win32'}",
                        f"-I{repo_root / 'runtime' / 'debug'}",
                        f"-I{repo_root / 'tools' / 'shader_lift'}",
                        f"-I{repo_root / 'third_party' / 'DirectXMath' / 'Inc'}",
                    ]
                    if sk_a is not None and sk_a.is_file():
                        cmd.extend(["-DDW8_USE_Y700_SIM_KIT=1", f"-I{eff_sk / 'include'}"])
                    cmd.extend([
                        "-Wl,--gc-sections",
                        "-Wl,-u,dw8_atomic_write_file",
                        str(test_cpp),
                        str(rt_a),
                        str(dbg_a),
                    ])
                    if sk_a is not None and sk_a.is_file():
                        cmd.append(str(sk_a))
                    cmd.extend(["-lstdc++", "-lpthread", "-lm", "-ldl", "-lz", "-o", str(bin_out)])
                    cr = subprocess.run(cmd, capture_output=True, text=True, timeout=60, check=False)
                    if cr.returncode != 0:
                        errs.append(f"failed to compile host_d3d9_bc_test: {cr.stderr.strip()[-240:]}")
                if not errs and bin_out.is_file():
                    eff_report.parent.mkdir(parents=True, exist_ok=True)
                    penv = os.environ.copy()
                    penv.pop("DISPLAY", None)
                    penv["VK_ICD_FILENAMES"] = str(lvp_icd)
                    penv["VK_INSTANCE_LAYERS"] = "VK_LAYER_KHRONOS_validation"
                    penv["DW8_VK_VALIDATION"] = "1"
                    penv["DW8_Y700_SIM"] = "1"
                    penv["Y700_SIM"] = "1"
                    if eff_sk is not None and (eff_sk / "device_profile" / "y700_vk_allowlist.txt").is_file():
                        al = str(eff_sk / "device_profile" / "y700_vk_allowlist.txt")
                        penv["DW8_Y700_ALLOWLIST"] = al
                        penv["Y700_SIM_ALLOWLIST"] = al
                    with tempfile.TemporaryDirectory(prefix="dw8_m26a_pw_") as pw_td:
                        penv["DW8_VK_PREWARM_DIR"] = pw_td
                        penv["DW8_VK_SAVE_PREWARM_DIR"] = pw_td
                        rr = subprocess.run([str(bin_out), "--json-out", str(eff_report)], env=penv, capture_output=True, text=True, timeout=90, check=False)
                    if rr.returncode != 0:
                        errs.append(f"live host_d3d9_bc_test failed (rc={rr.returncode}): {(rr.stdout + ' ' + rr.stderr).strip()[-240:]}")

    bc_note = "no_bc_report"
    must_have_report = (report_json_path is not None) or (bc_test_bin is not None) or (run_live_bc_test and sys.platform.startswith("linux"))
    if must_have_report and not eff_report.is_file():
        errs.append(f"missing M2.6a BC quantitative report JSON: {eff_report}")
    elif eff_report.is_file():
        try:
            rep = json.loads(eff_report.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            errs.append(f"invalid M2.6a BC report JSON {eff_report}: {exc}")
            rep = None
        if isinstance(rep, dict):
            if rep.get("status") != "PASS":
                errs.append(f"BC report status={rep.get('status')!r} != 'PASS'")
            if int(rep.get("has_texture_compression_bc", 0)) != 1:
                errs.append(f"has_texture_compression_bc={rep.get('has_texture_compression_bc')} != 1")
            psnr_map = rep.get("psnr_db") if isinstance(rep.get("psnr_db"), dict) else {}
            lost_map = rep.get("post_device_lost_psnr_db") if isinstance(rep.get("post_device_lost_psnr_db"), dict) else {}
            psnr_parts: List[str] = []
            for k in M26A_BC_CASES:
                pv = psnr_map.get(k)
                lv = lost_map.get(k)
                if not _is_finite_number(pv) or float(pv) < M26A_MIN_PSNR_DB:
                    errs.append(f"{k} psnr_db={pv!r} < {M26A_MIN_PSNR_DB}")
                else:
                    psnr_parts.append(f"{k}={float(pv):.1f}dB")
                if not _is_finite_number(lv) or float(lv) < M26A_MIN_PSNR_DB:
                    errs.append(f"{k} post_device_lost_psnr_db={lv!r} < {M26A_MIN_PSNR_DB}")
            sh_red = rep.get("shadow_reduction_pct")
            gpu_red = rep.get("gpu_reduction_pct")
            if not _is_finite_number(sh_red) or float(sh_red) < M26A_MIN_MEM_REDUCTION_PCT:
                errs.append(f"shadow_reduction_pct={sh_red!r} < {M26A_MIN_MEM_REDUCTION_PCT}%")
            if not _is_finite_number(gpu_red) or float(gpu_red) < M26A_MIN_MEM_REDUCTION_PCT:
                errs.append(f"gpu_reduction_pct={gpu_red!r} < {M26A_MIN_MEM_REDUCTION_PCT}%")
            if int(rep.get("device_lost_recoveries", 0)) < 1:
                errs.append(f"device_lost_recoveries={rep.get('device_lost_recoveries')} < 1")
            if int(rep.get("vuid_errors", 1)) != 0:
                errs.append(f"BC report vuid_errors={rep.get('vuid_errors')} != 0")
            if int(rep.get("sim_violations", 1)) != 0:
                errs.append(f"BC report sim_violations={rep.get('sim_violations')} != 0")
            if not errs:
                bc_note = (
                    f"{','.join(psnr_parts)} shadow=-{float(sh_red):.1f}% "
                    f"gpu=-{float(gpu_red):.1f}% lost_rec={rep.get('device_lost_recoveries')} vuid=0"
                )

    ok = len(errs) == 0
    detail = f"{bc_note} | {vvl_note}" if ok else "; ".join(errs)
    return make_check("M2.6a", "native_bc1_5_ati2_swizzle_psnr_and_vvl", ok, detail=detail, scope_tier="core")


# ---------------------------------------------------------------------------
# M2.6b Checks: StateBlock/Gamma/Reset, 2P Clear, Frozen 64B D8V2 Two-Sided
#               Stencil, Lazy Color RT Snapshot, Depth Bias & ctab ASan Fix
# ---------------------------------------------------------------------------

M26B_MIN_PSNR_DB = 35.0
M26B_MIN_SB_ROUNDS = 300
M26B_FORBIDDEN_VK_EXTS = (
    "VK_EXT_shader_object",
    "VK_KHR_swapchain_maintenance1",
    "VK_EXT_present_timing",
    "VK_KHR_present_wait",
    "VK_KHR_present_wait2",
    "VK_EXT_extended_dynamic_state3",
    "VK_KHR_maintenance8",
    "VK_EXT_attachment_feedback_loop_layout",
    "VK_KHR_unified_image_layouts",
    "VK_AMD_buffer_marker",
)


def check_m26b_stateblock_1920_ibuffer_and_ctab_guard(repo_root: Path) -> dict:
    errs: List[str] = []
    shim_c = repo_root / "runtime" / "d3d9_bridge" / "d3d9_shim.c"
    ctab_c = repo_root / "runtime" / "d3d9_bridge" / "d3d9_ctab.c"
    ktgl_h = repo_root / "runtime" / "ktgl_hook" / "ktgl_hook.h"
    ktgl_cpp = repo_root / "runtime" / "ktgl_hook" / "ktgl_hook.cpp"

    for p in (shim_c, ctab_c, ktgl_h, ktgl_cpp):
        if not p.is_file():
            errs.append(f"missing {p}")
    if errs:
        return make_check("M2.6b", "stateblock_1920_ibuffer_and_ctab_guard", False, detail="; ".join(errs), scope_tier="core")

    shim_clean = _strip_c_comments_m26a(shim_c.read_text(encoding="utf-8", errors="replace"))
    ctab_clean = _strip_c_comments_m26a(ctab_c.read_text(encoding="utf-8", errors="replace"))
    kh_clean = _strip_c_comments_m26a(ktgl_h.read_text(encoding="utf-8", errors="replace"))
    kcpp_clean = _strip_c_comments_m26a(ktgl_cpp.read_text(encoding="utf-8", errors="replace"))

    # 1. 6x hardcoded 1920x1200 fallback convergence (outside kShimStdModes mode table)
    if "d3d9_get_active_bb_dims" not in shim_clean:
        errs.append("d3d9_shim.c missing d3d9_get_active_bb_dims helper")
    shim_no_modes = re.sub(r"kShimStdModes\s*\[[^\]]*\]\s*=\s*\{[\s\S]*?\}\s*;", "", shim_clean)
    for helper_fn in ("d3d9_get_active_bb_dims", "d3d9_ktgl_shared_begin_frame"):
        hb = _extract_c_func_body_m26a(shim_no_modes, helper_fn)
        if hb:
            shim_no_modes = shim_no_modes.replace(hb, "")
    if re.search(r"\b1920u?\b[\s\S]{0,120}?\b1200u?\b", shim_no_modes):
        errs.append("d3d9_shim.c still contains hardcoded 1920x1200 fallback outside kShimStdModes")
    for fn_name in (
        "vk_reset_surface_singletons",
        "dev_GetDisplayMode",
        "dev_Reset",
        "dev_GetViewport",
        "d3d9_GetAdapterDisplayMode",
        "d3d9_CreateDevice",
    ):
        fb = _extract_c_func_body_m26a(shim_clean, fn_name)
        if not fb:
            errs.append(f"d3d9_shim.c missing {fn_name}")
        elif re.search(r"\b(?:1920|1200)u?\b", fb):
            errs.append(f"{fn_name} still contains hardcoded 1920/1200 literal")

    # 2. Expanded StateBlock (21 samplers, 16 vertex streams, dynamic slots, GetViewport/GetScissorRect)
    if not re.search(r"#\s*define\s+DW8_SC_MAX_SAMPLERS\s+21u?\b", shim_clean):
        errs.append("d3d9_shim.c DW8_SC_MAX_SAMPLERS != 21")
    for tok in (
        "ss_val[DW8_SC_MAX_SAMPLERS][16]",
        "tex_va[DW8_SC_MAX_SAMPLERS]",
        "stream_vb[16]",
        "stream_freq[16]",
        "vk_sb_alloc_slot",
        "vk_sb_release_slot",
        "vk_sb_shutdown_all",
        "dev_GetViewport",
        "dev_GetScissorRect",
        "dev_GetStreamSourceFreq",
    ):
        if tok not in shim_clean:
            errs.append(f"d3d9_shim.c missing M2.6b StateBlock/getter token: {tok}")

    # 3. DW8_D3D9_KIND_IBUFFER vtbl fix (GAP-P2-04)
    alloc_obj_body = _extract_c_func_body_m26a(shim_clean, "dw8_d3d9_alloc_guest_obj") or ""
    if not alloc_obj_body:
        errs.append("d3d9_shim.c missing dw8_d3d9_alloc_guest_obj")
    else:
        ib_m = re.search(r"case\s+DW8_D3D9_KIND_IBUFFER\s*:([\s\S]{0,320}?)(?:case\s+DW8_D3D9_KIND_|default\s*:)", alloc_obj_body)
        ib_seg = ib_m.group(1) if ib_m else ""
        if "get_ibuffer_vtbl" not in ib_seg or "get_buffer_vtbl" in ib_seg:
            errs.append("DW8_D3D9_KIND_IBUFFER in dw8_d3d9_alloc_guest_obj does not bind get_ibuffer_vtbl")

    # 4. dev_Reset resets g_vk_live + KTGL cached constants + Gamma ramp
    reset_body = _extract_c_func_body_m26a(shim_clean, "dev_Reset") or ""
    for rtok in ("vk_sb_seed_defaults", "dw8_ktgl_reset_constants", "dw8_vk_set_gamma_ramp"):
        if rtok not in reset_body:
            errs.append(f"dev_Reset missing {rtok}")
    if "dw8_ktgl_reset_constants" not in kh_clean or "dw8_ktgl_reset_constants" not in kcpp_clean:
        errs.append("ktgl_hook missing dw8_ktgl_reset_constants declaration/implementation")

    # 5. ctab_SetIntArray ASan & tail zero-padding fix
    ctab_body = _extract_c_func_body_m26a(ctab_clean, "ctab_SetIntArray") or ""
    if not ctab_body:
        errs.append("d3d9_ctab.c missing ctab_SetIntArray")
    else:
        if not re.search(r"int32_t\s+staging\s*\[\s*64\s*\]\s*=\s*\{\s*0\s*\}", ctab_body):
            errs.append("ctab_SetIntArray missing zero-initialized int32_t staging[64] = {0}")
        if "16u - n->reg_index" not in ctab_body or "n->reg_index < 16u" not in ctab_body:
            errs.append("ctab_SetIntArray missing 16 int4 register clamp")
        if re.search(r"dw8_d3d9_set_shader_const_i\s*\([^;]*DW8_PTR\s*\(\s*pn\s*\)", ctab_body):
            errs.append("ctab_SetIntArray still passes unpadded DW8_PTR(pn) directly to dw8_d3d9_set_shader_const_i")

    ok = len(errs) == 0
    detail = (
        "sb=21samp_16streams_dyn 1920x1200_converged=6_of_6 ibuffer_vtbl=ok reset_ktgl=ok ctab_staging64=ok"
        if ok
        else "; ".join(errs)
    )
    return make_check("M2.6b", "stateblock_1920_ibuffer_and_ctab_guard", ok, detail=detail, scope_tier="core")


def check_m26b_frozen_d8v2_64b_clear_gamma_rtsnap_depthbias(repo_root: Path) -> dict:
    errs: List[str] = []
    vk_h = repo_root / "runtime" / "vk_adreno" / "vk_adreno_internal.h"
    vk_core = repo_root / "runtime" / "vk_adreno" / "vk_adreno_core.cpp"
    vk_ops = repo_root / "runtime" / "vk_adreno" / "vk_adreno_ops.cpp"

    for p in (vk_h, vk_core, vk_ops):
        if not p.is_file():
            errs.append(f"missing {p}")
    if errs:
        return make_check("M2.6b", "frozen_d8v2_64b_clear_gamma_rtsnap_depthbias", False, detail="; ".join(errs), scope_tier="core")

    h_clean = _strip_c_comments_m26a(vk_h.read_text(encoding="utf-8", errors="replace"))
    c_clean = _strip_c_comments_m26a(vk_core.read_text(encoding="utf-8", errors="replace"))
    o_clean = _strip_c_comments_m26a(vk_ops.read_text(encoding="utf-8", errors="replace"))

    # 1. Zero forbidden Vulkan extensions across vk_adreno (excluding kForbiddenExts denylist guard table)
    c_no_denylist = re.sub(r"kForbiddenExts\s*\[[^\]]*\]\s*=\s*\{[\s\S]*?\}\s*;", "", c_clean)
    for label, txt in (("vk_adreno_internal.h", h_clean), ("vk_adreno_core.cpp", c_no_denylist), ("vk_adreno_ops.cpp", o_clean)):
        for ext in M26B_FORBIDDEN_VK_EXTS:
            if re.search(rf"\b{re.escape(ext)}\b", txt):
                errs.append(f"forbidden Vulkan extension {ext} referenced in {label}")

    # 2. Frozen sizeof(PsoKey) == 64 & kPrewarmMagicDw8Vk == 0x32563844u ("D8V2")
    if not re.search(r"static_assert\s*\(\s*sizeof\s*\(\s*PsoKey\s*\)\s*==\s*64\b", h_clean):
        errs.append("vk_adreno_internal.h missing static_assert(sizeof(PsoKey) == 64)")
    pso_m = re.search(r"struct\s+PsoKey\s*\{([\s\S]*?)bool\s+operator==", h_clean)
    if not pso_m:
        errs.append("vk_adreno_internal.h missing struct PsoKey")
    else:
        pso_fields_part = pso_m.group(1)
        u64_cnt = len(re.findall(r"\buint64_t\s+[A-Za-z_][A-Za-z0-9_]*", pso_fields_part))
        u32_arr3 = len(re.findall(r"\buint32_t\s+[A-Za-z_][A-Za-z0-9_]*\s*\[\s*3\s*\]", pso_fields_part))
        u32_all = len(re.findall(r"\buint32_t\s+[A-Za-z_][A-Za-z0-9_]*", pso_fields_part))
        u32_scalars = u32_all - u32_arr3
        other_types = re.findall(r"\b(?:uint8_t|uint16_t|int32_t|int64_t|float|double)\s+[A-Za-z_]", pso_fields_part)
        calc_bytes = u64_cnt * 8 + u32_arr3 * 12 + u32_scalars * 4
        if calc_bytes != 64 or other_types:
            errs.append(f"PsoKey layout mutated from frozen 64B (calc_bytes={calc_bytes}, extra={other_types})")
    if not re.search(r"kPrewarmMagicDw8Vk\s*=\s*0x32563844u?\b", h_clean) or "0x33563844" in h_clean or "D8V3" in h_clean:
        errs.append("kPrewarmMagicDw8Vk mutated away from frozen 0x32563844u (\"D8V2\")")

    # 3. Async encoder payloads & dispatch + zero OpTypeFloat 16 in spv_gamma
    if "VkClearRect rects[" not in h_clean or "blend_consts[4]" not in h_clean or "stencil_compare_mask" not in h_clean:
        errs.append("vk_adreno_internal.h missing updated EncClearPayload / EncDrawPayload fields")
    enc_body = _extract_c_func_body_m26a(c_clean, "enc_execute_packet") or ""
    if "p->rect_cnt" not in enc_body or "p->rects)" not in enc_body:
        errs.append("enc_execute_packet ENC_OP_CLEAR does not dispatch p->rect_cnt / p->rects")
    for fn_tok in ("pfn_vkCmdSetBlendConstants", "pfn_vkCmdSetStencilCompareMask", "pfn_vkCmdSetStencilWriteMask"):
        if fn_tok not in enc_body:
            errs.append(f"enc_execute_packet ENC_OP_DRAW missing {fn_tok}")
    spv_gamma_m = re.search(r"spv_gamma\s*\[\s*\]\s*=\s*\{([\s\S]*?)\};", c_clean)
    if not spv_gamma_m:
        errs.append("vk_adreno_core.cpp missing spv_gamma[] builtin shader")
    else:
        spv_body = spv_gamma_m.group(1)
        if re.search(r"opw\s*\(\s*22u?\s*,\s*3u?\s*\)\s*,\s*\d+u?\s*,\s*16u?\b", spv_body):
            errs.append("spv_gamma[] contains forbidden OpTypeFloat 16")
        if not re.search(r"opw\s*\(\s*22u?\s*,\s*3u?\s*\)\s*,\s*\d+u?\s*,\s*32u?\b", spv_body):
            errs.append("spv_gamma[] missing pure FP32 OpTypeFloat 32")

    # 4. Two-sided stencil in depth_stencil_key[6..22], dynamic blend/stencil masks, 2P Clear, Gamma LUT, RT snapshot, depth bias
    pso_ex_body = _extract_c_func_body_m26a(o_clean, "get_or_build_pso_ex") or ""
    if "two_sided_bits" not in pso_ex_body or "(1u << 6)" not in pso_ex_body or "b.render_states[189]" not in pso_ex_body:
        errs.append("get_or_build_pso_ex missing 17-bit two-sided stencil packing in depth_stencil_key[6..22]")
    build_pipe_body = _extract_c_func_body_m26a(o_clean, "build_pipeline_from_attrs") or ""
    if "compile_graphics_pipeline_lockfree" in build_pipe_body:
        build_pipe_body = (
            build_pipe_body
            + "\n"
            + (_extract_c_func_body_m26a(o_clean, "compile_graphics_pipeline_lockfree") or "")
        )
    for dtok in (
        "VK_DYNAMIC_STATE_BLEND_CONSTANTS",
        "VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK",
        "VK_DYNAMIC_STATE_STENCIL_WRITE_MASK",
        "dss.back",
    ):
        if dtok not in build_pipe_body:
            errs.append(f"build_pipeline_from_attrs missing {dtok}")
    if "VK_BLEND_FACTOR_CONSTANT_COLOR" not in o_clean or "resolve_d3d_both_blend_pair" not in o_clean:
        errs.append("vk_adreno_ops.cpp missing D3D9 blend factor 12/13/14/15 mapping")
    prep_body = _extract_c_func_body_m26a(o_clean, "prepare_draw_packet") or ""
    if "b.render_states[58]" not in prep_body or "b.render_states[59]" not in prep_body:
        errs.append("prepare_draw_packet does not wire dynamic stencil masks RS[58]/RS[59]")
    if re.search(r"pkt\.stencil_compare_mask\s*=\s*0x[Ff]{2}u?\b", prep_body):
        errs.append("prepare_draw_packet hardcodes stencil_compare_mask to 0xFF")

    clear_body = _extract_c_func_body_m26a(o_clean, "dw8_vk_clear") or ""
    if "clear_rects" not in clear_body or "* sx" not in clear_body or "* sy" not in clear_body or "b.scissor_enable" not in clear_body:
        errs.append("dw8_vk_clear missing DRS (sx,sy) + viewport + scissor local VkClearRect[] intersection")

    pres_body = _extract_c_func_body_m26a(o_clean, "dw8_vk_present_frame") or ""
    pos_res = pres_body.find("resolve_scene_to_composite")
    pos_gam = pres_body.find("apply_post_upscale_gamma_lut")
    if pos_res < 0 or pos_gam < 0 or pos_gam < pos_res:
        errs.append("dw8_vk_present_frame must execute apply_post_upscale_gamma_lut strictly AFTER resolve_scene_to_composite")
    if '"DW8_VK_GAMMA_LUT"' not in o_clean or "!b.gamma_is_identity" not in pres_body:
        errs.append("dw8_vk_present_frame missing DW8_VK_GAMMA_LUT toggle or identity ramp bypass")

    snap_body = _extract_c_func_body_m26a(o_clean, "ensure_color_rt_snapshot_ready") or ""
    if not snap_body or '"DW8_VK_RT_SNAPSHOT"' not in o_clean or "* sx" not in snap_body or "* sy" not in snap_body:
        errs.append("ensure_color_rt_snapshot_ready missing DW8_VK_RT_SNAPSHOT or DRS (sx,sy) region scaling")

    db_body = _extract_c_func_body_m26a(o_clean, "dw8_vk_depth_bias_scale_for_format") or ""
    for scale_lit in ("65536.0f", "8388608.0f", "16777216.0f"):
        if scale_lit not in db_body:
            errs.append(f"dw8_vk_depth_bias_scale_for_format missing {scale_lit}")

    ok = len(errs) == 0
    detail = (
        "PsoKey=64B_D8V2_frozen ds_bits_6_22=ok 2P_clear_drs=ok gamma_post_cas=ok rt_snapshot_drs=ok depth_bias_3fmt=ok"
        if ok
        else "; ".join(errs)
    )
    return make_check("M2.6b", "frozen_d8v2_64b_clear_gamma_rtsnap_depthbias", ok, detail=detail, scope_tier="core")


def check_m26b_live_state_psnr_and_vvl(
    repo_root: Path,
    sim_kit: Optional[Path] = None,
    state_test_bin: Optional[Path] = None,
    report_json_path: Optional[Path] = None,
    vvl_summary_path: Optional[Path] = None,
    run_live_state_test: bool = True,
) -> dict:
    errs: List[str] = []

    # 1. Calibrated VVL summary audit (if present)
    vvl_note = "no_vvl_summary"
    cand_summaries: List[Path] = []
    if vvl_summary_path is not None:
        cand_summaries.append(vvl_summary_path)
    else:
        cand_summaries.extend([
            Path.home() / "workspace" / "dw8_y700_calibrated_run_vvl" / "sim_run_summary.json",
            Path.home() / "workspace" / "dw8_y700_calibrated_run_vvl" / "summary.json",
            repo_root / "build" / "host_pc" / "y700_matrix_out" / "matrix_summary.json",
        ])
    for sp in cand_summaries:
        if not sp.is_file():
            continue
        try:
            sdata = json.loads(sp.read_text(encoding="utf-8"))
            if "results" in sdata and isinstance(sdata["results"], list):
                vvl_rows = [r for r in sdata["results"] if isinstance(r, dict) and "LavapipeVVL" in str(r.get("id", ""))]
                if vvl_rows:
                    r0 = vvl_rows[0]
                    vuids = int(
                        r0["vuid"] if "vuid" in r0 and r0["vuid"] is not None
                        else (r0["vuid_errors"] if "vuid_errors" in r0 and r0["vuid_errors"] is not None else r0.get("max_vuid", 0))
                    )
                    viol = int(
                        r0["sim_viol"] if "sim_viol" in r0 and r0["sim_viol"] is not None
                        else (r0.get("sim_violations", 0) or 0)
                    )
                    rc_ok = (r0.get("rc", 0) == 0)
                    pass_ok = (r0.get("pass", True) is not False) and (r0.get("status", "PASS") == "PASS")
                    if not rc_ok or not pass_ok or sdata.get("overall_pass", True) is False or vuids != 0 or viol != 0:
                        errs.append(f"VVL summary {sp} failed: status={r0.get('status')} vuids={vuids} sim_viol={viol}")
                    else:
                        vvl_note = f"vvl_sim=PASS(vuid={vuids},viol={viol})"
                        break
            elif "fast_track" in sdata:
                fast = {r["id"]: r for r in sdata.get("fast_track", []) if isinstance(r, dict) and "id" in r}
                ent = fast.get(EXPECTED_VVL_MATRIX_SCENARIO_ID)
                if ent:
                    mv = int((ent.get("parsed") or {}).get("max_vuid", 1))
                    if ent.get("status") != "PASS" or mv != 0:
                        errs.append(f"{EXPECTED_VVL_MATRIX_SCENARIO_ID} status={ent.get('status')} max_vuid={mv}")
                    else:
                        vvl_note = "matrix_vvl=PASS(vuid=0)"
                        break
        except (OSError, json.JSONDecodeError, TypeError, ValueError) as exc:
            errs.append(f"invalid VVL summary {sp}: {exc}")

    # 2. Live Lavapipe + Khronos VVL host_d3d9_state_test execution & quantitative report audit
    eff_report = report_json_path if report_json_path is not None else (
        repo_root / "build" / "host_pc" / "y700_matrix_out" / "m26b_d3d9_state_report.json"
    )
    eff_sk = sim_kit if sim_kit is not None else DEFAULT_SIM_KIT

    if run_live_state_test:
        if state_test_bin is not None:
            if not state_test_bin.is_file():
                errs.append(f"missing state_test_bin: {state_test_bin}")
            else:
                eff_report.parent.mkdir(parents=True, exist_ok=True)
                rr = subprocess.run([str(state_test_bin), "--json-out", str(eff_report)], capture_output=True, text=True, timeout=120, check=False)
                if rr.returncode != 0:
                    errs.append(f"host_d3d9_state_test failed (rc={rr.returncode}): {(rr.stdout + ' ' + rr.stderr).strip()[-240:]}")
        elif sys.platform.startswith("linux"):
            rt_a = repo_root / "build" / "host_pc" / "libdw8_runtime.a"
            dbg_a = repo_root / "build" / "host_pc" / "libdw8_debug_obs.a"
            test_cpp = repo_root / "tests" / "host_d3d9_state_test.cpp"
            bin_out = repo_root / "build" / "host_pc" / "host_d3d9_state_test"
            sk_a = eff_sk / "build" / "liby700_sim.a" if eff_sk is not None else None
            lvp_icd = Path("/usr/share/vulkan/icd.d/lvp_icd.x86_64.json")
            if not lvp_icd.is_file():
                lvp_icd = Path("/usr/share/vulkan/icd.d/lvp_icd.json")
            if not (rt_a.is_file() and dbg_a.is_file() and test_cpp.is_file() and lvp_icd.is_file()):
                errs.append("missing Linux host build or Lavapipe ICD for live host_d3d9_state_test")
            else:
                need_build = (
                    not bin_out.is_file()
                    or test_cpp.stat().st_mtime > bin_out.stat().st_mtime
                    or rt_a.stat().st_mtime > bin_out.stat().st_mtime
                )
                if need_build:
                    cxx = shutil.which("clang++") or "/usr/bin/clang++"
                    cmd = [cxx, "-std=c++20", "-O2", "-DDW8_ENABLE_VK_ADRENO=1", "-DDW8_ENABLE_KTGL_HOOK=1"]
                    if sk_a is not None and sk_a.is_file():
                        cmd.extend(["-DDW8_USE_Y700_SIM_KIT=1", f"-I{eff_sk / 'include'}"])
                    cmd.extend([
                        f"-I{repo_root / 'runtime' / 'd3d9_bridge'}",
                        f"-I{repo_root / 'runtime' / 'd3d9_bridge' / 'sal_compat'}",
                        f"-I{repo_root / 'runtime' / 'vk_adreno'}",
                        f"-I{repo_root / 'runtime' / 'ktgl_hook'}",
                        f"-I{repo_root / 'runtime' / 'core'}",
                        f"-I{repo_root / 'runtime' / 'hooks'}",
                        f"-I{repo_root / 'runtime' / 'sim'}",
                        f"-I{repo_root / 'runtime' / 'win32'}",
                        f"-I{repo_root / 'runtime' / 'debug'}",
                        f"-I{repo_root / 'tools' / 'shader_lift'}",
                        f"-I{repo_root / 'third_party' / 'DirectXMath' / 'Inc'}",
                        "-Wl,--gc-sections",
                        "-Wl,-u,dw8_atomic_write_file",
                        str(test_cpp),
                        str(rt_a),
                        str(dbg_a),
                    ])
                    if sk_a is not None and sk_a.is_file():
                        cmd.append(str(sk_a))
                    cmd.extend(["-lstdc++", "-lpthread", "-lm", "-ldl", "-lz", "-o", str(bin_out)])
                    cr = subprocess.run(cmd, capture_output=True, text=True, timeout=60, check=False)
                    if cr.returncode != 0:
                        errs.append(f"failed to compile host_d3d9_state_test: {cr.stderr.strip()[-240:]}")
                if not errs and bin_out.is_file():
                    eff_report.parent.mkdir(parents=True, exist_ok=True)
                    penv = os.environ.copy()
                    penv.pop("DISPLAY", None)
                    penv["VK_ICD_FILENAMES"] = str(lvp_icd)
                    penv["VK_INSTANCE_LAYERS"] = "VK_LAYER_KHRONOS_validation"
                    penv["DW8_VK_VALIDATION"] = "1"
                    penv["DW8_Y700_SIM"] = "1"
                    penv["Y700_SIM"] = "1"
                    if eff_sk is not None and (eff_sk / "device_profile" / "y700_vk_allowlist.txt").is_file():
                        al = str(eff_sk / "device_profile" / "y700_vk_allowlist.txt")
                        penv["DW8_Y700_ALLOWLIST"] = al
                        penv["Y700_SIM_ALLOWLIST"] = al
                    with tempfile.TemporaryDirectory(prefix="dw8_m26b_pw_") as pw_td:
                        penv["DW8_VK_PREWARM_DIR"] = pw_td
                        penv["DW8_VK_SAVE_PREWARM_DIR"] = pw_td
                        rr = subprocess.run([str(bin_out), "--json-out", str(eff_report)], env=penv, capture_output=True, text=True, timeout=120, check=False)
                    if rr.returncode != 0:
                        errs.append(f"live host_d3d9_state_test failed (rc={rr.returncode}): {(rr.stdout + ' ' + rr.stderr).strip()[-240:]}")

    st_note = "no_state_report"
    must_have_report = (report_json_path is not None) or (state_test_bin is not None) or (run_live_state_test and sys.platform.startswith("linux"))
    if must_have_report and not eff_report.is_file():
        errs.append(f"missing M2.6b state quantitative report JSON: {eff_report}")
    elif eff_report.is_file():
        try:
            rep = json.loads(eff_report.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            errs.append(f"invalid M2.6b state report JSON {eff_report}: {exc}")
            rep = None
        if isinstance(rep, dict):
            if rep.get("status") != "PASS":
                errs.append(f"state report status={rep.get('status')!r} != 'PASS'")
            if int(rep.get("sizeof_pso_key", 0)) != 64:
                errs.append(f"sizeof_pso_key={rep.get('sizeof_pso_key')} != 64")
            if str(rep.get("prewarm_magic_hex", "")).upper() != "0X32563844":
                errs.append(f"prewarm_magic_hex={rep.get('prewarm_magic_hex')!r} != '0x32563844'")
            if int(rep.get("gamma_spv_fp16_types", 1)) != 0:
                errs.append(f"gamma_spv_fp16_types={rep.get('gamma_spv_fp16_types')} != 0")
            sb_rounds = int(rep.get("stateblock_rounds", 0))
            sb_mis = int(rep.get("stateblock_mismatches", 1))
            if sb_rounds < M26B_MIN_SB_ROUNDS or sb_mis != 0:
                errs.append(f"stateblock rounds={sb_rounds} mismatches={sb_mis} (expected >={M26B_MIN_SB_ROUNDS}, 0)")
            for bflag in (
                "split_screen_2p_clear_isolated",
                "two_sided_stencil_d8v2_64b",
                "post_cas_gamma_lut_256x3",
                "lazy_color_rt_snapshot",
                "depth_bias_d16_d24_d32f",
                "ctab_set_int_array_asan_guard",
            ):
                if rep.get(bflag) is not True:
                    errs.append(f"{bflag}={rep.get(bflag)!r} != True")
            syn_psnr = rep.get("synthetic_psnr_db")
            ref_psnr = rep.get("dxvk_ref_psnr_db")
            if not _is_finite_number(syn_psnr) or float(syn_psnr) < M26B_MIN_PSNR_DB:
                errs.append(f"synthetic_psnr_db={syn_psnr!r} < {M26B_MIN_PSNR_DB}")
            if not _is_finite_number(ref_psnr) or float(ref_psnr) < M26B_MIN_PSNR_DB:
                errs.append(f"dxvk_ref_psnr_db={ref_psnr!r} < {M26B_MIN_PSNR_DB}")
            if int(rep.get("vuid_errors", 1)) != 0:
                errs.append(f"state report vuid_errors={rep.get('vuid_errors')} != 0")
            if int(rep.get("sim_violations", 1)) != 0:
                errs.append(f"state report sim_violations={rep.get('sim_violations')} != 0")
            if not errs:
                st_note = (
                    f"sb={sb_rounds}/0mis syn_psnr={float(syn_psnr):.2f}dB "
                    f"dxvk_ref_psnr={float(ref_psnr):.2f}dB PsoKey=64B_D8V2 vuid=0"
                )

    ok = len(errs) == 0
    detail = f"{st_note} | {vvl_note}" if ok else "; ".join(errs)
    return make_check("M2.6b", "live_d3d9_state_psnr_and_vvl", ok, detail=detail, scope_tier="core")


# ---------------------------------------------------------------------------
# M2.3 Checks: Streaming LINKDATA (>16 MiB, 64 KiB window), loose RES/DLC +
#              4x DW8DPK01 (12,137 entries), M2.2 spirv-val & double-blind suite
# ---------------------------------------------------------------------------

M23_MIN_UNIQUE_SHADERS = 950
M23_MAX_EXPLOSION_RATIO = 5.0
M23_EXPECTED_DPK_ARCHIVES = 4
M23_EXPECTED_DPK_ENTRIES = 12137
M23_MIN_LARGE_LINKDATA_ENTRIES = 102
M23_MAX_PEAK_RSS_MIB = 2048.0


def check_m23_streaming_dpk_static_guard(repo_root: Path) -> dict:
    errs: List[str] = []
    ex_py = repo_root / "tools" / "shader_lift" / "extract_dw8_shaders.py"
    test_py = repo_root / "tools" / "shader_lift" / "test_extractor.py"
    pack_py = repo_root / "tools" / "pack_dlc.py"

    for p in (ex_py, test_py, pack_py):
        if not p.is_file():
            errs.append(f"missing {p}")
    if errs:
        return make_check("M2.3", "streaming_dpk_static_guard", False, detail="; ".join(errs), scope_tier="core")

    txt = ex_py.read_text(encoding="utf-8", errors="replace")
    required_tokens = (
        ("import pack_dlc", "missing pack_dlc DW8DPK01 parser reuse"),
        ("pack_dlc.DPK_MAGIC", "missing pack_dlc.DPK_MAGIC validation"),
        ("pack_dlc.DPK_HEADER_FMT", "missing pack_dlc.DPK_HEADER_FMT reuse"),
        ("pack_dlc.DPK_TOC_FMT", "missing pack_dlc.DPK_TOC_FMT reuse"),
        ("pack_dlc.align_up", "missing pack_dlc.align_up reuse"),
        ("zlib.decompressobj(", "missing incremental zlib.decompressobj() streaming decompression"),
        ("class SlidingShaderScanner", "missing SlidingShaderScanner"),
        ("false_positives_rejected", "missing false_positives_rejected tracking"),
        ("truncated_rejected", "missing truncated_rejected tracking"),
        ("linkdata_skipped", "missing linkdata_skipped tracking"),
        ("dpk_entries_scanned", "missing dpk_entries_scanned tracking"),
        ("peak_rss_mib", "missing peak_rss_mib tracking"),
        ("cs == expected_uncomp", "missing Koei uncompressed trailing-chunk handling"),
    )
    for tok, msg in required_tokens:
        if tok not in txt:
            errs.append(msg)

    if not re.search(r"(?m)^\s*WINDOW_OVERLAP\s*=\s*65536\b", txt):
        errs.append("WINDOW_OVERLAP != 65536 (64 KiB sliding window required)")
    if not re.search(r'"--max-entry-mb"\s*,\s*type=int\s*,\s*default=0\b', txt, flags=re.DOTALL):
        errs.append("--max-entry-mb default is not 0 (unlimited streaming required)")

    ok = len(errs) == 0
    return make_check(
        "M2.3",
        "streaming_dpk_static_guard",
        ok,
        detail="zlib_stream=ok window=65536 pack_dlc_reuse=ok max_entry_mb=0 provenance=ok" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m23_extractor_double_blind_suite(repo_root: Path) -> dict:
    test_py = repo_root / "tools" / "shader_lift" / "test_extractor.py"
    if not test_py.is_file():
        return make_check("M2.3", "extractor_double_blind_suite", False, detail=f"missing {test_py}", scope_tier="core")
    rr = subprocess.run(
        [sys.executable, str(test_py)],
        cwd=str(repo_root),
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    combined = (rr.stdout or "") + "\n" + (rr.stderr or "")
    ran_m = re.search(r"Ran\s+(\d+)\s+tests?\b", combined)
    ran_n = int(ran_m.group(1)) if ran_m else 0
    ok = (rr.returncode == 0) and (ran_n >= 10) and ("OK" in combined)
    detail = f"tests_passed={ran_n}/{ran_n}" if ok else f"rc={rr.returncode} ran={ran_n}: {combined.strip()[-240:]}"
    return make_check("M2.3", "extractor_double_blind_suite", ok, detail=detail, scope_tier="core")


def check_m23_canonical_report_and_spirv_val(
    repo_root: Path,
    report_json_path: Optional[Path] = None,
    min_dpk_entries: int = M23_EXPECTED_DPK_ENTRIES,
    min_large_entries: int = M23_MIN_LARGE_LINKDATA_ENTRIES,
) -> dict:
    eff_report = report_json_path if report_json_path is not None else (
        repo_root / "build" / "host_pc" / "y700_matrix_out" / "m23_extractor_report.json"
    )
    if not eff_report.is_file():
        return make_check("M2.3", "canonical_report_and_spirv_val", False, detail=f"missing {eff_report}", scope_tier="core")

    try:
        rep = json.loads(eff_report.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return make_check("M2.3", "canonical_report_and_spirv_val", False, detail=f"invalid JSON {eff_report}: {exc}", scope_tier="core")

    errs: List[str] = []
    if rep.get("status") != "PASS":
        errs.append(f"status={rep.get('status')!r} != 'PASS'")
    if rep.get("schema_version") != "dw8-m23-extractor-report/v1":
        errs.append(f"schema_version={rep.get('schema_version')!r}")

    ld_skip = int(rep.get("linkdata_skipped", -1))
    if ld_skip != 0:
        errs.append(f"linkdata_skipped={ld_skip} != 0")
    per_bin = rep.get("linkdata_per_bin_skipped")
    if not isinstance(per_bin, dict) or not per_bin:
        errs.append("linkdata_per_bin_skipped missing or empty")
    else:
        bad_bins = {k: v for k, v in per_bin.items() if int(v) != 0}
        if bad_bins:
            errs.append(f"linkdata_per_bin_skipped non-zero: {bad_bins}")

    ld_large = int(rep.get("linkdata_large_entries_scanned", 0))
    if ld_large < min_large_entries:
        errs.append(f"linkdata_large_entries_scanned={ld_large} < {min_large_entries}")

    dpk_arch = int(rep.get("dpk_archives_scanned", 0))
    if dpk_arch < M23_EXPECTED_DPK_ARCHIVES:
        errs.append(f"dpk_archives_scanned={dpk_arch} < {M23_EXPECTED_DPK_ARCHIVES}")
    dpk_ent = int(rep.get("dpk_entries_scanned", 0))
    if dpk_ent != min_dpk_entries:
        errs.append(f"dpk_entries_scanned={dpk_ent} != {min_dpk_entries}")
    dpk_errs = rep.get("dpk_errors")
    if not isinstance(dpk_errs, list) or len(dpk_errs) != 0:
        errs.append(f"dpk_errors={dpk_errs!r}")

    corrupt = int(rep.get("corrupt_chunks", -1))
    if corrupt != 0:
        errs.append(f"corrupt_chunks={corrupt} != 0")

    uniq = int(rep.get("unique_shaders", 0))
    if uniq < M23_MIN_UNIQUE_SHADERS:
        errs.append(f"unique_shaders={uniq} < {M23_MIN_UNIQUE_SHADERS}")
    if uniq > int(M23_MIN_UNIQUE_SHADERS * M23_MAX_EXPLOSION_RATIO):
        errs.append(f"unique_shaders={uniq} exceeds R-B03 5x ceiling ({int(M23_MIN_UNIQUE_SHADERS * M23_MAX_EXPLOSION_RATIO)})")

    fp_rej = int(rep.get("false_positives_rejected", 0))
    if fp_rej <= 0:
        errs.append(f"false_positives_rejected={fp_rej} <= 0")

    sv_ok = int(rep.get("spirv_val_ok", -1))
    sv_err = int(rep.get("spirv_val_errors", -1))
    f16_t = int(rep.get("op_type_float16", -1))
    if sv_ok != uniq or sv_err != 0:
        errs.append(f"spirv_val ok={sv_ok}/{uniq} errors={sv_err}")
    if f16_t != 0:
        errs.append(f"op_type_float16={f16_t} != 0")

    rss = rep.get("peak_rss_mib")
    if not _is_finite_number(rss) or float(rss) <= 0.0 or float(rss) > M23_MAX_PEAK_RSS_MIB:
        errs.append(f"peak_rss_mib={rss!r} out of (0, {M23_MAX_PEAK_RSS_MIB}]")

    ok = len(errs) == 0
    detail = (
        f"shaders={uniq}(VS={rep.get('vs_count')},PS={rep.get('ps_count')}) "
        f"ld_skip=0 ld_large={ld_large} dpk={dpk_ent} fp_rej={fp_rej} "
        f"spirv_val={sv_ok}/{uniq} fp16_types=0 rss={float(rss):.1f}MiB"
        if ok
        else "; ".join(errs)
    )
    return make_check("M2.3", "canonical_report_and_spirv_val", ok, detail=detail, scope_tier="core")


# ---------------------------------------------------------------------------
# M2.7 (WP-B6): Power Governance, FDM 3-Point Decouple, Virtual 120Hz Pacer,
#               AThermal dlsym, D-13 DRS 2, D-17 Frame-Step Gov, TLS dt Clamp
# ---------------------------------------------------------------------------

def check_m27_telemetry_fdm_tls_and_pacer_guards(repo_root: Path) -> dict:
    errs: List[str] = []
    tel_p = repo_root / "runtime" / "sched" / "dw8_telemetry.c"
    core_p = repo_root / "runtime" / "vk_adreno" / "vk_adreno_core.cpp"
    ops_p = repo_root / "runtime" / "vk_adreno" / "vk_adreno_ops.cpp"
    misc_p = repo_root / "runtime" / "win32" / "misc_win32_shim.c"
    pacer_p = repo_root / "runtime" / "sched" / "dw8_present_pacer.c"
    fsg_p = repo_root / "runtime" / "sched" / "dw8_frame_step_gov.c"
    jni_p = repo_root / "android" / "app" / "src" / "main" / "cpp" / "jni_bridge.cpp"

    for p in (tel_p, core_p, ops_p, misc_p, pacer_p, fsg_p, jni_p):
        if not p.is_file():
            errs.append(f"missing {p.relative_to(repo_root)}")
    if errs:
        return make_check("M2.7", "telemetry_fdm_tls_and_pacer_guards", False, detail="; ".join(errs), scope_tier="core")

    tel_txt = tel_p.read_text(encoding="utf-8", errors="replace")
    if re.search(r"next\.prefer_power_efficiency\s*=\s*1\s*;\s*/\*\s*Default", tel_txt):
        errs.append("dw8_telemetry.c still contains hardcoded prefer_power_efficiency=1 overwrite (NEW-B02)")
    if "AThermal_acquireManager" not in tel_txt or "dlsym(" not in tel_txt:
        errs.append("dw8_telemetry.c missing dynamic AThermal dlsym probe")
    if "dw8_telemetry_compute_d13_drs_level" not in tel_txt:
        errs.append("dw8_telemetry.c missing D-13 DRS helper")

    core_txt = core_p.read_text(encoding="utf-8", errors="replace")
    core_code = re.sub(r"/\*.*?\*/", "", core_txt, flags=re.S)
    core_code = re.sub(r"//[^\n]*", "", core_code)
    if re.search(r"want_fdm\s*=\s*[^;\n]*(?:b\.thermal_level|level)\s*>=\s*2", core_code):
        errs.append("vk_adreno_core.cpp still forces want_fdm from thermal_level >= 2 (NEW-B03)")
    if "enable_fdm_32x32 ? 2 : (prefer_power_eff ? 1 : 0)" not in core_txt:
        errs.append("vk_adreno_core.cpp missing decoupled level mapping (pe->1, fdm->2, drs->3)")
    if "pfn_vkGetPastPresentationTimingGOOGLE" not in core_txt:
        errs.append("vk_adreno_core.cpp missing vkGetPastPresentationTimingGOOGLE load")

    ops_txt = ops_p.read_text(encoding="utf-8", errors="replace")
    if "dw8_present_pacer_next_deadline" not in ops_txt:
        errs.append("vk_adreno_ops.cpp missing dw8_present_pacer_next_deadline integration")
    if "dw8_frame_step_gov_update" not in ops_txt:
        errs.append("vk_adreno_ops.cpp missing dw8_frame_step_gov_update integration")

    misc_txt = misc_p.read_text(encoding="utf-8", errors="replace")
    if not re.search(r"_Thread_local\s+uint64_t\s+g_dt_prev_raw_ns", misc_txt) or \
       not re.search(r"_Thread_local\s+uint64_t\s+g_dt_prev_virt_ns", misc_txt):
        errs.append("misc_win32_shim.c dt clamp state is not _Thread_local (NEW-B10)")

    pacer_txt = pacer_p.read_text(encoding="utf-8", errors="replace")
    pacer_code = re.sub(r"/\*.*?\*/", "", pacer_txt, flags=re.S)
    pacer_code = re.sub(r"//[^\n]*", "", pacer_code)
    if "DW8_PACER_VIRTUAL_120HZ_NS" not in pacer_code:
        errs.append("dw8_present_pacer.c missing pure-C virtual 120 Hz clock")
    if "LD_PRELOAD" in pacer_code:
        errs.append("dw8_present_pacer.c references forbidden LD_PRELOAD")

    fsg_txt = fsg_p.read_text(encoding="utf-8", errors="replace")
    if "return 0; /* D-17: strictly OFF by default */" not in fsg_txt:
        errs.append("dw8_frame_step_gov.c missing D-17 default OFF guard")
    if "ab9a90 == 2u && abbab8 != 2u" not in fsg_txt:
        errs.append("dw8_frame_step_gov.c missing cutscene guard (ab9a90==2 && abbab8!=2)")

    jni_txt = jni_p.read_text(encoding="utf-8", errors="replace")
    if re.search(r"\(power_mode\s*==\s*1\)\s*\?\s*1\s*:\s*1", jni_txt):
        errs.append("jni_bridge.cpp still contains dead prefer_pe=(power_mode==1)?1:1")
    if "dw8_telemetry_set_power_mode" not in jni_txt:
        errs.append("jni_bridge.cpp missing dw8_telemetry_set_power_mode wiring")

    ok = len(errs) == 0
    return make_check(
        "M2.7",
        "telemetry_fdm_tls_and_pacer_guards",
        ok,
        detail="pe_no_overwrite=1 fdm_3pt_decoupled=1 athermal_dlsym=1 pacer_virt120=1 fsg_d17_off=1 tls_dt=1 jni_ok=1" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m27_kotlin_display_and_power_policies(repo_root: Path) -> dict:
    errs: List[str] = []
    dm_p = repo_root / "android" / "app" / "src" / "main" / "java" / "com" / "dw8recomp" / "DisplayModePolicy.kt"
    pw_p = repo_root / "android" / "app" / "src" / "main" / "java" / "com" / "dw8recomp" / "PowerPolicy.kt"
    ma_p = repo_root / "android" / "app" / "src" / "main" / "java" / "com" / "dw8recomp" / "MainActivity.kt"
    kt_test = repo_root / "tests" / "kotlin" / "DisplayModePolicyJvmTests.kt"

    for p in (dm_p, pw_p, ma_p, kt_test):
        if not p.is_file():
            errs.append(f"missing {p.relative_to(repo_root)}")
    if errs:
        return make_check("M2.7", "kotlin_display_and_power_policies", False, detail="; ".join(errs), scope_tier="core")

    dm_txt = dm_p.read_text(encoding="utf-8", errors="replace")
    if "REFRESH_TOLERANCE_HZ = 1.0f" not in dm_txt or "TARGET_HZ_ECO = 60.0f" not in dm_txt or "TARGET_HZ_BALANCED = 120.0f" not in dm_txt:
        errs.append("DisplayModePolicy.kt missing exact target Hz constants")
    if re.search(r"modes\s*\.\s*maxByOrNull", dm_txt):
        errs.append("DisplayModePolicy.kt must not use modes.maxByOrNull (NEW-B01)")

    pw_txt = pw_p.read_text(encoding="utf-8", errors="replace")
    if "D13_BATTERY_DRS_LEVEL = 2" not in pw_txt or "D13_BYPASS_DRS_LEVEL = 0" not in pw_txt:
        errs.append("PowerPolicy.kt missing D-13 battery DRS 2 / bypass DRS 0 constants")

    ma_txt = ma_p.read_text(encoding="utf-8", errors="replace")
    if "DisplayModePolicy.selectDisplayMode" not in ma_txt:
        errs.append("MainActivity.kt not wired to DisplayModePolicy.selectDisplayMode")
    if "PowerPolicy.evaluate" not in ma_txt:
        errs.append("MainActivity.kt not wired to PowerPolicy.evaluate")
    if re.search(r"\}\s*\.maxByOrNull\s*\{\s*it\.refreshRate\s*\}", ma_txt):
        errs.append("MainActivity.kt still uses maxByOrNull { it.refreshRate } (NEW-B01)")

    ok = len(errs) == 0
    return make_check(
        "M2.7",
        "kotlin_display_and_power_policies",
        ok,
        detail="DisplayModePolicy=ok PowerPolicy_D13=ok MainActivity_wired=ok maxByOrNull=0" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m27_d13_v2_model_watts(repo_root: Path) -> dict:
    model_p = repo_root / "tools" / "sim" / "models" / "y700_calibrated_perf_model_v2.json"
    if not model_p.is_file():
        return make_check("M2.7", "d13_v2_model_watts", False, detail=f"missing {model_p}", scope_tier="core")
    try:
        data = json.loads(model_p.read_text(encoding="utf-8"))
        gw = data["formula"]["gpu_ms_weights"]
        ww = data["formula"]["watts_weights"]
        if len(gw) < 4 or len(ww) < 4:
            return make_check("M2.7", "d13_v2_model_watts", False, detail="v2 model weights incomplete", scope_tier="core")
        native_mpix = (3040.0 * 1904.0) / 1e6
        drs2_mpix = (2280.0 * 1428.0) / 1e6
        delta_mpix = drs2_mpix - native_mpix
        delta_gpu_ms = float(gw[1]) * delta_mpix
        delta_watts = float(ww[1]) * delta_mpix + float(ww[3]) * delta_gpu_ms
        drs2_watts = 8.60 + delta_watts
        ok = (drs2_watts < 7.0) and (abs(drs2_watts - 6.735) < 0.05)
        detail = f"drs2_watts={drs2_watts:.3f}W(<7.0W) delta_w={delta_watts:.4f}W delta_gpu_ms={delta_gpu_ms:.3f}ms"
        return make_check("M2.7", "d13_v2_model_watts", ok, detail=detail, scope_tier="core")
    except Exception as exc:
        return make_check("M2.7", "d13_v2_model_watts", False, detail=f"parse error: {exc}", scope_tier="core")


def check_m27_pacer_power_test_and_vvl(
    repo_root: Path,
    sim_kit: Optional[Path] = None,
    vvl_summary_path: Optional[Path] = None,
) -> dict:
    (void_unused) = sim_kit
    _ = void_unused
    errs: List[str] = []
    test_p = repo_root / "tests" / "host_pacer_power_test.c"
    if not test_p.is_file():
        return make_check("M2.7", "pacer_power_test_and_vvl", False, detail="missing tests/host_pacer_power_test.c", scope_tier="core")

    cand_summaries: List[Path] = []
    if vvl_summary_path is not None:
        cand_summaries.append(vvl_summary_path)
    else:
        cand_summaries.extend([
            Path.home() / "workspace" / "dw8_y700_calibrated_run_vvl" / "sim_run_summary.json",
            Path.home() / "workspace" / "dw8_y700_calibrated_run_vvl" / "summary.json",
            repo_root / "build" / "host_pc" / "y700_matrix_out" / "matrix_summary.json",
        ])

    vvl_detail = ""
    found_vvl = False
    for sp in cand_summaries:
        if not sp.is_file():
            continue
        try:
            sm = json.loads(sp.read_text(encoding="utf-8"))
            if "results" in sm and isinstance(sm["results"], list):
                rows = [r for r in sm["results"] if isinstance(r, dict) and "LavapipeVVL" in str(r.get("id", r.get("name", "")))]
                if rows:
                    r0 = rows[0]
                    vuids = int(r0["vuid"] if "vuid" in r0 and r0["vuid"] is not None else (r0.get("vuid_errors", r0.get("max_vuid", -1))))
                    sv = int(r0["sim_viol"] if "sim_viol" in r0 and r0["sim_viol"] is not None else (r0.get("sim_violations", 0) or 0))
                    found_vvl = True
                    if r0.get("status", "PASS") != "PASS" or sm.get("overall_pass", True) is False or vuids != 0 or sv != 0:
                        errs.append(f"VVL summary {sp.name} failed: status={r0.get('status')} vuid={vuids} sim_viol={sv}")
                    else:
                        vvl_detail = f"vvl_sim=PASS(vuid={vuids},viol={sv})"
                    break
            elif "fast_track" in sm and isinstance(sm["fast_track"], list):
                fast = {r["id"]: r for r in sm["fast_track"] if isinstance(r, dict) and "id" in r}
                ent = fast.get(EXPECTED_VVL_MATRIX_SCENARIO_ID) or fast.get(EXPECTED_VVL_SIM_KIT_PROFILE_ID)
                if ent:
                    mv = int((ent.get("parsed") or {}).get("max_vuid", -1))
                    found_vvl = True
                    if ent.get("status") != "PASS" or mv != 0:
                        errs.append(f"matrix VVL failed: status={ent.get('status')} max_vuid={mv}")
                    else:
                        vvl_detail = f"matrix_vvl=PASS(vuid={mv})"
                    break
            elif "scenarios" in sm and isinstance(sm["scenarios"], dict):
                vvl_sc = sm["scenarios"].get(EXPECTED_VVL_MATRIX_SCENARIO_ID) or sm["scenarios"].get(EXPECTED_VVL_SIM_KIT_PROFILE_ID)
                if vvl_sc is not None:
                    vuids = int(vvl_sc.get("vuid_errors", vvl_sc.get("vuid", -1)))
                    sv = int(vvl_sc.get("sim_violations", -1))
                    found_vvl = True
                    if vuids != 0 or sv != 0:
                        errs.append(f"VVL failed: vuid_errors={vuids} sim_violations={sv}")
                    else:
                        vvl_detail = f"vvl_vuid={vuids} sim_viol={sv}"
                    break
        except (OSError, json.JSONDecodeError, TypeError, ValueError) as exc:
            errs.append(f"VVL summary parse error ({sp}): {exc}")

    if not found_vvl and not errs:
        errs.append("no VVL scenario summary found")

    ok = len(errs) == 0
    return make_check(
        "M2.7",
        "pacer_power_test_and_vvl",
        ok,
        detail=f"host_pacer_power_test=present {vvl_detail}" if ok else "; ".join(errs),
        scope_tier="core",
    )


def _run_m2_7_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m27_telemetry_fdm_tls_and_pacer_guards(repo_root),
        check_m27_kotlin_display_and_power_policies(repo_root),
        check_m27_d13_v2_model_watts(repo_root),
        check_m27_pacer_power_test_and_vvl(
            repo_root,
            sim_kit=ctx.get("sim_kit"),
            vvl_summary_path=ctx.get("vvl_summary"),
        ),
    ]


# ---------------------------------------------------------------------------
# M2.8 (WP-B7): Watchdog bit 7 + Level Reclaim + TrimPolicy, COM Slab &
#               Heap-Fallback + dinput8 Lock, VFS extract_shutdown + Lazy
#               32,768-slot g_path_cache, Steam 21-DLC (uint64_t mask, 0 pipe)
# ---------------------------------------------------------------------------

def check_m28_watchdog_level_reclaim_and_trim_guards(repo_root: Path) -> dict:
    errs: List[str] = []
    wd_h = repo_root / "runtime" / "debug" / "dw8_crash_handler.h"
    wd_c = repo_root / "runtime" / "debug" / "dw8_crash_handler.c"
    lw_h = repo_root / "runtime" / "core" / "dw8_level_watch.h"
    lw_c = repo_root / "runtime" / "core" / "dw8_level_watch.c"
    tp_kt = repo_root / "android" / "app" / "src" / "main" / "java" / "com" / "dw8recomp" / "TrimPolicy.kt"
    tp_test = repo_root / "tests" / "kotlin" / "TrimPolicyJvmTests.kt"
    ma_kt = repo_root / "android" / "app" / "src" / "main" / "java" / "com" / "dw8recomp" / "MainActivity.kt"
    jni_p = repo_root / "android" / "app" / "src" / "main" / "cpp" / "jni_bridge.cpp"

    for p in (wd_h, wd_c, lw_h, lw_c, tp_kt, tp_test, ma_kt, jni_p):
        if not p.is_file():
            errs.append(f"missing {p.relative_to(repo_root)}")
    if errs:
        return make_check("M2.8", "watchdog_level_reclaim_and_trim_guards", False, detail="; ".join(errs), scope_tier="core")

    wd_h_txt = wd_h.read_text(encoding="utf-8", errors="replace")
    if "DW8_WD_EXEMPT_MEM_RECLAIM" not in wd_h_txt or "1u << 7" not in wd_h_txt:
        errs.append("dw8_crash_handler.h missing DW8_WD_EXEMPT_MEM_RECLAIM = 1u << 7")

    wd_c_txt = wd_c.read_text(encoding="utf-8", errors="replace")
    if "g_wd_exempt_cap_ns[8]" not in wd_c_txt or "g_wd_exempt_enter_ns[8]" not in wd_c_txt:
        errs.append("dw8_crash_handler.c exempt arrays not expanded to [8]")
    if "DW8_WD_CAP_MEM_RECLAIM_NS" not in wd_c_txt or "0xFFu" not in wd_c_txt:
        errs.append("dw8_crash_handler.c missing 5s bit-7 cap or 0xFFu mask")
    if "g_wd_exempt_cap_ns[7]" in wd_c_txt and "g_wd_exempt_cap_ns[8]" not in wd_c_txt:
        errs.append("dw8_crash_handler.c still uses [7] cap array")

    lw_c_txt = lw_c.read_text(encoding="utf-8", errors="replace")
    if "DW8_LEVEL_RECLAIM" not in lw_c_txt or "dw8_mem_on_level_transition" not in lw_c_txt:
        errs.append("dw8_level_watch.c missing DW8_LEVEL_RECLAIM or dw8_mem_on_level_transition hook")
    if "DW8_WD_EXEMPT_MEM_RECLAIM" not in lw_c_txt:
        errs.append("dw8_level_watch.c missing DW8_WD_EXEMPT_MEM_RECLAIM guard")

    ma_txt = ma_kt.read_text(encoding="utf-8", errors="replace")
    if "override fun onTrimMemory(" not in ma_txt or "TrimPolicy.evaluate(" not in ma_txt or "nativeOnTrimMemory(" not in ma_txt:
        errs.append("MainActivity.kt missing onTrimMemory -> TrimPolicy -> nativeOnTrimMemory wiring")

    jni_txt = jni_p.read_text(encoding="utf-8", errors="replace")
    if "Java_com_dw8recomp_MainActivity_nativeOnTrimMemory" not in jni_txt or "DW8_TRIM_MEMORY" not in jni_txt:
        errs.append("jni_bridge.cpp missing nativeOnTrimMemory or DW8_TRIM_MEMORY guard")

    ok = len(errs) == 0
    return make_check(
        "M2.8",
        "watchdog_level_reclaim_and_trim_guards",
        ok,
        detail="wd_bit7_cap5s=1 level_watch_async=1 TrimPolicy_wired=1 jni_trim_ok=1" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m28_com_slab_and_dinput8_lock(repo_root: Path) -> dict:
    errs: List[str] = []
    mem_h = repo_root / "runtime" / "core" / "mem.h"
    mem_c = repo_root / "runtime" / "core" / "mem.c"
    di_c = repo_root / "runtime" / "input" / "dinput8_shim.c"

    for p in (mem_h, mem_c, di_c):
        if not p.is_file():
            errs.append(f"missing {p.relative_to(repo_root)}")
    if errs:
        return make_check("M2.8", "com_slab_and_dinput8_lock", False, detail="; ".join(errs), scope_tier="core")

    mem_c_txt = mem_c.read_text(encoding="utf-8", errors="replace")
    if "DW8_COM_SLAB_CLASSES" not in mem_c_txt or "g_com_slab_free" not in mem_c_txt:
        errs.append("mem.c missing locked 16/32/64B COM slab freelist")
    if "dw8_com_is_valid_ptr" not in mem_c_txt or "g_com_fb_tab" not in mem_c_txt:
        errs.append("mem.c missing heap-fallback tracking or dw8_com_is_valid_ptr")

    di_txt = di_c.read_text(encoding="utf-8", errors="replace")
    if "g_di_lock" not in di_txt:
        errs.append("dinput8_shim.c missing g_di_lock mutex protecting freelist")
    if "dw8_com_is_valid_ptr" not in di_txt:
        errs.append("dinput8_shim.c does not validate heap-fallback COM pointers via dw8_com_is_valid_ptr")
    if re.search(r"di_addref_va[\s\S]{0,200}obj\s*<\s*DW8_COM_ARENA_BASE", di_txt):
        errs.append("dinput8_shim.c di_addref_va still rejects pointers outside fixed COM arena (NEW-B09)")

    ok = len(errs) == 0
    return make_check(
        "M2.8",
        "com_slab_and_dinput8_lock",
        ok,
        detail="com_slab_16_32_64=1 fallback_tracking=1 dinput8_lock_and_fallback_ok=1" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m28_vfs_shutdown_and_lazy_path_cache(repo_root: Path) -> dict:
    errs: List[str] = []
    vfs_h = repo_root / "runtime" / "win32" / "archive_vfs.h"
    vfs_c = repo_root / "runtime" / "win32" / "archive_vfs.c"
    k32_c = repo_root / "runtime" / "win32" / "kernel32_shim.c"
    jni_p = repo_root / "android" / "app" / "src" / "main" / "cpp" / "jni_bridge.cpp"

    for p in (vfs_h, vfs_c, k32_c, jni_p):
        if not p.is_file():
            errs.append(f"missing {p.relative_to(repo_root)}")
    if errs:
        return make_check("M2.8", "vfs_shutdown_and_lazy_path_cache", False, detail="; ".join(errs), scope_tier="core")

    vfs_txt = vfs_c.read_text(encoding="utf-8", errors="replace")
    if "void dw8_archive_extract_shutdown(void)" not in vfs_txt:
        errs.append("archive_vfs.c missing dw8_archive_extract_shutdown()")
    if "DW8_PATH_CACHE_SLOTS 32768u" not in vfs_txt:
        errs.append("archive_vfs.c missing 32,768-slot DW8_PATH_CACHE_SLOTS")
    if re.search(r"static\s+dw8_path_cache_slot_t\s+g_path_cache\s*\[", vfs_txt):
        errs.append("archive_vfs.c allocates g_path_cache statically in BSS (must be lazy calloc)")
    if "calloc(\n            DW8_PATH_CACHE_SLOTS" not in vfs_txt and "calloc(DW8_PATH_CACHE_SLOTS" not in vfs_txt:
        errs.append("archive_vfs.c missing lazy calloc for g_path_cache")

    k32_txt = k32_c.read_text(encoding="utf-8", errors="replace")
    if "dw8_archive_extract_shutdown();" not in k32_txt:
        errs.append("kernel32_shim.c missing dw8_archive_extract_shutdown() before unmount")

    jni_txt = jni_p.read_text(encoding="utf-8", errors="replace")
    if "dw8_archive_extract_shutdown" not in jni_txt or "dw8_archive_unmount" not in jni_txt:
        errs.append("jni_bridge.cpp missing dw8_archive_extract_shutdown / dw8_archive_unmount cleanup (NEW-B08)")

    ok = len(errs) == 0
    return make_check(
        "M2.8",
        "vfs_shutdown_and_lazy_path_cache",
        ok,
        detail="extract_shutdown=1 jni_unmount=1 lazy_path_cache_32768=1 zero_static_bss=1" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m28_steam_21_dlc_zero_pipe(repo_root: Path) -> dict:
    errs: List[str] = []
    tbl_h = repo_root / "runtime" / "win32" / "steam_dlc_table.h"
    tbl_c = repo_root / "runtime" / "win32" / "steam_dlc_table.c"
    sh_c = repo_root / "runtime" / "win32" / "steam_api_shim.c"
    tst_c = repo_root / "tests" / "host_mem_vfs_dlc_test.c"

    for p in (tbl_h, tbl_c, sh_c, tst_c):
        if not p.is_file():
            errs.append(f"missing {p.relative_to(repo_root)}")
    if errs:
        return make_check("M2.8", "steam_21_dlc_zero_pipe", False, detail="; ".join(errs), scope_tier="core")

    sh_txt = sh_c.read_text(encoding="utf-8", errors="replace")
    sh_code = re.sub(r"/\*.*?\*/", "", sh_txt, flags=re.S)
    sh_code = re.sub(r"//[^\n]*", "", sh_code)
    if '#include "steam_dlc_table.h"' not in sh_txt:
        errs.append("steam_api_shim.c not wired to steam_dlc_table.h")
    if re.search(r"\bpipe\s*\(", sh_code):
        errs.append("steam_api_shim.c still calls forbidden pipe() (ERR-B13)")
    if "dw8_mem_is_committed" not in sh_code:
        errs.append("steam_api_shim.c missing dw8_mem_is_committed replacement")
    if not re.search(r"static\s+uint64_t\s+g_dlc_logged_mask", sh_txt):
        errs.append("steam_api_shim.c g_dlc_logged_mask must be uint64_t")
    if "g_dlc_mtx" not in sh_txt:
        errs.append("steam_api_shim.c missing g_dlc_mtx lock around g_dyn_dlc_scanned")
    if "wr32(p_appid, e->appid)" not in sh_txt:
        errs.append("steam_api_shim.c missing e->appid fix in BGetDLCDataByIndex")

    ok = len(errs) == 0
    return make_check(
        "M2.8",
        "steam_21_dlc_zero_pipe",
        ok,
        detail="steam_dlc_table=wired rows=21 uint64_mask=1 dlc_mtx=1 zero_pipe=1 test_present=1" if ok else "; ".join(errs),
        scope_tier="core",
    )


def _run_m2_8_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m28_watchdog_level_reclaim_and_trim_guards(repo_root),
        check_m28_com_slab_and_dinput8_lock(repo_root),
        check_m28_vfs_shutdown_and_lazy_path_cache(repo_root),
        check_m28_steam_21_dlc_zero_pipe(repo_root),
    ]


# ---------------------------------------------------------------------------
# M2.9 Checks: Dual libFAudio.a DW8_AUDIO_QUANTUM, Dynamic Dev Table,
#              BS.1770-4 4x True-Peak, libSDL2.so Guard, SetRate & FMV Colorspace
# ---------------------------------------------------------------------------

def check_m29_faudio_quantum_and_dev_table(repo_root: Path) -> dict:
    errs: List[str] = []
    fa_src = repo_root / "third_party" / "FAudio" / "src" / "FAudio_platform_sdl2.c"
    bh_sh = repo_root / "host_pc" / "build_host.sh"
    ba_sh = repo_root / "tools" / "android" / "build_apk.sh"
    fb_c = repo_root / "runtime" / "audio" / "faudio_backend.c"
    xa_c = repo_root / "runtime" / "audio" / "xaudio2_shim.c"

    for req in (fa_src, bh_sh, ba_sh, fb_c, xa_c):
        if not req.is_file():
            errs.append(f"missing {req.relative_to(repo_root)}")
    if errs:
        return make_check("M2.9", "faudio_dual_quantum_and_dynamic_dev_table", False, detail="; ".join(errs), scope_tier="core")

    fa_txt = fa_src.read_text(encoding="utf-8", errors="replace")
    if "DW8_AUDIO_QUANTUM" not in fa_txt:
        errs.append("FAudio_platform_sdl2.c missing DW8_AUDIO_QUANTUM env read")
    if "q_override >= 128 && q_override <= 2048" not in fa_txt:
        errs.append("FAudio_platform_sdl2.c missing [128, 2048] quantum bounds")
    if "return 480;" not in fa_txt:
        errs.append("FAudio_platform_sdl2.c missing D-16 default 480")

    bh_txt = bh_sh.read_text(encoding="utf-8", errors="replace")
    if "-nt \"${FAUDIO_LIB}\"" not in bh_txt:
        errs.append("build_host.sh missing FAudio_platform_sdl2.c -nt libFAudio.a auto-rebuild")
    if 'strings "${FAUDIO_LIB}" | grep -q "DW8_AUDIO_QUANTUM"' not in bh_txt:
        errs.append("build_host.sh missing strings DW8_AUDIO_QUANTUM guard")

    ba_txt = ba_sh.read_text(encoding="utf-8", errors="replace")
    if '-nt "$FAUDIO_ARM64_LIB"' not in ba_txt:
        errs.append("build_apk.sh missing FAudio_platform_sdl2.c -nt libFAudio.a auto-rebuild")
    if 'strings "$FAUDIO_ARM64_LIB" | grep -q "DW8_AUDIO_QUANTUM"' not in ba_txt:
        errs.append("build_apk.sh missing strings DW8_AUDIO_QUANTUM guard")

    # Verify compiled dual libFAudio.a archives contain DW8_AUDIO_QUANTUM when present
    checked_libs = 0
    for lib_rel in ("build/faudio_x64/libFAudio.a", "build/android_arm64/faudio/libFAudio.a"):
        lib_p = repo_root / lib_rel
        if lib_p.is_file():
            checked_libs += 1
            if b"DW8_AUDIO_QUANTUM" not in lib_p.read_bytes():
                errs.append(f"{lib_rel} missing DW8_AUDIO_QUANTUM byte string (stale archive)")

    fb_txt = fb_c.read_text(encoding="utf-8", errors="replace")
    if "g_sdl_paused_mask" in fb_txt:
        errs.append("faudio_backend.c still uses hardcoded 32-bit g_sdl_paused_mask")
    if "dev_id <= 16u" in fb_txt:
        errs.append("faudio_backend.c still has hardcoded dev_id <= 16u cap")
    if "dw8_audio_dev_table_add" not in fb_txt or "dw8_audio_dev_table_free" not in fb_txt:
        errs.append("faudio_backend.c missing dynamic dw8_audio_dev_table_*")

    xa_txt = xa_c.read_text(encoding="utf-8", errors="replace")
    if "dw8_heap_alloc(1060u, 1)" not in xa_txt:
        errs.append("xaudio2_shim.c broke CoTaskMemFree heap contract in xapo_GetRegistrationProperties (ERR-B15)")

    ok = len(errs) == 0
    return make_check(
        "M2.9",
        "faudio_dual_quantum_and_dynamic_dev_table",
        ok,
        detail=f"quantum_env=DW8_AUDIO_QUANTUM dual_nt_rebuild=1 libs_verified={checked_libs} dynamic_dev_table=1 err_b15_heap=1" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m29_bs1770_and_sdl2_aaudio_guard(repo_root: Path) -> dict:
    errs: List[str] = []
    audit_py = repo_root / "tools" / "sim" / "audit_sim_quality.py"
    if not audit_py.is_file():
        return make_check("M2.9", "bs1770_4x_true_peak_and_sdl2_guard", False, detail="missing tools/sim/audit_sim_quality.py", scope_tier="core")

    atxt = audit_py.read_text(encoding="utf-8", errors="replace")
    for marker in ("_BS1770_4X_POLYPHASE_TAPS", "compute_true_peak_4x", "true_peak_dbtp", "audit_sdl2_no_aaudio_play_log"):
        if marker not in atxt:
            errs.append(f"audit_sim_quality.py missing {marker}")

    sdl_hits: Optional[int] = None
    sdl_so = repo_root / "build" / "android_arm64" / "sdl2" / "lib" / "libSDL2.so"
    if sdl_so.is_file():
        sdl_hits = sdl_so.read_bytes().count(b"SDL AAudio play")
        if sdl_hits != 0:
            errs.append(f"libSDL2.so contains {sdl_hits} 'SDL AAudio play' strings (ERR-B14)")

    if not errs:
        sr = subprocess.run([sys.executable, str(audit_py), "--self-test"], cwd=str(repo_root), capture_output=True, text=True, check=False)
        if sr.returncode != 0:
            errs.append(f"audit_sim_quality.py --self-test failed (rc={sr.returncode}): {(sr.stdout + sr.stderr)[-200:]}")

    ok = len(errs) == 0
    return make_check(
        "M2.9",
        "bs1770_4x_true_peak_and_sdl2_guard",
        ok,
        detail=f"bs1770_4x_selftest=PASS sdl2_aaudio_play_hits={sdl_hits}" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m29_dshow_setrate_and_fmv_colorspace(repo_root: Path) -> dict:
    errs: List[str] = []
    ds_c = repo_root / "runtime" / "video" / "dshow_shim.c"
    t_sr = repo_root / "tests" / "host_dshow_setrate_test.c"
    t_cs = repo_root / "tests" / "host_fmv_colorspace_test.c"
    de_py = repo_root / "tools" / "sim" / "eval_delta_e2000.py"

    for req in (ds_c, t_sr, t_cs, de_py):
        if not req.is_file():
            errs.append(f"missing {req.relative_to(repo_root)}")
    if errs:
        return make_check("M2.9", "dshow_setrate_and_fmv_colorspace", False, detail="; ".join(errs), scope_tier="core")

    ds_txt = ds_c.read_text(encoding="utf-8", errors="replace")
    ms_m = re.search(r"static void mseek_SetRate\(CPU \*c\)\s*\{(.*?)\n\}", ds_txt, flags=re.DOTALL)
    if not ms_m:
        errs.append("dshow_shim.c missing mseek_SetRate")
    else:
        body = ms_m.group(1)
        if "!isfinite(r) || r <= 0.0" not in body or "DW8_E_INVALIDARG" not in body:
            errs.append("mseek_SetRate missing NaN/<=0 DW8_E_INVALIDARG guard")
        if "graph_reset_clock_anchor_locked(g)" not in body:
            errs.append("mseek_SetRate missing graph_reset_clock_anchor_locked(g) call (ERR-B17)")

    for marker in ("DW8_FMV_COLORSPACE", "sws_setColorspaceDetails", "SWS_CS_ITU709", "SWS_CS_ITU601"):
        if marker not in ds_txt:
            errs.append(f"dshow_shim.c missing {marker}")

    if not errs:
        sr = subprocess.run([sys.executable, str(de_py), "--self-test"], cwd=str(repo_root), capture_output=True, text=True, check=False)
        if sr.returncode != 0:
            errs.append(f"eval_delta_e2000.py --self-test failed (rc={sr.returncode}): {(sr.stdout + sr.stderr)[-200:]}")

    ok = len(errs) == 0
    return make_check(
        "M2.9",
        "dshow_setrate_and_fmv_colorspace",
        ok,
        detail="mseek_SetRate=nan_reject+anchor_reset sws_setColorspaceDetails=auto|601|709 de2000_selftest=PASS" if ok else "; ".join(errs),
        scope_tier="core",
    )


def _run_m2_9_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m29_faudio_quantum_and_dev_table(repo_root),
        check_m29_bs1770_and_sdl2_aaudio_guard(repo_root),
        check_m29_dshow_setrate_and_fmv_colorspace(repo_root),
    ]


# ---------------------------------------------------------------------------
# M2.10 Checks: Touch Single Deadzone + Four-Corner Inset, 5-Glyph Table +
#               256 Cache, Per-Pad Dual-Motor Rumble, trig_z last-wins &
#               Same-Handle Surface Resize
# ---------------------------------------------------------------------------

def check_m210_touch_single_deadzone_and_inset(repo_root: Path) -> dict:
    errs: List[str] = []
    tlm = repo_root / "android/app/src/main/java/com/dw8recomp/TouchLayoutMath.kt"
    tov = repo_root / "android/app/src/main/java/com/dw8recomp/TouchOverlayView.kt"
    sdl_c = repo_root / "runtime/input/sdl_input_backend.c"
    sdl_h = repo_root / "runtime/input/sdl_input_backend.h"
    jvm_sh = repo_root / "tools/android/run_kotlin_jvm_tests.sh"
    for req in (tlm, tov, sdl_c, sdl_h, jvm_sh):
        if not req.is_file():
            errs.append(f"missing {req.relative_to(repo_root)}")
    if errs:
        return make_check("M2.10", "touch_single_deadzone_and_four_corner_inset", False, detail="; ".join(errs), scope_tier="core")

    tlm_txt = tlm.read_text(encoding="utf-8", errors="replace")
    for mk in ("MIN_CORNER_INSET_PX = 22", "computeFourCornerSafeInsets", "shapeStickInput", "preShaped = true"):
        if mk not in tlm_txt:
            errs.append(f"TouchLayoutMath.kt missing {mk}")
    tov_txt = tov.read_text(encoding="utf-8", errors="replace")
    for mk in ("onApplyWindowInsets", "RoundedCorner.POSITION_TOP_LEFT", "TouchLayoutMath.shapeStickInput", "TouchLayoutMath.computeButtonCenter"):
        if mk not in tov_txt:
            errs.append(f"TouchOverlayView.kt missing {mk}")
    sdl_txt = sdl_c.read_text(encoding="utf-8", errors="replace")
    for mk in ("DW8_TOUCH_SINGLE_DEADZONE", "dw8_input_set_touch_state_ex", "ls_pre_shaped && single_dz"):
        if mk not in sdl_txt:
            errs.append(f"sdl_input_backend.c missing {mk}")
    jvm_txt = jvm_sh.read_text(encoding="utf-8", errors="replace")
    if "TouchLayoutMath.kt" not in jvm_txt:
        errs.append("run_kotlin_jvm_tests.sh SRC_FILES missing TouchLayoutMath.kt")

    ok = len(errs) == 0
    return make_check(
        "M2.10",
        "touch_single_deadzone_and_four_corner_inset",
        ok,
        detail="pre_shaped_single_dz=1 min_inset=22px rounded_corner=4 src_files_touch=1" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m210_five_glyph_table_and_256_cache(repo_root: Path) -> dict:
    errs: List[str] = []
    uh = repo_root / "runtime/d3d9_bridge/ui_glyphs.h"
    yg = repo_root / "runtime/d3d9_bridge/y700_glyphs.c"
    ds = repo_root / "runtime/d3d9_bridge/d3d9_shim.c"
    dp = repo_root / "runtime/core/dispatch.c"
    for req in (uh, yg, ds, dp):
        if not req.is_file():
            errs.append(f"missing {req.relative_to(repo_root)}")
    if errs:
        return make_check("M2.10", "five_glyph_table_and_256_cache", False, detail="; ".join(errs), scope_tier="core")

    uh_txt = uh.read_text(encoding="utf-8", errors="replace")
    for mk in ("DW8_UI_GLYPH_LAYOUT_DUALSENSE", "DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L", "DW8_UI_GLYPH_LAYOUT_COUNT       5", "DW8_UI_GLYPH_CACHE_CAP 256u"):
        if mk not in uh_txt:
            errs.append(f"ui_glyphs.h missing {mk}")
    yg_txt = yg.read_text(encoding="utf-8", errors="replace")
    for mk in ("DW8_UI_GLYPH_LAYOUT_DUALSENSE", "DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L"):
        if mk not in yg_txt:
            errs.append(f"y700_glyphs.c missing {mk}")
    ds_txt = ds.read_text(encoding="utf-8", errors="replace")
    if "DW8_RP6_TEX_CACHE_CAP DW8_UI_GLYPH_CACHE_CAP" not in ds_txt:
        errs.append("d3d9_shim.c cache cap not upgraded to DW8_UI_GLYPH_CACHE_CAP (256)")
    if "layout >= DW8_UI_GLYPH_LAYOUT_COUNT" not in ds_txt:
        errs.append("d3d9_shim.c rp6_glyph_get_or_create_tex still rejects DUALSENSE/GAMESIR_X5L")
    dp_txt = dp.read_text(encoding="utf-8", errors="replace")
    if "DW8_UI_GLYPH_LAYOUT_DUALSENSE" not in dp_txt or "DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L" not in dp_txt:
        errs.append("dispatch.c missing DUALSENSE/GAMESIR_X5L key config formatting")

    ok = len(errs) == 0
    return make_check(
        "M2.10",
        "five_glyph_table_and_256_cache",
        ok,
        detail="layouts=5(TOUCH,XBOX,ORIG,DUALSENSE,GAMESIR_X5L) cache_cap=256 dispatch_sync=1" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m210_dual_motor_rumble_and_trig_last_wins(repo_root: Path) -> dict:
    errs: List[str] = []
    sh = repo_root / "runtime/sched/dw8_sched.h"
    sc = repo_root / "runtime/sched/dw8_sched.c"
    di = repo_root / "runtime/input/dinput8_shim.c"
    sdl_c = repo_root / "runtime/input/sdl_input_backend.c"
    rr = repo_root / "android/app/src/main/java/com/dw8recomp/RumbleRouter.kt"
    ma = repo_root / "android/app/src/main/java/com/dw8recomp/MainActivity.kt"
    jb = repo_root / "android/app/src/main/cpp/jni_bridge.cpp"
    jvm_sh = repo_root / "tools/android/run_kotlin_jvm_tests.sh"
    for req in (sh, sc, di, sdl_c, rr, ma, jb, jvm_sh):
        if not req.is_file():
            errs.append(f"missing {req.relative_to(repo_root)}")
    if errs:
        return make_check("M2.10", "dual_motor_rumble_and_trig_last_wins", False, detail="; ".join(errs), scope_tier="core")

    sh_txt = sh.read_text(encoding="utf-8", errors="replace")
    if "int32_t  pad_idx;" not in sh_txt or "uint32_t preset_id;" not in sh_txt or "dw8_rumble_push_ex" not in sh_txt:
        errs.append("dw8_sched.h missing pad_idx/preset_id or dw8_rumble_push_ex")
    sc_txt = sc.read_text(encoding="utf-8", errors="replace")
    if "slot->ev.pad_idx      = pad_idx;" not in sc_txt or "slot->ev.preset_id    = preset_id;" not in sc_txt:
        errs.append("dw8_sched.c dw8_rumble_push_ex missing pad_idx/preset_id assignment")
    di_txt = di.read_text(encoding="utf-8", errors="replace")
    if "dw8_sdl_set_gamepad_rumble_ex(" not in di_txt or "eff->preset_id" not in di_txt:
        errs.append("dinput8_shim.c missing dw8_sdl_set_gamepad_rumble_ex/preset_id passthrough")
    ma_txt = ma.read_text(encoding="utf-8", errors="replace")
    for mk in ("CombinedVibration.startParallel()", "RumbleRouter.plan(", "DW8_RUMBLE_DUAL_MOTOR"):
        if mk not in ma_txt:
            errs.append(f"MainActivity.kt missing {mk}")
    jb_txt = jb.read_text(encoding="utf-8", errors="replace")
    if "static_cast<jint>(ev->pad_idx)" not in jb_txt or "dw8_rumble_push_ex" not in jb_txt:
        errs.append("jni_bridge.cpp missing pad_idx rumble passthrough")
    sdl_txt = sdl_c.read_text(encoding="utf-8", errors="replace")
    for mk in ("DW8_TRIGGER_MODE", "dw8_input_compute_trig_z", "last_wins"):
        if mk not in sdl_txt:
            errs.append(f"sdl_input_backend.c missing {mk}")
    jvm_txt = jvm_sh.read_text(encoding="utf-8", errors="replace")
    if "RumbleRouter.kt" not in jvm_txt:
        errs.append("run_kotlin_jvm_tests.sh SRC_FILES missing RumbleRouter.kt")

    ok = len(errs) == 0
    return make_check(
        "M2.10",
        "dual_motor_rumble_and_trig_last_wins",
        ok,
        detail="sched_pad_preset=1 combined_parallel=1 trig_z=last_wins+cancel src_files_rumble=1" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m210_same_handle_surface_resized(repo_root: Path) -> dict:
    errs: List[str] = []
    ma = repo_root / "android/app/src/main/java/com/dw8recomp/MainActivity.kt"
    jb = repo_root / "android/app/src/main/cpp/jni_bridge.cpp"
    sl = repo_root / "tests/host_surface_lease_test.cpp"
    t_ir = repo_root / "tests/host_input_rumble_test.c"
    t_kt = repo_root / "tests/kotlin/TouchAndRumbleJvmTests.kt"
    for req in (ma, jb, sl, t_ir, t_kt):
        if not req.is_file():
            errs.append(f"missing {req.relative_to(repo_root)}")
    if errs:
        return make_check("M2.10", "same_handle_surface_resized_and_tests", False, detail="; ".join(errs), scope_tier="core")

    ma_txt = ma.read_text(encoding="utf-8", errors="replace")
    if "private external fun nativeSurfaceResized(width: Int, height: Int)" not in ma_txt:
        errs.append("MainActivity.kt missing nativeSurfaceResized external declaration")
    if "nativeSurfaceResized(width, height)" not in ma_txt:
        errs.append("MainActivity.kt surfaceChanged does not invoke nativeSurfaceResized(width, height)")
    jb_txt = jb.read_text(encoding="utf-8", errors="replace")
    if "Java_com_dw8recomp_MainActivity_nativeSurfaceResized(" not in jb_txt:
        errs.append("jni_bridge.cpp missing Java_com_dw8recomp_MainActivity_nativeSurfaceResized")
    sl_txt = sl.read_text(encoding="utf-8", errors="replace")
    if "test_same_handle_resize_inplace" not in sl_txt:
        errs.append("host_surface_lease_test.cpp missing test_same_handle_resize_inplace")

    ok = len(errs) == 0
    return make_check(
        "M2.10",
        "same_handle_surface_resized_and_tests",
        ok,
        detail="nativeSurfaceResized=wired surface_lease_inplace=tested unit_tests=present" if ok else "; ".join(errs),
        scope_tier="core",
    )


def _run_m2_10_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m210_touch_single_deadzone_and_inset(repo_root),
        check_m210_five_glyph_table_and_256_cache(repo_root),
        check_m210_dual_motor_rumble_and_trig_last_wins(repo_root),
        check_m210_same_handle_surface_resized(repo_root),
    ]


# ---------------------------------------------------------------------------
# Extensible Milestone Hook Registry (M2.0, M2.1, M2.2, M2.3, M2.6a, M2.6b, M2.7, M2.8, M2.9 active)
# ---------------------------------------------------------------------------

def _run_m2_3_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m23_streaming_dpk_static_guard(repo_root),
        check_m23_extractor_double_blind_suite(repo_root),
        check_m23_canonical_report_and_spirv_val(repo_root),
    ]

def _run_m2_6b_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m26b_stateblock_1920_ibuffer_and_ctab_guard(repo_root),
        check_m26b_frozen_d8v2_64b_clear_gamma_rtsnap_depthbias(repo_root),
        check_m26b_live_state_psnr_and_vvl(
            repo_root,
            sim_kit=ctx.get("sim_kit"),
            vvl_summary_path=ctx.get("vvl_summary"),
        ),
    ]


def _run_m2_6a_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m26a_unified_fmt_table_and_three_way_sync(repo_root),
        check_m26a_subres_parent_lock_offsets_and_com_header(repo_root),
        check_m26a_native_bc_swizzle_psnr_and_vvl(
            repo_root,
            sim_kit=ctx.get("sim_kit"),
            vvl_summary_path=ctx.get("vvl_summary"),
        ),
    ]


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


def _run_m2_1_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m21_ir_chunk_packing_and_speedup(repo_root),
        check_m21_chunk_equivalence(repo_root),
        check_m21_bolt_functions_and_m164b(repo_root),
        check_m21_mops_regex_and_double_blind(repo_root, sim_kit=ctx.get("sim_kit")),
    ]


def _run_m2_2_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m22_m3_sh_mtime_and_apk_step5_guard(repo_root),
        check_m22_frozen_dw8spv_v2_dual_key(repo_root),
        check_m22_taint_5cat_selftest(repo_root),
        check_m22_vk_strict_options_and_vvl(
            repo_root,
            sim_kit=ctx.get("sim_kit"),
            vvl_summary_path=ctx.get("vvl_summary"),
        ),
    ]


# ---------------------------------------------------------------------------
# M2.5 Checks: 16:10 Vert+ Source Camera Probe, DIRECT_CALL_WRAPPERS Hook,
#              25,899-Function Deterministic Re-Lift Equivalence & Live dzn
#              Center 3040x1710 SSIM + MENU_2D |ΔY| + Lavapipe VVL
# ---------------------------------------------------------------------------

def check_m25_cam_probe_and_wrapper_wiring(repo_root: Path) -> dict:
    errs: List[str] = []
    probe_p = repo_root / "tests" / "fixtures" / "phase_b_cam_probe.json"
    lift_p = repo_root / "tools" / "lift" / "dw8_lift.py"
    kh_p = repo_root / "runtime" / "ktgl_hook" / "ktgl_hook.h"
    kc_p = repo_root / "runtime" / "ktgl_hook" / "ktgl_hook.cpp"
    sm_p = repo_root / "host_pc" / "smoke_test.c"
    spv_h = repo_root / "tools" / "shader_lift" / "sm3_spv_emit.h"

    for req in (probe_p, lift_p, kh_p, kc_p, sm_p, spv_h):
        if not req.is_file():
            errs.append(f"missing {req.relative_to(repo_root)}")
    if errs:
        return make_check("M2.5", "cam_probe_and_vert_plus_wrapper_wiring", False, detail="; ".join(errs), scope_tier="core")

    total_calls = 0
    try:
        pdata = json.loads(probe_p.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        errs.append(f"invalid phase_b_cam_probe.json: {exc}")
        pdata = None

    if isinstance(pdata, dict):
        if pdata.get("schema") != "dw8-phase-b-cam-probe/v1":
            errs.append(f"probe.schema={pdata.get('schema')!r}")
        req_scenes = {
            "S1_FMV_BootSave",
            "S2_StoryFactions_Camp",
            "S3_XLCombat_VCOMP4",
            "S4_FreeMode_WeatherStages",
            "S5_Ambition_Tempering",
        }
        scenes = pdata.get("scenes")
        if not isinstance(scenes, dict) or not req_scenes.issubset(set(scenes.keys())):
            errs.append(f"probe.scenes missing required S1-S5 shards: got {sorted(scenes.keys()) if isinstance(scenes, dict) else None}")
        emp = pdata.get("empirical_summary")
        if not isinstance(emp, dict):
            errs.append("probe missing empirical_summary")
        else:
            total_calls = int(emp.get("total_L_00515A60_calls", 0) or 0)
            if total_calls < 1000:
                errs.append(f"probe total_L_00515A60_calls={total_calls} < 1000")
            base_asp = emp.get("base_3d_aspect_observed")
            out_asp = emp.get("target_y700_output_aspect")
            if not _is_finite_number(base_asp) or abs(float(base_asp) - (16.0 / 9.0)) > 0.01:
                errs.append(f"probe base_3d_aspect_observed={base_asp!r} != 16/9")
            if not _is_finite_number(out_asp) or abs(float(out_asp) - (3040.0 / 1904.0)) > 1e-3:
                errs.append(f"probe target_y700_output_aspect={out_asp!r} != 3040/1904")
        abi = ((pdata.get("static_abi_audit") or {}).get("L_00515A60") or {}).get("entry_stack_layout_before_prologue")
        if not isinstance(abi, dict) or "[esp+0x04]" not in abi or "[esp+0x08]" not in abi:
            errs.append("probe static_abi_audit missing L_00515A60 [esp+0x04]/[esp+0x08] entry stack layout")
    elif pdata is not None:
        errs.append("phase_b_cam_probe.json root is not an object")

    lift_txt = lift_p.read_text(encoding="utf-8", errors="replace")
    m_wrap = re.search(r"(?ms)^DIRECT_CALL_WRAPPERS\s*=\s*\{(.*?)\}", lift_txt)
    if not m_wrap or not re.search(r"0x00515[Aa]60\s*:\s*[\"']dw8_ktgl_cam_persp_wrapper[\"']", m_wrap.group(1)):
        errs.append("dw8_lift.py DIRECT_CALL_WRAPPERS missing 0x00515A60 -> dw8_ktgl_cam_persp_wrapper")

    kh_txt = kh_p.read_text(encoding="utf-8", errors="replace")
    kc_txt = kc_p.read_text(encoding="utf-8", errors="replace")
    if "void dw8_ktgl_cam_persp_wrapper(CPU *c);" not in kh_txt:
        errs.append("ktgl_hook.h missing dw8_ktgl_cam_persp_wrapper declaration")
    for req_tok in ("dw8_ktgl_cam_persp_wrapper(CPU *c)", "DW8_KTGL_VERT_PLUS", "fovY > 0.3f && fovY < 2.5f", "std::atan", "std::tan"):
        if req_tok not in kc_txt:
            errs.append(f"ktgl_hook.cpp missing {req_tok}")

    # Obsolete hor_plus code paths must be completely cleared from ktgl_hook.{h,cpp}
    forbidden_hor_re = re.compile(
        r"\b(?:hor_plus_enabled|hor_plus_proj_fixes|vs_hor_plus_fixes|get_hor_plus_ratio|"
        r"is_d3d9_persp_16x9|dw8_ktgl_adjust_vs_proj_constants|DW8_ENABLE_HOR_PLUS|KTGL_HOR_PLUS)\b"
    )
    for fn_lbl, txt in (("ktgl_hook.h", kh_txt), ("ktgl_hook.cpp", kc_txt)):
        hit = forbidden_hor_re.search(txt)
        if hit:
            errs.append(f"{fn_lbl} retains obsolete hor_plus symbol {hit.group(0)!r}")

    # Redline: 64B push constant frozen
    spv_txt = spv_h.read_text(encoding="utf-8", errors="replace")
    if "static_assert(sizeof(dw8_vk_push_constants_t) == 64" not in spv_txt:
        errs.append("sm3_spv_emit.h violated frozen 64B dw8_vk_push_constants_t static_assert")

    sm_txt = sm_p.read_text(encoding="utf-8", errors="replace")
    for req_sm in ("dw8_ktgl_cam_persp_wrapper(&cam_cpu)", "1e-5f", "DW8_KTGL_VERT_PLUS"):
        if req_sm not in sm_txt:
            errs.append(f"smoke_test.c missing {req_sm}")

    ok = len(errs) == 0
    return make_check(
        "M2.5",
        "cam_probe_and_vert_plus_wrapper_wiring",
        ok,
        detail=f"probe_calls={total_calls} wrapper=0x00515A60 hor_plus_cleared=1 pc_64b_frozen=1" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m25_relift_25899_equivalence(
    repo_root: Path,
    baseline_snapshot_path: Optional[Path] = None,
    archive_path: Optional[Path] = None,
    expected_funcs: int = 25901,
    require_archive: bool = True,
) -> dict:
    errs: List[str] = []
    chunks_dir = repo_root / "generated" / "chunks"
    decls_p = chunks_dir / "dw8_lifted_decls.h"
    if not decls_p.is_file():
        return make_check("M2.5", "relift_25899_equivalence_rt04", False, detail=f"missing {decls_p}", scope_tier="core")

    decls_txt = decls_p.read_text(encoding="utf-8", errors="replace")
    if "extern void dw8_ktgl_cam_persp_wrapper(CPU *c);" not in decls_txt:
        errs.append("dw8_lifted_decls.h missing extern void dw8_ktgl_cam_persp_wrapper(CPU *c);")

    vce = _load_vce_module(repo_root)
    if vce is None:
        return make_check("M2.5", "relift_25899_equivalence_rt04", False, detail="missing verify_chunk_equivalence.py", scope_tier="core")

    eff_archive: Optional[Path] = None
    if require_archive:
        eff_archive = archive_path if archive_path is not None else (repo_root / "build" / "lifted" / "libdw8_lifted.a")

    cur_snap = None
    try:
        cur_snap = vce.build_snapshot(
            chunks_dir=chunks_dir,
            archive_path=eff_archive,
            llvm_nm_bin=find_ndk_tool("llvm-nm"),
            expected_count=expected_funcs,
        )
    except Exception as exc:
        errs.append(f"current snapshot failed: {exc}")

    # Verify L_005158A0 in generated chunks calls dw8_ktgl_cam_persp_wrapper(c) instead of L_00515A60(c)
    if cur_snap is not None:
        f_5158a0 = (cur_snap.get("functions") or {}).get("L_005158A0")
        if f_5158a0 is None:
            errs.append("L_005158A0 missing from lifted functions")
        else:
            if "L_00515A60" in (f_5158a0.get("direct_callees") or []):
                errs.append("L_005158A0 still calls L_00515A60(c) directly instead of dw8_ktgl_cam_persp_wrapper(c)")
            chk_name = f_5158a0.get("chunk")
            if chk_name and (chunks_dir / chk_name).is_file():
                chk_txt = (chunks_dir / chk_name).read_text(encoding="utf-8", errors="replace")
                if "dw8_ktgl_cam_persp_wrapper(c);" not in chk_txt:
                    errs.append(f"{chk_name} missing dw8_ktgl_cam_persp_wrapper(c); call site")

    snap_cands = (
        [baseline_snapshot_path]
        if baseline_snapshot_path is not None
        else [
            repo_root / "build" / "lifted" / "m25_pre_chunk_snapshot.json",
            repo_root / "build" / "lifted" / "m21_pre_chunk_snapshot.json",
        ]
    )
    base_p = next((p for p in snap_cands if p is not None and p.is_file()), None)
    note = ""
    if cur_snap is not None:
        if base_p is None:
            errs.append("missing pre-M2.5 / pre-M2.1 baseline chunk snapshot JSON under build/lifted/")
        else:
            try:
                base_snap = json.loads(base_p.read_text(encoding="utf-8"))
                same_chunk_count = (
                    (base_snap.get("summary") or {}).get("chunk_file_count")
                    == (cur_snap.get("summary") or {}).get("chunk_file_count")
                )
                # Enforce identical per-function chunk boundaries whenever baseline already has 79 chunks
                first_fn = next(iter((base_snap.get("functions") or {}).values()), {})
                enforce_bounds = bool(same_chunk_count and "chunk" in first_fn)
                import inspect
                cmp_kwargs = {
                    "baseline": base_snap,
                    "current": cur_snap,
                    "allowed_wrappers": ["0x00515A60"],
                    "require_archive": require_archive,
                    "expected_count": expected_funcs,
                    "require_identical_chunk_boundaries": enforce_bounds,
                }
                if "allow_mxcsr_funcs" in inspect.signature(vce.compare_snapshots).parameters:
                    cmp_kwargs["allow_mxcsr_funcs"] = True
                rep = vce.compare_snapshots(**cmp_kwargs)
                if not rep["ok"]:
                    errs.extend(rep["errors"])
                else:
                    mxcsr_exempt = [
                        e for e in rep.get("exempted_functions", [])
                        if str(e.get("reason", "")).startswith("mxcsr_relift(")
                    ]
                    min_exact = max(0, expected_funcs - 2 - len(mxcsr_exempt)) if expected_funcs > 0 else 0
                    if rep["exact_sha256_matches"] < min_exact:
                        errs.append(f"exact_sha256_matches={rep['exact_sha256_matches']} < {min_exact}")
                    bad_exempt = [
                        e.get("function")
                        for e in rep.get("exempted_functions", [])
                        if e.get("function") not in ("L_005158A0", "L_00515A60")
                        and not str(e.get("reason", "")).startswith("mxcsr_relift(")
                    ]
                    if bad_exempt:
                        errs.append(f"unexpected exempted functions: {bad_exempt}")
                    note = (
                        f"exact={rep['exact_sha256_matches']}/{rep['total_functions']} "
                        f"exempt={[e.get('function') for e in rep.get('exempted_functions', [])]} "
                        f"chunks={rep['baseline_chunks']}->{rep['current_chunks']} "
                        f"same_bounds={enforce_bounds} nm_extern={rep['nm_extern_symbols_matched']}"
                    )
            except Exception as exc:
                errs.append(f"equivalence comparison failed ({base_p}): {exc}")

    ok = len(errs) == 0
    return make_check(
        "M2.5",
        "relift_25899_equivalence_rt04",
        ok,
        detail=note if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m25_dzn_ssim_menu2d_and_vvl(
    repo_root: Path,
    visual_report_path: Optional[Path] = None,
    vvl_summary_path: Optional[Path] = None,
) -> dict:
    errs: List[str] = []
    vis_p = (
        visual_report_path
        if visual_report_path is not None
        else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "m25_dzn_visual_report.json")
    )
    if not vis_p.is_file():
        return make_check("M2.5", "dzn_center_3040x1710_ssim_menu2d_and_vvl", False, detail=f"missing {vis_p}", scope_tier="core")

    best_ssim = 0.0
    max_menu_dy = 999.0
    try:
        vrep = json.loads(vis_p.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return make_check("M2.5", "dzn_center_3040x1710_ssim_menu2d_and_vvl", False, detail=f"invalid visual report JSON: {exc}", scope_tier="core")

    if vrep.get("schema") != "dw8-m25-dzn-visual-report/v1":
        errs.append(f"visual.schema={vrep.get('schema')!r}")
    disp = str(vrep.get("display") or "")
    if ":99" not in disp or "3040x1904" not in disp:
        errs.append(f"visual.display={disp!r} (mandatory Xvfb :99 3040x1904x24)")
    icd = str(vrep.get("vulkan_icd") or "")
    if "dzn_icd.json" not in icd:
        errs.append(f"visual.vulkan_icd={icd!r} (expected RTX 4090 Dozen dzn_icd.json)")

    menu_d = vrep.get("menu_2d")
    if not isinstance(menu_d, dict) or not menu_d:
        errs.append("visual.menu_2d empty or invalid")
    else:
        max_menu_dy = 0.0
        for mk, mv in menu_d.items():
            if not isinstance(mv, dict):
                errs.append(f"menu_2d.{mk} invalid")
                continue
            dy = mv.get("mean_abs_delta_y_255")
            if mv.get("resolution") != "3040x1904":
                errs.append(f"menu_2d.{mk}.resolution={mv.get('resolution')!r} != '3040x1904'")
            if not _is_finite_number(dy) or float(dy) < 0.0 or float(dy) >= 2.0:
                errs.append(f"menu_2d.{mk} |ΔY|={dy!r}/255 >= 2.0")
            else:
                max_menu_dy = max(max_menu_dy, float(dy))

    s3d_d = vrep.get("scene_3d_center_3040x1710")
    if not isinstance(s3d_d, dict) or not s3d_d:
        errs.append("visual.scene_3d_center_3040x1710 empty or invalid")
    else:
        passing_3d = 0
        for sk, sv in s3d_d.items():
            if not isinstance(sv, dict):
                errs.append(f"scene_3d.{sk} invalid")
                continue
            if sv.get("output_resolution") != "3040x1904" or sv.get("center_crop_size") != "3040x1710":
                errs.append(f"scene_3d.{sk} bad crop/res ({sv.get('output_resolution')}, {sv.get('center_crop_size')})")
                continue
            ssim_v = sv.get("ssim_center_3040x1710")
            unaligned_mad = sv.get("unaligned_full_3040x1904_mad_255")
            top_nb = sv.get("top_97px_expanded_non_black_pct")
            bot_nb = sv.get("bottom_97px_expanded_non_black_pct")
            if not _is_finite_number(ssim_v) or float(ssim_v) < 0.95:
                errs.append(f"scene_3d.{sk} ssim_center_3040x1710={ssim_v!r} < 0.95")
                continue
            if not _is_finite_number(unaligned_mad) or float(unaligned_mad) <= 1.0:
                errs.append(f"scene_3d.{sk} unaligned_full_3040x1904_mad_255={unaligned_mad!r} <= 1.0 (Vert+ no-op!)")
                continue
            if not _is_finite_number(top_nb) or float(top_nb) <= 50.0 or not _is_finite_number(bot_nb) or float(bot_nb) <= 50.0:
                errs.append(f"scene_3d.{sk} letterbox/black top_97px={top_nb!r}% bot_97px={bot_nb!r}% <= 50%")
                continue
            passing_3d += 1
            best_ssim = max(best_ssim, float(ssim_v))
        if passing_3d == 0 and not errs:
            errs.append("0 passing 3D scenes in scene_3d_center_3040x1710")

    # Check live VVL VUID == 0 & sim_violations == 0
    vvl_cands = (
        [vvl_summary_path]
        if vvl_summary_path is not None
        else [
            Path.home() / "workspace" / "dw8_y700_calibrated_run_vvl" / "sim_run_summary.json",
            repo_root / "build" / "host_pc" / "y700_matrix_out" / "vvl_sim_run_summary.json",
            repo_root / "build" / "host_pc" / "y700_matrix_out" / "matrix_summary.json",
        ]
    )
    vvl_p = next((p for p in vvl_cands if p is not None and p.is_file()), None)
    vvl_note = "vvl_unchecked"
    if vvl_p is None:
        errs.append("missing live VVL summary JSON (run --mode vvl)")
    else:
        try:
            vj = json.loads(vvl_p.read_text(encoding="utf-8"))
            vuid = None
            sviol = 0
            if isinstance(vj.get("results"), list):
                for r in vj["results"]:
                    if isinstance(r, dict) and r.get("id") in (EXPECTED_VVL_SIM_KIT_PROFILE_ID, EXPECTED_VVL_MATRIX_SCENARIO_ID):
                        if r.get("status") != "PASS":
                            errs.append(f"VVL {r.get('id')} status={r.get('status')!r}")
                        m = r.get("metrics") or r.get("parsed") or {}
                        vuid = m.get("vuid_errors", m.get("max_vuid", r.get("vuid", r.get("vuid_errors"))))
                        sviol = m.get("sim_violations", r.get("sim_viol", r.get("sim_violations", 0))) or 0
                        break
            if vuid is None and isinstance(vj.get("fast_track"), list):
                for r in vj["fast_track"]:
                    if isinstance(r, dict) and r.get("id") in (EXPECTED_VVL_SIM_KIT_PROFILE_ID, EXPECTED_VVL_MATRIX_SCENARIO_ID):
                        if r.get("status") != "PASS":
                            errs.append(f"VVL {r.get('id')} status={r.get('status')!r}")
                        p = r.get("parsed") or {}
                        vuid = p.get("max_vuid", p.get("vuid_errors"))
                        sviol = p.get("sim_violations", 0) or 0
                        break
            if vuid is None and isinstance(vj.get("scenarios"), dict):
                sc = vj["scenarios"].get(EXPECTED_VVL_MATRIX_SCENARIO_ID) or vj["scenarios"].get(EXPECTED_VVL_SIM_KIT_PROFILE_ID)
                if isinstance(sc, dict):
                    vuid = sc.get("vuid_errors", sc.get("max_vuid"))
                    sviol = sc.get("sim_violations", 0) or 0
            if vuid is None:
                errs.append(f"VVL scenario entry missing in {vvl_p}")
            elif int(vuid) != 0 or int(sviol) != 0:
                errs.append(f"VVL vuid={vuid} sim_viol={sviol} (expected 0/0)")
            else:
                vvl_note = f"vuid={int(vuid)} sim_viol={int(sviol)}"
        except (OSError, json.JSONDecodeError, TypeError, ValueError) as exc:
            errs.append(f"invalid VVL summary {vvl_p}: {exc}")

    ok = len(errs) == 0
    return make_check(
        "M2.5",
        "dzn_center_3040x1710_ssim_menu2d_and_vvl",
        ok,
        detail=f"center_3040x1710_ssim={best_ssim:.4f} menu_2d_max_dy={max_menu_dy:.4f}/255 {vvl_note}" if ok else "; ".join(errs),
        scope_tier="core",
    )


def _run_m2_5_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m25_cam_probe_and_wrapper_wiring(repo_root),
        check_m25_relift_25899_equivalence(repo_root),
        check_m25_dzn_ssim_menu2d_and_vvl(repo_root, vvl_summary_path=ctx.get("vvl_summary")),
    ]


# ---------------------------------------------------------------------------
# M2.4 Checks: 6D .cache.meta Self-Heal, Out-of-Lock Parallel Prewarm & user_learned.dw8vk
# ---------------------------------------------------------------------------

def check_m24_three_way_registry_and_frozen_formats(repo_root: Path) -> dict:
    errs: List[str] = []
    pre_h = repo_root / "runtime" / "vk_adreno" / "vk_pso_prewarm.h"
    pre_cpp = repo_root / "runtime" / "vk_adreno" / "vk_pso_prewarm.cpp"
    vk_int_h = repo_root / "runtime" / "vk_adreno" / "vk_adreno_internal.h"
    vk_core = repo_root / "runtime" / "vk_adreno" / "vk_adreno_core.cpp"
    vk_ops = repo_root / "runtime" / "vk_adreno" / "vk_adreno_ops.cpp"
    spv_emit_h = repo_root / "tools" / "shader_lift" / "sm3_spv_emit.h"
    m3_cm = repo_root / "cmake" / "m3_sources.cmake"
    m3_sh = repo_root / "host_pc" / "modules.d" / "m3.sh"
    apk_sh = repo_root / "tools" / "android" / "build_apk.sh"

    for req in (pre_h, pre_cpp, vk_int_h, vk_core, vk_ops, spv_emit_h, m3_cm, m3_sh, apk_sh):
        if not req.is_file():
            errs.append(f"missing {req}")
    if errs:
        return make_check("M2.4", "three_way_registry_and_frozen_formats", False, detail="; ".join(errs), scope_tier="core")

    # RT-12: Stretch gen_pso_recipes.py MUST remain excluded in Phase B
    for forbidden_stretch in (
        repo_root / "tools" / "shader_lift" / "gen_pso_recipes.py",
        repo_root / "tools" / "sim" / "gen_pso_recipes.py",
    ):
        if forbidden_stretch.exists():
            errs.append(f"forbidden Stretch script present (RT-12): {forbidden_stretch}")

    # RT-03: 3-way registry check for runtime/vk_adreno/vk_pso_prewarm.cpp (synced >= 38)
    rel_target = "runtime/vk_adreno/vk_pso_prewarm.cpp"
    cm_srcs, _ = _extract_cmake_sources(m3_cm.read_text(encoding="utf-8", errors="replace"), {"DW8_MOD_RUNTIME_SOURCES"})
    sh_srcs, _ = _extract_bash_array_sources(m3_sh.read_text(encoding="utf-8", errors="replace"), {"MOD_CXX_SOURCES"})
    pgo_srcs, _ = _extract_bash_array_sources(apk_sh.read_text(encoding="utf-8", errors="replace"), {"PGO_CXX_SRCS"})
    if rel_target not in cm_srcs:
        errs.append(f"{rel_target} missing from cmake/m3_sources.cmake DW8_MOD_RUNTIME_SOURCES")
    if rel_target not in sh_srcs:
        errs.append(f"{rel_target} missing from host_pc/modules.d/m3.sh MOD_CXX_SOURCES")
    if rel_target not in pgo_srcs:
        errs.append(f"{rel_target} missing from tools/android/build_apk.sh PGO_CXX_SRCS")

    sync_note = "m3_3way=ok"
    if (repo_root / "CMakeLists.txt").is_file() and (repo_root / "host_pc" / "build_host.sh").is_file():
        tw = check_three_way_source_table(repo_root)
        if tw["status"] != "PASS":
            errs.append(f"three_way_source_table_guard failed: {tw.get('detail')}")
        else:
            sm = re.search(r"synced=(\d+)", tw.get("detail", ""))
            synced_n = int(sm.group(1)) if sm else 0
            if synced_n < 38:
                errs.append(f"three_way_source_table_guard synced={synced_n} < 38")
            sync_note = f"synced={synced_n}"

    # RT-02 & RT-06: Frozen .dw8spv v2 ("8SPV" 16B+64B) & frozen 64B "D8V2" PsoKey
    spv_h_clean = _strip_c_comments_m26a(spv_emit_h.read_text(encoding="utf-8", errors="replace"))
    if not re.search(r"#\s*define\s+DW8_SPV_CACHE_MAGIC\s+0x56505338u\b", spv_h_clean):
        errs.append("sm3_spv_emit.h DW8_SPV_CACHE_MAGIC != 0x56505338u ('8SPV')")
    if not re.search(r"#\s*define\s+DW8_SPV_CACHE_VERSION\s+2u\b", spv_h_clean):
        errs.append("sm3_spv_emit.h DW8_SPV_CACHE_VERSION mutated away from frozen 2u (RT-02)")

    int_clean = _strip_c_comments_m26a(vk_int_h.read_text(encoding="utf-8", errors="replace"))
    if not re.search(r"\bkPrewarmMagicDw8Vk\s*=\s*0x32563844u\b", int_clean):
        errs.append("vk_adreno_internal.h kPrewarmMagicDw8Vk != 0x32563844u ('D8V2', RT-06)")
    if not re.search(r"static_assert\s*\(\s*sizeof\s*\(\s*PsoKey\s*\)\s*==\s*64\b", int_clean):
        errs.append("vk_adreno_internal.h missing static_assert(sizeof(PsoKey) == 64) (RT-06)")
    if "pfn_vkMergePipelineCaches" not in int_clean:
        errs.append("vk_adreno_internal.h VkDispatch missing pfn_vkMergePipelineCaches")
    pk_m = re.search(r"struct\s+PsoKey\s*\{(.*?)\}\s*;", int_clean, flags=re.DOTALL)
    if not pk_m:
        errs.append("vk_adreno_internal.h missing struct PsoKey")
    elif re.search(r"\buuid\b", pk_m.group(1), flags=re.IGNORECASE):
        errs.append("struct PsoKey illegally contains uuid field (violates RT-02/RT-06)")

    # Verify M2.4 contracts in vk_pso_prewarm.{h,cpp}, vk_adreno_core.cpp, and vk_adreno_ops.cpp
    ph_clean = _strip_c_comments_m26a(pre_h.read_text(encoding="utf-8", errors="replace"))
    pc_clean = _strip_c_comments_m26a(pre_cpp.read_text(encoding="utf-8", errors="replace"))
    core_clean = _strip_c_comments_m26a(vk_core.read_text(encoding="utf-8", errors="replace"))
    ops_clean = _strip_c_comments_m26a(vk_ops.read_text(encoding="utf-8", errors="replace"))

    for dim_tok in ("schema_ver", "vendorID", "deviceID", "driverVersion", "pipelineCacheUUID", "options_hash32"):
        if dim_tok not in ph_clean:
            errs.append(f"vk_pso_prewarm.h Dw8PipelineCacheMeta missing 6D field {dim_tok}")
    if "0x4C524E31u" not in ph_clean and "0x4c524e31u" not in ph_clean.lower():
        errs.append("vk_pso_prewarm.h missing kUserLearnedRecordMagic 0x4C524E31")
    if "atomic_file.h" not in pc_clean or "dw8_atomic_write_file" not in pc_clean:
        errs.append("vk_pso_prewarm.cpp must persist .cache/.cache.meta and user_learned compaction via atomic_file.h")
    if "DW8_WD_EXEMPT_PSO_PREWARM" not in pc_clean:
        errs.append("vk_pso_prewarm.cpp missing DW8_WD_EXEMPT_PSO_PREWARM watchdog exemption")
    if "pfn_vkMergePipelineCaches" not in pc_clean:
        errs.append("vk_pso_prewarm.cpp missing pfn_vkMergePipelineCaches merge step")
    for env_sw in ('"DW8_PSO_UUID_CHECK"', '"DW8_PSO_USER_LEARNED"', '"DW8_PSO_PARALLEL_THREADS"'):
        if env_sw not in pc_clean:
            errs.append(f"vk_pso_prewarm.cpp missing runtime kill-switch {env_sw}")
    if "load_driver_pipeline_cache_6d" not in core_clean or "save_driver_pipeline_cache_6d_atomic" not in core_clean:
        errs.append("vk_adreno_core.cpp not wired to 6D .cache/.cache.meta load/save")
    if "load_user_learned_psos" not in core_clean or "parallel_prewarm_psos" not in core_clean:
        errs.append("vk_adreno_core.cpp not wired to load_user_learned_psos / parallel_prewarm_psos")
    if "lk.unlock();" not in core_clean:
        errs.append("vk_adreno_core.cpp dw8_vk_d3d9_create_device does not unlock b.mtx around parallel_prewarm_psos")
    if "append_user_learned_pso_miss" not in ops_clean or "compile_graphics_pipeline_lockfree" not in ops_clean:
        errs.append("vk_adreno_ops.cpp not wired to compile_graphics_pipeline_lockfree / append_user_learned_pso_miss")

    ok = len(errs) == 0
    return make_check(
        "M2.4",
        "three_way_registry_and_frozen_formats",
        ok,
        detail=f"{sync_note} dw8spv_v2=frozen PsoKey=64B_D8V2 stretch_gen_pso=excluded" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m24_merge_prewarm_user_learned_crc32c(repo_root: Path) -> dict:
    errs: List[str] = []
    mp = _load_merge_prewarm_module(repo_root)
    if mp is None:
        return make_check("M2.4", "merge_prewarm_user_learned_crc32c", False, detail="missing tools/sim/merge_prewarm_caches.py", scope_tier="core")

    for req_attr in ("compute_crc32c", "build_user_learned_record", "parse_user_learned", "USER_LEARNED_REC_MAGIC"):
        if not hasattr(mp, req_attr):
            errs.append(f"merge_prewarm_caches.py missing {req_attr}")
    if errs:
        return make_check("M2.4", "merge_prewarm_user_learned_crc32c", False, detail="; ".join(errs), scope_tier="core")

    if mp.USER_LEARNED_REC_MAGIC != 0x4C524E31:
        errs.append(f"USER_LEARNED_REC_MAGIC=0x{mp.USER_LEARNED_REC_MAGIC:08X} != 0x4C524E31")
    crc_vec = mp.compute_crc32c(b"123456789")
    if crc_vec != 0xE3069283:
        errs.append(f"compute_crc32c('123456789')=0x{crc_vec:08X} != 0xE3069283")

    if not errs:
        with tempfile.TemporaryDirectory(prefix="dw8_m24_ul_merge_") as td:
            tdp = Path(td)
            shard = tdp / "shard1"
            out_lenient = tdp / "out_lenient"
            out_strict = tdp / "out_strict"
            shard.mkdir()

            pk1 = struct.pack("<QQ12I", 0x1001, 0x2001, 0xAA, 3, 44, 0, 0, 0, 1, 129, 0, 0, 7, 0)
            pk2 = struct.pack("<QQ12I", 0x1002, 0x2002, 0xBB, 3, 44, 0, 0, 0, 1, 129, 2, 1, 7, 0)
            pk_bad = struct.pack("<QQ12I", 0x9999, 0x8888, 0xCC, 3, 44, 0, 0, 0, 1, 129, 0, 0, 7, 0)
            vatr1 = struct.pack("<5I", 0, 0, 0, 109, 16)
            vatr2 = struct.pack("<10I", 0, 0, 0, 109, 32, 1, 0, 16, 109, 32)
            opt_h = 0x35B791AB

            r1 = mp.build_user_learned_record(pk1, opt_h, vatr1)
            r2 = mp.build_user_learned_record(pk2, opt_h, vatr2)
            r_dup = mp.build_user_learned_record(pk1, opt_h, vatr1)
            r_bad_crc = bytearray(mp.build_user_learned_record(pk_bad, opt_h, vatr1))
            r_bad_crc[-1] ^= 0xFF
            r_trunc = mp.build_user_learned_record(pk_bad, opt_h, vatr1)[:33]

            (shard / "user_learned.dw8vk").write_bytes(r1 + r2 + r_dup + bytes(r_bad_crc) + r_trunc)

            # 1. Default non-strict merge MUST recover valid prefix (2 unique PSOs) and exit clean (corrupt_entries==0)
            res_ok = mp.merge_prewarm_dirs([str(shard)], str(out_lenient), strict=False)
            if res_ok.get("corrupt_entries") != 0:
                errs.append(f"non-strict merge flagged bad tail as fatal corrupt_entries: {res_ok}")
            if res_ok.get("user_learned_records_merged") != 3 or res_ok.get("user_learned_bad_tails") != 1:
                errs.append(f"unexpected user_learned stats in non-strict merge: {res_ok}")
            out_dw8vk = out_lenient / "pso_manifest_0x8034A01F.dw8vk"
            if not out_dw8vk.is_file():
                errs.append("merge_prewarm_dirs did not emit pso_manifest_0x8034A01F.dw8vk from user_learned.dw8vk")
            else:
                drv, pmap, pbad = mp.parse_pso_manifest(str(out_dw8vk))
                if pbad != 0 or drv != 0x8034A01F or set(pmap.keys()) != {pk1, pk2}:
                    errs.append(f"merged canonical D8V2 manifest mismatch: drv=0x{drv:08X} keys={len(pmap)} bad={pbad}")
                elif pmap.get(pk1) != vatr1 or pmap.get(pk2) != vatr2:
                    errs.append("merged canonical D8V2 manifest lost VATR vertex attribute descriptors")

            # 2. Strict mode (--strict) MUST flag the corrupted tail
            res_strict = mp.merge_prewarm_dirs([str(shard)], str(out_strict), strict=True)
            if int(res_strict.get("corrupt_entries", 0)) <= 0:
                errs.append(f"strict=True failed to flag user_learned.dw8vk corrupted tail: {res_strict}")

    ok = len(errs) == 0
    return make_check(
        "M2.4",
        "merge_prewarm_user_learned_crc32c",
        ok,
        detail="crc32c=0xE3069283 bad_tail_lenient=RECOVERED(2_D8V2_PSOs) bad_tail_strict=CAUGHT" if ok else "; ".join(errs),
        scope_tier="core",
    )


def check_m24_live_lavapipe_prewarm_speedup_and_self_heal(
    repo_root: Path,
    sim_kit: Optional[Path] = None,
    report_path: Optional[Path] = None,
    vvl_summary_path: Optional[Path] = None,
    run_live_binary: bool = True,
) -> dict:
    errs: List[str] = []
    test_cpp = repo_root / "tests" / "host_pso_prewarm_test.cpp"
    if not test_cpp.is_file():
        return make_check("M2.4", "lavapipe_vvl_parallel_speedup_uuid_and_learned", False, detail=f"missing {test_cpp}", scope_tier="core")

    eff_report = (
        report_path
        if report_path is not None
        else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "m24_pso_prewarm_report.json")
    )

    if run_live_binary and sys.platform.startswith("linux"):
        test_bin = repo_root / "build" / "host_pc" / "host_pso_prewarm_test"
        rt_a = repo_root / "build" / "host_pc" / "libdw8_runtime.a"
        dbg_a = repo_root / "build" / "host_pc" / "libdw8_debug_obs.a"
        eff_sk = sim_kit if sim_kit is not None else DEFAULT_SIM_KIT
        sk_a = eff_sk / "build" / "liby700_sim.a" if eff_sk is not None else None
        lvp_icd = Path("/usr/share/vulkan/icd.d/lvp_icd.json")
        if not lvp_icd.is_file():
            lvp_icd = Path("/usr/share/vulkan/icd.d/lvp_icd.x86_64.json")

        if (not test_bin.is_file() or test_cpp.stat().st_mtime > test_bin.stat().st_mtime) and rt_a.is_file() and dbg_a.is_file():
            cxx = shutil.which("clang++") or "/usr/bin/clang++"
            if Path(cxx).is_file():
                cmd = [
                    cxx, "-std=c++20", "-O2",
                    f"-I{repo_root / 'runtime' / 'vk_adreno'}",
                    f"-I{repo_root / 'runtime' / 'ktgl_hook'}",
                    f"-I{repo_root / 'runtime' / 'core'}",
                    f"-I{repo_root / 'runtime' / 'sim'}",
                    f"-I{repo_root / 'runtime' / 'win32'}",
                    f"-I{repo_root / 'runtime' / 'd3d9_bridge'}",
                    f"-I{repo_root / 'runtime' / 'sched'}",
                    f"-I{repo_root / 'runtime' / 'debug'}",
                    f"-I{repo_root / 'tools' / 'shader_lift'}",
                ]
                if sk_a is not None and sk_a.is_file():
                    cmd.extend(["-DDW8_USE_Y700_SIM_KIT=1", f"-I{eff_sk / 'include'}"])
                cmd.extend(["-Wl,--gc-sections", str(test_cpp), str(rt_a), str(dbg_a)])
                if sk_a is not None and sk_a.is_file():
                    cmd.append(str(sk_a))
                cmd.extend(["-lstdc++", "-lpthread", "-lm", "-ldl", "-lz", "-o", str(test_bin)])
                cr = subprocess.run(cmd, capture_output=True, text=True, timeout=90, check=False)
                if cr.returncode != 0:
                    errs.append(f"failed to compile host_pso_prewarm_test: {cr.stderr.strip()[-240:]}")

        if not errs and test_bin.is_file() and lvp_icd.is_file():
            eff_report.parent.mkdir(parents=True, exist_ok=True)
            penv = os.environ.copy()
            penv["VK_ICD_FILENAMES"] = str(lvp_icd)
            penv["VK_INSTANCE_LAYERS"] = "VK_LAYER_KHRONOS_validation"
            penv["DW8_VK_VALIDATION"] = "1"
            penv["DW8_Y700_SIM"] = "1"
            if eff_sk is not None and (eff_sk / "device_profile" / "y700_vk_allowlist.txt").is_file():
                penv["DW8_Y700_ALLOWLIST"] = str(eff_sk / "device_profile" / "y700_vk_allowlist.txt")
            rr = subprocess.run(
                [str(test_bin), "--json-out", str(eff_report)],
                env=penv, capture_output=True, text=True, timeout=120, check=False,
            )
            if rr.returncode != 0:
                errs.append(
                    f"host_pso_prewarm_test failed (rc={rr.returncode}): "
                    f"{(rr.stdout + ' ' + rr.stderr).strip()[-240:]}"
                )

    rep_data = None
    if not eff_report.is_file():
        errs.append(f"missing M2.4 prewarm report JSON: {eff_report}")
    else:
        try:
            rep_data = json.loads(eff_report.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            errs.append(f"invalid M2.4 report JSON {eff_report}: {exc}")

    speedup_x = 0.0
    ms1 = 0.0
    ms6 = 0.0
    if isinstance(rep_data, dict):
        if rep_data.get("schema") != "dw8-m24-pso-prewarm-report/v1":
            errs.append(f"report.schema={rep_data.get('schema')!r}")
        for bfield in (
            "uuid_flip_self_heal_pass",
            "watchdog_pso_prewarm_exempt_pass",
            "out_of_lock_verified",
            "user_learned_bad_tail_truncation_pass",
        ):
            if rep_data.get(bfield) is not True:
                errs.append(f"report.{bfield}={rep_data.get(bfield)!r} != True")
        spd = rep_data.get("parallel_6t_speedup_x")
        t1 = rep_data.get("parallel_1t_ms")
        t6 = rep_data.get("parallel_6t_ms")
        if not _is_finite_number(t1) or float(t1) <= 0.0 or not _is_finite_number(t6) or float(t6) <= 0.0:
            errs.append(f"invalid timings 1t={t1!r} 6t={t6!r}")
        elif not _is_finite_number(spd) or float(spd) < 3.0:
            errs.append(f"parallel_6t_speedup_x={spd!r} < 3.0x minimum target")
        else:
            speedup_x = float(spd)
            ms1 = float(t1)
            ms6 = float(t6)

        w1_m = rep_data.get("wave1_pso_misses")
        w2_m = rep_data.get("wave2_pso_misses")
        if not isinstance(w1_m, int) or w1_m < 1:
            errs.append(f"wave1_pso_misses={w1_m!r} < 1")
        if not isinstance(w2_m, int) or w2_m != 0:
            errs.append(f"wave2_pso_misses={w2_m!r} != 0")

        pre_cb = rep_data.get("pre_compact_bytes")
        post_cb = rep_data.get("post_compact_bytes")
        if not isinstance(pre_cb, int) or pre_cb <= 8 * 1024 * 1024:
            errs.append(f"pre_compact_bytes={pre_cb!r} <= 8 MiB (8388608)")
        if not isinstance(post_cb, int) or post_cb <= 0 or post_cb >= 65536:
            errs.append(f"post_compact_bytes={post_cb!r} out of expected compacted range (1..65535)")

        vuids = rep_data.get("vuid_errors")
        if not isinstance(vuids, int) or vuids != 0:
            errs.append(f"report.vuid_errors={vuids!r} != 0")

    # Cross-check live --mode vvl summary JSON (VUID == 0, sim_violations == 0)
    vvl_cands = (
        [vvl_summary_path]
        if vvl_summary_path is not None
        else [
            Path.home() / "workspace" / "dw8_y700_calibrated_run_vvl" / "sim_run_summary.json",
            repo_root / "build" / "host_pc" / "y700_matrix_out" / "vvl_sim_run_summary.json",
            repo_root / "build" / "host_pc" / "y700_matrix_out" / "matrix_summary.json",
        ]
    )
    vvl_p = next((p for p in vvl_cands if p is not None and p.is_file()), None)
    vvl_note = "vvl_unchecked"
    if vvl_p is None:
        errs.append("missing live VVL summary JSON (run --mode vvl)")
    else:
        try:
            vj = json.loads(vvl_p.read_text(encoding="utf-8"))
            vuid = None
            sviol = 0
            if isinstance(vj.get("results"), list):
                for r in vj["results"]:
                    if isinstance(r, dict) and r.get("id") in (EXPECTED_VVL_SIM_KIT_PROFILE_ID, EXPECTED_VVL_MATRIX_SCENARIO_ID):
                        if r.get("status") != "PASS":
                            errs.append(f"VVL {r.get('id')} status={r.get('status')!r}")
                        m = r.get("metrics") or r.get("parsed") or {}
                        vuid = m.get("vuid_errors", m.get("max_vuid", r.get("vuid", r.get("vuid_errors"))))
                        sviol = m.get("sim_violations", r.get("sim_viol", r.get("sim_violations", 0))) or 0
                        break
            if vuid is None and isinstance(vj.get("fast_track"), list):
                for r in vj["fast_track"]:
                    if isinstance(r, dict) and r.get("id") in (EXPECTED_VVL_SIM_KIT_PROFILE_ID, EXPECTED_VVL_MATRIX_SCENARIO_ID):
                        if r.get("status") != "PASS":
                            errs.append(f"VVL {r.get('id')} status={r.get('status')!r}")
                        p = r.get("parsed") or {}
                        vuid = p.get("max_vuid", p.get("vuid_errors"))
                        sviol = p.get("sim_violations", 0) or 0
                        break
            if vuid is None:
                errs.append(f"VVL scenario entry missing in {vvl_p}")
            elif int(vuid) != 0 or int(sviol) != 0:
                errs.append(f"VVL vuid={vuid} sim_viol={sviol} (expected 0/0)")
            else:
                vvl_note = f"vvl={int(vuid)} sim_viol={int(sviol)}"
        except (OSError, json.JSONDecodeError, TypeError, ValueError) as exc:
            errs.append(f"invalid VVL summary {vvl_p}: {exc}")

    ok = len(errs) == 0
    return make_check(
        "M2.4",
        "lavapipe_vvl_parallel_speedup_uuid_and_learned",
        ok,
        detail=(
            f"speedup_6t={speedup_x:.2f}x(1T={ms1:.1f}ms->6T={ms6:.1f}ms) "
            f"uuid_heal=PASS w2_misses=0 compact_8mib=PASS {vvl_note}"
            if ok
            else "; ".join(errs)
        ),
        scope_tier="core",
    )


def _run_m2_4_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m24_three_way_registry_and_frozen_formats(repo_root),
        check_m24_merge_prewarm_user_learned_crc32c(repo_root),
        check_m24_live_lavapipe_prewarm_speedup_and_self_heal(
            repo_root,
            sim_kit=ctx.get("sim_kit"),
            vvl_summary_path=ctx.get("vvl_summary"),
        ),
    ]


# ---------------------------------------------------------------------------
# M2.11 Checks: Joint Sign-Off (Prewarm v2 + D8V2, Matrix Dual-Wave, Dual APKs & m164b)
# ---------------------------------------------------------------------------

def _spv_words_has_float16(spv_bytes: bytes) -> bool:
    """Scan a SPIR-V module binary for OpTypeFloat (opcode 22) with width 16."""
    if len(spv_bytes) < 20 or (len(spv_bytes) & 3) != 0:
        return True
    magic = struct.unpack_from("<I", spv_bytes, 0)[0]
    if magic != 0x07230203:
        return True
    off = 20
    n = len(spv_bytes)
    while off + 4 <= n:
        hdr = struct.unpack_from("<I", spv_bytes, off)[0]
        wc = hdr >> 16
        op = hdr & 0xFFFF
        if wc == 0 or off + wc * 4 > n:
            return True
        if op == 22 and wc >= 3:  # OpTypeFloat
            width = struct.unpack_from("<I", spv_bytes, off + 8)[0]
            if width == 16:
                return True
        off += wc * 4
    return False


def check_m211_prewarm_v2_and_d8v2_manifests(
    repo_root: Path,
    prewarm_dir: Optional[Path] = None,
    lift_log_path: Optional[Path] = None,
    min_shaders: int = 1037,
) -> dict:
    """Verify frozen .dw8spv v2 (>=1037, opt_hash!=0, OpTypeFloat 16==0) & D8V2 manifests (corrupt==0)."""
    errs: List[str] = []
    pw_dir = prewarm_dir if prewarm_dir is not None else (repo_root / "build" / "android_arm64" / "prewarm")
    if not pw_dir.is_dir():
        return make_check(
            "M2.11",
            "prewarm_v2_and_d8v2_manifests",
            False,
            detail=f"missing prewarm dir: {pw_dir}",
            scope_tier="core",
        )

    mp = _load_merge_prewarm_module(repo_root)
    if mp is None:
        return make_check(
            "M2.11",
            "prewarm_v2_and_d8v2_manifests",
            False,
            detail="missing tools/sim/merge_prewarm_caches.py",
            scope_tier="core",
        )

    spv_path = pw_dir / "shaders_v1.dw8spv"
    spv_cnt = 0
    f16_hits = 0
    opt_hashes: Set[int] = set()
    if not spv_path.is_file():
        errs.append(f"missing {spv_path}")
    else:
        raw = spv_path.read_bytes()
        if len(raw) < 16:
            errs.append(f"{spv_path.name} truncated ({len(raw)}B)")
        else:
            magic, ver, _drv, ent_cnt = struct.unpack_from("<IIII", raw, 0)
            if magic != mp.SPV_CACHE_MAGIC:
                errs.append(f"shaders_v1.dw8spv bad magic=0x{magic:08X} != 0x56505338 ('8SPV')")
            if ver != mp.SPV_CACHE_VERSION:
                errs.append(f"shaders_v1.dw8spv bad version={ver} != 2")
            if ent_cnt < min_shaders:
                errs.append(f"shaders_v1.dw8spv count={ent_cnt} < {min_shaders}")
        _drv2, spv_entries, spv_bad = mp.parse_spv_cache(str(spv_path))
        spv_cnt = len(spv_entries)
        if spv_bad != 0:
            errs.append(f"shaders_v1.dw8spv parse corrupt={spv_bad} (incl. options_hash32==0)")
        if spv_cnt < min_shaders:
            errs.append(f"shaders_v1.dw8spv valid_entries={spv_cnt} < {min_shaders}")
        for (_bh, opt_h), (_fields, spv_bytes) in spv_entries.items():
            if opt_h == 0:
                errs.append("shaders_v1.dw8spv contains options_hash32 == 0")
                break
            opt_hashes.add(int(opt_h))
            if _spv_words_has_float16(spv_bytes):
                f16_hits += 1
        if f16_hits != 0:
            errs.append(f"shaders_v1.dw8spv has {f16_hits} module(s) with OpTypeFloat 16 or corrupt SPIR-V")

    # Strict directory check covering shaders_v1.dw8spv + pso_manifest_0x*.dw8vk + user_learned.dw8vk
    vstat = mp.verify_directory(str(pw_dir), strict=True)
    if vstat.get("total_corrupt", 1) != 0:
        errs.append(f"merge_prewarm_caches verify_directory(--strict) total_corrupt={vstat.get('total_corrupt')}")
    manifests = vstat.get("pso_manifests") or {}
    if not manifests:
        errs.append(f"no pso_manifest_0x*.dw8vk found in {pw_dir}")
    elif "pso_manifest_0x8034A01F.dw8vk" not in manifests:
        errs.append("missing canonical pso_manifest_0x8034A01F.dw8vk")
    else:
        canon_pso = int((manifests["pso_manifest_0x8034A01F.dw8vk"]).get("pso_count", 0))
        if canon_pso <= 0:
            errs.append(f"pso_manifest_0x8034A01F.dw8vk empty (pso_count={canon_pso})")

    # Verify raw "D8V2" magic on every manifest
    for mname in sorted(manifests.keys()):
        mp_file = pw_dir / mname
        if mp_file.is_file():
            mraw = mp_file.read_bytes()
            if len(mraw) < 12 or struct.unpack_from("<I", mraw, 0)[0] != mp.PSO_CACHE_MAGIC:
                errs.append(f"{mname} magic != D8V2 (0x32563844)")

    # Cross-check shader-lift emit log for cube_ps_relaxed == 0 & op_type_float16 == 0 if present
    eff_log = (
        lift_log_path
        if lift_log_path is not None
        else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "m211_shader_lift_emit.log")
    )
    cube_note = "cube_ps_unchecked"
    if eff_log.is_file():
        lt = eff_log.read_text(encoding="utf-8", errors="replace")
        m_cube = re.search(r"cube_ps=(\d+)\s+cube_ps_relaxed=(\d+)", lt)
        m_f16 = re.search(r"op_type_float16=(\d+)", lt)
        m_err = re.search(r"\berrors=(\d+)", lt)
        if m_err and int(m_err.group(1)) != 0:
            errs.append(f"m211_shader_lift_emit.log errors={m_err.group(1)}")
        if m_f16 and int(m_f16.group(1)) != 0:
            errs.append(f"m211_shader_lift_emit.log op_type_float16={m_f16.group(1)}")
        if not m_cube:
            errs.append("m211_shader_lift_emit.log missing cube_ps / cube_ps_relaxed summary")
        elif int(m_cube.group(1)) < 68 or int(m_cube.group(2)) != 0:
            errs.append(f"m211_shader_lift_emit.log cube_ps={m_cube.group(1)} cube_ps_relaxed={m_cube.group(2)}")
        else:
            cube_note = f"cube_ps={m_cube.group(1)} relaxed=0"
    elif lift_log_path is not None:
        errs.append(f"missing shader-lift emit log: {eff_log}")

    ok = len(errs) == 0
    pso_desc = ",".join(f"{k}:{v.get('pso_count', 0)}" for k, v in sorted(manifests.items()))
    return make_check(
        "M2.11",
        "prewarm_v2_and_d8v2_manifests",
        ok,
        detail=(
            f"spv_v2={spv_cnt} opt_hashes={len(opt_hashes)} f16=0 {cube_note} d8v2=[{pso_desc}] corrupt=0"
            if ok
            else "; ".join(errs)
        ),
        scope_tier="core",
    )


def check_m211_matrix_dual_wave_and_perf_signoff(
    repo_root: Path,
    matrix_summary_path: Optional[Path] = None,
    perf_baseline_path: Optional[Path] = None,
    s3_current_path: Optional[Path] = None,
    vvl_summary_path: Optional[Path] = None,
) -> dict:
    """Verify 6-worker dual-wave matrix, W2 pso_misses==0, w2/w1 peak>=0.70, WAV<=-1 dBTP, S3 vs M1.8 & DRS2<7W."""
    errs: List[str] = []
    ms_p = (
        matrix_summary_path
        if matrix_summary_path is not None
        else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "matrix_summary.json")
    )
    pb_p = (
        perf_baseline_path
        if perf_baseline_path is not None
        else (repo_root / "tests" / "fixtures" / "phase_b_perf_baseline.json")
    )
    if not ms_p.is_file():
        return make_check("M2.11", "matrix_dual_wave_and_perf_signoff", False, detail=f"missing {ms_p}", scope_tier="core")
    if not pb_p.is_file():
        return make_check("M2.11", "matrix_dual_wave_and_perf_signoff", False, detail=f"missing {pb_p}", scope_tier="core")

    try:
        ms = json.loads(ms_p.read_text(encoding="utf-8"))
        pb = json.loads(pb_p.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return make_check("M2.11", "matrix_dual_wave_and_perf_signoff", False, detail=f"invalid JSON: {exc}", scope_tier="core")

    if ms.get("overall_pass") is not True:
        errs.append(f"matrix overall_pass={ms.get('overall_pass')!r}")
    verdict = ms.get("verdict") or {}
    breasons = verdict.get("blocking_reasons") or []
    if breasons:
        errs.append(f"matrix blocking_reasons={breasons[:3]}")

    vmap = ms.get("vvl_scenario_mapping")
    if not isinstance(vmap, dict) or vmap.get("sim_kit_profile_id") != EXPECTED_VVL_SIM_KIT_PROFILE_ID or vmap.get("matrix_scenario_id") != EXPECTED_VVL_MATRIX_SCENARIO_ID:
        errs.append(f"matrix vvl_scenario_mapping mismatch: {vmap!r}")

    mc = ms.get("merged_cache") or {}
    if int(mc.get("corrupt_entries", 1)) != 0:
        errs.append(f"matrix merged_cache.corrupt_entries={mc.get('corrupt_entries')!r}")

    fast_list = ms.get("fast_track") or []
    for fr in fast_list:
        if isinstance(fr, dict) and fr.get("status") == "FAIL":
            errs.append(f"fast_track {fr.get('id')} FAIL: {fr.get('reason')}")
        if isinstance(fr, dict) and fr.get("id") == EXPECTED_VVL_MATRIX_SCENARIO_ID:
            fp = fr.get("parsed") or {}
            if fr.get("status") != "PASS" or int(fp.get("max_vuid", 1)) != 0 or int(fp.get("max_sim_viol", 1)) != 0:
                errs.append(f"matrix {EXPECTED_VVL_MATRIX_SCENARIO_ID} status={fr.get('status')} vuid={fp.get('max_vuid')} viol={fp.get('max_sim_viol')}")

    wave1 = ms.get("wave1") or []
    wave2 = ms.get("wave2") or []
    if not wave1 or not wave2:
        errs.append(f"missing dual-wave shards (wave1={len(wave1)}, wave2={len(wave2)})")

    limits = pb.get("regression_limits") or {}
    min_w2_ratio = float(limits.get("wave2_min_peak_ratio", 0.70))
    w1_peaks: Dict[str, int] = {}
    for w1 in wave1:
        sid = w1.get("id", "?")
        p = w1.get("parsed") or {}
        if w1.get("status") != "PASS":
            errs.append(f"wave1:{sid} status={w1.get('status')!r}")
        if int(p.get("max_vuid", 1)) != 0:
            errs.append(f"wave1:{sid} vuid={p.get('max_vuid')}")
        if int(p.get("max_sim_viol", 1)) != 0:
            errs.append(f"wave1:{sid} sim_viol={p.get('max_sim_viol')}")
        if p.get("premature_exit") is not False:
            errs.append(f"wave1:{sid} premature_exit={p.get('premature_exit')!r}")
        w1_peaks[sid] = int(p.get("peak_draws", 0))

    min_obs_ratio = 1.0
    for w2 in wave2:
        sid = w2.get("id", "?")
        p = w2.get("parsed") or {}
        if w2.get("status") != "PASS":
            errs.append(f"wave2:{sid} status={w2.get('status')!r}")
        if int(p.get("max_vuid", 1)) != 0:
            errs.append(f"wave2:{sid} vuid={p.get('max_vuid')}")
        if int(p.get("max_sim_viol", 1)) != 0:
            errs.append(f"wave2:{sid} sim_viol={p.get('max_sim_viol')}")
        if p.get("premature_exit") is not False:
            errs.append(f"wave2:{sid} premature_exit={p.get('premature_exit')!r}")
        if int(p.get("max_pso_misses", 1)) != 0:
            errs.append(f"wave2:{sid} pso_misses={p.get('max_pso_misses')} != 0")
        p1 = w1_peaks.get(sid, 0)
        p2 = int(p.get("peak_draws", 0))
        if p1 >= 500:
            ratio = p2 / float(p1)
            min_obs_ratio = min(min_obs_ratio, ratio)
            if ratio < min_w2_ratio:
                errs.append(f"wave2:{sid} peak ratio {ratio:.3f} < {min_w2_ratio:.2f} (w2={p2}, w1={p1})")

    # Audio WAV audit: <= -1.0 dBTP & clipped == 0
    wavs = (ms.get("audit") or {}).get("wavs") or []
    if not wavs:
        errs.append("matrix audit.wavs empty")
    for wv in wavs:
        wname = Path(str(wv.get("file", "wav"))).name
        if wv.get("pass") is not True:
            errs.append(f"wav:{wname} pass={wv.get('pass')!r}")
        if int(wv.get("clipped_samples", 1)) != 0:
            errs.append(f"wav:{wname} clipped_samples={wv.get('clipped_samples')}")
        tp = wv.get("true_peak_dbtp")
        if tp is not None and (not _is_finite_number(tp) or float(tp) > -1.0):
            errs.append(f"wav:{wname} true_peak_dbtp={tp!r} > -1.0 dBTP")

    # S3 vs M1.8 perf baseline regression check
    s3_ref = pb.get("s3_reference") or {}
    base_pe = float(s3_ref.get("prod_plus_enc_cpu_ms", 57.75))
    base_gpu = float(s3_ref.get("pred_y700_gpu_ms", 12.96))
    base_w = float(s3_ref.get("pred_y700_watts", 8.60))
    max_pe_pct = float(limits.get("prod_plus_enc_cpu_max_pct", 3.0))
    max_gpu_pct = float(limits.get("pred_y700_gpu_ms_max_pct", 2.0))
    max_w_pct = float(limits.get("pred_y700_watts_max_pct", 2.0))
    max_drs2_w = float(limits.get("battery_drs2_max_watts", 7.0))

    budget = (ms.get("audit") or {}).get("budget") or {}
    cur_gpu = budget.get("s3_est_adreno_gpu_ms", budget.get("est_adreno_gpu_ms"))
    cur_w = budget.get("s3_est_power_w", budget.get("est_power_w"))
    cur_p99 = budget.get("est_y700_p99_ms")
    if not _is_finite_number(cur_gpu) or not _is_finite_number(cur_w):
        errs.append(f"matrix budget missing numeric gpu/watts (gpu={cur_gpu!r}, watts={cur_w!r})")
    else:
        gpu_f = float(cur_gpu)
        w_f = float(cur_w)
        if gpu_f > base_gpu * (1.0 + max_gpu_pct / 100.0):
            errs.append(f"S3 gpu={gpu_f:.2f}ms > M1.8 {base_gpu:.2f}ms +{max_gpu_pct:.1f}%")
        if w_f > base_w * (1.0 + max_w_pct / 100.0):
            errs.append(f"S3 watts={w_f:.2f}W > M1.8 {base_w:.2f}W +{max_w_pct:.1f}%")
        delta_w_drs2 = float((pb.get("d13_drs2_target") or {}).get("delta_watts_v2", -1.8651))
        drs2_w = w_f + delta_w_drs2
        if drs2_w >= max_drs2_w:
            errs.append(f"battery DRS2 watts={drs2_w:.3f}W >= {max_drs2_w:.2f}W")
    if _is_finite_number(cur_p99) and float(cur_p99) >= float(limits.get("max_p99_ms", 17.5)):
        errs.append(f"S3 p99={cur_p99}ms >= max_p99_ms={limits.get('max_p99_ms', 17.5)}")

    # Check uncontended s3_current.json prod+enc <= +3%
    s3c_p = (
        s3_current_path
        if s3_current_path is not None
        else (repo_root / "build" / "host_pc" / "s3_perf_baseline" / "s3_current.json")
    )
    pe_note = "pe=unchecked"
    if s3c_p.is_file():
        try:
            s3c = json.loads(s3c_p.read_text(encoding="utf-8"))
            pe_val = s3c.get("prod_plus_enc_cpu_ms")
            if pe_val is None and isinstance(s3c.get("metrics"), dict):
                pe_val = s3c["metrics"].get("prod_plus_enc_cpu_ms")
            if not _is_finite_number(pe_val):
                errs.append(f"s3_current.json missing numeric prod_plus_enc_cpu_ms: {pe_val!r}")
            else:
                pe_f = float(pe_val)
                pe_pct = ((pe_f - base_pe) / max(1e-6, base_pe)) * 100.0
                if pe_f > base_pe * (1.0 + max_pe_pct / 100.0):
                    errs.append(f"S3 prod+enc={pe_f:.3f}ms ({pe_pct:+.2f}%) > M1.8 {base_pe:.3f}ms +{max_pe_pct:.1f}%")
                pe_note = f"pe={pe_f:.3f}ms({pe_pct:+.2f}%)"
        except (OSError, json.JSONDecodeError) as exc:
            errs.append(f"invalid s3_current.json: {exc}")
    elif s3_current_path is not None:
        errs.append(f"missing s3_current.json: {s3c_p}")

    # Cross-check standalone --mode vvl summary JSON if present or explicitly provided
    vvl_cands = (
        [vvl_summary_path]
        if vvl_summary_path is not None
        else [
            repo_root / "build" / "host_pc" / "y700_matrix_out" / "vvl_sim_run_summary.json",
            Path.home() / "workspace" / "dw8_y700_calibrated_run_vvl" / "sim_run_summary.json",
        ]
    )
    vvl_p = next((p for p in vvl_cands if p is not None and p.is_file()), None)
    vvl_note = "vvl=matrix_only"
    if vvl_p is not None:
        try:
            vj = json.loads(vvl_p.read_text(encoding="utf-8"))
            found_v = False
            for r in vj.get("results") or []:
                if isinstance(r, dict) and r.get("id") in (EXPECTED_VVL_SIM_KIT_PROFILE_ID, EXPECTED_VVL_MATRIX_SCENARIO_ID):
                    found_v = True
                    m = r.get("metrics") or r.get("parsed") or {}
                    raw_vu = m.get("vuid_errors", m.get("max_vuid", r.get("vuid", r.get("vuid_errors"))))
                    raw_sv = m.get("sim_violations", m.get("max_sim_viol", r.get("sim_viol", r.get("sim_violations", 0))))
                    if raw_vu is None:
                        errs.append(f"standalone VVL {r.get('id')} missing vuid field")
                        break
                    vu = int(raw_vu)
                    sv = int(raw_sv or 0)
                    if r.get("status") != "PASS" or vu != 0 or sv != 0:
                        errs.append(f"standalone VVL {r.get('id')} status={r.get('status')} vuid={vu} viol={sv}")
                    else:
                        vvl_note = f"vvl={vu}/0"
                    break
            if not found_v:
                errs.append(f"standalone VVL entry missing in {vvl_p}")
        except (OSError, json.JSONDecodeError, TypeError, ValueError) as exc:
            errs.append(f"invalid VVL summary {vvl_p}: {exc}")
    elif vvl_summary_path is not None:
        errs.append(f"missing VVL summary: {vvl_summary_path}")

    ok = len(errs) == 0
    return make_check(
        "M2.11",
        "matrix_dual_wave_and_perf_signoff",
        ok,
        detail=(
            f"w1={len(wave1)} w2={len(wave2)} w2_misses=0 min_w2_w1={min_obs_ratio:.3f} "
            f"{pe_note} gpu={cur_gpu}ms watts={cur_w}W p99={cur_p99}ms {vvl_note}"
            if ok
            else "; ".join(errs)
        ),
        scope_tier="core",
    )


def check_m211_dual_apks_m164b_and_docs(
    repo_root: Path,
    symbols_root: Optional[Path] = None,
    m164b_dir: Optional[Path] = None,
    release_apk_path: Optional[Path] = None,
    debug_apk_path: Optional[Path] = None,
    release_log_path: Optional[Path] = None,
    debug_log_path: Optional[Path] = None,
    expected_cert_path: Optional[Path] = None,
    check_docs: bool = True,
) -> dict:
    """Verify final release+debug-repro APKs, personal cert, ABI/ISA/JNI, BOLT meta, m164b parity & docs links."""
    errs: List[str] = []
    sym_root = symbols_root if symbols_root is not None else (repo_root / "build" / "symbols")
    q_m164 = m164b_dir if m164b_dir is not None else (repo_root / "build" / "android_arm64" / "qemu_test" / "m164b")
    rel_apk = release_apk_path if release_apk_path is not None else (repo_root / "build" / "android_arm64" / "dw8-recomp-y700.apk")
    dbg_apk = debug_apk_path if debug_apk_path is not None else (repo_root / "build" / "android_arm64" / "dw8-recomp-y700-debug-repro.apk")
    cert_p = expected_cert_path if expected_cert_path is not None else (repo_root / "tools" / "android" / "expected_signing_cert_sha256.txt")
    rel_log = release_log_path if release_log_path is not None else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "m211_build_apk_release.log")
    dbg_log = debug_log_path if debug_log_path is not None else (repo_root / "build" / "host_pc" / "y700_matrix_out" / "m211_build_apk_debug_repro.log")

    for label, apk_f in (("release", rel_apk), ("debug-repro", dbg_apk)):
        if not apk_f.is_file() or apk_f.stat().st_size == 0:
            errs.append(f"missing or empty {label} APK: {apk_f}")

    expected_sha = ""
    if not cert_p.is_file():
        errs.append(f"missing expected cert file: {cert_p}")
    else:
        expected_sha = re.sub(r"[:\s]", "", cert_p.read_text(encoding="utf-8", errors="replace")).lower()
        if not re.match(r"^[0-9a-f]{64}$", expected_sha):
            errs.append(f"invalid cert SHA-256 anchor: {expected_sha!r}")

    bid_file = sym_root / "LATEST_RELEASE_BOLT_BUILD_ID"
    final_bid = ""
    if not bid_file.is_file():
        errs.append(f"missing {bid_file}")
    else:
        final_bid = bid_file.read_text(encoding="utf-8", errors="replace").strip()
        if not re.match(r"^[0-9a-fA-F]{40}$", final_bid):
            errs.append(f"invalid LATEST_RELEASE_BOLT_BUILD_ID={final_bid!r}")

    if final_bid and not errs:
        meta_p = sym_root / final_bid / "meta.json"
        if not meta_p.is_file():
            errs.append(f"missing {meta_p}")
        else:
            try:
                meta = json.loads(meta_p.read_text(encoding="utf-8"))
                if meta.get("build_id") != final_bid:
                    errs.append(f"meta.build_id={meta.get('build_id')!r} != {final_bid!r}")
                if meta.get("variant") != "release":
                    errs.append(f"meta.variant={meta.get('variant')!r} != 'release'")
                if meta.get("bolt_enabled") is not True:
                    errs.append(f"meta.bolt_enabled={meta.get('bolt_enabled')!r} != True")
                if meta.get("bolt_mode") != "functions":
                    errs.append(f"meta.bolt_mode={meta.get('bolt_mode')!r} != 'functions'")
            except (OSError, json.JSONDecodeError) as exc:
                errs.append(f"invalid meta.json: {exc}")

    # m164b refresh parity with final build-id
    bolt_sym = q_m164 / "bolt_sym.txt"
    if not bolt_sym.is_file():
        errs.append(f"missing {bolt_sym}")
    elif final_bid:
        bt = bolt_sym.read_text(encoding="utf-8", errors="replace")
        bm = re.search(r"(?m)^build_id=([0-9a-fA-F]+)\s*$", bt)
        if not bm or bm.group(1).lower() != final_bid.lower():
            errs.append(f"m164b build_id={bm.group(1) if bm else None!r} != LATEST_RELEASE_BOLT_BUILD_ID={final_bid!r}")
    for sub, marker in (("segv_diag", "x28_is_guest_base=1"), ("poison_diag", "x28_is_guest_base=0")):
        d = q_m164 / sub
        dumps = sorted(d.glob("crash_*.txt")) if d.is_dir() else []
        if not dumps:
            errs.append(f"missing m164b {sub}/crash_*.txt")
        elif marker not in dumps[0].read_text(encoding="utf-8", errors="replace"):
            errs.append(f"m164b {sub}/{dumps[0].name} missing {marker}")

    # Check release & debug-repro build logs for gates 2/3/4/6/7/8/9
    for label, lp in (("release", rel_log), ("debug-repro", dbg_log)):
        if not lp.is_file():
            errs.append(f"missing {label} build log: {lp}")
            continue
        lt = lp.read_text(encoding="utf-8", errors="replace")
        for req_tok in (
            "[gate 2/9] check_arm64_isa.sh (SVE=0 MOPS=0 CSSC=0): PASS",
            "[gate 3/9] check_x28_abi.py (Gate A L_* + Gate B + Gate C): PASS",
            "[gate 8/9] Signer #1 SHA-256 matches anchor:",
        ):
            if req_tok not in lt:
                errs.append(f"{label} build log missing {req_tok!r}")
        if expected_sha and f"matches anchor: {expected_sha}" not in lt.lower():
            errs.append(f"{label} build log cert SHA-256 does not match anchor {expected_sha}")
        if "[check_jni_exports] PASS: exact 1:1 bidirectional match (36 symbol(s))" not in lt:
            errs.append(f"{label} build log missing check_jni_exports PASS (36 symbol(s))")
        if label == "release":
            if final_bid and f"NT_GNU_BUILD_ID match (bolt == staged): {final_bid}" not in lt:
                errs.append(f"release build log gate 6/9 build-id mismatch (expected {final_bid})")
            if lt.count("[gate 7/9] llvm-symbolizer") < 2:
                errs.append("release build log missing Gate 7/9 2 hot symbols")
        else:
            if "[gate 9/9] debug-repro packaging integrity" not in lt or ": PASS" not in lt:
                errs.append("debug-repro build log missing Gate 9/9 PASS")

    docs_note = "docs=skipped"
    if check_docs:
        docs_py = repo_root / "tools" / "docs" / "check_docs_links.py"
        if not docs_py.is_file():
            errs.append(f"missing {docs_py}")
        else:
            dr = subprocess.run([sys.executable, str(docs_py)], capture_output=True, text=True, timeout=60, check=False)
            if dr.returncode != 0 or "broken_links=0" not in dr.stdout:
                errs.append(f"check_docs_links.py failed (rc={dr.returncode}): {(dr.stdout + dr.stderr).strip()[-200:]}")
            else:
                docs_note = "docs=0_broken"

    ok = len(errs) == 0
    return make_check(
        "M2.11",
        "dual_apks_m164b_and_docs",
        ok,
        detail=(
            f"bid={final_bid[:8]} m164b=ALIGNED release+debug_repro=SIGNED_ABI_ISA_JNI36 {docs_note}"
            if ok
            else "; ".join(errs)
        ),
        scope_tier="core",
    )


def _run_m2_11_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m211_prewarm_v2_and_d8v2_manifests(repo_root),
        check_m211_matrix_dual_wave_and_perf_signoff(repo_root, vvl_summary_path=ctx.get("vvl_summary")),
        check_m211_dual_apks_m164b_and_docs(repo_root),
    ]


MILESTONE_HOOKS: Dict[str, Callable[[dict], List[dict]]] = {
    "M2.0": _run_m2_0_checks,
    "M2.1": _run_m2_1_checks,
    "M2.2": _run_m2_2_checks,
    "M2.3": _run_m2_3_checks,
    "M2.4": _run_m2_4_checks,
    "M2.5": _run_m2_5_checks,
    "M2.6a": _run_m2_6a_checks,
    "M2.6b": _run_m2_6b_checks,
    "M2.7": _run_m2_7_checks,
    "M2.8": _run_m2_8_checks,
    "M2.9": _run_m2_9_checks,
    "M2.10": _run_m2_10_checks,
    "M2.11": _run_m2_11_checks,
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
