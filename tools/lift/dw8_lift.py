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
    .bind is a pure-data section (Koei bind table): its VAs are reported as
    pure data and excluded from the lift closure explicitly, so they can never
    enter pending_targets even if --text-end is widened past them.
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
DEFAULT_XREFS = str(REPO_ROOT / "analysis" / "dw8_xref_report.txt")
DEFAULT_TEXT_START = 0x00401000
DEFAULT_TEXT_END = 0x009D3000
# .bind: pure-data section (Koei bind table) at VA 0xD88000, 0x24000 bytes (144 KiB),
# verified against Launch.exe PE header.
DEFAULT_BIND_VA = 0x00D88000
DEFAULT_BIND_SIZE = 0x24000

LIFT_DIR = Path(__file__).resolve().parent
if str(LIFT_DIR) not in sys.path:
    sys.path.insert(0, str(LIFT_DIR))

from dw8_ir import parse_pgo_weights, parse_xref_report
from dw8_opt_pass import (
    apply_tbaa_domains,
    cluster_call_graph,
    emit_switch_lowering,
    find_ucomiss_fusions,
    rewrite_indirect_inline_caches,
    solve_interproc_eflags_scc,
)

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
    "jmp", "loop", "ret", "retn", "retf",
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
    "fnsave", "fsave", "frstor",
))

SSE_FLAG_WRITERS = frozenset(("ucomiss", "comiss", "ucomisd", "comisd"))
FPU_FLAG_WRITERS = frozenset(("fcomi", "fucomi", "fcomip", "fucomip", "fcompi", "fucompi"))

# Native C overrides for MSVC asm CRT memcpy/memmove/memset (which have inline .text jump tables)
CRT_DIRECT_OVERRIDES = {
    0x005B1DD0: "dw8_crt_native_memcpy",   # memcpy
    0x005B3A90: "dw8_crt_native_memmove",  # memmove
    0x005B3910: "dw8_crt_native_memset",   # memset
}

# C wrapper hooks applied at direct call sites without suppressing lifting of the original VA
DIRECT_CALL_WRAPPERS = {
    0x009C1380: "dw8_key_config_format_override",  # Key Config row label formatter
    0x00515A60: "dw8_ktgl_cam_persp_wrapper",      # 16:10 Vert+ perspective camera builder (M2.5 / D-14)
}

TERMINATORS_NO_FALLTHROUGH = frozenset((
    "ret", "retn", "retf", "iret", "iretd", "hlt", "int", "int3", "ud2",
))

_RESIDUAL_CPU_FLAG_RE = re.compile(r"\bc->(?:cf|zf|sf|of|pf|af)\b")

_X87_TRANSPARENT_FPU_OPS = frozenset((
    "fnstcw", "fstcw", "fldcw", "fwait", "wait", "fnclex", "fclex", "fnop",
))

_X87_CONST_MAP = {
    "fldz":   "0.0",
    "fld1":   "1.0",
    "fldpi":  "3.14159265358979323846264338327950288",
    "fldl2e": "1.44269504088896340735992468100189214",
    "fldl2t": "3.32192809488736234787031942948939018",
    "fldlg2": "0.301029995663981195213738894724493027",
    "fldln2": "0.693147180559945309417232121458176568",
}


class _X87BBState:
    """Single-basic-block FEX FixedSizeStack TopOffset x87 rotation eliminator (M-05).

    Tracks compile-time `top_offset` (0..7) relative to block-entry `_fpu_t0 = c->fpu_top`,
    keeping ST(i) values in C local `double _fpu_s0.._fpu_s7` and flushing dirty physical
    slots + `c->fpu_top`/`c->fpu_sw` TOP bits once at block/barrier exit.
    """

    def __init__(self, stats=None):
        self.stats = stats
        self.used_t0 = False
        self.used_slots = set()
        self.reset()

    def reset(self):
        self.active = False
        self.top_offset = 0
        self.loaded = [False] * 8
        self.dirty = [False] * 8
        self.pending = []
        self.rotations = 0

    def slot(self, rel_idx: int) -> int:
        return (self.top_offset + rel_idx) & 7

    def open_if_needed(self):
        if not self.active:
            self.active = True
            self.used_t0 = True
            self.top_offset = 0
            self.loaded = [False] * 8
            self.dirty = [False] * 8
            self.rotations = 0
            self.pending.append("_fpu_t0 = c->fpu_top;")
            if self.stats is not None:
                self.stats["x87_spans"] += 1

    def emit(self, line: str):
        self.pending.append(line)

    def _idx_c(self, k: int) -> str:
        return "_fpu_t0" if k == 0 else f"((_fpu_t0 + {k}) & 7)"

    def read_st(self, rel_idx: int) -> str:
        k = self.slot(rel_idx)
        self.used_slots.add(k)
        if not self.loaded[k]:
            self.pending.append(f"_fpu_s{k} = c->st[{self._idx_c(k)}];")
            self.loaded[k] = True
        return f"_fpu_s{k}"

    def write_st(self, rel_idx: int, expr: str):
        k = self.slot(rel_idx)
        self.used_slots.add(k)
        self.pending.append(f"_fpu_s{k} = {expr};")
        self.loaded[k] = True
        self.dirty[k] = True

    def mark_dirty(self, rel_idx: int):
        k = self.slot(rel_idx)
        self.used_slots.add(k)
        self.loaded[k] = True
        self.dirty[k] = True

    def push_expr(self, expr: str):
        new_k = (self.top_offset - 1) & 7
        self.used_slots.add(new_k)
        self.pending.append(f"_fpu_s{new_k} = {expr};")
        self.top_offset = new_k
        self.loaded[new_k] = True
        self.dirty[new_k] = True
        self.rotations += 1

    def push_from_var(self, var_expr: str):
        new_k = (self.top_offset - 1) & 7
        self.used_slots.add(new_k)
        self.pending.append(f"{{ double _fv = {var_expr}; _fpu_s{new_k} = _fv; }}")
        self.top_offset = new_k
        self.loaded[new_k] = True
        self.dirty[new_k] = True
        self.rotations += 1

    def pop_one(self):
        self.top_offset = (self.top_offset + 1) & 7
        self.rotations += 1

    def take_pending(self):
        out = self.pending
        self.pending = []
        return out

    def flush_lines(self):
        if not self.active:
            return []
        fl = list(self.pending)
        self.pending = []
        for k in range(8):
            if self.dirty[k]:
                fl.append(f"c->st[{self._idx_c(k)}] = _fpu_s{k};")
        if self.top_offset != 0:
            fl.append(f"c->fpu_top = (_fpu_t0 + {self.top_offset}) & 7;")
            fl.append("c->fpu_sw = (c->fpu_sw & ~0x3800u) | (((uint32_t)c->fpu_top & 7u) << 11);")
            if self.stats is not None and self.rotations > 1:
                self.stats["x87_rotations_eliminated"] += (self.rotations - 1)
        else:
            if self.stats is not None and self.rotations > 0:
                self.stats["x87_rotations_eliminated"] += self.rotations
        self.reset()
        return fl


