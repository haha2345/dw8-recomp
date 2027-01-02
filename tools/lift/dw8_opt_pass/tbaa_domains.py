"""
tools/lift/dw8_opt_pass/tbaa_domains.py

Tiered TBAA / noalias + ARMv9.2 (+rcpc3) TSO memory ordering disambiguation pass (FEX M-05):
  1. cpu_state        (CPU * __restrict c)
  2. guest_stack      (rd*_stk / wr*_stk — strictly ESP-only barrier-exempt, zero EBP exemption)
  3. guest_rdata_bind (rd*_ro  — immutable .rdata / .bind)
  4. guest_tls        (rd*_tls / wr*_tls — thread-private FS:[...])
  5. guest_tso_data   (rd*_tso / wr*_tso — PE .data/.bss shared globals via ARMv9 +rcpc3 ldapr/stlr)
  6. guest_heap       (rd*_heap / wr*_heap)
"""
from __future__ import annotations

import re

RDATA_LO, RDATA_HI = 0x009D3000, 0x00A4A000
DATA_LO, DATA_HI = 0x00A4A000, 0x00D2D000
BIND_LO, BIND_HI = 0x00D88000, 0x00DAC000
HEAP_LO, HEAP_HI = 0x10000000, 0x80000000

_FS_RD_RE = re.compile(r"\bFS_RD(8|16|32)\(\s*c\s*,\s*([^)]+)\)")
_FS_WR_RE = re.compile(r"\bFS_WR(8|16|32)\(\s*c\s*,\s*([^,]+),\s*([^)]+)\)")

_MEM_CALL_RE = re.compile(r"\b(rd|wr)(8|16|32|64)\(")
_NESTED_RD_RE = re.compile(r"\brd(?:8|16|32|64|f32|f64|f80|i16|i32|i64|ss|sd|xm)(?:_[a-z]+)?\(")

_GVA_RE = re.compile(r"GVA\(0x([0-9A-Fa-f]+)\)")
# Strictly ESP-only stack exemption (FEX IsNonTSOReg: EBP is NEVER exempt under -Oy / FPO)
_ESP_SIMPLE_RE = re.compile(
    r"^c->esp(?:\s*([+-])\s*0x([0-9A-Fa-f]+)u)?$"
)


def _is_small_signed_disp(u32_val: int) -> bool:
    return u32_val <= 0xFFFF or u32_val >= 0xFFFF0000


def _unwrap_outer_parens(expr: str) -> str:
    s = expr.strip()
    while len(s) >= 2 and s[0] == "(" and s[-1] == ")":
        depth = 0
        wrapped = True
        for idx, ch in enumerate(s):
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0 and idx < len(s) - 1:
                    wrapped = False
                    break
        if not wrapped or depth != 0:
            break
        s = s[1:-1].strip()
    return s


def _strip_nested_reads(expr: str) -> str:
    """Remove nested rd*(...) sub-expressions so indirect pointers loaded from .data/.rdata
    are never misclassified as direct accesses to .data/.rdata."""
    out = []
    pos = 0
    n = len(expr)
    while pos < n:
        m = _NESTED_RD_RE.search(expr, pos)
        if not m:
            out.append(expr[pos:])
            break
        out.append(expr[pos:m.start()])
        depth = 1
        j = m.end()
        while j < n and depth > 0:
            if expr[j] == "(":
                depth += 1
            elif expr[j] == ")":
                depth -= 1
            j += 1
        out.append("__INDIRECT__")
        pos = j
    return "".join(out)


