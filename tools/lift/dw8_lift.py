#!/usr/bin/env python3
"""
tools/lift/dw8_lift.py

DW8-specific x86-32 -> C static recompiler driver built on top of
third_party/pcrecomp/tools/lift/lift32_cpu.py (without modifying third_party/).

Additions over base Lifter:
  - pause   -> op_pause()
  - cpuid   -> op_cpuid(c)
  - xlatb   -> op_xlatb(c)
  - aaa     -> op_aaa(c)
  - haddps  -> sse_haddps(&c->xmm[d], src_xmm)
  - movlhps -> sse_movlhps(&c->xmm[d], c->xmm[s])
  - pmaxsw  -> sse_pmaxsw(&c->xmm[d], src_xmm)
  - fxam    -> op_fxam(c)
  - std/cld -> c->df = 1 / c->df = 0, and string ops (movs/stos/lods/scas/cmps)
               honor c->df via step = c->df ? (uint32_t)(-sz) : sz

Optimizations:
  - A: Sound intra-function CFG backward EFLAGS liveness DCE & minimal flag helpers
       (eliminates dead flag computations completely and drops parity8/AF when dead;
       conservatively preserves ALL_FLAGS across call/ret/external-jmp/indirect-jmp).
  - B: Direct C function calls: generates generated/chunks/dw8_lifted_decls.h and
       devirtualizes literal dispatch/dispatch_jmp calls to L_XXXXXXXX(c) or
       dw8_crt_native_memmove(c) / dw8_crt_native_memset(c).

Output:
  - Filters to real .text functions (default 0x00401000 <= va < 0x009D3000),
    skipping dead .bind functions (va >= 0x00D88000) and non-.text false hits.
  - Emits chunked C files: generated/chunks/dw8_chunk_000.c .. dw8_chunk_NNN.c
  - Emits forward decls:   generated/chunks/dw8_lifted_decls.h
  - Emits dispatch table:  generated/chunks/dw8_lifted_table.c
"""
import argparse
import collections
import glob
import os
import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
PCRECOMP_LIFT_DIR = REPO_ROOT / "third_party" / "pcrecomp" / "tools" / "lift"
sys.path.insert(0, str(PCRECOMP_LIFT_DIR))

from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_OP_REG
import lift32_cpu
from lift32_cpu import (
    Lifter,
    R8H,
    R8L,
    R16,
    R32,
    REP_PREFIXES,
    STRING_OPS,
    load_bounds,
    reg_read,
    reg_write,
)

DEFAULT_PE = "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8/Launch.exe"
DEFAULT_FUNCS = str(REPO_ROOT / "analysis" / "Launch_funcs.txt")
DEFAULT_OUT_DIR = str(REPO_ROOT / "generated" / "chunks")
DEFAULT_TEXT_START = 0x00401000
DEFAULT_TEXT_END = 0x009D3000

# ---- EFLAGS bitmask constants ----
F_CF = 1 << 0
F_ZF = 1 << 1
F_SF = 1 << 2
F_OF = 1 << 3
F_PF = 1 << 4
F_AF = 1 << 5
ALL_FLAGS = F_CF | F_ZF | F_SF | F_OF | F_PF | F_AF
LOGIC_FLAGS = F_CF | F_ZF | F_SF | F_OF | F_PF
INCDEC_FLAGS = F_ZF | F_SF | F_OF | F_PF | F_AF
SHIFT_FLAGS = F_CF | F_ZF | F_SF | F_PF
NO_PF_AF_MASK = F_CF | F_ZF | F_SF | F_OF

# Condition-code suffix -> flags read (exact match to lift32_cpu._cond)
COND_FLAGS_SUFFIX = {
    "e": F_ZF, "z": F_ZF, "ne": F_ZF, "nz": F_ZF,
    "be": F_CF | F_ZF, "na": F_CF | F_ZF,
    "a": F_CF | F_ZF, "nbe": F_CF | F_ZF,
    "b": F_CF, "c": F_CF, "nae": F_CF,
    "ae": F_CF, "nb": F_CF, "nc": F_CF,
    "l": F_SF | F_OF, "nge": F_SF | F_OF,
    "ge": F_SF | F_OF, "nl": F_SF | F_OF,
    "le": F_ZF | F_SF | F_OF, "ng": F_ZF | F_SF | F_OF,
    "g": F_ZF | F_SF | F_OF, "nle": F_ZF | F_SF | F_OF,
    "s": F_SF, "ns": F_SF,
    "o": F_OF, "no": F_OF,
    "p": F_PF, "pe": F_PF, "np": F_PF, "po": F_PF,
    "ecxz": 0, "cxz": 0,
}

FCMOV_FLAGS_SUFFIX = {
    "b": F_CF, "nb": F_CF,
    "e": F_ZF, "ne": F_ZF,
    "be": F_CF | F_ZF, "nbe": F_CF | F_ZF,
    "u": F_PF, "nu": F_PF,
}

# Verified instructions that neither read nor modify arithmetic EFLAGS
NO_FLAG_MNEMONICS = frozenset((
    "mov", "movzx", "movsx", "lea", "push", "pop", "xchg", "bswap",
    "cbw", "cwde", "cwd", "cdq", "leave", "enter",
    "lds", "les", "lfs", "lgs", "lss",
    "not", "div", "idiv",
    "nop", "hint_nop", "wait", "fwait", "fnop", "pause",
    "cld", "std", "stmxcsr", "ldmxcsr", "cpuid", "xlat", "xlatb",
    "jmp", "loop",
))

NO_FLAG_STRING_BASES = frozenset((
    "movsb", "movsw", "movsd",
    "stosb", "stosw", "stosd",
    "lodsb", "lodsw", "lodsd",
))

NO_FLAG_FPU_MNEMONICS = frozenset((
    "fld", "fild", "fldz", "fld1", "fldpi", "fldl2e", "fldl2t", "fldlg2", "fldln2",
    "fst", "fstp", "fist", "fistp", "fisttp", "fprem", "fprem1",
    "fchs", "fabs", "fsqrt", "fsin", "fcos", "fptan", "fpatan",
    "frndint", "fscale", "fsincos", "fyl2x", "fyl2xp1", "f2xm1", "fxtract",
    "ftst", "fxch", "fxam",
    "fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr",
    "faddp", "fsubp", "fsubrp", "fmulp", "fdivp", "fdivrp",
    "fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr",
    "ficom", "ficomp",
    "fcom", "fcomp", "fcompp", "fucom", "fucomp", "fucompp",
    "fnstsw", "fstsw", "fnstcw", "fstcw", "fldcw",
    "fnclex", "fclex", "fninit", "finit", "ffree", "fldenv", "fnstenv",
))

SSE_FLAG_WRITERS = frozenset(("ucomiss", "comiss", "ucomisd", "comisd"))
FPU_FLAG_WRITERS = frozenset(("fcomi", "fucomi", "fcomip", "fucomip", "fcompi", "fucompi"))

# Native C overrides for MSVC asm CRT memcpy/memmove/memset (which have inline .text jump tables)
CRT_DIRECT_OVERRIDES = {
    0x005B1DD0: "dw8_crt_native_memmove",  # memcpy
    0x005B3A90: "dw8_crt_native_memmove",  # memmove
    0x005B3910: "dw8_crt_native_memset",   # memset
}

TERMINATORS_NO_FALLTHROUGH = frozenset((
    "ret", "retn", "retf", "iret", "iretd", "hlt", "int", "int3", "ud2",
))