class DW8Lifter(Lifter):
    """Lifter subclass covering every remaining opcode in Launch.exe (.text)
    with sound CFG backward EFLAGS liveness DCE."""

    def __init__(
        self,
        pe_path,
        image_base,
        image_size,
        read_va=None,
        enable_peephole=True,
        enable_tbaa=True,
        enable_x87_opt=True,
        enable_switch=True,
        x87_strict=False,
    ):
        super().__init__(pe_path, image_size, read_va)
        self.image_lo = image_base
        self.image_hi = image_base + image_size
        self.enable_peephole = enable_peephole
        self.enable_tbaa = enable_tbaa
        self.enable_x87_opt = enable_x87_opt
        self.enable_switch = enable_switch
        self.x87_strict = x87_strict
        # Optimization telemetry
        self.stat_dead_flags = 0
        self.stat_minimal_flags = 0
        self.stat_full_flags = 0
        self.stat_dead_cmp_test = 0
        self.stat_zero_xor = 0
        self.stat_logic_cf_zf = 0
        self.opt_stats = collections.Counter()

    def _cond(self, m):
        return {
            "je": "_fl.zf", "jz": "_fl.zf", "jne": "!_fl.zf", "jnz": "!_fl.zf",
            "jbe": "(_fl.cf || _fl.zf)", "jna": "(_fl.cf || _fl.zf)",
            "ja": "(!_fl.cf && !_fl.zf)", "jnbe": "(!_fl.cf && !_fl.zf)",
            "jb": "_fl.cf", "jc": "_fl.cf", "jnae": "_fl.cf",
            "jae": "!_fl.cf", "jnb": "!_fl.cf", "jnc": "!_fl.cf",
            "jl": "(_fl.sf != _fl.of)", "jnge": "(_fl.sf != _fl.of)",
            "jge": "(_fl.sf == _fl.of)", "jnl": "(_fl.sf == _fl.of)",
            "jle": "(_fl.zf || (_fl.sf != _fl.of))", "jng": "(_fl.zf || (_fl.sf != _fl.of))",
            "jg": "(!_fl.zf && (_fl.sf == _fl.of))", "jnle": "(!_fl.zf && (_fl.sf == _fl.of))",
            "js": "_fl.sf", "jns": "!_fl.sf", "jo": "_fl.of", "jno": "!_fl.of",
            "jp": "_fl.pf", "jpe": "_fl.pf", "jnp": "!_fl.pf", "jpo": "!_fl.pf",
            "jecxz": "(c->ecx == 0)", "jcxz": "(R16(c->ecx) == 0)",
        }.get(m)

    def resolve_jumptable(self, table_va):
        targets = []
        if not self.read_va:
            return targets
        for i in range(1024):
            try:
                raw = self.read_va(table_va + 4 * i, 4)
            except Exception:
                break
            if len(raw) < 4:
                break
            t = int.from_bytes(raw, "little")
            if self.in_code(t):
                targets.append(t)
            else:
                break
        return targets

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
        d = ops[0]
        s = ops[1] if len(ops) > 1 else None

        if m == "haddps":
            return [f"sse_haddps(&c->xmm[{self._xi(d)}], {self._xm(insn, s)});"]
        if m == "movlhps":
            return [f"sse_movlhps(&c->xmm[{self._xi(d)}], c->xmm[{self._xi(s)}]);"]
        if m == "pmaxsw":
            return [f"sse_pmaxsw(&c->xmm[{self._xi(d)}], {self._xm(insn, s)});"]

        # ---- Native 128-bit SIMD vectorization for packed SSE / SSE2 ops ----
        if m in ("addps", "subps", "mulps", "divps", "addpd", "subpd", "mulpd", "divpd"):
            xd = self._xi(d)
            vfield = "v2f64" if m.endswith("pd") else "v4f32"
            cop = {"add": "+", "sub": "-", "mul": "*", "div": "/"}[m[:-2]]
            return [f"c->xmm[{xd}].{vfield} {cop}= ({self._xm(insn, s)}).{vfield};"]

        if m in ("minps", "maxps", "minpd", "maxpd"):
            xd = self._xi(d)
            return [f"c->xmm[{xd}] = sse_vec_{m}(c->xmm[{xd}], {self._xm(insn, s)});"]

        if m in lift32_cpu.SSE_BITWISE:
            xd = self._xi(d)
            op = lift32_cpu.SSE_BITWISE[m]
            if op == "^" and self._is_xmm(d) and self._is_xmm(s) and xd == self._xi(s):
                return [f"c->xmm[{xd}].v4u32 = (dw8_v4u32){{0u, 0u, 0u, 0u}};"]
            src = self._xm(insn, s)
            if op == "andn":
                return [f"{{ XMM _s = {src}; c->xmm[{xd}].v4u32 = (~c->xmm[{xd}].v4u32) & _s.v4u32; }}"]
            return [f"c->xmm[{xd}].v4u32 {op}= ({src}).v4u32;"]

        if m in ("shufps", "shufpd", "pshufd"):
            xd = self._xi(d)
            imm = (ops[2].imm & 0xFF) if len(ops) > 2 else 0
            src = self._xm(insn, s)
            if m == "shufps":
                return [f"DW8_SHUFFLE_PS(c->xmm[{xd}], {src}, {imm & 3}, {(imm >> 2) & 3}, {(imm >> 4) & 3}, {(imm >> 6) & 3});"]
            if m == "pshufd":
                return [f"DW8_PSHUFD(c->xmm[{xd}], {src}, {imm & 3}, {(imm >> 2) & 3}, {(imm >> 4) & 3}, {(imm >> 6) & 3});"]
            return [f"DW8_SHUFFLE_PD(c->xmm[{xd}], {src}, {imm & 1}, {(imm >> 1) & 1});"]

        if m in ("unpcklps", "unpckhps", "unpcklpd", "unpckhpd"):
            xd = self._xi(d)
            macro = {
                "unpcklps": "DW8_UNPCKLPS",
                "unpckhps": "DW8_UNPCKHPS",
                "unpcklpd": "DW8_UNPCKLPD",
                "unpckhpd": "DW8_UNPCKHPD",
            }[m]
            return [f"{macro}(c->xmm[{xd}], {self._xm(insn, s)});"]

        if m in lift32_cpu.SSE_PINT:
            xd = self._xi(d)
            cop, bits, _n = lift32_cpu.SSE_PINT[m]
            vfield = {8: "v16u8", 16: "v8u16", 32: "v4u32", 64: "v2u64"}[bits]
            return [f"c->xmm[{xd}].{vfield} {cop}= ({self._xm(insn, s)}).{vfield};"]

        if m == "pmullw":
            xd = self._xi(d)
            return [f"c->xmm[{xd}].v8u16 *= ({self._xm(insn, s)}).v8u16;"]

        if m in lift32_cpu.SSE_PCMP:
            xd = self._xi(d)
            cop, bits, sgn = lift32_cpu.SSE_PCMP[m]
            ufield = {8: "v16u8", 16: "v8u16", 32: "v4u32"}[bits]
            cfield = ufield if sgn == "u" else {8: "v16i8", 16: "v8i16", 32: "v4i32"}[bits]
            return [f"{{ XMM _s = {self._xm(insn, s)}; c->xmm[{xd}].{ufield} = (dw8_{ufield})(c->xmm[{xd}].{cfield} {cop} _s.{cfield}); }}"]

        mm = lift32_cpu.SSE_CMP_RE.match(m)
        if mm and mm.group(2) in ("ps", "pd"):
            xd = self._xi(d)
            pred, wide = mm.group(1), (mm.group(2) == "pd")
            ffield, ufield, utype = ("v2f64", "v2u64", "dw8_v2u64") if wide else ("v4f32", "v4u32", "dw8_v4u32")
            pred_expr = {
                "eq":    f"({utype})(_d == _s)",
                "lt":    f"({utype})(_d < _s)",
                "le":    f"({utype})(_d <= _s)",
                "unord": f"(({utype})(_d != _d) | ({utype})(_s != _s))",
                "neq":   f"(~({utype})(_d == _s))",
                "nlt":   f"(~({utype})(_d < _s))",
                "nle":   f"(~({utype})(_d <= _s))",
                "ord":   f"(~(({utype})(_d != _d) | ({utype})(_s != _s)))",
            }[pred]
            return [f"{{ dw8_{ffield} _d = c->xmm[{xd}].{ffield}, _s = ({self._xm(insn, s)}).{ffield}; c->xmm[{xd}].{ufield} = {pred_expr}; }}"]

        if m in ("ucomiss", "comiss", "ucomisd", "comisd"):
            rd_ = self._sd if m.endswith("sd") else self._ss
            return [f"sse_compare(&_fl, {rd_(insn, d)}, {rd_(insn, s)});"]

        return super().sse(insn)

    def fpu(self, insn):
        m = insn.mnemonic
        if m == "fxam":
            return ["op_fxam(c);"]
        if self.x87_strict:
            ops = insn.operands
            memop = ops[0] if ops and ops[0].type == X86_OP_MEM else None
            if m == "fld":
                if memop:
                    if memop.size == 10:
                        return [f"fpush_strict(c, _dw8_rdf80_ext(_dw8_m, {self.addr_expr(insn, memop)}));"]
                    return [f"fpush_strict(c, (dw8_fpu_ext_t)({self._fmem(insn, memop, 'f')}));"]
                return [f"fpush_strict(c, dw8_x87_get_ext(c, {self._st_idx(ops[0])}));"]
            if m == "fild" and memop:
                return [f"fpush_strict(c, (dw8_fpu_ext_t)({self._fmem(insn, memop, 'i')}));"]
            if m == "fldz":
                return ["fpush_strict(c, (dw8_fpu_ext_t)0.0);"]
            if m == "fld1":
                return ["fpush_strict(c, (dw8_fpu_ext_t)1.0);"]
            if m in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr",
                     "faddp", "fsubp", "fsubrp", "fmulp", "fdivp", "fdivrp"):
                pops = m.endswith("p")
                base = m[:-1] if pops else m
                rev = base in ("fsubr", "fdivr")
                core = base[:-1] if rev else base
                opc = {"fadd": "+", "fsub": "-", "fmul": "*", "fdiv": "/"}[core]
                if memop:
                    src = (f"_dw8_rdf80_ext(_dw8_m, {self.addr_expr(insn, memop)})"
                           if memop.size == 10 else f"(dw8_fpu_ext_t)({self._fmem(insn, memop, 'f')})")
                    dst = "dw8_x87_get_ext(c, 0)"
                    lhs, rhs = (src, dst) if rev else (dst, src)
                    return [f"dw8_x87_set_ext(c, 0, fpu_binop_strict(c, {lhs}, {rhs}, '{opc}'));"]
                if len(ops) == 2:
                    a, b = self._st_idx(ops[0]), self._st_idx(ops[1])
                elif pops:
                    a, b = (self._st_idx(ops[0]) if ops else 1), 0
                else:
                    a, b = 0, (self._st_idx(ops[0]) if ops else 1)
                dst = f"dw8_x87_get_ext(c, {a})"
                src = f"dw8_x87_get_ext(c, {b})"
                lhs, rhs = (src, dst) if rev else (dst, src)
                stmt = f"dw8_x87_set_ext(c, {a}, fpu_binop_strict(c, {lhs}, {rhs}, '{opc}'));"
                return [stmt + (" fpop_strict(c);" if pops else "")]
            if m == "fsqrt":
                return ["dw8_x87_set_ext(c, 0, fpu_sqrt_strict(c, dw8_x87_get_ext(c, 0)));"]
            if m in ("fst", "fstp"):
                pop = "; fpop_strict(c);" if m == "fstp" else ";"
                if memop:
                    sz = memop.size
                    a = self.addr_expr(insn, memop)
                    st = "wrf32" if sz == 4 else ("wrf80" if sz == 10 else "wrf64")
                    return [f"{st}({a}, (double)dw8_x87_get_ext(c, 0)){pop}"]
                return [f"dw8_x87_set_ext(c, {self._st_idx(ops[0])}, dw8_x87_get_ext(c, 0)){pop}"]
        if m.startswith("fcmov"):
            ops = insn.operands
            cond = {
                "b": "_fl.cf", "e": "_fl.zf", "be": "(_fl.cf || _fl.zf)",
                "u": "_fl.pf", "nb": "!_fl.cf", "ne": "!_fl.zf",
                "nbe": "(!_fl.cf && !_fl.zf)", "nu": "!_fl.pf",
            }.get(m[5:])
            if cond:
                return [f"if ({cond}) *fst(c, 0) = *fst(c, {self._st_idx(ops[-1])});"]
        if m in ("fcomi", "fucomi", "fcomip", "fucomip", "fcompi", "fucompi"):
            ops = insn.operands
            src = f"*fst(c, {self._st_idx(ops[-1])})" if ops else "*fst(c, 1)"
            out = [f"fcompare_eflags(&_fl, *fst(c, 0), {src});"]
            if m not in ("fcomi", "fucomi"):
                out.append("fpop(c);")
            return out
        return super().fpu(insn)

    def _try_emit_x87_opt(self, insn, x87_st: _X87BBState):
        """Emit fast-path x87 instruction against compile-time TopOffset state `x87_st`,
        or return None if `insn` requires flushing `x87_st` to `struct CPU` first."""
        m = insn.mnemonic
        ops = insn.operands
        memop = ops[0] if ops and ops[0].type == X86_OP_MEM else None

        if m in ("fxam", "fnsave", "fsave", "frstor", "fbld", "fbstp",
                 "fldenv", "fnstenv", "fnstsw", "fstsw", "fninit", "finit"):
            return None
        if memop is not None and memop.size in (28, 94, 108):
            return None

        if m == "fld":
            if memop:
                if memop.size not in (4, 8, 10):
                    return None
                val = self._fmem(insn, memop, "f")
                x87_st.open_if_needed()
                x87_st.push_expr(val)
                return x87_st.take_pending()
            x87_st.open_if_needed()
            si = x87_st.read_st(self._st_idx(ops[0]))
            x87_st.push_from_var(si)
            return x87_st.take_pending()

        if m == "fild":
            if memop is None or memop.size not in (2, 4, 8):
                return None
            val = self._fmem(insn, memop, "i")
            x87_st.open_if_needed()
            x87_st.push_expr(val)
            return x87_st.take_pending()

        if m in _X87_CONST_MAP:
            x87_st.open_if_needed()
            x87_st.push_expr(_X87_CONST_MAP[m])
            return x87_st.take_pending()

        if m in ("fst", "fstp"):
            pops = (m == "fstp")
            if memop:
                if memop.size not in (4, 8, 10):
                    return None
                a = self.addr_expr(insn, memop)
                st_fn = "wrf32" if memop.size == 4 else ("wrf80" if memop.size == 10 else "wrf64")
                x87_st.open_if_needed()
                s0 = x87_st.read_st(0)
                x87_st.emit(f"{st_fn}({a}, {s0});")
                if pops:
                    x87_st.pop_one()
                return x87_st.take_pending()
            i = self._st_idx(ops[0])
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            if i != 0:
                x87_st.write_st(i, s0)
            if pops:
                x87_st.pop_one()
            return x87_st.take_pending()

        if m in ("fist", "fistp"):
            if memop is None or memop.size not in (2, 4, 8):
                return None
            pops = (m == "fistp")
            a = self.addr_expr(insn, memop)
            st_fn = {2: "wri16_c", 4: "wri32_c", 8: "wri64_c"}[memop.size]
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            x87_st.emit(f"{st_fn}(c, {a}, {s0});")
            if pops:
                x87_st.pop_one()
            return x87_st.take_pending()

        if m == "fisttp":
            if memop is None or memop.size not in (2, 4, 8):
                return None
            a = self.addr_expr(insn, memop)
            st_fn = {2: "wri16_trunc", 4: "wri32_trunc", 8: "wri64_trunc"}[memop.size]
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            x87_st.emit(f"{st_fn}({a}, {s0});")
            x87_st.pop_one()
            return x87_st.take_pending()

        if m.startswith("fcmov"):
            cond = {
                "b": "_fl.cf", "e": "_fl.zf", "be": "(_fl.cf || _fl.zf)",
                "u": "_fl.pf", "nb": "!_fl.cf", "ne": "!_fl.zf",
                "nbe": "(!_fl.cf && !_fl.zf)", "nu": "!_fl.pf",
            }.get(m[5:])
            if not cond:
                return None
            i = self._st_idx(ops[-1])
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            si = x87_st.read_st(i)
            x87_st.emit(f"if ({cond}) {s0} = {si};")
            x87_st.mark_dirty(0)
            return x87_st.take_pending()

        if m in ("fchs", "fabs", "fsqrt", "fsin", "fcos", "frndint", "f2xm1"):
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            expr = {
                "fchs": f"-({s0})",
                "fabs": f"fabs({s0})",
                "fsqrt": f"fpu_sqrt(c, {s0})",
                "fsin": f"sin({s0})",
                "fcos": f"cos({s0})",
                "frndint": f"fpu_rndint(c, {s0})",
                "f2xm1": f"(pow(2.0, {s0}) - 1.0)",
            }[m]
            x87_st.write_st(0, expr)
            return x87_st.take_pending()

        if m == "fscale":
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            s1 = x87_st.read_st(1)
            x87_st.write_st(0, f"ldexp({s0}, (int)({s1}))")
            return x87_st.take_pending()

        if m in ("fprem", "fprem1"):
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            s1 = x87_st.read_st(1)
            fn = "fmod" if m == "fprem" else "remainder"
            x87_st.write_st(0, f"{fn}({s0}, {s1})")
            x87_st.emit("c->fpu_sw &= ~0x0400u;")
            return x87_st.take_pending()

        if m == "fptan":
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            x87_st.write_st(0, f"tan({s0})")
            x87_st.push_expr("1.0")
            return x87_st.take_pending()

        if m == "fpatan":
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            s1 = x87_st.read_st(1)
            x87_st.write_st(1, f"atan2({s1}, {s0})")
            x87_st.pop_one()
            return x87_st.take_pending()

        if m == "fsincos":
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            k0 = x87_st.slot(0)
            new_k = (x87_st.top_offset - 1) & 7
            x87_st.used_slots.add(new_k)
            x87_st.emit(f"{{ double _fs = sin({s0}), _fc = cos({s0}); _fpu_s{k0} = _fs; _fpu_s{new_k} = _fc; }}")
            x87_st.mark_dirty(0)
            x87_st.top_offset = new_k
            x87_st.loaded[new_k] = True
            x87_st.dirty[new_k] = True
            x87_st.rotations += 1
            return x87_st.take_pending()

        if m in ("fyl2x", "fyl2xp1"):
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            s1 = x87_st.read_st(1)
            k1 = x87_st.slot(1)
            rhs = "log2(_fx)" if m == "fyl2x" else "log2(_fx + 1.0)"
            x87_st.emit(f"{{ double _fx = {s0}, _fy = {s1}; _fpu_s{k1} = _fy * {rhs}; }}")
            x87_st.mark_dirty(1)
            x87_st.pop_one()
            return x87_st.take_pending()

        if m == "fxtract":
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            k0 = x87_st.slot(0)
            new_k = (x87_st.top_offset - 1) & 7
            x87_st.used_slots.add(new_k)
            x87_st.emit(f"{{ int _fe = 0; double _fm = frexp({s0}, &_fe); _fpu_s{k0} = (double)(_fe - 1); _fpu_s{new_k} = _fm * 2.0; }}")
            x87_st.mark_dirty(0)
            x87_st.top_offset = new_k
            x87_st.loaded[new_k] = True
            x87_st.dirty[new_k] = True
            x87_st.rotations += 1
            return x87_st.take_pending()

        if m == "ftst":
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            x87_st.emit(f"fcompare_strict(c, {s0}, 0.0);")
            return x87_st.take_pending()

        if m == "fxch":
            i = self._st_idx(ops[-1]) if ops else 1
            x87_st.open_if_needed()
            if i == 0:
                x87_st.emit("/* fxch st(0) */")
            else:
                s0 = x87_st.read_st(0)
                si = x87_st.read_st(i)
                x87_st.emit(f"{{ double _ft = {s0}; {s0} = {si}; {si} = _ft; }}")
                x87_st.mark_dirty(0)
                x87_st.mark_dirty(i)
            return x87_st.take_pending()

        if m in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr",
                 "faddp", "fsubp", "fsubrp", "fmulp", "fdivp", "fdivrp"):
            pops = m.endswith("p")
            base = m[:-1] if pops else m
            rev = base in ("fsubr", "fdivr")
            core = base[:-1] if rev else base
            opc = {"fadd": "+", "fsub": "-", "fmul": "*", "fdiv": "/"}[core]
            if memop:
                if memop.size not in (4, 8, 10):
                    return None
                src = self._fmem(insn, memop, "f")
                x87_st.open_if_needed()
                s0 = x87_st.read_st(0)
                lhs, rhs = (src, s0) if rev else (s0, src)
                x87_st.write_st(0, f"fpu_binop(c, {lhs}, {rhs}, '{opc}')")
                return x87_st.take_pending()
            if len(ops) == 2:
                a, b = self._st_idx(ops[0]), self._st_idx(ops[1])
            elif pops:
                a, b = (self._st_idx(ops[0]) if ops else 1), 0
            else:
                a, b = 0, (self._st_idx(ops[0]) if ops else 1)
            x87_st.open_if_needed()
            sa = x87_st.read_st(a)
            sb = x87_st.read_st(b)
            lhs, rhs = (sb, sa) if rev else (sa, sb)
            x87_st.write_st(a, f"fpu_binop(c, {lhs}, {rhs}, '{opc}')")
            if pops:
                x87_st.pop_one()
            return x87_st.take_pending()

        if m in ("fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr"):
            if memop is None or memop.size not in (2, 4, 8):
                return None
            src = self._fmem(insn, memop, "i")
            core = "f" + m[2:]
            rev = core in ("fsubr", "fdivr")
            base = core[:-1] if rev else core
            opc = {"fadd": "+", "fsub": "-", "fmul": "*", "fdiv": "/"}[base]
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            lhs, rhs = (src, s0) if rev else (s0, src)
            x87_st.write_st(0, f"fpu_binop(c, {lhs}, {rhs}, '{opc}')")
            return x87_st.take_pending()

        if m in ("ficom", "ficomp"):
            if memop is None or memop.size not in (2, 4, 8):
                return None
            src = self._fmem(insn, memop, "i")
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            x87_st.emit(f"fcompare(c, {s0}, {src});")
            if m == "ficomp":
                x87_st.pop_one()
            return x87_st.take_pending()

        if m in ("fcom", "fcomp", "fcompp", "fucom", "fucomp", "fucompp"):
            if memop:
                if memop.size not in (4, 8, 10):
                    return None
                src = self._fmem(insn, memop, "f")
                x87_st.open_if_needed()
                s0 = x87_st.read_st(0)
            else:
                x87_st.open_if_needed()
                s0 = x87_st.read_st(0)
                src = x87_st.read_st(self._st_idx(ops[0])) if ops else x87_st.read_st(1)
            cmpfn = "fcompare_strict" if m in ("fcom", "fcomp", "fcompp") else "fcompare"
            x87_st.emit(f"{cmpfn}(c, {s0}, {src});")
            if m in ("fcomp", "fucomp"):
                x87_st.pop_one()
            elif m in ("fcompp", "fucompp"):
                x87_st.pop_one()
                x87_st.pop_one()
            return x87_st.take_pending()

        if m in ("fcomi", "fucomi", "fcomip", "fucomip", "fcompi", "fucompi"):
            x87_st.open_if_needed()
            s0 = x87_st.read_st(0)
            src = x87_st.read_st(self._st_idx(ops[-1])) if ops else x87_st.read_st(1)
            x87_st.emit(f"fcompare_eflags(&_fl, {s0}, {src});")
            if m not in ("fcomi", "fucomi"):
                x87_st.pop_one()
            return x87_st.take_pending()

        return None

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

        # Direct call: get-PC idiom pushes EIP without transferring; inter-procedural
        # summaries refine known direct calls & IAT thunks when available.
        if m == "call":
            if ops and ops[0].type == X86_OP_IMM:
                tgt = ops[0].imm & 0xFFFFFFFF
                if tgt == insn.address + insn.size:
                    return (0, 0)
                if tgt in CRT_DIRECT_OVERRIDES:
                    return (0, 0)
                if tgt in DIRECT_CALL_WRAPPERS:
                    return (ALL_FLAGS, 0)
                callee_map = getattr(self, "interproc_entry_live_in", None)
                kill_map = getattr(self, "interproc_must_kill", None)
                if callee_map is not None and tgt in callee_map:
                    km = kill_map[tgt] if (kill_map is not None and tgt in kill_map) else 0
                    return (callee_map[tgt], km)
            elif (
                ops
                and ops[0].type == X86_OP_MEM
                and ops[0].mem.base == 0
                and ops[0].mem.index == 0
                and self.seg_name(ops[0]) != "fs"
            ):
                iat_vas = getattr(self, "iat_slot_vas", None)
                if iat_vas and (ops[0].mem.disp & 0xFFFFFFFF) in iat_vas:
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

    def _analyze_flags(self, insns, labels, ret_live_out=ALL_FLAGS):
        """Run sound CFG backward liveness analysis over arithmetic EFLAGS.

        Returns `(live_after, entry_live_in)` where `live_after[i]` is the bitmask
        of flags that may be read after instruction `i`, and `entry_live_in` is the
        bitmask of flags read on entry to this function before being overwritten.
        """
        n = len(insns)
        if n == 0:
            return ([], 0)

        callee_map = getattr(self, "interproc_entry_live_in", None)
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
        exit_mask_b = [0] * num_b

        def ext_target_live(tva):
            if tva in CRT_DIRECT_OVERRIDES:
                return 0
            if tva in DIRECT_CALL_WRAPPERS:
                return ALL_FLAGS
            if callee_map is not None and tva in callee_map:
                return callee_map[tva]
            return ALL_FLAGS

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

            if m in ("ret", "retn", "retf"):
                exit_mask_b[b] |= ret_live_out
            elif m in TERMINATORS_NO_FALLTHROUGH:
                exit_mask_b[b] |= ALL_FLAGS
            elif m == "jmp":
                ops = last_ins.operands
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM:
                    tva = t.imm & 0xFFFFFFFF
                    if tva in addr_to_idx:
                        succs[b].append(idx_to_block[addr_to_idx[tva]])
                    else:
                        exit_mask_b[b] |= ext_target_live(tva)
                elif last_ins.address in self.jumptables:
                    for tv in sorted(set(self.jumptables[last_ins.address])):
                        if tv in addr_to_idx:
                            succs[b].append(idx_to_block[addr_to_idx[tv]])
                    # Fallback dispatch_jmp(c, _jt) conservatively keeps ALL_FLAGS
                    exit_mask_b[b] |= ALL_FLAGS
                else:
                    exit_mask_b[b] |= ALL_FLAGS
            elif (m.startswith("j") and self._cond(m) is not None) or m in (
                "loop", "loope", "loopz", "loopne", "loopnz"
            ):
                if e < n:
                    succs[b].append(idx_to_block[e])
                else:
                    nxt = last_ins.address + last_ins.size
                    exit_mask_b[b] |= ext_target_live(nxt)
                ops = last_ins.operands
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM:
                    tva = t.imm & 0xFFFFFFFF
                    if tva in addr_to_idx:
                        succs[b].append(idx_to_block[addr_to_idx[tva]])
                    else:
                        exit_mask_b[b] |= ext_target_live(tva)
                else:
                    exit_mask_b[b] |= ALL_FLAGS
            else:
                if e < n:
                    succs[b].append(idx_to_block[e])
                else:
                    nxt = last_ins.address + last_ins.size
                    exit_mask_b[b] |= ext_target_live(nxt)

        # Monotone fixed-point backward dataflow over 6-bit flag masks
        live_in = [0] * num_b
        live_out = [0] * num_b
        changed = True
        while changed:
            changed = False
            for b in range(num_b - 1, -1, -1):
                lo = exit_mask_b[b]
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

        return (live_after, live_in[0])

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
                return [f"flags_sub_zf(&_fl, {a}, {b}, {sz});"]
            if (needed & ~(F_CF | F_ZF)) == 0:
                self.stat_minimal_flags += 1
                return [f"flags_sub_cf_zf(&_fl, {a}, {b}, {sz});"]
            if (needed & (F_PF | F_AF)) == 0:
                self.stat_minimal_flags += 1
                return [f"flags_sub_no_pf(&_fl, {a}, {b}, {sz});"]
            self.stat_full_flags += 1
            return [f"flags_sub(&_fl, {a}, {b}, {sz});"]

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
                return [f"flags_logic_zf(&_fl, {a} & {b}, {sz});"]
            if (needed & ~(F_CF | F_ZF)) == 0:
                self.stat_minimal_flags += 1
                self.stat_logic_cf_zf += 1
                return [f"flags_logic_cf_zf(&_fl, {a} & {b}, {sz});"]
            if (needed & F_PF) == 0:
                self.stat_minimal_flags += 1
                return [f"flags_logic_zsf(&_fl, {a} & {b}, {sz});"]
            self.stat_full_flags += 1
            return [f"flags_logicz(&_fl, {a} & {b}, {sz});"]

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
                    (lambda _a: f"{helper}(&_fl, 0u, {sz})")
                    if is_same_reg_xor
                    else (lambda a: f"{helper}(&_fl, {a} {cop} {b}, {sz})")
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
                emitted = self._emit_rmw(insn, d, lambda a: f"{helper}(&_fl, {a}, {b}, {sz})")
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
                emitted = self._emit_rmw(insn, d, lambda a: f"{helper}(&_fl, {a}, {sz})")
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
                emitted = self._emit_rmw(insn, d, lambda a: f"{helper}(&_fl, 0u, {a}, {sz})")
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
        ops = insn.operands
        ea = insn.address

        # ---- Complete LOCK-prefixed RMW coverage across 8/16/32/64-bit ----
        if m.startswith("lock "):
            base = m[5:]
            d, s2 = (ops[0], ops[1]) if len(ops) > 1 else (ops[0], None)
            if d.type == X86_OP_MEM:
                addr = self.addr_expr(insn, d)
                sz = d.size
                if base == "cmpxchg8b" and sz == 8:
                    return [
                        f"{{ uint64_t _exp = ((uint64_t)c->edx << 32) | c->eax;",
                        "  uint64_t _new = ((uint64_t)c->ecx << 32) | c->ebx;",
                        f"  uint64_t _old = atomic_cmpxchg64({addr}, _exp, _new);",
                        "  if (_old == _exp) { _fl.zf = true; }",
                        "  else { c->eax = (uint32_t)_old; c->edx = (uint32_t)(_old >> 32); _fl.zf = false; } }",
                    ]
                if sz in (1, 2, 4):
                    ty = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
                    rd = {1: "rd8", 2: "rd16", 4: "rd32"}[sz]
                    xa = {1: "atomic_xadd8", 2: "atomic_xadd16", 4: "atomic_xadd32"}[sz]
                    cx = {1: "atomic_cmpxchg8", 2: "atomic_cmpxchg16", 4: "atomic_cmpxchg32"}[sz]
                    xg = {1: "atomic_xchg8", 2: "atomic_xchg16", 4: "atomic_xchg32"}[sz]
                    bits = sz * 8
                    full_mask = {1: "0xFFu", 2: "0xFFFFu", 4: "0xFFFFFFFFu"}[sz]

                    def cas(new_expr, flags_expr):
                        return [
                            f"{{ {ty} _old, _new;",
                            f"  do {{ _old = {rd}({addr}); _new = ({ty})({new_expr}); }}",
                            f"  while ({cx}({addr}, _old, _new) != _old);",
                            f"  {flags_expr} }}",
                        ]

                    if base in ("add", "xadd") and s2 is not None:
                        val = self.src(insn, s2)
                        stmt = f"{{ {ty} _v = ({ty})({val}); {ty} _old = {xa}({addr}, _v);"
                        if base == "xadd" and s2.type == X86_OP_REG:
                            stmt += " " + reg_write(self.md.reg_name(s2.reg), "_old")
                        stmt += f" flags_add(&_fl, _old, _v, {sz}); }}"
                        return [stmt]
                    if base in ("inc", "dec"):
                        delta = "1u" if base == "inc" else full_mask
                        if sz == 4:
                            flcall = ("flags_inc32" if base == "inc" else "flags_dec32") + "(&_fl, _old)"
                        else:
                            flcall = ("flags_incs" if base == "inc" else "flags_decs") + f"(&_fl, _old, {sz})"
                        return [f"{{ {ty} _old = {xa}({addr}, ({ty}){delta}); {flcall}; }}"]
                    if base == "cmpxchg" and s2 is not None:
                        acc = {1: "R8L(c->eax)", 2: "R16(c->eax)", 4: "c->eax"}[sz]
                        set_acc = (
                            "SET8L(c->eax, _old);" if sz == 1
                            else ("SET16(c->eax, _old);" if sz == 2 else "c->eax = _old;")
                        )
                        return [
                            f"{{ {ty} _old = {cx}({addr}, ({ty}){acc}, ({ty})({self.src(insn, s2)}));",
                            f"  flags_sub(&_fl, {acc}, _old, {sz});",
                            f"  if (_old != ({ty}){acc}) {{ {set_acc} }} }}",
                        ]
                    if base == "xchg" and s2 is not None and s2.type == X86_OP_REG:
                        rn = self.md.reg_name(s2.reg)
                        return [f"{{ {ty} _old = {xg}({addr}, ({ty})({reg_read(rn)})); {reg_write(rn, '_old')} }}"]
                    if base in ("and", "or", "xor") and s2 is not None:
                        afn = f"atomic_{base}{bits}"
                        cop = {"and": "&", "or": "|", "xor": "^"}[base]
                        val = self.src(insn, s2)
                        flcall = (
                            f"flags_logic32(&_fl, _old {cop} _v)" if sz == 4
                            else f"flags_logicz(&_fl, _old {cop} _v, {sz})"
                        )
                        return [f"{{ {ty} _v = ({ty})({val}); {ty} _old = {afn}({addr}, _v); {flcall}; }}"]
                    if base == "not":
                        return cas("(~_old)", "/* not sets no flags */")
                    if base == "neg":
                        return cas("0u - _old", f"flags_sub(&_fl, 0, _old, {sz});")
                    if base == "sub" and s2 is not None:
                        val = self.src(insn, s2)
                        return cas(f"_old - ({ty})({val})", f"flags_sub(&_fl, _old, {val}, {sz});")
                    if base == "sbb" and s2 is not None:
                        val = self.src(insn, s2)
                        return cas(f"_old - ({ty})({val}) - (_fl.cf ? 1u : 0u)", f"flags_sbb(&_fl, _old, {val}, {sz});")
                    if base == "adc" and s2 is not None:
                        val = self.src(insn, s2)
                        return cas(f"_old + ({ty})({val}) + (_fl.cf ? 1u : 0u)", f"flags_adc(&_fl, _old, {val}, {sz});")
                    if base in ("bts", "btr", "btc") and s2 is not None:
                        idx = self.src(insn, s2)
                        sh = f"((uint32_t)({idx}) & {bits - 1}u)"
                        bit = f"(1u << {sh})"
                        new_e = (
                            f"_old | {bit}" if base == "bts"
                            else (f"_old & ~{bit}" if base == "btr" else f"_old ^ {bit}")
                        )
                        return cas(new_e, f"_fl.cf = (((_old >> {sh}) & 1u) != 0u);")
            return [f"RECOMP_TODO(0x{ea:08X}, \"{m} {insn.op_str}\");"]

        # Unlocked 8/16/32-bit xadd/cmpxchg support
        if m in ("xadd", "cmpxchg") and len(ops) == 2 and ops[0].size in (1, 2, 4) and ops[0].type == X86_OP_MEM:
            d, s2 = ops[0], ops[1]
            sz = d.size
            ty = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}[sz]
            addr = self.addr_expr(insn, d)
            if m == "xadd":
                xa = {1: "atomic_xadd8", 2: "atomic_xadd16", 4: "atomic_xadd32"}[sz]
                return [
                    f"{{ {ty} _v = ({ty})({self.src(insn, s2)}); {ty} _old = {xa}({addr}, _v);",
                    f"  {self.dst_write(insn, s2, '_old')} flags_add(&_fl, _old, _v, {sz}); }}",
                ]
            cx = {1: "atomic_cmpxchg8", 2: "atomic_cmpxchg16", 4: "atomic_cmpxchg32"}[sz]
            acc = {1: "R8L(c->eax)", 2: "R16(c->eax)", 4: "c->eax"}[sz]
            set_acc = (
                "SET8L(c->eax, _old);" if sz == 1
                else ("SET16(c->eax, _old);" if sz == 2 else "c->eax = _old;")
            )
            return [
                f"{{ {ty} _old = {cx}({addr}, ({ty}){acc}, ({ty})({self.src(insn, s2)}));",
                f"  flags_sub(&_fl, {acc}, _old, {sz});",
                f"  if (_old != ({ty}){acc}) {{ {set_acc} }} }}",
            ]

        # O(1) switch lowering for jump tables
        if m == "jmp" and ea in self.jumptables and self.enable_switch:
            tgts = self.jumptables[ea]
            addr = self.addr_expr(insn, ops[0])
            self.opt_stats["switch_tables"] += 1
            self.opt_stats["switch_cases"] += len(set(tgts))
            return emit_switch_lowering(addr, tgts, labels)

        if m == "pause":
            return ["op_pause();"]
        if m == "cpuid":
            return ["op_cpuid(c);"]
        if m in ("xlatb", "xlat"):
            return ["op_xlatb(c);"]
        if m == "aaa":
            return ["op_aaa(c, &_fl);"]
        if m == "cld":
            return ["c->df = 0u;"]
        if m == "std":
            return ["c->df = 1u;"]

        # Function-local dw8_flags_t (`_fl`) lowering for all remaining flag-touching opcodes
        if m in ("bt", "bts", "btr", "btc") and len(ops) == 2:
            opnum = {"bt": 0, "bts": 1, "btr": 2, "btc": 3}[m]
            d, s2 = ops[0], ops[1]
            idx = self.src(insn, s2)
            if d.type == X86_OP_MEM:
                return [f"bit_string_op(&_fl, {self.addr_expr(insn, d)}, (int32_t)({idx}), {opnum});"]
            return [f"bit_reg_op(&_fl, &c->{self.md.reg_name(d.reg)}, {idx}, {opnum});"]
        if m == "sahf":
            return ["do_sahf(&_fl, R8H(c->eax));"]
        if m == "lahf":
            return [
                "SET8H(c->eax, ((uint32_t)_fl.sf << 7) | ((uint32_t)_fl.zf << 6) | "
                "((uint32_t)_fl.af << 4) | ((uint32_t)_fl.pf << 2) | 2u | (uint32_t)_fl.cf);"
            ]
        if m in ("add", "sub", "and", "or", "xor", "adc", "sbb") and len(ops) == 2:
            d, s = ops[0], ops[1]
            sz = d.size
            a = self._read_dst(insn, d)
            b = self.src(insn, s)
            if m == "add":
                r = f"flags_add(&_fl, {a}, {b}, {sz})"
            elif m == "sub":
                r = f"flags_sub(&_fl, {a}, {b}, {sz})"
            elif m == "adc":
                r = f"flags_adc(&_fl, {a}, {b}, {sz})"
            elif m == "sbb":
                r = f"flags_sbb(&_fl, {a}, {b}, {sz})"
            elif m == "and":
                r = f"flags_logicz(&_fl, {a} & {b}, {sz})"
            elif m == "or":
                r = f"flags_logicz(&_fl, {a} | {b}, {sz})"
            else:
                r = f"flags_logicz(&_fl, {a} ^ {b}, {sz})"
            return [self.dst_write(insn, d, r)]
        if m == "cmp" and len(ops) == 2:
            d, s = ops[0], ops[1]
            return [f"flags_sub(&_fl, {self._read_dst(insn, d)}, {self.src(insn, s)}, {d.size});"]
        if m == "test" and len(ops) == 2:
            d, s = ops[0], ops[1]
            return [f"flags_logicz(&_fl, {self._read_dst(insn, d)} & {self.src(insn, s)}, {d.size});"]
        if m == "inc" and len(ops) == 1:
            d = ops[0]
            return [self.dst_write(insn, d, f"flags_incs(&_fl, {self._read_dst(insn, d)}, {d.size})")]
        if m == "dec" and len(ops) == 1:
            d = ops[0]
            return [self.dst_write(insn, d, f"flags_decs(&_fl, {self._read_dst(insn, d)}, {d.size})")]
        if m == "neg" and len(ops) == 1:
            d = ops[0]
            return [self.dst_write(insn, d, f"flags_sub(&_fl, 0, {self._read_dst(insn, d)}, {d.size})")]
        if m in ("shl", "sal", "shr", "sar") and len(ops) >= 1:
            d = ops[0]
            cnt = self.src(insn, ops[1]) if len(ops) > 1 else "1"
            fn = {"shl": "op_shl", "sal": "op_shl", "shr": "op_shr", "sar": "op_sar"}[m]
            return [self.dst_write(insn, d, f"{fn}(&_fl, {self._read_dst(insn, d)}, {cnt}, {d.size})")]
        if m in ("rol", "ror") and len(ops) >= 1:
            d = ops[0]
            cnt = self.src(insn, ops[1]) if len(ops) > 1 else "1"
            fn = "op_rol" if m == "rol" else "op_ror"
            return [self.dst_write(insn, d, f"{fn}(&_fl, {self._read_dst(insn, d)}, {cnt}, {d.size})")]
        if m in ("bsf", "bsr") and len(ops) == 2:
            d, src = ops[0], ops[1]
            fn = "op_bsf" if m == "bsf" else "op_bsr"
            return [self.dst_write(insn, d, f"{fn}(&_fl, {self._read_dst(insn, d)}, {self.src(insn, src)}, {d.size})")]
        if m in ("rcl", "rcr") and len(ops) >= 1:
            d = ops[0]
            cnt = self.src(insn, ops[1]) if len(ops) > 1 else "1"
            fn = "op_rcl" if m == "rcl" else "op_rcr"
            return [self.dst_write(insn, d, f"{fn}(&_fl, {self._read_dst(insn, d)}, {cnt}, {d.size})")]
        if m in ("shld", "shrd") and len(ops) >= 2:
            d, s2 = ops[0], ops[1]
            cnt = self.src(insn, ops[2]) if len(ops) > 2 else "R8L(c->ecx)"
            fn = "op_shld" if m == "shld" else "op_shrd"
            return [self.dst_write(insn, d, f"{fn}(&_fl, {self._read_dst(insn, d)}, {self.src(insn, s2)}, {cnt}, {d.size})")]
        if m == "pushfd":
            return ["push32(c, eflags_pack_fl(c, &_fl));"]
        if m == "popfd":
            return ["eflags_unpack_fl(c, &_fl, pop32(c));"]
        if m == "pushf":
            return ["push32(c, eflags_pack_fl(c, &_fl) & 0xFFFFu);"]
        if m == "popf":
            return ["eflags_unpack_fl(c, &_fl, pop32(c) & 0xFFFFu);"]
        if m in ("loop", "loope", "loopz", "loopne", "loopnz") and ops:
            t = ops[0]
            extra = " && _fl.zf" if m in ("loope", "loopz") else (" && !_fl.zf" if m in ("loopne", "loopnz") else "")
            if t.type == X86_OP_IMM and t.imm in labels:
                return [f"c->ecx--; if (c->ecx{extra}) goto L_{t.imm:08X};"]
            return [f"c->ecx--; if (c->ecx{extra}) {{ dispatch(c, 0x{t.imm:08X}u); return; }}"]
        if m == "mul" and len(ops) == 1:
            s = ops[0]
            sz = s.size
            v = self.src(insn, s)
            if sz == 4:
                return [f"{{ uint64_t _p=(uint64_t)c->eax*(uint32_t)({v}); c->eax=(uint32_t)_p; c->edx=(uint32_t)(_p>>32); bool _ov=(c->edx!=0u); _fl.cf=_ov; _fl.of=_ov; }}"]
            if sz == 2:
                return [f"{{ uint32_t _p=(uint32_t)R16(c->eax)*(uint16_t)({v}); SET16(c->eax,_p); SET16(c->edx,_p>>16); bool _ov=((_p>>16)!=0u); _fl.cf=_ov; _fl.of=_ov; }}"]
            return [f"{{ uint16_t _p=(uint16_t)R8L(c->eax)*(uint8_t)({v}); SET16(c->eax,_p); bool _ov=((_p>>8)!=0u); _fl.cf=_ov; _fl.of=_ov; }}"]
        if m == "imul" and len(ops) >= 1:
            if len(ops) == 1:
                s = ops[0]
                sz = s.size
                v = self.src(insn, s)
                if sz == 4:
                    return [f"{{ int64_t _p=(int64_t)(int32_t)c->eax*(int32_t)({v}); c->eax=(uint32_t)_p; c->edx=(uint32_t)((uint64_t)_p>>32); bool _ov=((int32_t)_p!=_p); _fl.cf=_ov; _fl.of=_ov; }}"]
                if sz == 2:
                    return [f"{{ int32_t _p=(int32_t)(int16_t)R16(c->eax)*(int16_t)({v}); SET16(c->eax,_p); SET16(c->edx,_p>>16); bool _ov=((int16_t)_p!=_p); _fl.cf=_ov; _fl.of=_ov; }}"]
                return [f"{{ int16_t _p=(int16_t)(int8_t)R8L(c->eax)*(int8_t)({v}); SET16(c->eax,_p); bool _ov=((int8_t)_p!=_p); _fl.cf=_ov; _fl.of=_ov; }}"]
            d = ops[0]
            sz = d.size
            cast = {1: "int8_t", 2: "int16_t", 4: "int32_t"}[sz]
            if len(ops) == 2:
                a = self._read_dst(insn, d)
                b = self.src(insn, ops[1])
            else:
                a = self.src(insn, ops[1])
                b = self.src(insn, ops[2])
            return [
                f"{{ int64_t _p=(int64_t)({cast})({a})*({cast})({b}); "
                + self.dst_write(insn, d, "(uint32_t)_p").rstrip(";")
                + f"; bool _ov=(({cast})_p!=_p); _fl.cf=_ov; _fl.of=_ov; }}"
            ]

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
                        if rep:
                            return [f"rep_stos(c, {esz}u);"]
                        body = f"{wfn}(c->edi, {areg}); c->edi += _st;"
                        return [f"{{ {step} {body} }}"]

                    if base.startswith("movs"):
                        if rep:
                            return [f"rep_movs(c, {esz}u);"]
                        body = f"{wfn}(c->edi, {rfn}(c->esi)); c->esi += _st; c->edi += _st;"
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
                        cmp_stmt = f"flags_sub(&_fl, {areg}, {rfn}(c->edi), {esz}); c->edi += _st;"
                        if rep in ("repe", "repz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (!_fl.zf) break; }} }}"]
                        if rep in ("repne", "repnz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (_fl.zf) break; }} }}"]
                        return [f"{{ {step} {cmp_stmt} }}"]

                    if base.startswith("cmps"):
                        cmp_stmt = f"flags_sub(&_fl, {rfn}(c->esi), {rfn}(c->edi), {esz}); c->esi += _st; c->edi += _st;"
                        if rep in ("repe", "repz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (!_fl.zf) break; }} }}"]
                        if rep in ("repne", "repnz"):
                            return [f"{{ {step} while (c->ecx) {{ c->ecx--; {cmp_stmt} if (_fl.zf) break; }} }}"]
                        return [f"{{ {step} {cmp_stmt} }}"]

        return super().translate(insn, labels)

    def disasm_function_ir(self, code, start):
        """Disassemble `code` at `start` and resolve intra-function labels & jump tables."""
        jumptables = {}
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
                                jumptables[ins.address] = tgts
                                labels.update(t for t in tgts if t in insn_addrs)

        return insns, end, labels, jumptables

    def emit_function_ir(
        self,
        start,
        end,
        insns,
        labels,
        jumptables,
        ret_live_out=ALL_FLAGS,
        unoptimized_orig=False,
    ):
        if start in CRT_DIRECT_OVERRIDES:
            if start in (0x005B1DD0, 0x005B3A90):
                return "\n".join([
                    f"void __imp__L_{start:08X}(CPU * __restrict c)",
                    "{",
                    "    uint8_t * const _dw8_m = DW8_MEM_BASE_PTR;",
                    "    uint32_t _dst = _dw8_rd32(_dw8_m, c->esp + 4u);",
                    "    uint32_t _src = _dw8_rd32(_dw8_m, c->esp + 8u);",
                    "    uint32_t _len = _dw8_rd32(_dw8_m, c->esp + 12u);",
                    "    if (_len > 0u && _dst && _src) {",
                    "        uint8_t * _dp = _dw8_m + _dst;",
                    "        const uint8_t * _sp = _dw8_m + _src;",
                    "        if (_dp < _sp || _dp >= _sp + _len) {",
                    "            for (uint32_t _i = 0u; _i < _len; ++_i) _dp[_i] = _sp[_i];",
                    "        } else if (_dp > _sp) {",
                    "            for (uint32_t _i = _len; _i > 0u; --_i) _dp[_i - 1u] = _sp[_i - 1u];",
                    "        }",
                    "    }",
                    "    c->eax = _dst;",
                    "    c->esp += 4u;",
                    "}",
                    "",
                    f"__attribute__((weak, noinline)) void L_{start:08X}(CPU * __restrict c)",
                    "{",
                    f"    if (DW8_UNLIKELY(g_dw8_force_orig)) {{ __imp__L_{start:08X}(c); return; }}",
                    f"    {CRT_DIRECT_OVERRIDES[start]}(c);",
                    "}",
                ])
            if start == 0x005B3910:
                return "\n".join([
                    "void __imp__L_005B3910(CPU * __restrict c)",
                    "{",
                    "    uint8_t * const _dw8_m = DW8_MEM_BASE_PTR;",
                    "    uint32_t _dst = _dw8_rd32(_dw8_m, c->esp + 4u);",
                    "    uint8_t  _val = (uint8_t)(_dw8_rd32(_dw8_m, c->esp + 8u) & 0xFFu);",
                    "    uint32_t _len = _dw8_rd32(_dw8_m, c->esp + 12u);",
                    "    if (_len > 0u && _dst) {",
                    "        uint8_t * _dp = _dw8_m + _dst;",
                    "        for (uint32_t _i = 0u; _i < _len; ++_i) _dp[_i] = _val;",
                    "    }",
                    "    c->eax = _dst;",
                    "    c->esp += 4u;",
                    "}",
                    "",
                    "__attribute__((weak, noinline)) void L_005B3910(CPU * __restrict c)",
                    "{",
                    "    if (DW8_UNLIKELY(g_dw8_force_orig)) { __imp__L_005B3910(c); return; }",
                    f"    {CRT_DIRECT_OVERRIDES[start]}(c);",
                    "}",
                ])
            return "\n".join([
                f"void __imp__L_{start:08X}(CPU * __restrict c)",
                "{",
                f"    {CRT_DIRECT_OVERRIDES[start]}(c);",
                "}",
                "",
                f"__attribute__((weak, noinline)) void L_{start:08X}(CPU * __restrict c)",
                "{",
                f"    __imp__L_{start:08X}(c);",
                "}",
            ])

        self.func_start, self.func_end = start, end
        self.jumptables = jumptables
        if unoptimized_orig:
            live_after = [ALL_FLAGS] * len(insns)
            entry_live = ALL_FLAGS
        else:
            live_after, entry_live = self._analyze_flags(insns, labels, ret_live_out=ret_live_out)

        callee_map = None if unoptimized_orig else getattr(self, "interproc_entry_live_in", None)

        def ext_target_live(tva):
            if unoptimized_orig:
                return ALL_FLAGS
            if tva in CRT_DIRECT_OVERRIDES:
                return 0
            if tva in DIRECT_CALL_WRAPPERS:
                return ALL_FLAGS
            if callee_map is not None and tva in callee_map:
                return callee_map[tva]
            return ALL_FLAGS

        fusions = (
            find_ucomiss_fusions(self, insns, labels, live_after)
            if (self.enable_peephole and not unoptimized_orig)
            else {}
        )
        if fusions:
            self.opt_stats["ucomiss_fusions"] += len(fusions)

        n = len(insns)
        block_leaders = {0}
        for idx_ins, ins in enumerate(insns):
            if ins.address in labels:
                block_leaders.add(idx_ins)
            mn = ins.mnemonic
            if mn.startswith("lock "):
                mn = mn[5:]
            parts = mn.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                mn = parts[1]
            if (
                mn in TERMINATORS_NO_FALLTHROUGH
                or mn == "call"
                or mn == "jmp"
                or (mn.startswith("j") and self._cond(mn) is not None)
                or mn in ("loop", "loope", "loopz", "loopne", "loopnz")
            ):
                if idx_ins + 1 < n:
                    block_leaders.add(idx_ins + 1)

        use_x87_opt = self.enable_x87_opt and (not self.x87_strict) and (not unoptimized_orig)
        x87_st = _X87BBState(stats=self.opt_stats)

        def append_x87_flush(dst_lines, ref_ins):
            for fl_ln in x87_st.flush_lines():
                dst_lines.append(f"    {fl_ln:<60} /* {ref_ins.address:08X}: x87 flush */")

        body_lines = []
        i = 0
        while i < n:
            ins = insns[i]
            if i in block_leaders and x87_st.active:
                append_x87_flush(body_lines, ins)
            if ins.address in labels:
                body_lines.append(f"L_{ins.address:08X}:")

            if i in fusions:
                if x87_st.active:
                    append_x87_flush(body_lines, ins)
                fused_lines, skip_idx = fusions[i]
                nxt_ins = insns[skip_idx]
                for line in fused_lines:
                    body_lines.append(
                        f"    {line:<60} /* {ins.address:08X}+{nxt_ins.address:08X}: {ins.mnemonic} + {nxt_ins.mnemonic} */"
                    )
                i = skip_idx + 1
                continue

            mn = ins.mnemonic
            if mn.startswith("lock "):
                mn = mn[5:]
            parts = mn.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                mn = parts[1]
            ops = ins.operands

            # 1. Fast-path single-BB FEX TopOffset x87 handling
            if use_x87_opt and mn.startswith("f") and not self.is_sse(ins):
                if mn not in _X87_TRANSPARENT_FPU_OPS:
                    x87_lines = self._try_emit_x87_opt(ins, x87_st)
                    if x87_lines is not None:
                        for line in x87_lines:
                            body_lines.append(
                                f"    {line:<60} /* {ins.address:08X}: {ins.mnemonic} {ins.op_str} */"
                            )
                        i += 1
                        continue
                    if x87_st.active:
                        append_x87_flush(body_lines, ins)

            # 2. Cross-function call boundary: flush x87 + lazy pack/unpack EFLAGS
            if mn == "call":
                if x87_st.active:
                    append_x87_flush(body_lines, ins)
                is_get_pc = (
                    bool(ops)
                    and ops[0].type == X86_OP_IMM
                    and (ops[0].imm & 0xFFFFFFFF) == ins.address + ins.size
                )
                if not is_get_pc:
                    u_call = ALL_FLAGS if unoptimized_orig else self._insn_flag_effects(ins)[0]
                    la = ALL_FLAGS if unoptimized_orig else live_after[i]
                    if unoptimized_orig or u_call != 0 or la != 0:
                        body_lines.append(
                            f"    {'dw8_flags_pack_to_cpu(c, &_fl);':<60} /* {ins.address:08X}: eflags sync pre-call */"
                        )
                    for line in self.translate(ins, labels):
                        body_lines.append(
                            f"    {line:<60} /* {ins.address:08X}: {ins.mnemonic} {ins.op_str} */"
                        )
                    if unoptimized_orig or la != 0:
                        body_lines.append(
                            f"    {'dw8_flags_unpack_from_cpu(c, &_fl);':<60} /* {ins.address:08X}: eflags sync post-call */"
                        )
                    i += 1
                    continue

            # 3. Function return boundary: flush x87 + lazy pack EFLAGS
            if mn in ("ret", "retn", "retf"):
                if x87_st.active:
                    append_x87_flush(body_lines, ins)
                if unoptimized_orig or ret_live_out != 0:
                    body_lines.append(
                        f"    {'dw8_flags_pack_to_cpu(c, &_fl);':<60} /* {ins.address:08X}: eflags sync ret */"
                    )
                for line in self.translate(ins, labels):
                    body_lines.append(
                        f"    {line:<60} /* {ins.address:08X}: {ins.mnemonic} {ins.op_str} */"
                    )
                i += 1
                continue

            # 4. Unconditional jump (intra-func goto vs external tail jmp vs switch/indirect)
            if mn == "jmp":
                if x87_st.active:
                    append_x87_flush(body_lines, ins)
                if ops and ops[0].type == X86_OP_IMM:
                    tva = ops[0].imm & 0xFFFFFFFF
                    if tva not in labels and (unoptimized_orig or ext_target_live(tva) != 0):
                        body_lines.append(
                            f"    {'dw8_flags_pack_to_cpu(c, &_fl);':<60} /* {ins.address:08X}: eflags sync tail-jmp */"
                        )
                else:
                    body_lines.append(
                        f"    {'dw8_flags_pack_to_cpu(c, &_fl);':<60} /* {ins.address:08X}: eflags sync ind-jmp */"
                    )
                emit_fn = self.translate if unoptimized_orig else (lambda x, lb: self.translate_opt(x, lb, live_after[i]))
                for line in emit_fn(ins, labels):
                    body_lines.append(
                        f"    {line:<60} /* {ins.address:08X}: {ins.mnemonic} {ins.op_str} */"
                    )
                i += 1
                continue

            # 5. Conditional branch / loop (flush x87; pack EFLAGS on external target edge)
            if (mn.startswith("j") and self._cond(mn) is not None) or mn in (
                "loop", "loope", "loopz", "loopne", "loopnz"
            ):
                if x87_st.active:
                    append_x87_flush(body_lines, ins)
                if ops and ops[0].type == X86_OP_IMM and ops[0].imm not in labels:
                    tva = ops[0].imm & 0xFFFFFFFF
                    if unoptimized_orig or ext_target_live(tva) != 0:
                        if mn.startswith("j"):
                            cond = self._cond(mn)
                            line = f"if ({cond}) {{ dw8_flags_pack_to_cpu(c, &_fl); dispatch(c, 0x{tva:08X}u); return; }}"
                        else:
                            extra = (
                                " && _fl.zf" if mn in ("loope", "loopz")
                                else (" && !_fl.zf" if mn in ("loopne", "loopnz") else "")
                            )
                            line = f"c->ecx--; if (c->ecx{extra}) {{ dw8_flags_pack_to_cpu(c, &_fl); dispatch(c, 0x{tva:08X}u); return; }}"
                        body_lines.append(
                            f"    {line:<60} /* {ins.address:08X}: {ins.mnemonic} {ins.op_str} */"
                        )
                        i += 1
                        continue

            if mn in TERMINATORS_NO_FALLTHROUGH:
                if x87_st.active:
                    append_x87_flush(body_lines, ins)
                if unoptimized_orig or live_after[i] != 0:
                    body_lines.append(
                        f"    {'dw8_flags_pack_to_cpu(c, &_fl);':<60} /* {ins.address:08X}: eflags sync term */"
                    )

            emitted_lines = (
                self.translate(ins, labels)
                if unoptimized_orig
                else self.translate_opt(ins, labels, live_after[i])
            )
            for line in emitted_lines:
                body_lines.append(f"    {line:<60} /* {ins.address:08X}: {ins.mnemonic} {ins.op_str} */")
            i += 1

        if x87_st.active and insns:
            append_x87_flush(body_lines, insns[-1])

        last = insns[-1].mnemonic.split()[-1] if insns else None
        if last not in TERMINATORS_NO_FALLTHROUGH and last != "jmp":
            nxt = insns[-1].address + insns[-1].size if insns else end
            body_lines.append("    /* extent ends mid-function: fall through */")
            if unoptimized_orig or ext_target_live(nxt) != 0:
                body_lines.append("    dw8_flags_pack_to_cpu(c, &_fl);")
            body_lines.append(f"    dispatch(c, 0x{nxt:08X}u); return;")

        if self.enable_tbaa and not unoptimized_orig:
            body_lines = apply_tbaa_domains(body_lines, insns=insns, stats=self.opt_stats)

        out = [
            f"void __imp__L_{start:08X}(CPU * __restrict c)",
            "{",
            "    uint8_t * const _dw8_m = DW8_MEM_BASE_PTR;",
            "    (void)_dw8_m;",
        ]
        if unoptimized_orig or entry_live != 0:
            out.append("    dw8_flags_t _fl; dw8_flags_unpack_from_cpu(c, &_fl);")
        else:
            out.append("    dw8_flags_t _fl = {false, false, false, false, false, false}; (void)_fl;")
        if x87_st.used_t0:
            out.append("    int _fpu_t0;")
        if x87_st.used_slots:
            slots_decl = ", ".join(f"_fpu_s{k}" for k in sorted(x87_st.used_slots))
            out.append(f"    double {slots_decl};")
        out.extend(body_lines)
        out.extend([
            "}",
            "",
            f"__attribute__((weak, noinline)) void L_{start:08X}(CPU * __restrict c)",
            "{",
            f"    __imp__L_{start:08X}(c);",
            "}",
        ])
        out_str = "\n".join(out)
        m_res = _RESIDUAL_CPU_FLAG_RE.search(out_str)
        if m_res:
            raise AssertionError(
                f"Residual persistent CPU flag reference '{m_res.group(0)}' in L_{start:08X}!"
            )
        return out_str

    def lift_function(self, code, start, ret_live_out=ALL_FLAGS):
        insns, end, labels, jumptables = self.disasm_function_ir(code, start)
        return self.emit_function_ir(start, end, insns, labels, jumptables, ret_live_out=ret_live_out)