def _classify_expr(expr: str) -> str | None:
    s = _unwrap_outer_parens(expr)
    m_esp = _ESP_SIMPLE_RE.match(s)
    if m_esp:
        disp = int(m_esp.group(2), 16) if m_esp.group(2) else 0
        if m_esp.group(1) == "-":
            disp = (-disp) & 0xFFFFFFFF
        if _is_small_signed_disp(disp):
            return "stk"

    top_s = _strip_nested_reads(s)
    m_gva = _GVA_RE.search(top_s)
    if m_gva:
        va = int(m_gva.group(1), 16)
        if (RDATA_LO <= va < RDATA_HI) or (BIND_LO <= va < BIND_HI):
            return "ro"
        if DATA_LO <= va < DATA_HI:
            return "tso"
        if HEAP_LO <= va < HEAP_HI:
            return "heap"
    return None


def _rewrite_mem_ops(text: str, stats=None) -> str:
    out = []
    pos = 0
    n = len(text)
    while pos < n:
        m = _MEM_CALL_RE.search(text, pos)
        if not m:
            out.append(text[pos:])
            break
        out.append(text[pos:m.start()])
        op, sz = m.group(1), m.group(2)
        arg_start = m.end()
        depth = 1
        j = arg_start
        comma_idx = -1
        while j < n and depth > 0:
            ch = text[j]
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
            elif ch == "," and depth == 1 and comma_idx < 0:
                comma_idx = j
            j += 1
        if depth != 0:
            out.append(text[m.start():])
            break
        call_end = j - 1
        if op == "rd" and comma_idx < 0:
            raw_addr = text[arg_start:call_end]
            rewritten_addr = _rewrite_mem_ops(raw_addr, stats)
            dom = _classify_expr(raw_addr)
            if dom:
                if stats is not None:
                    stats[f"tbaa_{dom}"] += 1
                clean_addr = _unwrap_outer_parens(rewritten_addr)
                out.append(f"rd{sz}_{dom}({clean_addr})")
            else:
                out.append(f"rd{sz}({rewritten_addr})")
        elif op == "wr" and comma_idx >= 0:
            raw_addr = text[arg_start:comma_idx]
            raw_val = text[comma_idx + 1:call_end]
            rewritten_addr = _rewrite_mem_ops(raw_addr, stats)
            rewritten_val = _rewrite_mem_ops(raw_val.lstrip(), stats)
            dom = _classify_expr(raw_addr)
            if dom in ("stk", "tso", "heap"):
                if stats is not None:
                    stats[f"tbaa_{dom}"] += 1
                clean_addr = _unwrap_outer_parens(rewritten_addr)
                out.append(f"wr{sz}_{dom}({clean_addr}, {rewritten_val})")
            else:
                out.append(f"wr{sz}({rewritten_addr}, {rewritten_val})")
        else:
            out.append(text[m.start():j])
        pos = j
    return "".join(out)


def apply_tbaa_domains(lines, insns=None, stats=None):
    """Rewrite provably domain-disjoint memory accesses to tiered TBAA / TSO accessors."""
    del insns  # EBP frame heuristic deliberately removed (M-05: strictly ESP-only)
    out = []
    for line in lines:
        if "/* " in line and line.strip().startswith("/*"):
            out.append(line)
            continue

        # 1. TLS domain (FS_RD* / FS_WR*)
        def _fs_rd(m):
            if stats is not None:
                stats["tbaa_tls"] += 1
            return f"rd{m.group(1)}_tls(c->fs_base + ({m.group(2)}))"

        def _fs_wr(m):
            if stats is not None:
                stats["tbaa_tls"] += 1
            return f"wr{m.group(1)}_tls(c->fs_base + ({m.group(2)}), {m.group(3)})"

        new_line = _FS_RD_RE.sub(_fs_rd, line)
        new_line = _FS_WR_RE.sub(_fs_wr, new_line)

        # 2. Balanced read/write domain disambiguation (stk / ro / tso / heap)
        if "/* " in new_line:
            code_part, comment_part = new_line.split("/* ", 1)
            new_line = _rewrite_mem_ops(code_part, stats) + "/* " + comment_part
        else:
            new_line = _rewrite_mem_ops(new_line, stats)
        out.append(new_line)
    return out