class DW8Lifter(Lifter):
    """Lifter subclass covering every remaining opcode in Launch.exe (.text)
    with sound CFG backward EFLAGS liveness DCE."""

    def __init__(self, pe_path, image_base, image_size, read_va=None):
        super().__init__(pe_path, image_size, read_va)
        self.image_lo = image_base
        self.image_hi = image_base + image_size
        # Optimization telemetry
        self.stat_dead_flags = 0
        self.stat_minimal_flags = 0
        self.stat_full_flags = 0
        self.stat_dead_cmp_test = 0
        self.stat_zero_xor = 0
        self.stat_logic_cf_zf = 0

    def is_sse(self, insn):
        m = insn.mnemonic
        if m in ("haddps", "movlhps"):
            return True
        if m == "pmaxsw":
            return any(self._is_xmm(o) for o in insn.operands)
        return super().is_sse(insn)

    def sse(self, insn):
        m = insn.mnemonic
        ops = insn.operands
        if m == "haddps":
            d, s = ops[0], ops[1]
            return [f"sse_haddps(&c->xmm[{self._xi(d)}], {self._xm(insn, s)});"]
        if m == "movlhps":
            d, s = ops[0], ops[1]
            return [f"sse_movlhps(&c->xmm[{self._xi(d)}], c->xmm[{self._xi(s)}]);"]
        if m == "pmaxsw":
            d, s = ops[0], ops[1]
            return [f"sse_pmaxsw(&c->xmm[{self._xi(d)}], {self._xm(insn, s)});"]
        return super().sse(insn)

    def fpu(self, insn):
        if insn.mnemonic == "fxam":
            return ["op_fxam(c);"]
        return super().fpu(insn)

    # ---- Sound EFLAGS use/def model ----
    def _insn_flag_effects(self, insn):
        """Return (use_mask, kill_mask) for arithmetic EFLAGS {CF,ZF,SF,OF,PF,AF}.

        Soundness invariant:
          - use_mask is an OVER-approximation of flags read by `insn`.
          - kill_mask is an UNDER-approximation of flags definitely overwritten by `insn`.
          - Any unrecognized instruction conservatively returns (ALL_FLAGS, 0).
        """
        m = insn.mnemonic
        ops = insn.operands

        # Conservatively leave LOCK-prefixed instructions untouched
        if m.startswith("lock "):
            return (ALL_FLAGS, 0)

        # Normalize non-string F3/F2 hint prefix (e.g. `repz ret`)
        parts = m.split()
        if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
            m = parts[1]
            parts = [m]

        # SSE instructions (check before string ops so SSE2 `movsd xmm, ...` stays SSE)
        if self.is_sse(insn):
            if m in SSE_FLAG_WRITERS:
                return (0, ALL_FLAGS)
            return (0, 0)

        # x87 FPU instructions
        if m[0] == "f":
            if m in FPU_FLAG_WRITERS:
                return (0, ALL_FLAGS)
            if m.startswith("fcmov"):
                uf = FCMOV_FLAGS_SUFFIX.get(m[5:])
                return (uf, 0) if uf is not None else (ALL_FLAGS, 0)
            if m in NO_FLAG_FPU_MNEMONICS:
                return (0, 0)
            return (ALL_FLAGS, 0)

        # Prefetch hints
        if m.startswith("prefetch"):
            return (0, 0)

        # Verified no-flag instructions
        if m in NO_FLAG_MNEMONICS:
            return (0, 0)

        # String ops
        if parts[0] in REP_PREFIXES or parts[0] in STRING_OPS:
            rep = parts[0] if len(parts) > 1 else None
            base = parts[1] if rep else parts[0]
            if base in NO_FLAG_STRING_BASES:
                return (0, 0)
            if base in ("scasb", "scasw", "scasd", "cmpsb", "cmpsw", "cmpsd"):
                # Without REP: always executes flags_sub once -> kills ALL_FLAGS.
                # With REP: ecx might be 0 -> conservatively kills 0.
                return (0, 0) if rep else (0, ALL_FLAGS)
            return (ALL_FLAGS, 0)

        # Direct call: get-PC idiom pushes EIP without transferring; real call preserves ALL_FLAGS
        if m == "call":
            if ops and ops[0].type == X86_OP_IMM and ops[0].imm == insn.address + insn.size:
                return (0, 0)
            return (ALL_FLAGS, 0)

        # Conditional jumps / cmov / setcc / loopcc
        if m.startswith("j"):
            uf = COND_FLAGS_SUFFIX.get(m[1:])
            return (uf, 0) if uf is not None else (ALL_FLAGS, 0)
        if m.startswith("cmov"):
            uf = COND_FLAGS_SUFFIX.get(m[4:])
            return (uf, 0) if uf is not None else (ALL_FLAGS, 0)
        if m.startswith("set") and m != "setssbsy":
            uf = COND_FLAGS_SUFFIX.get(m[3:])
            return (uf, 0) if uf is not None else (ALL_FLAGS, 0)
        if m in ("loope", "loopz", "loopne", "loopnz"):
            return (F_ZF, 0)

        # Core integer arithmetic / logic / compare
        if m in ("add", "sub", "cmp", "neg"):
            return (0, ALL_FLAGS)
        if m in ("and", "or", "xor", "test"):
            # Intel SDM: AND/OR/XOR/TEST write CF,OF,SF,ZF,PF and clobber (undefine) AF.
            return (0, ALL_FLAGS)
        if m in ("inc", "dec"):
            return (0, INCDEC_FLAGS)
        if m in ("adc", "sbb"):
            return (F_CF, ALL_FLAGS)

        # Shifts: ONLY kill SHIFT_FLAGS when count is a known non-zero immediate!
        if m in ("shl", "sal", "shr", "sar"):
            if len(ops) == 1:
                return (0, SHIFT_FLAGS)
            if len(ops) > 1 and ops[1].type == X86_OP_IMM and (ops[1].imm & 31) != 0:
                return (0, SHIFT_FLAGS)
            return (0, 0)

        # Rotates / double shifts / bit ops / mul
        if m in ("rol", "ror", "shld", "shrd"):
            return (0, 0)
        if m in ("rcl", "rcr"):
            return (F_CF, 0)
        if m in ("mul", "imul"):
            return (0, F_CF | F_OF)
        if m in ("bsf", "bsr"):
            return (0, F_ZF)
        if m in ("bt", "bts", "btr", "btc"):
            return (0, F_CF)
        if m in ("xadd", "cmpxchg"):
            return (0, ALL_FLAGS)

        # Explicit EFLAGS ops
        if m == "sahf":
            return (0, F_CF | F_PF | F_AF | F_ZF | F_SF)
        if m == "lahf":
            return (F_CF | F_PF | F_AF | F_ZF | F_SF, 0)
        if m in ("pushfd", "pushf"):
            return (ALL_FLAGS, 0)
        if m in ("popfd", "popf"):
            return (0, ALL_FLAGS)
        if m == "aaa":
            return (F_AF, F_AF | F_CF)

        # Conservative default: reads all flags, kills none
        return (ALL_FLAGS, 0)

    def _analyze_flags(self, insns, labels):
        """Run sound intra-function CFG backward liveness analysis over arithmetic EFLAGS.

        Returns a list `live_after` of length len(insns) where `live_after[i]` is the
        bitmask of flags that may be read after instruction `i`.
        """
        n = len(insns)
        if n == 0:
            return []

        addr_to_idx = {ins.address: i for i, ins in enumerate(insns)}
        effects = [self._insn_flag_effects(ins) for ins in insns]

        # Build basic block boundaries
        leaders = {0}
        for i, ins in enumerate(insns):
            if ins.address in labels:
                leaders.add(i)
            m = ins.mnemonic
            if m.startswith("lock "):
                m = m[5:]
            parts = m.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                m = parts[1]
            if (
                m in TERMINATORS_NO_FALLTHROUGH
                or m == "jmp"
                or (m.startswith("j") and self._cond(m) is not None)
                or m in ("loop", "loope", "loopz", "loopne", "loopnz")
            ):
                if i + 1 < n:
                    leaders.add(i + 1)

        block_starts = sorted(leaders)
        num_b = len(block_starts)
        idx_to_block = {s: b for b, s in enumerate(block_starts)}

        gen_b = [0] * num_b
        kill_b = [0] * num_b
        succs = [[] for _ in range(num_b)]
        exits_func = [False] * num_b

        for b in range(num_b):
            s = block_starts[b]
            e = block_starts[b + 1] if b + 1 < num_b else n

            # Block summary transfer function (backward over [s, e))
            g = 0
            k = 0
            for i in range(e - 1, s - 1, -1):
                u, d = effects[i]
                g = (g & ~d) | u
                k |= d
            gen_b[b] = g
            kill_b[b] = k

            # Outgoing CFG edges from last instruction of block
            last_ins = insns[e - 1]
            m = last_ins.mnemonic
            if m.startswith("lock "):
                m = m[5:]
            parts = m.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                m = parts[1]

            if m in TERMINATORS_NO_FALLTHROUGH:
                exits_func[b] = True
            elif m == "jmp":
                ops = last_ins.operands
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM and t.imm in addr_to_idx:
                    succs[b].append(idx_to_block[addr_to_idx[t.imm]])
                elif last_ins.address in self.jumptables:
                    for tv in sorted(set(self.jumptables[last_ins.address])):
                        if tv in addr_to_idx:
                            succs[b].append(idx_to_block[addr_to_idx[tv]])
                    # Fallback dispatch_jmp(c, _jt) can exit function
                    exits_func[b] = True
                else:
                    exits_func[b] = True
            elif (m.startswith("j") and self._cond(m) is not None) or m in (
                "loop", "loope", "loopz", "loopne", "loopnz"
            ):
                if e < n:
                    succs[b].append(idx_to_block[e])
                else:
                    exits_func[b] = True
                ops = last_ins.operands
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM and t.imm in addr_to_idx:
                    succs[b].append(idx_to_block[addr_to_idx[t.imm]])
                else:
                    exits_func[b] = True
            else:
                if e < n:
                    succs[b].append(idx_to_block[e])
                else:
                    exits_func[b] = True

        # Monotone fixed-point backward dataflow over 6-bit flag masks
        live_in = [0] * num_b
        live_out = [0] * num_b
        changed = True
        while changed:
            changed = False
            for b in range(num_b - 1, -1, -1):
                lo = ALL_FLAGS if exits_func[b] else 0
                for sb in succs[b]:
                    lo |= live_in[sb]
                li = (lo & ~kill_b[b]) | gen_b[b]
                if lo != live_out[b] or li != live_in[b]:
                    live_out[b] = lo
                    live_in[b] = li
                    changed = True

        # Per-instruction live_after masks
        live_after = [ALL_FLAGS] * n
        for b in range(num_b):
            s = block_starts[b]
            e = block_starts[b + 1] if b + 1 < num_b else n
            live = live_out[b]
            for i in range(e - 1, s - 1, -1):
                live_after[i] = live
                u, d = effects[i]
                live = (live & ~d) | u

        return live_after

    # ---- Optimized single-eval memory RMW helpers ----
    def _mem_rmw_parts(self, insn, op):
        """Return (addr_expr, rd_expr_using__a, wr_fmt_using__a_and_val) or None."""
        sz = op.size
        if sz not in (1, 2, 4):
            return None
        if self.seg_name(op) == "fs":
            off = self.seg_off(insn, op)
            r = {1: "FS_RD8(c, _a)", 2: "FS_RD16(c, _a)", 4: "FS_RD32(c, _a)"}[sz]
            w = {1: "FS_WR8(c, _a, {v});", 2: "FS_WR16(c, _a, {v});", 4: "FS_WR32(c, _a, {v});"}[sz]
            return (off, r, w)
        addr = self.addr_expr(insn, op)
        r = {1: "rd8(_a)", 2: "rd16(_a)", 4: "rd32(_a)"}[sz]
        w = {1: "wr8(_a, {v});", 2: "wr16(_a, {v});", 4: "wr32(_a, {v});"}[sz]
        return (addr, r, w)

    def _cast_sz(self, sz):
        return {1: "(uint8_t)", 2: "(uint16_t)", 4: "(uint32_t)"}[sz]

    def _emit_rmw(self, insn, d, val_from_a):
        """Emit read-modify-write for register or memory `d` using callback val_from_a(a_expr)."""
        if d.type == X86_OP_REG:
            rname = self.md.reg_name(d.reg)
            if rname not in R32 and rname not in R16 and rname not in R8L and rname not in R8H:
                return None
            a_expr = reg_read(rname)
            return [reg_write(rname, val_from_a(a_expr))]
        if d.type == X86_OP_MEM:
            parts = self._mem_rmw_parts(insn, d)
            if parts is None:
                return None
            addr, r_expr, w_fmt = parts
            val = val_from_a(r_expr)
            return [f"{{ uint32_t _a = {addr}; {w_fmt.format(v=val)} }}"]
        return None

    def translate_opt(self, insn, labels, live_after):
        """Translate `insn` using `live_after` EFLAGS mask to eliminate or minimize flag work."""
        m = insn.mnemonic
        ops = insn.operands

        # Never alter LOCK-prefixed instructions
        if m.startswith("lock "):
            return self.translate(insn, labels)

        # ---- 1. cmp ----
        if m == "cmp" and len(ops) == 2 and ops[0].size in (1, 2, 4):
            needed = live_after & ALL_FLAGS
            if needed == 0:
                self.stat_dead_flags += 1
                self.stat_dead_cmp_test += 1
                return ["/* dead cmp */"]
            d, s = ops[0], ops[1]
            a = self._read_dst(insn, d)
            b = self.src(insn, s)
            sz = d.size
            if needed == F_ZF:
                self.stat_minimal_flags += 1
                return [f"flags_sub_zf(c, {a}, {b}, {sz});"]
            if (needed & ~(F_CF | F_ZF)) == 0:
                self.stat_minimal_flags += 1
                return [f"flags_sub_cf_zf(c, {a}, {b}, {sz});"]
            if (needed & (F_PF | F_AF)) == 0:
                self.stat_minimal_flags += 1
                return [f"flags_sub_no_pf(c, {a}, {b}, {sz});"]
            self.stat_full_flags += 1
            return [f"flags_sub(c, {a}, {b}, {sz});"]

        # ---- 2. test ----
        if m == "test" and len(ops) == 2 and ops[0].size in (1, 2, 4):
            needed = live_after & LOGIC_FLAGS
            if needed == 0:
                self.stat_dead_flags += 1
                self.stat_dead_cmp_test += 1
                return ["/* dead test */"]
            d, s = ops[0], ops[1]
            a = self._read_dst(insn, d)
            b = self.src(insn, s)
            sz = d.size
            if needed == F_ZF:
                self.stat_minimal_flags += 1
                return [f"flags_logic_zf(c, {a} & {b}, {sz});"]
            if (needed & ~(F_CF | F_ZF)) == 0:
                self.stat_minimal_flags += 1
                self.stat_logic_cf_zf += 1
                return [f"flags_logic_cf_zf(c, {a} & {b}, {sz});"]
            if (needed & F_PF) == 0:
                self.stat_minimal_flags += 1
                return [f"flags_logic_zsf(c, {a} & {b}, {sz});"]
            self.stat_full_flags += 1
            return [f"flags_logicz(c, {a} & {b}, {sz});"]

        # ---- 3. and / or / xor ----
        if m in ("and", "or", "xor") and len(ops) == 2 and ops[0].size in (1, 2, 4):
            d, s = ops[0], ops[1]
            sz = d.size
            needed = live_after & LOGIC_FLAGS
            cop = {"and": "&", "or": "|", "xor": "^"}[m]
            is_same_reg_xor = (
                m == "xor"
                and d.type == X86_OP_REG
                and s.type == X86_OP_REG
                and d.reg == s.reg
            )
            if needed == 0:
                if is_same_reg_xor:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32 or rname in R16 or rname in R8L or rname in R8H:
                        self.stat_dead_flags += 1
                        self.stat_zero_xor += 1
                        if rname in R32:
                            return [f"c->{rname} = 0u;"]
                        return [reg_write(rname, "0u")]
                b = self.src(insn, s)
                if d.type == X86_OP_REG:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32:
                        self.stat_dead_flags += 1
                        return [f"c->{rname} {cop}= (uint32_t)({b});"]
                cast = self._cast_sz(sz)
                emitted = self._emit_rmw(
                    insn, d, lambda a: f"{cast}((uint32_t)({a}) {cop} (uint32_t)({b}))"
                )
                if emitted is not None:
                    self.stat_dead_flags += 1
                    return emitted
            else:
                b = self.src(insn, s)
                if needed == F_ZF:
                    helper = "flags_logic_zf"
                    stat_kind = "min"
                elif (needed & ~(F_CF | F_ZF)) == 0:
                    helper = "flags_logic_cf_zf"
                    stat_kind = "min"
                    self.stat_logic_cf_zf += 1
                elif (needed & F_PF) == 0:
                    helper = "flags_logic_zsf"
                    stat_kind = "min"
                else:
                    helper = "flags_logicz"
                    stat_kind = "full"
                expr_fn = (
                    (lambda _a: f"{helper}(c, 0u, {sz})")
                    if is_same_reg_xor
                    else (lambda a: f"{helper}(c, {a} {cop} {b}, {sz})")
                )
                emitted = self._emit_rmw(insn, d, expr_fn)
                if emitted is not None:
                    if stat_kind == "min":
                        self.stat_minimal_flags += 1
                    else:
                        self.stat_full_flags += 1
                    return emitted

        # ---- 4. add / sub ----
        if m in ("add", "sub") and len(ops) == 2 and ops[0].size in (1, 2, 4):
            d, s = ops[0], ops[1]
            sz = d.size
            needed = live_after & ALL_FLAGS
            cop = "+" if m == "add" else "-"
            b = self.src(insn, s)
            if needed == 0:
                if d.type == X86_OP_REG:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32:
                        self.stat_dead_flags += 1
                        return [f"c->{rname} {cop}= (uint32_t)({b});"]
                cast = self._cast_sz(sz)
                emitted = self._emit_rmw(
                    insn, d, lambda a: f"{cast}((uint32_t)({a}) {cop} (uint32_t)({b}))"
                )
                if emitted is not None:
                    self.stat_dead_flags += 1
                    return emitted
            else:
                if m == "sub":
                    if needed == F_ZF:
                        helper, stat_kind = "flags_sub_zf", "min"
                    elif (needed & ~(F_CF | F_ZF)) == 0:
                        helper, stat_kind = "flags_sub_cf_zf", "min"
                    elif (needed & (F_PF | F_AF)) == 0:
                        helper, stat_kind = "flags_sub_no_pf", "min"
                    else:
                        helper, stat_kind = "flags_sub", "full"
                else:
                    if needed == F_ZF:
                        helper, stat_kind = "flags_add_zf", "min"
                    elif (needed & (F_PF | F_AF)) == 0:
                        helper, stat_kind = "flags_add_no_pf", "min"
                    else:
                        helper, stat_kind = "flags_add", "full"
                emitted = self._emit_rmw(insn, d, lambda a: f"{helper}(c, {a}, {b}, {sz})")
                if emitted is not None:
                    if stat_kind == "min":
                        self.stat_minimal_flags += 1
                    else:
                        self.stat_full_flags += 1
                    return emitted

        # ---- 5. inc / dec ----
        if m in ("inc", "dec") and len(ops) == 1 and ops[0].size in (1, 2, 4):
            d = ops[0]
            sz = d.size
            needed = live_after & INCDEC_FLAGS
            if needed == 0:
                if d.type == X86_OP_REG:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32:
                        self.stat_dead_flags += 1
                        return [f"c->{rname}{'++' if m == 'inc' else '--'};"]
                cast = self._cast_sz(sz)
                cop = "+" if m == "inc" else "-"
                emitted = self._emit_rmw(
                    insn, d, lambda a: f"{cast}((uint32_t)({a}) {cop} 1u)"
                )
                if emitted is not None:
                    self.stat_dead_flags += 1
                    return emitted
            else:
                if needed == F_ZF:
                    helper, stat_kind = f"flags_{m}_zf", "min"
                elif needed == F_SF:
                    helper, stat_kind = f"flags_{m}_sf", "min"
                elif (needed & (F_PF | F_AF)) == 0:
                    helper, stat_kind = f"flags_{m}_no_pf", "min"
                else:
                    helper, stat_kind = f"flags_{m}s", "full"
                emitted = self._emit_rmw(insn, d, lambda a: f"{helper}(c, {a}, {sz})")
                if emitted is not None:
                    if stat_kind == "min":
                        self.stat_minimal_flags += 1
                    else:
                        self.stat_full_flags += 1
                    return emitted

        # ---- 6. neg ----
        if m == "neg" and len(ops) == 1 and ops[0].size in (1, 2, 4):
            d = ops[0]
            sz = d.size
            needed = live_after & ALL_FLAGS
            if needed == 0:
                if d.type == X86_OP_REG:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32:
                        self.stat_dead_flags += 1
                        return [f"c->{rname} = 0u - c->{rname};"]
                cast = self._cast_sz(sz)
                emitted = self._emit_rmw(insn, d, lambda a: f"{cast}(0u - (uint32_t)({a}))")
                if emitted is not None:
                    self.stat_dead_flags += 1
                    return emitted
            else:
                if needed == F_ZF:
                    helper, stat_kind = "flags_sub_zf", "min"
                elif (needed & ~(F_CF | F_ZF)) == 0:
                    helper, stat_kind = "flags_sub_cf_zf", "min"
                elif (needed & (F_PF | F_AF)) == 0:
                    helper, stat_kind = "flags_sub_no_pf", "min"
                else:
                    helper, stat_kind = "flags_sub", "full"
                emitted = self._emit_rmw(insn, d, lambda a: f"{helper}(c, 0u, {a}, {sz})")
                if emitted is not None:
                    if stat_kind == "min":
                        self.stat_minimal_flags += 1
                    else:
                        self.stat_full_flags += 1
                    return emitted

        # ---- 7. shl / sal / shr / sar ----
        if m in ("shl", "sal", "shr", "sar") and len(ops) >= 1 and ops[0].size in (1, 2, 4):
            d = ops[0]
            sz = d.size
            needed = live_after & SHIFT_FLAGS
            if needed == 0:
                imm_cnt = None
                if len(ops) == 1:
                    imm_cnt = 1
                elif ops[1].type == X86_OP_IMM:
                    imm_cnt = ops[1].imm & 31
                if imm_cnt == 0:
                    self.stat_dead_flags += 1
                    return [f"/* {m} by 0 */"]
                if d.type == X86_OP_REG and imm_cnt is not None:
                    rname = self.md.reg_name(d.reg)
                    if rname in R32:
                        self.stat_dead_flags += 1
                        if m in ("shl", "sal"):
                            return [f"c->{rname} <<= {imm_cnt}u;"]
                        if m == "shr":
                            return [f"c->{rname} >>= {imm_cnt}u;"]
                        return [f"c->{rname} = (uint32_t)((int32_t)c->{rname} >> {imm_cnt}u);"]
                cnt = f"{imm_cnt}u" if imm_cnt is not None else self.src(insn, ops[1])
                nf_fn = {"shl": "op_shl_nf", "sal": "op_shl_nf", "shr": "op_shr_nf", "sar": "op_sar_nf"}[m]
                emitted = self._emit_rmw(insn, d, lambda a: f"{nf_fn}({a}, {cnt}, {sz})")
                if emitted is not None:
                    self.stat_dead_flags += 1
                    return emitted
            else:
                self.stat_full_flags += 1
                return self.translate(insn, labels)

        if m in ("adc", "sbb"):
            self.stat_full_flags += 1

        return self.translate(insn, labels)

    def translate(self, insn, labels):
        m = insn.mnemonic

        if m == "pause":
            return ["op_pause();"]
        if m == "cpuid":
            return ["op_cpuid(c);"]
        if m in ("xlatb", "xlat"):
            return ["op_xlatb(c);"]
        if m == "aaa":
            return ["op_aaa(c);"]
        if m == "cld":
            return ["c->df = 0u;"]
        if m == "std":
            return ["c->df = 1u;"]

        # Direction-flag-aware string instructions (movs/stos/lods/scas/cmps).
        # Guard with `not self.is_sse(insn)` so SSE2 `movsd xmm, ...` stays SSE.
        if not self.is_sse(insn):
            parts = m.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                # Non-string F3/F2 hint (e.g. `repz ret`) -> delegate to base
                return super().translate(insn, labels)
            if parts[0] in REP_PREFIXES or parts[0] in STRING_OPS:
                rep = parts[0] if len(parts) > 1 else None
                base = parts[1] if rep else parts[0]
                if len(base) >= 5 and base[-1] in ("b", "w", "d") and base[:-1] in (
                    "stos", "movs", "lods", "scas", "cmps"
                ):
                    esz = {"b": 1, "w": 2, "d": 4}[base[-1]]
                    wfn = {1: "wr8", 2: "wr16", 4: "wr32"}[esz]
                    rfn = {1: "rd8", 2: "rd16", 4: "rd32"}[esz]
                    areg = {1: "R8L(c->eax)", 2: "R16(c->eax)", 4: "c->eax"}[esz]
                    step = f"uint32_t _st = c->df ? (uint32_t)(-{esz}) : {esz}u;"

                    if base.startswith("stos"):
                        body = f"{wfn}(c->edi, {areg}); c->edi += _st;"
                        if rep:
                            return [f"{{ {step} while (c->ecx) {{ {body} c->ecx--; }} }}"]
                        return [f"{{ {step} {body} }}"]

                    if base.startswith("movs"):
                        body = f"{wfn}(c->edi, {rfn}(c->esi)); c->esi += _st; c->edi += _st;"
                        if rep:
                            return [f"{{ {step} while (c->ecx) {{ {body} c->ecx--; }} }}"]
                        return [f"{{ {step} {body} }}"]

                    if base.startswith("lods"):
                        if esz == 1:
                            ld = f"SET8L(c->eax, {rfn}(c->esi));"
                        elif esz == 2:
                            ld = f"SET16(c->eax, {rfn}(c->esi));"
                        else:
                            ld = f"c->eax = {rfn}(c->esi);"
                        body = f"{ld} c->esi += _st;"
                        if rep:
                            return [f"{{ {step} while (c->ecx) {{ {body} c->ecx--; }} }}"]
                        return [f"{{ {step} {body} }}"]

                    if base.startswith("scas"):
                        cmp_stmt = f"flags_sub(c, {areg}, {rfn}(c->edi), {esz}); c->edi += _st;"
                        if rep in ("repe", "repz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (!c->zf) break; }} }}"]
                        if rep in ("repne", "repnz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (c->zf) break; }} }}"]
                        return [f"{{ {step} {cmp_stmt} }}"]

                    if base.startswith("cmps"):
                        cmp_stmt = f"flags_sub(c, {rfn}(c->esi), {rfn}(c->edi), {esz}); c->esi += _st; c->edi += _st;"
                        if rep in ("repe", "repz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (!c->zf) break; }} }}"]
                        if rep in ("repne", "repnz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (c->zf) break; }} }}"]
                        return [f"{{ {step} {cmp_stmt} }}"]

        return super().translate(insn, labels)

    def lift_function(self, code, start):
        self.jumptables = {}
        insns = list(self.md.disasm(code, start))
        end = start + len(code)

        if insns and self.read_va:
            tail = insns[-1].address + insns[-1].size
            if tail < end:
                try:
                    extra = self.read_va(tail, (end - tail) + 15)
                except Exception:
                    extra = b""
                for ins in self.md.disasm(extra, tail):
                    if ins.address >= end:
                        break
                    insns.append(ins)
                end = max(end, insns[-1].address + insns[-1].size)

        self.func_start, self.func_end = start, end
        insn_addrs = set(ins.address for ins in insns)
        labels = set()
        for ins in insns:
            if ins.mnemonic.startswith("j") or ins.mnemonic in (
                "loop", "loopne", "loope", "loopz", "loopnz"
            ):
                for op in ins.operands:
                    if op.type == X86_OP_IMM and op.imm in insn_addrs:
                        labels.add(op.imm)
                    elif op.type == X86_OP_MEM and ins.mnemonic == "jmp":
                        d = op.mem.disp & 0xFFFFFFFF
                        if op.mem.index and op.mem.scale == 4 and self.in_image(d):
                            tgts = self.resolve_jumptable(d)
                            if tgts:
                                self.jumptables[ins.address] = tgts
                                labels.update(t for t in tgts if t in insn_addrs)

        live_after = self._analyze_flags(insns, labels)

        out = []
        out.append(f"void L_{start:08X}(CPU * __restrict c)")
        out.append("{")
        out.append("    uint8_t * __restrict const _dw8_m = g_dw8_mem_base;")
        out.append("    (void)_dw8_m;")
        for i, ins in enumerate(insns):
            if ins.address in labels:
                out.append(f"L_{ins.address:08X}:")
            for line in self.translate_opt(ins, labels, live_after[i]):
                out.append(f"    {line:<60} /* {ins.address:08X}: {ins.mnemonic} {ins.op_str} */")

        last = insns[-1].mnemonic.split()[-1] if insns else None
        if last not in ("ret", "retn", "retf", "jmp", "iret", "iretd", "hlt"):
            nxt = insns[-1].address + insns[-1].size if insns else end
            out.append("    /* extent ends mid-function: fall through */")
            out.append(f"    dispatch(c, 0x{nxt:08X}u); return;")

        out.append("}")
        return "\n".join(out)


