#!/usr/bin/env python3
"""
tools/android/check_x28_abi.py

Static binary ABI hard-gate for -ffixed-x28 isolation (SPEC §9.1.2):
  Gate A: Scan dw8_runtime (.a/.o) + libdw8_lifted_arm64.a with llvm-objdump -d.
          Assert ZERO writes/clobbers to x28/w28 outside the runtime/debug/x28_boundary.h whitelist.
  Gate B: Scan non-x28 objects (jni_bridge.cpp.o, dw8_crash_handler.c.o, dw8_ring_log.c.o,
          dw8_bug_bundle.c.o) with llvm-nm / llvm-objdump -d. Assert ZERO reference to dw8_x28_base.
  Gate C: Preprocess check (`clang -dM -E`) verifying DW8_USE_FIXED_X28 is NOT defined
          on dw8recomp non-x28 translation units.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path
from typing import Iterable, List, Optional, Set, Tuple

WHITELIST_FUNCS: Set[str] = {
    "dw8_x28_enter_host",
    "dw8_x28_exit_host",
    "dw8_x28_reload_base",
    "dw8_x28_ensure_base",
    "dw8_x28_trampoline",
    "dw8_x28_call_guest",
    "dw8_x28_dispatch",
    "dw8_x28_trampoline6",
    "dw8_x28_trampoline9",
    "dw8_x28_trampoline_iif",
    "dw8_x28_trampoline_touch",
    "dispatch",
}

DEFAULT_NDK_BIN = "/opt/android-ndk/current/toolchains/llvm/prebuilt/linux-x86_64/bin"

# Function header in llvm-objdump -d output: "0000000000001234 <func_name>:"
_RE_FUNC_HDR = re.compile(r"^[0-9a-fA-F]+\s+<([^>]+)>:")
# Instruction line: "   1234: 12345678\tmnemonic\toperands"
_RE_INSN = re.compile(r"^\s*[0-9a-fA-F]+:\s+(?:[0-9a-fA-F]{2,8}\s+)+([a-zA-Z0-9_.]+)\s*(.*)$")
_RE_X28_TOK = re.compile(r"\b[xw]28\b")
_RE_WRITEBACK_PRE = re.compile(r"\[\s*x28\b[^\]]*\]!")
_RE_WRITEBACK_POST = re.compile(r"\[\s*x28\s*\]\s*,")

# Instructions that do NOT write their first operand (stores / compares / branches / tests)
_NON_WRITING_MNEMONICS: Set[str] = {
    "str", "strb", "strh", "sturb", "sturh", "stur", "stp", "stnp", "stlr", "stlrb", "stlrh",
    "stxr", "stlxr", "stxrb", "stxrh", "stxp", "stlxp",
    "cmp", "cmn", "tst", "ccmp", "ccmn", "fcmp", "fcmpe",
    "cbz", "cbnz", "tbz", "tbnz", "b", "bl", "br", "blr", "ret",
    "prfm", "prfum", "dc", "ic",
}


def find_tool(name: str, explicit: Optional[str] = None) -> str:
    if explicit:
        return explicit
    cands = []
    ndk_env = os.environ.get("ANDROID_NDK_HOME")
    if ndk_env:
        for tag in ("darwin-x86_64", "linux-x86_64", "windows-x86_64"):
            cands.append(Path(ndk_env) / "toolchains" / "llvm" / "prebuilt" / tag / "bin" / name)
    cands.append(Path.home() / "Library/Android/sdk/ndk/28.2.13676358/toolchains/llvm/prebuilt/darwin-x86_64/bin" / name)
    cands.append(Path(DEFAULT_NDK_BIN) / name)
    for c in cands:
        if c.exists():
            return str(c)
    return name


def _is_whitelisted_func(func_name: str) -> bool:
    if func_name in WHITELIST_FUNCS:
        return True
    # Allow compiler-generated local clones/suffixes only if exact base is whitelisted?
    # Keep strict: exact match or ".cold" split of dispatch
    base = re.sub(r"\.cold(?:\.\d+)?$", "", func_name)
    return base in WHITELIST_FUNCS


def instruction_writes_x28(mnemonic: str, operands: str) -> bool:
    mn = mnemonic.lower()
    ops = operands.split("//", 1)[0].split(";", 1)[0].strip()
    if not ops:
        return False

    # Pre-index or post-index writeback on base register x28 always modifies x28
    if _RE_WRITEBACK_PRE.search(ops) or _RE_WRITEBACK_POST.search(ops):
        return True

    # ldp / ldnp writes first TWO operands: ldp xt1, xt2, [xn...]
    if mn in ("ldp", "ldnp"):
        parts = [p.strip() for p in ops.split(",")]
        for p in parts[:2]:
            if _RE_X28_TOK.fullmatch(p):
                return True
        return False

    # ldxr / ldaxr / ldxp / ldaxp / cas / swp etc.
    if mn in ("ldxp", "ldaxp", "stxr", "stlxr", "stxrb", "stxrh"):
        parts = [p.strip() for p in ops.split(",")]
        if mn in ("ldxp", "ldaxp"):
            return any(_RE_X28_TOK.fullmatch(p) for p in parts[:2])
        return bool(parts and _RE_X28_TOK.fullmatch(parts[0]))

    if mn in _NON_WRITING_MNEMONICS or mn.startswith("b."):
        return False

    # General ARM64 ALU/load/move: first operand is destination
    first_op = ops.split(",", 1)[0].strip()
    return bool(_RE_X28_TOK.fullmatch(first_op))


def scan_disasm_gate_a(disasm_text: str, label: str = "<input>") -> List[str]:
    violations: List[str] = []
    cur_func = "<unknown>"
    for line in disasm_text.splitlines():
        mh = _RE_FUNC_HDR.match(line)
        if mh:
            cur_func = mh.group(1)
            continue
        mi = _RE_INSN.match(line)
        if not mi:
            continue
        mnemonic, operands = mi.group(1), mi.group(2)
        if instruction_writes_x28(mnemonic, operands) and not _is_whitelisted_func(cur_func):
            violations.append(f"[Gate A] {label}: {cur_func}: {line.strip()}")
    return violations


def scan_syms_gate_b(nm_text: str, disasm_text: str = "", label: str = "<input>") -> List[str]:
    violations: List[str] = []
    for line in nm_text.splitlines():
        if "dw8_x28_base" in line:
            violations.append(f"[Gate B sym] {label}: forbidden reference to dw8_x28_base: {line.strip()}")
    for line in disasm_text.splitlines():
        if "dw8_x28_base" in line:
            violations.append(f"[Gate B disasm] {label}: forbidden reference to dw8_x28_base: {line.strip()}")
    return violations


def scan_macros_gate_c(macros_text: str, label: str = "<input>") -> List[str]:
    violations: List[str] = []
    for line in macros_text.splitlines():
        if re.match(r"^\s*#define\s+DW8_USE_FIXED_X28\b", line):
            violations.append(f"[Gate C] {label}: DW8_USE_FIXED_X28 MUST NOT be defined: {line.strip()}")
    return violations


def run_cmd(cmd: List[str]) -> Tuple[int, str, str]:
    p = subprocess.run(cmd, text=True, capture_output=True, check=False)
    return p.returncode, p.stdout, p.stderr


def check_gate_a_paths(paths: Iterable[str], objdump_bin: str) -> List[str]:
    violations: List[str] = []
    for path in paths:
        rc, out, err = run_cmd([objdump_bin, "-d", "--disassemble", path])
        if rc != 0:
            violations.append(f"[Gate A] failed to disassemble {path}: {err.strip()}")
            continue
        violations.extend(scan_disasm_gate_a(out, label=path))
    return violations


def check_gate_b_paths(paths: Iterable[str], nm_bin: str, objdump_bin: str) -> List[str]:
    violations: List[str] = []
    for path in paths:
        rc_nm, out_nm, err_nm = run_cmd([nm_bin, "-u", path])
        if rc_nm != 0:
            # Try full nm without -u
            rc_nm, out_nm, err_nm = run_cmd([nm_bin, path])
        if rc_nm != 0:
            violations.append(f"[Gate B] failed to run llvm-nm on {path}: {err_nm.strip()}")
            continue
        rc_od, out_od, _ = run_cmd([objdump_bin, "-d", path])
        violations.extend(scan_syms_gate_b(out_nm, out_od if rc_od == 0 else "", label=path))
    return violations


def check_gate_c_tu(clang_bin: str, tu_path: str, extra_flags: List[str]) -> List[str]:
    cmd = [clang_bin, *extra_flags, "-dM", "-E", tu_path]
    rc, out, err = run_cmd(cmd)
    if rc != 0:
        return [f"[Gate C] failed to preprocess {tu_path}: {err.strip()}"]
    return scan_macros_gate_c(out, label=tu_path)


def run_self_test() -> int:
    good_a = """
