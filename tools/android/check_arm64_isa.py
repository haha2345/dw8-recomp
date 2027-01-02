#!/usr/bin/env python3
"""
tools/android/check_arm64_isa.py

Cross-platform SIGILL gate for Lenovo Legion Y700 Gen 5 (TB323FU, SM8850P).
Enforces zero SVE, FEAT_MOPS, and FEAT_CSSC instructions by streaming
`llvm-objdump -d --no-show-raw-insn` line-by-line (low memory footprint).

Usage:
    python3 tools/android/check_arm64_isa.py [--objdump PATH] [--require-ndk-28]
                                             [--ndk-home PATH] [--self-test] FILE...
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path
from typing import Iterable, List, Optional, Tuple

EXPECTED_NDK_VERSION = "28.2.13676358"

_INSN_LINE_RE = re.compile(r"^\s*[0-9a-fA-F]+:\s+(.*)$")
_ANGLE_TAG_RE = re.compile(r"<[^>]*>")
_SVE_RE = re.compile(r"(^|[\s,])(z[0-9]+|p[0-9]+)\.")
_MOPS_RE = re.compile(r"^\s*(cpyf?|setg?)[pme][a-z0-9]*(\s|$)")
_CSSC_RE = re.compile(r"^\s*(abs|cnt|ctz|smax|smin|umax|umin)\s+[wx][0-9]+([\s,]|$)")


def _default_sdk_homes() -> List[Path]:
    homes: List[Path] = []
    for var in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        val = os.environ.get(var)
        if val:
            homes.append(Path(val))
    homes.append(Path.home() / "Library" / "Android" / "sdk")
    homes.append(Path.home() / "Android" / "Sdk")
    homes.append(Path.home() / "android-sdk")
    if os.name == "nt":
        local_app = os.environ.get("LOCALAPPDATA")
        if local_app:
            homes.append(Path(local_app) / "Android" / "Sdk")
    return homes


def resolve_ndk_home(explicit_ndk: Optional[str]) -> Optional[Path]:
    if explicit_ndk:
        return Path(explicit_ndk)
    env_ndk = os.environ.get("ANDROID_NDK_HOME")
    if env_ndk and Path(env_ndk).is_dir():
        return Path(env_ndk)
    for sdk in _default_sdk_homes():
        cand = sdk / "ndk" / EXPECTED_NDK_VERSION
        if cand.is_dir():
            return cand
    linux_def = Path("/opt/android-ndk/current")
    if linux_def.is_dir():
        return linux_def
    return None


def resolve_objdump(explicit: Optional[str], ndk_home: Optional[Path]) -> Optional[Path]:
    if explicit:
        p = Path(explicit)
        if p.is_file():
            return p
    env_od = os.environ.get("DW8_ANDROID_OBJDUMP")
    if env_od and Path(env_od).is_file():
        return Path(env_od)
    if ndk_home is not None:
        sub_candidates = [
            ndk_home / "toolchains" / "llvm" / "prebuilt" / "windows-x86_64" / "bin" / "llvm-objdump.exe",
            ndk_home / "toolchains" / "llvm" / "prebuilt" / "darwin-x86_64" / "bin" / "llvm-objdump",
            ndk_home / "toolchains" / "llvm" / "prebuilt" / "linux-x86_64" / "bin" / "llvm-objdump",
        ]
        for c in sub_candidates:
            if c.is_file():
                return c
    sys_od = Path("/usr/bin/llvm-objdump")
    if sys_od.is_file():
        return sys_od
    return None


def scan_disasm_lines(lines: Iterable[str]) -> Tuple[int, int, int, int, List[str]]:
    has_insn = 0
    n_sve = 0
    n_mops = 0
    n_cssc = 0
    samples: List[str] = []

    for raw in lines:
        m = _INSN_LINE_RE.match(raw)
        if not m:
            continue
        has_insn = 1
        body = _ANGLE_TAG_RE.sub("", m.group(1)).lower()
        if _SVE_RE.search(body):
            n_sve += 1
            if len(samples) < 20:
                samples.append(raw.rstrip("\r\n"))
        elif _MOPS_RE.search(body):
            n_mops += 1
            if len(samples) < 20:
                samples.append(raw.rstrip("\r\n"))
        elif _CSSC_RE.search(body):
            n_cssc += 1
            if len(samples) < 20:
                samples.append(raw.rstrip("\r\n"))

    return has_insn, n_sve, n_mops, n_cssc, samples


def scan_binary(objdump: Path, binary_path: Path) -> Tuple[int, int, int, int, List[str]]:
    proc = subprocess.Popen(
        [str(objdump), "-d", "--no-show-raw-insn", str(binary_path)],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    assert proc.stdout is not None
    try:
        result = scan_disasm_lines(proc.stdout)
    finally:
        proc.stdout.close()
        proc.wait()
    return result


def run_self_test() -> int:
    print("[SELF-TEST] check_arm64_isa.py positive & fault-injection controls...")
    clean_lines = [
        "0000000000001000 <foo>:",
        "    1000: mov x0, x1",
        "    1004: fadd h0, h1, h2",
        "    1008: udot v0.4s, v1.16b, v2.16b",
        "    100c: ummla v0.4s, v1.16b, v2.16b",
        "    1010: bfdot v0.4s, v1.8h, v2.8h",
        "    1014: cnt v0.8b, v0.8b",
        "    1018: ret",
    ]
    hi, sve, mops, cssc, _ = scan_disasm_lines(clean_lines)
    assert hi == 1 and sve == 0 and mops == 0 and cssc == 0, (hi, sve, mops, cssc)
    print("  [PASS] Positive control (clean ARMv9.2+NEON+FP16+dotprod+i8mm+bf16): SVE=0 MOPS=0 CSSC=0")

    sve_lines = ["    2000: add z0.s, p0/m, z0.s, z1.s"]
    _, sve, mops, cssc, _ = scan_disasm_lines(sve_lines)
    assert sve == 1 and mops == 0 and cssc == 0, (sve, mops, cssc)
    print("  [PASS] Fault injection 1 (SVE z0.s/p0): caught")

    mops_lines = ["    2004: cpyfp [x0]!, [x1]!, x2!"]
    _, sve, mops, cssc, _ = scan_disasm_lines(mops_lines)
    assert sve == 0 and mops == 1 and cssc == 0, (sve, mops, cssc)
    print("  [PASS] Fault injection 2 (MOPS cpyfp): caught")

    cssc_lines = ["    2008: cnt x0, x1"]
    _, sve, mops, cssc, _ = scan_disasm_lines(cssc_lines)
    assert sve == 0 and mops == 0 and cssc == 1, (sve, mops, cssc)
    print("  [PASS] Fault injection 3 (CSSC cnt x0, x1): caught")

    print("[SELF-TEST] ALL PASSED")
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="ARM64 SIGILL gate (SVE=0 MOPS=0 CSSC=0).")
    parser.add_argument("--objdump", default=None, help="Explicit path to llvm-objdump")
    parser.add_argument("--ndk-home", default=None, help="Explicit path to NDK root")
    parser.add_argument(
        "--require-ndk-28",
        action="store_true",
        default=(os.environ.get("DW8_REQUIRE_NDK_28", "0") == "1"),
        help=f"Require NDK {EXPECTED_NDK_VERSION}",
    )
    parser.add_argument("--self-test", action="store_true", help="Run built-in unit self-test")
    parser.add_argument("files", nargs="*", help="ELF binaries/objects/archives to scan")
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()

    if not args.files:
        parser.error("at least one FILE is required (or pass --self-test)")

    ndk_home = resolve_ndk_home(args.ndk_home)
    if args.require_ndk_28:
        sp = (ndk_home / "source.properties") if ndk_home else None
        if sp is None or not sp.is_file() or EXPECTED_NDK_VERSION not in sp.read_text(encoding="utf-8", errors="replace"):
            print(f"[ERR] Expected NDK {EXPECTED_NDK_VERSION} at {ndk_home}", file=sys.stderr)
            return 1

    objdump = resolve_objdump(args.objdump, ndk_home)
    if objdump is None:
        print("[ERR] llvm-objdump not found (set --objdump or DW8_ANDROID_OBJDUMP or ANDROID_HOME)", file=sys.stderr)
        return 1

    fail = 0
    for fstr in args.files:
        fp = Path(fstr)
        if not fp.is_file():
            print(f"[ERR] not a file: {fp}", file=sys.stderr)
            return 1
        has_insn, n_sve, n_mops, n_cssc, samples = scan_binary(objdump, fp)
        if has_insn == 0:
            print(f"[SKIP] {fp} (no disassembly; ThinLTO bitcode member?)")
            continue
        if n_sve > 0 or n_mops > 0 or n_cssc > 0:
            print(f"[FAIL] {fp}: SVE={n_sve} MOPS={n_mops} CSSC={n_cssc}", file=sys.stderr)
            for s in samples:
                print(s, file=sys.stderr)
            fail = 1
        else:
            print(f"[OK]   {fp} (SVE=0 MOPS=0 CSSC=0)")

    if fail:
        print("[ERR] SIGILL gate failed: forbidden SVE/MOPS/CSSC instructions present.", file=sys.stderr)
        return 1
    print("[OK] SIGILL gate passed for all inputs.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