def parse_relocs_and_iat(pe, image_base, image_size):
    import pefile
    reloc_vas = set()
    iat_vas = set()
    try:
        pe.parse_data_directories(
            directories=[
                pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_BASERELOC"],
                pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"],
            ]
        )
        for br in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []):
            for e in br.entries:
                if e.type == 3:  # IMAGE_REL_BASED_HIGHLOW
                    reloc_vas.add((image_base + e.rva) & 0xFFFFFFFF)
        for entry in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
            for imp in getattr(entry, "imports", []):
                addr = getattr(imp, "address", 0)
                if addr:
                    va = addr if (image_base <= addr < image_base + image_size) else (image_base + addr)
                    iat_vas.add(va & 0xFFFFFFFF)
    except Exception as ex:
        print(f"[!] reloc/IAT parse failed: {ex}", file=sys.stderr)
    return reloc_vas, iat_vas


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
        "/* Direct-callable native CRT overrides & call-site wrappers (defined in runtime/core/dispatch.c) */",
        "extern void dw8_crt_native_memcpy(CPU *c);",
        "extern void dw8_crt_native_memmove(CPU *c);",
        "extern void dw8_crt_native_memset(CPU *c);",
    ]
    for wrapper_fn in sorted(set(DIRECT_CALL_WRAPPERS.values())):
        lines.append(f"extern void {wrapper_fn}(CPU *c);")
    lines.append("")
    for va in lifted_vas:
        lines.append(f"extern void __imp__L_{va:08X}(CPU *c);")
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


