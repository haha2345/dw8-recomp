"""
tools/lift/dw8_opt_pass/tbaa_domains.py

5-domain TBAA / noalias memory access disambiguation pass:
  1. cpu_state        (CPU * __restrict c)
  2. guest_stack      (rd*_stk / wr*_stk)
  3. guest_rdata_bind (rd*_ro)
  4. guest_tls        (rd*_tls / wr*_tls)
  5. guest_heap_data  (rd*_heap / wr*_heap)
"""
from __future__ import annotations

import re

RDATA_LO, RDATA_HI = 0x009D3000, 0x00A4A000
DATA_LO, DATA_HI = 0x00A4A000, 0x00D2D000
BIND_LO, BIND_HI = 0x00D88000, 0x00DAC000
HEAP_LO, HEAP_HI = 0x10000000, 0x80000000

_FS_RD_RE = re.compile(r"\bFS_RD(8|16|32)\(\s*c\s*,\s*([^)]+)\)")
_FS_WR_RE = re.compile(r"\bFS_WR(8|16|32)\(\s*c\s*,\s*([^,]+),\s*([^)]+)\)")

# Match balanced single-level rd{8,16,32}(expr) and wr{8,16,32}(expr, val)
_RD_MEM_RE = re.compile(r"\brd(8|16|32)\(([^()]+|\([^()]+\))\)")
_WR_MEM_RE = re.compile(r"\bwr(8|16|32)\(([^(),]+|\([^()]+\)),\s*")

_GVA_RE = re.compile(r"GVA\(0x([0-9A-Fa-f]+)\)")
_ESP_SIMPLE_RE = re.compile(r"^\(?\s*c->esp(?:\s*\+\s*0x([0-9A-Fa-f]+)u)?\s*\)?$")
_EBP_SIMPLE_RE = re.compile(r"^\(?\s*c->ebp(?:\s*\+\s*0x([0-9A-Fa-f]+)u)?\s*\)?$")


def _is_small_signed_disp(u32_val: int) -> bool:
    return u32_val <= 0xFFFF or u32_val >= 0xFFFF0000


def _classify_expr(expr: str, ebp_is_frame_ptr: bool) -> str | None:
    s = expr.strip()
    m_esp = _ESP_SIMPLE_RE.match(s)
    if m_esp:
        disp = int(m_esp.group(1), 16) if m_esp.group(1) else 0
        if _is_small_signed_disp(disp):
            return "stk"

    if ebp_is_frame_ptr:
        m_ebp = _EBP_SIMPLE_RE.match(s)
        if m_ebp:
            disp = int(m_ebp.group(1), 16) if m_ebp.group(1) else 0
            if _is_small_signed_disp(disp):
                return "stk"

    m_gva = _GVA_RE.search(s)
    if m_gva:
        va = int(m_gva.group(1), 16)
        if (RDATA_LO <= va < RDATA_HI) or (BIND_LO <= va < BIND_HI):
            return "ro"
        if (DATA_LO <= va < DATA_HI) or (HEAP_LO <= va < HEAP_HI):
            return "heap"
    return None


def has_ebp_frame(insns) -> bool:
    """Return True iff `ebp` is initialized from `esp` in prologue and never otherwise written."""
    saw_frame_init = False
    for idx, ins in enumerate(insns):
        m = ins.mnemonic
        ops = ins.operands
        if idx < 8 and m == "mov" and len(ops) == 2:
            if ins.op_str.replace(" ", "") == "ebp,esp":
                saw_frame_init = True
                continue
        # Any other write to ebp/bp invalidates frame-pointer invariant
        if ops and ops[0].type == 1:  # X86_OP_REG
            # Ignore prologue push ebp / epilogue pop ebp if followed immediately by ret
            if m in ("push",):
                continue
            rname = ins.reg_name(ops[0].reg) if hasattr(ins, "reg_name") else ""
            if rname in ("ebp", "bp"):
                if m == "pop" and idx + 1 < len(insns) and insns[idx + 1].mnemonic.startswith("ret"):
                    continue
                return False
        if m in ("call", "leave"):
            if m == "leave" and idx + 1 < len(insns) and insns[idx + 1].mnemonic.startswith("ret"):
                continue
            # Calling a callee preserves callee-saved EBP in standard Win32 ABI,
            # unless it's an arbitrary function; still safe for ebp if prologue set it.
    return saw_frame_init


def apply_tbaa_domains(lines, insns=None, stats=None):
    """Rewrite provably domain-disjoint memory accesses to 5-domain TBAA accessors."""
    ebp_ok = has_ebp_frame(insns) if insns is not None else False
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

        # 2. Read domain disambiguation (stk / ro / heap)
        def _rd_sub(m):
            sz, expr = m.group(1), m.group(2)
            dom = _classify_expr(expr, ebp_ok)
            if dom:
                if stats is not None:
                    stats[f"tbaa_{dom}"] += 1
                return f"rd{sz}_{dom}({expr})"
            return m.group(0)

        # 3. Write domain disambiguation (stk / heap; never emit wr_ro)
        def _wr_sub(m):
            sz, expr = m.group(1), m.group(2)
            dom = _classify_expr(expr, ebp_ok)
            if dom in ("stk", "heap"):
                if stats is not None:
                    stats[f"tbaa_{dom}"] += 1
                return f"wr{sz}_{dom}({expr}, "
            return m.group(0)

        new_line = _RD_MEM_RE.sub(_rd_sub, new_line)
        new_line = _WR_MEM_RE.sub(_wr_sub, new_line)
        out.append(new_line)
    return out
