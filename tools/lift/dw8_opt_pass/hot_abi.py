"""
tools/lift/dw8_opt_pass/hot_abi.py

Deep hot-function optimization (DW8_HOT_ABI=1):
  1. Emits DW8_WEAK_SYM L_XXXXXXXX_orig(CPU * __restrict c) fallback on every transform.
  2. Non-escaping stack-slot localization (promotes disjoint 32-bit local frame
     slots below entry ESP into host SSA locals).
  3. Dual-entry native AAPCS64 ABI signature recovery (L_XXXXXXXX_native(...) +
     L_XXXXXXXX(CPU *c) trampoline wrapper).
"""
from __future__ import annotations

import collections
import re
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_OP_REG

_STK_RD_RE = re.compile(
    r"\brd32(?:_stk)?\(\s*\(?\s*c->(esp|ebp)(?:\s*\+\s*0x([0-9A-Fa-f]+)u)?\s*\)?\s*\)"
)
_STK_WR_RE = re.compile(
    r"\bwr32(?:_stk)?\(\s*\(?\s*c->(esp|ebp)(?:\s*\+\s*0x([0-9A-Fa-f]+)u)?\s*\)?\s*,\s*"
)
_RET_STMT_RE = re.compile(r"^\s*c->esp\s*\+=\s*(\d+);\s*return;\s*(?:/\*.*\*/)?$")


def _u32_to_i32(v: int) -> int:
    v &= 0xFFFFFFFF
    return v - 0x100000000 if (v & 0x80000000) else v


def _analyze_stack_frame(insns, labels):
    """Verify leaf/clean-stack properties and compute per-insn entry-relative ESP delta.

    Returns (ok, esp_deltas, ebp_frame_delta, ret_pop_bytes) or (False, ...).
    """
    if not insns:
        return False, None, None, None

    n = len(insns)
    addr_to_idx = {ins.address: i for i, ins in enumerate(insns)}
    esp_delta = [None] * n
    esp_delta[0] = 0
    ebp_delta = None
    ret_pops = set()
    saw_ebp_save = False

    # Quick structural check: must be leaf, no indirect control flow, no lea esp/ebp,
    # no dynamic stack pointer manipulation, no string/FPU env ops.
    for idx, ins in enumerate(insns):
        m = ins.mnemonic
        ops = ins.operands
        if m.startswith("lock "):
            return False, None, None, None
        if m == "call":
            if not (ops and ops[0].type == X86_OP_IMM and (ops[0].imm & 0xFFFFFFFF) == ins.address + ins.size):
                return False, None, None, None
        elif m == "jmp":
            if not (ops and ops[0].type == X86_OP_IMM and (ops[0].imm & 0xFFFFFFFF) in addr_to_idx):
                return False, None, None, None
        elif m.startswith("j"):
            if not (ops and ops[0].type == X86_OP_IMM and (ops[0].imm & 0xFFFFFFFF) in addr_to_idx):
                return False, None, None, None
        elif m in ("loop", "loope", "loopz", "loopne", "loopnz", "int", "int3", "ud2", "hlt", "retf", "iret", "iretd"):
            return False, None, None, None
        elif m in ("fnsave", "fsave", "frstor", "fldenv", "fnstenv"):
            return False, None, None, None
        elif m.startswith("rep") or m in ("movsb", "movsw", "movsd", "stosb", "stosw", "stosd", "lodsb", "lodsw", "lodsd"):
            if not (m == "movsd" and any(op.type == X86_OP_REG and ins.reg_name(op.reg).startswith("xmm") for op in ops)):
                return False, None, None, None

        if m in ("ret", "retn"):
            imm = ops[0].imm if (ops and ops[0].type == X86_OP_IMM) else 0
            ret_pops.add(4 + imm)

        # Check address escape or non-constant esp/ebp mutation
        if m == "lea" and len(ops) == 2 and ops[1].type == X86_OP_MEM:
            base = ins.reg_name(ops[1].mem.base) if ops[1].mem.base else None
            idx_r = ins.reg_name(ops[1].mem.index) if ops[1].mem.index else None
            if base in ("esp", "ebp") or idx_r in ("esp", "ebp"):
                return False, None, None, None
        if m == "push" and ops and ops[0].type == X86_OP_REG and ins.reg_name(ops[0].reg) == "esp":
            return False, None, None, None
        if m == "mov" and len(ops) == 2 and ops[1].type == X86_OP_REG and ins.reg_name(ops[1].reg) == "esp":
            if not (idx < 8 and ops[0].type == X86_OP_REG and ins.reg_name(ops[0].reg) == "ebp"):
                return False, None, None, None
            saw_ebp_save = True
        if m in ("sub", "add", "and", "or", "xor") and ops and ops[0].type == X86_OP_REG:
            rn = ins.reg_name(ops[0].reg)
            if rn == "esp":
                if not (m in ("sub", "add") and len(ops) == 2 and ops[1].type == X86_OP_IMM):
                    return False, None, None, None
            elif rn in ("ebp", "bp") and saw_ebp_save:
                return False, None, None, None

    if len(ret_pops) != 1:
        return False, None, None, None
    last_m = insns[-1].mnemonic.split()[-1]
    if last_m not in ("ret", "retn", "jmp"):
        return False, None, None, None

    ret_pop = next(iter(ret_pops))

    # Propagate exact esp_delta across CFG
    work = collections.deque([0])
    while work:
        i = work.popleft()
        d = esp_delta[i]
        ins = insns[i]
        m = ins.mnemonic
        ops = ins.operands

        nd = d
        if m == "push":
            nd = d - 4
        elif m == "pop":
            nd = d + 4
        elif m == "pushfd":
            nd = d - 4
        elif m == "popfd":
            nd = d + 4
        elif m == "pushf":
            nd = d - 4
        elif m == "popf":
            nd = d + 4
        elif m == "sub" and ops and ops[0].type == X86_OP_REG and ins.reg_name(ops[0].reg) == "esp":
            nd = d - _u32_to_i32(ops[1].imm)
        elif m == "add" and ops and ops[0].type == X86_OP_REG and ins.reg_name(ops[0].reg) == "esp":
            nd = d + _u32_to_i32(ops[1].imm)
        elif m == "mov" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG:
            if ins.reg_name(ops[0].reg) == "ebp" and ins.reg_name(ops[1].reg) == "esp":
                if ebp_delta is None:
                    ebp_delta = d
                elif ebp_delta != d:
                    return False, None, None, None
        elif m == "leave":
            if ebp_delta is None:
                return False, None, None, None
            nd = ebp_delta + 4
        elif m in ("ret", "retn"):
            if d != 0:
                return False, None, None, None
            continue

        # Ensure any ebp mem access uses valid frame pointer
        for op in ops:
            if op.type == X86_OP_MEM:
                b = ins.reg_name(op.mem.base) if op.mem.base else None
                ix = ins.reg_name(op.mem.index) if op.mem.index else None
                if ix in ("esp", "ebp"):
                    return False, None, None, None
                if b == "ebp" and not saw_ebp_save:
                    return False, None, None, None

        succs = []
        if m == "jmp":
            succs.append(addr_to_idx[ops[0].imm & 0xFFFFFFFF])
        elif m.startswith("j"):
            succs.append(addr_to_idx[ops[0].imm & 0xFFFFFFFF])
            if i + 1 < n:
                succs.append(i + 1)
        else:
            if i + 1 < n:
                succs.append(i + 1)

        for si in succs:
            if esp_delta[si] is None:
                esp_delta[si] = nd
                work.append(si)
            elif esp_delta[si] != nd:
                return False, None, None, None

    if any(x is None for x in esp_delta):
        return False, None, None, None

    return True, esp_delta, ebp_delta, ret_pop


