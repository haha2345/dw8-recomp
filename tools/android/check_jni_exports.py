#!/usr/bin/env python3
"""
tools/android/check_jni_exports.py

Dynamically scans android/app/src/main/java/**/*.kt for ALL `external fun`
declarations, derives expected JNI symbol names Java_<pkg>_<Class>_<method>
(handling nested classes, JNI character escaping, and overloaded methods),
and compares 1:1 bidirectionally against `llvm-nm -D --defined-only <so>`
exports matching Java_com_dw8recomp_*.

Usage:
  check_jni_exports.py --java-dir <dir> --so <libdw8recomp.so> [--llvm-nm <path>]
  check_jni_exports.py --java-dir <dir> --nm-text <nm_output.txt>
  check_jni_exports.py --java-dir <dir> --scan-only
  check_jni_exports.py --self-test
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Set, Tuple

JNI_PRIMITIVE_SIG = {
    "Boolean": "Z",
    "Byte": "B",
    "Char": "C",
    "Short": "S",
    "Int": "I",
    "Long": "J",
    "Float": "F",
    "Double": "D",
    "Unit": "V",
}

JNI_STD_REF_SIG = {
    "String": "Ljava/lang/String;",
    "CharSequence": "Ljava/lang/CharSequence;",
    "Any": "Ljava/lang/Object;",
    "Object": "Ljava/lang/Object;",
    "Throwable": "Ljava/lang/Throwable;",
    "ByteArray": "[B",
    "BooleanArray": "[Z",
    "CharArray": "[C",
    "ShortArray": "[S",
    "IntArray": "[I",
    "LongArray": "[J",
    "FloatArray": "[F",
    "DoubleArray": "[D",
    "Surface": "Landroid/view/Surface;",
    "Context": "Landroid/content/Context;",
}


@dataclass(frozen=True)
class ExternalFunDecl:
    file: str
    line: int
    package: str
    class_chain: Tuple[str, ...]
    method_name: str
    param_types: Tuple[str, ...]


def strip_kotlin_comments_and_strings(src: str) -> str:
    """Replace comments (preserving newlines) so brace/decl scanning is clean."""
    out: List[str] = []
    i = 0
    n = len(src)
    while i < n:
        ch = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            while i < n and src[i] != "\n":
                i += 1
        elif ch == "/" and nxt == "*":
            depth = 1
            i += 2
            while i < n and depth > 0:
                if src[i] == "/" and i + 1 < n and src[i + 1] == "*":
                    depth += 1
                    i += 2
                elif src[i] == "*" and i + 1 < n and src[i + 1] == "/":
                    depth -= 1
                    i += 2
                else:
                    if src[i] == "\n":
                        out.append("\n")
                    i += 1
        elif src.startswith('"""', i):
            i += 3
            while i < n and not src.startswith('"""', i):
                if src[i] == "\n":
                    out.append("\n")
                i += 1
            i += 3
        elif ch == '"':
            out.append('""')
            i += 1
            while i < n and src[i] != '"':
                if src[i] == "\\" and i + 1 < n:
                    i += 2
                else:
                    if src[i] == "\n":
                        out.append("\n")
                    i += 1
            i += 1
        elif ch == "'":
            out.append("''")
            i += 1
            while i < n and src[i] != "'":
                if src[i] == "\\" and i + 1 < n:
                    i += 2
                else:
                    i += 1
            i += 1
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def jni_escape(text: str) -> str:
    """Apply JNI name mangling escape rules (per JNI Specification)."""
    out: List[str] = []
    for ch in text:
        if ch == "_":
            out.append("_1")
        elif ch == ";":
            out.append("_2")
        elif ch == "[":
            out.append("_3")
        elif ch == "." or ch == "/":
            out.append("_")
        elif ch.isalnum():
            out.append(ch)
        else:
            out.append(f"_0{ord(ch):04x}")
    return "".join(out)


def kotlin_type_to_jni_sig(kt_type: str, imports: Dict[str, str], pkg: str) -> str:
    t = kt_type.strip()
    # Strip trailing nullability '?' and annotations
    while t.endswith("?"):
        t = t[:-1].strip()
    if t.startswith("Array<") and t.endswith(">"):
        inner = t[len("Array<"):-1].strip()
        return "[" + kotlin_type_to_jni_sig(inner, imports, pkg)
    # Strip generic type arguments (type erasure)
    t = re.sub(r"<.*>$", "", t).strip()
    if t in JNI_PRIMITIVE_SIG:
        return JNI_PRIMITIVE_SIG[t]
    if t in JNI_STD_REF_SIG:
        return JNI_STD_REF_SIG[t]
    if t in imports:
        return "L" + imports[t].replace(".", "/") + ";"
    if "." in t:
        return "L" + t.replace(".", "/") + ";"
    return "L" + (pkg.replace(".", "/") + "/" if pkg else "") + t + ";"