0000000000000100 <normal_runtime_fn>:
 100: f9400380\tldr\tx0, [x28]
 104: f9000380\tstr\tx0, [x28, #8]
 108: 8b010380\tadd\tx0, x28, x1
0000000000000200 <dw8_x28_reload_base>:
 200: f940001c\tldr\tx28, [x0]
0000000000000300 <dispatch>:
 300: aa0003fc\tmov\tx28, x0
"""
    assert scan_disasm_gate_a(good_a, "good_a.o") == []

    bad_a = """
0000000000000100 <bad_clobber_fn>:
 100: aa0003fc\tmov\tx28, x0
 104: a940701c\tldp\tx0, x28, [x0]
 108: f8408780\tldr\tx0, [x28], #8
 10c: f9400780\tldr\tx0, [x28, #8]!
 110: 5280003c\tmov\tw28, #1
"""
    v_a = scan_disasm_gate_a(bad_a, "bad_a.o")
    assert len(v_a) == 5, f"expected 5 violations, got {len(v_a)}: {v_a}"

    good_b_nm = "         U openat\n         U write\n"
    assert scan_syms_gate_b(good_b_nm, "", "dw8_crash_handler.c.o") == []

    bad_b_nm = "         U dw8_x28_base\n"
    assert len(scan_syms_gate_b(bad_b_nm, "", "bad_jni.o")) == 1

    good_c = "#define __aarch64__ 1\n#define DW8_OTHER 1\n"
    assert scan_macros_gate_c(good_c, "dw8_crash_handler.c") == []

    bad_c = "#define DW8_USE_FIXED_X28 1\n"
    assert len(scan_macros_gate_c(bad_c, "polluted_jni.cpp")) == 1

    print("check_x28_abi.py self-test: PASS (Gate A + Gate B + Gate C good/bad cases)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify -ffixed-x28 ABI isolation (Gates A/B/C)")
    ap.add_argument("--gate-a", nargs="*", default=[], help="x28-reserved archives/objects (dw8_runtime, libdw8_lifted_arm64.a)")
    ap.add_argument("--gate-b", nargs="*", default=[], help="non-x28 objects (jni_bridge.cpp.o, dw8_crash_handler.c.o, dw8_ring_log.c.o)")
    ap.add_argument("--gate-c-tu", nargs="*", default=[], help="non-x28 source TUs for -dM -E macro check")
    ap.add_argument("--gate-c-flag", action="append", default=[], help="Extra flag passed to clang for Gate C (repeatable)")
    ap.add_argument("--objdump", default=None, help="Explicit path to llvm-objdump")
    ap.add_argument("--nm", default=None, help="Explicit path to llvm-nm")
    ap.add_argument("--clang", default=None, help="Explicit path to clang for Gate C")
    ap.add_argument("--self-test", action="store_true", help="Run built-in self-tests")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    objdump_bin = find_tool("llvm-objdump", args.objdump)
    nm_bin = find_tool("llvm-nm", args.nm)
    clang_bin = find_tool("aarch64-linux-android29-clang", args.clang) if args.clang is None else args.clang

    violations: List[str] = []
    if args.gate_a:
        violations.extend(check_gate_a_paths(args.gate_a, objdump_bin))
    if args.gate_b:
        violations.extend(check_gate_b_paths(args.gate_b, nm_bin, objdump_bin))
    for tu in args.gate_c_tu:
        violations.extend(check_gate_c_tu(clang_bin, tu, args.gate_c_flag))

    if not args.gate_a and not args.gate_b and not args.gate_c_tu:
        ap.print_help()
        return 1

    if violations:
        print("check_x28_abi.py: FAILED", file=sys.stderr)
        for v in violations:
            print(f"  {v}", file=sys.stderr)
        return 1

    print(
        f"check_x28_abi.py: PASS "
        f"(gate_a={len(args.gate_a)}, gate_b={len(args.gate_b)}, gate_c={len(args.gate_c_tu)})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