def _extract_balanced_wr32(stmt: str, match_end: int):
    """Extract (val_expr, close_paren_idx) for wr32[_stk](addr, val)."""
    depth = 1
    i = match_end
    n = len(stmt)
    while i < n:
        ch = stmt[i]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return stmt[match_end:i], i
        i += 1
    return None, -1


def apply_hot_abi_opt(
    va: int,
    insns,
    labels,
    opt_body_lines,
    orig_body_lines,
    insn_line_spans,
    stats=None,
):
    """Apply DW8_HOT_ABI=1 localization + dual-entry native ABI + weak _orig fallback.

    Returns (emit_lines, has_orig_fallback, localized_count, native_args_count).
    """
    ok, esp_delta, ebp_delta, ret_pop = _analyze_stack_frame(insns, labels)
    if not ok:
        return None, False, 0, None

    # Map every memory access on esp/ebp to its entry-relative byte offset
    slot_widths = collections.defaultdict(set)
    slot_blocked = set()
    slot_writes = set()
    arg_reads = set()

    for idx, ins in enumerate(insns):
        d_esp = esp_delta[idx]
        mnem = ins.mnemonic
        is_rdwr32_only = (mnem == "mov")
        for op_i, op in enumerate(ins.operands):
            if op.type != X86_OP_MEM:
                continue
            b = ins.reg_name(op.mem.base) if op.mem.base else None
            if b not in ("esp", "ebp"):
                continue
            base_d = d_esp if b == "esp" else ebp_delta
            if base_d is None:
                return None, False, 0, None
            off = base_d + _u32_to_i32(op.mem.disp)
            # Track overlapping byte widths on every touched byte
            for byte_off in range(off, off + op.size):
                slot_widths[byte_off].add((off, op.size))
                if not is_rdwr32_only or op.size != 4:
                    slot_blocked.add(byte_off)
            is_write = (op_i == 0 and ins.mnemonic not in ("cmp", "test"))
            if is_write:
                slot_writes.add(off)
                if off >= 4:
                    # Function writes to incoming arg slot -> skip native arg promotion
                    return None, False, 0, None
            elif off >= 4 and (off - 4) % 4 == 0 and op.size == 4:
                arg_reads.add((off - 4) // 4)

    # Disjoint 32-bit local frame slots strictly below entry ESP (off < 0)
    # where every access is an exact 32-bit `mov` (rd32/wr32).
    local_slots = set()
    for off_entries in slot_widths.values():
        if len(off_entries) != 1:
            continue
        off, sz = next(iter(off_entries))
        if off < 0 and (off % 4 == 0) and sz == 4:
            if all(slot_widths[off + k] == {(off, 4)} and (off + k) not in slot_blocked for k in range(4)):
                local_slots.add(off)

    # Recover contiguous native argument count (0..6)
    num_args = 0
    if arg_reads:
        max_arg = max(arg_reads)
        if max_arg < 6:
            num_args = max_arg + 1
        else:
            arg_reads.clear()

    if not local_slots and num_args == 0 and len(insns) < 6:
        return None, False, 0, None

    # Rewrite opt_body_lines per instruction span using exact esp_delta[idx]
    # Note: we must map line index -> insn index via insn_line_spans
    line_to_insn = {}
    for ins_idx, (l_start, l_end) in insn_line_spans.items():
        for li in range(l_start, l_end):
            line_to_insn[li] = ins_idx

    new_body = []
    for li, line in enumerate(opt_body_lines):
        ins_idx = line_to_insn.get(li)
        if ins_idx is None:
            new_body.append(line)
            continue

        d_esp = esp_delta[ins_idx]
        cur = line

        # Rewrite wr32[_stk](c->esp/ebp + disp, val) on localized slots
        if local_slots:
            while True:
                m_w = _STK_WR_RE.search(cur)
                if not m_w:
                    break
                reg = m_w.group(1)
                disp = _u32_to_i32(int(m_w.group(2), 16)) if m_w.group(2) else 0
                base_d = d_esp if reg == "esp" else ebp_delta
                off = base_d + disp
                if off not in local_slots:
                    break
                val_expr, close_idx = _extract_balanced_wr32(cur, m_w.end())
                if val_expr is None:
                    break
                slot_var = f"_lslot_m{-off}"
                repl = f"{slot_var} = (uint32_t)({val_expr})"
                cur = cur[:m_w.start()] + repl + cur[close_idx + 1:]

        # Rewrite rd32[_stk](c->esp/ebp + disp) on localized slots or native args
        def _rd_repl(m):
            reg = m.group(1)
            disp = _u32_to_i32(int(m.group(2), 16)) if m.group(2) else 0
            base_d = d_esp if reg == "esp" else ebp_delta
            off = base_d + disp
            if off in local_slots:
                return f"_lslot_m{-off}"
            if num_args > 0 and off >= 4 and (off - 4) % 4 == 0:
                arg_i = (off - 4) // 4
                if arg_i < num_args:
                    return f"_arg{arg_i}"
            return m.group(0)

        cur = _STK_RD_RE.sub(_rd_repl, cur)

        # Rewrite `c->esp += ret_pop; return;` -> `return c->eax;` inside _native
        m_ret = _RET_STMT_RE.match(cur)
        if m_ret and int(m_ret.group(1)) == ret_pop:
            cur = "    return c->eax;"

        new_body.append(cur)

    if stats is not None:
        stats["hot_abi_funcs"] += 1
        stats["hot_localized_slots"] += len(local_slots)
        if num_args > 0:
            stats["hot_native_abi_funcs"] += 1

    # Build emitted C:
    # 1. DW8_WEAK_SYM void L_XXXXXXXX_orig(CPU * __restrict c)
    # 2. static uint32_t L_XXXXXXXX_native(CPU * __restrict c[, uint32_t _arg0, ...])
    # 3. void L_XXXXXXXX(CPU * __restrict c)
    out = []
    out.append(f"DW8_WEAK_SYM void L_{va:08X}_orig(CPU * __restrict c)")
    out.append("{")
    out.extend(orig_body_lines)
    out.append("}")
    out.append("")

    arg_sig = "".join(f", uint32_t _arg{k}" for k in range(num_args))
    out.append(f"static uint32_t L_{va:08X}_native(CPU * __restrict c{arg_sig})")
    out.append("{")
    out.append("    uint8_t * const _dw8_m = DW8_MEM_BASE_PTR;")
    out.append("    (void)_dw8_m;")
    for off in sorted(local_slots, reverse=True):
        out.append(f"    uint32_t _lslot_m{-off} = 0u;")
    out.extend(new_body)
    out.append("    return c->eax;")
    out.append("}")
    out.append("")

    out.append(f"void L_{va:08X}(CPU * __restrict c)")
    out.append("{")
    out.append("    uint8_t * const _dw8_m = DW8_MEM_BASE_PTR;")
    out.append("    (void)_dw8_m;")
    out.append(f"    if (DW8_UNLIKELY(g_dw8_force_orig)) {{ L_{va:08X}_orig(c); return; }}")
    if num_args > 0:
        for k in range(num_args):
            out.append(f"    uint32_t _a{k} = rd32_stk(c->esp + {4 + 4 * k}u);")
        call_args = "".join(f", _a{k}" for k in range(num_args))
        out.append(f"    c->eax = L_{va:08X}_native(c{call_args});")
    else:
        out.append(f"    c->eax = L_{va:08X}_native(c);")
    out.append(f"    c->esp += {ret_pop}u;")
    out.append("}")

    return out, True, len(local_slots), num_args