def split_params(params_text: str) -> Tuple[str, ...]:
    params_text = params_text.strip()
    if not params_text:
        return ()
    parts: List[str] = []
    buf: List[str] = []
    angle = 0
    paren = 0
    for ch in params_text:
        if ch == "<":
            angle += 1
        elif ch == ">" and angle > 0:
            angle -= 1
        elif ch == "(":
            paren += 1
        elif ch == ")" and paren > 0:
            paren -= 1
        elif ch == "," and angle == 0 and paren == 0:
            parts.append("".join(buf).strip())
            buf = []
            continue
        buf.append(ch)
    if buf:
        parts.append("".join(buf).strip())

    types: List[str] = []
    for p in parts:
        if not p:
            continue
        # Remove default value (= ...)
        p = p.split("=", 1)[0].strip()
        if ":" in p:
            t = p.split(":", 1)[1].strip()
            types.append(t)
    return tuple(types)


CLASS_DECL_RE = re.compile(
    r"\b(?:data\s+|sealed\s+|open\s+|abstract\s+|inner\s+|private\s+|internal\s+|public\s+|enum\s+)*"
    r"(class|object|interface)\s+([A-Za-z_][A-Za-z0-9_]*)\b"
)
COMPANION_RE = re.compile(r"\bcompanion\s+object(?:\s+([A-Za-z_][A-Za-z0-9_]*))?\b")
EXTERNAL_FUN_RE = re.compile(r"\bexternal\s+fun\s+(?:<[^>]*>\s*)?([A-Za-z_][A-Za-z0-9_]*)\s*\(")


def scan_kotlin_file(path: Path) -> Tuple[List[ExternalFunDecl], Dict[str, str]]:
    raw = path.read_text(encoding="utf-8")
    cleaned = strip_kotlin_comments_and_strings(raw)

    pkg_m = re.search(r"(?m)^\s*package\s+([A-Za-z0-9_.]+)", cleaned)
    pkg = pkg_m.group(1) if pkg_m else ""

    imports: Dict[str, str] = {}
    for im in re.finditer(r"(?m)^\s*import\s+([A-Za-z0-9_.]+)(?:\s+as\s+([A-Za-z_][A-Za-z0-9_]*))?", cleaned):
        fqn = im.group(1)
        alias = im.group(2) or fqn.rsplit(".", 1)[-1]
        imports[alias] = fqn

    decls: List[ExternalFunDecl] = []
    # Track brace nesting stack of enclosing class/object names (None for non-type blocks)
    brace_stack: List[str | None] = []
    pending_type: str | None = None

    pos = 0
    n = len(cleaned)
    line_no = 1
    while pos < n:
        ch = cleaned[pos]
        if ch == "\n":
            line_no += 1
            pos += 1
            continue

        # Check for external fun declaration
        if ch == "e" and cleaned.startswith("external", pos):
            # Ensure word boundary before 'external'
            prev_ch = cleaned[pos - 1] if pos > 0 else " "
            if not (prev_ch.isalnum() or prev_ch == "_"):
                m = EXTERNAL_FUN_RE.match(cleaned, pos)
                if m:
                    method_name = m.group(1)
                    paren_start = m.end() - 1
                    depth = 0
                    j = paren_start
                    while j < n:
                        if cleaned[j] == "(":
                            depth += 1
                        elif cleaned[j] == ")":
                            depth -= 1
                            if depth == 0:
                                break
                        j += 1
                    params_raw = cleaned[paren_start + 1:j]
                    param_types = split_params(params_raw)
                    chain = tuple(c for c in brace_stack if c is not None)
                    decls.append(
                        ExternalFunDecl(
                            file=str(path),
                            line=line_no,
                            package=pkg,
                            class_chain=chain,
                            method_name=method_name,
                            param_types=param_types,
                        )
                    )
                    line_no += cleaned[pos:j + 1].count("\n")
                    pos = j + 1
                    continue

        # Check for companion object
        if ch == "c" and cleaned.startswith("companion", pos):
            prev_ch = cleaned[pos - 1] if pos > 0 else " "
            if not (prev_ch.isalnum() or prev_ch == "_"):
                cm = COMPANION_RE.match(cleaned, pos)
                if cm:
                    pending_type = cm.group(1) or "Companion"
                    line_no += cleaned[pos:cm.end()].count("\n")
                    pos = cm.end()
                    continue

        # Check for class / object / interface declaration
        if ch in ("c", "o", "i"):
            prev_ch = cleaned[pos - 1] if pos > 0 else " "
            if not (prev_ch.isalnum() or prev_ch == "_"):
                tm = re.match(r"(class|object|interface)\s+([A-Za-z_][A-Za-z0-9_]*)\b", cleaned[pos:])
                if tm:
                    pending_type = tm.group(2)
                    line_no += tm.group(0).count("\n")
                    pos += tm.end()
                    continue

        if ch == "{":
            brace_stack.append(pending_type)
            pending_type = None
            pos += 1
            continue
        if ch == "}":
            if brace_stack:
                brace_stack.pop()
            pending_type = None
            pos += 1
            continue
        if ch == ";" and pending_type is not None:
            pending_type = None

        pos += 1

    return decls, imports


