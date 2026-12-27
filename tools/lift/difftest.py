#!/usr/bin/env python3
"""
tools/lift/difftest.py

Differential test: run each selected Launch.exe function twice - once through
the lifted C (build/difftest_harness, real dispatch table + flat memory window)
and once through a Unicorn x86-32 reference - from an identical deterministic
seeded CPU state, then compare GPRs, EFLAGS, x87 (st/top/sw), XMM0-7 and every
memory write.

The corpus is pure .text and call-closed: every direct call/jmp target of a
seed (and of its transitive callees) is itself lifted, so the harness's
dispatch() always resolves and Unicorn executes the original x86 bytes. Seeds
with indirect call/jmp, calls into the IAT/COM thunk ranges, or skip-list
instructions (int/hlt/into/bound/cli/sti/in/out/iret/ldmxcsr/stmxcsr, rep
string ops) are rejected, as are functions without a flag-writing instruction
or larger than --max-size.

Usage (under the lifter venv, with Unicorn on PYTHONPATH):
    PYTHONPATH=/home/xx/.local/dw8-pylibs /opt/dw8-venv/bin/python \
        tools/lift/difftest.py [--count N] [--seed S] [--only 0xVA,...]
                               [--max-size 512] [--keep] [--verbose] [--force-image]

Exit code: 0 if every run seed PASSes, 1 otherwise.
"""
import argparse
import os
import struct
import subprocess
import sys

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
LIFTER = os.path.join(REPO, "third_party", "pcrecomp", "tools", "lift", "lift32_cpu.py")
HARNESS_C = os.path.join(REPO, "build", "difftest_harness.c")
WORK = os.path.join(REPO, "build", "difftest_work")

# ---- guest VA layout (must match runtime/core/mem.h) ----
IMAGE_BASE = 0x00400000
TIB_LO, TIB_HI = 0x00010000, 0x00100000
STACK_LO, STACK_HI = 0x0E800000, 0x10000000
HEAP_LO, HEAP_HI = 0x10000000, 0x10200000
ESP0 = 0x0EE00000
FS_HI = 0x00010000          # FS page: fs_base == 0 on both sides (Unicorn FS_BASE is a no-op)
STUB = 0x00200000            # drain-stub page, inside the 0x100000..0x400000 gap
IAT_LO = 0x0E000000          # calls/jmps at or above this are import/COM thunks
TEXT_LO, TEXT_HI = 0x00401000, 0x009D3000

SENTINEL = 0xDEADBEEF        # harness return-address sentinel (value irrelevant to C)

# ---- instruction filters ----
SKIP_MNEM = {
    "int", "int1", "int3", "into", "hlt", "bound", "cli", "sti",
    "in", "insb", "insd", "insw", "out", "outsb", "outsd", "outsw",
    "iret", "iretd", "iretf", "iretq", "ldmxcsr", "stmxcsr",
}
STRING_MNEM = {"movs", "movsb", "movsw", "movsd", "movsq", "stos", "stosb",
               "stosw", "stosd", "stosq", "lods", "lodsb", "lodsw", "lodsd",
               "lodsq", "scas", "scasb", "scasw", "scasd", "scasq",
               "cmps", "cmpsb", "cmpsw", "cmpsd", "cmpsq"}
FLAG_WRITE = {
    "add", "adc", "sub", "sbb", "inc", "dec", "neg", "cmp", "mul", "imul",
    "div", "idiv", "and", "or", "xor", "test", "shl", "shr", "sar", "rol",
    "ror", "rcl", "rcr", "bt", "bts", "btr", "btc", "cmps", "cmpsb", "cmpsw",
    "cmpsd", "cmpsq", "scas", "scasb", "scasw", "scasd", "scasq",
    "comiss", "ucomiss", "comisd", "ucomisd", "fcomi", "fcomip", "fucomi",
    "fucomip",
}
# lock forms the T5 lifter block supports (base mnemonic after "lock ").
LOCK_OK = {
    "add", "adc", "and", "btr", "btc", "bts", "cmpxchg", "cmpxchg8b", "dec",
    "inc", "neg", "not", "or", "sbb", "sub", "xadd", "xchg", "xor",
}


