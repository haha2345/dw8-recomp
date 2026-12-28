#!/usr/bin/env python3
"""
tools/lift/difftest.py

Differential test: run each selected Launch.exe function twice - once through
the lifted C (build/difftest_work/difftest_harness_*, real dispatch table + flat
memory window) and once through a Unicorn x86-32 reference - from an identical
deterministic seeded CPU state, then compare GPRs, EFLAGS, x87 (st/top/sw),
XMM0-7, MXCSR (`CPU::mxcsr_xor`), and every memory write.

Supports both classic random corpus mode and Phase C M3.1 (`RT-C04`) two-tier
PGO manifest mode (`--funcs-file pgo_difftest_manifest.json --allow-mxcsr
--allow-rep-string --max-size 4096`):
  - Tier 1: pure-`.text` call-closed PGO hot set (~350-500 funcs) >= 95% coverage, 0 FAIL
  - Tier 2: all 18 `mxcsr` functions + stratified non-hot pure-`.text` seeds
            (x87/SSE/`rep`/atomic/`<=4096B`) so total tested >= 2,000, 0 FAIL.

Usage (under the lifter venv, with Unicorn on PYTHONPATH):
    PYTHONPATH=/home/xx/.local/dw8-pylibs /opt/dw8-venv/bin/python \
        tools/lift/difftest.py [--count N] [--seed S] [--only 0xVA,...]
                               [--funcs-file pgo_difftest_manifest.json]
                               [--tier all|tier1|tier2|mxcsr]
                               [--allow-mxcsr] [--allow-rep-string]
                               [--max-size 4096] [--compare-orig]
                               [--report-out report.json]

Exit code: 0 if every run seed PASSes and coverage thresholds are met, 1 otherwise.
"""
import argparse
import collections
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor
import json
import os
import struct
import subprocess
import sys
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
LIFTER = os.path.join(REPO, "third_party", "pcrecomp", "tools", "lift", "lift32_cpu.py")
DEFAULT_WORK = os.path.join(REPO, "build", "difftest_work")

# ---- guest VA layout (must match runtime/core/mem.h) ----
IMAGE_BASE = 0x00400000
TIB_LO, TIB_HI = 0x00010000, 0x00100000
STACK_LO, STACK_HI = 0x0E800000, 0x10000000
HEAP_LO, HEAP_HI = 0x10000000, 0x10300000
ESP0 = 0x0EE00000
FS_HI = 0x00010000          # FS page: fs_base == 0 on both sides (Unicorn FS_BASE is a no-op)
STUB = 0x00200000            # drain-stub page, inside the 0x100000..0x400000 gap
IAT_LO = 0x0E000000          # calls/jmps at or above this are import/COM thunks
TEXT_LO, TEXT_HI = 0x00401000, 0x009D3000

# MSVC CRT SSE2 availability flags in .bss (initialized to 1 at CRT startup when CPUID has SSE2)
CRT_SSE2_AVAIL_VA = 0x00D2BD80
CRT_USE_SSE2_MATH_VA = 0x00D2BD88

SENTINEL = 0x00200000        # matches STUB so functions reading [esp] (_ReturnAddress) match bit-for-bit

CRT_OVERRIDE_VAS = frozenset({
    0x005B1DD0,  # dw8_crt_native_memcpy
    0x005B3A90,  # dw8_crt_native_memmove
    0x005B3910,  # dw8_crt_native_memset
    0x009C1380,  # dw8_key_config_format_override
    0x00515A60,  # dw8_ktgl_cam_persp_wrapper
})

# ---- instruction filters ----
BASE_SKIP_MNEM = {
    "int", "int1", "int3", "into", "hlt", "bound", "cli", "sti",
    "in", "insb", "insd", "insw", "out", "outsb", "outsd", "outsw",
    "iret", "iretd", "iretf", "iretq",
}
SKIP_MNEM = set(BASE_SKIP_MNEM) | {"ldmxcsr", "stmxcsr"}

STRING_MNEM = {
    "movs", "movsb", "movsw", "movsd", "movsq", "stos", "stosb",
    "stosw", "stosd", "stosq", "lods", "lodsb", "lodsw", "lodsd",
    "lodsq", "scas", "scasb", "scasw", "scasd", "scasq",
    "cmps", "cmpsb", "cmpsw", "cmpsd", "cmpsq",
}
FLAG_WRITE = {
    "add", "adc", "sub", "sbb", "inc", "dec", "neg", "cmp", "mul", "imul",
    "div", "idiv", "and", "or", "xor", "test", "shl", "shr", "sar", "rol",
    "ror", "rcl", "rcr", "bt", "bts", "btr", "btc", "cmps", "cmpsb", "cmpsw",
    "cmpsd", "cmpsq", "scas", "scasb", "scasw", "scasd", "scasq",
    "comiss", "ucomiss", "comisd", "ucomisd", "fcomi", "fcomip", "fucomi",
    "fucomip",
}
LOCK_OK = {
    "add", "adc", "and", "btr", "btc", "bts", "cmpxchg", "cmpxchg8b", "dec",
    "inc", "neg", "not", "or", "sbb", "sub", "xadd", "xchg", "xor",
}

EXACT_18_MXCSR_VAS = frozenset({
    0x005B1BB0, 0x005B2140, 0x005B3E70, 0x005B40C0, 0x005B420C,
    0x005B42A0, 0x005B47A0, 0x005B4A30, 0x005B4B60, 0x005B4C90,
    0x005BC438, 0x005BC481, 0x005BC493, 0x005BC49C, 0x005C6582,
    0x009CD5E0, 0x009CD730, 0x009CD8D0,
})
LDMXCSR_4_VAS = frozenset({0x005BC438, 0x005BC481, 0x005BC493, 0x005BC49C})
MIDFRAME_SEH_LDMXCSR_VAS = frozenset({0x005BC481, 0x005BC493, 0x005BC49C})


def _resolve_default_pe():
    canon = os.path.expanduser("~/workspace/DW8_Canonical/Launch.exe")
    if os.path.isfile(canon):
        return canon
    win_pe = "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8/Launch.exe"
    if os.path.isfile(win_pe):
        return win_pe
    return os.path.join(REPO, "..", "DW8", "Launch.exe")


def is_x87(m):
    return m.startswith("f") and len(m) > 1 and m[1].isalpha()


def _closure_sdm_traits(closure, get_ir_fn):
    """Extract architectural traits across a seed's call closure:
      - has_crt_override: calls native C memcpy/memmove/memset or DIRECT_CALL_WRAPPERS
      - has_fnstsw: reads x87 status word into AX/mem (QEMU SoftFloat omits x87 PE/UE bits 0..5)
      - undef_flags: Intel-SDM architecturally undefined EFLAGS bits for instructions in closure
    """
    has_crt = bool(closure & CRT_OVERRIDE_VAS)
    has_fnstsw = False
    undef = set()
    for c_va in closure:
        cins, _csz, _clab, _cjts = get_ir_fn(c_va)
        for ins in cins:
            m = ins.mnemonic
            if m in ("fnstsw", "fstsw"):
                has_fnstsw = True
            elif m in ("imul", "mul"):
                undef.update(("zf", "sf", "pf", "af"))
            elif m in ("div", "idiv"):
                undef.update(("cf", "of", "sf", "zf", "pf", "af"))
            elif m in ("bsf", "bsr"):
                undef.update(("cf", "of", "sf", "pf", "af"))
            elif m in ("shld", "shrd", "shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr"):
                ops = ins.operands
                if len(ops) >= 2 and not (ops[-1].type == 2 and ops[-1].imm == 1):
                    undef.add("of")
    return {
        "has_crt_override": has_crt,
        "has_fnstsw": has_fnstsw,
        "undef_flags": sorted(undef),
    }


def pattern32(va, seed):
    return ((va * 2654435761) ^ 0x9E3779B9 ^ (seed * 0x85EBCA6B)) & 0xFFFFFFFF


class Rng:
    """xorshift64* - identical arithmetic to difftest_harness.c."""

    def __init__(self, seed):
        self.g = (seed & 0xFFFFFFFFFFFFFFFF) if seed else 1

    def next32(self):
        m = (1 << 64) - 1
        self.g ^= (self.g << 13) & m
        self.g ^= self.g >> 7
        self.g ^= (self.g << 17) & m
        return (self.g >> 32) & 0xFFFFFFFF


