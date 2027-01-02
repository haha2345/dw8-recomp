#!/usr/bin/env python3
"""
tools/lift/verify_chunk_equivalence.py

Deterministic chunk-repacking equivalence verifier for dw8-recomp (Phase B M2.1 / M2.5):
  - Extracts all 25,901 `L_00XXXXXX` composite function bodies (`_orig` + `_native` + `main`)
    across `generated/chunks/dw8_chunk_*.c` plus `dw8_lifted_table.c` dispatch entries.
  - Normalizes chunk-numbered inline-cache identifiers (`_ic_c\\d+`, `_ic_j\\d+`, `_ic_sw\\d+`,
    `_ic_[cjsw]+\\d+`) per function in order of first appearance to `_ic_slot_0`, `_ic_slot_1`, ...
  - Computes per-function normalized C body SHA-256, disassembled x86 VA trace SHA-256,
    and direct `L_00XXXXXX` callee sets.
  - Compares `libdw8_lifted.a` `llvm-nm --defined-only` defined symbol set (all global/weak
    defined symbols `T`/`W`/`R`/`D` + per-function `_ic_*` local BSS slot counts).
  - Supports `--snapshot <out.json>`, `--baseline <snap.json>`, `--allow-wrapper <hex_va>`
    (exempting only the wrapped callee's EFLAGS body and its baseline direct callers while still
    enforcing x86 instruction-trace identity), and `--self-test`.
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_CHUNKS_DIR = REPO_ROOT / "generated" / "chunks"
DEFAULT_ARCHIVE_PATH = REPO_ROOT / "build" / "lifted" / "libdw8_lifted.a"
SNAPSHOT_SCHEMA = "dw8-chunk-equivalence-snapshot/v1"
DEFAULT_EXPECTED_FUNCS = 25901

# Exact 18 Launch.exe functions containing stmxcsr (14) or ldmxcsr (4) (Phase C M3.1 / RT-C07).
EXACT_18_MXCSR_FUNCS: Tuple[str, ...] = (
    "L_005B1BB0",
    "L_005B2140",
    "L_005B3E70",
    "L_005B40C0",
    "L_005B420C",
    "L_005B42A0",
    "L_005B47A0",
    "L_005B4A30",
    "L_005B4B60",
    "L_005B4C90",
    "L_005BC438",
    "L_005BC481",
    "L_005BC493",
    "L_005BC49C",
    "L_005C6582",
    "L_009CD5E0",
    "L_009CD730",
    "L_009CD8D0",
)

_TOP_FUNC_HDR_RE = re.compile(
    r"^(?:__attribute__\(\(weak,\s*noinline\)\)\s+void|DW8_WEAK_SYM\s+void|static\s+void|static\s+uint32_t|void)\s+"
    r"(?:(__imp__|_dw8_base_)?(L_[0-9A-Fa-f]{8})(_native)?)\s*\("
)
_BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/")
_IC_IDENT_RE = re.compile(r"\b_ic_[cjsw]+\d+\b")
_INSN_TRACE_RE = re.compile(r"/\*\s*([0-9A-Fa-f]{8}(?:\+[0-9A-Fa-f]{8})?):")
_DIRECT_CALL_RE = re.compile(r"\b(L_[0-9A-Fa-f]{8})\s*\(\s*c\s*\)")
_TABLE_ENTRY_RE = re.compile(r"\{\s*0x([0-9A-Fa-f]{8})u\s*,\s*(L_[0-9A-Fa-f]{8})\s*\}")
_IC_BSS_SYM_RE = re.compile(r"^(?:__imp__)?(L_[0-9A-Fa-f]{8})\._ic_[cjsw]+\d+$")


def find_llvm_nm(explicit: Optional[str] = None) -> Optional[str]:
    if explicit:
        p = Path(explicit)
        if p.is_file():
            return str(p)
        w = shutil.which(explicit)
        return w
    ndk_env = os.environ.get("ANDROID_NDK_HOME") or os.environ.get("NDK_HOME") or ""
    sdk_env = os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT") or str(Path.home() / "android-sdk")
    candidates = []
    if ndk_env:
        for tag in ("darwin-x86_64", "linux-x86_64", "windows-x86_64"):
            candidates.append(str(Path(ndk_env) / "toolchains" / "llvm" / "prebuilt" / tag / "bin" / "llvm-nm"))
    for tag in ("darwin-x86_64", "linux-x86_64"):
        candidates.append(str(Path(sdk_env) / "ndk" / "28.2.13676358" / "toolchains" / "llvm" / "prebuilt" / tag / "bin" / "llvm-nm"))
    candidates.extend([
        str(Path.home() / "Library/Android/sdk/ndk/28.2.13676358/toolchains/llvm/prebuilt/darwin-x86_64/bin/llvm-nm"),
        "/opt/android-ndk/current/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm",
    ])
    for tool_name in ("llvm-nm", "llvm-nm-18", "llvm-nm-19", "llvm-nm-17", "nm"):
        w = shutil.which(tool_name)
        if w:
            candidates.append(w)
    for cand in candidates:
        if cand and Path(cand).is_file():
            return cand
    return None


def normalize_wrapper_va(raw: str) -> str:
    s = raw.strip()
    if s.upper().startswith("L_"):
        val = int(s[2:], 16)
    else:
        val = int(s, 16) if s.lower().startswith("0x") else int(s, 16)
    if not (0 <= val <= 0xFFFFFFFF):
        raise ValueError(f"wrapper VA out of 32-bit range: {raw!r}")
    return f"L_{val:08X}"


def normalize_ic_identifiers(func_body: str) -> Tuple[str, int]:
    """Normalize `_ic_[cjsw]+\\d+` tokens within a function to `_ic_slot_0..N-1`."""
    mapping: Dict[str, str] = {}

    def _repl(m: re.Match) -> str:
        tok = m.group(0)
        slot = mapping.get(tok)
        if slot is None:
            slot = f"_ic_slot_{len(mapping)}"
            mapping[tok] = slot
        return slot

    norm = _IC_IDENT_RE.sub(_repl, func_body)
    return norm, len(mapping)


def parse_chunks_directory(chunks_dir: Path) -> dict:
    if not chunks_dir.is_dir():
        raise FileNotFoundError(f"chunks directory not found: {chunks_dir}")

    chunk_files = sorted(chunks_dir.glob("dw8_chunk_*.c"))
    if not chunk_files:
        raise ValueError(f"no dw8_chunk_*.c files found in {chunks_dir}")

    func_blocks: Dict[str, List[Tuple[str, str, str]]] = {}
    chunk_stats: List[dict] = []

    for cf in chunk_files:
        raw_bytes = cf.read_bytes()
        txt = raw_bytes.decode("utf-8")
        lines = txt.splitlines()
        i = 0
        n = len(lines)
        fn_in_chunk = 0
        while i < n:
            m = _TOP_FUNC_HDR_RE.match(lines[i])
            if not m:
                i += 1
                continue
            fn_name = m.group(2).upper()
            prefix = m.group(1) or ""
            suffix = m.group(3) or ""
            if suffix == "_native":
                kind = "_native"
            elif prefix == "__imp__":
                kind = "__imp__"
            elif prefix == "_dw8_base_":
                kind = "_base"
            else:
                kind = "main"
            start_i = i
            i += 1
            if i >= n or lines[i].strip() != "{":
                raise ValueError(f"malformed function opening brace at {cf}:{i + 1} for {prefix}{fn_name}{suffix}")
            depth = 0
            while i < n:
                clean_ln = _BLOCK_COMMENT_RE.sub("", lines[i])
                depth += clean_ln.count("{") - clean_ln.count("}")
                i += 1
                if depth == 0:
                    break
            if depth != 0:
                raise ValueError(f"unclosed brace in {cf} starting at line {start_i + 1} for {fn_name}")
            blk = "\n".join(lines[start_i:i])
            func_blocks.setdefault(fn_name, []).append((kind, cf.name, blk))
            if kind == "main":
                fn_in_chunk += 1
        chunk_stats.append({
            "file": cf.name,
            "size_bytes": len(raw_bytes),
            "function_count": fn_in_chunk,
        })

    functions_meta: Dict[str, dict] = {}
    duplicate_mains: List[str] = []
    total_ic_slots = 0

    for fn_name in sorted(func_blocks.keys()):
        blks = func_blocks[fn_name]
        kinds = [k for k, _, _ in blks]
        if kinds.count("main") != 1:
            duplicate_mains.append(f"{fn_name}:{kinds}")
        chunk_owners = {cname for _, cname, _ in blks}
        if len(chunk_owners) != 1:
            raise ValueError(f"function {fn_name} split across multiple chunks: {sorted(chunk_owners)}")

        composite_raw = "\n\n".join(b for _, _, b in blks)
        norm_body, ic_count = normalize_ic_identifiers(composite_raw)
        total_ic_slots += ic_count
        body_sha = hashlib.sha256(norm_body.encode("utf-8")).hexdigest()

        # Extract x86 instruction trace from primary implementation (_native if present, else __imp__, else main)
        primary_blks = (
            [b for k, _, b in blks if k == "_native"]
            or [b for k, _, b in blks if k == "__imp__"]
            or [b for k, _, b in blks if k == "main"]
        )
        insn_addrs = _INSN_TRACE_RE.findall(primary_blks[0]) if primary_blks else []
        insn_sig_sha = hashlib.sha256(",".join(a.upper() for a in insn_addrs).encode("utf-8")).hexdigest()

        # Record direct callees (excluding self-call / own __imp__ body)
        callees = sorted({
            c.upper()
            for c in _DIRECT_CALL_RE.findall(composite_raw)
            if c.upper() != fn_name
        })

        functions_meta[fn_name] = {
            "sha256": body_sha,
            "insn_sig_sha256": insn_sig_sha,
            "insn_count": len(insn_addrs),
            "ic_slots": ic_count,
            "kinds": kinds,
            "direct_callees": callees,
            "chunk": next(iter(chunk_owners)),
        }

    if duplicate_mains:
        raise ValueError(f"functions without unique main definition: {duplicate_mains[:10]}")

    # Check dw8_lifted_table.c if present
    table_path = chunks_dir / "dw8_lifted_table.c"
    table_sha256: Optional[str] = None
    table_count: Optional[int] = None
    if table_path.is_file():
        table_bytes = table_path.read_bytes()
        table_txt = table_bytes.decode("utf-8")
        entries = [(f"0x{va.upper()}", fn.upper()) for va, fn in _TABLE_ENTRY_RE.findall(table_txt)]
        table_count = len(entries)
        expected_entries = [(f"0x{fn[2:]}", fn) for fn in sorted(functions_meta.keys())]
        if entries != expected_entries:
            raise ValueError(
                f"dw8_lifted_table.c mismatch: table_entries={len(entries)} vs chunk_functions={len(expected_entries)}"
            )
        table_sha256 = hashlib.sha256(table_bytes).hexdigest()

    sizes = [c["size_bytes"] for c in chunk_stats]
    max_chunk = max(chunk_stats, key=lambda c: c["size_bytes"])
    return {
        "chunk_file_count": len(chunk_files),
        "tu_count": len(chunk_files) + (1 if table_path.is_file() else 0),
        "total_chunk_bytes": sum(sizes),
        "max_chunk_bytes": max_chunk["size_bytes"],
        "max_chunk_file": max_chunk["file"],
        "min_chunk_bytes": min(sizes),
        "function_count": len(functions_meta),
        "total_ic_slots": total_ic_slots,
        "table_entry_count": table_count,
        "table_sha256": table_sha256,
        "functions": functions_meta,
    }


def extract_archive_symbols(archive_path: Path, llvm_nm_bin: str) -> dict:
    if not archive_path.is_file():
        raise FileNotFoundError(f"archive not found: {archive_path}")
    proc = subprocess.run(
        [llvm_nm_bin, "--defined-only", str(archive_path)],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"llvm-nm failed (rc={proc.returncode}): {proc.stderr.strip()}")

    extern_syms: Set[str] = set()
    l_func_syms: Set[str] = set()
    ic_bss_counts: Dict[str, int] = collections.Counter()

    for raw_ln in proc.stdout.splitlines():
        ln = raw_ln.strip()
        if not ln or ln.endswith(":"):
            continue
        parts = ln.split()
        if len(parts) >= 3 and all(ch in "0123456789abcdefABCDEF" for ch in parts[0]):
            st, sname = parts[1], parts[2]
        elif len(parts) == 2 and len(parts[0]) == 1:
            st, sname = parts[0], parts[1]
        else:
            continue

        if len(st) == 1 and st.isupper():
            extern_syms.add(f"{st} {sname}")
            if st in ("T", "W") and re.match(r"^L_[0-9A-Fa-f]{8}$", sname):
                l_func_syms.add(sname.upper())
        elif st in ("b", "d"):
            m_ic = _IC_BSS_SYM_RE.match(sname)
            if m_ic:
                ic_bss_counts[m_ic.group(1).upper()] += 1

    if not extern_syms:
        raise ValueError(f"llvm-nm returned 0 global defined symbols for {archive_path}")

    return {
        "archive_path": str(archive_path),
        "archive_size_bytes": archive_path.stat().st_size,
        "extern_symbol_count": len(extern_syms),
        "defined_l_func_count": len(l_func_syms),
        "total_ic_bss_symbols": sum(ic_bss_counts.values()),
        "extern_symbols": sorted(extern_syms),
        "ic_bss_counts": dict(sorted(ic_bss_counts.items())),
    }


def build_snapshot(
    chunks_dir: Path,
    archive_path: Optional[Path] = None,
    llvm_nm_bin: Optional[str] = None,
    expected_count: int = DEFAULT_EXPECTED_FUNCS,
) -> dict:
    parsed = parse_chunks_directory(chunks_dir)
    if expected_count > 0 and parsed["function_count"] != expected_count:
        raise ValueError(
            f"expected {expected_count} lifted functions in {chunks_dir}, found {parsed['function_count']}"
        )

    archive_info: Optional[dict] = None
    if archive_path is not None:
        nm_tool = find_llvm_nm(llvm_nm_bin)
        if not nm_tool:
            raise RuntimeError("could not locate llvm-nm (or nm) binary for archive symbol verification")
        archive_info = extract_archive_symbols(archive_path, nm_tool)
        if archive_info["defined_l_func_count"] != parsed["function_count"]:
            raise ValueError(
                f"archive L_* symbol count ({archive_info['defined_l_func_count']}) != "
                f"chunk function count ({parsed['function_count']})"
            )

    return {
        "schema": SNAPSHOT_SCHEMA,
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "chunks_dir": str(chunks_dir),
        "summary": {
            "function_count": parsed["function_count"],
            "chunk_file_count": parsed["chunk_file_count"],
            "tu_count": parsed["tu_count"],
            "total_chunk_bytes": parsed["total_chunk_bytes"],
            "max_chunk_bytes": parsed["max_chunk_bytes"],
            "max_chunk_file": parsed["max_chunk_file"],
            "min_chunk_bytes": parsed["min_chunk_bytes"],
            "total_ic_slots": parsed["total_ic_slots"],
            "table_entry_count": parsed["table_entry_count"],
            "table_sha256": parsed["table_sha256"],
        },
        "archive": archive_info,
        "functions": parsed["functions"],
    }


def compare_snapshots(
    baseline: dict,
    current: dict,
    allowed_wrappers: Optional[List[str]] = None,
    allow_mxcsr_funcs: bool = False,
    require_archive: bool = True,
    expected_count: int = DEFAULT_EXPECTED_FUNCS,
    require_identical_chunk_boundaries: bool = False,
) -> dict:
    if allow_mxcsr_funcs:
        require_identical_chunk_boundaries = True
    errs: List[str] = []
    if baseline.get("schema") != SNAPSHOT_SCHEMA:
        errs.append(f"invalid baseline schema: {baseline.get('schema')!r}")
    if current.get("schema") != SNAPSHOT_SCHEMA:
        errs.append(f"invalid current schema: {current.get('schema')!r}")

    base_funcs: Dict[str, dict] = baseline.get("functions") or {}
    cur_funcs: Dict[str, dict] = current.get("functions") or {}

    if expected_count > 0:
        if len(base_funcs) != expected_count:
            errs.append(f"baseline function_count={len(base_funcs)} != {expected_count}")
        if len(cur_funcs) != expected_count:
            errs.append(f"current function_count={len(cur_funcs)} != {expected_count}")

    base_keys = set(base_funcs.keys())
    cur_keys = set(cur_funcs.keys())
    missing_fns = sorted(base_keys - cur_keys)
    extra_fns = sorted(cur_keys - base_keys)
    if missing_fns:
        errs.append(f"missing functions ({len(missing_fns)}): {missing_fns[:10]}")
    if extra_fns:
        errs.append(f"extra functions ({len(extra_fns)}): {extra_fns[:10]}")

    wrapper_targets: Set[str] = set()
    for w in allowed_wrappers or []:
        wrapper_targets.add(normalize_wrapper_va(w))

    missing_wrappers = sorted(w for w in wrapper_targets if w not in base_keys or w not in cur_keys)
    if missing_wrappers:
        errs.append(f"--allow-wrapper target(s) not in lifted function set: {missing_wrappers}")

    # Determine tightly scoped wrapper / mxcsr exemption set:
    # - --allow-wrapper: ONLY the wrapped callee itself + functions that directly called it in baseline.
    # - --allow-mxcsr-funcs: ONLY the exact 18 L_00XXXXXX mxcsr functions themselves (NEVER their callers).
    exempt_eligible: Dict[str, str] = {}
    for w in sorted(wrapper_targets):
        if w in base_keys:
            exempt_eligible[w] = f"wrapped_callee({w})"
        for fn, meta in base_funcs.items():
            if w in (meta.get("direct_callees") or []):
                exempt_eligible.setdefault(fn, f"direct_caller_of({w})")
    if allow_mxcsr_funcs:
        for mx_fn in EXACT_18_MXCSR_FUNCS:
            if mx_fn in base_keys:
                exempt_eligible.setdefault(mx_fn, f"mxcsr_relift({mx_fn})")

    exact_matches = 0
    exempted_diffs: List[dict] = []
    unexpected_mismatches: List[str] = []
    exempt_insn_trace_failures: List[str] = []
    chunk_boundary_drifts: List[str] = []

    for fn in sorted(base_keys & cur_keys):
        b_meta = base_funcs[fn]
        c_meta = cur_funcs[fn]
        if require_identical_chunk_boundaries:
            b_chk = b_meta.get("chunk")
            c_chk = c_meta.get("chunk")
            if b_chk and c_chk and b_chk != c_chk:
                chunk_boundary_drifts.append(f"{fn}:{b_chk}->{c_chk}")
        if b_meta.get("sha256") == c_meta.get("sha256"):
            exact_matches += 1
        elif fn in exempt_eligible:
            # Even exempted wrapper functions/callers MUST preserve exact disassembled x86 instruction sequence
            if b_meta.get("insn_sig_sha256") != c_meta.get("insn_sig_sha256"):
                exempt_insn_trace_failures.append(
                    f"{fn} ({exempt_eligible[fn]}: x86 instruction trace mutated!)"
                )
            else:
                exempted_diffs.append({
                    "function": fn,
                    "reason": exempt_eligible[fn],
                    "baseline_sha256": b_meta.get("sha256"),
                    "current_sha256": c_meta.get("sha256"),
                })
        else:
            unexpected_mismatches.append(fn)

    b_chunks = (baseline.get("summary") or {}).get("chunk_file_count")
    c_chunks = (current.get("summary") or {}).get("chunk_file_count")
    if require_identical_chunk_boundaries and b_chunks != c_chunks:
        errs.append(f"chunk_file_count drift: baseline={b_chunks} current={c_chunks}")
    if chunk_boundary_drifts:
        errs.append(
            f"chunk boundary drift ({len(chunk_boundary_drifts)}): {chunk_boundary_drifts[:10]}"
        )
    if exempt_insn_trace_failures:
        errs.append("wrapper-exempted function x86 trace mismatch: " + "; ".join(exempt_insn_trace_failures[:10]))
    if unexpected_mismatches:
        errs.append(
            f"function body SHA-256 mismatch ({len(unexpected_mismatches)}): {unexpected_mismatches[:15]}"
        )

    # Check dw8_lifted_table.c SHA-256 if both present
    b_tbl = (baseline.get("summary") or {}).get("table_sha256")
    c_tbl = (current.get("summary") or {}).get("table_sha256")
    if b_tbl and c_tbl and b_tbl != c_tbl:
        errs.append(f"dw8_lifted_table.c SHA-256 mismatch: baseline={b_tbl} current={c_tbl}")

    # Check llvm-nm --defined-only symbol equivalence on libdw8_lifted.a
    b_arch = baseline.get("archive")
    c_arch = current.get("archive")
    nm_checked = False
    nm_extern_matched = 0
    nm_ic_bss_matched = 0

    if require_archive and (b_arch is None or c_arch is None):
        errs.append(
            f"missing archive symbol data (require_archive=True, baseline_has_archive={b_arch is not None}, "
            f"current_has_archive={c_arch is not None})"
        )
    elif b_arch is not None and c_arch is not None:
        nm_checked = True
        b_ext = set(b_arch.get("extern_symbols") or [])
        c_ext = set(c_arch.get("extern_symbols") or [])
        miss_sym = sorted(b_ext - c_ext)
        extra_sym = sorted(c_ext - b_ext)
        if miss_sym:
            errs.append(f"llvm-nm missing defined symbols ({len(miss_sym)}): {miss_sym[:10]}")
        if extra_sym:
            errs.append(f"llvm-nm extra defined symbols ({len(extra_sym)}): {extra_sym[:10]}")
        if not miss_sym and not extra_sym:
            nm_extern_matched = len(c_ext)

        b_ic = b_arch.get("ic_bss_counts") or {}
        c_ic = c_arch.get("ic_bss_counts") or {}
        if b_ic != c_ic:
            ic_diffs = sorted(k for k in (set(b_ic.keys()) | set(c_ic.keys())) if b_ic.get(k) != c_ic.get(k))
            errs.append(
                f"llvm-nm per-function _ic_* BSS slot count mismatch ({len(ic_diffs)} funcs): "
                + ", ".join(f"{k}:{b_ic.get(k,0)}->{c_ic.get(k,0)}" for k in ic_diffs[:10])
            )
        else:
            nm_ic_bss_matched = int(c_arch.get("total_ic_bss_symbols", 0))

    ok = len(errs) == 0
    return {
        "ok": ok,
        "total_functions": len(cur_funcs),
        "exact_sha256_matches": exact_matches,
        "allowed_wrappers": sorted(wrapper_targets),
        "allow_mxcsr_funcs": allow_mxcsr_funcs,
        "exempted_functions": exempted_diffs,
        "unexpected_mismatch_count": len(unexpected_mismatches),
        "unexpected_mismatches": unexpected_mismatches[:25],
        "missing_functions": missing_fns[:25],
        "extra_functions": extra_fns[:25],
        "nm_checked": nm_checked,
        "nm_extern_symbols_matched": nm_extern_matched,
        "nm_ic_bss_symbols_matched": nm_ic_bss_matched,
        "baseline_chunks": (baseline.get("summary") or {}).get("chunk_file_count"),
        "current_chunks": (current.get("summary") or {}).get("chunk_file_count"),
        "chunk_boundary_drifts": chunk_boundary_drifts[:25],
        "current_max_chunk_bytes": (current.get("summary") or {}).get("max_chunk_bytes"),
        "errors": errs,
    }


def run_self_test() -> int:
    """Built-in double-blind self-test (positive control + fault injections + --allow-wrapper)."""
    f1 = (
        "void __imp__L_00401000(CPU * __restrict c)\n"
        "{\n"
        "    uint8_t * const _dw8_m = DW8_MEM_BASE_PTR;\n"
        "    (void)_dw8_m;\n"
        "    { uint32_t _ct = c->eax; push32(c, 0x00401005u); static dw8_ic_bimorphic_t _ic_c91 = {{0u, 0u, NULL}, {0u, 0u, NULL}}; dw8_ic2_call(c, &_ic_c91, _ct); } /* 00401000: call eax */\n"
        "    default: { static dw8_ic_bimorphic_t _ic_sw402 = {{0u, 0u, NULL}, {0u, 0u, NULL}}; dw8_ic2_call(c, &_ic_sw402, _jt); return; } /* 00401002: jmp dword ptr [eax*4] */\n"
        "}\n\n"
        "__attribute__((weak, noinline)) void L_00401000(CPU * __restrict c)\n"
        "{\n"
        "    __imp__L_00401000(c);\n"
        "}\n"
    )
    f2_base = (
        "void __imp__L_005158A0(CPU * __restrict c)\n"
        "{\n"
        "    c->esp -= 4u; /* 005158A0: sub esp, 4 */\n"
        "    push32(c, 0x005158A8u); L_00515A60(c); /* 005158A3: call 0x515a60 */\n"
        "    c->esp += 4u; return; /* 005158A8: ret */\n"
        "}\n\n"
        "__attribute__((weak, noinline)) void L_005158A0(CPU * __restrict c)\n"
        "{\n"
        "    __imp__L_005158A0(c);\n"
        "}\n"
    )
    f3_base = (
        "static void _dw8_base_L_00515A60(CPU * __restrict c)\n"
        "{\n"
        "    c->eax += 1u; /* 00515A60: add eax, 1 */\n"
        "    c->esp += 4u; return; /* 00515A63: ret */\n"
        "}\n\n"
        "static uint32_t L_00515A60_native(CPU * __restrict c)\n"
        "{\n"
        "    c->eax += 1u; /* 00515A60: add eax, 1 */\n"
        "    return c->eax; /* 00515A63: ret */\n"
        "}\n\n"
        "void __imp__L_00515A60(CPU * __restrict c)\n"
        "{\n"
        "    if (DW8_UNLIKELY(g_dw8_force_orig)) { _dw8_base_L_00515A60(c); return; }\n"
        "    c->eax = L_00515A60_native(c);\n"
        "    c->esp += 4u;\n"
        "}\n\n"
        "__attribute__((weak, noinline)) void L_00515A60(CPU * __restrict c)\n"
        "{\n"
        "    __imp__L_00515A60(c);\n"
        "}\n"
    )
    tbl = (
        '#include "cpu.h"\n'
        "const dw8_func_entry_t g_dw8_lifted_funcs[] = {\n"
        "    { 0x00401000u, L_00401000 },\n"
        "    { 0x005158A0u, L_005158A0 },\n"
        "    { 0x00515A60u, L_00515A60 },\n"
        "};\n"
    )

    with tempfile.TemporaryDirectory(prefix="dw8_verify_eq_test_") as td:
        base_dir = Path(td) / "base"
        cur_dir = Path(td) / "cur"
        base_dir.mkdir()
        cur_dir.mkdir()

        # Baseline: 3 separate chunks
        (base_dir / "dw8_chunk_000.c").write_text(f1, encoding="utf-8")
        (base_dir / "dw8_chunk_001.c").write_text(f2_base, encoding="utf-8")
        (base_dir / "dw8_chunk_002.c").write_text(f3_base, encoding="utf-8")
        (base_dir / "dw8_lifted_table.c").write_text(tbl, encoding="utf-8")

        # Current: packed into 1 chunk with DIFFERENT _ic_c / _ic_sw numbers
        f1_repacked = f1.replace("_ic_c91", "_ic_c1").replace("_ic_sw402", "_ic_sw1")
        (cur_dir / "dw8_chunk_000.c").write_text("\n".join([f3_base, f1_repacked, f2_base]), encoding="utf-8")
        (cur_dir / "dw8_lifted_table.c").write_text(tbl, encoding="utf-8")

        snap_base = build_snapshot(base_dir, archive_path=None, expected_count=3)
        snap_cur = build_snapshot(cur_dir, archive_path=None, expected_count=3)

        # 1. Positive control: 3/3 exact match across repacking + IC renumbering
        rep_ok = compare_snapshots(snap_base, snap_cur, require_archive=False, expected_count=3)
        assert rep_ok["ok"] is True and rep_ok["exact_sha256_matches"] == 3, rep_ok

        # 2. Fault injection: mutate 1 statement inside _native body -> MUST FAIL
        f3_mut = f3_base.replace("c->eax += 1u;", "c->eax += 2u;", 1)
        (cur_dir / "dw8_chunk_000.c").write_text("\n".join([f3_mut, f1_repacked, f2_base]), encoding="utf-8")
        snap_mut = build_snapshot(cur_dir, archive_path=None, expected_count=3)
        rep_mut = compare_snapshots(snap_base, snap_mut, require_archive=False, expected_count=3)
        assert rep_mut["ok"] is False and "L_00515A60" in rep_mut["unexpected_mismatches"], rep_mut

        # 3. Wrapper mode (--allow-wrapper 0x00515A60): caller swaps call target + callee updates EFLAGS -> PASS
        f2_wrap = f2_base.replace("L_00515A60(c);", "dw8_ktgl_cam_persp_wrapper(c);")
        f3_eflags = f3_base.replace("c->eax += 1u;", "c->eax = flags_add(c, c->eax, 1u, 4);")
        (cur_dir / "dw8_chunk_000.c").write_text("\n".join([f3_eflags, f1_repacked, f2_wrap]), encoding="utf-8")
        snap_wrap = build_snapshot(cur_dir, archive_path=None, expected_count=3)
        rep_wrap_no_flag = compare_snapshots(snap_base, snap_wrap, require_archive=False, expected_count=3)
        assert rep_wrap_no_flag["ok"] is False, "Wrapper changes without --allow-wrapper MUST fail!"
        rep_wrap_ok = compare_snapshots(
            snap_base, snap_wrap, allowed_wrappers=["0x00515A60"], require_archive=False, expected_count=3
        )
        assert rep_wrap_ok["ok"] is True and rep_wrap_ok["exact_sha256_matches"] == 1 and len(rep_wrap_ok["exempted_functions"]) == 2, rep_wrap_ok

        # 4. Fault injection under --allow-wrapper: unrelated function L_00401000 mutated -> MUST STILL FAIL
        f1_bad = f1_repacked.replace("0x00401005u", "0x00401009u")
        (cur_dir / "dw8_chunk_000.c").write_text("\n".join([f3_eflags, f1_bad, f2_wrap]), encoding="utf-8")
        snap_wrap_bad = build_snapshot(cur_dir, archive_path=None, expected_count=3)
        rep_wrap_bad = compare_snapshots(
            snap_base, snap_wrap_bad, allowed_wrappers=["0x00515A60"], require_archive=False, expected_count=3
        )
        assert rep_wrap_bad["ok"] is False and "L_00401000" in rep_wrap_bad["unexpected_mismatches"], rep_wrap_bad

        # 5. Fault injection: archive symbol mismatch -> MUST FAIL
        snap_a = dict(snap_base)
        snap_b = dict(snap_cur)
        snap_a["archive"] = {
            "extern_symbols": ["T L_00401000", "T L_005158A0", "T L_00515A60"],
            "ic_bss_counts": {"L_00401000": 2},
            "total_ic_bss_symbols": 2,
        }
        snap_b["archive"] = {
            "extern_symbols": ["T L_00401000", "T L_005158A0"],
            "ic_bss_counts": {"L_00401000": 2},
            "total_ic_bss_symbols": 2,
        }
        rep_nm_fail = compare_snapshots(snap_a, snap_b, require_archive=True, expected_count=3)
        assert rep_nm_fail["ok"] is False and any("llvm-nm" in e for e in rep_nm_fail["errors"]), rep_nm_fail

        # 6. Identical chunk boundaries check: 3->1 repacking fails when require_identical_chunk_boundaries=True,
        #    while same-chunk wrapper re-lift passes!
        rep_drift = compare_snapshots(
            snap_base, snap_cur, require_archive=False, expected_count=3, require_identical_chunk_boundaries=True
        )
        assert rep_drift["ok"] is False and any("chunk boundary drift" in e for e in rep_drift["errors"]), rep_drift
        (cur_dir / "dw8_chunk_000.c").write_text(f1, encoding="utf-8")
        (cur_dir / "dw8_chunk_001.c").write_text(f2_wrap, encoding="utf-8")
        (cur_dir / "dw8_chunk_002.c").write_text(f3_eflags, encoding="utf-8")
        snap_same_chunks = build_snapshot(cur_dir, archive_path=None, expected_count=3)
        rep_same_chunks = compare_snapshots(
            snap_base,
            snap_same_chunks,
            allowed_wrappers=["0x00515A60"],
            require_archive=False,
            expected_count=3,
            require_identical_chunk_boundaries=True,
        )
        assert rep_same_chunks["ok"] is True and rep_same_chunks["exact_sha256_matches"] == 1, rep_same_chunks

        # 7. --allow-mxcsr-funcs check (RT-C07): ONLY exact 18 mxcsr funcs exempted (not callers, zero chunk drift)
        assert len(EXACT_18_MXCSR_FUNCS) == 18 and len(set(EXACT_18_MXCSR_FUNCS)) == 18
        mx_fn = "L_009CD8D0"
        f_mx_base = (
            f"void __imp__{mx_fn}(CPU * __restrict c)\n"
            "{\n"
            "    wr32_stk((c->esp + 4u), 0x00001F80u); /* 009CD8DC: stmxcsr dword ptr [esp + 4] */\n"
            "    c->esp += 4u; return; /* 009CD90B: ret */\n"
            "}\n\n"
            f"__attribute__((weak, noinline)) void {mx_fn}(CPU * __restrict c)\n"
            "{\n"
            f"    __imp__{mx_fn}(c);\n"
            "}\n"
        )
        f_mx_caller = (
            "void __imp__L_00402000(CPU * __restrict c)\n"
            "{\n"
            f"    push32(c, 0x00402008u); {mx_fn}(c); /* 00402003: call 0x9cd8d0 */\n"
            "    c->esp += 4u; return; /* 00402008: ret */\n"
            "}\n\n"
            "__attribute__((weak, noinline)) void L_00402000(CPU * __restrict c)\n"
            "{\n"
            "    __imp__L_00402000(c);\n"
            "}\n"
        )
        tbl_mx = (
            '#include "cpu.h"\n'
            "const dw8_func_entry_t g_dw8_lifted_funcs[] = {\n"
            "    { 0x00401000u, L_00401000 },\n"
            "    { 0x00402000u, L_00402000 },\n"
            f"    {{ 0x009CD8D0u, {mx_fn} }},\n"
            "};\n"
        )
        (base_dir / "dw8_chunk_000.c").write_text(f1, encoding="utf-8")
        (base_dir / "dw8_chunk_001.c").write_text(f_mx_caller, encoding="utf-8")
        (base_dir / "dw8_chunk_002.c").write_text(f_mx_base, encoding="utf-8")
        (base_dir / "dw8_lifted_table.c").write_text(tbl_mx, encoding="utf-8")

        f_mx_cur = f_mx_base.replace("0x00001F80u", "op_stmxcsr(c)")
        (cur_dir / "dw8_chunk_000.c").write_text(f1, encoding="utf-8")
        (cur_dir / "dw8_chunk_001.c").write_text(f_mx_caller, encoding="utf-8")
        (cur_dir / "dw8_chunk_002.c").write_text(f_mx_cur, encoding="utf-8")
        (cur_dir / "dw8_lifted_table.c").write_text(tbl_mx, encoding="utf-8")

        snap_mx_b = build_snapshot(base_dir, archive_path=None, expected_count=3)
        snap_mx_c = build_snapshot(cur_dir, archive_path=None, expected_count=3)
        # Without --allow-mxcsr-funcs -> FAIL
        assert compare_snapshots(snap_mx_b, snap_mx_c, require_archive=False, expected_count=3)["ok"] is False
        # With --allow-mxcsr-funcs -> PASS (2 exact, 1 exempted)
        rep_mx_ok = compare_snapshots(
            snap_mx_b, snap_mx_c, allow_mxcsr_funcs=True, require_archive=False, expected_count=3
        )
        assert rep_mx_ok["ok"] is True and rep_mx_ok["exact_sha256_matches"] == 2 and len(rep_mx_ok["exempted_functions"]) == 1, rep_mx_ok
        # Fault injection: mutating caller of mxcsr function MUST FAIL under --allow-mxcsr-funcs!
        (cur_dir / "dw8_chunk_001.c").write_text(f_mx_caller.replace("4u;", "8u;"), encoding="utf-8")
        snap_mx_bad_caller = build_snapshot(cur_dir, archive_path=None, expected_count=3)
        rep_mx_bad_caller = compare_snapshots(
            snap_mx_b, snap_mx_bad_caller, allow_mxcsr_funcs=True, require_archive=False, expected_count=3
        )
        assert rep_mx_bad_caller["ok"] is False and "L_00402000" in rep_mx_bad_caller["unexpected_mismatches"], rep_mx_bad_caller

    print("[OK] verify_chunk_equivalence.py self-test: PASS (repack + IC norm + fault injection + --allow-wrapper + --allow-mxcsr-funcs + llvm-nm)")
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Verify 25,901 lifted C function & archive symbol equivalence across chunking.")
    ap.add_argument("--chunks-dir", default=str(DEFAULT_CHUNKS_DIR), help="Directory containing dw8_chunk_*.c")
    ap.add_argument("--archive", default=str(DEFAULT_ARCHIVE_PATH), help="Path to libdw8_lifted.a")
    ap.add_argument("--skip-archive", action="store_true", help="Skip archive llvm-nm symbol verification")
    ap.add_argument("--llvm-nm", default="", help="Explicit path to llvm-nm binary")
    ap.add_argument("--expected-count", type=int, default=DEFAULT_EXPECTED_FUNCS, help="Expected lifted L_* function count (0 to disable)")
    ap.add_argument("--snapshot", default="", help="Write equivalence snapshot JSON to this path")
    ap.add_argument("--baseline", default="", help="Compare current chunks/archive against this baseline snapshot JSON")
    ap.add_argument(
        "--allow-wrapper",
        action="append",
        default=[],
        help="Hex VA (e.g. 0x00515A60) of DIRECT_CALL_WRAPPERS target allowed to differ in call-sites & callee EFLAGS",
    )
    ap.add_argument(
        "--allow-mxcsr-funcs",
        action="store_true",
        help="Exempt ONLY the exact 18 Launch.exe stmxcsr/ldmxcsr functions while enforcing 0 chunk boundary drift (RT-C07)",
    )
    ap.add_argument(
        "--require-identical-chunk-boundaries",
        action="store_true",
        help="Require every function to reside in the exact same dw8_chunk_NNN.c file as baseline",
    )
    ap.add_argument("--json", action="store_true", help="Print comparison report as JSON")
    ap.add_argument("--self-test", action="store_true", help="Run built-in double-blind unit tests")
    args = ap.parse_args(argv)

    if args.self_test:
        return run_self_test()

    chunks_dir = Path(args.chunks_dir)
    archive_path: Optional[Path] = None
    if not args.skip_archive:
        archive_path = Path(args.archive)

    try:
        cur_snap = build_snapshot(
            chunks_dir=chunks_dir,
            archive_path=archive_path,
            llvm_nm_bin=args.llvm_nm or None,
            expected_count=args.expected_count,
        )
    except Exception as exc:
        print(f"[FAIL] verify_chunk_equivalence snapshot failed: {exc}", file=sys.stderr)
        return 1

    if args.snapshot:
        out_p = Path(args.snapshot)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(cur_snap, indent=2) + "\n", encoding="utf-8")
        s = cur_snap["summary"]
        arch = cur_snap.get("archive") or {}
        if not args.json:
            print(
                f"[OK] Wrote snapshot -> {out_p} "
                f"(functions={s['function_count']}, chunks={s['chunk_file_count']}, "
                f"max_chunk={s['max_chunk_bytes']} B, extern_syms={arch.get('extern_symbol_count', 'skipped')})"
            )

    if args.baseline:
        base_p = Path(args.baseline)
        if not base_p.is_file():
            print(f"[FAIL] baseline snapshot not found: {base_p}", file=sys.stderr)
            return 1
        base_snap = json.loads(base_p.read_text(encoding="utf-8"))
        report = compare_snapshots(
            baseline=base_snap,
            current=cur_snap,
            allowed_wrappers=args.allow_wrapper,
            allow_mxcsr_funcs=args.allow_mxcsr_funcs,
            require_archive=(not args.skip_archive),
            expected_count=args.expected_count,
            require_identical_chunk_boundaries=args.require_identical_chunk_boundaries,
        )
        if args.json:
            print(json.dumps(report, indent=2))
        else:
            status = "PASS" if report["ok"] else "FAIL"
            print(
                f"[{status}] verify_chunk_equivalence: "
                f"exact_sha256={report['exact_sha256_matches']}/{report['total_functions']} "
                f"exempted={len(report['exempted_functions'])} "
                f"chunks={report['baseline_chunks']}->{report['current_chunks']} "
                f"nm_extern={report['nm_extern_symbols_matched']} "
                f"nm_ic_bss={report['nm_ic_bss_symbols_matched']}"
            )
            if not report["ok"]:
                for err in report["errors"]:
                    print(f"  ERROR: {err}", file=sys.stderr)
        return 0 if report["ok"] else 1

    if not args.snapshot and not args.baseline:
        if args.json:
            print(json.dumps(cur_snap["summary"], indent=2))
        else:
            s = cur_snap["summary"]
            print(
                f"[OK] Audited {chunks_dir}: functions={s['function_count']} "
                f"chunks={s['chunk_file_count']} max_chunk={s['max_chunk_bytes']} B"
            )
    return 0


if __name__ == "__main__":
    sys.exit(main())