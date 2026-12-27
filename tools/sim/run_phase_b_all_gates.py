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
        cg_clean = "\n".join(_strip_hash_comment(ln) for ln in cg_py.read_text(encoding="utf-8", errors="replace").splitlines())
        if "def estimate_ir_function_bytes" not in cg_clean:
            errs.append("cg_cluster.py missing estimate_ir_function_bytes Pass-1 IR estimator")
        if re.search(r"\bDIRECT_CALL_WRAPPERS\b", cg_clean) and '"""' not in cg_clean:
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
# Extensible Milestone Hook Registry (M2.0, M2.1 active; M2.2..M2.11 plug in here)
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


def _run_m2_1_checks(ctx: dict) -> List[dict]:
    repo_root: Path = ctx["repo_root"]
    return [
        check_m21_ir_chunk_packing_and_speedup(repo_root),
        check_m21_chunk_equivalence(repo_root),
        check_m21_bolt_functions_and_m164b(repo_root),
        check_m21_mops_regex_and_double_blind(repo_root, sim_kit=ctx.get("sim_kit")),
    ]


MILESTONE_HOOKS: Dict[str, Callable[[dict], List[dict]]] = {
    "M2.0": _run_m2_0_checks,
    "M2.1": _run_m2_1_checks,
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
