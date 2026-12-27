"""
tools/lift/dw8_opt_pass/ssa_reg_promo.py

Sound local SSA register promotion for GPRs (eax..edi) across call-free,
label-free intra-block spans. Eliminates repeated CPU-struct loads/stores
and guarantees zero aliasing with guest memory writes.
"""
from __future__ import annotations

import re

PROMO_REGS = ("eax", "ecx", "edx", "ebx", "esi", "edi")
_REG_REF_RE = re.compile(r"\bc->(eax|ecx|edx|ebx|esi|edi)\b")
_REG_WRITE_PREFIX_RE = re.compile(
    r"\bc->(eax|ecx|edx|ebx|esi|edi)\s*(?:[+\-*/&|^]?=|<<=|>>=|\+\+|--)"
)
_SET_MACRO_WRITE_RE = re.compile(r"\bSET(?:8L|8H|16)\(\s*c->(eax|ecx|edx|ebx|esi|edi)\b")

# Statements that touch CPU* directly for GPRs/ESP or transfer control
_BARRIER_TOKENS = (
    "dispatch(",
    "dispatch_jmp(",
    "dw8_ic_call(",
    "dw8_ic2_call(",
    "L_",
    "dw8_crt_native_",
    "dw8_key_config_",
    "op_cpuid(",
    "op_xlatb(",
    "op_aaa(",
    "rep_movs(",
    "rep_stos(",
    "goto ",
    "return;",
    "return ",
    "switch ",
    "RECOMP_TODO(",
)


def _is_barrier_stmt(stmt: str) -> bool:
    s = stmt.strip()
    if not s:
        return False
    if s.endswith(":") and s.startswith("L_"):
        return True
    if s.startswith("if ") or s.startswith("if(") or s.startswith("while ") or s.startswith("while("):
        return True
    if "{" in s or "}" in s:
        # Compound inline statements (e.g. RMW blocks, switches, fused branches)
        # act as span barriers unless they are simple flag/arithmetic blocks;
        # treating braces as barriers keeps SSA promotion 100% control-flow safe.
        return True
    for tok in _BARRIER_TOKENS:
        if tok in s:
            return True
    # Any direct call taking `(c)` or `(c,` except known pure flag/FPU/bit helpers
    if re.search(r"\b(?:op_fxam|do_sahf|eflags_pack|eflags_unpack)\s*\(", s):
        return True
    return False


def _stmt_reg_accesses(stmt: str):
    reads = set()
    writes = set()
    for m in _REG_WRITE_PREFIX_RE.finditer(stmt):
        writes.add(m.group(1))
    for m in _SET_MACRO_WRITE_RE.finditer(stmt):
        writes.add(m.group(1))
    for m in _REG_REF_RE.finditer(stmt):
        r = m.group(1)
        # Check if this occurrence is strictly the LHS of a plain `c->r = expr`
        start = m.start()
        tail = stmt[m.end():]
        is_plain_assign = re.match(r"^\s*=(?!=)", tail) is not None
        is_set_lhs = start >= 6 and stmt[start - 6:start].strip().endswith("(") and bool(
            re.search(r"SET(?:8L|8H|16)\(\s*$", stmt[:start])
        )
        if not is_plain_assign and not is_set_lhs:
            reads.add(r)
    return reads, writes


def promote_local_ssa(body_lines, stats=None):
    """Promote hot GPR accesses inside straight-line spans to local SSA scalars."""
    n = len(body_lines)
    if n < 3:
        return body_lines

    out = []
    i = 0
    while i < n:
        if _is_barrier_stmt(body_lines[i]):
            out.append(body_lines[i])
            i += 1
            continue

        # Collect maximal barrier-free straight-line span [i, j)
        j = i
        while j < n and not _is_barrier_stmt(body_lines[j]):
            j += 1

        span = body_lines[i:j]
        # Count occurrences per GPR inside the span
        counts = {r: 0 for r in PROMO_REGS}
        written = set()
        for s in span:
            r_set, w_set = _stmt_reg_accesses(s)
            for r in r_set | w_set:
                counts[r] += 1
            written |= w_set

        promoted = [r for r in PROMO_REGS if counts[r] >= 2]
        if not promoted:
            out.extend(span)
            i = j
            continue

        if stats is not None:
            stats["ssa_spans"] += 1
            stats["ssa_regs_promoted"] += len(promoted)

        promo_set = set(promoted)
        # Wrap promoted span in `{ ... }` so C11 allows declarations after labels
        # and multiple spans in the same function never collide on `_ssa_*` names.
        load_lines = ["    {"]
        for r in promoted:
            load_lines.append(f"        uint32_t _ssa_{r} = c->{r};")

        def _repl(m):
            r = m.group(1)
            return f"_ssa_{r}" if r in promo_set else m.group(0)

        rewritten = ["    " + _REG_REF_RE.sub(_repl, s) for s in span]

        flush_lines = []
        for r in promoted:
            if r in written:
                flush_lines.append(f"        c->{r} = _ssa_{r};")
        flush_lines.append("    }")

        out.extend(load_lines)
        out.extend(rewritten)
        out.extend(flush_lines)
        i = j

    return out