def is_x87(m):
    return m.startswith("f") and len(m) > 1 and m[1].isalpha()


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


def classify(insns):
    """Return (ok, reason, score)."""
    has_flag = False
    score = 1
    for ins in insns:
        m = ins.mnemonic
        if m in SKIP_MNEM:
            return False, "skip:" + m, 0
        if m.startswith("rep ") or m.startswith("repe ") or m.startswith("repz ") \
                or m.startswith("repne ") or m.startswith("repnz "):
            base = m.split()[-1]
            if base in STRING_MNEM:
                return False, "rep string", 0
        if m in ("call", "jmp"):
            op = ins.operands[0]
            if op.type != 2:  # not X86_OP_IMM -> indirect
                return False, "indirect " + m, 0
            if op.imm >= IAT_LO:
                return False, "call thunk", 0
        if m.startswith("lock "):
            base = m[5:]
            if base not in LOCK_OK:
                return False, "lock " + base, 0
            score = 3
        if m in FLAG_WRITE:
            has_flag = True
        if is_x87(m) or m in ("div", "idiv") or m.startswith("cmpxchg"):
            score = 3
        elif m in ("imul", "mul"):
            score = max(score, 2)
    if not has_flag:
        return False, "no flag write", 0
    return True, "ok", score


def call_targets(insns, func_va=None, func_sz=0):
    out = []
    for ins in insns:
        m = ins.mnemonic
        if not ins.operands or ins.operands[0].type != 2:
            continue
        t = ins.operands[0].imm
        if not (TEXT_LO <= t < TEXT_HI):
            continue
        if m in ("call", "jmp"):
            out.append(t)
        elif func_va is not None and (m.startswith("j") or m.startswith("loop")):
            if not (func_va <= t < func_va + func_sz):
                out.append(t)
    return out


def build_corpus(funcs, img, md, max_size):
    """funcs: {va: (size, name)}. Returns list of (va, score, closure)."""
    info = {}
    for va, (size, name) in funcs.items():
        if size > max_size or size == 0:
            continue
        if not (TEXT_LO <= va < TEXT_HI):
            continue
        insns = disasm_func(img, va, size, md)
        if not insns:
            continue
        ok, reason, score = classify(insns)
        if ok:
            info[va] = (score, insns)
    # call-closed closure + purity check (no indirect/thunk/skip anywhere in closure)
    seeds = []
    for va, (score, insns) in info.items():
        closure = {va}
        work = [va]
        pure = True
        while work:
            cur = work.pop()
            cur_sz = funcs.get(cur, (0, ""))[0]
            cins = info[cur][1] if cur in info else disasm_func(img, cur, cur_sz, md)
            for t in call_targets(cins, cur, cur_sz):
                if t not in funcs:
                    pure = False
                    break
                if t not in closure:
                    closure.add(t)
                    work.append(t)
            if not pure:
                break
        if not pure:
            continue
        for c in closure:
            cins = info[c][1] if c in info else disasm_func(img, c, funcs.get(c, (0, ""))[0], md)
            for ins in cins:
                m = ins.mnemonic
                if m in SKIP_MNEM or m.startswith("rep ") or m.startswith("repe ") \
                        or m.startswith("repz ") or m.startswith("repne ") \
                        or m.startswith("repnz "):
                    pure = False
                if m in ("call", "jmp"):
                    op = ins.operands[0]
                    if op.type != 2 or op.imm >= IAT_LO:
                        pure = False
        if pure:
            seeds.append((va, score, closure))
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
#define HEAP_HI   0x10200000u