def parse_relocs(pe, image_base):
    import pefile
    reloc_vas = set()
    try:
        pe.parse_data_directories(
            directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"]]
        )
        for br in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []):
            for e in br.entries:
                if e.type == 3:  # IMAGE_REL_BASED_HIGHLOW
                    reloc_vas.add((image_base + e.rva) & 0xFFFFFFFF)
    except Exception as ex:
        print(f"[!] reloc parse failed: {ex}", file=sys.stderr)
    return reloc_vas


def write_lifted_decls(out_dir, lifted_vas):
    decls_path = os.path.join(out_dir, "dw8_lifted_decls.h")
    lines = [
        "/* AUTO-GENERATED by tools/lift/dw8_lift.py - do not edit */",
        "#ifndef DW8_LIFTED_DECLS_H",
        "#define DW8_LIFTED_DECLS_H",
        '#include "cpu.h"',
        "",
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        "",
        "/* Direct-callable native CRT overrides (defined in runtime/core/dispatch.c) */",
        "extern void dw8_crt_native_memmove(CPU *c);",
        "extern void dw8_crt_native_memset(CPU *c);",
        "",
    ]
    for va in lifted_vas:
        lines.append(f"extern void L_{va:08X}(CPU *c);")
    lines += [
        "",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "#endif /* DW8_LIFTED_DECLS_H */",
        "",
    ]
    with open(decls_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    return decls_path


def write_lifted_table(out_dir, lifted_vas):
    table_path = os.path.join(out_dir, "dw8_lifted_table.c")
    lines = [
        "/* AUTO-GENERATED by tools/lift/dw8_lift.py - do not edit */",
        '#include "cpu.h"',
        "",
    ]
    for va in lifted_vas:
        lines.append(f"extern void L_{va:08X}(CPU *c);")
    lines += [
        "",
        "typedef struct {",
        "    uint32_t va;",
        "    dw8_lifted_fn fn;",
        "} dw8_func_entry_t;",
        "",
        "const dw8_func_entry_t g_dw8_lifted_funcs[] = {",
    ]
    for va in lifted_vas:
        lines.append(f"    {{ 0x{va:08X}u, L_{va:08X} }},")
    lines += [
        "};",
        "",
        "const uint32_t g_dw8_lifted_count = "
        "(uint32_t)(sizeof(g_dw8_lifted_funcs) / sizeof(g_dw8_lifted_funcs[0]));",
        "",
    ]
    with open(table_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    return table_path


_LITERAL_DISPATCH_RE = re.compile(r"dispatch(?:_jmp)?\(c, 0x([0-9A-Fa-f]{6,8})u\)")
_ANY_DISPATCH_RE = re.compile(r"dispatch(?:_jmp)?\(c, ")


def devirtualize_chunks(chunk_files, lifted_set):
    """Rewrite literal dispatch(c, 0xXXXXXXXXu) / dispatch_jmp(c, 0xXXXXXXXXu)
    into direct L_XXXXXXXX(c) or dw8_crt_native_*(c) calls across all chunks."""
    direct_lifted = 0
    direct_crt = 0
    remaining_literal = 0
    remaining_indirect = 0

    def repl(match):
        nonlocal direct_lifted, direct_crt, remaining_literal
        va = int(match.group(1), 16)
        if va in CRT_DIRECT_OVERRIDES:
            direct_crt += 1
            return f"{CRT_DIRECT_OVERRIDES[va]}(c)"
        if va in lifted_set:
            direct_lifted += 1
            return f"L_{va:08X}(c)"
        remaining_literal += 1
        return match.group(0)

    for path in chunk_files:
        with open(path, "r", encoding="utf-8") as f:
            text = f.read()
        new_text = _LITERAL_DISPATCH_RE.sub(repl, text)
        total_left = len(_ANY_DISPATCH_RE.findall(new_text))
        # Count indirect calls = all remaining dispatch calls minus unresolved literals in this file
        lit_left = len(_LITERAL_DISPATCH_RE.findall(new_text))
        remaining_indirect += total_left - lit_left
        if new_text != text:
            with open(path, "w", encoding="utf-8", newline="\n") as f:
                f.write(new_text)

    return direct_lifted, direct_crt, remaining_literal, remaining_indirect


def estimate_span(md, read_va, va, text_end, max_bytes=4096):
    """Estimate a safe contiguous code span for a newly discovered entry VA."""
    avail = min(max_bytes, text_end - va)
    if avail <= 0:
        return 0
    raw = read_va(va, avail)
    if not raw:
        return 0
    far = va
    end = va
    terminators = {"ret", "retn", "retf", "jmp", "int3", "ud2"}
    for ins in md.disasm(raw, va):
        end = ins.address + ins.size
        if ins.mnemonic.startswith("j") and ins.operands and ins.operands[0].type == 2:
            # X86_OP_IMM == 2
            dst = ins.operands[0].imm & 0xFFFFFFFF
            if va < dst < min(va + 2048, text_end):
                if dst > far:
                    far = dst
        if ins.mnemonic in terminators and end > far:
            break
    return max(1, end - va)


def scan_dispatch_targets(text, text_start, text_end):
    found = set()
    for m in _LITERAL_DISPATCH_RE.finditer(text):
        va = int(m.group(1), 16)
        if text_start <= va < text_end:
            found.add(va)
    for line in text.splitlines():
        if "GVA(" in line and not any(
            k in line for k in ("rd8(", "rd16(", "rd32(", "rd64(", "rdf", "rds", "rdxm(", "rdi")
        ):
            for m in re.finditer(r"GVA\(0x([0-9A-Fa-f]{6,8})u?\)", line):
                va = int(m.group(1), 16)
                if text_start <= va < text_end:
                    found.add(va)
    return found


def load_rtti_seeds(rtti_path, text_start, text_end):
    seeds = set()
    if not rtti_path or not os.path.isfile(rtti_path):
        return seeds
    import json
    with open(rtti_path, "r", encoding="utf-8") as f:
        data = json.load(f)
    def walk(obj):
        if isinstance(obj, int):
            if text_start <= obj < text_end:
                seeds.add(obj)
        elif isinstance(obj, str):
            if obj.startswith(("0x", "0X")):
                try:
                    v = int(obj, 16)
                    if text_start <= v < text_end:
                        seeds.add(v)
                except ValueError:
                    pass
        elif isinstance(obj, list):
            for x in obj:
                walk(x)
        elif isinstance(obj, dict):
            for k, v in obj.items():
                if k in ("va", "addr", "address", "entry", "methods", "seeds", "functions"):
                    walk(v)
                elif isinstance(v, (dict, list)):
                    walk(v)
    walk(data)
    return seeds


def load_reloc_code_seeds(pe, image_base, reloc_vas, text_start, text_end):
    """Sweep .rdata/.data base relocations for stored pointers into .text
    (catches __xc_a/__xi_a CRT initializers, vtables, callbacks, microtasks)."""
    import struct
    seeds = set()
    data_start = image_base + 0x5D3000
    data_end   = image_base + 0x92D000
    for rva_va in reloc_vas:
        if data_start <= rva_va < data_end:
            raw = pe.get_data(rva_va - image_base, 4)
            if len(raw) == 4:
                val = struct.unpack("<I", raw)[0]
                if text_start <= val < text_end:
                    seeds.add(val)
    return seeds


def selftest():
    """Unit tests verifying soundness of CFG flag liveness DCE and emission."""
    lf = DW8Lifter(None, 0x00400000, 0x00200000)

    def lift(code_bytes, va=0x00401000):
        return lf.lift_function(code_bytes, va)

    # 1. Dead arithmetic + xor r, r -> 0u before another overwrite
    #    sub esp, 0x10 (83 EC 10); xor eax, eax (31 C0); cmp ebx, 5 (83 FB 05); je +2 (74 02);
    #    add ecx, 1 (83 C1 01); ret (C3)  -- wait: add ecx, 1 -> ret has ALL_FLAGS live out,
    #    so test with overwrite on both branches:
    #    sub esp, 0x10; xor eax, eax; add ecx, 1; ret
    #    sub esp, 0x10 is killed by xor eax, eax (except AF), wait: add ecx, 1 kills ALL_FLAGS!
    #    So BOTH sub esp, 0x10 AND xor eax, eax have needed == 0!
    out = lift(b"\x83\xec\x10\x31\xc0\x83\xc1\x01\xc3")
    assert "c->esp -= (uint32_t)(0x10u);" in out, out
    assert "c->eax = 0u;" in out, out
    assert "flags_add(c, c->ecx, 0x1u, 4)" in out, out  # live into ret!

    # 2. inc/dec MUST preserve CF for downstream adc!
    #    add eax, ebx (01 D8); dec ecx (49); adc edx, 0 (83 D2 00); ret (C3)
    out = lift(b"\x01\xd8\x49\x83\xd2\x00\xc3")
    assert "flags_add_no_pf(c, c->eax, c->ebx, 4)" in out, out  # CF needed by adc!
    assert "c->ecx--;" in out, out                              # dec needs no flags and preserves CF!
    assert "flags_adc(" in out, out

    # 3. cmp before je where both taken & fallthrough overwrite ALL_FLAGS -> flags_sub_zf!
    #    0: cmp eax, 8 (83 F8 08)
    #    3: je +5 (74 05) -> target 0xA
    #    5: add eax, 1 (83 C0 01)
    #    8: jmp +3 (EB 03) -> target 0xD
    #    A: add eax, 2 (83 C0 02)
    #    D: ret (C3)
    out = lift(b"\x83\xf8\x08\x74\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_sub_zf(c, c->eax, 0x8u, 4);" in out, out

    # 4. cmp before ja where both branches kill flags -> flags_sub_cf_zf!
    out = lift(b"\x83\xf8\x08\x77\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_sub_cf_zf(c, c->eax, 0x8u, 4);" in out, out

    # 5. cmp before jl where both branches kill flags -> flags_sub_no_pf!
    out = lift(b"\x83\xf8\x08\x7c\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_sub_no_pf(c, c->eax, 0x8u, 4);" in out, out

    # 6. test before jne where both branches kill flags -> flags_logic_zf!
    out = lift(b"\x85\xc0\x75\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_logic_zf(c, c->eax & c->eax, 4);" in out, out

    # 7. Dead cmp before add -> /* dead cmp */
    out = lift(b"\x83\xf8\x08\x83\xc0\x01\xc3")
    assert "/* dead cmp */" in out, out

    # 8. shl by cl does NOT kill flags from preceding add!
    #    add eax, ebx (01 D8); shl edx, cl (D3 E2); je +0 (74 00); add eax, 1 (83 C0 01); ret (C3)
    out = lift(b"\x01\xd8\xd3\xe2\x74\x00\x83\xc0\x01\xc3")
    assert "flags_add_zf(c, c->eax, c->ebx, 4)" in out, out
    assert "op_shl(c, c->edx, R8L(c->ecx), 4)" in out, out

    # 9. shl by imm 3 when dead -> c->eax <<= 3u;
    #    shl eax, 3 (C1 E0 03); add ebx, 1 (83 C3 01); ret (C3)
    out = lift(b"\xc1\xe0\x03\x83\xc3\x01\xc3")
    assert "c->eax <<= 3u;" in out, out

    # 10. shl by imm 0 does NOT kill flags from preceding cmp!
    #     cmp eax, 5 (83 F8 05); shl edx, 0 (C1 E2 00); je +0 (74 00); add eax, 1 (83 C0 01); ret (C3)
    out = lift(b"\x83\xf8\x05\xc1\xe2\x00\x74\x00\x83\xc0\x01\xc3")
    assert "flags_sub_zf(c, c->eax, 0x5u, 4);" in out, out

    # 11. lahf reads AF/PF -> preceding add MUST keep full flags_add!
    #     add eax, 1 (83 C0 01); lahf (9F); add ecx, 1 (83 C1 01); ret (C3)
    out = lift(b"\x83\xc0\x01\x9f\x83\xc1\x01\xc3")
    assert "flags_add(c, c->eax, 0x1u, 4)" in out, out

    # 11b. xor kills ALL_FLAGS (including AF per Intel SDM), so preceding sub esp becomes flag-free!
    #      sub esp, 0x10 (83 EC 10); xor edx, edx (31 D2); call 0x402000 (E8 F6 0F 00 00); ret (C3)
    out = lift(b"\x83\xec\x10\x31\xd2\xe8\xf6\x0f\x00\x00\xc3")
    assert "c->esp -= (uint32_t)(0x10u);" in out, out
    assert "flags_logicz(c, 0u, 4)" in out, out

    # 12. Memory RMW computes address once into _a
    #     add dword ptr [ebp-4], eax (01 45 FC); add ebx, 1 (83 C3 01); ret (C3)
    out = lift(b"\x01\x45\xfc\x83\xc3\x01\xc3")
    assert "uint32_t _a = (c->ebp + 0xFFFFFFFCu); wr32(_a," in out, out

    # 13. dec before jns inside loop -> flags_dec_sf!
    #     0: add eax, 1 (83 C0 01)
    #     3: dec ecx (49)
    #     4: jns -6 (79 FA) -> target 0
    #     6: add eax, 2 (83 C0 02)
    #     9: ret (C3)
    out = lift(b"\x83\xc0\x01\x49\x79\xfa\x83\xc0\x02\xc3")
    assert "c->eax += (uint32_t)(0x1u);" in out, out
    assert "flags_dec_sf(c, c->ecx, 4)" in out, out

    # 14. Flag before call stays ALL_FLAGS (sound for CRT asm helpers reading flags on entry)
    #     test eax, eax (85 C0); call 0x402000 (E8 F9 0F 00 00); add eax, 1 (83 C0 01); ret (C3)
    out = lift(b"\x85\xc0\xe8\xf9\x0f\x00\x00\x83\xc0\x01\xc3")
    assert "flags_logicz(c, c->eax & c->eax, 4);" in out, out

    # 15. sub esp, 0xd4; fld dword ptr [eax]; cmp eax, 0; je +5; add eax, 1; jmp +3; add eax, 2; ret
    #     x87 fld does NOT read EFLAGS -> cmp kills sub esp's flags -> sub esp becomes flag-free!
    #     81 EC D4 00 00 00 (sub esp, 0xd4)
    #     D9 00             (fld dword ptr [eax])
    #     83 F8 00          (cmp eax, 0)
    #     74 05             (je +5)
    #     83 C0 01          (add eax, 1)
    #     EB 03             (jmp +3)
    #     83 C0 02          (add eax, 2)
    #     C3                (ret)
    out = lift(b"\x81\xec\xd4\x00\x00\x00\xd9\x00\x83\xf8\x00\x74\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "c->esp -= (uint32_t)(0xD4u);" in out, out
    assert "flags_sub_zf(c, c->eax, 0x0u, 4);" in out, out

    # 16. test eax, ebx; jbe +5; add eax, 1; jmp +3; add eax, 2; ret -> flags_logic_cf_zf!
    #     85 D8 (test eax, ebx); 76 05 (jbe +5); 83 C0 01 (add eax, 1); EB 03 (jmp +3); 83 C0 02 (add eax, 2); C3 (ret)
    out = lift(b"\x85\xd8\x76\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_logic_cf_zf(c, c->eax & c->ebx, 4);" in out, out

    # 17. and eax, ebx; ja +5; add eax, 1; jmp +3; add eax, 2; ret -> flags_logic_cf_zf!
    out = lift(b"\x21\xd8\x77\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_logic_cf_zf(c, c->eax & c->ebx, 4)" in out, out

    # 18. Alias-free signature + local _dw8_m emission
    assert "void L_00401000(CPU * __restrict c)" in out, out
    assert "uint8_t * __restrict const _dw8_m = g_dw8_mem_base;" in out, out

    print("[OK] dw8_lift.py selftest: all 18 flag-liveness & alias-free soundness assertions passed!")


def main():
    if "--selftest" in sys.argv:
        selftest()
        return

    import pefile

    ap = argparse.ArgumentParser(description="Chunked x86-32 -> C lifter for DW8 Launch.exe")
    ap.add_argument("--pe", default=DEFAULT_PE, help="Path to Launch.exe")
    ap.add_argument("--funcs", default=DEFAULT_FUNCS, help="Path to Launch_funcs.txt")
    ap.add_argument("--out-dir", default=DEFAULT_OUT_DIR, help="Output directory for chunked .c files")
    ap.add_argument("--chunk-size", type=int, default=500, help="Functions per C chunk (default: 500)")
    ap.add_argument(
        "--rtti-seeds",
        default=os.path.join(REPO_ROOT, "analysis", "rtti_seeds.json"),
        help="Optional RTTI seeds JSON to include in catalog closure",
    )
    ap.add_argument(
        "--text-start",
        type=lambda x: int(x, 0),
        default=DEFAULT_TEXT_START,
        help="Start VA of .text (inclusive)",
    )
    ap.add_argument(
        "--text-end",
        type=lambda x: int(x, 0),
        default=DEFAULT_TEXT_END,
        help="End VA of .text (exclusive)",
    )
    args = ap.parse_args()

    pe = pefile.PE(args.pe, fast_load=True)
    image_base = pe.OPTIONAL_HEADER.ImageBase
    image_size = pe.OPTIONAL_HEADER.SizeOfImage
    lift32_cpu.IMAGE_BASE = image_base

    def read_va(va, n):
        return pe.get_data(va - image_base, n)

    reloc_vas = parse_relocs(pe, image_base)
    print(
        f"[*] PE: ImageBase={image_base:#x} SizeOfImage={image_size:#x} relocs={len(reloc_vas)}",
        file=sys.stderr,
    )

    all_bounds = load_bounds(args.funcs)
    targets = sorted(va for va in all_bounds if args.text_start <= va < args.text_end)
    skipped = sorted(va for va in all_bounds if not (args.text_start <= va < args.text_end))
    print(
        f"[*] Functions in {args.funcs}: total={len(all_bounds)}, "
        f".text=[{args.text_start:#x}..{args.text_end:#x})={len(targets)}, skipped={len(skipped)}",
        file=sys.stderr,
    )
    if skipped:
        print(
            f"[*] Skipped non-.text VAs: {', '.join(f'{va:#010x}' for va in skipped)}",
            file=sys.stderr,
        )

    os.makedirs(args.out_dir, exist_ok=True)
    for stale in glob.glob(os.path.join(args.out_dir, "dw8_chunk_*.c")):
        os.remove(stale)

    lifter = DW8Lifter(args.pe, image_base, image_size, read_va)
    lifter.reloc_vas = reloc_vas

    lifted_set = set()
    lifted_vas = []
    todo_counts = collections.Counter()
    total_todos = 0
    total_lines = 0
    chunk_files = []
    pending_targets = set()

    chunk_size = max(1, args.chunk_size)
    num_chunks = (len(targets) + chunk_size - 1) // chunk_size

    for chunk_idx in range(num_chunks):
        batch = targets[chunk_idx * chunk_size : (chunk_idx + 1) * chunk_size]
        parts = [
            "/* AUTO-GENERATED by tools/lift/dw8_lift.py - do not edit */",
            "#define DW8_USE_LOCAL_MEM 1",
            '#include "cpu.h"',
            '#include "cpu_fpu_ext.h"',
            '#include "dw8_lifted_decls.h"',
            "",
        ]
        for va in batch:
            size = all_bounds[va]
            if not size:
                continue
            code = read_va(va, size)
            body = lifter.lift_function(code, va)
            if "RECOMP_TODO" in body:
                for line in body.splitlines():
                    if "RECOMP_TODO(" in line:
                        total_todos += 1
                        todo_counts[line.strip()] += 1
            pending_targets |= scan_dispatch_targets(body, args.text_start, args.text_end)
            parts.append(body)
            parts.append("")
            lifted_vas.append(va)
            lifted_set.add(va)

        chunk_text = "\n".join(parts)
        total_lines += chunk_text.count("\n") + 1
        chunk_path = os.path.join(args.out_dir, f"dw8_chunk_{chunk_idx:03d}.c")
        with open(chunk_path, "w", encoding="utf-8", newline="\n") as f:
            f.write(chunk_text)
        chunk_files.append(chunk_path)

        if (chunk_idx + 1) % 10 == 0 or (chunk_idx + 1) == num_chunks:
            print(
                f"[+] emitted {chunk_idx + 1}/{num_chunks} chunks "
                f"({len(lifted_vas)}/{len(targets)} funcs)",
                file=sys.stderr,
            )

    # Fixed-point catalog closure: lift all missing literal dispatch targets + RTTI seeds + reloc code seeds
    rtti_seeds = load_rtti_seeds(args.rtti_seeds, args.text_start, args.text_end)
    reloc_seeds = load_reloc_code_seeds(pe, image_base, reloc_vas, args.text_start, args.text_end)
    pending_targets |= rtti_seeds
    pending_targets |= reloc_seeds
    pending_targets -= lifted_set
    closure_chunk_idx = num_chunks
    closure_round = 0
    while pending_targets and closure_round < 12:
        closure_round += 1
        round_vas = sorted(pending_targets)
        pending_targets = set()
        print(
            f"[*] Closure round {closure_round}: lifting {len(round_vas)} missing .text targets",
            file=sys.stderr,
        )
        for off in range(0, len(round_vas), chunk_size):
            batch = round_vas[off : off + chunk_size]
            parts = [
                f"/* AUTO-GENERATED closure round {closure_round} by tools/lift/dw8_lift.py */",
                "#define DW8_USE_LOCAL_MEM 1",
                '#include "cpu.h"',
                '#include "cpu_fpu_ext.h"',
                '#include "dw8_lifted_decls.h"',
                "",
            ]
            for va in batch:
                if va in lifted_set:
                    continue
                size = estimate_span(lifter.md, read_va, va, args.text_end)
                if not size:
                    continue
                code = read_va(va, size)
                body = lifter.lift_function(code, va)
                if "RECOMP_TODO" in body:
                    for line in body.splitlines():
                        if "RECOMP_TODO(" in line:
                            total_todos += 1
                            todo_counts[line.strip()] += 1
                for dst in scan_dispatch_targets(body, args.text_start, args.text_end):
                    if dst not in lifted_set:
                        pending_targets.add(dst)
                parts.append(body)
                parts.append("")
                lifted_vas.append(va)
                lifted_set.add(va)
            chunk_text = "\n".join(parts)
            total_lines += chunk_text.count("\n") + 1
            chunk_path = os.path.join(args.out_dir, f"dw8_chunk_{closure_chunk_idx:03d}.c")
            with open(chunk_path, "w", encoding="utf-8", newline="\n") as f:
                f.write(chunk_text)
            chunk_files.append(chunk_path)
            closure_chunk_idx += 1
        pending_targets -= lifted_set

    lifted_vas.sort()
    decls_path = write_lifted_decls(args.out_dir, lifted_vas)
    table_path = write_lifted_table(args.out_dir, lifted_vas)

    # Optimization B: Devirtualize all literal dispatch/dispatch_jmp calls to direct C calls
    direct_lifted, direct_crt, rem_literal, rem_indirect = devirtualize_chunks(
        chunk_files, lifted_set
    )

    total_flag_ops = lifter.stat_dead_flags + lifter.stat_minimal_flags + lifter.stat_full_flags
    print(
        f"[*] Done: {len(lifted_vas)} functions across {len(chunk_files)} chunks "
        f"({total_lines:,} lines, closure_rounds={closure_round}) + "
        f"{os.path.basename(decls_path)} + {os.path.basename(table_path)}",
        file=sys.stderr,
    )
    print(
        f"[*] Flag DCE stats (total={total_flag_ops:,}): "
        f"eliminated={lifter.stat_dead_flags:,} "
        f"(dead_cmp_test={lifter.stat_dead_cmp_test:,}, zero_xor={lifter.stat_zero_xor:,}), "
        f"minimal_no_pf={lifter.stat_minimal_flags:,} (logic_cf_zf={lifter.stat_logic_cf_zf:,}), "
        f"full_flags={lifter.stat_full_flags:,}",
        file=sys.stderr,
    )
    print(
        f"[*] Direct call stats: "
        f"devirtualized_lifted={direct_lifted:,}, "
        f"devirtualized_crt={direct_crt:,}, "
        f"remaining_literal={rem_literal:,}, "
        f"remaining_indirect={rem_indirect:,}",
        file=sys.stderr,
    )
    print(f"[*] Remaining RECOMP_TODO count: {total_todos}", file=sys.stderr)
    if total_todos:
        for line, cnt in todo_counts.most_common(20):
            print(f"    {cnt:4d}x  {line}", file=sys.stderr)


if __name__ == "__main__":
    main()
