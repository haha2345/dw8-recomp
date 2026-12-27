#!/usr/bin/env python3
"""
tools/lift/dw8_ir.py

Structured IR & Optimization Pipeline driver for DW8 x86-32 -> C lifting.
Consumes disassembled x86-32 functions from dw8_lift.py, builds an IRModule
with CFG/call-graph metadata, runs dw8_opt_pass/* passes, and emits optimized C.
"""
from __future__ import annotations

import collections
import os
import re
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Set, Tuple


@dataclass
class IRInsn:
    index: int
    va: int
    size: int
    mnemonic: str
    op_str: str
    insn: object
    lines: List[str] = field(default_factory=list)
    live_after: int = 0x3F
    fused_skip: bool = False


@dataclass
class IRFunction:
    va: int
    end_va: int
    insns: List[object]
    labels: Set[int]
    jumptables: Dict[int, List[int]]
    is_crt_override: bool = False
    entry_live_in: int = 0
    ret_live_out: int = 0x3F
    must_kill: int = 0
    is_hot: bool = False
    ir_insns: List[IRInsn] = field(default_factory=list)
    emitted_lines: List[str] = field(default_factory=list)
    orig_lines: List[str] = field(default_factory=list)
    has_orig_fallback: bool = False
    localized_slots: int = 0
    native_abi_args: Optional[int] = None


@dataclass
class IRModule:
    functions: Dict[int, IRFunction]
    addr_taken: Set[int]
    iat_slots: Set[int]
    direct_callees: Dict[int, Set[int]] = field(default_factory=lambda: collections.defaultdict(set))
    callers: Dict[int, Set[int]] = field(default_factory=lambda: collections.defaultdict(set))
    xref_hot_vas: Set[int] = field(default_factory=set)
    pgo_weights: Dict[int, int] = field(default_factory=dict)
    stats: Dict[str, int] = field(default_factory=lambda: collections.Counter())


def parse_xref_report(path: Optional[str]) -> Tuple[Set[int], int]:
    """Parse analysis/dw8_xref_report.txt for hot callers and switch table count."""
    hot_vas: Set[int] = set()
    switch_count = 0
    if not path or not os.path.isfile(path):
        return hot_vas, switch_count
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            m_sw = re.search(r"Resolved Switch Tables.*?:\s*(\d+)", line)
            if m_sw:
                switch_count = int(m_sw.group(1))
            m_call = re.search(r"caller=\S+\s+\((0x[0-9a-fA-F]+)\)", line)
            if m_call:
                hot_vas.add(int(m_call.group(1), 16))
    return hot_vas, switch_count


def parse_pgo_weights(path: Optional[str]) -> Dict[int, int]:
    """Parse optional function execution counts (from llvm-profdata show or CSV)."""
    weights: Dict[int, int] = {}
    if not path or not os.path.isfile(path):
        return weights
    cur_va: Optional[int] = None
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            m_fn = re.search(r"\bL_([0-9A-Fa-f]{8})\b", line)
            if m_fn:
                cur_va = int(m_fn.group(1), 16)
            m_cnt = re.search(r"Maximum function count:\s*(\d+)|Function count:\s*(\d+)", line)
            if m_cnt and cur_va is not None:
                val = int(m_cnt.group(1) or m_cnt.group(2))
                weights[cur_va] = max(weights.get(cur_va, 0), val)
                cur_va = None
            else:
                m_csv = re.match(r"^\s*(0x[0-9A-Fa-f]+)\s*[, ]\s*(\d+)", line)
                if m_csv:
                    va = int(m_csv.group(1), 16)
                    weights[va] = max(weights.get(va, 0), int(m_csv.group(2)))
    return weights


def build_ir_module(
    ir_map: Dict[int, Tuple],
    addr_taken_set: Set[int],
    iat_slot_vas: Set[int],
    crt_overrides: Dict[int, str],
    xref_path: Optional[str] = None,
    pgo_path: Optional[str] = None,
) -> IRModule:
    functions: Dict[int, IRFunction] = {}
    for va, (insns, end_va, labels, jumptables) in ir_map.items():
        functions[va] = IRFunction(
            va=va,
            end_va=end_va,
            insns=insns,
            labels=labels,
            jumptables=jumptables,
            is_crt_override=(va in crt_overrides),
        )
    hot_vas, xref_switches = parse_xref_report(xref_path)
    pgo_weights = parse_pgo_weights(pgo_path)
    mod = IRModule(
        functions=functions,
        addr_taken=set(addr_taken_set),
        iat_slots=set(iat_slot_vas),
        xref_hot_vas=hot_vas,
        pgo_weights=pgo_weights,
    )
    mod.stats["xref_switches"] = xref_switches
    return mod