# ---------------------------------------------------------------- image dump
def dump_image(pe_path, out_bin):
    """Flat loaded image: SizeOfImage bytes, each section raw data at its RVA."""
    import pefile
    pe = pefile.PE(pe_path, fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    size = pe.OPTIONAL_HEADER.SizeOfImage
    img = bytearray(size)
    for s in pe.sections:
        rva = s.VirtualAddress
        raw = s.get_data()
        if rva + len(raw) <= size:
            img[rva:rva + len(raw)] = raw
    with open(out_bin, "wb") as f:
        f.write(img)
    return base, size, bytes(img)


# ---------------------------------------------------------------- corpus
def disasm_func(img, va, size, md):
    off = va - IMAGE_BASE
    return list(md.disasm(img[off:off + size], va))


def classify(insns, allow_mxcsr=False, allow_rep_string=False, require_flag_write=True):
    """Return (ok, reason, score, has_rep, has_mxcsr)."""
    has_flag = False
    has_rep = False
    has_mxcsr = False
    score = 1
    active_skip = BASE_SKIP_MNEM if allow_mxcsr else SKIP_MNEM
    for ins in insns:
        m = ins.mnemonic
        if m in active_skip:
            return False, "skip:" + m, 0, False, False
        if m in ("ldmxcsr", "stmxcsr"):
            has_mxcsr = True
            score = max(score, 3)
        if m.startswith("rep ") or m.startswith("repe ") or m.startswith("repz ") \
                or m.startswith("repne ") or m.startswith("repnz "):
            base = m.split()[-1]
            if base in STRING_MNEM:
                if not allow_rep_string:
                    return False, "rep string", 0, False, False
                has_rep = True
                score = max(score, 3)
        if m in ("call", "jmp"):
            op = ins.operands[0]
            if op.type != 2:  # not X86_OP_IMM -> indirect
                return False, "indirect " + m, 0, False, False
            if op.imm >= IAT_LO:
                return False, "call thunk", 0, False, False
        if m.startswith("lock "):
            base = m[5:]
            if base not in LOCK_OK:
                return False, "lock " + base, 0, False, False
            score = 3
        if m in FLAG_WRITE:
            has_flag = True
        if is_x87(m) or m in ("div", "idiv") or m.startswith("cmpxchg"):
            score = 3
        elif m in ("imul", "mul"):
            score = max(score, 2)
    if require_flag_write and not has_flag and not has_mxcsr and not has_rep:
        return False, "no flag write", 0, False, False
    return True, "ok", score, has_rep, has_mxcsr


def call_targets(insns, func_va=None, func_sz=0, jumptables=None):
    out = []
    jt_map = jumptables or {}
    for ins in insns:
        m = ins.mnemonic
        if m == "jmp" and ins.address in jt_map:
            for tv in jt_map[ins.address]:
                if TEXT_LO <= tv < TEXT_HI and not (func_va is not None and func_va <= tv < func_va + func_sz):
                    out.append(tv)
            continue
        if not ins.operands or ins.operands[0].type != 2:
            continue
        t = ins.operands[0].imm & 0xFFFFFFFF
        if not (TEXT_LO <= t < TEXT_HI):
            continue
        if m == "call":
            if t != ins.address + ins.size:
                out.append(t)
        elif m == "jmp":
            if not (func_va is not None and func_va <= t < func_va + func_sz):
                out.append(t)
        elif func_va is not None and (m.startswith("j") or m.startswith("loop")):
            if not (func_va <= t < func_va + func_sz):
                out.append(t)
    if insns and func_va is not None:
        last_m = insns[-1].mnemonic.split()[-1]
        if last_m not in ("ret", "retn", "retf", "iret", "iretd", "hlt", "int", "int3", "ud2", "jmp"):
            nxt = insns[-1].address + insns[-1].size
            if TEXT_LO <= nxt < TEXT_HI:
                out.append(nxt)
    return out


def _load_full_lifted_bounds(funcs, table_c_path, img, md):
    """Augment Launch_funcs.txt bounds with the 7,468 closure functions in dw8_lifted_table.c."""
    import re
    sys.path.insert(0, os.path.join(REPO, "tools", "lift"))
    from dw8_lift import estimate_span

    full = dict(funcs)
    if not table_c_path or not os.path.isfile(table_c_path):
        return full

    def read_va(va, n):
        off = va - IMAGE_BASE
        if off < 0 or off >= len(img):
            return b""
        return img[off:min(len(img), off + n)]

    rx = re.compile(r"\{\s*0x([0-9A-Fa-f]{8})u\s*,\s*(L_[0-9A-Fa-f]{8})\s*\}")
    with open(table_c_path, "r", encoding="utf-8") as f:
        for m in rx.finditer(f.read()):
            va = int(m.group(1), 16)
            if va not in full and TEXT_LO <= va < TEXT_HI:
                sz = estimate_span(md, read_va, va, TEXT_HI)
                if sz > 0:
                    full[va] = (sz, m.group(2))
    return full


def build_corpus(
    funcs,
    img,
    md,
    max_size,
    allow_mxcsr=False,
    allow_rep_string=False,
    require_flag_write=True,
    lifter=None,
    explicit_targets=None,
):
    """funcs: {va: (size, name)}. Returns list of (va, score, closure, meta_dict)."""
    active_skip = BASE_SKIP_MNEM if allow_mxcsr else SKIP_MNEM
    info = {}
    jt_cache = {}
    span_cache = {}

    def get_ir(va):
        if va in span_cache:
            return span_cache[va]
        sz = funcs.get(va, (0, ""))[0]
        if sz <= 0 or not (TEXT_LO <= va < TEXT_HI):
            span_cache[va] = ([], 0, set(), {})
            return span_cache[va]
        if lifter is not None:
            off = va - IMAGE_BASE
            insns, end_va, labels, jts = lifter.disasm_function_ir(img[off:off + sz], va)
            span_cache[va] = (insns, end_va - va, labels, jts)
        else:
            insns = disasm_func(img, va, sz, md)
            span_cache[va] = (insns, sz, set(), {})
        return span_cache[va]

    cand_vas = sorted(explicit_targets) if explicit_targets is not None else sorted(funcs.keys())

    # Pre-scan candidate VAs and any reachable .text callees
    to_inspect = collections.deque(cand_vas)
    inspected = set()
    while to_inspect:
        va = to_inspect.popleft()
        if va in inspected or va not in funcs or not (TEXT_LO <= va < TEXT_HI):
            continue
        inspected.add(va)
        insns, eff_sz, _labels, jts = get_ir(va)
        jt_cache[va] = jts
        for t in call_targets(insns, va, eff_sz, jts):
            if t in funcs and t not in inspected:
                to_inspect.append(t)

    for va in cand_vas:
        if va not in funcs or not (TEXT_LO <= va < TEXT_HI):
            continue
        insns, eff_sz, _labels, jts = get_ir(va)
        if not insns or eff_sz == 0:
            continue
        # Special case: the 18 mxcsr functions under --allow-mxcsr (13 CRT _libm_sse2_*
        # dispatchers take their pure-.text SSE2 fast path on in-domain inputs without
        # reaching cold _errmath IAT thunks). Collect all reachable pure-.text callees
        # up to depth 6 so their SSE2 fast-path callees are compiled into the harness.
        if allow_mxcsr and va in EXACT_18_MXCSR_VAS:
            closure = {va}
            work = [va]
            has_rep = False
            while work:
                cur = work.pop()
                cins, csz, _clab, cjts = get_ir(cur)
                for ins in cins:
                    mm = ins.mnemonic
                    if mm.startswith(("rep ", "repe ", "repz ", "repne ", "repnz ")):
                        has_rep = True
                for t in call_targets(cins, cur, csz, cjts):
                    if t in funcs and t not in closure:
                        # Skip adding callees that contain raw trap instructions if unreached,
                        # or add all liftable .text callees (DW8Lifter lifts all 25,901 cleanly!)
                        t_ins, _, _, _ = get_ir(t)
                        if any(ti.mnemonic in BASE_SKIP_MNEM for ti in t_ins):
                            continue
                        closure.add(t)
                        work.append(t)
            traits = _closure_sdm_traits(closure, get_ir)
            traits.update({"has_rep": has_rep, "has_mxcsr": True, "is_ldmxcsr": (va in LDMXCSR_4_VAS)})
            info[va] = (3, closure, traits)
            continue

        if eff_sz > max_size:
            continue

        # Classify using jump-table-aware purity check
        has_flag = False
        has_rep = False
        has_mxcsr = False
        score = 1
        direct_ok = True
        for ins in insns:
            m = ins.mnemonic
            if m in active_skip:
                direct_ok = False
                break
            if m in ("ldmxcsr", "stmxcsr"):
                has_mxcsr = True
                score = max(score, 3)
            if m.startswith(("rep ", "repe ", "repz ", "repne ", "repnz ")):
                base = m.split()[-1]
                if base in STRING_MNEM:
                    if not allow_rep_string:
                        direct_ok = False
                        break
                    has_rep = True
                    score = max(score, 3)
            if m == "call":
                op = ins.operands[0]
                if op.type != 2 or (op.imm & 0xFFFFFFFF) >= IAT_LO:
                    direct_ok = False
                    break
            elif m == "jmp":
                op = ins.operands[0]
                if op.type == 2:
                    if (op.imm & 0xFFFFFFFF) >= IAT_LO:
                        direct_ok = False
                        break
                elif ins.address not in jts:
                    direct_ok = False
                    break
            if m.startswith("lock "):
                if m[5:] not in LOCK_OK:
                    direct_ok = False
                    break
                score = 3
            if m in FLAG_WRITE:
                has_flag = True
            if is_x87(m) or m in ("div", "idiv") or m.startswith("cmpxchg"):
                score = 3
            elif m in ("imul", "mul"):
                score = max(score, 2)

        if not direct_ok:
            continue
        if require_flag_write and not has_flag and not has_mxcsr and not has_rep:
            continue

        closure = {va}
        work = [va]
        pure = True
        cl_rep = has_rep
        cl_mxcsr = has_mxcsr
        while work and pure:
            cur = work.pop()
            cins, csz, _clab, cjts = get_ir(cur)
            if not cins or csz > max_size:
                pure = False
                break
            for ins in cins:
                m = ins.mnemonic
                if m in active_skip:
                    pure = False
                    break
                if m in ("ldmxcsr", "stmxcsr"):
                    cl_mxcsr = True
                if m.startswith(("rep ", "repe ", "repz ", "repne ", "repnz ")):
                    base = m.split()[-1]
                    if base in STRING_MNEM:
                        if not allow_rep_string:
                            pure = False
                            break
                        cl_rep = True
                if m == "call":
                    op = ins.operands[0]
                    if op.type != 2 or (op.imm & 0xFFFFFFFF) >= IAT_LO:
                        pure = False
                        break
                elif m == "jmp":
                    op = ins.operands[0]
                    if op.type == 2:
                        if (op.imm & 0xFFFFFFFF) >= IAT_LO:
                            pure = False
                            break
                    elif ins.address not in cjts:
                        pure = False
                        break
            if not pure:
                break
            for t in call_targets(cins, cur, csz, cjts):
                if t not in funcs:
                    pure = False
                    break
                if t not in closure:
                    closure.add(t)
                    work.append(t)

        if pure:
            traits = _closure_sdm_traits(closure, get_ir)
            traits.update({"has_rep": cl_rep, "has_mxcsr": cl_mxcsr, "is_ldmxcsr": (va in LDMXCSR_4_VAS)})
            info[va] = (score, closure, traits)

    if explicit_targets is not None:
        # Preserve exact manifest order!
        seeds = [(va, info[va][0], info[va][1], info[va][2]) for va in explicit_targets if va in info]
    else:
        seeds = [(va, sc, cl, meta) for va, (sc, cl, meta) in info.items()]
        seeds.sort(key=lambda s: (-s[1], s[0]))
    return seeds


HARNESS_TEMPLATE = r"""
#define _POSIX_C_SOURCE 200809L
#include "cpu.h"
#include "cpu_fpu_ext.h"
#include "dw8_abi.h"
#include "mem.h"
#include "dispatch.h"
#include "dw8_hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "dw8_lifted_difftest_list.h"

#define DT_DECL(va) extern void L_##va(CPU *c);
LIFTED_FUNCS(DT_DECL)
#undef DT_DECL

#define DT_X(va) { 0x##va##u, L_##va },
const dw8_func_entry_t g_dw8_lifted_funcs[] = { LIFTED_FUNCS(DT_X) };
#undef DT_X
const uint32_t g_dw8_lifted_count =
    (uint32_t)(sizeof(g_dw8_lifted_funcs) / sizeof(g_dw8_lifted_funcs[0]));

void dw8_register_kernel32_shims(void) {}
void dw8_register_user32_gdi32_shims(void) {}
void dw8_register_advapi32_shell32_winmm_ole32_shims(void) {}
void dw8_register_steam_shims(void) {}
void dw8_register_vcomp_shims(void) {}
void dw8_register_d3d9_shims(void) {}
void dw8_register_dinput8_shims(void) {}

#define FS_HI     0x00010000u
#define TIB_LO    DW8_TIB_BASE
#define TIB_HI    DW8_TIB_END
#define STACK_LO  DW8_STACK_BASE
#define STACK_HI  DW8_STACK_END
#define HEAP_LO   DW8_HEAP_BASE
#define HEAP_HI   0x10300000u

#define CRT_SSE2_AVAIL_VA    0x00D2BD80u
#define CRT_USE_SSE2_MATH_VA 0x00D2BD88u

#define SENTINEL  0x00200000u
#define ESP0      0x0EE00000u

static uint32_t g_seed;
static uint64_t g_rng;

static uint32_t pattern32(uint32_t va) {
    return (va * 2654435761u) ^ 0x9E3779B9u ^ (g_seed * 0x85EBCA6Bu);
}

static uint32_t rng32(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 32);
}

static void fill_range(uint32_t lo, uint32_t hi) {
    for (uint32_t a = lo; a < hi; a += 4u) wr32(a, pattern32(a));
}

static uint8_t *snapshot(uint32_t lo, uint32_t len) {
    uint8_t *buf = (uint8_t *)malloc(len);
    if (!buf) { fprintf(stderr, "oom\n"); exit(3); }
    memcpy(buf, DW8_PTR(lo), len);
    return buf;
}

static void diff_range(const char *tag, uint32_t lo, const uint8_t *snap, uint32_t len) {
    const uint8_t *cur = (const uint8_t *)DW8_PTR(lo);
    if (memcmp(snap, cur, len) == 0) return;
    const uint32_t step = 4096u;
    for (uint32_t base_i = 0; base_i < len; base_i += step) {
        uint32_t blk = (base_i + step <= len) ? step : (len - base_i);
        if (memcmp(snap + base_i, cur + base_i, blk) == 0) continue;
        for (uint32_t i = base_i; i + 4u <= base_i + blk; i += 4u) {
            uint32_t oldv, newv;
            memcpy(&oldv, snap + i, 4);
            memcpy(&newv, cur + i, 4);
            if (oldv != newv)
                printf("MEMDIFF %s %08X %08X %08X\n", tag, lo + i, oldv, newv);
        }
    }
}

static uint32_t g_test_hook_hits = 0u;
static void test_dispatch_hook_fn(CPU *c) {
    g_test_hook_hits++;
    c->eax = 0xCAFEBABEu;
    c->esp += 4u;
}

static int run_crt_and_hook_selftest(void) {
    if (dw8_mem_init() != 0) return 10;
    if (dw8_mem_commit(TIB_LO, 0x80000000u - TIB_LO, DW8_PROT_RWX) != 0) return 11;
    if (dw8_dispatch_init() != 0) return 12;

    uint32_t buf_a = HEAP_LO + 0x1000u;
    uint32_t buf_b = HEAP_LO + 0x2000u;
    for (uint32_t i = 0; i < 64u; ++i) wr8(buf_a + i, (uint8_t)(0x40u + i));

    CPU c;
    memset(&c, 0, sizeof(c));
    c.esp = ESP0 - 16u;
    wr32(c.esp + 0u, 0x0EFFFFF0u);
    wr32(c.esp + 4u, buf_b);
    wr32(c.esp + 8u, buf_a);
    wr32(c.esp + 12u, 32u);
    dw8_crt_native_memcpy(&c);
    if (c.eax != buf_b || c.esp != ESP0 - 12u) return 13;
    for (uint32_t i = 0; i < 32u; ++i) {
        if (rd8(buf_b + i) != (uint8_t)(0x40u + i)) return 14;
    }

    c.esp = ESP0 - 16u;
    wr32(c.esp + 0u, 0x0EFFFFF0u);
    wr32(c.esp + 4u, buf_b + 4u);
    wr32(c.esp + 8u, buf_b);
    wr32(c.esp + 12u, 16u);
    dw8_crt_native_memmove(&c);
    if (c.eax != buf_b + 4u) return 15;
    for (uint32_t i = 0; i < 16u; ++i) {
        if (rd8(buf_b + 4u + i) != (uint8_t)(0x40u + i)) return 16;
    }

    c.esp = ESP0 - 16u;
    wr32(c.esp + 0u, 0x0EFFFFF0u);
    wr32(c.esp + 4u, buf_b);
    wr32(c.esp + 8u, 0x5Au);
    wr32(c.esp + 12u, 24u);
    dw8_crt_native_memset(&c);
    if (c.eax != buf_b) return 17;
    for (uint32_t i = 0; i < 24u; ++i) {
        if (rd8(buf_b + i) != 0x5Au) return 18;
    }

    uint32_t probe_va = g_dw8_lifted_funcs[0].va;
    if (dw8_dispatch_find_lifted(probe_va) != g_dw8_lifted_funcs[0].fn) return 19;
    dw8_lifted_fn orig_p = dw8_dispatch_find_lifted(probe_va);
    if (dw8_register_hook("difftest_probe", probe_va, test_dispatch_hook_fn, &orig_p) != 0) return 20;
    unsetenv("DW8_FORCE_ORIG");
    c.esp = ESP0;
    wr32(c.esp, 0x0EFFFFF0u);
    dispatch(&c, probe_va);
    if (g_test_hook_hits != 1u || c.eax != 0xCAFEBABEu) return 21;
    if (dw8_dispatch_find_lifted(probe_va) != g_dw8_lifted_funcs[0].fn) return 22;
    dw8_hooks_reset();
    return 0;
}

int main(int argc, char **argv) {
    uint32_t target_va = 0;
    const char *image_path = NULL;
    int test_crt_force_orig = 0;
    int profile = 0;
    g_seed = 1;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--test-crt-force-orig"))
            test_crt_force_orig = 1;
        else if (!strcmp(argv[i], "--va") && i + 1 < argc)
            target_va = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)
            g_seed = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--profile") && i + 1 < argc)
            profile = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--image") && i + 1 < argc)
            image_path = argv[++i];
        else {
            fprintf(stderr, "usage: %s --va 0xADDR --seed N [--profile P] --image img.bin\n", argv[0]);
            return 2;
        }
    }
    if (test_crt_force_orig) {
        int rc = run_crt_and_hook_selftest();
        if (rc != 0) {
            fprintf(stderr, "run_crt_and_hook_selftest failed rc=%d\n", rc);
            return rc;
        }
        printf("[PASS] CRT DW8_FORCE_ORIG=1 & dispatch hook selftest\n");
        return 0;
    }
    if (!target_va || !image_path) { fprintf(stderr, "missing --va/--image\n"); return 2; }

    if (dw8_mem_init() != 0) { fprintf(stderr, "dw8_mem_init failed\n"); return 3; }
    if (dw8_mem_commit(TIB_LO, 0x80000000u - TIB_LO, DW8_PROT_RWX) != 0) {
        fprintf(stderr, "dw8_mem_commit(<2GiB) failed\n"); return 3;
    }
    if (mprotect(g_dw8_mem_base + 0x80000000ULL, 0x80000000ULL, PROT_READ | PROT_WRITE) != 0) {
        fprintf(stderr, "mprotect upper 2GiB failed\n"); return 3;
    }

    FILE *f = fopen(image_path, "rb");
    if (!f) { perror("image"); return 3; }
    fseek(f, 0, SEEK_END);
    long isz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *img = (uint8_t *)malloc((size_t)isz);
    if (!img || fread(img, 1, (size_t)isz, f) != (size_t)isz) { fprintf(stderr, "read image\n"); return 3; }
    fclose(f);
    memcpy(DW8_PTR(DW8_IMAGE_BASE), img, (size_t)isz);
    uint32_t img_lo = DW8_IMAGE_BASE, img_len = (uint32_t)isz;

    fill_range(TIB_LO, TIB_HI);
    fill_range(STACK_LO, STACK_HI);
    fill_range(HEAP_LO, HEAP_HI);

    CPU c;
    memset(&c, 0, sizeof c);
    g_rng = g_seed ? (uint64_t)g_seed : 1u;
    c.eax = rng32(); c.ecx = rng32(); c.edx = rng32(); c.ebx = rng32();
    c.ebp = rng32(); c.esi = rng32(); c.edi = rng32();
    c.eip = target_va;
    c.cf = c.zf = c.sf = c.of = c.pf = c.af = c.df = 0;
    c.fpu_top = 0; c.fpu_sw = 0; c.fpu_cw_xor = 0; c.mxcsr_xor = 0;
    c.fs_base = TIB_LO;
    c.cs = c.ds = c.es = c.fs = c.gs = c.ss = 0x23;
    c.esp = ESP0;
    wr16(SENTINEL, 0xFEEBu);
    wr32(ESP0, SENTINEL);
    for (uint32_t i = 1; i <= 16u; ++i)
        wr32(ESP0 + 4u * i, pattern32(ESP0 + 4u * i) ^ 0xA5A5A5A5u);

    if (profile == 1) {
        memset(DW8_PTR(HEAP_LO + 0x40000u), 0, 0x80000u);
        for (uint32_t off = 0u; off < 0x10000u; off += 16u) {
            uint32_t abase = HEAP_LO + 0xA0000u + (off & 0xFF0u);
            wr32(HEAP_LO + 0x90000u + off + 0u,  abase);
            wr32(HEAP_LO + 0x90000u + off + 4u,  abase + 16u);
            wr32(HEAP_LO + 0x90000u + off + 8u,  abase + 32u);
            wr32(HEAP_LO + 0x90000u + off + 12u, abase + 64u);
        }
        c.ecx = HEAP_LO + 0x40000u + ((c.ecx & 0x1Fu) * 256u);
        c.esi = HEAP_LO + 0x48000u + ((c.esi & 0x1Fu) * 256u);
        c.edi = HEAP_LO + 0x50000u + ((c.edi & 0x1Fu) * 256u);
        c.ebp = STACK_LO + 0x400000u;
        uint32_t arg0_p = HEAP_LO + 0x58000u + ((c.eax & 0x1Fu) * 256u);
        uint32_t arg1_p = HEAP_LO + 0x60000u + ((c.edx & 0x1Fu) * 256u);
        uint32_t ptrs[5] = { c.ecx, c.esi, c.edi, arg0_p, arg1_p };
        for (int pi = 0; pi < 5; ++pi) {
            for (uint32_t sub = 0u; sub < 128u; sub += 16u) {
                uint32_t bptr = HEAP_LO + 0x90000u + (uint32_t)(pi * 512) + sub;
                wr32(ptrs[pi] + sub + 0u,  bptr);
                wr32(ptrs[pi] + sub + 4u,  bptr + 16u);
                wr32(ptrs[pi] + sub + 8u,  bptr + 32u);
                wr32(ptrs[pi] + sub + 12u, bptr + 64u);
            }
        }
        wr32(ESP0 + 4u,  arg0_p);
        wr32(ESP0 + 8u,  arg1_p);
        wr32(ESP0 + 12u, (c.ebx & 0x07u) + 1u);
        wr32(ESP0 + 16u, (c.eax & 0x03u) + 1u);
        wr32(ESP0 + 20u, (c.edx & 0x03u) + 1u);
    } else if (profile == 2) {
        /* Bounded rep string profile: 4..35 elements inside [HEAP_LO, HEAP_HI) */
        c.ecx = (c.ecx & 0x1Fu) + 4u;
        c.esi = HEAP_LO + 0x10000u + ((c.esi & 0xFFu) * 32u);
        c.edi = HEAP_LO + 0x20000u + ((c.edi & 0xFFu) * 32u);
        c.ebp = STACK_LO + 0x400000u;
        wr32(ESP0 + 4u,  c.edi);
        wr32(ESP0 + 8u,  c.esi);
        wr32(ESP0 + 12u, c.ecx);
        wr32(ESP0 + 16u, (c.eax & 0xFFu));
    } else if (profile == 3) {
        /* In-domain CRT SSE2 / x87 math & L_005BC438 / L_005C6582 profile */
        wr32(CRT_SSE2_AVAIL_VA, 1u);
        wr32(CRT_USE_SSE2_MATH_VA, 1u);
        uint64_t d0 = 0x3FD8000000005FC0ULL | ((uint64_t)(g_seed & 0xFFu) << 40);
        uint64_t d1 = 0x3FE4000010040000ULL | ((uint64_t)((g_seed >> 4) & 0xFFu) << 40);
        wr64(ESP0 + 4u,  d0);
        wr64(ESP0 + 12u, d1);
        c.xmm[0].u64[0] = d0; c.xmm[0].u64[1] = 0ULL;
        c.xmm[1].u64[0] = d1; c.xmm[1].u64[1] = 0ULL;
        c.ebp = STACK_LO + 0x400000u;
    } else if (profile == 4) {
        /* Mid-frame __SEH_epilog4 ldmxcsr continuation profile (L_005BC481 / 493 / 49C) */
        wr32(CRT_SSE2_AVAIL_VA, 1u);
        wr32(CRT_USE_SSE2_MATH_VA, 1u);
        c.ebp = ESP0 - 4u;
        c.esp = ESP0 - 0x28u;
        wr32(ESP0 - 0x14u, 0xFFFFFFFFu);     /* [ebp - 0x10] saved FS:[0] */
        wr32(ESP0 - 4u, STACK_LO + 0x400000u); /* saved outer ebp */
        wr32(ESP0 + 0u, SENTINEL);           /* outer return address popped after leave */
        wr32(ESP0 + 4u, 0x00005FC0u);        /* [ebp + 8] MXCSR operand (RC=2 UPWARD | DAZ=1) */
    } else if (profile == 5) {
        /* CRT _CI* x87 ST(0)=0.375, ST(1)=0.625 in-domain profile (TOP=6) */
        wr32(CRT_SSE2_AVAIL_VA, 1u);
        wr32(CRT_USE_SSE2_MATH_VA, 1u);
        uint64_t d0 = 0x3FD8000000000000ULL; /* 0.375 */
        uint64_t d1 = 0x3FE4000000000000ULL; /* 0.625 */
        wr64(ESP0 + 4u,  d0);
        wr64(ESP0 + 12u, d1);
        c.fpu_top = 6;
        c.fpu_sw = (6u << 11);
        memcpy(&c.st[6], &d0, 8);
        memcpy(&c.st[7], &d1, 8);
        c.ebp = STACK_LO + 0x400000u;
    } else if (profile == 6) {
        /* Shared-epilogue / mid-block closure continuation profile & small-int args */
        memset(DW8_PTR(HEAP_LO + 0x40000u), 0, 0x80000u);
        c.eax = HEAP_LO + 0x40000u;
        c.ecx = HEAP_LO + 0x48000u;
        c.edx = HEAP_LO + 0x50000u;
        c.ebx = HEAP_LO + 0x58000u;
        c.esi = HEAP_LO + 0x60000u;
        c.edi = HEAP_LO + 0x68000u;
        c.ebp = ESP0 + 0x40u;
        for (uint32_t k = 0u; k <= 24u; ++k) {
            wr32(ESP0 + 4u * k, SENTINEL);
        }
        wr32(ESP0 + 0x30u, 0xFFFFFFFFu);          /* [ebp - 0x10] saved FS:[0] */
        wr32(ESP0 + 0x40u, STACK_LO + 0x400000u); /* [ebp] saved outer ebp */
    } else if (profile == 7) {
        /* Pointer arg0 + small integer dims/counts in arg1..arg3 & scratch regs */
        memset(DW8_PTR(HEAP_LO + 0x40000u), 0, 0x80000u);
        c.ecx = HEAP_LO + 0x40000u;
        c.esi = 8u;
        c.edi = HEAP_LO + 0x50000u;
        c.eax = HEAP_LO + 0x60000u;
        c.edx = 2u;
        c.ebx = 4u;
        c.ebp = STACK_LO + 0x400000u;
        wr32(c.ecx + 0u, HEAP_LO + 0x70000u);
        wr32(c.ecx + 4u, HEAP_LO + 0x74000u);
        wr32(c.ecx + 8u, 4u);
        wr32(ESP0 + 4u,  HEAP_LO + 0x78000u);
        wr32(ESP0 + 8u,  4u);
        wr32(ESP0 + 12u, 2u);
        wr32(ESP0 + 16u, 1u);
    } else if (profile == 8) {
        /* Koei register-ABI / serializer / .bss table singleton / multi-ptr args profile */
        memset(DW8_PTR(HEAP_LO + 0x40000u), 0, 0x2A0000u);
        for (uint32_t b = 0u; b < 8u; ++b) {
            uint32_t b_va = HEAP_LO + 0x200000u + b * 0x18000u;
            for (uint32_t off = 0u; off < 128u; off += 4u) {
                wr32(b_va + off, HEAP_LO + 0x2C0000u + off * 16u);
            }
        }
        for (uint32_t k = 0u; k < 256u; ++k) {
            uint32_t gva = 0x00AAEF00u + 4u * k;
            if (rd32(gva) == 0u) {
                wr32(gva, HEAP_LO + 0x200000u + (k & 7u) * 0x18000u);
            }
        }
        uint32_t p8[14];
        for (int pi = 0; pi < 14; ++pi) {
            p8[pi] = HEAP_LO + 0x40000u + (uint32_t)(pi * 0x10000);
            for (uint32_t off = 0u; off < 128u; off += 4u) {
                wr32(p8[pi] + off, HEAP_LO + 0x120000u + (uint32_t)(pi * 0x10000) + off * 16u);
            }
        }
        c.eax = p8[0];
        c.ecx = p8[1];
        c.edx = p8[2];
        c.ebx = p8[3];
        c.esi = p8[4];
        c.edi = p8[5];
        c.ebp = STACK_LO + 0x400000u;
        for (int k = 0; k < 8; ++k) {
            wr32(ESP0 + 4u * (uint32_t)(k + 1), p8[6 + k]);
        }
    } else if (profile == 9) {
        /* Register heap pointers + small integer stack args */
        memset(DW8_PTR(HEAP_LO + 0x40000u), 0, 0x180000u);
        c.eax = HEAP_LO + 0x40000u;
        c.ecx = HEAP_LO + 0x80000u;
        c.edx = 2u;
        c.ebx = HEAP_LO + 0xC0000u;
        c.esi = HEAP_LO + 0x100000u;
        c.edi = HEAP_LO + 0x140000u;
        c.ebp = STACK_LO + 0x400000u;
        wr32(ESP0 + 4u,  16u);
        wr32(ESP0 + 8u,  4u);
        wr32(ESP0 + 12u, 2u);
        wr32(ESP0 + 16u, 1u);
        wr32(ESP0 + 20u, 1u);
    } else if (profile == 10) {
        /* Small loop-count ECX=4, EDX=2 + heap pointer EAX/EBX/ESI/EDI */
        memset(DW8_PTR(HEAP_LO + 0x40000u), 0, 0x100000u);
        c.eax = HEAP_LO + 0x40000u;
        c.ecx = 4u;
        c.edx = 2u;
        c.ebx = HEAP_LO + 0x60000u;
        c.esi = HEAP_LO + 0x80000u;
        c.edi = HEAP_LO + 0xA0000u;
        c.ebp = STACK_LO + 0x400000u;
    } else if (profile == 11) {
        /* Mid-frame loop-body / loop-tail continuation profile (ZF=1, [esp+0x10]=1, KoeiStream GPRs) */
        memset(DW8_PTR(HEAP_LO + 0x40000u), 0, 0x1C0000u);
        uint32_t p11[6];
        for (int pi = 0; pi < 6; ++pi) {
            p11[pi] = HEAP_LO + 0x40000u + (uint32_t)(pi * 0x10000);
            for (uint32_t off = 0u; off < 128u; off += 4u) {
                wr32(p11[pi] + off, HEAP_LO + 0x100000u + (uint32_t)(pi * 0x10000) + off * 16u);
            }
        }
        c.eax = p11[0];
        c.ecx = p11[1];
        c.edx = p11[2];
        c.ebx = p11[3];
        c.esi = p11[4];
        c.edi = p11[5];
        c.ebp = ESP0 + 0x40u;
        c.zf  = 1u;
        for (uint32_t k = 0u; k <= 24u; ++k) {
            wr32(ESP0 + 4u * k, SENTINEL);
        }
        wr32(ESP0 + 0x10u, 1u);                   /* 1-iteration outer loop counter [esp+0x10] */
        wr32(ESP0 + 0x18u, 1u);                   /* 1-iteration outer loop counter [esp+0x18] */
        wr32(ESP0 + 0x30u, 0xFFFFFFFFu);          /* [ebp - 0x10] saved FS:[0] */
        wr32(ESP0 + 0x40u, STACK_LO + 0x400000u); /* [ebp] saved outer ebp */
    } else if (profile == 12) {
        /* Shared-epilogue loop-tail continuation profile (ZF=1 + all stack slots SENTINEL) */
        memset(DW8_PTR(HEAP_LO + 0x40000u), 0, 0x80000u);
        c.eax = HEAP_LO + 0x40000u;
        c.ecx = HEAP_LO + 0x48000u;
        c.edx = HEAP_LO + 0x50000u;
        c.ebx = HEAP_LO + 0x58000u;
        c.esi = HEAP_LO + 0x60000u;
        c.edi = HEAP_LO + 0x68000u;
        c.ebp = ESP0 + 0x40u;
        c.zf  = 1u;
        for (uint32_t k = 0u; k <= 24u; ++k) {
            wr32(ESP0 + 4u * k, SENTINEL);
        }
        wr32(ESP0 + 0x30u, 0xFFFFFFFFu);          /* [ebp - 0x10] saved FS:[0] */
        wr32(ESP0 + 0x40u, STACK_LO + 0x400000u); /* [ebp] saved outer ebp */
    }

    uint8_t *s_img = snapshot(img_lo, img_len);
    uint8_t *s_tib = snapshot(TIB_LO, TIB_HI - TIB_LO);
    uint8_t *s_stk = snapshot(STACK_LO, STACK_HI - STACK_LO);
    uint8_t *s_hp  = snapshot(HEAP_LO, HEAP_HI - HEAP_LO);

    if (dw8_dispatch_init() != 0) { fprintf(stderr, "dispatch init failed\n"); return 3; }
    dw8_lifted_fn fn = NULL;
    for (uint32_t i = 0; i < g_dw8_lifted_count; ++i)
        if (g_dw8_lifted_funcs[i].va == target_va) { fn = g_dw8_lifted_funcs[i].fn; break; }
    if (!fn) { fprintf(stderr, "va 0x%08X not in table\n", target_va); return 4; }

    fn(&c);

    printf("REG eax=%08X\n", c.eax);
    printf("REG ecx=%08X\n", c.ecx);
    printf("REG edx=%08X\n", c.edx);
    printf("REG ebx=%08X\n", c.ebx);
    printf("REG esp=%08X\n", c.esp);
    printf("REG ebp=%08X\n", c.ebp);
    printf("REG esi=%08X\n", c.esi);
    printf("REG edi=%08X\n", c.edi);
    printf("FLAGS cf=%u zf=%u sf=%u of=%u pf=%u af=%u df=%u\n",
           c.cf, c.zf, c.sf, c.of, c.pf, c.af, c.df);
    for (int i = 0; i < 8; ++i) {
        uint64_t b; memcpy(&b, &c.st[i], 8);
        printf("X87 st%d=%016llX\n", i, (unsigned long long)b);
    }
    printf("X87 top=%d sw=%04X\n", c.fpu_top, c.fpu_sw);
    for (int i = 0; i < 8; ++i)
        printf("XMM%d=%08X%08X%08X%08X\n", i,
               c.xmm[i].u32[0], c.xmm[i].u32[1], c.xmm[i].u32[2], c.xmm[i].u32[3]);
    printf("MXCSR xor=%08X val=%04X\n", c.mxcsr_xor, cpu_get_mxcsr(&c));
    diff_range("img", img_lo, s_img, img_len);
    diff_range("tib", TIB_LO, s_tib, TIB_HI - TIB_LO);
    diff_range("stk", STACK_LO, s_stk, STACK_HI - STACK_LO);
    diff_range("hp", HEAP_LO, s_hp, HEAP_HI - HEAP_LO);
    printf("DONE\n");
    free(s_img); free(s_tib); free(s_stk); free(s_hp); free(img);
    return 0;
}
"""


def _emit_dw8_corpus_c(
    targets,
    pe_path,
    funcs_txt,
    out_dir,
    prefix,
    list_h,
    optimized=True,
    hot_abi=False,
    x87_strict=False,
):
    sys.path.insert(0, os.path.join(REPO, "tools", "lift"))
    sys.path.insert(0, os.path.join(REPO, "third_party", "pcrecomp", "tools", "lift"))
    import pefile
    import lift32_cpu
    from lift32_cpu import load_bounds
    from dw8_lift import (
        ALL_FLAGS,
        CRT_DIRECT_OVERRIDES,
        DIRECT_CALL_WRAPPERS,
        DW8Lifter,
        estimate_span,
        parse_relocs_and_iat,
    )
    from dw8_opt_pass import rewrite_indirect_inline_caches, solve_interproc_eflags_scc

    pe = pefile.PE(pe_path, fast_load=True)
    image_base = pe.OPTIONAL_HEADER.ImageBase
    image_size = pe.OPTIONAL_HEADER.SizeOfImage
    lift32_cpu.IMAGE_BASE = image_base

    flat_img = bytearray(image_size)
    for sec in pe.sections:
        rva = sec.VirtualAddress
        raw = sec.get_data()
        if rva + len(raw) <= image_size:
            flat_img[rva:rva + len(raw)] = raw
    flat_bytes = bytes(flat_img)

    def read_va(va, n):
        off = va - image_base
        if off < 0 or off >= image_size:
            return b""
        return flat_bytes[off:min(image_size, off + n)]

    reloc_vas, iat_slot_vas = parse_relocs_and_iat(pe, image_base, image_size)
    bounds = load_bounds(funcs_txt)

    lifter = DW8Lifter(
        pe_path,
        image_base,
        image_size,
        read_va,
        enable_peephole=optimized,
        enable_tbaa=optimized,
        enable_ssa=optimized,
        enable_switch=optimized,
        enable_hot_abi=(optimized and hot_abi),
        x87_strict=x87_strict,
    )
    lifter.reloc_vas = reloc_vas
    lifter.iat_slot_vas = iat_slot_vas
    lifter.code_lo = TEXT_LO
    lifter.code_hi = TEXT_HI

    ir_map = {}
    for va in targets:
        if va in CRT_DIRECT_OVERRIDES:
            ir_map[va] = ([], va, set(), {})
            continue
        sz = bounds.get(va, 0) or estimate_span(lifter.md, read_va, va, TEXT_HI)
        if not sz:
            continue
        code = read_va(va, sz)
        ir_map[va] = lifter.disasm_function_ir(code, va)

    if optimized:
        _eli, rlo, _mk, _stats = solve_interproc_eflags_scc(
            lifter, ir_map, set(targets), iat_slot_vas, CRT_DIRECT_OVERRIDES, DIRECT_CALL_WRAPPERS
        )
    else:
        rlo = {va: ALL_FLAGS for va in ir_map}

    sorted_vas = sorted(ir_map)
    n_shards = min(8, max(1, (len(sorted_vas) + 299) // 300))
    shard_size = (len(sorted_vas) + n_shards - 1) // n_shards

    decls_h = os.path.join(out_dir, f"{prefix}_decls.h")
    with open(decls_h, "w", encoding="utf-8", newline="\n") as f:
        f.write('#include "cpu.h"\n')
        f.write("extern void dw8_crt_native_memcpy(CPU *c);\n")
        f.write("extern void dw8_crt_native_memmove(CPU *c);\n")
        f.write("extern void dw8_crt_native_memset(CPU *c);\n")
        for wfn in sorted(set(DIRECT_CALL_WRAPPERS.values())):
            f.write(f"extern void {wfn}(CPU *c);\n")
        for va in sorted_vas:
            f.write(f"extern void L_{va:08X}(CPU *c);\n")

    shard_files = []
    for s_idx in range(n_shards):
        batch = sorted_vas[s_idx * shard_size:(s_idx + 1) * shard_size]
        if not batch:
            continue
        parts = [
            "#define DW8_USE_LOCAL_MEM 1",
            '#include "cpu.h"',
            '#include "cpu_fpu_ext.h"',
            '#include "dw8_abi.h"',
            f'#include "{prefix}_decls.h"',
            "",
        ]
        for va in batch:
            insns, end, labels, jumptables = ir_map[va]
            if optimized:
                body = lifter.emit_function_ir(va, end, insns, labels, jumptables, ret_live_out=rlo[va])
            elif va in CRT_DIRECT_OVERRIDES:
                body = lifter.emit_function_ir(va, end, insns, labels, jumptables, ret_live_out=ALL_FLAGS)
            else:
                lifter.func_start, lifter.func_end = va, end
                lifter.jumptables = jumptables
                b = [
                    f"void L_{va:08X}(CPU * __restrict c)",
                    "{",
                    "    uint8_t * const _dw8_m = DW8_MEM_BASE_PTR;",
                    "    (void)_dw8_m;",
                ]
                for ins in insns:
                    if ins.address in labels:
                        b.append(f"L_{ins.address:08X}:")
                    for line in lifter.translate(ins, labels):
                        b.append(f"    {line:<60} /* {ins.address:08X}: {ins.mnemonic} {ins.op_str} */")
                last = insns[-1].mnemonic.split()[-1] if insns else None
                if last not in ("ret", "retn", "retf", "iret", "iretd", "hlt", "int", "int3", "ud2", "jmp"):
                    nxt = insns[-1].address + insns[-1].size if insns else end
                    b.append(f"    dispatch(c, 0x{nxt:08X}u); return;")
                b.append("}")
                body = "\n".join(b)
            parts.append(body)
            parts.append("")

        text = "\n".join(parts)
        if optimized:
            text = rewrite_indirect_inline_caches(text)

        shard_c = os.path.join(out_dir, f"{prefix}_{s_idx:02d}.c")
        with open(shard_c, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        shard_files.append(shard_c)

    with open(list_h, "w", encoding="utf-8", newline="\n") as f:
        f.write("#define LIFTED_FUNCS(X) \\\n")
        for va in sorted_vas:
            f.write(f"    X({va:08X}) \\\n")
        f.write("\n")

    return shard_files


def _compile_harness(harness_c, gen_c_files, exe, work, opt_flags=None, runtime_core_dir=None):
    cc = "/usr/bin/clang" if os.path.exists("/usr/bin/clang") else "clang"
    extra = opt_flags if opt_flags else ["-O1", "-g"]
    core_inc = runtime_core_dir if runtime_core_dir else os.path.join(REPO, "runtime", "core")
    inc_flags = [
        "-Wno-unused-label",
        "-Wno-unused-variable",
        "-Wno-parentheses-equality",
        "-I" + core_inc,
        "-I" + os.path.join(REPO, "runtime", "core"),
        "-I" + os.path.join(REPO, "runtime", "hooks"),
        "-I" + os.path.join(REPO, "runtime", "sim"),
        "-I" + os.path.join(REPO, "runtime", "win32"),
        "-I" + os.path.join(REPO, "runtime", "d3d9_bridge"),
        "-I" + work,
    ]
    rt_srcs = [
        harness_c,
        os.path.join(REPO, "runtime", "core", "mem.c"),
        os.path.join(REPO, "runtime", "core", "dispatch.c"),
        os.path.join(REPO, "runtime", "hooks", "dw8_hooks.c"),
        os.path.join(REPO, "runtime", "sim", "y700_sim.c"),
        os.path.join(REPO, "runtime", "win32", "seh_unwinder.c"),
        os.path.join(REPO, "runtime", "d3d9_bridge", "y700_glyphs.c"),
    ]
    all_srcs = list(gen_c_files) + rt_srcs
    obj_files = []

    def compile_one(idx_src):
        idx, src = idx_src
        obj = os.path.join(work, f"{os.path.basename(exe)}_{idx:02d}.o")
        cmd = [cc, "-std=c11"] + extra + inc_flags + ["-c", src, "-o", obj]
        r = subprocess.run(cmd, capture_output=True, text=True)
        return obj, r

    with ThreadPoolExecutor(max_workers=min(12, len(all_srcs))) as pool:
        for obj, r in pool.map(compile_one, enumerate(all_srcs)):
            if r.returncode != 0:
                sys.stderr.write(r.stdout + r.stderr)
                raise SystemExit("compile failed: " + exe)
            obj_files.append(obj)

    link_cmd = [cc] + obj_files + ["-o", exe, "-lm", "-lpthread"]
    rl = subprocess.run(link_cmd, capture_output=True, text=True)
    if rl.returncode != 0:
        sys.stderr.write(rl.stdout + rl.stderr)
        raise SystemExit("link failed: " + exe)
    return exe


# ---------------------------------------------------------------- lift+build
def lift_and_build(
    seeds,
    closure,
    pe_path,
    funcs_txt,
    work,
    compare_orig=False,
    hot_abi=False,
    x87_strict=False,
    runtime_core_dir=None,
):
    targets = sorted(set(list(seeds) + list(closure)))
    harness_c = os.path.join(work, "difftest_harness.c")
    with open(harness_c, "w", encoding="utf-8", newline="\n") as f:
        f.write(HARNESS_TEMPLATE)

    list_h = os.path.join(work, "dw8_lifted_difftest_list.h")
    opt_shards = _emit_dw8_corpus_c(
        targets, pe_path, funcs_txt, work, "difftest_opt", list_h,
        optimized=True, hot_abi=hot_abi, x87_strict=x87_strict,
    )
    exe_opt = _compile_harness(
        harness_c, opt_shards, os.path.join(work, "difftest_harness_opt"), work,
        runtime_core_dir=runtime_core_dir,
    )

    exe_orig = None
    if compare_orig:
        orig_shards = _emit_dw8_corpus_c(
            targets, pe_path, funcs_txt, work, "difftest_orig", list_h,
            optimized=False, hot_abi=False, x87_strict=False,
        )
        exe_orig = _compile_harness(
            harness_c, orig_shards, os.path.join(work, "difftest_harness_orig"), work,
            runtime_core_dir=runtime_core_dir,
        )

    return exe_opt, exe_orig


# ---------------------------------------------------------------- harness run
def run_harness(exe, va, seed, image_bin, profile=0, timeout_s=3.0):
    try:
        r = subprocess.run(
            [exe, "--va", "0x%08X" % va, "--seed", str(seed), "--profile", str(profile), "--image", image_bin],
            capture_output=True,
            text=True,
            timeout=timeout_s,
        )
    except subprocess.TimeoutExpired:
        return None, "timeout"
    if r.returncode != 0:
        return None, r.stderr.strip()
    st = {"gpr": {}, "flags": {}, "x87": {}, "xmm": {}, "mxcsr_xor": 0, "mxcsr": 0x1F80, "mem": []}
    for line in r.stdout.splitlines():
        p = line.split()
        if not p:
            continue
        if p[0] == "REG":
            st["gpr"][p[1].split("=")[0]] = int(p[1].split("=")[1], 16)
        elif p[0] == "FLAGS":
            for kv in p[1:]:
                k, v = kv.split("=")
                st["flags"][k] = int(v)
        elif p[0] == "X87" and p[1].startswith("st") and "=" in p[1]:
            k, v = p[1].split("=")
            st["x87"][k] = int(v, 16)
        elif p[0] == "X87" and p[1].startswith("top="):
            st["x87"]["top"] = int(p[1].split("=")[1])
            st["x87"]["sw"] = int(p[2].split("=")[1], 16)
        elif p[0].startswith("XMM"):
            tok, _, hexs = p[0].partition("=")
            idx = int(tok[3:])
            st["xmm"][idx] = [int(hexs[i:i + 8], 16) for i in range(0, 32, 8)]
        elif p[0] == "MXCSR":
            for kv in p[1:]:
                k, v = kv.split("=")
                if k == "xor":
                    st["mxcsr_xor"] = int(v, 16)
                elif k == "val":
                    st["mxcsr"] = int(v, 16)
        elif p[0] == "MEMDIFF":
            st["mem"].append((p[1], int(p[2], 16), int(p[3], 16), int(p[4], 16)))
    return st, None


# ---------------------------------------------------------------- unicorn run
def build_stub(preload_x87_pair=False):
    """Return (code_bytes, entry_or_none, stop_ret_va, drain_start_va, drain_end_va).
    First emu_start stops at STUB (`jmp $`) BEFORE fnstsw clobbers AX;
    second emu_start executes the x87 drain starting at STUB+0x800 so [STUB, STUB+0x800)
    matches C's `wr16(SENTINEL, 0xFEEBu)` + zeroed bytes bit-for-bit."""
    s = bytearray(0x800)
    s[0] = 0xEB
    s[1] = 0xFE                                                # STUB+0: jmp $ (ret target)
    drain_start = STUB + len(s)
    s += bytes([0xDF, 0xE0])                                   # fnstsw ax
    s += bytes([0x66, 0xA3]) + struct.pack("<I", STUB + 0x1000)
    for i in range(8):
        s += bytes([0xDD, 0x1D]) + struct.pack("<I", STUB + 0x1010 + 8 * i)
    drain_end = STUB + len(s)
    s += bytes([0xEB, 0xFE])                                   # jmp $
    pre_start = None
    if preload_x87_pair:
        pre_start = STUB + len(s)
        # fld qword ptr [STUB + 0x1088] (0.625 -> ST(1))
        s += bytes([0xDD, 0x05]) + struct.pack("<I", STUB + 0x1088)
        # fld qword ptr [STUB + 0x1080] (0.375 -> ST(0), TOP=6)
        s += bytes([0xDD, 0x05]) + struct.pack("<I", STUB + 0x1080)
        s += bytes([0xEB, 0xFE])                               # jmp $
    return bytes(s), pre_start, STUB, drain_start, drain_end


def build_fill(lo, hi, seed):
    """pattern32 fill buffer for [lo, hi) - built once per run, reused per seed."""
    buf = bytearray(hi - lo)
    for a in range(lo, hi, 4):
        struct.pack_into("<I", buf, a - lo, pattern32(a, seed))
    return bytes(buf)


def _make_x86_seg_desc(base, limit_units, access, flags=0xC):
    limit = limit_units & 0xFFFFF
    lo = ((base & 0xFFFF) << 16) | (limit & 0xFFFF)
    hi = (
        (base & 0xFF000000)
        | ((flags & 0xF) << 20)
        | (limit & 0xF0000)
        | ((access & 0xFF) << 8)
        | ((base >> 16) & 0xFF)
    )
    return struct.pack("<II", lo, hi)


_GDT_BYTES = (
    struct.pack("<Q", 0)
    + _make_x86_seg_desc(0x00000000, 0xFFFFF, 0x9B, 0xC)
    + _make_x86_seg_desc(0x00000000, 0xFFFFF, 0x93, 0xC)
    + _make_x86_seg_desc(TIB_LO, 0x000EF, 0x93, 0xC)  # selector 0x18: FS=[0x00010000, 0x00100000)
)


def run_unicorn(img, va, seed, fills, profile=0):
    from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_PROT_ALL, UC_PROT_READ, UC_PROT_WRITE
    import unicorn.x86_const as x86c

    uc = Uc(UC_ARCH_X86, UC_MODE_32)
    rw = UC_PROT_READ | UC_PROT_WRITE
    # Leave [0x00000000, 0x00010000) UNMAPPED as Windows 64 KiB NULL-pointer guard page!
    regions = (
        (0x00010000, 0x001F0000, rw),
        (0x00200000, 0x00003000, UC_PROT_ALL),
        (0x00203000, 0x001FE000, rw),
        (0x00401000, 0x005D2000, UC_PROT_ALL),
        (0x009D3000, 0xFF62D000, rw),
    )
    for r_base, r_size, r_prot in regions:
        uc.mem_map(r_base, r_size, r_prot)

    try:
        gdt_addr = 0x00202000
        uc.mem_write(gdt_addr, _GDT_BYTES)
        uc.reg_write(x86c.UC_X86_REG_GDTR, (0, gdt_addr, len(_GDT_BYTES) - 1, 0x0))
        uc.reg_write(x86c.UC_X86_REG_CS, 0x08)
        uc.reg_write(x86c.UC_X86_REG_DS, 0x10)
        uc.reg_write(x86c.UC_X86_REG_ES, 0x10)
        uc.reg_write(x86c.UC_X86_REG_SS, 0x10)
        uc.reg_write(x86c.UC_X86_REG_FS, 0x18)

        uc.mem_write(IMAGE_BASE, img)
        for lo, buf in fills:
            uc.mem_write(lo, buf)

        rng = Rng(seed)
        gprs = {}
        for name in ("EAX", "ECX", "EDX", "EBX", "EBP", "ESI", "EDI"):
            gprs[name] = rng.next32()

        esp_val = ESP0
        uc.reg_write(x86c.UC_X86_REG_EFLAGS, 0)
        uc.reg_write(x86c.UC_X86_REG_FPCW, 0x027F)
        uc.reg_write(x86c.UC_X86_REG_MXCSR, 0x1F80)

        uc.mem_write(ESP0, struct.pack("<I", STUB))
        for i in range(1, 17):
            uc.mem_write(ESP0 + 4 * i, struct.pack("<I", pattern32(ESP0 + 4 * i, seed) ^ 0xA5A5A5A5))

        if profile == 1:
            uc.mem_write(HEAP_LO + 0x40000, b"\x00" * 0x80000)
            arena90 = bytearray(0x10000)
            for off in range(0, 0x10000, 16):
                abase = HEAP_LO + 0xA0000 + (off & 0xFF0)
                struct.pack_into(
                    "<IIII", arena90, off,
                    abase,
                    abase + 16,
                    abase + 32,
                    abase + 64,
                )
            uc.mem_write(HEAP_LO + 0x90000, bytes(arena90))
            gprs["ECX"] = HEAP_LO + 0x40000 + ((gprs["ECX"] & 0x1F) * 256)
            gprs["ESI"] = HEAP_LO + 0x48000 + ((gprs["ESI"] & 0x1F) * 256)
            gprs["EDI"] = HEAP_LO + 0x50000 + ((gprs["EDI"] & 0x1F) * 256)
            gprs["EBP"] = STACK_LO + 0x400000
            arg0_p = HEAP_LO + 0x58000 + ((gprs["EAX"] & 0x1F) * 256)
            arg1_p = HEAP_LO + 0x60000 + ((gprs["EDX"] & 0x1F) * 256)
            for pi, pv in enumerate((gprs["ECX"], gprs["ESI"], gprs["EDI"], arg0_p, arg1_p)):
                pblk = bytearray(128)
                for sub in range(0, 128, 16):
                    bptr = HEAP_LO + 0x90000 + pi * 512 + sub
                    struct.pack_into("<IIII", pblk, sub, bptr, bptr + 16, bptr + 32, bptr + 64)
                uc.mem_write(pv, bytes(pblk))
            uc.mem_write(ESP0 + 4, struct.pack(
                "<IIIII", arg0_p, arg1_p,
                (gprs["EBX"] & 0x07) + 1,
                (gprs["EAX"] & 0x03) + 1,
                (gprs["EDX"] & 0x03) + 1,
            ))
        elif profile == 2:
            gprs["ECX"] = (gprs["ECX"] & 0x1F) + 4
            gprs["ESI"] = HEAP_LO + 0x10000 + ((gprs["ESI"] & 0xFF) * 32)
            gprs["EDI"] = HEAP_LO + 0x20000 + ((gprs["EDI"] & 0xFF) * 32)
            gprs["EBP"] = STACK_LO + 0x400000
            uc.mem_write(ESP0 + 4,  struct.pack("<IIII", gprs["EDI"], gprs["ESI"], gprs["ECX"], gprs["EAX"] & 0xFF))
        elif profile == 3:
            uc.mem_write(CRT_SSE2_AVAIL_VA, struct.pack("<I", 1))
            uc.mem_write(CRT_USE_SSE2_MATH_VA, struct.pack("<I", 1))
            d0 = 0x3FD8000000005FC0 | ((seed & 0xFF) << 40)
            d1 = 0x3FE4000010040000 | (((seed >> 4) & 0xFF) << 40)
            uc.mem_write(ESP0 + 4, struct.pack("<QQ", d0, d1))
            uc.reg_write(x86c.UC_X86_REG_XMM0, d0)
            uc.reg_write(x86c.UC_X86_REG_XMM1, d1)
            gprs["EBP"] = STACK_LO + 0x400000
        elif profile == 4:
            uc.mem_write(CRT_SSE2_AVAIL_VA, struct.pack("<I", 1))
            uc.mem_write(CRT_USE_SSE2_MATH_VA, struct.pack("<I", 1))
            gprs["EBP"] = ESP0 - 4
            esp_val = ESP0 - 0x28
            uc.mem_write(ESP0 - 0x14, struct.pack("<I", 0xFFFFFFFF))
            uc.mem_write(ESP0 - 4, struct.pack("<I", STACK_LO + 0x400000))
            uc.mem_write(ESP0 + 0, struct.pack("<I", STUB))
            uc.mem_write(ESP0 + 4, struct.pack("<I", 0x00005FC0))
        elif profile == 5:
            uc.mem_write(CRT_SSE2_AVAIL_VA, struct.pack("<I", 1))
            uc.mem_write(CRT_USE_SSE2_MATH_VA, struct.pack("<I", 1))
            d0 = 0x3FD8000000000000
            d1 = 0x3FE4000000000000
            uc.mem_write(ESP0 + 4, struct.pack("<QQ", d0, d1))
            gprs["EBP"] = STACK_LO + 0x400000
        elif profile == 6:
            uc.mem_write(HEAP_LO + 0x40000, b"\x00" * 0x80000)
            gprs["EAX"] = HEAP_LO + 0x40000
            gprs["ECX"] = HEAP_LO + 0x48000
            gprs["EDX"] = HEAP_LO + 0x50000
            gprs["EBX"] = HEAP_LO + 0x58000
            gprs["ESI"] = HEAP_LO + 0x60000
            gprs["EDI"] = HEAP_LO + 0x68000
            gprs["EBP"] = ESP0 + 0x40
            for k in range(25):
                uc.mem_write(ESP0 + 4 * k, struct.pack("<I", STUB))
            uc.mem_write(ESP0 + 0x30, struct.pack("<I", 0xFFFFFFFF))
            uc.mem_write(ESP0 + 0x40, struct.pack("<I", STACK_LO + 0x400000))
        elif profile == 7:
            uc.mem_write(HEAP_LO + 0x40000, b"\x00" * 0x80000)
            gprs["ECX"] = HEAP_LO + 0x40000
            gprs["ESI"] = 8
            gprs["EDI"] = HEAP_LO + 0x50000
            gprs["EAX"] = HEAP_LO + 0x60000
            gprs["EDX"] = 2
            gprs["EBX"] = 4
            gprs["EBP"] = STACK_LO + 0x400000
            uc.mem_write(gprs["ECX"], struct.pack("<III", HEAP_LO + 0x70000, HEAP_LO + 0x74000, 4))
            uc.mem_write(ESP0 + 4, struct.pack("<IIII", HEAP_LO + 0x78000, 4, 2, 1))
        elif profile == 8:
            uc.mem_write(HEAP_LO + 0x40000, b"\x00" * 0x2A0000)
            b_hdr = bytearray(128)
            for off in range(0, 128, 4):
                struct.pack_into("<I", b_hdr, off, HEAP_LO + 0x2C0000 + off * 16)
            for b in range(8):
                uc.mem_write(HEAP_LO + 0x200000 + b * 0x18000, bytes(b_hdr))
            bss_off = 0x00AAEF00 - IMAGE_BASE
            bss_tbl = bytearray(img[bss_off : bss_off + 1024])
            for k in range(256):
                if struct.unpack_from("<I", bss_tbl, 4 * k)[0] == 0:
                    struct.pack_into("<I", bss_tbl, 4 * k, HEAP_LO + 0x200000 + (k & 7) * 0x18000)
            uc.mem_write(0x00AAEF00, bytes(bss_tbl))
            p8 = [HEAP_LO + 0x40000 + pi * 0x10000 for pi in range(14)]
            for pi, pv in enumerate(p8):
                hdr = bytearray(128)
                for off in range(0, 128, 4):
                    struct.pack_into("<I", hdr, off, HEAP_LO + 0x120000 + pi * 0x10000 + off * 16)
                uc.mem_write(pv, bytes(hdr))
            gprs["EAX"] = p8[0]
            gprs["ECX"] = p8[1]
            gprs["EDX"] = p8[2]
            gprs["EBX"] = p8[3]
            gprs["ESI"] = p8[4]
            gprs["EDI"] = p8[5]
            gprs["EBP"] = STACK_LO + 0x400000
            uc.mem_write(ESP0 + 4, struct.pack("<IIIIIIII", *p8[6:]))
        elif profile == 9:
            uc.mem_write(HEAP_LO + 0x40000, b"\x00" * 0x180000)
            gprs["EAX"] = HEAP_LO + 0x40000
            gprs["ECX"] = HEAP_LO + 0x80000
            gprs["EDX"] = 2
            gprs["EBX"] = HEAP_LO + 0xC0000
            gprs["ESI"] = HEAP_LO + 0x100000
            gprs["EDI"] = HEAP_LO + 0x140000
            gprs["EBP"] = STACK_LO + 0x400000
            uc.mem_write(ESP0 + 4, struct.pack("<IIIII", 16, 4, 2, 1, 1))
        elif profile == 10:
            uc.mem_write(HEAP_LO + 0x40000, b"\x00" * 0x100000)
            gprs["EAX"] = HEAP_LO + 0x40000
            gprs["ECX"] = 4
            gprs["EDX"] = 2
            gprs["EBX"] = HEAP_LO + 0x60000
            gprs["ESI"] = HEAP_LO + 0x80000
            gprs["EDI"] = HEAP_LO + 0xA0000
            gprs["EBP"] = STACK_LO + 0x400000
        elif profile == 11:
            uc.mem_write(HEAP_LO + 0x40000, b"\x00" * 0x1C0000)
            p11 = [HEAP_LO + 0x40000 + pi * 0x10000 for pi in range(6)]
            for pi, pv in enumerate(p11):
                hdr = bytearray(128)
                for off in range(0, 128, 4):
                    struct.pack_into("<I", hdr, off, HEAP_LO + 0x100000 + pi * 0x10000 + off * 16)
                uc.mem_write(pv, bytes(hdr))
            gprs["EAX"] = p11[0]
            gprs["ECX"] = p11[1]
            gprs["EDX"] = p11[2]
            gprs["EBX"] = p11[3]
            gprs["ESI"] = p11[4]
            gprs["EDI"] = p11[5]
            gprs["EBP"] = ESP0 + 0x40
            uc.reg_write(x86c.UC_X86_REG_EFLAGS, 0x40)  # ZF = 1
            for k in range(25):
                uc.mem_write(ESP0 + 4 * k, struct.pack("<I", STUB))
            uc.mem_write(ESP0 + 0x10, struct.pack("<I", 1))
            uc.mem_write(ESP0 + 0x18, struct.pack("<I", 1))
            uc.mem_write(ESP0 + 0x30, struct.pack("<I", 0xFFFFFFFF))
            uc.mem_write(ESP0 + 0x40, struct.pack("<I", STACK_LO + 0x400000))
        elif profile == 12:
            uc.mem_write(HEAP_LO + 0x40000, b"\x00" * 0x80000)
            gprs["EAX"] = HEAP_LO + 0x40000
            gprs["ECX"] = HEAP_LO + 0x48000
            gprs["EDX"] = HEAP_LO + 0x50000
            gprs["EBX"] = HEAP_LO + 0x58000
            gprs["ESI"] = HEAP_LO + 0x60000
            gprs["EDI"] = HEAP_LO + 0x68000
            gprs["EBP"] = ESP0 + 0x40
            uc.reg_write(x86c.UC_X86_REG_EFLAGS, 0x40)  # ZF = 1
            for k in range(25):
                uc.mem_write(ESP0 + 4 * k, struct.pack("<I", STUB))
            uc.mem_write(ESP0 + 0x30, struct.pack("<I", 0xFFFFFFFF))
            uc.mem_write(ESP0 + 0x40, struct.pack("<I", STACK_LO + 0x400000))

        stub, pre_start, until_ret, drain_start, drain_end = build_stub(preload_x87_pair=(profile == 5))
        uc.mem_write(STUB, stub)
        if profile == 5 and pre_start is not None:
            uc.mem_write(STUB + 0x1080, struct.pack("<QQ", 0x3FD8000000000000, 0x3FE4000000000000))
            uc.emu_start(pre_start, pre_start + 12, count=4)

        for name, val in gprs.items():
            uc.reg_write(getattr(x86c, "UC_X86_REG_" + name), val)
        uc.reg_write(x86c.UC_X86_REG_EIP, va)
        uc.reg_write(x86c.UC_X86_REG_ESP, esp_val)

        def snap(lo, n):
            return bytes(uc.mem_read(lo, n))

        s_img = snap(IMAGE_BASE, len(img))
        s_tib = snap(TIB_LO, TIB_HI - TIB_LO)
        s_stk = snap(STACK_LO, STACK_HI - STACK_LO)
        s_hp = snap(HEAP_LO, HEAP_HI - HEAP_LO)

        err = None
        timed_out = False
        max_steps = 3_000_000 if profile == 8 else (350_000 if profile in (9, 10) else 80_000)
        try:
            uc.emu_start(va, until_ret, count=max_steps)
            if uc.reg_read(x86c.UC_X86_REG_EIP) != until_ret:
                err = "timeout"
                timed_out = True
        except Exception as e:
            err = str(e)

        st = {
            "gpr": {}, "flags": {}, "x87": {}, "xmm": {},
            "mxcsr_xor": 0, "mxcsr": 0x1F80, "mem": [],
            "err": err, "timeout": timed_out,
        }
        if err:
            return st
        for name in ("EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI"):
            st["gpr"][name.lower()] = uc.reg_read(getattr(x86c, "UC_X86_REG_" + name)) & 0xFFFFFFFF
        ef = uc.reg_read(x86c.UC_X86_REG_EFLAGS)
        st["flags"] = {
            "cf": ef & 1, "pf": (ef >> 2) & 1, "af": (ef >> 4) & 1,
            "zf": (ef >> 6) & 1, "sf": (ef >> 7) & 1, "df": (ef >> 10) & 1,
            "of": (ef >> 11) & 1,
        }
        uc_mx = uc.reg_read(x86c.UC_X86_REG_MXCSR) & 0xFFFF
        st["mxcsr"] = uc_mx
        st["mxcsr_xor"] = uc_mx ^ 0x1F80

        for i in range(8):
            v = uc.reg_read(getattr(x86c, "UC_X86_REG_XMM%d" % i))
            if isinstance(v, tuple):
                lo, hi = v
            else:
                lo = v & 0xFFFFFFFFFFFFFFFF
                hi = (v >> 64) & 0xFFFFFFFFFFFFFFFF
            st["xmm"][i] = [
                lo & 0xFFFFFFFF, (lo >> 32) & 0xFFFFFFFF,
                hi & 0xFFFFFFFF, (hi >> 32) & 0xFFFFFFFF,
            ]
        try:
            uc.emu_start(drain_start, drain_end, count=100)
        except Exception as e:
            st["err"] = "x87 drain: " + str(e)
            return st
        sw = struct.unpack("<H", uc.mem_read(STUB + 0x1000, 2))[0]
        st["x87"]["sw"] = sw & 0x473F
        st["x87"]["top"] = (sw >> 11) & 7
        log = [struct.unpack("<Q", uc.mem_read(STUB + 0x1010 + 8 * j, 8))[0] for j in range(8)]
        top = st["x87"]["top"]
        for p in range(8):
            st["x87"]["st%d" % p] = log[(p - top) & 7]

        def diff(tag, lo, old, new):
            if old == new:
                return
            step = 65536
            nlen = len(old)
            for base_i in range(0, nlen, step):
                end_i = min(base_i + step, nlen)
                if old[base_i:end_i] == new[base_i:end_i]:
                    continue
                for i in range(base_i, end_i - 3, 4):
                    o = struct.unpack_from("<I", old, i)[0]
                    n = struct.unpack_from("<I", new, i)[0]
                    if o != n:
                        st["mem"].append((tag, lo + i, o, n))

        diff("img", IMAGE_BASE, s_img, snap(IMAGE_BASE, len(img)))
        diff("tib", TIB_LO, s_tib, snap(TIB_LO, TIB_HI - TIB_LO))
        diff("stk", STACK_LO, s_stk, snap(STACK_LO, STACK_HI - STACK_LO))
        diff("hp", HEAP_LO, s_hp, snap(HEAP_LO, HEAP_HI - HEAP_LO))
        return st
    finally:
        for r_base, r_size, _ in regions:
            try:
                uc.mem_unmap(r_base, r_size)
            except Exception:
                pass


def _f64_is_nan(bits):
    return (bits & 0x7FF0000000000000) == 0x7FF0000000000000 and (bits & 0x000FFFFFFFFFFFFF) != 0


def _f32_is_nan(bits):
    return (bits & 0x7F800000) == 0x7F800000 and (bits & 0x007FFFFF) != 0


def ulp_diff_f64(a_bits, b_bits):
    if a_bits == b_bits:
        return 0
    if _f64_is_nan(a_bits) and _f64_is_nan(b_bits):
        return 0
    if _f64_is_nan(a_bits) or _f64_is_nan(b_bits):
        return 1 << 60
    oa = (0x8000000000000000 - (a_bits & 0x7FFFFFFFFFFFFFFF)) if (a_bits >> 63) else (0x8000000000000000 + a_bits)
    ob = (0x8000000000000000 - (b_bits & 0x7FFFFFFFFFFFFFFF)) if (b_bits >> 63) else (0x8000000000000000 + b_bits)
    return abs(oa - ob)


def ulp_diff_f32(a_bits, b_bits):
    if a_bits == b_bits:
        return 0
    if _f32_is_nan(a_bits) and _f32_is_nan(b_bits):
        return 0
    if _f32_is_nan(a_bits) or _f32_is_nan(b_bits):
        return 1 << 30
    oa = (0x80000000 - (a_bits & 0x7FFFFFFF)) if (a_bits >> 31) else (0x80000000 + a_bits)
    ob = (0x80000000 - (b_bits & 0x7FFFFFFF)) if (b_bits >> 31) else (0x80000000 + b_bits)
    return abs(oa - ob)


# ---------------------------------------------------------------- compare
def compare(
    a,
    b,
    label_a="C",
    label_b="U",
    ulp_max=1,
    check_all_fpu_sw=False,
    check_all_mxcsr=False,
    check_dead_stack=True,
    check_af=True,
    orig_ref=None,
    traits=None,
):
    """Return list of mismatch strings (empty == PASS)."""
    tr = traits or {}
    has_crt_override = bool(tr.get("has_crt_override"))
    has_fnstsw = bool(tr.get("has_fnstsw"))
    undef_flags = set(tr.get("undef_flags") or ())

    out = []
    for r in ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"):
        va_r = a["gpr"].get(r, 0)
        vb_r = b["gpr"].get(r, 0)
        if va_r != vb_r:
            orig_matches_a = (orig_ref is None or orig_ref["gpr"].get(r, 0) == va_r)
            # Win32 cdecl caller-saved volatile scratch registers (ECX, EDX) across
            # native C memcpy/memmove/memset overrides (OPT == ORIG required).
            if (not check_all_fpu_sw and has_crt_override and r in ("ecx", "edx") and orig_matches_a):
                continue
            # QEMU SoftFloat does not raise x87 PE/UE exception bits (0x003F); when fnstsw
            # copied fpu_sw into AX and OPT == ORIG bit-for-bit, ignore only 0x003F delta.
            if (not check_all_fpu_sw and r == "eax" and ((va_r ^ vb_r) & ~0x3F) == 0
                    and (va_r & 0x3F) != 0
                    and (has_fnstsw or (va_r & 0x3F) == (a["x87"].get("sw", 0) & 0x3F))
                    and orig_matches_a):
                continue
            out.append("GPR %s: %s=%08X %s=%08X" % (r, label_a, va_r, label_b, vb_r))
    for f in ("cf", "zf", "sf", "of", "pf", "af", "df"):
        if f == "af" and not check_af:
            continue
        if a["flags"].get(f) != b["flags"].get(f):
            orig_flag_ok = (orig_ref is None or orig_ref["flags"].get(f) == a["flags"].get(f))
            # Respect Win32 cdecl volatile arithmetic EFLAGS across native CRT overrides
            # and Intel-SDM architecturally-undefined EFLAGS bits (e.g. imul ZF/SF/PF, multi-bit shift OF).
            if not check_all_fpu_sw and f != "df" and orig_flag_ok:
                if has_crt_override or (f in undef_flags):
                    continue
            out.append("FLAG %s: %s=%d %s=%d" % (f, label_a, a["flags"].get(f), label_b, b["flags"].get(f)))
    if a["x87"].get("top") != b["x87"].get("top"):
        out.append("X87 top: %s=%d %s=%d" % (label_a, a["x87"].get("top", 0), label_b, b["x87"].get("top", 0)))
    sw_mask = 0x473F if check_all_fpu_sw else 0x4700
    swa = a["x87"].get("sw", 0) & sw_mask
    swb = b["x87"].get("sw", 0) & sw_mask
    if swa != swb:
        out.append("X87 sw(&%04X): %s=%04X %s=%04X" % (sw_mask, label_a, swa, label_b, swb))
    for i in range(8):
        ba = a["x87"].get("st%d" % i, 0)
        bb = b["x87"].get("st%d" % i, 0)
        u = ulp_diff_f64(ba, bb)
        if u > ulp_max:
            out.append("X87 st%d (ulp=%d>%d): %s=%016X %s=%016X" % (i, u, ulp_max, label_a, ba, label_b, bb))
    for i in range(8):
        xa = a["xmm"].get(i, [0, 0, 0, 0])
        xb = b["xmm"].get(i, [0, 0, 0, 0])
        if xa != xb:
            lane_ok = (ulp_max > 0) and all(ulp_diff_f32(la, lb) <= ulp_max for la, lb in zip(xa, xb))
            if not lane_ok:
                out.append("XMM%d: %s=%s %s=%s" % (i, label_a, xa, label_b, xb))
    # MXCSR / mxcsr_xor comparison:
    # - OPT vs ORIG (check_all_mxcsr=True): full 32-bit mxcsr_xor parity.
    # - OPT vs UNI: bits 6..15 (0xFFC0: DAZ, IM..PM, RC, FTZ) always match;
    #   bits 0..5 (0x003F sticky exception flags) are also checked on ldmxcsr functions.
    mx_mask = 0xFFFFFFFF if check_all_mxcsr else 0xFFC0
    mxa = a.get("mxcsr_xor", 0) & mx_mask
    mxb = b.get("mxcsr_xor", 0) & mx_mask
    if mxa != mxb:
        out.append(
            "MXCSR_XOR(&%04X): %s=%04X(val=%04X) %s=%04X(val=%04X)"
            % (mx_mask & 0xFFFF, label_a, mxa, a.get("mxcsr", 0), label_b, mxb, b.get("mxcsr", 0))
        )
    final_esp = min(a["gpr"].get("esp", ESP0), b["gpr"].get("esp", ESP0))
    am = {(t, va): (o, n) for (t, va, o, n) in a["mem"]}
    bm = {(t, va): (o, n) for (t, va, o, n) in b["mem"]}
    om = {(t, va): (o, n) for (t, va, o, n) in orig_ref["mem"]} if orig_ref is not None else None
    for k in sorted(set(am) | set(bm)):
        if not check_dead_stack and k[0] == "stk" and k[1] < final_esp:
            continue
        va_m = am.get(k)
        vb_m = bm.get(k)
        if va_m != vb_m:
            # QEMU SoftFloat canonical +QNaN (0x7FC00000) vs x86 default -QNaN Indefinite (0xFFC00000)
            # stored to memory when OPT == ORIG bit-for-bit:
            if (not check_all_fpu_sw and va_m is not None and vb_m is not None
                    and va_m[0] == vb_m[0]
                    and (om is None or om.get(k) == va_m)
                    and _f32_is_nan(va_m[1]) and _f32_is_nan(vb_m[1])):
                continue
            out.append("MEM %s %08X: %s=%s %s=%s" % (k[0], k[1], label_a, va_m, label_b, vb_m))
    return out


def _parse_va_token(tok):
    s = tok.strip()
    if s.upper().startswith("L_"):
        return int(s[2:], 16)
    return int(s, 16)


def _load_funcs_file(path, tier="all"):
    """Return (target_vas_list, tier1_vas_set, manifest_dict_or_none)."""
    with open(path, "r", encoding="utf-8") as f:
        raw = f.read().strip()
    if raw.startswith("{") or raw.startswith("["):
        data = json.loads(raw)
        if isinstance(data, list):
            return [_parse_va_token(str(x)) for x in data], set(), None
        if isinstance(data, dict) and data.get("schema") == "dw8-pgo-difftest-manifest/v1":
            t1 = [_parse_va_token(e["va"]) for e in data.get("tier1_pgo_hot_closed", [])]
            t2 = [_parse_va_token(e["va"]) for e in data.get("tier2_supplemental_seeds", [])]
            mx = [_parse_va_token(e["va"]) for e in data.get("exact_18_mxcsr_functions", [])]
            comb = [_parse_va_token(x) for x in data.get("combined_difftest_targets", [])]
            if tier == "tier1":
                return t1, set(t1), data
            if tier == "tier2":
                return t2, set(), data
            if tier == "mxcsr":
                return mx, set(), data
            return (comb if comb else (t1 + t2)), set(t1), data
    vas = []
    for ln in raw.splitlines():
        s = ln.split("#", 1)[0].strip()
        if s:
            vas.append(_parse_va_token(s.split()[0]))
    return vas, set(), None


def _candidate_profiles_for(va, meta, base_seed):
    """Return ordered list of (seed_val, profile_id) pairs to try in Unicorn pre-check."""
    if va in MIDFRAME_SEH_LDMXCSR_VAS:
        return [(base_seed + off, 4) for off in range(2)]
    if va in EXACT_18_MXCSR_VAS:
        out = [(base_seed + off, 3) for off in range(3)]
        out.extend((base_seed + off, 5) for off in range(2))
        return out
    if meta.get("has_rep"):
        out = [(base_seed + off, 2) for off in range(3)]
        out.extend((base_seed + off, 1) for off in range(2))
        out.extend((base_seed + off, 7) for off in range(2))
        out.append((base_seed, 10))
        out.append((base_seed, 9))
        out.append((base_seed, 8))
        out.append((base_seed, 6))
        return out
    out = [(base_seed + off, 0) for off in range(3)]
    out.extend((base_seed + off, 1) for off in range(3))
    out.extend((base_seed + off, 7) for off in range(2))
    out.append((base_seed, 10))
    out.append((base_seed, 9))
    out.append((base_seed, 8))
    out.extend((base_seed + off, 6) for off in range(2))
    out.append((base_seed, 11))
    out.append((base_seed, 12))
    return out


_WORKER_IMG = None
_WORKER_FILLS = {}


def _init_unicorn_worker(image_bin_path):
    global _WORKER_IMG, _WORKER_FILLS
    with open(image_bin_path, "rb") as f:
        _WORKER_IMG = f.read()
    _WORKER_FILLS = {}


def _get_worker_fills(sval):
    if sval not in _WORKER_FILLS:
        _WORKER_FILLS[sval] = [
            (TIB_LO, build_fill(TIB_LO, TIB_HI, sval)),
            (STACK_LO, build_fill(STACK_LO, STACK_HI, sval)),
            (HEAP_LO, build_fill(HEAP_LO, HEAP_HI, sval)),
        ]
    return _WORKER_FILLS[sval]


def _unicorn_select_worker(args_tuple):
    va, score, cl, meta, base_seed, force_only = args_tuple
    trials = _candidate_profiles_for(va, meta, base_seed)
    for sval, prof in trials:
        b = run_unicorn(_WORKER_IMG, va, sval, _get_worker_fills(sval), profile=prof)
        if not b.get("timeout") and not b.get("err"):
            return (va, score, cl, meta, sval, prof, b)
    if force_only:
        sval, prof = trials[0]
        return (va, score, cl, meta, sval, prof, run_unicorn(_WORKER_IMG, va, sval, _get_worker_fills(sval), profile=prof))
    return None


# ---------------------------------------------------------------- main
def main():
    t0 = time.monotonic()
    ap = argparse.ArgumentParser()
    ap.add_argument("--count", type=int, default=None)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--pe", default=_resolve_default_pe())
    ap.add_argument("--funcs", default=os.path.join(REPO, "analysis", "Launch_funcs.txt"))
    ap.add_argument("--table", default=os.path.join(REPO, "generated", "chunks", "dw8_lifted_table.c"))
    ap.add_argument("--funcs-file", default="", help="Path to pgo_difftest_manifest.json or VA list file")
    ap.add_argument("--tier", choices=("all", "tier1", "tier2", "mxcsr"), default="all")
    ap.add_argument("--allow-mxcsr", action="store_true", help="Enable stmxcsr/ldmxcsr functions and MXCSR diffing")
    ap.add_argument("--allow-rep-string", action="store_true", help="Enable rep/repe/repne string instructions")
    ap.add_argument("--max-size", type=int, default=512)
    ap.add_argument("--only", default="")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--force-image", action="store_true")
    ap.add_argument("--compare-orig", action="store_true",
                    help="Verify IR/ABI/HOT_ABI optimized output against baseline _orig AND Unicorn")
    ap.add_argument("--hot-abi", action="store_true",
                    help="Enable DW8_HOT_ABI=1 during optimized lift (auto-enabled with --compare-orig)")
    ap.add_argument("--strict-x87", action="store_true",
                    help="Enable DW8_X87_STRICT mode and enforce 0 ULP FPU/SIMD parity")
    ap.add_argument("--ulp-fast", type=int, default=1)
    ap.add_argument("--ulp-strict", type=int, default=0)
    ap.add_argument("--min-tier1-coverage", type=float, default=0.95)
    ap.add_argument("--min-tested", type=int, default=0)
    ap.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4))
    ap.add_argument("--work-dir", default=DEFAULT_WORK)
    ap.add_argument("--runtime-core-dir", default="", help="Optional override include path for runtime/core")
    ap.add_argument("--report-out", default="", help="Optional path to write JSON difftest report")
    args = ap.parse_args()

    work_dir = os.path.abspath(args.work_dir)
    use_hot_abi = args.hot_abi or args.compare_orig
    ulp_max = args.ulp_strict if args.strict_x87 else args.ulp_fast

    pe_path = os.path.abspath(args.pe)
    os.makedirs(work_dir, exist_ok=True)
    image_bin = os.path.join(work_dir, "image.bin")
    if args.force_image or not os.path.exists(image_bin):
        base, isz, img = dump_image(pe_path, image_bin)
        print("[*] dumped image.bin: base=%#x size=%#x" % (base, isz))
    else:
        with open(image_bin, "rb") as f:
            img = f.read()

    funcs = {}
    with open(args.funcs) as f:
        for line in f:
            p = line.split()
            if len(p) >= 2:
                funcs[int(p[0], 16)] = (int(p[1]), p[2] if len(p) > 2 else "")

    from capstone import Cs, CS_ARCH_X86, CS_MODE_32
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True

    explicit_targets = None
    tier1_set = set()
    manifest_data = None
    if args.funcs_file:
        explicit_targets, tier1_set, manifest_data = _load_funcs_file(args.funcs_file, tier=args.tier)
        if manifest_data and args.max_size == 512:
            args.max_size = max(args.max_size, int(manifest_data.get("max_size_bytes", 4096)))

    if explicit_targets is not None or args.max_size > 512 or args.allow_mxcsr or args.allow_rep_string or args.only:
        funcs = _load_full_lifted_bounds(funcs, args.table, img, md)
    print("[*] %d functions in catalog" % len(funcs))

    lifter_for_ir = None
    if explicit_targets is not None or args.max_size > 512 or args.allow_mxcsr or args.allow_rep_string:
        sys.path.insert(0, os.path.join(REPO, "tools", "lift"))
        sys.path.insert(0, os.path.join(REPO, "third_party", "pcrecomp", "tools", "lift"))
        import lift32_cpu
        from dw8_lift import DW8Lifter
        lift32_cpu.IMAGE_BASE = IMAGE_BASE

        def _read_img_va(va, n):
            off = va - IMAGE_BASE
            if off < 0 or off >= len(img):
                return b""
            return img[off:min(len(img), off + n)]

        lifter_for_ir = DW8Lifter(pe_path, IMAGE_BASE, len(img), _read_img_va)
        lifter_for_ir.code_lo = TEXT_LO
        lifter_for_ir.code_hi = TEXT_HI

    only_want = None
    if args.only:
        only_want = {_parse_va_token(x) for x in args.only.split(",") if x.strip()}
        if explicit_targets is not None:
            explicit_targets = [v for v in explicit_targets if v in only_want]
        else:
            explicit_targets = sorted(only_want)

    req_flag_write = (explicit_targets is None)
    all_seeds = build_corpus(
        funcs,
        img,
        md,
        args.max_size,
        allow_mxcsr=args.allow_mxcsr,
        allow_rep_string=args.allow_rep_string,
        require_flag_write=req_flag_write,
        lifter=lifter_for_ir,
        explicit_targets=explicit_targets,
    )
    print("[*] %d call-closed seeds (after filters)" % len(all_seeds))

    max_count = args.count
    if max_count is None:
        max_count = len(all_seeds) if (args.funcs_file or args.only) else 24

    fills_cache = {}
    fills_lock = __import__("threading").Lock()

    def get_fills(sval):
        with fills_lock:
            if sval not in fills_cache:
                fills_cache[sval] = [
                    (TIB_LO, build_fill(TIB_LO, TIB_HI, sval)),
                    (STACK_LO, build_fill(STACK_LO, STACK_HI, sval)),
                    (HEAP_LO, build_fill(HEAP_LO, HEAP_HI, sval)),
                ]
            return fills_cache[sval]

    candidates = all_seeds[:max_count] if (args.funcs_file or args.only) else all_seeds

    selected = []
    if args.funcs_file or args.only:
        work_items = [(va, score, cl, meta, args.seed, bool(args.only)) for (va, score, cl, meta) in candidates]
        n_workers = max(1, min(args.jobs, len(work_items)))
        with ProcessPoolExecutor(max_workers=n_workers, initializer=_init_unicorn_worker, initargs=(image_bin,)) as pool:
            for idx_w, res in enumerate(pool.map(_unicorn_select_worker, work_items, chunksize=max(1, len(work_items) // (n_workers * 4)))):
                if res is not None:
                    selected.append(res)
                if (idx_w + 1) % 400 == 0:
                    print("[*] Unicorn pre-run progress: %d/%d (selected=%d)" % (idx_w + 1, len(work_items), len(selected)), flush=True)
    else:
        for item in candidates:
            if len(selected) >= max_count:
                break
            va, score, cl, meta = item
            trials = _candidate_profiles_for(va, meta, args.seed)
            for sval, prof in trials:
                b = run_unicorn(img, va, sval, get_fills(sval), profile=prof)
                if not b.get("timeout") and not b.get("err"):
                    selected.append((va, score, cl, meta, sval, prof, b))
                    break

    print("[*] selected %d seeds (compare_orig=%s, hot_abi=%s, strict_x87=%s, ulp_max=%d)" %
          (len(selected), args.compare_orig, use_hot_abi, args.strict_x87, ulp_max), flush=True)
    if not selected:
        print("[FAIL] 0 seeds selected!")
        return 1

    closure = set()
    for _, _, cl, _, _, _, _ in selected:
        closure |= cl
    print("[*] lift set: %d unique funcs across closure" % len(closure | {s[0] for s in selected}))

    exe_opt, exe_orig = lift_and_build(
        [s[0] for s in selected],
        closure,
        pe_path,
        args.funcs,
        work_dir,
        compare_orig=args.compare_orig,
        hot_abi=use_hot_abi,
        x87_strict=args.strict_x87,
        runtime_core_dir=(args.runtime_core_dir or None),
    )
    print("[*] harness built: opt=%s orig=%s" % (exe_opt, exe_orig))

    if args.compare_orig:
        env_crt = dict(os.environ)
        env_crt["DW8_FORCE_ORIG"] = "1"
        rc_crt = subprocess.run(
            [exe_opt, "--test-crt-force-orig"],
            capture_output=True, text=True, env=env_crt, timeout=5.0,
        )
        if rc_crt.returncode != 0:
            print("[FAIL] CRT DW8_FORCE_ORIG=1 & dispatch hook selftest rc=%d: %s" %
                  (rc_crt.returncode, (rc_crt.stdout + rc_crt.stderr).strip()))
            return 1
        print("[PASS] CRT DW8_FORCE_ORIG=1 & dispatch hook selftest")

    def verify_one(idx_item):
        idx, (va, score, cl, meta, run_seed, prof, b) = idx_item
        a, aerr = run_harness(exe_opt, va, run_seed, image_bin, profile=prof)
        if a is None:
            return (idx, va, score, len(cl), False, [f"opt harness error: {aerr or 'non-zero exit / signal'}"])

        all_mm = []
        o = None
        if exe_orig is not None:
            o, oerr = run_harness(exe_orig, va, run_seed, image_bin, profile=prof)
            if o is None:
                return (idx, va, score, len(cl), False, [f"orig harness error: {oerr or 'non-zero exit / signal'}"])
            all_mm.extend(
                compare(
                    a, o, label_a="OPT", label_b="ORIG", ulp_max=ulp_max,
                    check_all_fpu_sw=True, check_all_mxcsr=True,
                    check_dead_stack=(not use_hot_abi), check_af=False,
                )
            )

        if b.get("err"):
            return (idx, va, score, len(cl), False, [f"unicorn error: {b['err']}"])

        all_mm.extend(
            compare(
                a, b, label_a="OPT", label_b="UNI", ulp_max=ulp_max,
                check_all_fpu_sw=False,
                check_all_mxcsr=bool(meta.get("is_ldmxcsr")),
                check_dead_stack=(not use_hot_abi),
                check_af=False, orig_ref=o, traits=meta,
            )
        )
        return (idx, va, score, len(cl), len(all_mm) == 0, all_mm)

    npass = nfail = 0
    passed_vas = set()

    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        results = list(pool.map(verify_one, enumerate(selected)))

    # Spot-check DW8_FORCE_ORIG=1 weak-symbol fallback on first 10 seeds sequentially (mutates env cleanly)
    if args.compare_orig and exe_orig is not None:
        env_fo = dict(os.environ)
        env_fo["DW8_FORCE_ORIG"] = "1"
        for idx in range(min(10, len(selected))):
            va, score, cl, _meta, run_seed, prof, _b = selected[idx]
            try:
                r_fo = subprocess.run(
                    [exe_opt, "--va", "0x%08X" % va, "--seed", str(run_seed), "--profile", str(prof), "--image", image_bin],
                    capture_output=True, text=True, env=env_fo, timeout=3.0,
                )
                if r_fo.returncode != 0:
                    results[idx] = (idx, va, score, len(cl), False, results[idx][5] + [f"FORCE_ORIG rc={r_fo.returncode}"])
            except subprocess.TimeoutExpired:
                results[idx] = (idx, va, score, len(cl), False, results[idx][5] + ["FORCE_ORIG timeout"])

    for idx, va, score, cl_len, ok, all_mm in results:
        if not ok:
            nfail += 1
            print("[FAIL] %#08x score=%d closure=%d" % (va, score, cl_len))
            for m in all_mm[:40]:
                print("        " + m)
            if len(all_mm) > 40:
                print("        ... %d more" % (len(all_mm) - 40))
        else:
            npass += 1
            passed_vas.add(va)
            if args.verbose or (idx % 100 == 0) or len(selected) <= 30:
                print("[PASS] %#08x score=%d closure=%d" % (va, score, cl_len))

    elapsed = time.monotonic() - t0
    gate_failures = []

    tier1_total = len(tier1_set)
    tier1_passed = len(passed_vas & tier1_set) if tier1_total else 0
    tier1_cov = (tier1_passed / float(tier1_total)) if tier1_total else 1.0
    mxcsr_passed = len(passed_vas & EXACT_18_MXCSR_VAS)

    if tier1_total and not only_want:
        print(
            "[*] Tier-1 PGO hot pure-.text coverage: %d/%d (%.2f%%, required >= %.2f%%)"
            % (tier1_passed, tier1_total, 100.0 * tier1_cov, 100.0 * args.min_tier1_coverage)
        )
        if tier1_cov < args.min_tier1_coverage:
            gate_failures.append(
                f"Tier-1 coverage {tier1_cov:.4f} < {args.min_tier1_coverage:.4f} ({tier1_passed}/{tier1_total})"
            )

    if args.allow_mxcsr and args.funcs_file and args.tier in ("all", "mxcsr") and not only_want:
        print("[*] Exact 18 mxcsr functions verified: %d/18" % mxcsr_passed)
        if mxcsr_passed != 18:
            missing_mx = sorted(hex(v) for v in (EXACT_18_MXCSR_VAS - passed_vas))
            gate_failures.append(f"Expected 18/18 mxcsr functions tested & PASS, got {mxcsr_passed}/18 (missing {missing_mx})")

    if args.min_tested > 0 and npass < args.min_tested:
        gate_failures.append(f"Total PASS functions {npass} < --min-tested {args.min_tested}")

    print("\n==== difftest: %d PASS / %d FAIL (elapsed %.2fs) ====" % (npass, nfail, elapsed))
    for gf in gate_failures:
        print("[GATE-FAIL] " + gf)

    if args.report_out:
        rep = {
            "schema": "dw8-difftest-report/v1",
            "tier": args.tier,
            "max_size": args.max_size,
            "allow_mxcsr": args.allow_mxcsr,
            "allow_rep_string": args.allow_rep_string,
            "compare_orig": args.compare_orig,
            "selected_count": len(selected),
            "pass_count": npass,
            "fail_count": nfail,
            "tier1_total": tier1_total,
            "tier1_passed": tier1_passed,
            "tier1_coverage": round(tier1_cov, 6),
            "mxcsr_18_passed": mxcsr_passed,
            "elapsed_sec": round(elapsed, 3),
            "gate_failures": gate_failures,
            "overall_pass": (nfail == 0 and len(gate_failures) == 0),
        }
        os.makedirs(os.path.dirname(os.path.abspath(args.report_out)), exist_ok=True)
        with open(args.report_out, "w", encoding="utf-8", newline="\n") as rf:
            json.dump(rep, rf, indent=2)
            rf.write("\n")

    return 0 if (nfail == 0 and len(gate_failures) == 0) else 1


if __name__ == "__main__":
    sys.exit(main())