def devirtualize_chunk_text(text, lifted_set):
    """In-memory single-pass devirtualization of literal dispatch/dispatch_jmp calls."""
    direct_lifted = 0
    direct_crt = 0
    remaining_literal = 0

    def repl(match):
        nonlocal direct_lifted, direct_crt, remaining_literal
        va = int(match.group(1), 16)
        if va in CRT_DIRECT_OVERRIDES:
            direct_crt += 1
            return f"{CRT_DIRECT_OVERRIDES[va]}(c)"
        if va in DIRECT_CALL_WRAPPERS:
            direct_crt += 1
            return f"{DIRECT_CALL_WRAPPERS[va]}(c)"
        if va in lifted_set:
            direct_lifted += 1
            return f"L_{va:08X}(c)"
        remaining_literal += 1
        return match.group(0)

    new_text = _LITERAL_DISPATCH_RE.sub(repl, text)
    total_left = len(_ANY_DISPATCH_RE.findall(new_text))
    lit_left = len(_LITERAL_DISPATCH_RE.findall(new_text))
    remaining_indirect = total_left - lit_left
    return new_text, direct_lifted, direct_crt, remaining_literal, remaining_indirect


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


def scan_ir_targets_and_refs(lifter, insns, end, labels, jumptables, text_start, text_end):
    """Scan disassembled function IR for:
      - `all_targets`: every .text VA reachable by direct call/jump/fallthrough or GVA reference
      - `addr_refs`:   every .text VA materialized as a non-branch pointer/immediate (address-taken)
    """
    direct_targets = set()
    addr_refs = set()

    for ins in insns:
        m = ins.mnemonic
        if m.startswith("lock "):
            m = m[5:]
        parts = m.split()
        if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
            m = parts[1]
        ops = ins.operands
        nxt = ins.address + ins.size

        if m == "call" and ops and ops[0].type == X86_OP_IMM:
            tva = ops[0].imm & 0xFFFFFFFF
            if tva != nxt and text_start <= tva < text_end:
                direct_targets.add(tva)
            continue

        if m == "jmp":
            if ops and ops[0].type == X86_OP_IMM:
                tva = ops[0].imm & 0xFFFFFFFF
                if tva not in labels and text_start <= tva < text_end:
                    direct_targets.add(tva)
                continue
            if ins.address in jumptables:
                for tv in jumptables[ins.address]:
                    if tv not in labels and text_start <= tv < text_end:
                        direct_targets.add(tv)
                        addr_refs.add(tv)

        if (m.startswith("j") and lifter._cond(m) is not None) or m in (
            "loop", "loope", "loopz", "loopne", "loopnz"
        ):
            if ops and ops[0].type == X86_OP_IMM:
                tva = ops[0].imm & 0xFFFFFFFF
                if tva not in labels and text_start <= tva < text_end:
                    direct_targets.add(tva)
                continue

        # Non-direct-branch operands: check immediate pointers & LEA/write displacements into .text
        for op_idx, op in enumerate(ops):
            if op.type == X86_OP_IMM:
                val = op.imm & 0xFFFFFFFF
                if text_start <= val < text_end:
                    # Check if marked relocatable (or no reloc table -> conservatively treat as code ref)
                    enc = getattr(ins, "encoding", None)
                    io = getattr(enc, "imm_offset", 0) if enc else 0
                    if not lifter.reloc_vas or (io and ((ins.address + io) & 0xFFFFFFFF) in lifter.reloc_vas):
                        addr_refs.add(val)
            elif op.type == X86_OP_MEM:
                disp = op.mem.disp & 0xFFFFFFFF
                if text_start <= disp < text_end and lifter.disp_is_addr(ins, disp):
                    # LEA or destination memory operand (`mov [code_va], ...`) materializes GVA without rd*()
                    if m == "lea" or (op_idx == 0 and m in ("mov",)):
                        addr_refs.add(disp)

    last = insns[-1].mnemonic.split()[-1] if insns else None
    if last not in TERMINATORS_NO_FALLTHROUGH and last != "jmp":
        nxt = insns[-1].address + insns[-1].size if insns else end
        if text_start <= nxt < text_end:
            direct_targets.add(nxt)

    return (direct_targets | addr_refs), addr_refs