#define SENTINEL  0xDEADBEEFu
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
    for (uint32_t i = 0; i + 4u <= len; i += 4u) {
        uint32_t oldv, newv;
        memcpy(&oldv, snap + i, 4);
        memcpy(&newv, DW8_PTR(lo + i), 4);
        if (oldv != newv)
            printf("MEMDIFF %s %08X %08X %08X\n", tag, lo + i, oldv, newv);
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
    if (dw8_mem_commit(0, 0x80000000u, DW8_PROT_RWX) != 0) return 11;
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

    /* Overlapping forward memmove check under DW8_FORCE_ORIG=1 */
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

    /* Verify dw8_dispatch_find_lifted + dispatch() hook resolution */
    uint32_t probe_va = g_dw8_lifted_funcs[0].va;
    if (dw8_dispatch_find_lifted(probe_va) != g_dw8_lifted_funcs[0].fn) return 19;
    dw8_lifted_fn orig_p = dw8_dispatch_find_lifted(probe_va);
    if (dw8_register_hook("difftest_probe", probe_va, test_dispatch_hook_fn, &orig_p) != 0) return 20;
    /* Note: under DW8_FORCE_ORIG=1, dw8_hooks resolves back to orig_p; unset temporarily to test hook hit */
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
    g_seed = 1;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--test-crt-force-orig"))
            test_crt_force_orig = 1;
        else if (!strcmp(argv[i], "--va") && i + 1 < argc)
            target_va = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)
            g_seed = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--image") && i + 1 < argc)
            image_path = argv[++i];
        else { fprintf(stderr, "usage: %s --va 0xADDR --seed N --image img.bin\n", argv[0]); return 2; }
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
    if (dw8_mem_commit(0, 0x80000000u, DW8_PROT_RWX) != 0) {
        fprintf(stderr, "dw8_mem_commit(<2GiB) failed\n"); return 3;
    }
    /* Map upper 2 GiB inside the differential test harness only so seeded
     * random 32-bit GPRs >= 0x80000000 match Unicorn's full 4 GiB mem_map. */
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

    fill_range(0, FS_HI);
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
    c.fpu_top = 0; c.fpu_sw = 0; c.fpu_cw_xor = 0;
    c.fs_base = 0;
    c.cs = c.ds = c.es = c.fs = c.gs = c.ss = 0x23;
    c.esp = ESP0;
    wr32(ESP0, SENTINEL);
    for (uint32_t i = 1; i <= 16u; ++i)
        wr32(ESP0 + 4u * i, pattern32(ESP0 + 4u * i) ^ 0xA5A5A5A5u);

    uint8_t *s_fs  = snapshot(0, FS_HI);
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
    diff_range("fs", 0, s_fs, FS_HI);
    diff_range("img", img_lo, s_img, img_len);
    diff_range("tib", TIB_LO, s_tib, TIB_HI - TIB_LO);
    diff_range("stk", STACK_LO, s_stk, STACK_HI - STACK_LO);
    diff_range("hp", HEAP_LO, s_hp, HEAP_HI - HEAP_LO);
    printf("DONE\n");
    free(s_fs); free(s_img); free(s_tib); free(s_stk); free(s_hp); free(img);
    return 0;
}
"""


def _emit_dw8_corpus_c(targets, pe_path, funcs_txt, out_c, list_h, optimized=True, hot_abi=False, x87_strict=False):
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
        parse_relocs_and_iat,
    )
    from dw8_opt_pass import rewrite_indirect_inline_caches, solve_interproc_eflags_scc

    pe = pefile.PE(pe_path, fast_load=True)
    image_base = pe.OPTIONAL_HEADER.ImageBase
    image_size = pe.OPTIONAL_HEADER.SizeOfImage
    lift32_cpu.IMAGE_BASE = image_base

    def read_va(va, n):
        return pe.get_data(va - image_base, n)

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
        sz = bounds.get(va, 0)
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

    parts = [
        "#define DW8_USE_LOCAL_MEM 1",
        '#include "cpu.h"',
        '#include "cpu_fpu_ext.h"',
        '#include "dw8_abi.h"',
        "extern void dw8_crt_native_memcpy(CPU *c);",
        "extern void dw8_crt_native_memmove(CPU *c);",
        "extern void dw8_crt_native_memset(CPU *c);",
        "",
    ]
    for va in sorted(ir_map):
        parts.append(f"extern void L_{va:08X}(CPU *c);")
    parts.append("")
    for va in sorted(ir_map):
        insns, end, labels, jumptables = ir_map[va]
        if optimized:
            body = lifter.emit_function_ir(va, end, insns, labels, jumptables, ret_live_out=rlo[va])
        else:
            # Baseline _orig unoptimized emit (no flag DCE, no peephole, no TBAA, no SSA, no HOT_ABI)
            lifter.func_start, lifter.func_end = va, end
            lifter.jumptables = jumptables
            b = [f"void L_{va:08X}(CPU * __restrict c)", "{", "    uint8_t * const _dw8_m = DW8_MEM_BASE_PTR;", "    (void)_dw8_m;"]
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

    with open(out_c, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    with open(list_h, "w", encoding="utf-8", newline="\n") as f:
        f.write("#define LIFTED_FUNCS(X) \\\n")
        for va in sorted(ir_map):
            f.write(f"    X({va:08X}) \\\n")
        f.write("\n")


def _compile_harness(harness_c, gen_c, exe, work, opt_flags=None):
    cc = "/usr/bin/clang" if os.path.exists("/usr/bin/clang") else "clang"
    extra = opt_flags if opt_flags else ["-O1", "-g"]
    cmd = [cc, "-std=c11"] + extra + [
        "-Wno-unused-label",
        "-Wno-unused-variable",
        "-Wno-parentheses-equality",
        "-I" + os.path.join(REPO, "runtime", "core"),
        "-I" + os.path.join(REPO, "runtime", "hooks"),
        "-I" + os.path.join(REPO, "runtime", "sim"),
        "-I" + os.path.join(REPO, "runtime", "win32"),
        "-I" + os.path.join(REPO, "runtime", "d3d9_bridge"),
        "-I" + work,
        harness_c, gen_c,
        os.path.join(REPO, "runtime", "core", "mem.c"),
        os.path.join(REPO, "runtime", "core", "dispatch.c"),
        os.path.join(REPO, "runtime", "hooks", "dw8_hooks.c"),
        os.path.join(REPO, "runtime", "sim", "y700_sim.c"),
        os.path.join(REPO, "runtime", "win32", "seh_unwinder.c"),
        os.path.join(REPO, "runtime", "d3d9_bridge", "y700_glyphs.c"),
        "-o", exe, "-lm", "-lpthread",
    ]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stdout + r.stderr)
        raise SystemExit("compile failed: " + exe)
    return exe


# ---------------------------------------------------------------- lift+build
def lift_and_build(seeds, closure, pe_path, funcs_txt, work, compare_orig=False, hot_abi=False, x87_strict=False):
    targets = sorted(set(list(seeds) + list(closure)))
    harness_c = os.path.join(work, "difftest_harness.c")
    with open(harness_c, "w", encoding="utf-8", newline="\n") as f:
        f.write(HARNESS_TEMPLATE)

    list_h = os.path.join(work, "dw8_lifted_difftest_list.h")
    gen_opt = os.path.join(work, "difftest_opt.c")
    _emit_dw8_corpus_c(targets, pe_path, funcs_txt, gen_opt, list_h, optimized=True, hot_abi=hot_abi, x87_strict=x87_strict)
    exe_opt = _compile_harness(harness_c, gen_opt, os.path.join(work, "difftest_harness_opt"), work)

    exe_orig = None
    if compare_orig:
        gen_orig = os.path.join(work, "difftest_orig.c")
        _emit_dw8_corpus_c(targets, pe_path, funcs_txt, gen_orig, list_h, optimized=False, hot_abi=False, x87_strict=False)
        exe_orig = _compile_harness(harness_c, gen_orig, os.path.join(work, "difftest_harness_orig"), work)

    return exe_opt, exe_orig


# ---------------------------------------------------------------- harness run
def run_harness(exe, va, seed, image_bin, timeout_s=2.0):
    try:
        r = subprocess.run([exe, "--va", "0x%08X" % va, "--seed", str(seed),
                            "--image", image_bin], capture_output=True, text=True,
                           timeout=timeout_s)
    except subprocess.TimeoutExpired:
        return None, "timeout"
    if r.returncode != 0:
        return None, r.stderr.strip()
    st = {"gpr": {}, "flags": {}, "x87": {}, "xmm": {}, "mem": []}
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
        elif p[0] == "MEMDIFF":
            st["mem"].append((p[1], int(p[2], 16), int(p[3], 16), int(p[4], 16)))
    return st, None


# ---------------------------------------------------------------- unicorn run
def build_stub():
    """Return (code_bytes, stop_ret_va, drain_start_va, drain_end_va).
    First emu_start stops at STUB (`jmp $`) BEFORE fnstsw clobbers AX;
    second emu_start executes the x87 drain starting at STUB+2."""
    s = bytearray()
    s += bytes([0xEB, 0xFE])                                   # STUB+0: jmp $ (ret target)
    drain_start = STUB + len(s)
    s += bytes([0xDF, 0xE0])                                   # fnstsw ax
    s += bytes([0x66, 0xA3]) + struct.pack("<I", STUB + 0x1000)
    for i in range(8):
        s += bytes([0xDD, 0x1D]) + struct.pack("<I", STUB + 0x1010 + 8 * i)
    drain_end = STUB + len(s)
    s += bytes([0xEB, 0xFE])                                   # jmp $
    return bytes(s), STUB, drain_start, drain_end


def build_fill(lo, hi, seed):
    """pattern32 fill buffer for [lo, hi) - built once per run, reused per seed."""
    buf = bytearray(hi - lo)
    for a in range(lo, hi, 4):
        struct.pack_into("<I", buf, a - lo, pattern32(a, seed))
    return bytes(buf)


def run_unicorn(img, va, seed, fills):
    from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_PROT_ALL
    import unicorn.x86_const as x86c

    uc = Uc(UC_ARCH_X86, UC_MODE_32)

    # Map the ENTIRE 4 GiB window (mirrors the harness's full-window commit):
    # seeded GPRs are random and may be dereferenced anywhere.
    uc.mem_map(0, 0x100000000, UC_PROT_ALL)
    uc.mem_write(IMAGE_BASE, img)
    for lo, buf in fills:
        uc.mem_write(lo, buf)

    rng = Rng(seed)
    for name in ("EAX", "ECX", "EDX", "EBX", "EBP", "ESI", "EDI"):
        uc.reg_write(getattr(x86c, "UC_X86_REG_" + name), rng.next32())
    uc.reg_write(x86c.UC_X86_REG_EIP, va)
    uc.reg_write(x86c.UC_X86_REG_ESP, ESP0)
    uc.reg_write(x86c.UC_X86_REG_EFLAGS, 0)
    # NB: no FS_BASE write - it is a no-op in Unicorn 2.x, and both sides use
    # fs_base == 0 (the FS page at 0x0..FS_HI is part of fills).
    uc.reg_write(x86c.UC_X86_REG_FPCW, 0x027F)
    uc.mem_write(ESP0, struct.pack("<I", STUB))
    for i in range(1, 17):
        uc.mem_write(ESP0 + 4 * i, struct.pack("<I", pattern32(ESP0 + 4 * i, seed) ^ 0xA5A5A5A5))

    # snapshot for memory diff
    def snap(lo, n):
        return bytes(uc.mem_read(lo, n))

    s_fs = snap(0, FS_HI)
    s_img = snap(IMAGE_BASE, len(img))
    s_tib = snap(TIB_LO, TIB_HI - TIB_LO)
    s_stk = snap(STACK_LO, STACK_HI - STACK_LO)
    s_hp = snap(HEAP_LO, HEAP_HI - HEAP_LO)

    stub, until_ret, drain_start, drain_end = build_stub()
    uc.mem_write(STUB, stub)

    err = None
    timed_out = False
    try:
        uc.emu_start(va, until_ret, count=400_000)
        if uc.reg_read(x86c.UC_X86_REG_EIP) != until_ret:
            err = "timeout"
            timed_out = True
    except Exception as e:
        err = str(e)

    st = {"gpr": {}, "flags": {}, "x87": {}, "xmm": {}, "mem": [], "err": err, "timeout": timed_out}
    if err:
        return st
    for name in ("EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI"):
        st["gpr"][name.lower()] = uc.reg_read(getattr(x86c, "UC_X86_REG_" + name)) & 0xFFFFFFFF
    ef = uc.reg_read(x86c.UC_X86_REG_EFLAGS)
    st["flags"] = {"cf": ef & 1, "pf": (ef >> 2) & 1, "af": (ef >> 4) & 1,
                   "zf": (ef >> 6) & 1, "sf": (ef >> 7) & 1, "df": (ef >> 10) & 1,
                   "of": (ef >> 11) & 1}
    for i in range(8):
        v = uc.reg_read(getattr(x86c, "UC_X86_REG_XMM%d" % i))
        if isinstance(v, tuple):
            lo, hi = v
        else:
            lo, hi = v, 0
        st["xmm"][i] = [lo & 0xFFFFFFFF, (lo >> 32) & 0xFFFFFFFF,
                        hi & 0xFFFFFFFF, (hi >> 32) & 0xFFFFFFFF]
    try:
        uc.emu_start(drain_start, drain_end, count=100)
    except Exception as e:
        st["err"] = "x87 drain: " + str(e)
        return st
    sw = struct.unpack("<H", uc.mem_read(STUB + 0x1000, 2))[0]
    st["x87"]["sw"] = sw & 0x473F
    st["x87"]["top"] = (sw >> 11) & 7
    # drain stores logical st(j) at STUB+0x1010+8j; logical j = physical (top+j)&7
    log = [struct.unpack("<Q", uc.mem_read(STUB + 0x1010 + 8 * j, 8))[0] for j in range(8)]
    top = st["x87"]["top"]
    for p in range(8):
        st["x87"]["st%d" % p] = log[(p - top) & 7]

    def diff(tag, lo, old, new):
        for i in range(0, len(old) - 3, 4):
            o = struct.unpack_from("<I", old, i)[0]
            n = struct.unpack_from("<I", new, i)[0]
            if o != n:
                st["mem"].append((tag, lo + i, o, n))

    diff("fs", 0, s_fs, snap(0, FS_HI))
    diff("img", IMAGE_BASE, s_img, snap(IMAGE_BASE, len(img)))
    diff("tib", TIB_LO, s_tib, snap(TIB_LO, TIB_HI - TIB_LO))
    diff("stk", STACK_LO, s_stk, snap(STACK_LO, STACK_HI - STACK_LO))
    diff("hp", HEAP_LO, s_hp, snap(HEAP_LO, HEAP_HI - HEAP_LO))
    return st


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
def compare(a, b, label_a="C", label_b="U", ulp_max=1, check_all_fpu_sw=False, check_dead_stack=True, check_af=True, orig_ref=None):
    """Return list of mismatch strings (empty == PASS)."""
    out = []
    for r in ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"):
        va_r = a["gpr"].get(r, 0)
        vb_r = b["gpr"].get(r, 0)
        if va_r != vb_r:
            # Unicorn (QEMU SoftFloat) does not model x87 exception flags (bits 0-5, 0x003F);
            # when fnstsw ax leaks fpu_sw into eax and OPT matches ORIG bit-for-bit,
            # ignore only the 0x003F exception bit delta vs Unicorn.
            if (not check_all_fpu_sw and r == "eax" and ((va_r ^ vb_r) & ~0x3F) == 0
                    and (va_r & 0x3F) != 0 and (va_r & 0x3F) == (a["x87"].get("sw", 0) & 0x3F)
                    and (orig_ref is None or orig_ref["gpr"].get("eax", 0) == va_r)):
                continue
            out.append("GPR %s: %s=%08X %s=%08X" % (r, label_a, va_r, label_b, vb_r))
    for f in ("cf", "zf", "sf", "of", "pf", "af", "df"):
        if f == "af" and not check_af:
            continue
        if a["flags"].get(f) != b["flags"].get(f):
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
    final_esp = min(a["gpr"].get("esp", ESP0), b["gpr"].get("esp", ESP0))
    am = {(t, va): (o, n) for (t, va, o, n) in a["mem"]}
    bm = {(t, va): (o, n) for (t, va, o, n) in b["mem"]}
    for k in sorted(set(am) | set(bm)):
        if not check_dead_stack and k[0] == "stk" and k[1] < final_esp:
            continue
        if am.get(k) != bm.get(k):
            out.append("MEM %s %08X: %s=%s %s=%s" % (k[0], k[1], label_a, am.get(k), label_b, bm.get(k)))
    return out


# ---------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--count", type=int, default=24)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--pe", default=os.path.join(REPO, "..", "DW8", "Launch.exe"))
    ap.add_argument("--funcs", default=os.path.join(REPO, "analysis", "Launch_funcs.txt"))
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
    args = ap.parse_args()

    use_hot_abi = args.hot_abi or args.compare_orig
    ulp_max = args.ulp_strict if args.strict_x87 else args.ulp_fast

    pe_path = os.path.abspath(args.pe)
    os.makedirs(WORK, exist_ok=True)
    image_bin = os.path.join(WORK, "image.bin")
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
    print("[*] %d functions in funcs.txt" % len(funcs))

    from capstone import Cs, CS_ARCH_X86, CS_MODE_32
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True

    all_seeds = build_corpus(funcs, img, md, args.max_size)
    print("[*] %d pure call-closed seeds (after filters)" % len(all_seeds))
    if args.only:
        want = {int(x, 16) for x in args.only.split(",")}
        all_seeds = [s for s in all_seeds if s[0] in want]

    fills_cache = {}
    def get_fills(sval):
        if sval not in fills_cache:
            fills_cache[sval] = [
                (0, build_fill(0, FS_HI, sval)),
                (TIB_LO, build_fill(TIB_LO, TIB_HI, sval)),
                (STACK_LO, build_fill(STACK_LO, STACK_HI, sval)),
                (HEAP_LO, build_fill(HEAP_LO, HEAP_HI, sval)),
            ]
        return fills_cache[sval]

    # Pre-select args.count seeds whose x86 execution terminates in Unicorn
    # within 400k steps (retrying up to 16 deterministic subseeds if random
    # args.seed triggers an unbounded float/counter loop in x86 itself).
    selected = []
    for va, score, cl in all_seeds:
        if len(selected) >= args.count:
            break
        chosen_seed = None
        chosen_uni = None
        for off in range(17):
            sval = args.seed + off
            b = run_unicorn(img, va, sval, get_fills(sval))
            if not b.get("timeout"):
                chosen_seed = sval
                chosen_uni = b
                break
        if chosen_seed is None and args.only:
            chosen_seed = args.seed
            chosen_uni = run_unicorn(img, va, chosen_seed, get_fills(chosen_seed))
        if chosen_seed is not None:
            selected.append((va, score, cl, chosen_seed, chosen_uni))

    print("[*] selected %d seeds (compare_orig=%s, hot_abi=%s, strict_x87=%s, ulp_max=%d)" %
          (len(selected), args.compare_orig, use_hot_abi, args.strict_x87, ulp_max))

    closure = set()
    for _, _, cl, _, _ in selected:
        closure |= cl
    print("[*] lift set: %d funcs (seeds + %d closure)" % (len(selected) + len(closure), len(closure)))

    exe_opt, exe_orig = lift_and_build(
        [s[0] for s in selected],
        closure,
        pe_path,
        args.funcs,
        WORK,
        compare_orig=args.compare_orig,
        hot_abi=use_hot_abi,
        x87_strict=args.strict_x87,
    )
    print("[*] harness built: opt=%s orig=%s" % (exe_opt, exe_orig))
    print("[*] fill buffers built (fs/tib/stk/hp)")

    if args.compare_orig:
        env_crt = dict(os.environ)
        env_crt["DW8_FORCE_ORIG"] = "1"
        rc_crt = subprocess.run([exe_opt, "--test-crt-force-orig"],
                                capture_output=True, text=True, env=env_crt, timeout=5.0)
        if rc_crt.returncode != 0:
            print("[FAIL] CRT DW8_FORCE_ORIG=1 & dispatch hook selftest rc=%d: %s" %
                  (rc_crt.returncode, (rc_crt.stdout + rc_crt.stderr).strip()))
            return 1
        print("[PASS] CRT DW8_FORCE_ORIG=1 & dispatch hook selftest")

    npass = nfail = 0
    for idx, (va, score, cl, run_seed, b) in enumerate(selected):
        a, aerr = run_harness(exe_opt, va, run_seed, image_bin)
        if a is None:
            print("[FAIL] %#08x opt harness error: %s" % (va, aerr or "non-zero exit / signal"))
            nfail += 1
            continue

        all_mm = []
        o = None
        if exe_orig is not None:
            o, oerr = run_harness(exe_orig, va, run_seed, image_bin)
            if o is None:
                print("[FAIL] %#08x orig harness error: %s" % (va, oerr or "non-zero exit / signal"))
                nfail += 1
                continue
            all_mm.extend(
                compare(a, o, label_a="OPT", label_b="ORIG", ulp_max=ulp_max,
                        check_all_fpu_sw=True, check_dead_stack=(not use_hot_abi),
                        check_af=False)
            )

        if b.get("err"):
            print("[FAIL] %#08x unicorn error: %s" % (va, b["err"]))
            nfail += 1
            continue
        all_mm.extend(
            compare(a, b, label_a="OPT", label_b="UNI", ulp_max=ulp_max,
                    check_all_fpu_sw=False, check_dead_stack=(not use_hot_abi),
                    check_af=False, orig_ref=o)
        )

        # Spot-check DW8_FORCE_ORIG=1 weak-symbol fallback on first 10 seeds
        if args.compare_orig and idx < 10 and exe_orig is not None:
            old_fo = os.environ.get("DW8_FORCE_ORIG")
            os.environ["DW8_FORCE_ORIG"] = "1"
            fo, ferr = run_harness(exe_opt, va, run_seed, image_bin)
            if old_fo is None:
                os.environ.pop("DW8_FORCE_ORIG", None)
            else:
                os.environ["DW8_FORCE_ORIG"] = old_fo
            if fo is None:
                all_mm.append("FORCE_ORIG error: %s" % (ferr or "signal"))
            else:
                all_mm.extend(
                    compare(fo, o, label_a="FORCE_ORIG", label_b="ORIG", ulp_max=0,
                            check_all_fpu_sw=True, check_dead_stack=True, check_af=True)
                )

        if all_mm:
            nfail += 1
            print("[FAIL] %#08x score=%d closure=%d" % (va, score, len(cl)))
            for m in all_mm[:40]:
                print("        " + m)
            if len(all_mm) > 40:
                print("        ... %d more" % (len(all_mm) - 40))
        else:
            npass += 1
            if args.verbose or (idx % 20 == 0) or len(selected) <= 30:
                print("[PASS] %#08x score=%d closure=%d" % (va, score, len(cl)))
    print("\n==== difftest: %d PASS / %d FAIL ====" % (npass, nfail))
    return 0 if nfail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())