def derive_expected_symbols(java_dir: Path) -> Tuple[Dict[str, ExternalFunDecl], List[ExternalFunDecl]]:
    all_decls: List[Tuple[ExternalFunDecl, Dict[str, str]]] = []
    for kt_file in sorted(java_dir.rglob("*.kt")):
        decls, imports = scan_kotlin_file(kt_file)
        for d in decls:
            all_decls.append((d, imports))

    # Count occurrences per (package, class_chain, method_name) to detect overloads
    counts: Dict[Tuple[str, Tuple[str, ...], str], int] = {}
    for d, _ in all_decls:
        key = (d.package, d.class_chain, d.method_name)
        counts[key] = counts.get(key, 0) + 1

    symbols: Dict[str, ExternalFunDecl] = {}
    for d, imports in all_decls:
        # Handle companion object: in Kotlin, @JvmStatic external fun inside Companion
        # binds to enclosing class if annotated, or Companion class otherwise.
        pkg_part = jni_escape(d.package)
        if d.class_chain:
            cls_name = "$".join(d.class_chain)
        else:
            # Top-level Kotlin function in Foo.kt -> FooKt
            cls_name = Path(d.file).stem + "Kt"
        cls_part = jni_escape(cls_name)
        method_part = jni_escape(d.method_name)
        sym = f"Java_{pkg_part}_{cls_part}_{method_part}" if pkg_part else f"Java_{cls_part}_{method_part}"
        key = (d.package, d.class_chain, d.method_name)
        if counts[key] > 1:
            sig = "".join(kotlin_type_to_jni_sig(t, imports, d.package) for t in d.param_types)
            sym = f"{sym}__{jni_escape(sig)}"
        symbols[sym] = d

    return symbols, [d for d, _ in all_decls]


def parse_nm_exports(nm_text: str, prefix: str = "Java_com_dw8recomp_") -> Set[str]:
    exports: Set[str] = set()
    for line in nm_text.splitlines():
        line = line.strip()
        if not line:
            continue
        parts = line.split()
        # Format: "<addr> <type> <symbol>" or "<type> <symbol>"
        if len(parts) >= 3:
            sym_type, sym_name = parts[1], parts[2]
            if sym_type.isupper() and sym_name.startswith(prefix):
                exports.add(sym_name)
        elif len(parts) == 2 and parts[1].startswith(prefix):
            if parts[0].isupper():
                exports.add(parts[1])
        elif len(parts) == 1 and parts[0].startswith(prefix):
            exports.add(parts[0])
    return exports


def find_llvm_nm(explicit: str | None) -> str:
    if explicit:
        return explicit
    ndk_env = os.environ.get("ANDROID_NDK_HOME")
    candidates = []
    if ndk_env:
        for tag in ("darwin-x86_64", "linux-x86_64", "windows-x86_64"):
            candidates.append(str(Path(ndk_env) / "toolchains" / "llvm" / "prebuilt" / tag / "bin" / "llvm-nm"))
    candidates.extend([
        str(Path.home() / "Library/Android/sdk/ndk/28.2.13676358/toolchains/llvm/prebuilt/darwin-x86_64/bin/llvm-nm"),
        "/opt/android-ndk/current/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm",
        "llvm-nm",
        "nm",
    ])
    for c in candidates:
        if os.path.isabs(c) and os.path.isfile(c):
            return c
    return "llvm-nm"


def compare_exports(
    expected: Dict[str, ExternalFunDecl],
    actual: Set[str],
) -> Tuple[List[str], List[str]]:
    expected_set = set(expected.keys())
    missing = sorted(expected_set - actual)
    orphans = sorted(actual - expected_set)
    return missing, orphans