def collect_static_data_code_refs(pe, image_base, lifted_set, text_start, text_end):
    """Scan all non-.text PE sections (4-byte aligned dwords) for pointers to lifted functions."""
    import struct
    refs = set()
    for sec in getattr(pe, "sections", []):
        sec_va = (image_base + sec.VirtualAddress) & 0xFFFFFFFF
        if text_start <= sec_va < text_end:
            continue
        raw = sec.get_data()
        n4 = len(raw) & ~3
        for (val,) in struct.iter_unpack("<I", raw[:n4]):
            if val in lifted_set:
                refs.add(val)
    return refs


def solve_interproc_eflags(lifter, ir_map, addr_taken_set, iat_slot_vas):
    """Whole-program monotone least-fixed-point inter-procedural EFLAGS analysis.

    Computes for every function `fn_va` in `ir_map`:
      - `entry_live_in[fn_va]`: flags possibly read on entry to `fn_va` before overwrite
      - `ret_live_out[fn_va]`:  flags possibly read by ANY caller after `fn_va` returns

    Soundness guarantees:
      - Address-taken functions (`addr_taken_set`, including entry point, RTTI, .reloc,
        .rdata/.data pointers, and immediate code pointers) start with `ret_live_out = ALL_FLAGS`.
      - Non-IAT indirect calls conservatively read `ALL_FLAGS` on entry.
      - Verified Win32 IAT import slot calls (`call dword ptr [iat_va]`) and native CRT
        overrides (`memcpy`/`memmove`/`memset`) read `0` flags on entry.
      - Direct tail jumps (`jmp G`, external `jcc G`, extent fallthrough `nxt`) propagate
        BOTH `entry_live_in[G]` back into the jumper AND `ret_live_out[jumper]` forward to `G`.
    """
    lifter.interproc_entry_live_in = None
    lifter.interproc_must_kill = None
    lifter.iat_slot_vas = iat_slot_vas

    # Prebuild compact block-level transfer summaries per function
    fn_summaries = {}
    fwd_summaries = {}
    callers_of = collections.defaultdict(set)

    for fn_va, (insns, end, labels, jumptables) in ir_map.items():
        lifter.jumptables = jumptables
        n = len(insns)
        if n == 0:
            fn_summaries[fn_va] = (0, [], [], [], [], [], [], [], [], [], ())
            fwd_summaries[fn_va] = (0, [], [], [], [], [], [])
            continue

        addr_to_idx = {ins.address: i for i, ins in enumerate(insns)}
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
                or m == "call"
                or m == "jmp"
                or (m.startswith("j") and lifter._cond(m) is not None)
                or m in ("loop", "loope", "loopz", "loopne", "loopnz")
            ):
                if i + 1 < n:
                    leaders.add(i + 1)

        block_starts = sorted(leaders)
        num_b = len(block_starts)
        idx_to_block = {s: b for b, s in enumerate(block_starts)}

        pre_gen = [0] * num_b
        pre_kill = [0] * num_b
        full_gen = [0] * num_b
        full_kill = [0] * num_b
        succs = [[] for _ in range(num_b)]
        preds = [[] for _ in range(num_b)]
        static_exit = [0] * num_b
        is_ret = [False] * num_b
        has_plain_ext_exit = [False] * num_b
        dyn_call_tgt = [None] * num_b
        ext_tail_tgts = [[] for _ in range(num_b)]
        all_tail_callees = set()

        def add_ext_edge(b_idx, tva):
            if tva in CRT_DIRECT_OVERRIDES:
                has_plain_ext_exit[b_idx] = True
                return
            if tva in DIRECT_CALL_WRAPPERS:
                static_exit[b_idx] |= ALL_FLAGS
                has_plain_ext_exit[b_idx] = True
                return
            if tva in ir_map:
                ext_tail_tgts[b_idx].append(tva)
                all_tail_callees.add(tva)
                callers_of[tva].add(fn_va)
            else:
                static_exit[b_idx] |= ALL_FLAGS
                has_plain_ext_exit[b_idx] = True

        for b in range(num_b):
            s = block_starts[b]
            e = block_starts[b + 1] if b + 1 < num_b else n

            pg = 0
            pk = 0
            for i in range(e - 2, s - 1, -1):
                u, d = lifter._insn_flag_effects(insns[i])
                pg = (pg & ~d) | u
                pk |= d
            pre_gen[b] = pg
            pre_kill[b] = pk

            last_ins = insns[e - 1]
            u_last, d_last = lifter._insn_flag_effects(last_ins)
            fg = u_last
            fk = d_last
            for i in range(e - 2, s - 1, -1):
                u, d = lifter._insn_flag_effects(insns[i])
                fg = (fg & ~d) | u
                fk |= d
            full_gen[b] = fg
            full_kill[b] = fk

            m = last_ins.mnemonic
            if m.startswith("lock "):
                m = m[5:]
            parts = m.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                m = parts[1]
            ops = last_ins.operands
            nxt = last_ins.address + last_ins.size

            if m in ("ret", "retn", "retf"):
                is_ret[b] = True
            elif m in TERMINATORS_NO_FALLTHROUGH:
                static_exit[b] |= ALL_FLAGS
            elif m == "call":
                if e < n:
                    succs[b].append(idx_to_block[e])
                else:
                    add_ext_edge(b, nxt)
                if ops and ops[0].type == X86_OP_IMM:
                    tva = ops[0].imm & 0xFFFFFFFF
                    if tva != nxt and tva not in CRT_DIRECT_OVERRIDES and tva not in DIRECT_CALL_WRAPPERS and tva in ir_map:
                        dyn_call_tgt[b] = tva
                        callers_of[tva].add(fn_va)
            elif m == "jmp":
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM:
                    tva = t.imm & 0xFFFFFFFF
                    if tva in addr_to_idx:
                        succs[b].append(idx_to_block[addr_to_idx[tva]])
                    else:
                        add_ext_edge(b, tva)
                elif last_ins.address in jumptables:
                    for tv in sorted(set(jumptables[last_ins.address])):
                        if tv in addr_to_idx:
                            succs[b].append(idx_to_block[addr_to_idx[tv]])
                    static_exit[b] |= ALL_FLAGS
                    has_plain_ext_exit[b] = True
                else:
                    static_exit[b] |= ALL_FLAGS
                    has_plain_ext_exit[b] = True
            elif (m.startswith("j") and lifter._cond(m) is not None) or m in (
                "loop", "loope", "loopz", "loopne", "loopnz"
            ):
                if e < n:
                    succs[b].append(idx_to_block[e])
                else:
                    add_ext_edge(b, nxt)
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM:
                    tva = t.imm & 0xFFFFFFFF
                    if tva in addr_to_idx:
                        succs[b].append(idx_to_block[addr_to_idx[tva]])
                    else:
                        add_ext_edge(b, tva)
                else:
                    static_exit[b] |= ALL_FLAGS
                    has_plain_ext_exit[b] = True
            else:
                if e < n:
                    succs[b].append(idx_to_block[e])
                else:
                    add_ext_edge(b, nxt)

            for sb in succs[b]:
                preds[sb].append(b)

        fn_summaries[fn_va] = (
            num_b,
            pre_gen,
            pre_kill,
            full_gen,
            full_kill,
            succs,
            static_exit,
            is_ret,
            dyn_call_tgt,
            ext_tail_tgts,
            tuple(all_tail_callees),
        )
        fwd_summaries[fn_va] = (
            num_b,
            preds,
            full_kill,
            is_ret,
            has_plain_ext_exit,
            dyn_call_tgt,
            ext_tail_tgts,
        )

    # ---- Pass 1A: Greatest-fixed-point forward must-kill summary per function ----
    must_kill = {va: (0 if fwd_summaries[va][0] == 0 else ALL_FLAGS) for va in ir_map}
    mk_work = collections.deque(ir_map.keys())
    mk_in_q = set(ir_map.keys())

    while mk_work:
        fn_va = mk_work.popleft()
        mk_in_q.discard(fn_va)
        num_b, preds, full_kill, is_ret, has_plain_ext_exit, dyn_call_tgt, ext_tail_tgts = fwd_summaries[fn_va]
        if num_b == 0:
            continue

        # Compute reachable blocks from entry block 0 + forward must-killed mask
        out_k = [ALL_FLAGS] * num_b
        reach = [False] * num_b
        reach[0] = True
        chg = True
        while chg:
            chg = False
            for b in range(num_b):
                if b == 0:
                    in_k = 0
                else:
                    in_k = ALL_FLAGS
                    any_r = False
                    for pb in preds[b]:
                        if reach[pb]:
                            any_r = True
                            in_k &= out_k[pb]
                    if not any_r:
                        continue
                    if not reach[b]:
                        reach[b] = True
                        chg = True
                ctgt = dyn_call_tgt[b]
                bk = full_kill[b] | (must_kill[ctgt] if ctgt is not None else 0)
                nk = in_k | bk
                if nk != out_k[b]:
                    out_k[b] = nk
                    chg = True

        fn_mk = ALL_FLAGS
        for b in range(num_b):
            if not reach[b]:
                continue
            if is_ret[b] or has_plain_ext_exit[b]:
                fn_mk &= out_k[b]
            for et in ext_tail_tgts[b]:
                fn_mk &= (out_k[b] | must_kill[et])

        if fn_mk != must_kill[fn_va]:
            assert (must_kill[fn_va] & ~fn_mk) != 0, "non-monotone must_kill!"
            must_kill[fn_va] = fn_mk
            for caller in callers_of[fn_va]:
                if caller not in mk_in_q:
                    mk_in_q.add(caller)
                    mk_work.append(caller)

    # ---- Pass 1B: Least-fixed-point backward entry_live_in & ret_live_out ----
    entry_live_in = {va: 0 for va in ir_map}
    ret_live_out = {va: (ALL_FLAGS if (va in addr_taken_set or va in DIRECT_CALL_WRAPPERS) else 0) for va in ir_map}

    worklist = collections.deque(ir_map.keys())
    in_queue = set(ir_map.keys())

    def enqueue(va):
        if va not in in_queue:
            in_queue.add(va)
            worklist.append(va)

    def eval_one(fn_va):
        (
            num_b,
            pre_gen,
            pre_kill,
            full_gen,
            full_kill,
            succs,
            static_exit,
            is_ret,
            dyn_call_tgt,
            ext_tail_tgts,
            tail_callees,
        ) = fn_summaries[fn_va]
        if num_b == 0:
            return False

        rlo = ret_live_out[fn_va]
        li_arr = [0] * num_b
        lo_arr = [0] * num_b
        changed_local = True
        while changed_local:
            changed_local = False
            for b in range(num_b - 1, -1, -1):
                lo = static_exit[b] | (rlo if is_ret[b] else 0)
                for sb in succs[b]:
                    lo |= li_arr[sb]
                for et in ext_tail_tgts[b]:
                    lo |= entry_live_in[et]
                ctgt = dyn_call_tgt[b]
                if ctgt is not None:
                    l_before = (lo & ~must_kill[ctgt]) | entry_live_in[ctgt]
                    li = (l_before & ~pre_kill[b]) | pre_gen[b]
                else:
                    li = (lo & ~full_kill[b]) | full_gen[b]
                if lo != lo_arr[b] or li != li_arr[b]:
                    lo_arr[b] = lo
                    li_arr[b] = li
                    changed_local = True

        mutated = False
        new_eli = li_arr[0]
        if new_eli != entry_live_in[fn_va]:
            assert (new_eli & ~entry_live_in[fn_va]) != 0, "non-monotone entry_live_in!"
            entry_live_in[fn_va] = new_eli
            mutated = True
            for caller in callers_of[fn_va]:
                enqueue(caller)

        for b in range(num_b):
            ctgt = dyn_call_tgt[b]
            if ctgt is not None:
                need = lo_arr[b]
                if (ret_live_out[ctgt] | need) != ret_live_out[ctgt]:
                    ret_live_out[ctgt] |= need
                    mutated = True
                    enqueue(ctgt)

        if rlo:
            for tc in tail_callees:
                if (ret_live_out[tc] | rlo) != ret_live_out[tc]:
                    ret_live_out[tc] |= rlo
                    mutated = True
                    enqueue(tc)

        return mutated

    steps = 0
    while worklist:
        va = worklist.popleft()
        in_queue.discard(va)
        eval_one(va)
        steps += 1

    # Self-verification sweep: assert global fixed-point stability across all functions
    for va in ir_map:
        assert not eval_one(va), f"Inter-procedural EFLAGS fixed-point not converged at {va:#x}"

    lifter.interproc_entry_live_in = entry_live_in
    lifter.interproc_must_kill = must_kill
    return entry_live_in, ret_live_out, must_kill, steps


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
    out = lift(b"\x83\xec\x10\x31\xc0\x83\xc1\x01\xc3")
    assert "c->esp -= (uint32_t)(0x10u);" in out, out
    assert "c->eax = 0u;" in out, out
    assert "flags_add(&_fl, c->ecx, 0x1u, 4)" in out, out  # live into ret!
    assert "dw8_flags_pack_to_cpu(c, &_fl);" in out, out

    # 2. inc/dec MUST preserve CF for downstream adc!
    #    add eax, ebx (01 D8); dec ecx (49); adc edx, 0 (83 D2 00); ret (C3)
    out = lift(b"\x01\xd8\x49\x83\xd2\x00\xc3")
    assert "flags_add_no_pf(&_fl, c->eax, c->ebx, 4)" in out, out  # CF needed by adc!
    assert "c->ecx--;" in out, out                                 # dec needs no flags and preserves CF!
    assert "flags_adc(&_fl," in out, out

    # 3. cmp before je where both taken & fallthrough overwrite ALL_FLAGS -> flags_sub_zf!
    out = lift(b"\x83\xf8\x08\x74\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_sub_zf(&_fl, c->eax, 0x8u, 4);" in out, out
    assert "if (_fl.zf) goto L_" in out, out

    # 4. cmp before ja where both branches kill flags -> flags_sub_cf_zf!
    out = lift(b"\x83\xf8\x08\x77\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_sub_cf_zf(&_fl, c->eax, 0x8u, 4);" in out, out

    # 5. cmp before jl where both branches kill flags -> flags_sub_no_pf!
    out = lift(b"\x83\xf8\x08\x7c\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_sub_no_pf(&_fl, c->eax, 0x8u, 4);" in out, out

    # 6. test before jne where both branches kill flags -> flags_logic_zf!
    out = lift(b"\x85\xc0\x75\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_logic_zf(&_fl, c->eax & c->eax, 4);" in out, out

    # 7. Dead cmp before add -> /* dead cmp */
    out = lift(b"\x83\xf8\x08\x83\xc0\x01\xc3")
    assert "/* dead cmp */" in out, out

    # 8. shl by cl does NOT kill flags from preceding add!
    out = lift(b"\x01\xd8\xd3\xe2\x74\x00\x83\xc0\x01\xc3")
    assert "flags_add_zf(&_fl, c->eax, c->ebx, 4)" in out, out
    assert "op_shl(&_fl, c->edx, R8L(c->ecx), 4)" in out, out

    # 9. shl by imm 3 when dead -> c->eax <<= 3u;
    out = lift(b"\xc1\xe0\x03\x83\xc3\x01\xc3")
    assert "c->eax <<= 3u;" in out, out

    # 10. shl by imm 0 does NOT kill flags from preceding cmp!
    out = lift(b"\x83\xf8\x05\xc1\xe2\x00\x74\x00\x83\xc0\x01\xc3")
    assert "flags_sub_zf(&_fl, c->eax, 0x5u, 4);" in out, out

    # 11. lahf reads AF/PF -> preceding add MUST keep full flags_add!
    out = lift(b"\x83\xc0\x01\x9f\x83\xc1\x01\xc3")
    assert "flags_add(&_fl, c->eax, 0x1u, 4)" in out, out

    # 11b. xor kills ALL_FLAGS (including AF per Intel SDM), so preceding sub esp becomes flag-free!
    out = lift(b"\x83\xec\x10\x31\xd2\xe8\xf6\x0f\x00\x00\xc3")
    assert "c->esp -= (uint32_t)(0x10u);" in out, out
    assert "flags_logicz(&_fl, 0u, 4)" in out, out

    # 12. Memory RMW computes address once into _a
    out = lift(b"\x01\x45\xfc\x83\xc3\x01\xc3")
    assert "uint32_t _a = (c->ebp + 0xFFFFFFFCu); wr32(_a," in out, out

    # 13. dec before jns inside loop -> flags_dec_sf!
    out = lift(b"\x83\xc0\x01\x49\x79\xfa\x83\xc0\x02\xc3")
    assert "c->eax += (uint32_t)(0x1u);" in out, out
    assert "flags_dec_sf(&_fl, c->ecx, 4)" in out, out

    # 14. Flag before call stays ALL_FLAGS (sound for CRT asm helpers reading flags on entry)
    out = lift(b"\x85\xc0\xe8\xf9\x0f\x00\x00\x83\xc0\x01\xc3")
    assert "flags_logicz(&_fl, c->eax & c->eax, 4);" in out, out

    # 15. sub esp, 0xd4; fld dword ptr [eax]; cmp eax, 0; je +5; add eax, 1; jmp +3; add eax, 2; ret
    out = lift(b"\x81\xec\xd4\x00\x00\x00\xd9\x00\x83\xf8\x00\x74\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "c->esp -= (uint32_t)(0xD4u);" in out, out
    assert "flags_sub_zf(&_fl, c->eax, 0x0u, 4);" in out, out

    # 16. test eax, ebx; jbe +5; add eax, 1; jmp +3; add eax, 2; ret -> flags_logic_cf_zf!
    out = lift(b"\x85\xd8\x76\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_logic_cf_zf(&_fl, c->eax & c->ebx, 4);" in out, out

    # 17. and eax, ebx; ja +5; add eax, 1; jmp +3; add eax, 2; ret -> flags_logic_cf_zf!
    out = lift(b"\x21\xd8\x77\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3")
    assert "flags_logic_cf_zf(&_fl, c->eax & c->ebx, 4)" in out, out

    # 18. Alias-free signature + local _dw8_m emission
    assert "void L_00401000(CPU * __restrict c)" in out, out
    assert "uint8_t * const _dw8_m = DW8_MEM_BASE_PTR;" in out, out

    # 19. Native 128-bit SIMD SSE vectorization checks
    #     xorps xmm0, xmm0 (0F 57 C0)
    #     addps xmm1, xmm2 (0F 58 CA)
    #     minps xmm1, xmm2 (0F 5D CA)
    #     shufps xmm1, xmm2, 0xE4 (0F C6 CA E4)
    #     paddd xmm3, xmm4 (66 0F FE DC)
    #     pcmpgtd xmm3, xmm4 (66 0F 66 DC)
    #     cmpltps xmm1, xmm2 (0F C2 CA 01)
    #     ret (C3)
    sse_code = (
        b"\x0f\x57\xc0"
        b"\x0f\x58\xca"
        b"\x0f\x5d\xca"
        b"\x0f\xc6\xca\xe4"
        b"\x66\x0f\xfe\xdc"
        b"\x66\x0f\x66\xdc"
        b"\x0f\xc2\xca\x01"
        b"\xc3"
    )
    out = lift(sse_code)
    assert "c->xmm[0].v4u32 = (dw8_v4u32){0u, 0u, 0u, 0u};" in out, out
    assert "c->xmm[1].v4f32 += (c->xmm[2]).v4f32;" in out, out
    assert "c->xmm[1] = sse_vec_minps(c->xmm[1], c->xmm[2]);" in out, out
    assert "DW8_SHUFFLE_PS(c->xmm[1], c->xmm[2], 0, 1, 2, 3);" in out, out
    assert "c->xmm[3].v4u32 += (c->xmm[4]).v4u32;" in out, out
    assert "(dw8_v4u32)(c->xmm[3].v4i32 > _s.v4i32)" in out, out
    assert "(dw8_v4u32)(_d < _s)" in out, out

    # 20. Fast-path rep_movs / rep_stos vs non-rep movsd/stosd vs SSE2 movsd
    #     rep movsd (F3 A5); rep stosb (F3 AA); movsd (A5); movsd xmm0, xmm1 (F2 0F 10 C1); ret (C3)
    rep_code = b"\xf3\xa5\xf3\xaa\xa5\xf2\x0f\x10\xc1\xc3"
    out = lift(rep_code)
    assert "rep_movs(c, 4u);" in out, out
    assert "rep_stos(c, 1u);" in out, out
    assert "wr32(c->edi, rd32(c->esi));" in out, out
    assert "c->xmm[0].f64[0] = c->xmm[1].f64[0];" in out, out

    # 21. Inter-procedural two-pass EFLAGS DCE soundness & precision:
    #   - 0x401000 (entry/addr-taken root):
    #       sub esp, 8 (83 EC 08)          <- dead flags across call to normal callee 0x402000!
    #       call 0x402000 (E8 F8 0F 00 00) <- at 0x401003, next=0x401008, disp=0xFF8 -> 0x402000
    #       add esp, 8 (83 C4 08)          <- kills ALL_FLAGS after call 0x402000!
    #       call 0x403000 (E8 F0 1F 00 00) <- at 0x40100B, next=0x401010, disp=0x1FF0 -> 0x403000
    #       je +2 (74 02)                  <- reads ZF returned by 0x403000!
    #       xor eax, eax (31 C0)
    #       stc / add edx, ecx (01 CA)     <- sets CF before calling CF-reading helper 0x404000!
    #       call 0x404000 (E8 E5 2F 00 00) <- at 0x401016, next=0x40101B, disp=0x2FE5 -> 0x404000
    #       xor eax, eax (31 C0)           <- live into ret because 0x401000 is in addr_taken!
    #       ret (C3)
    #   - 0x402000 (normal non-addr-taken callee):
    #       add eax, 5 (83 C0 05); add esp, 4 (83 C4 04); ret (C3)
    #       -> caller kills flags after call 0x402000, so ret_live_out[0x402000] == 0!
    #          BOTH `add eax, 5` and `add esp, 4` become flag-free `+=`!
    #   - 0x403000 (flag-returning callee):
    #       cmp eax, 42 (83 F8 2A); ret (C3)
    #       -> caller does `je` after call 0x403000, so ret_live_out[0x403000] == F_ZF -> `flags_sub_zf`!
    #   - 0x404000 (flag-reading asm helper):
    #       adc eax, 0 (83 D0 00); ret (C3)
    #       -> entry_live_in[0x404000] == F_CF -> caller's `add edx, ecx` MUST preserve CF (`flags_add_no_pf`)!
    fn_1000 = (
        b"\x83\xec\x08"
        b"\xe8\xf8\x0f\x00\x00"
        b"\x83\xc4\x08"
        b"\xe8\xf0\x1f\x00\x00"
        b"\x74\x02"
        b"\x31\xc0"
        b"\x01\xca"
        b"\xe8\xe5\x2f\x00\x00"
        b"\x31\xc0"
        b"\xc3"
    )
    fn_2000 = b"\x83\xc0\x05\x83\xc4\x04\xc3"
    fn_3000 = b"\x83\xf8\x2a\xc3"
    fn_4000 = b"\x83\xd0\x00\xc3"

    lf_ip = DW8Lifter(None, 0x00400000, 0x00200000)
    ir_map = {
        0x00401000: lf_ip.disasm_function_ir(fn_1000, 0x00401000),
        0x00402000: lf_ip.disasm_function_ir(fn_2000, 0x00402000),
        0x00403000: lf_ip.disasm_function_ir(fn_3000, 0x00403000),
        0x00404000: lf_ip.disasm_function_ir(fn_4000, 0x00404000),
    }
    eli, rlo, mk, _steps = solve_interproc_eflags(lf_ip, ir_map, {0x00401000}, set())
    assert eli[0x00402000] == 0 and rlo[0x00402000] == 0 and mk[0x00402000] == ALL_FLAGS, (eli, rlo, mk)
    assert eli[0x00403000] == 0 and rlo[0x00403000] == F_ZF and mk[0x00403000] == ALL_FLAGS, (eli, rlo, mk)
    assert eli[0x00404000] == F_CF and rlo[0x00404000] == 0 and mk[0x00404000] == ALL_FLAGS, (eli, rlo, mk)

    c_1000 = lf_ip.emit_function_ir(0x00401000, *ir_map[0x00401000][1:2], ir_map[0x00401000][0], ir_map[0x00401000][2], ir_map[0x00401000][3], ret_live_out=rlo[0x00401000])
    c_2000 = lf_ip.emit_function_ir(0x00402000, ir_map[0x00402000][1], ir_map[0x00402000][0], ir_map[0x00402000][2], ir_map[0x00402000][3], ret_live_out=rlo[0x00402000])
    c_3000 = lf_ip.emit_function_ir(0x00403000, ir_map[0x00403000][1], ir_map[0x00403000][0], ir_map[0x00403000][2], ir_map[0x00403000][3], ret_live_out=rlo[0x00403000])
    c_4000 = lf_ip.emit_function_ir(0x00404000, ir_map[0x00404000][1], ir_map[0x00404000][0], ir_map[0x00404000][2], ir_map[0x00404000][3], ret_live_out=rlo[0x00404000])

    assert "c->esp -= (uint32_t)(0x8u);" in c_1000, c_1000       # dead before call 0x402000!
    assert "c->esp += (uint32_t)(0x8u);" in c_1000, c_1000       # dead before call 0x403000!
    assert "flags_add_no_pf(&_fl, c->edx, c->ecx, 4)" in c_1000, c_1000  # CF preserved for 0x404000!
    assert "dw8_flags_pack_to_cpu(c, &_fl);" in c_1000, c_1000
    assert "dw8_flags_unpack_from_cpu(c, &_fl);" in c_1000, c_1000
    assert "c->eax += (uint32_t)(0x5u);" in c_2000, c_2000
    assert "c->esp += (uint32_t)(0x4u);" in c_2000, c_2000       # epilogue add esp flag-free!
    assert "dw8_flags_pack_to_cpu" not in c_2000 and "dw8_flags_unpack_from_cpu" not in c_2000, c_2000
    assert "flags_sub_zf(&_fl, c->eax, 0x2Au, 4);" in c_3000, c_3000
    assert "dw8_flags_pack_to_cpu(c, &_fl);" in c_3000, c_3000
    assert "flags_adc(&_fl," in c_4000, c_4000
    assert "dw8_flags_unpack_from_cpu(c, &_fl);" in c_4000, c_4000

    # 22. Complete LOCK 8/16/32/64-bit coverage + cmpxchg8b ZF polarity fix
    lf_lock = DW8Lifter(None, 0x00400000, 0x00200000)
    # lock xadd byte ptr [eax], cl (F0 0F C0 08); lock cmpxchg8b [eax] (F0 0F C7 08); lock btc [eax], ecx (F0 0F BB 08); ret (C3)
    lock_code = b"\xf0\x0f\xc0\x08\xf0\x0f\xc7\x08\xf0\x0f\xbb\x08\xc3"
    out_lock = lf_lock.lift_function(lock_code, 0x00401000)
    assert "atomic_xadd8(" in out_lock, out_lock
    assert "if (_old == _exp) { _fl.zf = true; }" in out_lock, out_lock
    assert "atomic_cmpxchg32(" in out_lock and "^ (1u << ((uint32_t)(c->ecx) & 31u))" in out_lock, out_lock
    assert "RECOMP_TODO" not in out_lock, out_lock

    # 23. ucomiss + jbe branch peephole fusion
    #     ucomiss xmm0, xmm1 (0F 2E C1); jbe +5 (76 05); add eax, 1 (83 C0 01); jmp +3 (EB 03); add eax, 2 (83 C0 02); ret (C3)
    ucomi_code = b"\x0f\x2e\xc1\x76\x05\x83\xc0\x01\xeb\x03\x83\xc0\x02\xc3"
    out_uc = lf.lift_function(ucomi_code, 0x00401000)
    assert "!(_fa > _fb)" in out_uc and "sse_compare" not in out_uc, out_uc

    # 24. Single-BB FEX TopOffset x87 stack rotation elimination + ESP-only _stk / .data _tso (M-05)
    #     mov eax, [esp+4]      (8B 44 24 04) -> rd32_stk
    #     mov ecx, [ebp-4]      (8B 4D FC)    -> rd32 (EBP NOT exempt!)
    #     mov [0x00A4A010], eax (A3 10 A0 A4 00) -> wr32_tso (.data +rcpc3 TSO!)
    #     fld dword ptr [eax]   (D9 00)
    #     fmul dword ptr [eax+4](D8 48 04)
    #     fadd dword ptr [eax+8](D8 40 08)
    #     fstp dword ptr [ecx]  (D9 19)       -> balanced TopOffset==0: zero fpush/fpop/c->fpu_top writes!
    #     ret                   (C3)
    lf_m05 = DW8Lifter(None, 0x00400000, 0x00A00000)
    m05_code = (
        b"\x8b\x44\x24\x04"
        b"\x8b\x4d\xfc"
        b"\xa3\x10\xa0\xa4\x00"
        b"\xd9\x00"
        b"\xd8\x48\x04"
        b"\xd8\x40\x08"
        b"\xd9\x19"
        b"\xc3"
    )
    out_m05 = lf_m05.lift_function(m05_code, 0x00401000)
    assert "rd32_stk(" in out_m05, out_m05
    assert "rd32((c->ebp + 0xFFFFFFFCu))" in out_m05, out_m05
    assert "wr32_tso(GVA(0x00A4A010)," in out_m05, out_m05
    assert "fpush(" not in out_m05 and "fpop(" not in out_m05, out_m05
    assert "c->fpu_top =" not in out_m05, out_m05
    assert "c->st[((_fpu_t0 + 7) & 7)] = _fpu_s7;" in out_m05, out_m05
    assert "void __imp__L_00401000(CPU * __restrict c)" in out_m05, out_m05
    assert "__attribute__((weak, noinline)) void L_00401000(CPU * __restrict c)" in out_m05, out_m05

    # 24b. Cross-block x87 flush before join label L_XXXXXXXX:
    #      fld1 (D9 E8); jmp +0 (EB 00 -> L_00401004); fstp dword ptr [ecx] (D9 19); ret (C3)
    x87_edge = b"\xd9\xe8\xeb\x00\xd9\x19\xc3"
    out_edge = lf_m05.lift_function(x87_edge, 0x00401000)
    before_lbl, after_lbl = out_edge.split("L_00401004:")
    assert "c->st[((_fpu_t0 + 7) & 7)] = _fpu_s7;" in before_lbl, before_lbl
    assert "c->fpu_top = (_fpu_t0 + 7) & 7;" in before_lbl, before_lbl
    assert "_fpu_t0 = c->fpu_top;" in after_lbl and "c->fpu_top = (_fpu_t0 + 1) & 7;" in after_lbl, after_lbl

    # 25. SCC condensation solver verification
    eli2, rlo2, mk2, scc_stats = solve_interproc_eflags_scc(
        lf_ip, ir_map, {0x00401000}, set(), CRT_DIRECT_OVERRIDES, DIRECT_CALL_WRAPPERS
    )
    assert eli2 == eli and rlo2 == rlo and mk2 == mk and scc_stats["scc_count"] == 4, scc_stats

    # 26. CRT overrides emit non-recursive __imp__L_* scalar fallbacks + weak, noinline L_* wrappers
    for crt_va in (0x005B1DD0, 0x005B3A90, 0x005B3910):
        crt_out = lf_m05.emit_function_ir(crt_va, crt_va, [], set(), {})
        assert f"void __imp__L_{crt_va:08X}(" in crt_out, crt_out
        assert f"__attribute__((weak, noinline)) void L_{crt_va:08X}(" in crt_out, crt_out
        assert "_orig(" not in crt_out, crt_out
        imp_body = crt_out.split(f"__attribute__((weak, noinline)) void L_{crt_va:08X}(")[0]
        assert "dw8_crt_native_" not in imp_body, imp_body

    print("[OK] dw8_lift.py selftest: all 26 ISA, LOCK, SIMD, local-EFLAGS, FEX-x87-TopOffset, ESP-only-TSO & __imp__/weak assertions passed!")


def resolve_bind_range(pe, image_base):
    """Locate the .bind pure-data section (Koei bind table). Returns
    (lo, hi) VAs. Falls back to the known DW8 layout (VA 0xD88000, 0x24000
    bytes) when the PE carries no .bind section header."""
    for sec in getattr(pe, "sections", []):
        if sec.Name.rstrip(b"\x00") == b".bind":
            va = (image_base + sec.VirtualAddress) & 0xFFFFFFFF
            size = max(sec.Misc_VirtualSize, sec.SizeOfRawData)
            return va, (va + size) & 0xFFFFFFFF
    return DEFAULT_BIND_VA, (DEFAULT_BIND_VA + DEFAULT_BIND_SIZE)


def main():
    if "--selftest" in sys.argv:
        selftest()
        return

    import pefile

    ap = argparse.ArgumentParser(description="Chunked x86-32 -> C lifter for DW8 Launch.exe")
    ap.add_argument("--pe", default=DEFAULT_PE, help="Path to Launch.exe")
    ap.add_argument("--funcs", default=DEFAULT_FUNCS, help="Path to Launch_funcs.txt")
    ap.add_argument("--out-dir", default=DEFAULT_OUT_DIR, help="Output directory for chunked .c files")
    ap.add_argument("--chunk-size", type=int, default=500, help="Legacy functions per C chunk when --no-cluster-cg is set")
    ap.add_argument(
        "--max-tu-bytes",
        type=int,
        default=int(os.environ.get("DW8_MAX_TU_BYTES", "3000000")),
        help="Target max estimated C bytes per TU for Pass-1 IR clustering (default: 3000000)",
    )
    ap.add_argument(
        "--rtti-seeds",
        default=os.path.join(REPO_ROOT, "analysis", "rtti_seeds.json"),
        help="Optional RTTI seeds JSON to include in catalog closure",
    )
    ap.add_argument("--xrefs", default=DEFAULT_XREFS, help="Path to dw8_xref_report.txt")
    ap.add_argument("--pgo", default="", help="Optional PGO profile summary for hot-ABI / CG clustering")
    ap.add_argument(
        "--cluster-cg",
        dest="cluster_cg",
        action="store_true",
        default=(os.environ.get("DW8_CLUSTER_CG", "1") not in ("", "0")),
        help="Enable deterministic Pass-1 IR byte-estimated call-graph clustering (default: enabled)",
    )
    ap.add_argument(
        "--no-cluster-cg",
        dest="cluster_cg",
        action="store_false",
        help="Disable Pass-1 IR byte-estimated call-graph clustering",
    )
    ap.add_argument(
        "--x87-strict",
        action="store_true",
        default=(os.environ.get("DW8_X87_STRICT", "0") not in ("", "0")),
        help="Emit 128-bit binary128 strict x87 operations (DW8_X87_STRICT=1)",
    )
    ap.add_argument("--no-inline-cache", action="store_true", help="Disable LRCPC3 indirect inline caches")
    ap.add_argument("--no-opt", action="store_true", help="Disable IR/ABI optimization passes")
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
    entry_point_va = (image_base + pe.OPTIONAL_HEADER.AddressOfEntryPoint) & 0xFFFFFFFF
    lift32_cpu.IMAGE_BASE = image_base

    def read_va(va, n):
        return pe.get_data(va - image_base, n)

    reloc_vas, iat_slot_vas = parse_relocs_and_iat(pe, image_base, image_size)
    print(
        f"[*] PE: ImageBase={image_base:#x} SizeOfImage={image_size:#x} "
        f"EntryPoint={entry_point_va:#x} relocs={len(reloc_vas)} iat_slots={len(iat_slot_vas)}",
        file=sys.stderr,
    )

    if os.path.isfile(args.funcs):
        all_bounds = load_bounds(args.funcs)
    else:
        table_c = os.path.join(args.out_dir, "dw8_lifted_table.c")
        if not os.path.isfile(table_c):
            raise FileNotFoundError(f"Neither {args.funcs} nor {table_c} exists to seed function bounds")
        with open(table_c, "r", encoding="utf-8") as tf:
            seed_vas = sorted({int(m.group(1), 16) for m in re.finditer(r"\{\s*0x([0-9A-Fa-f]{8})u\s*,", tf.read())})
        max_pc_by_va = {}
        hdr_re = re.compile(
            r"^(?:DW8_WEAK_SYM\s+|static\s+|__attribute__\(\([^)]*\)\)\s+)*"
            r"(?:void|uint32_t)\s+(?:_dw8_base_|__imp__)?(L_[0-9A-Fa-f]{8})(?:_orig|_native)?\s*\("
        )
        pc_re = re.compile(r"/\*\s*([0-9A-Fa-f]{8})(?:\+([0-9A-Fa-f]{8}))?:")
        for cpath in sorted(glob.glob(os.path.join(args.out_dir, "dw8_chunk_*.c"))):
            cur_va = None
            with open(cpath, "r", encoding="utf-8") as cf:
                for raw_ln in cf:
                    hm = hdr_re.match(raw_ln)
                    if hm:
                        cur_va = int(hm.group(1)[2:], 16)
                        continue
                    if raw_ln.startswith("}"):
                        cur_va = None
                        continue
                    if cur_va is not None and "/*" in raw_ln:
                        pm = pc_re.search(raw_ln)
                        if pm:
                            pc_val = int(pm.group(2) or pm.group(1), 16)
                            prev_max = max_pc_by_va.get(cur_va, 0)
                            if pc_val > prev_max:
                                max_pc_by_va[cur_va] = pc_val
        from capstone import Cs, CS_ARCH_X86, CS_MODE_32
        probe_md = Cs(CS_ARCH_X86, CS_MODE_32)
        all_bounds = {}
        for idx_va, sva in enumerate(seed_vas):
            nxt_va = seed_vas[idx_va + 1] if idx_va + 1 < len(seed_vas) else args.text_end
            max_cap = max(1, min(args.text_end, nxt_va) - sva)
            mpc = max_pc_by_va.get(sva)
            if mpc is not None and mpc >= sva:
                ins_iter = probe_md.disasm(read_va(mpc, 15), mpc, count=1)
                ins0 = next(ins_iter, None)
                exact_sz = (mpc + (ins0.size if ins0 is not None else 1)) - sva
                all_bounds[sva] = max(1, min(args.text_end - sva, exact_sz))
            else:
                all_bounds[sva] = max_cap
        print(
            f"[*] Seeded {len(all_bounds)} function bounds from {table_c} "
            f"(exact chunk spans={len(max_pc_by_va)})",
            file=sys.stderr,
        )
    bind_lo, bind_hi = resolve_bind_range(pe, image_base)

    def is_bind(va):
        return bind_lo <= va < bind_hi

    targets = sorted(
        va for va in all_bounds
        if args.text_start <= va < args.text_end and not is_bind(va)
    )
    bind_skipped = sorted(va for va in all_bounds if is_bind(va))
    skipped = sorted(
        va for va in all_bounds
        if not (args.text_start <= va < args.text_end) and not is_bind(va)
    )
    print(
        f"[*] Functions in {args.funcs}: total={len(all_bounds)}, "
        f".text=[{args.text_start:#x}..{args.text_end:#x})={len(targets)}, "
        f".bind pure-data=[{bind_lo:#x}..{bind_hi:#x})={len(bind_skipped)}, "
        f"skipped={len(skipped)}",
        file=sys.stderr,
    )

    os.makedirs(args.out_dir, exist_ok=True)
    for stale in glob.glob(os.path.join(args.out_dir, "dw8_chunk_*.c")):
        os.remove(stale)

    use_opt = not args.no_opt
    lifter = DW8Lifter(
        args.pe,
        image_base,
        image_size,
        read_va,
        enable_peephole=use_opt,
        enable_tbaa=use_opt,
        enable_x87_opt=use_opt,
        enable_switch=use_opt,
        x87_strict=args.x87_strict,
    )
    lifter.reloc_vas = reloc_vas
    lifter.iat_slot_vas = iat_slot_vas
    lifter.code_lo = args.text_start
    lifter.code_hi = args.text_end

    # ---- Pass 1: Disassemble all initial + closure functions into IR ----
    chunk_size = max(1, args.chunk_size)
    num_chunks = (len(targets) + chunk_size - 1) // chunk_size

    ir_map = {}
    chunk_plan = []
    lifted_set = set()
    pending_targets = set()
    code_addr_refs = set()

    for chunk_idx in range(num_chunks):
        batch = targets[chunk_idx * chunk_size : (chunk_idx + 1) * chunk_size]
        chunk_vas = []
        for va in batch:
            if va in CRT_DIRECT_OVERRIDES:
                ir_map[va] = ([], va, set(), {})
                lifted_set.add(va)
                chunk_vas.append(va)
                continue
            size = all_bounds[va]
            if not size:
                continue
            code = read_va(va, size)
            ir = lifter.disasm_function_ir(code, va)
            ir_map[va] = ir
            lifted_set.add(va)
            chunk_vas.append(va)
            found_tgts, arefs = scan_ir_targets_and_refs(
                lifter, ir[0], ir[1], ir[2], ir[3], args.text_start, args.text_end
            )
            pending_targets |= found_tgts
            code_addr_refs |= arefs
        chunk_plan.append(("/* AUTO-GENERATED by tools/lift/dw8_lift.py - do not edit */", chunk_vas))

    rtti_seeds = load_rtti_seeds(args.rtti_seeds, args.text_start, args.text_end)
    reloc_seeds = load_reloc_code_seeds(pe, image_base, reloc_vas, args.text_start, args.text_end)
    pending_targets |= rtti_seeds
    pending_targets |= reloc_seeds
    pending_targets -= lifted_set
    pending_targets = {va for va in pending_targets if not is_bind(va)}
    closure_round = 0
    while pending_targets and closure_round < 12:
        closure_round += 1
        round_vas = sorted(pending_targets)
        pending_targets = set()
        print(
            f"[*] Pass 1 closure round {closure_round}: disassembling {len(round_vas)} missing .text targets",
            file=sys.stderr,
        )
        for off in range(0, len(round_vas), chunk_size):
            batch = round_vas[off : off + chunk_size]
            chunk_vas = []
            for va in batch:
                if va in lifted_set or is_bind(va):
                    continue
                if va in CRT_DIRECT_OVERRIDES:
                    ir_map[va] = ([], va, set(), {})
                    lifted_set.add(va)
                    chunk_vas.append(va)
                    continue
                size = estimate_span(lifter.md, read_va, va, args.text_end)
                if not size:
                    continue
                code = read_va(va, size)
                ir = lifter.disasm_function_ir(code, va)
                ir_map[va] = ir
                lifted_set.add(va)
                chunk_vas.append(va)
                found_tgts, arefs = scan_ir_targets_and_refs(
                    lifter, ir[0], ir[1], ir[2], ir[3], args.text_start, args.text_end
                )
                for dst in found_tgts:
                    if dst not in lifted_set and not is_bind(dst):
                        pending_targets.add(dst)
                code_addr_refs |= arefs
            if chunk_vas:
                chunk_plan.append(
                    (f"/* AUTO-GENERATED closure round {closure_round} by tools/lift/dw8_lift.py */", chunk_vas)
                )
        pending_targets -= lifted_set

    # ---- Whole-Program SCC Inter-Procedural EFLAGS Liveness Analysis ----
    static_data_refs = collect_static_data_code_refs(
        pe, image_base, lifted_set, args.text_start, args.text_end
    )
    addr_taken_set = (
        ({entry_point_va} | rtti_seeds | reloc_seeds | static_data_refs | code_addr_refs) & lifted_set
    )
    entry_live_in, ret_live_out, must_kill, scc_stats = solve_interproc_eflags_scc(
        lifter, ir_map, addr_taken_set, iat_slot_vas, CRT_DIRECT_OVERRIDES, DIRECT_CALL_WRAPPERS
    )
    nonzero_eli = sum(1 for v in entry_live_in.values() if v != 0)
    zero_rlo = sum(1 for v in ret_live_out.values() if v == 0)
    partial_rlo = sum(1 for v in ret_live_out.values() if 0 < v < ALL_FLAGS)
    full_mk = sum(1 for v in must_kill.values() if v == ALL_FLAGS)
    print(
        f"[*] SCC Inter-procedural EFLAGS solved ({scc_stats['steps']:,} evals, "
        f"sccs={scc_stats['scc_count']:,}, nontrivial={scc_stats['nontrivial_sccs']:,}, "
        f"max_scc={scc_stats['max_scc_size']}): "
        f"addr_taken={len(addr_taken_set):,}, "
        f"entry_reads_flags={nonzero_eli:,}/{len(ir_map):,}, "
        f"must_kill_all={full_mk:,}/{len(ir_map):,}, "
        f"ret_dead_all_flags={zero_rlo:,}/{len(ir_map):,}, "
        f"ret_partial_flags={partial_rlo:,}",
        file=sys.stderr,
    )

    xref_hot_vas, xref_switches = parse_xref_report(args.xrefs)
    pgo_weights = parse_pgo_weights(args.pgo)
    if args.cluster_cg:
        clustered = cluster_call_graph(
            sorted(lifted_set),
            ir_map,
            chunk_size,
            CRT_DIRECT_OVERRIDES,
            pgo_weights=pgo_weights,
            max_tu_bytes=args.max_tu_bytes,
        )
        chunk_plan = [
            ("/* AUTO-GENERATED (call-graph clustered) by tools/lift/dw8_lift.py */", batch)
            for batch in clustered
        ]
        print(
            f"[*] Call-graph clustering (Pass-1 IR <= {args.max_tu_bytes:,} B/TU): "
            f"{len(lifted_set):,} funcs -> {len(chunk_plan)} clustered chunks",
            file=sys.stderr,
        )

    # ---- Pass 2: Emit optimized C chunks in a single deterministic write ----
    lifted_vas = sorted(lifted_set)
    todo_counts = collections.Counter()
    total_todos = 0
    total_lines = 0
    chunk_files = []
    direct_lifted = 0
    direct_crt = 0
    rem_literal = 0
    rem_indirect = 0

    for chunk_idx, (hdr_comment, chunk_vas) in enumerate(chunk_plan):
        parts = [
            hdr_comment,
            "#define DW8_USE_LOCAL_MEM 1",
            '#include "cpu.h"',
            '#include "cpu_fpu_ext.h"',
            '#include "dw8_abi.h"',
            '#include "dw8_lifted_decls.h"',
            "",
        ]
        for va in chunk_vas:
            insns, end, labels, jumptables = ir_map[va]
            body = lifter.emit_function_ir(
                va, end, insns, labels, jumptables, ret_live_out=ret_live_out[va]
            )
            if "RECOMP_TODO" in body:
                for line in body.splitlines():
                    if "RECOMP_TODO(" in line:
                        total_todos += 1
                        todo_counts[line.strip()] += 1
            parts.append(body)
            parts.append("")

        chunk_text = "\n".join(parts)
        if use_opt and not args.no_inline_cache:
            chunk_text = rewrite_indirect_inline_caches(chunk_text, stats=lifter.opt_stats)
        chunk_text, dl_i, dc_i, rl_i, ri_i = devirtualize_chunk_text(chunk_text, lifted_set)
        direct_lifted += dl_i
        direct_crt += dc_i
        rem_literal += rl_i
        rem_indirect += ri_i

        total_lines += chunk_text.count("\n") + 1
        chunk_path = os.path.join(args.out_dir, f"dw8_chunk_{chunk_idx:03d}.c")
        with open(chunk_path, "w", encoding="utf-8", newline="\n") as f:
            f.write(chunk_text)
        chunk_files.append(chunk_path)

        if (chunk_idx + 1) % 15 == 0 or (chunk_idx + 1) == len(chunk_plan):
            print(
                f"[+] emitted {chunk_idx + 1}/{len(chunk_plan)} chunks",
                file=sys.stderr,
            )

    valid_chunk_paths = {os.path.abspath(p) for p in chunk_files}
    for old_chunk in glob.glob(os.path.join(args.out_dir, "dw8_chunk_*.c")):
        if os.path.abspath(old_chunk) not in valid_chunk_paths:
            os.remove(old_chunk)

    decls_path = write_lifted_decls(args.out_dir, lifted_vas)
    table_path = write_lifted_table(args.out_dir, lifted_vas)

    total_flag_ops = lifter.stat_dead_flags + lifter.stat_minimal_flags + lifter.stat_full_flags
    print(
        f"[*] Done: {len(lifted_vas)} functions across {len(chunk_files)} chunks "
        f"({total_lines:,} lines, closure_rounds={closure_round}) + "
        f"{os.path.basename(decls_path)} + {os.path.basename(table_path)}",
        file=sys.stderr,
    )
    print(
        f"[*] .bind pure-data recovery: section [{bind_lo:#x}..{bind_hi:#x}), "
        f"{len(bind_skipped)} VAs marked pure data and excluded from the lift "
        f"closure (never entered pending_targets)",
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
        f"[*] IR/ABI opt stats: ucomiss_fusions={lifter.opt_stats['ucomiss_fusions']:,}, "
        f"switch_tables={lifter.opt_stats['switch_tables']:,} "
        f"(cases={lifter.opt_stats['switch_cases']:,}, xref_expected={xref_switches}), "
        f"tbaa=(stk:{lifter.opt_stats['tbaa_stk']:,}, ro:{lifter.opt_stats['tbaa_ro']:,}, "
        f"tls:{lifter.opt_stats['tbaa_tls']:,}, tso:{lifter.opt_stats['tbaa_tso']:,}, "
        f"heap:{lifter.opt_stats['tbaa_heap']:,}), "
        f"x87_top_opt=(spans:{lifter.opt_stats['x87_spans']:,}, "
        f"rotations_elim:{lifter.opt_stats['x87_rotations_eliminated']:,}), "
        f"ic=(calls:{lifter.opt_stats['ic_call_sites']:,}, jmps:{lifter.opt_stats['ic_jmp_sites']:,}, "
        f"jt:{lifter.opt_stats['ic_jt_sites']:,})",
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
