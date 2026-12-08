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

Output:
  - Filters to real .text functions (default 0x00401000 <= va < 0x009D3000),
    skipping dead .bind functions (va >= 0x00D88000) and non-.text false hits.
  - Emits chunked C files: generated/chunks/dw8_chunk_000.c .. dw8_chunk_NNN.c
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

import pefile
import lift32_cpu
from lift32_cpu import Lifter, REP_PREFIXES, STRING_OPS, load_bounds

DEFAULT_PE = "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8/Launch.exe"
DEFAULT_FUNCS = str(REPO_ROOT / "analysis" / "Launch_funcs.txt")
DEFAULT_OUT_DIR = str(REPO_ROOT / "generated" / "chunks")
DEFAULT_TEXT_START = 0x00401000
DEFAULT_TEXT_END = 0x009D3000


class DW8Lifter(Lifter):
    """Lifter subclass covering every remaining opcode in Launch.exe (.text)."""

    def __init__(self, pe_path, image_base, image_size, read_va=None):
        super().__init__(pe_path, image_size, read_va)
        self.image_lo = image_base
        self.image_hi = image_base + image_size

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


def parse_relocs(pe, image_base):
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
    for m in re.finditer(r"dispatch(?:_jmp)?\(c, 0x([0-9A-Fa-f]{6,8})u\)", text):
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


def main():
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
            '#include "cpu.h"',
            '#include "cpu_fpu_ext.h"',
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
                '#include "cpu.h"',
                '#include "cpu_fpu_ext.h"',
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
    table_path = write_lifted_table(args.out_dir, lifted_vas)
    print(
        f"[*] Done: {len(lifted_vas)} functions across {len(chunk_files)} chunks "
        f"({total_lines:,} lines, closure_rounds={closure_round}) + {os.path.basename(table_path)}",
        file=sys.stderr,
    )
    print(f"[*] Remaining RECOMP_TODO count: {total_todos}", file=sys.stderr)
    if total_todos:
        for line, cnt in todo_counts.most_common(20):
            print(f"    {cnt:4d}x  {line}", file=sys.stderr)


if __name__ == "__main__":
    main()