def run_self_test() -> int:
    print("[check_jni_exports] Running self-test...")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "com" / "dw8recomp"
        root.mkdir(parents=True)
        kt_file = root / "SampleActivity.kt"
        kt_file.write_text(
            """
package com.dw8recomp

class SampleActivity {
    // Commented out: private external fun nativeIgnored()
    private external fun nativeInit(
        width: Int,
        height: Int
    ): Boolean

    private external fun native_with_underscore(name: String)

    private external fun nativeOverload(a: Int)
    private external fun nativeOverload(a: String)

    class NestedBridge {
        external fun nativeNestedPing(): Int
    }
}
""",
            encoding="utf-8",
        )
        expected, decls = derive_expected_symbols(Path(tmp))
        want = {
            "Java_com_dw8recomp_SampleActivity_nativeInit",
            "Java_com_dw8recomp_SampleActivity_native_1with_1underscore",
            "Java_com_dw8recomp_SampleActivity_nativeOverload__I",
            "Java_com_dw8recomp_SampleActivity_nativeOverload__Ljava_lang_String_2",
            "Java_com_dw8recomp_SampleActivity_00024NestedBridge_nativeNestedPing",
        }
        assert len(decls) == 5, f"Expected 5 decls, got {len(decls)}"
        assert set(expected.keys()) == want, f"Mismatch:\ngot={sorted(expected.keys())}\nwant={sorted(want)}"

        # 1. Exact match -> PASS
        nm_ok = "\n".join(f"0000000000001000 T {s}" for s in sorted(want)) + "\n0000000000002000 T JNI_OnLoad\n"
        missing, orphans = compare_exports(expected, parse_nm_exports(nm_ok))
        assert not missing and not orphans, f"Exact match failed: missing={missing}, orphans={orphans}"

        # 2. Missing symbol -> FAIL detected
        nm_missing = "\n".join(
            f"0000000000001000 T {s}" for s in sorted(want) if "nativeInit" not in s
        )
        missing, orphans = compare_exports(expected, parse_nm_exports(nm_missing))
        assert missing == ["Java_com_dw8recomp_SampleActivity_nativeInit"], f"Missing check failed: {missing}"
        assert not orphans

        # 3. Orphan symbol -> FAIL detected
        nm_orphan = nm_ok + "0000000000003000 T Java_com_dw8recomp_SampleActivity_nativeZombie\n"
        missing, orphans = compare_exports(expected, parse_nm_exports(nm_orphan))
        assert not missing
        assert orphans == ["Java_com_dw8recomp_SampleActivity_nativeZombie"], f"Orphan check failed: {orphans}"

    print("[check_jni_exports] SELF-TEST PASS (exact match, multiline, underscore, nested, overload, missing, orphan)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Bidirectional Kotlin external fun <-> llvm-nm JNI export checker")
    ap.add_argument("--java-dir", default="android/app/src/main/java", help="Kotlin source root")
    ap.add_argument("--so", help="Path to libdw8recomp.so")
    ap.add_argument("--nm-text", help="Path to saved llvm-nm output text (alternative to --so)")
    ap.add_argument("--llvm-nm", help="Explicit path to llvm-nm binary")
    ap.add_argument("--prefix", default="Java_com_dw8recomp_", help="JNI export prefix to check")
    ap.add_argument("--scan-only", action="store_true", help="List derived JNI symbols and exit 0")
    ap.add_argument("--self-test", action="store_true", help="Run built-in mock self-test")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    java_dir = Path(args.java_dir)
    if not java_dir.is_dir():
        print(f"[check_jni_exports] ERROR: java-dir not found: {java_dir}", file=sys.stderr)
        return 2

    expected, decls = derive_expected_symbols(java_dir)
    print(f"[check_jni_exports] Scanned {len(decls)} external fun declaration(s) -> {len(expected)} expected JNI symbol(s)")
    if args.scan_only:
        for sym in sorted(expected.keys()):
            d = expected[sym]
            print(f"  {sym}  ({Path(d.file).name}:{d.line})")
        return 0

    if args.nm_text:
        nm_text = Path(args.nm_text).read_text(encoding="utf-8")
    elif args.so:
        nm_bin = find_llvm_nm(args.llvm_nm)
        proc = subprocess.run(
            [nm_bin, "-D", "--defined-only", args.so],
            check=False,
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            print(f"[check_jni_exports] ERROR: {nm_bin} failed ({proc.returncode}): {proc.stderr}", file=sys.stderr)
            return 2
        nm_text = proc.stdout
    else:
        print("[check_jni_exports] ERROR: specify --so, --nm-text, --scan-only, or --self-test", file=sys.stderr)
        return 2

    actual = parse_nm_exports(nm_text, prefix=args.prefix)
    missing, orphans = compare_exports(expected, actual)

    if missing or orphans:
        print(f"[check_jni_exports] FAIL: expected={len(expected)} actual={len(actual)}", file=sys.stderr)
        for sym in missing:
            d = expected[sym]
            print(f"  MISSING in .so: {sym} (declared at {d.file}:{d.line})", file=sys.stderr)
        for sym in orphans:
            print(f"  ORPHAN in .so:  {sym} (no matching external fun)", file=sys.stderr)
        return 1

    print(f"[check_jni_exports] PASS: exact 1:1 bidirectional match ({len(expected)} symbol(s))")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
