#!/usr/bin/env python3
"""
tools/android/build_apk.py

Cross-platform (Windows & Linux) authoritative Android ARM64 APK builder for
dw8-recomp (Lenovo Legion Y700 Gen 5 TB323FU: SM8850P / Adreno 840 / SDK 36).

Mirrors tools/android/build_apk.sh 1:1 with all 9 safety/ABI/signing gates:
  1) build.gradle.kts lock + RT-C08 physical isolation + Hor+ UI text audit
  2) CMake + Ninja build of libdw8recomp.so (clean baseline: PGO=0, LTO=0, BOLT=0, Prewarm=0)
  3) check_x28_abi.py (Gate A L_* + Gate B non-x28 .o + Gate C headers)
  4) check_jni_exports.py (1:1 bidirectional match) + RT-C08 release symbol audit
  5) Archive unstripped symbols + meta.json under build/symbols/<build_id>/
  6) symbolize_crash.py --self-test + DT_NEEDED audit (must have libvulkan.so, zero DXVK/Turnip)
  7) dw8_shader_lift_cli --self-test (pure FP32 built-ins)
  8) aapt2 + Gate 5 manifest check + javac + Kotlin K2JVMCompiler + d8 + zipalign + apksigner
  9) Gate 2 check_arm64_isa.py (SVE=0 MOPS=0 CSSC=0), Gate 6 build-id match,
     Gate 8 cert anchor SHA-256 + forbidden entry audit, Gate 9 debug-repro VVL integrity.

Strict variant isolation:
  - release     : DW8_TEST_AUTOMATION=0, stripped, ZERO VVL/HWASan/wrap.sh, ZERO test symbols
  - debug-repro : debuggable=true, bundles arm64-v8a libVkLayer_khronos_validation.so,
                  HWASan enabled by default (DW8_DEBUG_HWASAN=1; set 0 for non-HWASan VVL bisect)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import zipfile
from pathlib import Path
from typing import Dict, List, Optional, Tuple

EXPECTED_VERSION_NAME = "1.0.0-y700"
EXPECTED_VERSION_CODE = "1"
EXPECTED_MIN_SDK = "29"
EXPECTED_TARGET_SDK = "36"
EXPECTED_COMPILE_SDK = "36"
EXPECTED_NDK_VERSION = "28.2.13676358"
EXPECTED_BUILD_TOOLS = "36.0.0"

IS_WIN = os.name == "nt"
IS_MAC = sys.platform == "darwin"
EXE = ".exe" if IS_WIN else ""
BAT = ".bat" if IS_WIN else ""
HOST_PREBUILT = "windows-x86_64" if IS_WIN else ("darwin-x86_64" if IS_MAC else "linux-x86_64")

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT_DIR = Path(__file__).resolve().parent


def run_cmd(cmd: List[str], *, cwd: Optional[Path] = None, env: Optional[Dict[str, str]] = None,
            capture: bool = False, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(c) for c in cmd],
        cwd=str(cwd) if cwd else None,
        env=env,
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=capture,
        check=check,
    )


def sha256_file(path: Path) -> Optional[str]:
    if not path.is_file():
        return None
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_elf64_aarch64(path: Path) -> None:
    raw = path.read_bytes()[:20]
    if len(raw) < 20 or raw[:4] != b"\x7fELF" or raw[4] != 2:
        raise RuntimeError(f"Not an ELF64 binary: {path}")
    e_machine = struct.unpack("<H", raw[18:20])[0]
    if e_machine != 183:
        raise RuntimeError(f"Expected EM_AARCH64 (183), got {e_machine}: {path}")


def read_prop(props_file: Path, key: str) -> str:
    if not props_file.is_file():
        return ""
    for line in props_file.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith(key + "="):
            return line.split("=", 1)[1].strip()
    return ""


def resolve_sdk_home() -> Path:
    cands: List[Path] = []
    for var in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        if os.environ.get(var):
            cands.append(Path(os.environ[var]))
    if IS_WIN and os.environ.get("LOCALAPPDATA"):
        cands.append(Path(os.environ["LOCALAPPDATA"]) / "Android" / "Sdk")
    if IS_MAC:
        cands.append(Path.home() / "Library" / "Android" / "sdk")
    cands.append(Path.home() / "Android" / "Sdk")
    cands.append(Path.home() / "android-sdk")
    for c in cands:
        if c.is_dir():
            return c
    raise RuntimeError(f"Android SDK not found (checked: {cands})")


def resolve_ndk_home(sdk_home: Path) -> Path:
    cands: List[Path] = []
    if os.environ.get("ANDROID_NDK_HOME"):
        cands.append(Path(os.environ["ANDROID_NDK_HOME"]))
    cands.append(sdk_home / "ndk" / EXPECTED_NDK_VERSION)
    cands.append(Path("/opt/android-ndk/current"))
    for c in cands:
        sp = c / "source.properties"
        if sp.is_file() and EXPECTED_NDK_VERSION in sp.read_text(encoding="utf-8", errors="replace"):
            return c
    raise RuntimeError(f"NDK {EXPECTED_NDK_VERSION} not found (checked: {cands})")


def resolve_java_home() -> Path:
    cands: List[Path] = []
    if os.environ.get("JAVA_HOME"):
        cands.append(Path(os.environ["JAVA_HOME"]))
    if IS_WIN:
        cands.append(Path("D:/tools/jdk-21.0.13.1+2"))
    elif IS_MAC:
        for ver in ("21", "17"):
            try:
                jh = subprocess.check_output(["/usr/libexec/java_home", "-v", ver],
                                             stderr=subprocess.DEVNULL, text=True).strip()
                if jh:
                    cands.append(Path(jh))
            except Exception:
                pass
        cands.extend([
            Path("/Applications/Android Studio.app/Contents/jbr/Contents/Home"),
            Path("/opt/homebrew/opt/openjdk@21/libexec/openjdk.jdk/Contents/Home"),
            Path("/opt/homebrew/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home"),
            Path("/usr/local/opt/openjdk@21/libexec/openjdk.jdk/Contents/Home"),
            Path("/usr/local/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home"),
        ])
        jvm_root = Path("/Library/Java/JavaVirtualMachines")
        if jvm_root.is_dir():
            cands.extend(sorted(jvm_root.glob("*/Contents/Home"), reverse=True))
    else:
        cands.append(Path("/usr/lib/jvm/java-21-openjdk-amd64"))
    for c in cands:
        if (c / "bin" / f"java{EXE}").is_file() and (c / "bin" / f"javac{EXE}").is_file():
            return c
    raise RuntimeError(f"JDK 17/21 not found (checked: {cands})")


def resolve_kotlin_lib_dir() -> Path:
    for cand in (
        Path(os.environ["GRADLE_HOME"]) / "lib" if os.environ.get("GRADLE_HOME") else None,
        REPO_ROOT / "build" / "host_tools" / "kotlin_lib",
        Path.home() / "gradle-8.7" / "lib",
        Path("/opt/homebrew/opt/kotlin/libexec/lib"),
        Path("/opt/homebrew/opt/gradle/libexec/lib"),
        Path("/usr/local/opt/kotlin/libexec/lib"),
        Path("/usr/local/opt/gradle/libexec/lib"),
    ):
        if cand and cand.is_dir() and list(cand.glob("kotlin-compiler-embeddable-*.jar")):
            return cand
    dists = Path.home() / ".gradle" / "wrapper" / "dists"
    if dists.is_dir():
        for jar in sorted(dists.rglob("kotlin-compiler-embeddable-*.jar"), reverse=True):
            if list(jar.parent.glob("kotlin-stdlib-*.jar")):
                return jar.parent
    raise RuntimeError("Kotlin compiler JARs not found under build/host_tools/kotlin_lib, GRADLE_HOME, or ~/.gradle/wrapper/dists")


def resolve_cmake_and_ninja(sdk_home: Path) -> Tuple[Path, Path]:
    cmake_cands = [
        sdk_home / "cmake" / "3.22.1" / "bin" / f"cmake{EXE}",
        Path(shutil.which("cmake") or ""),
    ]
    ninja_cands = [
        sdk_home / "cmake" / "3.22.1" / "bin" / f"ninja{EXE}",
        Path(f"D:/tools/ninja/ninja{EXE}"),
        Path(shutil.which("ninja") or ""),
    ]
    cmake_bin = next((c for c in cmake_cands if str(c) and c.is_file()), None)
    ninja_bin = next((c for c in ninja_cands if str(c) and c.is_file()), None)
    if not cmake_bin or not ninja_bin:
        raise RuntimeError(f"cmake/ninja missing: cmake={cmake_bin} ninja={ninja_bin}")
    return cmake_bin, ninja_bin


def resolve_android_vvl_so(ndk_home: Path) -> Path:
    env_vvl = os.environ.get("DW8_ANDROID_VVL_SO")
    if env_vvl:
        p = Path(env_vvl)
        if not p.is_file():
            raise RuntimeError(f"DW8_ANDROID_VVL_SO not found: {p}")
        return p
    for p in ndk_home.rglob("libVkLayer_khronos_validation.so"):
        if "arm64-v8a" in str(p):
            return p
    roots: List[Path] = [REPO_ROOT / "build" / "host_tools" / "vvl_arm64"]
    if IS_WIN:
        roots.append(Path("D:/tools"))
    else:
        roots.extend([Path("/mnt/d/tools"), Path.home() / ".local" / "y700_android_vvl"])
    for r in roots:
        if r.is_dir():
            direct = r / "libVkLayer_khronos_validation.so"
            if direct.is_file():
                return direct
            for p in sorted(r.rglob("libVkLayer_khronos_validation.so"), reverse=True):
                if "arm64-v8a" in str(p):
                    return p
    raise RuntimeError(
        "debug-repro requires arm64-v8a libVkLayer_khronos_validation.so "
        "(set DW8_ANDROID_VVL_SO or place under D:/tools/vvl-android-*/)"
    )


def check_rt_c08_guard(variant: str) -> None:
    allowed = {"host_pc/dw8_pgo_harness.c"}
    errs: List[str] = []
    sh_txt = (SCRIPT_DIR / "build_apk.sh").read_text(encoding="utf-8", errors="replace")
    for m in re.finditer(r"(?m)^\s*(PGO_(?:NO_X28_)?C(?:XX)?_SRCS)\s*=\s*\((.*?)\)", sh_txt, flags=re.DOTALL):
        arr_name, body = m.group(1), m.group(2)
        for hit in re.findall(r"host_pc/dw8_[A-Za-z0-9_]+\.(?:c|cc|cpp|cxx)", body):
            if hit not in allowed:
                errs.append(f"forbidden test module in {arr_name}: {hit}")
    android_cmake = REPO_ROOT / "android" / "app" / "src" / "main" / "cpp" / "CMakeLists.txt"
    if variant == "release" and android_cmake.is_file():
        ac_txt = android_cmake.read_text(encoding="utf-8", errors="replace")
        for hit in re.findall(r"host_pc/dw8_[A-Za-z0-9_]+\.(?:c|cc|cpp|cxx)", ac_txt):
            errs.append(f"forbidden host_pc test module in android CMakeLists.txt: {hit}")
        if re.search(r"DW8_TEST_AUTOMATION\s*=\s*(?!0\b)\S+", ac_txt):
            errs.append("android CMakeLists.txt enables non-zero DW8_TEST_AUTOMATION")
    if errs:
        raise RuntimeError("RT-C08 physical isolation violation: " + "; ".join(errs))


def check_gradle_constants() -> None:
    gradle_kts = REPO_ROOT / "android" / "app" / "build.gradle.kts"
    txt = gradle_kts.read_text(encoding="utf-8")
    checks = [
        ("versionName", rf'versionName\s*=\s*"{re.escape(EXPECTED_VERSION_NAME)}"', EXPECTED_VERSION_NAME),
        ("versionCode", rf"versionCode\s*=\s*{re.escape(EXPECTED_VERSION_CODE)}\b", EXPECTED_VERSION_CODE),
        ("minSdk", rf"minSdk\s*=\s*{re.escape(EXPECTED_MIN_SDK)}\b", EXPECTED_MIN_SDK),
        ("targetSdk", rf"targetSdk\s*=\s*{re.escape(EXPECTED_TARGET_SDK)}\b", EXPECTED_TARGET_SDK),
        ("compileSdk", rf"compileSdk\s*=\s*{re.escape(EXPECTED_COMPILE_SDK)}\b", EXPECTED_COMPILE_SDK),
        ("ndkVersion", rf'ndkVersion\s*=\s*"{re.escape(EXPECTED_NDK_VERSION)}"', EXPECTED_NDK_VERSION),
    ]
    errs = [f"{name} != {val}" for name, pat, val in checks if not re.search(pat, txt)]
    if errs:
        raise RuntimeError("build.gradle.kts drifted from authoritative build config: " + ", ".join(errs))


def check_no_hor_plus_ui() -> None:
    java_dir = REPO_ROOT / "android" / "app" / "src" / "main" / "java"
    hits = []
    for p in java_dir.rglob("*"):
        if p.is_file():
            for idx, ln in enumerate(p.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
                if "Hor+" in ln:
                    hits.append(f"{p}:{idx}: {ln.strip()}")
    if hits:
        raise RuntimeError("stale Hor+ UI text found:\n" + "\n".join(hits))
    print("[gate 1/9] Hor+ UI text audit: PASS (0 hits)")


def get_gnu_build_id(readelf_bin: Path, elf: Path) -> str:
    r = run_cmd([str(readelf_bin), "-n", str(elf)], capture=True)
    for ln in r.stdout.splitlines():
        if "Build ID:" in ln:
            parts = ln.split("Build ID:", 1)[1].strip().split()
            if parts:
                return parts[0].lower()
    raise RuntimeError(f"Missing NT_GNU_BUILD_ID in {elf}")


def get_needed_libs(readelf_bin: Path, elf: Path) -> str:
    r = run_cmd([str(readelf_bin), "-d", str(elf)], capture=True)
    return "\n".join(ln for ln in r.stdout.splitlines() if "NEEDED" in ln)


def run_host_shader_cli_selftest() -> None:
    host_pc_dir = REPO_ROOT / "build" / "host_pc"
    host_pc_dir.mkdir(parents=True, exist_ok=True)
    cli_bin = host_pc_dir / f"dw8_shader_lift_cli{EXE}"
    srcs = [
        REPO_ROOT / "tools" / "shader_lift" / "sm3_ir.cpp",
        REPO_ROOT / "tools" / "shader_lift" / "sm3_spv_emit.cpp",
        REPO_ROOT / "runtime" / "w32_modern" / "rhi" / "re_spirv" / "re-spirv.cpp",
        REPO_ROOT / "tools" / "shader_lift" / "dw8_shader_lift_cli.cpp",
    ]
    hdrs = [
        REPO_ROOT / "tools" / "shader_lift" / "sm3_ir.h",
        REPO_ROOT / "tools" / "shader_lift" / "sm3_spv_emit.h",
        REPO_ROOT / "runtime" / "w32_modern" / "rhi" / "re_spirv" / "re-spirv.h",
    ]
    need_build = (not cli_bin.is_file()) or any(s.stat().st_mtime > cli_bin.stat().st_mtime for s in (srcs + hdrs))
    if need_build:
        cxx = Path("C:/Program Files/LLVM/bin/clang++.exe") if IS_WIN else Path("/usr/bin/clang++")
        if not cxx.is_file():
            alt = shutil.which("clang++") or shutil.which("g++")
            if not alt:
                print("[4/7] WARN: No host C++ compiler found to build dw8_shader_lift_cli; skipping.")
                return
            cxx = Path(alt)
        cmd = [
            str(cxx), "-std=c++20", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter",
            f"-I{REPO_ROOT / 'tools' / 'shader_lift'}",
            f"-I{REPO_ROOT / 'runtime' / 'w32_modern' / 'rhi' / 're_spirv'}",
            f"-I{REPO_ROOT / 'third_party' / 'dxvk' / 'include' / 'spirv' / 'include'}",
            *[str(s) for s in srcs],
        ]
        if IS_WIN:
            cmd.append("-D_CRT_SECURE_NO_WARNINGS")
        else:
            cmd.append("-lpthread")
        cmd.extend(["-o", str(cli_bin)])
        r = run_cmd(cmd, check=False, capture=True)
        if r.returncode != 0:
            raise RuntimeError(f"host dw8_shader_lift_cli compile failed (rc={r.returncode}):\n{r.stderr[-800:]}")
    r = run_cmd([str(cli_bin), "--self-test"], capture=False)
    if r.returncode != 0:
        raise RuntimeError("dw8_shader_lift_cli --self-test failed")
    harness_py = REPO_ROOT.parent / "aot-skills" / "harness" / "aot_harness.py"
    if harness_py.is_file():
        import tempfile
        with tempfile.TemporaryDirectory() as tmp_spv:
            run_cmd([str(cli_bin), "--dump-lrz-fixtures", tmp_spv], capture=False)
            allow_txt = Path(tmp_spv) / "texkill_allowlist.txt"
            allow_arg = ",".join(ln.strip() for ln in allow_txt.read_text(encoding="utf-8").splitlines() if ln.strip())
            run_cmd([sys.executable, str(harness_py), "--scan-spv", tmp_spv, "--allow-texkill", allow_arg], capture=False)


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Cross-platform dw8-recomp Y700 APK builder.")
    parser.add_argument("--variant", choices=["release", "debug-repro"],
                        default=os.environ.get("DW8_BUILD_TYPE", "release"))
    parser.add_argument("--check-automation-guard", action="store_true")
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("DW8_JOBS", "16")))
    args = parser.parse_args(argv)

    variant = args.variant
    test_auto = os.environ.get("DW8_TEST_AUTOMATION", "0")
    if variant == "release" and test_auto != "0":
        raise RuntimeError(f"RT-C08 violation: DW8_TEST_AUTOMATION must be 0 for release (got {test_auto!r})")
    if test_auto not in ("0", "1"):
        raise RuntimeError(f"Invalid DW8_TEST_AUTOMATION={test_auto!r}")

    check_rt_c08_guard(variant)
    if args.check_automation_guard:
        print(f"[RT-C08] DW8_TEST_AUTOMATION={test_auto} & physical isolation guard: PASS (variant={variant})")
        return 0

    check_gradle_constants()
    check_no_hor_plus_ui()

    # Signing credentials (ZERO debug.keystore fallback!)
    expected_cert_file = SCRIPT_DIR / "expected_signing_cert_sha256.txt"
    ks_props = REPO_ROOT / "android" / "keystore.properties"
    keystore = os.environ.get("DW8_KEYSTORE_PATH") or read_prop(ks_props, "storeFile") or str(Path.home() / ".dw8_y700_personal.jks")
    key_alias = os.environ.get("DW8_KEY_ALIAS") or read_prop(ks_props, "keyAlias") or "dw8_y700_personal"
    ks_pass = os.environ.get("DW8_KEYSTORE_PASS") or read_prop(ks_props, "storePassword")
    pass_file = Path(os.environ.get("DW8_KEYSTORE_PASS_FILE") or (Path.home() / ".dw8_y700_personal.pass"))
    if not ks_pass and pass_file.is_file():
        ks_pass = pass_file.read_text(encoding="utf-8").strip()
    key_pass = os.environ.get("DW8_KEY_PASS") or read_prop(ks_props, "keyPassword") or ks_pass

    ks_path = Path(keystore)
    if not ks_path.is_file():
        raise RuntimeError(f"Permanent personal keystore missing: {ks_path} (zero debug.keystore fallback)")
    if not ks_pass or not key_pass:
        raise RuntimeError("Keystore password missing")
    expected_cert = re.sub(r"[:\s]", "", expected_cert_file.read_text(encoding="utf-8")).lower()
    if not re.fullmatch(r"[0-9a-f]{64}", expected_cert):
        raise RuntimeError(f"Invalid cert anchor SHA-256: {expected_cert!r}")

    sdk_home = resolve_sdk_home()
    ndk_home = resolve_ndk_home(sdk_home)
    java_home = resolve_java_home()
    kotlin_lib_dir = resolve_kotlin_lib_dir()
    cmake_bin, ninja_bin = resolve_cmake_and_ninja(sdk_home)

    build_tools = sdk_home / "build-tools" / EXPECTED_BUILD_TOOLS
    android_jar = sdk_home / "platforms" / f"android-{EXPECTED_COMPILE_SDK}" / "android.jar"
    aapt2 = build_tools / f"aapt2{EXE}"
    d8 = build_tools / f"d8{BAT}"
    zipalign = build_tools / f"zipalign{EXE}"
    apksigner = build_tools / f"apksigner{BAT}"

    ndk_bin = ndk_home / "toolchains" / "llvm" / "prebuilt" / HOST_PREBUILT / "bin"
    clang_c = ndk_bin / f"aarch64-linux-android29-clang{'.cmd' if IS_WIN else ''}"
    nm_bin = ndk_bin / f"llvm-nm{EXE}"
    objdump_bin = ndk_bin / f"llvm-objdump{EXE}"
    readelf_bin = ndk_bin / f"llvm-readelf{EXE}"
    strip_bin = ndk_bin / f"llvm-strip{EXE}"
    libcpp_shared = ndk_home / "toolchains" / "llvm" / "prebuilt" / HOST_PREBUILT / "sysroot" / "usr" / "lib" / "aarch64-linux-android" / "libc++_shared.so"

    kotlin_compiler_jar = sorted(kotlin_lib_dir.glob("kotlin-compiler-embeddable-*.jar"))[0]
    kotlin_stdlib_jar = [
        p for p in sorted(kotlin_lib_dir.glob("kotlin-stdlib-*.jar"))
        if "jdk7" not in p.name and "jdk8" not in p.name
    ][0]

    env = os.environ.copy()
    env["JAVA_HOME"] = str(java_home)
    env["ANDROID_HOME"] = str(sdk_home)
    env["ANDROID_SDK_ROOT"] = str(sdk_home)
    env["PATH"] = str(java_home / "bin") + os.pathsep + str(build_tools) + os.pathsep + env.get("PATH", "")

    build_root = REPO_ROOT / "build" / "android_arm64"
    lifted_a = build_root / "libdw8_lifted_arm64.a"
    sdl2_so = build_root / "sdl2" / "lib" / "libSDL2.so"
    faudio_a = build_root / "faudio" / "libFAudio.a"
    ffmpeg_a = build_root / "ffmpeg" / "lib" / "libavcodec.a"
    for dep in (lifted_a, sdl2_so, faudio_a, ffmpeg_a):
        if not dep.is_file():
            raise RuntimeError(f"Missing prebuilt ARM64 dependency: {dep}")

    debug_hwasan = (os.environ.get("DW8_DEBUG_HWASAN", "1") == "1") if variant == "debug-repro" else False
    if variant == "release":
        out_apk = build_root / "dw8-recomp-y700.apk"
        cmake_build_type = "Release"
        cmake_dir = build_root / "cmake_arm64_release"
        extra_cflags = ""
        extra_ldflags = ""
    else:
        out_apk = build_root / "dw8-recomp-y700-debug-repro.apk"
        cmake_build_type = "RelWithDebInfo"
        cmake_dir = build_root / ("cmake_arm64_debug_hwasan" if debug_hwasan else "cmake_arm64_debug")
        if debug_hwasan:
            extra_cflags = "-fsanitize=hwaddress -fno-omit-frame-pointer -O1 -gdwarf-4 -gline-tables-only"
            extra_ldflags = "-fsanitize=hwaddress"
        else:
            extra_cflags = "-fno-omit-frame-pointer -O2 -gdwarf-4 -gline-tables-only"
            extra_ldflags = ""

    print(f"=== dw8-recomp Cross-Platform Android ARM64 Y700 APK Build ===")
    print(f"Variant:     {variant} (DW8_TEST_AUTOMATION={test_auto}, HWASan={int(debug_hwasan)})")
    print(f"NDK_HOME:    {ndk_home}")
    print(f"JAVA_HOME:   {java_home}")
    print(f"Kotlin JAR:  {kotlin_compiler_jar.name}")
    print(f"Keystore:    {ks_path} (alias={key_alias})")
    print(f"CMake Dir:   {cmake_dir}")
    print(f"Out APK:     {out_apk}")

    # Step 1: Configure & build libdw8recomp.so (clean baseline: PGO=0 ThinLTO=0 BOLT=0 Prewarm=0)
    print(f"\n[1/7] Configuring & building libdw8recomp.so ({cmake_build_type})...")
    cmake_dir.mkdir(parents=True, exist_ok=True)
    cache_file = cmake_dir / "CMakeCache.txt"
    want_stamp = f"variant={variant}|hwasan={int(debug_hwasan)}|bt={cmake_build_type}|auto={test_auto}\n"
    stamp_file = cmake_dir / ".dw8_build_stamp"
    if not cache_file.is_file() or not stamp_file.is_file() or stamp_file.read_text() != want_stamp:
        if cache_file.is_file():
            shutil.rmtree(cmake_dir)
            cmake_dir.mkdir(parents=True, exist_ok=True)
        run_cmd([
            str(cmake_bin), "-G", "Ninja",
            f"-DCMAKE_MAKE_PROGRAM={ninja_bin}",
            "-S", str(REPO_ROOT / "android" / "app" / "src" / "main" / "cpp"),
            "-B", str(cmake_dir),
            f"-DCMAKE_TOOLCHAIN_FILE={ndk_home / 'build' / 'cmake' / 'android.toolchain.cmake'}",
            f"-DCMAKE_BUILD_TYPE={cmake_build_type}",
            f"-DCMAKE_C_FLAGS={extra_cflags}",
            f"-DCMAKE_CXX_FLAGS={extra_cflags}",
            f"-DCMAKE_SHARED_LINKER_FLAGS=-Wl,--build-id=sha1 {extra_ldflags}",
            "-DANDROID_ABI=arm64-v8a",
            "-DANDROID_PLATFORM=android-29",
            "-DANDROID_STL=c++_shared",
            f"-DDW8_TEST_AUTOMATION={test_auto}",
            "-DDW8_LINK_RUNTIME=ON",
            "-DDW8_LINK_LIFTED_ARCHIVE=ON",
            "-DDW8_ENABLE_SDL2=ON",
            "-DDW8_ENABLE_FAUDIO=ON",
            "-DDW8_ENABLE_FFMPEG=ON",
            "-DDW8_ENABLE_THINLTO=OFF",
            f"-DPython3_EXECUTABLE={sys.executable}",
        ], env=env)
        stamp_file.write_text(want_stamp, encoding="utf-8")

    run_cmd([str(cmake_bin), "--build", str(cmake_dir), "-j", str(args.jobs)], env=env)
    so_unstripped = cmake_dir / "libdw8recomp.so"
    if not so_unstripped.is_file():
        raise RuntimeError(f"Missing built .so: {so_unstripped}")

    build_id = get_gnu_build_id(readelf_bin, so_unstripped)
    if not re.fullmatch(r"[0-9a-f]{16,}", build_id):
        raise RuntimeError(f"Invalid NT_GNU_BUILD_ID: {build_id!r}")
    print(f"    NT_GNU_BUILD_ID: {build_id}")

    # Step 2: Gate 3 (-ffixed-x28 ABI isolation)
    print("\n[2/7] Gate 3: check_x28_abi.py (Gate A L_* + Gate B non-x28 .o/.a + Gate C)...")
    jni_obj = next(cmake_dir.rglob("jni_bridge.cpp.o"), None)
    obs_a = cmake_dir / "libdw8_debug_obs.a"
    w32_a = cmake_dir / "libw32_modern.a"
    if not jni_obj or not obs_a.is_file() or not w32_a.is_file():
        raise RuntimeError(f"Missing non-x28 artifacts: jni={jni_obj} obs={obs_a} w32={w32_a}")

    run_cmd([
        sys.executable, str(SCRIPT_DIR / "check_x28_abi.py"),
        "--nm", str(nm_bin), "--objdump", str(objdump_bin), "--clang", str(clang_c),
        "--gate-b", str(jni_obj), str(obs_a), str(w32_a),
        "--gate-c-tu",
        str(REPO_ROOT / "android" / "app" / "src" / "main" / "cpp" / "jni_bridge.cpp"),
        str(REPO_ROOT / "runtime" / "debug" / "dw8_crash_handler.c"),
        str(REPO_ROOT / "runtime" / "debug" / "dw8_ring_log.c"),
        str(REPO_ROOT / "runtime" / "debug" / "dw8_bug_bundle.c"),
        str(REPO_ROOT / "runtime" / "w32_modern" / "rhi" / "vk_adreno_rhi_device.cpp"),
        str(REPO_ROOT / "runtime" / "audio" / "faudio_backend.c"),
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'debug'}",
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'w32_modern' / 'rhi'}",
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'w32_modern' / 'audio'}",
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'vk_adreno'}",
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'x86_librecomp'}",
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'core'}",
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'hooks'}",
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'win32'}",
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'd3d9_bridge'}",
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'audio'}",
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'input'}",
        f"--gate-c-flag=-I{REPO_ROOT / 'runtime' / 'sched'}",
    ], env=env)

    # Gate A on L_* symbols streamed via Popen (low RAM)
    sys.path.insert(0, str(SCRIPT_DIR))
    import check_x28_abi as x28  # type: ignore

    proc = subprocess.Popen(
        [str(objdump_bin), "-d", "--disassemble", str(so_unstripped)],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
        text=True, encoding="utf-8", errors="replace",
    )
    assert proc.stdout is not None
    cur_func = ""
    l_clobbers: List[str] = []
    re_func = re.compile(r"^[0-9a-fA-F]+\s+<([^>]+)>:")
    re_insn = re.compile(r"^\s*[0-9a-fA-F]+:\s+(?:[0-9a-fA-F]{2,8}\s+)+([a-zA-Z0-9_.]+)\s*(.*)$")
    for ln in proc.stdout:
        mf = re_func.match(ln)
        if mf:
            cur_func = mf.group(1)
            continue
        if not cur_func.startswith("L_"):
            continue
        mi = re_insn.match(ln)
        if mi and x28.instruction_writes_x28(mi.group(1), mi.group(2)):
            l_clobbers.append(f"{cur_func}: {ln.strip()}")
            if len(l_clobbers) >= 20:
                break
    proc.stdout.close()
    proc.wait()
    if l_clobbers:
        raise RuntimeError(f"Gate A x28 clobber in lifted L_* code:\n" + "\n".join(l_clobbers))
    print("[gate 3/9] check_x28_abi.py (Gate A L_* + Gate B + Gate C): PASS")

    # Step 3: Gate 4 JNI exports + RT-C08 release symbol audit + DT_NEEDED + symbols archive
    print("\n[3/7] Gate 4: check_jni_exports.py & RT-C08 & DT_NEEDED...")
    run_cmd([
        sys.executable, str(SCRIPT_DIR / "check_jni_exports.py"),
        "--java-dir", str(REPO_ROOT / "android" / "app" / "src" / "main" / "java"),
        "--so", str(so_unstripped),
        "--llvm-nm", str(nm_bin),
    ], env=env)

    if variant == "release":
        nm_out = run_cmd([str(nm_bin), str(so_unstripped)], capture=True).stdout
        pat = re.compile(r"^(?:_?_)?(dw8_det_|dw8_mem_scan_|dw8_nav_|dw8_cheat_|dw8_combat_)")
        total = 0
        hits = []
        for ln in nm_out.splitlines():
            parts = ln.split()
            if not parts or parts[-1] == ":":
                continue
            total += 1
            if pat.match(parts[-1]):
                hits.append(parts[-1])
        if total == 0:
            raise RuntimeError("RT-C08 audit saw 0 symbols")
        if hits:
            raise RuntimeError(f"RT-C08 violation: forbidden test symbols: {sorted(set(hits))[:20]}")
        print(f"[RT-C08] zero forbidden test symbols in libdw8recomp.so: PASS (scanned={total}, hits=0)")
    else:
        print(f"[RT-C08] debug-repro variant: symbol audit skipped (DW8_TEST_AUTOMATION={test_auto})")

    needed = get_needed_libs(readelf_bin, so_unstripped)
    if "libvulkan.so" not in needed:
        raise RuntimeError(f"libvulkan.so missing from DT_NEEDED:\n{needed}")
    if re.search(r"libdxvk_d3d9\.so|libhook_impl\.so|libadrenotools", needed):
        raise RuntimeError(f"Forbidden library in DT_NEEDED:\n{needed}")

    sym_dir = REPO_ROOT / "build" / "symbols" / build_id
    sym_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(so_unstripped, sym_dir / "libdw8recomp.so.unstripped")
    git_commit = run_cmd(["git", "-C", str(REPO_ROOT), "rev-parse", "HEAD"], capture=True).stdout.strip()
    dirty = len([ln for ln in run_cmd(["git", "-C", str(REPO_ROOT), "status", "--porcelain"], capture=True).stdout.splitlines() if ln.strip()])
    meta = {
        "build_id": build_id,
        "variant": variant,
        "hwasan_enabled": debug_hwasan,
        "bolt_enabled": False,
        "bolt_mode": "off",
        "git_commit": git_commit,
        "git_dirty_count": dirty,
        "ndk_version": EXPECTED_NDK_VERSION,
        "so_sha256": sha256_file(so_unstripped),
    }
    (sym_dir / "meta.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    run_cmd([sys.executable, str(REPO_ROOT / "tools" / "debug" / "symbolize_crash.py"), "--self-test"], capture=True)
    print(f"[gate 7/9] symbols archived ({sym_dir}) & symbolize_crash.py --self-test: PASS")

    # Step 4: Host shader lift self-test (clean baseline zero prewarm bundling)
    print("\n[4/7] Running dw8_shader_lift_cli --self-test (zero prewarm bundling)...")
    run_host_shader_cli_selftest()

    # Step 5: Compile resources, manifest, Kotlin/Java, dex
    print("\n[5/7] Compiling Android resources & Kotlin/Java sources (SDK 36 / JVM 17)...")
    apk_work = build_root / f"apk_work_{variant}"
    if apk_work.exists():
        shutil.rmtree(apk_work)
    res_flat = apk_work / "res_flat"
    gen_java = apk_work / "gen_java"
    classes_dir = apk_work / "classes"
    dex_dir = apk_work / "dex"
    abi_dir = apk_work / "stage" / "lib" / "arm64-v8a"
    for d in (res_flat, gen_java, classes_dir, dex_dir, abi_dir):
        d.mkdir(parents=True, exist_ok=True)

    manifest_src = (REPO_ROOT / "android" / "app" / "src" / "main" / "AndroidManifest.xml").read_text(encoding="utf-8")
    if 'package="' not in manifest_src:
        manifest_src = manifest_src.replace("<manifest ", '<manifest package="com.dw8recomp" ', 1)
    if variant == "debug-repro":
        if "android:debuggable=" in manifest_src:
            manifest_src = re.sub(r'android:debuggable="[^"]*"', 'android:debuggable="true"', manifest_src)
        else:
            manifest_src = re.sub(r"<application(\s)", r'<application android:debuggable="true"\1', manifest_src, count=1)
    manifest_dst = apk_work / "AndroidManifest.xml"
    manifest_dst.write_text(manifest_src, encoding="utf-8")

    run_cmd([str(aapt2), "compile", "--dir", str(REPO_ROOT / "android" / "app" / "src" / "main" / "res"),
             "-o", str(res_flat / "resources.zip")], env=env)
    base_apk = apk_work / "base.apk"
    run_cmd([
        str(aapt2), "link",
        "-I", str(android_jar),
        "--manifest", str(manifest_dst),
        "--min-sdk-version", EXPECTED_MIN_SDK,
        "--target-sdk-version", EXPECTED_TARGET_SDK,
        "--version-code", EXPECTED_VERSION_CODE,
        "--version-name", EXPECTED_VERSION_NAME,
        "--java", str(gen_java),
        "--auto-add-overlay",
        "-o", str(base_apk),
        str(res_flat / "resources.zip"),
    ], env=env)

    xmltree = run_cmd([str(aapt2), "dump", "xmltree", str(base_apk), "--file", "AndroidManifest.xml"],
                      env=env, capture=True).stdout
    mchecks = [
        ("appCategory=0", r"appCategory\(0x01010545\)=(?:\(type 0x10\)0x0|0)\b"),
        ("resizeableActivity=false", r"resizeableActivity\(0x010104f6\)=(?:\(type 0x12\)0x0|false)\b"),
        ("screenOrientation=6", r"screenOrientation\(0x0101001e\)=(?:\(type 0x10\)0x6|6)\b"),
    ]
    if variant == "debug-repro":
        mchecks.append(("debuggable=true", r"debuggable\(0x0101000f\)=(?:\(type 0x12\)0xffffffff|true)\b"))
    for label, pat in mchecks:
        if not re.search(pat, xmltree):
            raise RuntimeError(f"Gate 5 FAIL: AndroidManifest.xml missing '{label}'")
    print(f"[gate 5/9] aapt2 manifest attributes ({variant}): PASS")

    r_files = sorted(gen_java.rglob("*.java"))
    if r_files:
        run_cmd([str(java_home / "bin" / f"javac{EXE}"), "--release", "17",
                 "-classpath", str(android_jar), "-d", str(classes_dir),
                 *[str(f) for f in r_files]], env=env)

    kt_sources = sorted((REPO_ROOT / "android" / "app" / "src" / "main" / "java").rglob("*.kt"))
    cp_sep = ";" if IS_WIN else ":"
    run_cmd([
        str(java_home / "bin" / f"java{EXE}"), "-Xmx2048m",
        "-cp", str(kotlin_lib_dir / "*"),
        "org.jetbrains.kotlin.cli.jvm.K2JVMCompiler",
        "-no-stdlib", "-jvm-target", "17",
        "-classpath", cp_sep.join([str(android_jar), str(kotlin_stdlib_jar), str(classes_dir)]),
        "-d", str(classes_dir),
        *[str(f) for f in kt_sources],
    ], env=env)

    class_jar = apk_work / "classes.jar"
    run_cmd([
        str(java_home / "bin" / f"jar{EXE}"), "cf", str(class_jar), "-C", str(classes_dir), "."
    ], env=env)
    d8_mode = "--release" if variant == "release" else "--debug"
    run_cmd([
        str(d8), d8_mode, "--min-api", EXPECTED_MIN_SDK,
        "--lib", str(android_jar),
        "--output", str(dex_dir),
        str(class_jar),
        str(kotlin_stdlib_jar),
    ], env=env)

    # Step 6: Stage native libs (+ VVL/HWASan on debug-repro only), strip release, ISA gate, zip, align, sign
    print("\n[6/7] Staging arm64-v8a .so libs, ISA gate, zipalign & signing...")
    shutil.copy2(so_unstripped, abi_dir / "libdw8recomp.so")
    shutil.copy2(sdl2_so, abi_dir / "libSDL2.so")
    shutil.copy2(libcpp_shared, abi_dir / "libc++_shared.so")

    if variant == "debug-repro":
        vvl_so = resolve_android_vvl_so(ndk_home)
        verify_elf64_aarch64(vvl_so)
        shutil.copy2(vvl_so, abi_dir / "libVkLayer_khronos_validation.so")
        print(f"    [OK] Staged Android Khronos VVL: {vvl_so} ({vvl_so.stat().st_size} B)")

        if debug_hwasan:
            hwasan_rt = next(
                (ndk_home / "toolchains" / "llvm" / "prebuilt" / HOST_PREBUILT / "lib").rglob("libclang_rt.hwasan-aarch64-android.so"),
                None,
            )
            if not hwasan_rt:
                raise RuntimeError(f"debug-repro HWASan runtime missing under {ndk_home}")
            shutil.copy2(hwasan_rt, abi_dir / "libclang_rt.hwasan-aarch64-android.so")
            wrap_sh = (
                "#!/system/bin/sh\n"
                'HERE="$(cd "$(dirname "$0")" && pwd)"\n'
                "export LD_HWASAN=1\n"
                'export HWASAN_OPTIONS="halt_on_error=0:log_path=/data/data/com.dw8recomp/files/diagnostics/hwasan.log"\n'
                'export LD_PRELOAD="${HERE}/libclang_rt.hwasan-aarch64-android.so"\n'
                'exec "$@"\n'
            )
            (abi_dir / "wrap.sh").write_bytes(wrap_sh.encode("utf-8"))

    if variant == "release":
        run_cmd([str(strip_bin), "--strip-unneeded", *[str(p) for p in sorted(abi_dir.glob("*.so"))]], env=env)

    staged_bid = get_gnu_build_id(readelf_bin, abi_dir / "libdw8recomp.so")
    if staged_bid != build_id:
        raise RuntimeError(f"Gate 6 FAIL: staged build-id {staged_bid} != {build_id}")
    print(f"[gate 6/9] NT_GNU_BUILD_ID match: {staged_bid}")

    run_cmd([
        sys.executable, str(SCRIPT_DIR / "check_arm64_isa.py"),
        "--objdump", str(objdump_bin),
        *[str(p) for p in sorted(abi_dir.glob("*.so"))],
    ], env=env)
    print("[gate 2/9] check_arm64_isa.py (SVE=0 MOPS=0 CSSC=0): PASS")

    unaligned = apk_work / "unaligned.apk"
    aligned = apk_work / "aligned.apk"
    with zipfile.ZipFile(base_apk, "r") as zin, \
            zipfile.ZipFile(unaligned, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zout:
        for item in zin.infolist():
            data = zin.read(item.filename)
            if item.filename == "resources.arsc":
                zi = zipfile.ZipInfo(item.filename)
                zi.compress_type = zipfile.ZIP_STORED
                zout.writestr(zi, data)
            else:
                zout.writestr(item, data)
        for dex in sorted(dex_dir.glob("*.dex")):
            zout.write(dex, dex.name, compress_type=zipfile.ZIP_DEFLATED)
        for so in sorted(abi_dir.glob("*.so")):
            zout.write(so, f"lib/arm64-v8a/{so.name}", compress_type=zipfile.ZIP_DEFLATED)
        wrap_file = abi_dir / "wrap.sh"
        if wrap_file.is_file():
            zi = zipfile.ZipInfo("lib/arm64-v8a/wrap.sh")
            zi.compress_type = zipfile.ZIP_STORED
            zi.create_system = 3
            zi.external_attr = 0o100755 << 16
            zout.writestr(zi, wrap_file.read_bytes())

    run_cmd([str(zipalign), "-f", "-p", "4", str(unaligned), str(aligned)], env=env)
    if out_apk.exists():
        out_apk.unlink()
    run_cmd([
        str(apksigner), "sign",
        "--ks", str(ks_path),
        "--ks-key-alias", key_alias,
        "--ks-pass", f"pass:{ks_pass}",
        "--key-pass", f"pass:{key_pass}",
        "--v1-signing-enabled", "true",
        "--v2-signing-enabled", "true",
        "--v3-signing-enabled", "true",
        "--out", str(out_apk),
        str(aligned),
    ], env=env)

    # Step 7: Final APK content & signature anchor verification
    print(f"\n[7/7] Verifying {out_apk}...")
    with zipfile.ZipFile(out_apk, "r") as zf:
        names = set(zf.namelist())
        required = {
            "AndroidManifest.xml",
            "classes.dex",
            "lib/arm64-v8a/libdw8recomp.so",
            "lib/arm64-v8a/libSDL2.so",
            "lib/arm64-v8a/libc++_shared.so",
        }
        if variant == "debug-repro":
            required.add("lib/arm64-v8a/libVkLayer_khronos_validation.so")
            if debug_hwasan:
                required.add("lib/arm64-v8a/libclang_rt.hwasan-aarch64-android.so")
                required.add("lib/arm64-v8a/wrap.sh")
        missing = sorted(required - names)
        if missing:
            raise RuntimeError(f"Missing expected APK entries: {missing}")

        for n in names:
            if re.search(r"turnip|libdxvk_d3d9|libhook_impl|adrenotools|Launch\.exe|LINKDATA|\.dpk$|\.bin$", n, re.IGNORECASE):
                raise RuntimeError(f"Forbidden RP6/Turnip/DXVK or game asset entry in APK: {n}")
            if variant == "release" and re.search(r"libVkLayer_khronos_validation|hwasan|wrap\.sh", n, re.IGNORECASE):
                raise RuntimeError(f"Forbidden debug/VVL/HWASan entry in release APK: {n}")

        if variant == "debug-repro" and debug_hwasan:
            wrap_mode = (zf.getinfo("lib/arm64-v8a/wrap.sh").external_attr >> 16) & 0o777
            if wrap_mode != 0o755:
                raise RuntimeError(f"Gate 9 FAIL: wrap.sh mode expected 0o755, got {oct(wrap_mode)}")
            print("[gate 9/9] debug-repro packaging integrity (VVL + HWASan + debuggable + wrap.sh 0755): PASS")
        elif variant == "debug-repro":
            print("[gate 9/9] debug-repro packaging integrity (VVL + debuggable, HWASan=0): PASS")

    verify_out = run_cmd([str(apksigner), "verify", "--verbose", "--print-certs", str(out_apk)],
                         env=env, capture=True).stdout
    m = re.search(r"Signer #1 certificate SHA-256 digest:\s*([0-9A-Fa-f:]+)", verify_out)
    actual_cert = re.sub(r"[:\s]", "", m.group(1)).lower() if m else ""
    if actual_cert != expected_cert:
        out_apk.unlink(missing_ok=True)
        raise RuntimeError(f"Signer #1 SHA-256 mismatch! expected={expected_cert} actual={actual_cert}")
    print(f"[gate 8/9] Signer #1 SHA-256 matches anchor: {actual_cert}")
    print(f"BUILD_ID={staged_bid}")
    print(f"APK={out_apk} ({out_apk.stat().st_size} B, sha256={sha256_file(out_apk)})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
