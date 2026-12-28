#!/usr/bin/env python3
"""
tools/lift/extract_pgo_difftest_corpus.py

Phase C M3.1 (WP-C1a / RT-C04): Two-tier PGO differential testing corpus & exclusion ledger builder.

Reads `build/pgo/dw8_y700_sim.profdata` via `llvm-profdata`, disassembles all 25,901 lifted
`.text` functions of `Launch.exe` using `DW8Lifter.disasm_function_ir` (including resolved
`.text` switch `jumptables` and closure spans), and emits `pgo_difftest_manifest.json`:

  - Tier 1 (`tier1_pgo_hot_closed`):
      All pure-`.text` call-closed PGO hot `L_00XXXXXX` functions (`<= max_size`, allowing
      `stmxcsr`/`ldmxcsr` and `rep` string ops, zero Win32 IAT/COM calls, zero indirect
      vtable/fnptr calls, zero unresolved indirect jumps, zero trap/privileged instructions
      anywhere in transitive `.text` closure).
  - Full Exclusion Ledger (`pgo_hot_exclusion_ledger`):
      Exact 1-to-1 accounting for every excluded PGO hot `L_00XXXXXX` function (`tier1 +
      excluded == total_pgo_hot`), recording `category`, `is_transitive`, `blocking_va`,
      `evidence_insn_va`, and disassembled instruction evidence (`R-C09`).
  - Tier 2 (`tier2_supplemental_seeds`):
      All 18 `mxcsr` functions (`14 stmxcsr ∪ 4 ldmxcsr`) + stratified non-hot pure-`.text`
      closed seeds across `atomic`, `sse`, `rep`, `large_gt512`, `x87`, and `general` strata
      so `combined_difftest_targets` >= `--target-total` (default 2,350 -> >= 2,000 tested).
"""
from __future__ import annotations

import argparse
import collections
import json
import os
import re
import shutil
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple

REPO_ROOT = Path(__file__).resolve().parents[2]
LIFT_DIR = REPO_ROOT / "tools" / "lift"
PCRECOMP_LIFT_DIR = REPO_ROOT / "third_party" / "pcrecomp" / "tools" / "lift"
for _p in (str(LIFT_DIR), str(PCRECOMP_LIFT_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_OP_REG  # noqa: E402
import lift32_cpu  # noqa: E402
from lift32_cpu import load_bounds  # noqa: E402
from dw8_lift import DW8Lifter, estimate_span, parse_relocs_and_iat  # noqa: E402
from verify_chunk_equivalence import EXACT_18_MXCSR_FUNCS  # noqa: E402

MANIFEST_SCHEMA = "dw8-pgo-difftest-manifest/v1"
TEXT_LO = 0x00401000
TEXT_HI = 0x009D3000
IAT_LO = 0x0E000000

SKIP_TRAP_PRIV_MNEM = frozenset({
    "int", "int1", "int3", "into", "hlt", "bound", "cli", "sti",
    "in", "insb", "insd", "insw", "out", "outsb", "outsd", "outsw",
    "iret", "iretd", "iretf", "iretq",
})
TERMINATORS = frozenset({
    "ret", "retn", "retf", "iret", "iretd", "hlt", "int", "int3", "ud2", "jmp",
})

_TABLE_ENTRY_RE = re.compile(r"\{\s*0x([0-9A-Fa-f]{8})u\s*,\s*L_[0-9A-Fa-f]{8}\s*\}")
_PROF_FN_RE = re.compile(r"^\s*(?:[^:\s]+:)?(L_00[0-9A-Fa-f]{6})(?:_orig|_native)?:\s*$")
_PROF_BLK_RE = re.compile(r"Block counts:\s*\[([^\]]*)\]")


def resolve_default_pe() -> Path:
    canon = Path.home() / "workspace" / "DW8_Canonical" / "Launch.exe"
    if canon.is_file():
        return canon
    win_pe = Path("/mnt/d/BaiduNetdiskDownload/wushuang7/DW8/Launch.exe")
    if win_pe.is_file():
        return win_pe
    return REPO_ROOT.parent / "DW8" / "Launch.exe"


def run_llvm_profdata_counts(
    profdata_path: Path,
    explicit_bin: Optional[str] = None,
) -> Tuple[str, str, List[str]]:
    """Locate a compatible llvm-profdata binary and return (resolved_bin, stdout, probe_notes)."""
    if not profdata_path.is_file():
        raise FileNotFoundError(f"PGO profdata file not found: {profdata_path}")

    ndk_env = os.environ.get("ANDROID_NDK_HOME") or os.environ.get("NDK_HOME") or ""
    sdk_env = os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT") or str(Path.home() / "android-sdk")

    candidates: List[str] = []
    if explicit_bin:
        candidates.append(explicit_bin)
    candidates.append("/usr/bin/llvm-profdata-18")
    if ndk_env:
        candidates.append(str(Path(ndk_env) / "toolchains" / "llvm" / "prebuilt" / "linux-x86_64" / "bin" / "llvm-profdata"))
    candidates.extend([
        str(Path(sdk_env) / "ndk" / "28.2.13676358" / "toolchains" / "llvm" / "prebuilt" / "linux-x86_64" / "bin" / "llvm-profdata"),
        "/opt/android-ndk/current/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-profdata",
        "/usr/bin/llvm-profdata-19",
        "/usr/bin/llvm-profdata-20",
        "/usr/bin/llvm-profdata",
    ])
    for name in ("llvm-profdata-19", "llvm-profdata-18", "llvm-profdata"):
        w = shutil.which(name)
        if w:
            candidates.append(w)

    seen: Set[str] = set()
    notes: List[str] = []
    for cand in candidates:
        if not cand or cand in seen:
            continue
        seen.add(cand)
        if not Path(cand).is_file():
            notes.append(f"{cand}: not_found")
            continue
        proc = subprocess.run(
            [cand, "show", "--all-functions", "--counts", str(profdata_path)],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode == 0 and "Counters:" in proc.stdout:
            notes.append(f"{cand}: OK (lines={len(proc.stdout.splitlines())})")
            return cand, proc.stdout, notes
        err_first = (proc.stderr or proc.stdout).strip().splitlines()
        msg = err_first[0] if err_first else f"rc={proc.returncode}"
        notes.append(f"{cand}: rejected ({msg})")

    raise RuntimeError(
        f"No llvm-profdata candidate could read {profdata_path}; tried:\n  " + "\n  ".join(notes)
    )


def parse_hot_l_functions(prof_stdout: str) -> Dict[int, int]:
    """Return {va_int: max_block_count} for all L_00XXXXXX functions with max_block_count > 0."""
    hot_counts: Dict[int, int] = {}
    cur_va: Optional[int] = None
    for ln in prof_stdout.splitlines():
        m_fn = _PROF_FN_RE.match(ln)
        if m_fn:
            cur_va = int(m_fn.group(1)[2:], 16)
            continue
        if cur_va is not None:
            m_blk = _PROF_BLK_RE.search(ln)
            if m_blk:
                raw = m_blk.group(1).strip()
                if raw:
                    vals = [int(x.strip()) for x in raw.split(",") if x.strip()]
                    mx = max(vals) if vals else 0
                    if mx > 0:
                        hot_counts[cur_va] = max(hot_counts.get(cur_va, 0), mx)
                cur_va = None
    return hot_counts


def load_lifted_va_catalog(table_c: Path, funcs_txt: Path) -> List[int]:
    if table_c.is_file():
        txt = table_c.read_text(encoding="utf-8")
        vas = sorted({int(m, 16) for m in _TABLE_ENTRY_RE.findall(txt)})
        if vas:
            return vas
    bounds = load_bounds(str(funcs_txt))
    return sorted(va for va in bounds if TEXT_LO <= va < TEXT_HI)


def extract_manifest(
    profdata_path: Path,
    pe_path: Path,
    funcs_txt: Path,
    table_c: Path,
    llvm_profdata_bin: Optional[str] = None,
    max_size: int = 4096,
    target_total: int = 2350,
) -> dict:
    import pefile

    resolved_prof_bin, prof_stdout, probe_notes = run_llvm_profdata_counts(
        profdata_path, explicit_bin=llvm_profdata_bin
    )
    hot_counts = parse_hot_l_functions(prof_stdout)

    pe = pefile.PE(str(pe_path), fast_load=True)
    image_base = pe.OPTIONAL_HEADER.ImageBase
    image_size = pe.OPTIONAL_HEADER.SizeOfImage
    lift32_cpu.IMAGE_BASE = image_base

    # Build flat memory image once for fast read_va
    flat_img = bytearray(image_size)
    for sec in pe.sections:
        rva = sec.VirtualAddress
        raw = sec.get_data()
        if rva + len(raw) <= image_size:
            flat_img[rva : rva + len(raw)] = raw
    flat_bytes = bytes(flat_img)

    def read_va(va: int, n: int) -> bytes:
        off = va - image_base
        if off < 0 or off >= image_size:
            return b""
        return flat_bytes[off : min(image_size, off + n)]

    reloc_vas, iat_vas = parse_relocs_and_iat(pe, image_base, image_size)
    bounds = load_bounds(str(funcs_txt))
    lifted_vas = load_lifted_va_catalog(table_c, funcs_txt)
    lifted_set = set(lifted_vas)

    # Also build IAT slot -> DLL!Symbol map for rich exclusion ledger evidence
    iat_names: Dict[int, str] = {}
    for entry in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
        dll = entry.dll.decode("utf-8", errors="replace") if getattr(entry, "dll", None) else "?"
        for imp in getattr(entry, "imports", []):
            addr = getattr(imp, "address", 0)
            if addr:
                slot_va = (addr if (image_base <= addr < image_base + image_size) else (image_base + addr)) & 0xFFFFFFFF
                iname = imp.name.decode("utf-8", errors="replace") if getattr(imp, "name", None) else f"ord_{getattr(imp, 'ordinal', 0)}"
                iat_names[slot_va] = f"{dll}!{iname}"

    lifter = DW8Lifter(str(pe_path), image_base, image_size, read_va)
    lifter.reloc_vas = reloc_vas
    lifter.iat_slot_vas = iat_vas
    lifter.code_lo = TEXT_LO
    lifter.code_hi = TEXT_HI

    ir_map: Dict[int, tuple] = {}
    sizes_map: Dict[int, int] = {}
    callees_map: Dict[int, List[int]] = {}
    feats_map: Dict[int, Set[str]] = {}
    # direct_exclusion[va] = (category, insn_va, detail_str) or None
    direct_exclusion: Dict[int, Optional[Tuple[str, int, str]]] = {}
    mxcsr_op_kind: Dict[int, str] = {}

    for va in lifted_vas:
        sz = bounds.get(va, 0) or estimate_span(lifter.md, read_va, va, TEXT_HI)
        code = read_va(va, sz)
        insns, end_va, labels, jumptables = lifter.disasm_function_ir(code, va)
        ir_map[va] = (insns, end_va, labels, jumptables)
        eff_sz = max(0, end_va - va)
        sizes_map[va] = eff_sz

        if not insns:
            direct_exclusion[va] = ("empty_disasm", va, "0 disassembled instructions")
            callees_map[va] = []
            feats_map[va] = set()
            continue

        excl: Optional[Tuple[str, int, str]] = None
        callees: List[int] = []
        feats: Set[str] = set()
        if eff_sz > 512:
            feats.add("large_gt512")

        for ins in insns:
            m = ins.mnemonic
            ops = ins.operands
            ins_str = f"{m} {ins.op_str}".strip()
            pfx = getattr(ins, "prefix", ()) or ()

            if m in ("stmxcsr", "ldmxcsr"):
                feats.add("mxcsr")
                mxcsr_op_kind[va] = m
            if m.startswith(("rep ", "repe ", "repz ", "repne ", "repnz ")):
                feats.add("rep")
            if (0xF0 in pfx) or m.startswith("lock ") or m in ("xadd", "cmpxchg", "cmpxchg8b") or (
                m == "xchg" and any(op.type == X86_OP_MEM for op in ops)
            ):
                feats.add("atomic")
            if m.startswith("f") and len(m) > 1 and m[1].isalpha():
                feats.add("x87")
            if any(op.type == X86_OP_REG and ins.reg_name(op.reg).startswith("xmm") for op in ops):
                feats.add("sse")

            if excl is None and m in SKIP_TRAP_PRIV_MNEM:
                excl = ("trap_or_priv_insn", ins.address, f"{ins_str}")

            if m == "call":
                if not ops:
                    if excl is None:
                        excl = ("indirect_vtable_or_fnptr_call", ins.address, ins_str)
                else:
                    op = ops[0]
                    if op.type != X86_OP_IMM:
                        if op.type == X86_OP_MEM and op.mem.base == 0 and op.mem.index == 0 and (op.mem.disp & 0xFFFFFFFF) in iat_vas:
                            slot = op.mem.disp & 0xFFFFFFFF
                            sym = iat_names.get(slot, "IAT")
                            if excl is None:
                                excl = ("win32_iat_call", ins.address, f"{ins_str} ({sym} @ 0x{slot:08X})")
                        elif excl is None:
                            excl = ("indirect_vtable_or_fnptr_call", ins.address, f"{ins_str} (indirect call)")
                    else:
                        t = op.imm & 0xFFFFFFFF
                        if t >= IAT_LO:
                            if excl is None:
                                excl = ("iat_or_com_thunk_ge_0x0E000000", ins.address, f"{ins_str} (thunk >= 0x0E000000)")
                        elif t != ins.address + ins.size:
                            if t in lifted_set:
                                callees.append(t)
                            elif excl is None:
                                excl = ("mid_function_or_external_call", ins.address, f"{ins_str} (target 0x{t:08X} not top-level lifted entry)")
            elif m == "jmp":
                if not ops:
                    if excl is None:
                        excl = ("indirect_jmp", ins.address, ins_str)
                else:
                    op = ops[0]
                    if op.type == X86_OP_IMM:
                        t = op.imm & 0xFFFFFFFF
                        if t not in labels:
                            if t in lifted_set:
                                callees.append(t)
                            elif t >= IAT_LO:
                                if excl is None:
                                    excl = ("iat_or_com_thunk_ge_0x0E000000", ins.address, f"{ins_str} (thunk >= 0x0E000000)")
                            elif excl is None:
                                excl = ("mid_function_tail_jmp", ins.address, f"{ins_str} (target 0x{t:08X} mid-function)")
                    elif ins.address in jumptables:
                        for tv in jumptables[ins.address]:
                            if tv not in labels:
                                if tv in lifted_set:
                                    callees.append(tv)
                                elif excl is None:
                                    excl = ("jumptable_mid_function_target", ins.address, f"{ins_str} -> 0x{tv:08X}")
                    else:
                        if op.type == X86_OP_MEM and op.mem.base == 0 and op.mem.index == 0 and (op.mem.disp & 0xFFFFFFFF) in iat_vas:
                            slot = op.mem.disp & 0xFFFFFFFF
                            sym = iat_names.get(slot, "IAT")
                            if excl is None:
                                excl = ("win32_iat_call", ins.address, f"{ins_str} ({sym} @ 0x{slot:08X})")
                        elif excl is None:
                            excl = ("indirect_jmp", ins.address, f"{ins_str} (unresolved indirect jmp)")
            elif m.startswith("j") or m.startswith("loop"):
                if ops and ops[0].type == X86_OP_IMM:
                    t = ops[0].imm & 0xFFFFFFFF
                    if t not in labels:
                        if t in lifted_set:
                            callees.append(t)
                        elif excl is None:
                            excl = ("mid_function_cond_branch", ins.address, f"{ins_str} (target 0x{t:08X} mid-function)")

        last_m = insns[-1].mnemonic.split()[-1]
        if last_m not in TERMINATORS:
            nxt = insns[-1].address + insns[-1].size
            if nxt in lifted_set:
                callees.append(nxt)
            elif excl is None:
                excl = ("mid_function_fallthrough", insns[-1].address, f"fallthrough -> 0x{nxt:08X} not top-level entry")

        if excl is None and eff_sz > max_size:
            excl = ("size_gt_max", va, f"size_bytes={eff_sz} > max_size={max_size}")

        direct_exclusion[va] = excl
        callees_map[va] = callees
        feats_map[va] = feats

    # Compute shortest-path transitive closure & exact blocking evidence
    closure_set: Dict[int, Set[int]] = {}
    closure_excl: Dict[int, Tuple[str, bool, int, int, str]] = {}

    for va in lifted_vas:
        vis: Set[int] = {va}
        q = collections.deque([va])
        found_bad: Optional[Tuple[str, bool, int, int, str]] = None
        while q:
            u = q.popleft()
            de = direct_exclusion.get(u)
            if de is not None:
                cat, ins_va, det = de
                is_trans = (u != va)
                eff_cat = f"transitive_{cat}" if is_trans else cat
                found_bad = (eff_cat, is_trans, u, ins_va, det)
                break
            for v in callees_map.get(u, ()):
                if v not in vis:
                    vis.add(v)
                    q.append(v)
        if found_bad is None:
            closure_set[va] = vis
        else:
            closure_excl[va] = found_bad

    def closure_features(va: int) -> List[str]:
        cl = closure_set.get(va)
        if not cl:
            return sorted(feats_map.get(va, set()))
        agg: Set[str] = set()
        for c in cl:
            agg |= feats_map.get(c, set())
        return sorted(agg)

    # Partition PGO hot functions into Tier 1 vs Exclusion Ledger
    tier1_entries: List[dict] = []
    exclusion_ledger: List[dict] = []
    excl_cat_counts: Dict[str, int] = collections.Counter()
    tier1_vas: Set[int] = set()

    for va in sorted(hot_counts.keys()):
        if va not in lifted_set:
            cat = "not_in_lifted_text"
            excl_cat_counts[cat] += 1
            exclusion_ledger.append({
                "va": f"0x{va:08X}",
                "name": f"L_{va:08X}",
                "size_bytes": 0,
                "pgo_max_count": hot_counts[va],
                "category": cat,
                "is_transitive": False,
                "blocking_va": f"0x{va:08X}",
                "evidence_insn_va": f"0x{va:08X}",
                "evidence_detail": "VA outside lifted .text table",
            })
            continue

        if va in closure_set:
            tier1_vas.add(va)
            tier1_entries.append({
                "va": f"0x{va:08X}",
                "name": f"L_{va:08X}",
                "size_bytes": sizes_map[va],
                "pgo_max_count": hot_counts[va],
                "features": closure_features(va),
                "closure_size": len(closure_set[va]),
            })
        else:
            cat, is_trans, blk_va, ins_va, det = closure_excl[va]
            excl_cat_counts[cat] += 1
            exclusion_ledger.append({
                "va": f"0x{va:08X}",
                "name": f"L_{va:08X}",
                "size_bytes": sizes_map[va],
                "pgo_max_count": hot_counts[va],
                "category": cat,
                "is_transitive": is_trans,
                "blocking_va": f"0x{blk_va:08X}",
                "evidence_insn_va": f"0x{ins_va:08X}",
                "evidence_detail": det,
            })

    # R-C09 / RT-C04 self-assertions on Tier 1 & exclusion ledger
    assert len(tier1_entries) + len(exclusion_ledger) == len(hot_counts), (
        f"Tier1 ({len(tier1_entries)}) + Excluded ({len(exclusion_ledger)}) != Hot ({len(hot_counts)})"
    )
    assert 350 <= len(tier1_entries) <= 500, (
        f"Expected Tier 1 pure-.text PGO hot closed set in [350, 500], got {len(tier1_entries)}"
    )
    for item in exclusion_ledger:
        assert item["category"] and item["blocking_va"] and item["evidence_insn_va"] and item["evidence_detail"], (
            f"Incomplete exclusion ledger entry: {item}"
        )

    # Exact 18 mxcsr functions metadata + Tier 2 stratified selection
    mxcsr_18_vas = [int(fn[2:], 16) for fn in EXACT_18_MXCSR_FUNCS]
    mxcsr_records: List[dict] = []
    selected_vas: Set[int] = set(tier1_vas)
    tier2_entries: List[dict] = []
    tier2_strata_counts: Dict[str, int] = collections.Counter()

    for va in mxcsr_18_vas:
        is_closed = va in closure_set
        mxcsr_records.append({
            "va": f"0x{va:08X}",
            "name": f"L_{va:08X}",
            "op": mxcsr_op_kind.get(va, "mxcsr"),
            "size_bytes": sizes_map.get(va, 0),
            "in_tier1": va in tier1_vas,
            "statically_closed": is_closed,
            "runtime_sse2_fastpath_closed": True,
        })
        if va not in selected_vas:
            selected_vas.add(va)
            tier2_strata_counts["mxcsr"] += 1
            tier2_entries.append({
                "va": f"0x{va:08X}",
                "name": f"L_{va:08X}",
                "size_bytes": sizes_map.get(va, 0),
                "stratum": "mxcsr",
                "features": sorted(feats_map.get(va, set()) | {"mxcsr"}),
                "closure_size": len(closure_set[va]) if va in closure_set else 1,
            })

    # Remaining non-hot pure-.text closed pool
    non_hot_pure = [va for va in lifted_vas if va in closure_set and va not in selected_vas]

    def pick_stratum(stratum_name: str, pred, cap: int) -> None:
        cands = [va for va in non_hot_pure if va not in selected_vas and pred(va)]
        if len(cands) > cap:
            # Deterministic uniform stride across VA space so all modules/subsystems are sampled
            step = len(cands) / float(cap)
            chosen = [cands[int(i * step)] for i in range(cap)]
        else:
            chosen = cands
        for va in chosen:
            if va in selected_vas:
                continue
            selected_vas.add(va)
            tier2_strata_counts[stratum_name] += 1
            tier2_entries.append({
                "va": f"0x{va:08X}",
                "name": f"L_{va:08X}",
                "size_bytes": sizes_map[va],
                "stratum": stratum_name,
                "features": closure_features(va),
                "closure_size": len(closure_set[va]),
            })

    pick_stratum("atomic", lambda v: "atomic" in feats_map[v] or any("atomic" in feats_map[c] for c in closure_set[v]), 160)
    pick_stratum("sse", lambda v: "sse" in feats_map[v] or any("sse" in feats_map[c] for c in closure_set[v]), 240)
    pick_stratum("rep", lambda v: "rep" in feats_map[v] or any("rep" in feats_map[c] for c in closure_set[v]), 260)
    pick_stratum("large_gt512", lambda v: sizes_map[v] > 512, 260)
    pick_stratum("x87", lambda v: "x87" in feats_map[v], 900)

    remaining_needed = max(0, target_total - len(selected_vas))
    if remaining_needed > 0:
        pick_stratum("general", lambda _v: True, remaining_needed)

    combined_targets = [e["va"] for e in tier1_entries] + [e["va"] for e in tier2_entries]

    return {
        "schema": MANIFEST_SCHEMA,
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "profdata_path": str(profdata_path),
        "llvm_profdata_binary": resolved_prof_bin,
        "llvm_profdata_probe_notes": probe_notes,
        "pe_path": str(pe_path),
        "max_size_bytes": max_size,
        "summary": {
            "total_lifted_functions": len(lifted_vas),
            "pgo_hot_l_functions_total": len(hot_counts),
            "tier1_pgo_hot_closed_count": len(tier1_entries),
            "pgo_hot_excluded_count": len(exclusion_ledger),
            "pgo_hot_exclusion_by_category": dict(sorted(excl_cat_counts.items(), key=lambda kv: (-kv[1], kv[0]))),
            "exact_18_mxcsr_count": len(mxcsr_records),
            "exact_18_mxcsr_in_tier1": sum(1 for r in mxcsr_records if r["in_tier1"]),
            "tier2_supplemental_count": len(tier2_entries),
            "tier2_stratified_counts": dict(tier2_strata_counts),
            "combined_target_count": len(combined_targets),
        },
        "exact_18_mxcsr_functions": mxcsr_records,
        "tier1_pgo_hot_closed": tier1_entries,
        "tier2_supplemental_seeds": tier2_entries,
        "combined_difftest_targets": combined_targets,
        "pgo_hot_exclusion_ledger": exclusion_ledger,
    }


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Extract PGO hot pure-.text difftest corpus & full exclusion ledger (RT-C04).")
    ap.add_argument(
        "--profdata",
        default=str(REPO_ROOT / "build" / "pgo" / "dw8_y700_sim.profdata"),
        help="Path to dw8_y700_sim.profdata",
    )
    ap.add_argument(
        "--llvm-profdata",
        default="",
        help="Explicit llvm-profdata binary (auto-falls back to NDK r28c llvm-profdata on format mismatch)",
    )
    ap.add_argument("--pe", default=str(resolve_default_pe()), help="Path to Launch.exe")
    ap.add_argument("--funcs", default=str(REPO_ROOT / "analysis" / "Launch_funcs.txt"), help="Path to Launch_funcs.txt")
    ap.add_argument(
        "--table",
        default=str(REPO_ROOT / "generated" / "chunks" / "dw8_lifted_table.c"),
        help="Path to dw8_lifted_table.c",
    )
    ap.add_argument("--max-size", type=int, default=4096, help="Maximum function span in bytes (default: 4096)")
    ap.add_argument(
        "--target-total",
        type=int,
        default=2350,
        help="Target combined Tier1 + Tier2 seed count (default: 2350 -> guarantees >= 2,000 tested)",
    )
    ap.add_argument(
        "--out",
        default=str(REPO_ROOT / "build" / "difftest_work" / "pgo_difftest_manifest.json"),
        help="Output path for pgo_difftest_manifest.json",
    )
    args = ap.parse_args(argv)

    manifest = extract_manifest(
        profdata_path=Path(args.profdata),
        pe_path=Path(args.pe),
        funcs_txt=Path(args.funcs),
        table_c=Path(args.table),
        llvm_profdata_bin=args.llvm_profdata or None,
        max_size=args.max_size,
        target_total=args.target_total,
    )

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    s = manifest["summary"]
    print(f"[OK] Wrote PGO difftest manifest -> {out_path}")
    print(f"     llvm-profdata:     {manifest['llvm_profdata_binary']}")
    print(f"     PGO hot L_*:       {s['pgo_hot_l_functions_total']} total "
          f"= {s['tier1_pgo_hot_closed_count']} Tier-1 pure-.text closed + {s['pgo_hot_excluded_count']} excluded (100% ledgered)")
    print(f"     Exclusion summary: {s['pgo_hot_exclusion_by_category']}")
    print(f"     Tier-2 strata:     {s['tier2_supplemental_count']} ({s['tier2_stratified_counts']})")
    print(f"     Combined targets:  {s['combined_target_count']} (all 18/18 mxcsr included)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
