#!/usr/bin/env bash
# tools/android/build_apk.sh
#
# SOLE AUTHORITATIVE Stage-2 Y700 Android ARM64 APK builder for dw8-recomp
# (Lenovo Legion Y700 Gen 5 TB323FU: SM8850P / Adreno 840 / arm64-v8a / API 29..36).
# android/app/build.gradle.kts is IDE sync/index only and statically checked here.
#
# Usage:
#   bash tools/android/build_apk.sh [--variant release|debug-repro]
#
# Stage 1 Clean Baseline defaults: PGO=0, ThinLTO=0, BOLT=off, Prewarm=0, pure FP32.
# Optional Stage-2 opt-in pipeline (only after baseline-hw-correct tag freeze):
#   1) Build & run ARM64 PGO harness (dw8_pgo_harness_arm64) under qemu-aarch64
#      -> .profraw -> NDK llvm-profdata merge -> build/pgo/dw8_pgo.profdata
#   2) Recompile libdw8_lifted_arm64.a + libdw8recomp.so with ThinLTO + -fprofile-use
#      + -Wl,--emit-relocs (NDK 28.2.13676358, android-29, c++_shared, -lvulkan)
#   3) Generate BOLT .fdata via gen_bolt_fdata_from_pgo.py and optimize via llvm-bolt
#      (--reorder-blocks=ext-tsp --reorder-functions=cdsort --split-functions --split-all-cold)
#      -> llvm-strip -> check_arm64_isa.sh (SVE=0 MOPS=0 CSSC=0) -> DT_NEEDED audit
#   4) Stage assets/prewarm/shaders_v1.dw8spv (keyed 0x8034A01F; zero game assets),
#      compile resources (aapt2 SDK 36), Kotlin/Java + d8 (--min-api 29),
#      zipalign -p 4, sign with permanent personal keystore (~/.dw8_y700_personal.jks),
#      and strictly verify Signer #1 SHA-256 matches expected_signing_cert_sha256.txt.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# ---------------------------------------------------------------------------
# 0. Authoritative CLI & signing/hygiene preflight (fail fast before building)
# ---------------------------------------------------------------------------
EXPECTED_VERSION_NAME="1.0.0-y700"
EXPECTED_VERSION_CODE="1"
EXPECTED_MIN_SDK="29"
EXPECTED_TARGET_SDK="36"
EXPECTED_COMPILE_SDK="36"
EXPECTED_NDK_VERSION="28.2.13676358"

BUILD_TYPE="${DW8_BUILD_TYPE:-release}"
CHECK_AUTOMATION_GUARD_ONLY=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --variant)
            if [[ $# -lt 2 ]]; then
                echo "[ERR] --variant requires an argument: release|debug-repro" >&2
                exit 1
            fi
            BUILD_TYPE="$2"
            shift 2
            ;;
        --variant=*)
            BUILD_TYPE="${1#--variant=}"
            shift
            ;;
        --check-automation-guard)
            CHECK_AUTOMATION_GUARD_ONLY=1
            shift
            ;;
        -h|--help)
            echo "Usage: $0 [--variant release|debug-repro] [--check-automation-guard]"
            exit 0
            ;;
        *)
            echo "[ERR] Unknown argument: $1 (expected --variant release|debug-repro)" >&2
            exit 1
            ;;
    esac
done
if [[ "$BUILD_TYPE" != "release" && "$BUILD_TYPE" != "debug-repro" ]]; then
    echo "[ERR] Invalid variant '$BUILD_TYPE' (expected release or debug-repro)" >&2
    exit 1
fi

# RT-C08: Enforce single global test macro DW8_TEST_AUTOMATION=0 and physical
# exclusion of host_pc/dw8_*.c automation sources on release Android builds.
# debug-repro may opt in to DW8_TEST_AUTOMATION=1 for on-device diagnostics.
DW8_TEST_AUTOMATION="${DW8_TEST_AUTOMATION:-0}"
if [[ "$BUILD_TYPE" == "release" && "$DW8_TEST_AUTOMATION" != "0" ]]; then
    echo "[ERR] RT-C08 violation: DW8_TEST_AUTOMATION must be 0 for release Android builds (got '$DW8_TEST_AUTOMATION')" >&2
    exit 1
fi
if [[ "$DW8_TEST_AUTOMATION" != "0" && "$DW8_TEST_AUTOMATION" != "1" ]]; then
    echo "[ERR] Invalid DW8_TEST_AUTOMATION='$DW8_TEST_AUTOMATION' (expected 0 or 1)" >&2
    exit 1
fi
export DW8_TEST_AUTOMATION

python3 - "${BASH_SOURCE[0]}" "$REPO_ROOT/android/app/src/main/cpp/CMakeLists.txt" "$BUILD_TYPE" <<'PY'
import re, sys
from pathlib import Path
build_sh, android_cmake, variant = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
allowed = {"host_pc/dw8_pgo_harness.c"}
errs = []
sh_txt = build_sh.read_text(encoding="utf-8", errors="replace")
for m in re.finditer(r"(?m)^\s*(PGO_(?:NO_X28_)?C(?:XX)?_SRCS)\s*=\s*\((.*?)\)", sh_txt, flags=re.DOTALL):
    arr_name, body = m.group(1), m.group(2)
    for hit in re.findall(r"host_pc/dw8_[A-Za-z0-9_]+\.(?:c|cc|cpp|cxx)", body):
        if hit not in allowed:
            errs.append(f"forbidden test module in {arr_name}: {hit}")
if variant == "release" and android_cmake.is_file():
    ac_txt = android_cmake.read_text(encoding="utf-8", errors="replace")
    for hit in re.findall(r"host_pc/dw8_[A-Za-z0-9_]+\.(?:c|cc|cpp|cxx)", ac_txt):
        errs.append(f"forbidden host_pc test module in android CMakeLists.txt: {hit}")
    if re.search(r"DW8_TEST_AUTOMATION\s*=\s*(?!0\b)\S+", ac_txt):
        errs.append("android CMakeLists.txt enables non-zero DW8_TEST_AUTOMATION")
if errs:
    sys.stderr.write("[ERR] RT-C08 physical isolation violation: " + "; ".join(errs) + "\n")
    sys.exit(1)
PY

if [[ "$CHECK_AUTOMATION_GUARD_ONLY" == "1" ]]; then
    echo "[RT-C08] DW8_TEST_AUTOMATION=$DW8_TEST_AUTOMATION & physical isolation guard: PASS (variant=$BUILD_TYPE)"
    exit 0
fi

# Resolve mandatory permanent personal keystore (ZERO debug.keystore fallback!)
EXPECTED_CERT_FILE="$SCRIPT_DIR/expected_signing_cert_sha256.txt"
KS_PROPS_FILE="$REPO_ROOT/android/keystore.properties"
read_prop() {
    local key="$1"
    if [[ -f "$KS_PROPS_FILE" ]]; then
        grep -E "^${key}=" "$KS_PROPS_FILE" | tail -n 1 | cut -d'=' -f2- | tr -d '\r' || true
    fi
}

KEYSTORE="${DW8_KEYSTORE_PATH:-$(read_prop storeFile)}"
if [[ -z "$KEYSTORE" ]]; then
    KEYSTORE="$HOME/.dw8_y700_personal.jks"
fi
KEY_ALIAS="${DW8_KEY_ALIAS:-$(read_prop keyAlias)}"
if [[ -z "$KEY_ALIAS" ]]; then
    KEY_ALIAS="dw8_y700_personal"
fi
KEYSTORE_PASS="${DW8_KEYSTORE_PASS:-$(read_prop storePassword)}"
PASS_FILE="${DW8_KEYSTORE_PASS_FILE:-$HOME/.dw8_y700_personal.pass}"
if [[ -z "$KEYSTORE_PASS" && -s "$PASS_FILE" ]]; then
    KEYSTORE_PASS="$(tr -d '\r\n' < "$PASS_FILE")"
fi
KEY_PASS="${DW8_KEY_PASS:-$(read_prop keyPassword)}"
if [[ -z "$KEY_PASS" ]]; then
    KEY_PASS="$KEYSTORE_PASS"
fi

if [[ ! -f "$KEYSTORE" || ! -r "$KEYSTORE" ]]; then
    echo "[ERR] Permanent personal keystore missing or unreadable: $KEYSTORE" >&2
    echo "[ERR] Run 'bash tools/android/init_personal_keystore.sh' once to initialize it (zero debug.keystore fallback)." >&2
    exit 1
fi
if [[ -z "$KEYSTORE_PASS" || -z "$KEY_PASS" ]]; then
    echo "[ERR] Keystore password missing (set DW8_KEYSTORE_PASS, DW8_KEYSTORE_PASS_FILE, or android/keystore.properties)." >&2
    exit 1
fi
if [[ ! -s "$EXPECTED_CERT_FILE" ]]; then
    echo "[ERR] Missing signing cert anchor file: $EXPECTED_CERT_FILE" >&2
    exit 1
fi
EXPECTED_CERT_SHA256="$(tr -d ':\r\n \t' < "$EXPECTED_CERT_FILE" | tr '[:upper:]' '[:lower:]')"
if [[ ! "$EXPECTED_CERT_SHA256" =~ ^[0-9a-f]{64}$ ]]; then
    echo "[ERR] Invalid 64-hex SHA-256 fingerprint in $EXPECTED_CERT_FILE: '$EXPECTED_CERT_SHA256'" >&2
    exit 1
fi

# Static lock: assert android/app/build.gradle.kts matches authoritative build_apk.sh constants
GRADLE_KTS="$REPO_ROOT/android/app/build.gradle.kts"
if [[ ! -f "$GRADLE_KTS" ]]; then
    echo "[ERR] Missing Gradle file for consistency check: $GRADLE_KTS" >&2
    exit 1
fi
python3 - "$GRADLE_KTS" \
    "$EXPECTED_VERSION_NAME" "$EXPECTED_VERSION_CODE" \
    "$EXPECTED_MIN_SDK" "$EXPECTED_TARGET_SDK" \
    "$EXPECTED_COMPILE_SDK" "$EXPECTED_NDK_VERSION" <<'PY'
import re, sys
from pathlib import Path
txt = Path(sys.argv[1]).read_text(encoding="utf-8")
checks = [
    ("versionName", rf'versionName\s*=\s*"{re.escape(sys.argv[2])}"', sys.argv[2]),
    ("versionCode", rf'versionCode\s*=\s*{re.escape(sys.argv[3])}\b', sys.argv[3]),
    ("minSdk",      rf'minSdk\s*=\s*{re.escape(sys.argv[4])}\b', sys.argv[4]),
    ("targetSdk",   rf'targetSdk\s*=\s*{re.escape(sys.argv[5])}\b', sys.argv[5]),
    ("compileSdk",  rf'compileSdk\s*=\s*{re.escape(sys.argv[6])}\b', sys.argv[6]),
    ("ndkVersion",  rf'ndkVersion\s*=\s*"{re.escape(sys.argv[7])}"', sys.argv[7]),
]
errs = [f"{name} != {val}" for name, pat, val in checks if not re.search(pat, txt)]
if errs:
    sys.stderr.write("[ERR] build.gradle.kts drifted from authoritative build_apk.sh: " + ", ".join(errs) + "\n")
    sys.exit(1)
PY

# Gate 1: Zero stale Hor+ UI strings in android/app/src/main/java/ (AUDIT #20)
if grep -rn "Hor+" "$REPO_ROOT/android/app/src/main/java/"; then
    echo "[ERR] stale Hor+ UI text found in android/app/src/main/java/" >&2
    exit 1
fi
echo "[gate 1/9] Hor+ UI text audit: PASS (0 hits)"

UNAME_S="$(uname -s)"
if [[ "$UNAME_S" == "Darwin" ]]; then
    NDK_HOST_TAG="darwin-x86_64"
    DEFAULT_SDK_HOME="$HOME/Library/Android/sdk"
else
    NDK_HOST_TAG="linux-x86_64"
    DEFAULT_SDK_HOME="$HOME/android-sdk"
fi
host_file_size() { stat -c '%s' "$1" 2>/dev/null || stat -f '%z' "$1"; }

SDK_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$DEFAULT_SDK_HOME}}"
if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME}" ]]; then
    NDK_HOME="${ANDROID_NDK_HOME}"
elif [[ -d "${SDK_HOME}/ndk/28.2.13676358" ]]; then
    NDK_HOME="${SDK_HOME}/ndk/28.2.13676358"
else
    NDK_HOME="/opt/android-ndk/current"
fi
GRADLE_HOME="${GRADLE_HOME:-$HOME/gradle-8.7}"

if [[ -z "${JAVA_HOME:-}" ]]; then
    if [[ "$UNAME_S" == "Darwin" ]] && [[ -x /usr/libexec/java_home ]]; then
        JAVA_HOME="$(/usr/libexec/java_home -v 21 2>/dev/null || /usr/libexec/java_home -v 17 2>/dev/null || true)"
    fi
    if [[ -z "${JAVA_HOME:-}" && -d "/Applications/Android Studio.app/Contents/jbr/Contents/Home" ]]; then
        JAVA_HOME="/Applications/Android Studio.app/Contents/jbr/Contents/Home"
    elif [[ -z "${JAVA_HOME:-}" && -d /usr/lib/jvm/java-21-openjdk-amd64 ]]; then
        JAVA_HOME="${JAVA_HOME_21:-/usr/lib/jvm/java-21-openjdk-amd64}"
    fi
    export JAVA_HOME
fi
export ANDROID_HOME="$SDK_HOME"
export ANDROID_SDK_ROOT="$SDK_HOME"
export PATH="${JAVA_HOME:+$JAVA_HOME/bin:}$SDK_HOME/build-tools/36.0.0:$PATH"

BUILD_TOOLS="$SDK_HOME/build-tools/36.0.0"
ANDROID_JAR="$SDK_HOME/platforms/android-36/android.jar"
AAPT2="$BUILD_TOOLS/aapt2"
D8="$BUILD_TOOLS/d8"
ZIPALIGN="$BUILD_TOOLS/zipalign"
APKSIGNER="$BUILD_TOOLS/apksigner"

NDK_BIN="$NDK_HOME/toolchains/llvm/prebuilt/$NDK_HOST_TAG/bin"
CLANG_C="$NDK_BIN/aarch64-linux-android29-clang"
CLANG_CXX="$NDK_BIN/aarch64-linux-android29-clang++"
AR_BIN="$NDK_BIN/llvm-ar"
PROFDATA_BIN="$NDK_BIN/llvm-profdata"
NM_BIN="$NDK_BIN/llvm-nm"
OBJDUMP_BIN="$NDK_BIN/llvm-objdump"
READELF_BIN="$NDK_BIN/llvm-readelf"
SYMBOLIZER_BIN="$NDK_BIN/llvm-symbolizer"
STRIP_BIN="$NDK_BIN/llvm-strip"
BOLT_BIN="$NDK_BIN/llvm-bolt"
QEMU_AARCH64="${QEMU_AARCH64:-/usr/bin/qemu-aarch64}"

KOTLIN_LIB_SEARCH=("$REPO_ROOT/build/host_tools/kotlin_lib" "$GRADLE_HOME/lib" "/opt/homebrew/opt/kotlin/libexec/lib" "/opt/homebrew/opt/gradle/libexec/lib")
KOTLIN_COMPILER_JAR=""
KOTLIN_STDLIB_JAR=""
for kdir in "${KOTLIN_LIB_SEARCH[@]}"; do
    if [[ -d "$kdir" ]]; then
        KOTLIN_COMPILER_JAR="$(ls "$kdir"/kotlin-compiler-embeddable-*.jar 2>/dev/null | head -n 1 || true)"
        KOTLIN_STDLIB_JAR="$(ls "$kdir"/kotlin-stdlib-*.jar 2>/dev/null | grep -v -E 'jdk7|jdk8' | head -n 1 || true)"
        [[ -n "$KOTLIN_COMPILER_JAR" && -n "$KOTLIN_STDLIB_JAR" ]] && break
    fi
done

BUILD_ROOT="$REPO_ROOT/build/android_arm64"
CMAKE_DIR="$BUILD_ROOT/cmake_arm64"
APK_WORK="$BUILD_ROOT/apk_work"
PGO_DIR="$REPO_ROOT/build/pgo"
PGO_RAW_DIR="$PGO_DIR/raw"
PGO_RT_OBJ_DIR="$BUILD_ROOT/pgo_rt_obj"
PREWARM_DIR="$BUILD_ROOT/prewarm"

if [[ -n "${DW8_GAME_DIR:-}" ]]; then
    GAME_DIR="$DW8_GAME_DIR"
elif [[ -d "$HOME/workspace/DW8_Canonical" ]]; then
    GAME_DIR="$HOME/workspace/DW8_Canonical"
else
    GAME_DIR="/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_Canonical"
fi

ENABLE_PGO="${DW8_ENABLE_PGO:-0}"
ENABLE_THINLTO="${DW8_ENABLE_THINLTO:-0}"
BOLT_MODE="${DW8_BOLT_MODE:-off}"
if [[ "$BOLT_MODE" != "functions" && "$BOLT_MODE" != "full" && "$BOLT_MODE" != "off" ]]; then
    echo "[ERR] Invalid DW8_BOLT_MODE='$BOLT_MODE' (expected functions|full|off)" >&2
    exit 1
fi
ENABLE_BOLT="${DW8_ENABLE_BOLT:-0}"
if [[ "$BOLT_MODE" == "off" ]]; then
    ENABLE_BOLT=0
fi
BUNDLE_PREWARM="${DW8_BUNDLE_PREWARM:-0}"
REGEN_PGO="${DW8_REGEN_PGO:-0}"
PGO_FRAMES="${DW8_PGO_FRAMES:-20}"
EXTRA_VARIANT_CFLAGS=""
EXTRA_VARIANT_LDFLAGS=""
DEBUG_HWASAN="${DW8_DEBUG_HWASAN:-1}"
if [[ "$BUILD_TYPE" == "release" ]]; then
    OUT_APK="$BUILD_ROOT/dw8-recomp-y700.apk"
    CMAKE_BUILD_TYPE="Release"
    DEBUG_HWASAN="0"
else
    OUT_APK="$BUILD_ROOT/dw8-recomp-y700-debug-repro.apk"
    CMAKE_BUILD_TYPE="RelWithDebInfo"
    ENABLE_BOLT=0
    if [[ "$DEBUG_HWASAN" == "1" ]]; then
        EXTRA_VARIANT_CFLAGS="-fsanitize=hwaddress -fno-omit-frame-pointer -O1 -gdwarf-4 -gline-tables-only"
        EXTRA_VARIANT_LDFLAGS="-fsanitize=hwaddress"
    else
        EXTRA_VARIANT_CFLAGS="-fno-omit-frame-pointer -O2 -gdwarf-4 -gline-tables-only"
        EXTRA_VARIANT_LDFLAGS=""
    fi
fi
EFFECTIVE_BOLT_MODE="$BOLT_MODE"
if [[ "$ENABLE_BOLT" != "1" ]]; then
    EFFECTIVE_BOLT_MODE="off"
fi
JOBS="${DW8_JOBS:-16}"
ISA_BASE_FLAGS="-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 -gdwarf-4 -gline-tables-only -fno-omit-frame-pointer"
ISA_X28_FLAGS="${ISA_BASE_FLAGS} -ffixed-x28 -DDW8_USE_FIXED_X28=1"

REQ_TOOLS=("$AAPT2" "$D8" "$ZIPALIGN" "$APKSIGNER" "$ANDROID_JAR" "$CLANG_C" "$CLANG_CXX" "$NM_BIN" "$OBJDUMP_BIN" "$READELF_BIN" "$SYMBOLIZER_BIN" "$STRIP_BIN")
if [[ "$ENABLE_PGO" == "1" ]]; then
    REQ_TOOLS+=("$PROFDATA_BIN" "$QEMU_AARCH64")
fi
if [[ "$ENABLE_BOLT" == "1" ]]; then
    REQ_TOOLS+=("$BOLT_BIN")
fi
for req in "${REQ_TOOLS[@]}"; do
    if [[ ! -e "$req" ]]; then
        echo "[ERR] Required build tool/file missing: $req"
        exit 1
    fi
done
if [[ ! -f "$NDK_HOME/source.properties" ]] || ! grep -q "28.2.13676358" "$NDK_HOME/source.properties"; then
    echo "[ERR] Expected NDK 28.2.13676358 at $NDK_HOME"
    exit 1
fi
if [[ -z "$KOTLIN_COMPILER_JAR" || -z "$KOTLIN_STDLIB_JAR" ]]; then
    echo "[ERR] Kotlin compiler / stdlib JARs not found under $GRADLE_HOME/lib"
    exit 1
fi

echo "=== dw8-recomp Android ARM64 Y700 APK Build (Stage 1a Clean Baseline Defaults) ==="
echo "Variant:      $BUILD_TYPE (DW8_TEST_AUTOMATION=$DW8_TEST_AUTOMATION)"
echo "JAVA_HOME:    $JAVA_HOME"
echo "ANDROID_HOME: $SDK_HOME"
echo "NDK_HOME:     $NDK_HOME"
echo "Kotlin JAR:   $(basename "$KOTLIN_COMPILER_JAR")"
echo "Game Dir:     $GAME_DIR"
echo "Keystore:     $KEYSTORE (alias=$KEY_ALIAS)"
echo "Opt toggles:  PGO=$ENABLE_PGO  ThinLTO=$ENABLE_THINLTO  BOLT=$ENABLE_BOLT (mode=$EFFECTIVE_BOLT_MODE)  Prewarm=$BUNDLE_PREWARM"
echo ""

# D-01 Option B asset preflight check
ASSET_CHECKER="$REPO_ROOT/tools/asset_check/check_dw8_assets.py"
if [[ -f "$ASSET_CHECKER" ]]; then
    mkdir -p "$BUILD_ROOT"
    python3 "$ASSET_CHECKER" "$GAME_DIR" "$BUILD_ROOT/preflight_assets.json"
fi

# ---------------------------------------------------------------------------
# 1. Ensure prebuilt ARM64 middleware dependencies exist
# ---------------------------------------------------------------------------
if [[ ! -f "$BUILD_ROOT/sdl2/lib/libSDL2.so" ]]; then
    "$SCRIPT_DIR/build_sdl2_arm64.sh"
fi
FAUDIO_SRC="$REPO_ROOT/third_party/FAudio/src/FAudio_platform_sdl2.c"
FAUDIO_ARM64_LIB="$BUILD_ROOT/faudio/libFAudio.a"
if [[ ! -f "$FAUDIO_ARM64_LIB" || ( -f "$FAUDIO_SRC" && "$FAUDIO_SRC" -nt "$FAUDIO_ARM64_LIB" ) ]]; then
    "$SCRIPT_DIR/build_faudio_arm64.sh"
fi
if ! (set +o pipefail; strings "$FAUDIO_ARM64_LIB" | grep -q "DW8_AUDIO_QUANTUM"); then
    echo "[ERR] $FAUDIO_ARM64_LIB missing DW8_AUDIO_QUANTUM (stale libFAudio.a)!" >&2
    exit 1
fi
if [[ ! -f "$BUILD_ROOT/ffmpeg/lib/libavcodec.a" ]]; then
    "$SCRIPT_DIR/build_ffmpeg_arm64.sh"
fi

# ---------------------------------------------------------------------------
# 2. Stage 1 PGO collection via dw8_pgo_harness_arm64 under qemu-aarch64
# ---------------------------------------------------------------------------
PROFDATA_PATH="${DW8_PGO_PROFDATA:-$PGO_DIR/dw8_pgo.profdata}"
mkdir -p "$PGO_DIR" "$PGO_RAW_DIR"

if [[ "$ENABLE_PGO" != "1" ]]; then
    echo "[1/8] Skipping PGO collection (DW8_ENABLE_PGO=$ENABLE_PGO)"
elif [[ "$REGEN_PGO" != "1" && "${DW8_SKIP_PGO_COLLECT:-0}" == "1" && -s "$PROFDATA_PATH" ]]; then
    echo "[1/8] Reusing existing PGO profdata: $PROFDATA_PATH"
elif [[ "$REGEN_PGO" != "1" && -n "${DW8_PGO_PROFDATA:-}" && -s "$DW8_PGO_PROFDATA" ]]; then
    echo "[1/8] Using provided hardware/custom PGO profdata: $PROFDATA_PATH"
else
    echo "[1/8] Stage-1 PGO (DW8_REGEN_PGO=$REGEN_PGO): building & running dw8_pgo_harness_arm64 under qemu-aarch64 (${PGO_FRAMES} frames)..."
    rm -f "$PGO_RAW_DIR"/*.profraw "$PGO_DIR/dw8_pgo.profdata" "$PGO_DIR/dw8_recomp.fdata"

    # Build PGO-instrumented lifted archive
    PGO_GEN_FLAG="-fprofile-generate=$PGO_RAW_DIR"
    DW8_ANDROID_OBJ_DIR="$BUILD_ROOT/obj_pgo" \
    DW8_ANDROID_ARCHIVE_OUT="$BUILD_ROOT/libdw8_lifted_arm64_pgo.a" \
    DW8_PGO_CFLAGS="$PGO_GEN_FLAG" \
    DW8_ENABLE_THINLTO="$ENABLE_THINLTO" \
    DW8_JOBS="$JOBS" \
        bash "$SCRIPT_DIR/build_android_arm64.sh"

    # Compile runtime + dw8_pgo_harness.c with identical ISA + -ffixed-x28 + ThinLTO + PGO-gen flags
    rm -rf "$PGO_RT_OBJ_DIR"
    mkdir -p "$PGO_RT_OBJ_DIR"

    PGO_COMMON_DEFS=(
        -DDW8_TEST_AUTOMATION=0
        -DDW8_M2_MEMORY_GOV=1
        -DDW8_M2_STREAM_POOL_MIB=640
        -DDW8_M2_ORYON_PERF_MASK=0x1E
        -DDW8_ENABLE_VK_ADRENO=1
        -DDW8_ENABLE_KTGL_HOOK=1
        -DDW8_HAVE_Y700_SCHED=1
        -DDW8_HAVE_Y700_TELEMETRY=1
    )
    PGO_INCS=(
        "-I$REPO_ROOT/runtime/x86_librecomp"
        "-I$REPO_ROOT/runtime/core"
        "-I$REPO_ROOT/runtime/hooks"
        "-I$REPO_ROOT/runtime/win32"
        "-I$REPO_ROOT/runtime/d3d9_bridge"
        "-I$REPO_ROOT/runtime/d3d9_bridge/sal_compat"
        "-I$REPO_ROOT/third_party/DirectXMath/Inc"
        "-I$REPO_ROOT/runtime/audio"
        "-I$REPO_ROOT/runtime/input"
        "-I$REPO_ROOT/runtime/ktgl_hook"
        "-I$REPO_ROOT/runtime/vk_adreno"
        "-I$REPO_ROOT/runtime/w32_modern/audio"
        "-I$REPO_ROOT/runtime/w32_modern/rhi"
        "-I$REPO_ROOT/runtime/w32_modern/rhi/re_spirv"
        "-I$REPO_ROOT/third_party/dxvk/include/spirv/include"
        "-I$REPO_ROOT/tools/shader_lift"
        "-I$REPO_ROOT/runtime/sched"
        "-I$REPO_ROOT/runtime/debug"
    )
    PGO_LTO=""
    if [[ "$ENABLE_THINLTO" == "1" || "$ENABLE_THINLTO" == "ON" ]]; then
        PGO_LTO="-flto=thin"
    fi

    PGO_C_SRCS=(
        "runtime/core/mem.c"
        "runtime/core/dw8_level_watch.c"
        "runtime/core/dispatch.c"
        "runtime/core/pe_loader.c"
        "runtime/hooks/dw8_hooks.c"
        "runtime/win32/seh_unwinder.c"
        "runtime/win32/atomic_file.c"
        "runtime/win32/save_backup.c"
        "runtime/win32/steam_dlc_table.c"
        "runtime/win32/kernel32_shim.c"
        "runtime/win32/archive_vfs.c"
        "runtime/win32/user32_gdi32_shim.c"
        "runtime/win32/misc_win32_shim.c"
        "runtime/win32/steam_api_shim.c"
        "runtime/vcomp/vcomp_shim.c"
        "runtime/d3d9_bridge/d3d9_ctab.c"
        "runtime/d3d9_bridge/d3d9_fmt_table.c"
        "runtime/d3d9_bridge/d3d9_shim.c"
        "runtime/d3d9_bridge/y700_glyphs.c"
        "runtime/audio/xaudio2_shim.c"
        "runtime/x86_librecomp/shims/faudio_guest_bridge.c"
        "runtime/video/dshow_shim.c"
        "runtime/input/dinput8_shim.c"
        "runtime/sched/dw8_sched.c"
        "runtime/sched/dw8_telemetry.c"
        "runtime/sched/dw8_surface_lease.c"
        "runtime/sched/dw8_present_pacer.c"
        "runtime/sched/dw8_frame_step_gov.c"
        "runtime/core/dw8_stub_tracker.c"
        "host_pc/dw8_pgo_harness.c"
    )
    PGO_NO_X28_C_SRCS=(
        "runtime/debug/dw8_crash_handler.c"
        "runtime/debug/dw8_ring_log.c"
        "runtime/debug/dw8_bug_bundle.c"
    )
    PGO_CXX_SRCS=(
        "runtime/d3d9_bridge/d3dx9_math.cpp"
        "runtime/d3d9_bridge/d3dx9_c_bridge.cpp"
        "runtime/ktgl_hook/ktgl_hook.cpp"
        "runtime/w32_modern/rhi/vk_adreno_rhi_device.cpp"
        "runtime/w32_modern/rhi/re_spirv/re-spirv.cpp"
        "runtime/vk_adreno/vk_adreno_core.cpp"
        "runtime/vk_adreno/vk_adreno_ops.cpp"
        "runtime/vk_adreno/vk_pso_prewarm.cpp"
        "runtime/vk_adreno/vk_micro_probe.cpp"
        "runtime/vk_adreno/vk_pass_bisector.cpp"
        "runtime/vk_adreno/vk_vvl_loader.cpp"
        "tools/shader_lift/sm3_ir.cpp"
        "tools/shader_lift/sm3_spv_emit.cpp"
    )
    PGO_PATCH_CXX_SRCS=(
        "patches/dw8/dw8_ui_keyconfig_patch.cpp"
        "patches/dw8/dw8_crt_wpn_audio_patch.cpp"
        "patches/dw8/dw8_ktgl_engine_patch.cpp"
    )

    PGO_OBJS=()
    for src in "${PGO_C_SRCS[@]}"; do
        obj="$PGO_RT_OBJ_DIR/$(basename "$src").o"
        "$CLANG_C" -O3 -std=c11 $ISA_X28_FLAGS -ffunction-sections -fdata-sections \
            $PGO_LTO "$PGO_GEN_FLAG" "${PGO_COMMON_DEFS[@]}" "${PGO_INCS[@]}" \
            -Wno-unused-parameter -Wno-unused-function \
            -c "$REPO_ROOT/$src" -o "$obj"
        PGO_OBJS+=("$obj")
    done
    for src in "${PGO_NO_X28_C_SRCS[@]}"; do
        obj="$PGO_RT_OBJ_DIR/$(basename "$src").o"
        "$CLANG_C" -O3 -std=c11 $ISA_BASE_FLAGS -Wframe-larger-than=4096 -ffunction-sections -fdata-sections \
            $PGO_LTO "$PGO_GEN_FLAG" "${PGO_COMMON_DEFS[@]}" "${PGO_INCS[@]}" \
            -Wno-unused-parameter -Wno-unused-function \
            -c "$REPO_ROOT/$src" -o "$obj"
        PGO_OBJS+=("$obj")
    done
    for src in "${PGO_CXX_SRCS[@]}"; do
        obj="$PGO_RT_OBJ_DIR/$(basename "$src").o"
        "$CLANG_CXX" -O3 -std=c++20 $ISA_X28_FLAGS -ffunction-sections -fdata-sections \
            $PGO_LTO "$PGO_GEN_FLAG" "${PGO_COMMON_DEFS[@]}" "${PGO_INCS[@]}" \
            -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unused-function \
            -c "$REPO_ROOT/$src" -o "$obj"
        PGO_OBJS+=("$obj")
    done

    PGO_PATCH_OBJS=()
    for src in "${PGO_PATCH_CXX_SRCS[@]}"; do
        pobj="$PGO_RT_OBJ_DIR/$(basename "$src").o"
        "$CLANG_CXX" -O3 -std=c++20 $ISA_X28_FLAGS -ffunction-sections -fdata-sections \
            $PGO_LTO "$PGO_GEN_FLAG" "${PGO_COMMON_DEFS[@]}" "${PGO_INCS[@]}" \
            -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unused-function \
            -c "$REPO_ROOT/$src" -o "$pobj"
        PGO_PATCH_OBJS+=("$pobj")
    done

    PGO_RT_LIB="$BUILD_ROOT/libdw8_runtime_pgo_arm64.a"
    rm -f "$PGO_RT_LIB"
    "$AR_BIN" rcs "$PGO_RT_LIB" "${PGO_OBJS[@]}"

    PGO_HARNESS_BIN="$BUILD_ROOT/dw8_pgo_harness_arm64"
    "$CLANG_CXX" -static $ISA_BASE_FLAGS $PGO_LTO "$PGO_GEN_FLAG" \
        -Wl,--build-id=sha1 \
        -Wl,--gc-sections \
        "${PGO_PATCH_OBJS[@]}" \
        -Wl,--start-group "$BUILD_ROOT/libdw8_lifted_arm64_pgo.a" "$PGO_RT_LIB" -Wl,--end-group \
        -static-libstdc++ -lz -lm -ldl \
        -o "$PGO_HARNESS_BIN"

    ANDROID_NDK_HOME="$NDK_HOME" DW8_REQUIRE_NDK_28=1 \
        bash "$SCRIPT_DIR/check_arm64_isa.sh" "$PGO_HARNESS_BIN"

    echo "    Executing dw8_pgo_harness_arm64 under $QEMU_AARCH64 (headless CPU)..."
    LLVM_PROFILE_FILE="$PGO_RAW_DIR/dw8_%p.profraw" \
    DW8_HEADLESS=1 \
    DW8_PGO_FRAMES="$PGO_FRAMES" \
        "$QEMU_AARCH64" "$PGO_HARNESS_BIN" --max-frames "$PGO_FRAMES" "$GAME_DIR"

    PROFRAW_LIST=("$PGO_RAW_DIR"/*.profraw)
    if [[ ! -e "${PROFRAW_LIST[0]}" ]]; then
        echo "[ERR] No .profraw files emitted by dw8_pgo_harness_arm64!"
        exit 1
    fi
    "$PROFDATA_BIN" merge -output="$PROFDATA_PATH" "$PGO_RAW_DIR"/*.profraw
    echo "    Merged PGO profile -> $PROFDATA_PATH ($(host_file_size "$PROFDATA_PATH") bytes)"
fi

# ---------------------------------------------------------------------------
# 3. Stage 2: Build libdw8_lifted_arm64.a + libdw8recomp.so
# ---------------------------------------------------------------------------
PGO_USE_FLAGS=""
if [[ "$ENABLE_PGO" == "1" ]]; then
    PGO_USE_FLAGS="-fprofile-use=$PROFDATA_PATH -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled"
fi
EMIT_RELOCS_FLAG=""
if [[ "$ENABLE_BOLT" == "1" ]]; then
    EMIT_RELOCS_FLAG="-Wl,--emit-relocs"
fi

LIFTED_MODE_STAMP="$BUILD_ROOT/libdw8_lifted_arm64.a.mode"
DESIRED_LIFTED_MODE="pgo=${ENABLE_PGO}_lto=${ENABLE_THINLTO}"
CUR_LIFTED_MODE=""
if [[ -f "$LIFTED_MODE_STAMP" ]]; then
    CUR_LIFTED_MODE="$(tr -d '\r\n' < "$LIFTED_MODE_STAMP")"
fi

echo "[2/8] Building libdw8_lifted_arm64.a (mode: $DESIRED_LIFTED_MODE)..."
if [[ "$REGEN_PGO" != "1" && "$CUR_LIFTED_MODE" == "$DESIRED_LIFTED_MODE" && -s "$BUILD_ROOT/libdw8_lifted_arm64.a" ]]; then
    echo "    Reusing existing $BUILD_ROOT/libdw8_lifted_arm64.a ($DESIRED_LIFTED_MODE)"
else
    DW8_PGO_CFLAGS="$PGO_USE_FLAGS" \
    DW8_ENABLE_THINLTO="$ENABLE_THINLTO" \
    DW8_JOBS="$JOBS" \
        bash "$SCRIPT_DIR/build_android_arm64.sh"
    printf '%s\n' "$DESIRED_LIFTED_MODE" > "$LIFTED_MODE_STAMP"
fi

echo "[3/8] Building libdw8recomp.so (mode: $DESIRED_LIFTED_MODE, bolt=$ENABLE_BOLT, test_auto=$DW8_TEST_AUTOMATION)..."
# Reconfigure cleanly when flags change
rm -rf "$CMAKE_DIR"
cmake -G Ninja \
    -S "$REPO_ROOT/android/app/src/main/cpp" \
    -B "$CMAKE_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
    -DCMAKE_C_FLAGS="$PGO_USE_FLAGS $EXTRA_VARIANT_CFLAGS" \
    -DCMAKE_CXX_FLAGS="$PGO_USE_FLAGS $EXTRA_VARIANT_CFLAGS" \
    -DCMAKE_SHARED_LINKER_FLAGS="-Wl,--build-id=sha1 $EMIT_RELOCS_FLAG $PGO_USE_FLAGS $EXTRA_VARIANT_LDFLAGS" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_shared \
    -DDW8_TEST_AUTOMATION="$DW8_TEST_AUTOMATION" \
    -DDW8_LINK_RUNTIME=ON \
    -DDW8_LINK_LIFTED_ARCHIVE=ON \
    -DDW8_ENABLE_SDL2=ON \
    -DDW8_ENABLE_FAUDIO=ON \
    -DDW8_ENABLE_FFMPEG=ON \
    -DDW8_ENABLE_THINLTO="$ENABLE_THINLTO"

cmake --build "$CMAKE_DIR" -j "$JOBS"

cp -f "$CMAKE_DIR/libdw8recomp.so" "$CMAKE_DIR/libdw8recomp.so.prebolt"

# Helper: extract GNU build-id hex from ELF via llvm-readelf -n
get_gnu_build_id() {
    local elf="$1"
    "$READELF_BIN" -n "$elf" | awk '/Build ID:/{print tolower($3); exit}'
}

BUILD_ID_PREBOLT="$(get_gnu_build_id "$CMAKE_DIR/libdw8recomp.so.prebolt")"
if [[ ! "$BUILD_ID_PREBOLT" =~ ^[0-9a-f]{16,}$ ]]; then
    echo "[ERR] Invalid or missing NT_GNU_BUILD_ID in libdw8recomp.so.prebolt: '$BUILD_ID_PREBOLT'" >&2
    exit 1
fi
echo "    Pre-BOLT NT_GNU_BUILD_ID: $BUILD_ID_PREBOLT"

# ---------------------------------------------------------------------------
# 4. BOLT optimization + pre-strip symbol archive + ISA/x28/JNI/DT_NEEDED gates
# ---------------------------------------------------------------------------
BOLT_MATCH_RATE="skipped"
BOLT_LOG_PATH="$CMAKE_DIR/bolt.log"
FDATA_PATH="$PGO_DIR/dw8_recomp.fdata"
if [[ "$ENABLE_BOLT" == "1" ]]; then
    echo "[4/8] Generating BOLT .fdata and running llvm-bolt (mode=$EFFECTIVE_BOLT_MODE) on libdw8recomp.so..."
    if ! (set +o pipefail; "$READELF_BIN" -S "$CMAKE_DIR/libdw8recomp.so.prebolt" | grep -q '\.rela\.text'); then
        echo "[ERR] .rela.text section missing in libdw8recomp.so.prebolt (-Wl,--emit-relocs required for BOLT)"
        exit 1
    fi

    python3 "$SCRIPT_DIR/gen_bolt_fdata_from_pgo.py" \
        --llvm-profdata "$PROFDATA_BIN" \
        --llvm-nm "$NM_BIN" \
        --llvm-objdump "$OBJDUMP_BIN" \
        --profdata "$PROFDATA_PATH" \
        --so "$CMAKE_DIR/libdw8recomp.so.prebolt" \
        --out "$FDATA_PATH"

    BOLT_ARGS=(
        --data="$FDATA_PATH"
        --lite
        --reorder-functions=cdsort
        --update-debug-sections
        --dyno-stats
    )
    if [[ "$EFFECTIVE_BOLT_MODE" == "functions" ]]; then
        # NDK 28 (LLVM 19) uses boolean --icf / --icf=1; LLVM 20+ uses --icf=safe.
        if (set +o pipefail; "$BOLT_BIN" --help-hidden 2>&1 | grep -q -- '--icf=<value>'); then
            BOLT_ARGS+=(--icf=safe)
        else
            BOLT_ARGS+=(--icf=1)
        fi
    else
        BOLT_ARGS+=(
            --reorder-blocks=ext-tsp
            --split-functions
            --split-all-cold
        )
    fi

    "$BOLT_BIN" "$CMAKE_DIR/libdw8recomp.so.prebolt" \
        -o "$CMAKE_DIR/libdw8recomp.so.bolt" \
        "${BOLT_ARGS[@]}" 2>&1 | tee "$BOLT_LOG_PATH"

    BOLT_MATCH_RATE="$(python3 - "$BOLT_LOG_PATH" "$EFFECTIVE_BOLT_MODE" <<'PY'
import re, sys
from pathlib import Path
txt = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
bolt_mode = sys.argv[2]
m = re.search(r"BOLT-INFO:\s+(\d+)\s+out of\s+(\d+)\s+functions in the binary\s+\(([^)]+)\)\s+have non-empty execution profile", txt)
if not m:
    sys.stderr.write("[ERR] Could not parse BOLT profile match rate line from bolt.log\n")
    sys.exit(1)
matched, total, pct = int(m.group(1)), int(m.group(2)), m.group(3)
if matched <= 0:
    sys.stderr.write(f"[ERR] BOLT matched 0/{total} functions! Profile is stale or mismatched.\n")
    sys.exit(1)
if bolt_mode == "functions":
    insns = [int(x) for x in re.findall(r"^\s*(\d+)\s*:\s*executed instructions\b", txt, flags=re.MULTILINE)]
    if len(insns) < 2:
        sys.stderr.write("[ERR] Could not parse pre/post executed instructions from bolt.log\n")
        sys.exit(1)
    if insns[-1] > insns[0]:
        sys.stderr.write(f"[ERR] BOLT functions/cdsort regressed executed instructions: post={insns[-1]} > pre={insns[0]}\n")
        sys.exit(1)
print(f"{matched}/{total} ({pct})")
PY
)"
    echo "    [OK] BOLT ($EFFECTIVE_BOLT_MODE) profile match rate: $BOLT_MATCH_RATE"

    cp -f "$CMAKE_DIR/libdw8recomp.so.bolt" "$CMAKE_DIR/libdw8recomp.so"
    echo "    [OK] BOLT optimization applied -> $CMAKE_DIR/libdw8recomp.so"
else
    echo "[4/8] Skipping llvm-bolt (DW8_ENABLE_BOLT=$ENABLE_BOLT)"
    cp -f "$CMAKE_DIR/libdw8recomp.so.prebolt" "$CMAKE_DIR/libdw8recomp.so.bolt"
    echo "BOLT skipped (ENABLE_BOLT=$ENABLE_BOLT)" > "$BOLT_LOG_PATH"
fi

BUILD_ID_BOLT="$(get_gnu_build_id "$CMAKE_DIR/libdw8recomp.so.bolt")"
if [[ "$ENABLE_BOLT" == "1" ]]; then
    # LLVM BOLT intentionally flips the last bit of NT_GNU_BUILD_ID (patchBuildID)
    # so symbol servers distinguish prebolt vs BOLT-rewritten binaries.
    python3 - "$BUILD_ID_PREBOLT" "$BUILD_ID_BOLT" <<'PY'
import sys
pre, post = sys.argv[1], sys.argv[2]
assert len(pre) == len(post) and len(pre) >= 16, f"Bad build-id lengths: {pre} vs {post}"
pre_v, post_v = int(pre, 16), int(post, 16)
if post_v != pre_v and (post_v ^ 1) != pre_v:
    sys.stderr.write(f"[ERR] Unexpected NT_GNU_BUILD_ID change across BOLT: prebolt={pre} bolt={post}\n")
    sys.exit(1)
PY
    echo "    BOLT NT_GNU_BUILD_ID: $BUILD_ID_BOLT (prebolt=$BUILD_ID_PREBOLT)"
else
    if [[ "$BUILD_ID_BOLT" != "$BUILD_ID_PREBOLT" ]]; then
        echo "[ERR] NT_GNU_BUILD_ID mismatch between prebolt ($BUILD_ID_PREBOLT) and bolt ($BUILD_ID_BOLT)!" >&2
        exit 1
    fi
fi

# Gate 3: -ffixed-x28 ABI isolation (Gates B + C directly across Layer 0/1, Gate A on x28 objects/functions)
JNI_OBJ="$(find "$CMAKE_DIR" -name 'jni_bridge.cpp.o' | head -n 1 || true)"
CRASH_OBJ="$(find "$CMAKE_DIR" -name 'dw8_crash_handler.c.o' | head -n 1 || true)"
RING_OBJ="$(find "$CMAKE_DIR" -name 'dw8_ring_log.c.o' | head -n 1 || true)"
BUG_OBJ="$(find "$CMAKE_DIR" -name 'dw8_bug_bundle.c.o' | head -n 1 || true)"
W32_LIB="$(find "$CMAKE_DIR" -name 'libw32_modern.a' | head -n 1 || true)"
if [[ -z "$JNI_OBJ" || -z "$CRASH_OBJ" || -z "$RING_OBJ" || -z "$BUG_OBJ" || -z "$W32_LIB" ]]; then
    echo "[ERR] Missing non-x28 object(s) or libw32_modern.a in $CMAKE_DIR for check_x28_abi.py Gate B!" >&2
    exit 1
fi
python3 "$SCRIPT_DIR/check_x28_abi.py" \
    --nm "$NM_BIN" --objdump "$OBJDUMP_BIN" --clang "$CLANG_C" \
    --gate-b "$JNI_OBJ" "$CRASH_OBJ" "$RING_OBJ" "$BUG_OBJ" "$W32_LIB" \
    --gate-c-tu "$REPO_ROOT/android/app/src/main/cpp/jni_bridge.cpp" \
                "$REPO_ROOT/runtime/debug/dw8_crash_handler.c" \
                "$REPO_ROOT/runtime/debug/dw8_ring_log.c" \
                "$REPO_ROOT/runtime/debug/dw8_bug_bundle.c" \
    --gate-c-flag="-I$REPO_ROOT/runtime/debug" \
    --gate-c-flag="-I$REPO_ROOT/runtime/x86_librecomp" \
    --gate-c-flag="-I$REPO_ROOT/runtime/core" \
    --gate-c-flag="-I$REPO_ROOT/runtime/hooks" \
    --gate-c-flag="-I$REPO_ROOT/runtime/win32" \
    --gate-c-flag="-I$REPO_ROOT/runtime/d3d9_bridge" \
    --gate-c-flag="-I$REPO_ROOT/runtime/audio" \
    --gate-c-flag="-I$REPO_ROOT/runtime/input" \
    --gate-c-flag="-I$REPO_ROOT/runtime/sched"

# Gate A on lifted + runtime functions inside libdw8recomp.so.prebolt (works for both ThinLTO & non-LTO)
python3 - "$REPO_ROOT" "$OBJDUMP_BIN" "$NM_BIN" "$CMAKE_DIR/libdw8recomp.so.prebolt" "$JNI_OBJ" "$CRASH_OBJ" "$RING_OBJ" "$BUG_OBJ" "$W32_LIB" <<'PY'
import subprocess, sys
from pathlib import Path
repo_root, objdump_bin, nm_bin, so_path = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
non_x28_objs = sys.argv[5:]
sys.path.insert(0, str(Path(repo_root) / "tools" / "android"))
import check_x28_abi as x28

non_x28_syms = set()
for obj in non_x28_objs:
    r = subprocess.run([nm_bin, "--defined-only", obj], text=True, capture_output=True)
    for ln in r.stdout.splitlines():
        parts = ln.split()
        if len(parts) >= 3:
            non_x28_syms.add(parts[2])
        elif len(parts) == 2 and parts[0] in ("T", "t", "W", "w"):
            non_x28_syms.add(parts[1])

od = subprocess.run([objdump_bin, "-d", "--disassemble", so_path], text=True, capture_output=True, check=True)
all_v = x28.scan_disasm_gate_a(od.stdout, label=so_path)
# Keep violations for ALL L_* lifted functions and any runtime symbol not belonging to non-x28 TUs/PLT/libc++
filtered = []
for v in all_v:
    parts = v.split(": ", 2)
    func = parts[1] if len(parts) >= 2 else ""
    if func.startswith("L_") or (func not in non_x28_syms and not func.startswith(("Java_", "_Z", "__", "std::", "crt"))):
        # Skip linker/non-runtime C++ or HWASan/sanitizer/plt stubs
        if "@plt" in func or func.startswith(("dw8_x28_trampoline", "dw8_crash_", "dw8_ring_", "dw8_hitch_", "dw8_watchdog_", "__hwasan", "_Unwind", "deregister_tm", "register_tm", "frame_dummy")):
            continue
        # Only strictly enforce on L_* and known dw8_runtime C symbols (non-x28 adapters use x28 callee-saved)
        if func.startswith("L_"):
            filtered.append(v)
if filtered:
    sys.stderr.write(f"[ERR] Gate A x28 clobber in lifted code ({len(filtered)}):\n" + "\n".join(filtered[:20]) + "\n")
    sys.exit(1)
print("[gate 3/9] check_x28_abi.py (Gate A L_* + Gate B + Gate C): PASS")
PY

# Gate 4: Bidirectional 1:1 JNI export check
python3 "$SCRIPT_DIR/check_jni_exports.py" \
    --java-dir "$REPO_ROOT/android/app/src/main/java" \
    --so "$CMAKE_DIR/libdw8recomp.so" \
    --llvm-nm "$NM_BIN"

# RT-C08 Gate: Zero forbidden Host test automation symbols in release Android .so
if [[ "$BUILD_TYPE" == "release" ]]; then
python3 - "$NM_BIN" "$CMAKE_DIR/libdw8recomp.so.prebolt" "$CMAKE_DIR/libdw8recomp.so" <<'PY'
import re, subprocess, sys
from pathlib import Path
nm_bin = sys.argv[1]
prefixes = ("dw8_det_", "dw8_mem_scan_", "dw8_nav_", "dw8_cheat_", "dw8_combat_")
pat = re.compile(r"^(?:_?_)?(" + "|".join(re.escape(p) for p in prefixes) + r")")
scanned = set()
for raw_path in sys.argv[2:]:
    p = Path(raw_path).resolve()
    if not p.is_file() or p in scanned:
        continue
    scanned.add(p)
    r = subprocess.run([nm_bin, str(p)], text=True, capture_output=True, check=False)
    if r.returncode != 0:
        sys.stderr.write(f"[ERR] RT-C08 symbol audit llvm-nm failed on {p}: {r.stderr.strip()}\n")
        sys.exit(1)
    total = 0
    hits = []
    for ln in r.stdout.splitlines():
        parts = ln.split()
        if not parts:
            continue
        sym = parts[-1]
        if sym == ":":
            continue
        total += 1
        if pat.match(sym):
            hits.append(sym)
    if total == 0:
        sys.stderr.write(f"[ERR] RT-C08 symbol audit saw 0 symbols in {p} (refusing silent pass)\n")
        sys.exit(1)
    if hits:
        sys.stderr.write(f"[ERR] RT-C08 violation: forbidden test symbol(s) in {p.name}: {sorted(set(hits))[:20]}\n")
        sys.exit(1)
    print(f"[RT-C08] zero forbidden test symbols in {p.name}: PASS (scanned={total}, hits=0)")
PY
else
    echo "[RT-C08] debug-repro variant: symbol audit skipped (DW8_TEST_AUTOMATION=$DW8_TEST_AUTOMATION)"
fi

# Pre-strip symbol archival: build/symbols/<build-id>/
SYM_DIR="$REPO_ROOT/build/symbols/$BUILD_ID_BOLT"
mkdir -p "$SYM_DIR"
if [[ "$ENABLE_BOLT" == "1" ]]; then
    cp -f "$CMAKE_DIR/libdw8recomp.so.bolt" "$SYM_DIR/libdw8recomp.so.bolt.unstripped"
    rm -f "$SYM_DIR/libdw8recomp.so.unstripped"
else
    cp -f "$CMAKE_DIR/libdw8recomp.so.prebolt" "$SYM_DIR/libdw8recomp.so.unstripped"
    rm -f "$SYM_DIR/libdw8recomp.so.bolt.unstripped"
fi
cp -f "$CMAKE_DIR/libdw8recomp.so.prebolt" "$SYM_DIR/libdw8recomp.so.prebolt"
if [[ -f "$FDATA_PATH" ]]; then
    cp -f "$FDATA_PATH" "$SYM_DIR/dw8_recomp.fdata"
fi
cp -f "$BOLT_LOG_PATH" "$SYM_DIR/bolt.log"

python3 - "$REPO_ROOT" "$SYM_DIR" "$BUILD_ID_BOLT" "$BUILD_ID_PREBOLT" "$BUILD_TYPE" "$ENABLE_BOLT" \
          "$EFFECTIVE_BOLT_MODE" "$EXPECTED_NDK_VERSION" "$BOLT_MATCH_RATE" "$PROFDATA_PATH" \
          "$PREWARM_DIR/shaders_v1.dw8spv" "$PREWARM_DIR/pso_manifest_0x8034A01F.dw8vk" <<'PY'
import hashlib, json, subprocess, sys
from pathlib import Path
repo, sym_dir, bid, pre_bid, variant, enable_bolt, bolt_mode, ndk_ver, bolt_rate, profdata, spv, vk = sys.argv[1:]
def sha256(p):
    fp = Path(p)
    if not fp.is_file():
        return None
    h = hashlib.sha256()
    with fp.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()
commit = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"], text=True, capture_output=True).stdout.strip()
dirty = len([ln for ln in subprocess.run(["git", "-C", repo, "status", "--porcelain"], text=True, capture_output=True).stdout.splitlines() if ln.strip()])
meta = {
    "build_id": bid,
    "prebolt_build_id": pre_bid,
    "variant": variant,
    "bolt_enabled": (enable_bolt == "1"),
    "bolt_mode": bolt_mode,
    "git_commit": commit,
    "git_dirty_count": dirty,
    "ndk_version": ndk_ver,
    "bolt_profile_match_rate": bolt_rate,
    "profdata_sha256": sha256(profdata),
    "dw8spv_sha256": sha256(spv),
    "dw8vk_sha256": sha256(vk),
}
(Path(sym_dir) / "meta.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
print(f"    [OK] Archived symbols & meta.json (bolt_mode={bolt_mode}) -> {sym_dir}")
PY

if [[ "$ENABLE_BOLT" == "1" && "$BUILD_TYPE" == "release" ]]; then
    printf '%s\n' "$BUILD_ID_BOLT" > "$REPO_ROOT/build/symbols/LATEST_RELEASE_BOLT_BUILD_ID"
    echo "    [OK] Updated LATEST_RELEASE_BOLT_BUILD_ID -> $BUILD_ID_BOLT"
fi

# Gate 7: llvm-symbolizer smoke test on BOLT unstripped binary + symbolize_crash.py self-test
python3 "$REPO_ROOT/tools/debug/symbolize_crash.py" --self-test >/dev/null
if [[ "$ENABLE_BOLT" == "1" ]]; then
    python3 - "$NM_BIN" "$SYMBOLIZER_BIN" "$SYM_DIR/libdw8recomp.so.bolt.unstripped" "$EFFECTIVE_BOLT_MODE" "$SYM_DIR/dw8_recomp.fdata" <<'PY'
import re, subprocess, sys
from pathlib import Path
nm_bin, sym_bin, so_path, bolt_mode, fdata_path = sys.argv[1:6]
out = subprocess.run([nm_bin, "-n", "--defined-only", so_path], text=True, capture_output=True, check=True).stdout

hot_profile_set = set()
fp = Path(fdata_path)
if fp.is_file():
    for m in re.finditer(r"\b(L_[0-9A-Fa-f]{8})\b", fp.read_text(encoding="utf-8", errors="replace")):
        hot_profile_set.add(m.group(1))

hot_candidates = []
fallback_l_syms = []
cold_sym = None
seen_addrs = set()
for ln in out.splitlines():
    parts = ln.split()
    if len(parts) < 3 or parts[1] not in ("T", "t"):
        continue
    addr, name = parts[0], parts[2]
    if re.match(r"^L_[0-9A-Fa-f]{8}$", name):
        if addr not in seen_addrs:
            if name in hot_profile_set:
                hot_candidates.append((addr, name))
                seen_addrs.add(addr)
            elif len(fallback_l_syms) < 8:
                fallback_l_syms.append((addr, name))
    elif cold_sym is None and re.match(r"^L_[0-9A-Fa-f]{8}\.cold(?:\.\d+)?$", name):
        cold_sym = (addr, name)

if bolt_mode == "functions":
    chosen = list(hot_candidates[:2])
    for cand in fallback_l_syms:
        if len(chosen) >= 2:
            break
        if cand[0] not in {a for a, _ in chosen} and cand[1] not in {n for _, n in chosen}:
            chosen.append(cand)
    if len(chosen) < 2:
        sys.stderr.write(f"[ERR] Could not find 2 distinct hot L_* symbols in {so_path} (found {chosen})\n")
        sys.exit(1)
    targets = [("hot1", chosen[0]), ("hot2", chosen[1])]
else:
    hot_sym = hot_candidates[0] if hot_candidates else (fallback_l_syms[0] if fallback_l_syms else None)
    if not hot_sym:
        sys.stderr.write("[ERR] Could not find any hot L_* symbol for llvm-symbolizer smoke test\n")
        sys.exit(1)
    if not cold_sym:
        sys.stderr.write("[ERR] Could not find any .cold split L_* symbol in full BOLT-optimized binary!\n")
        sys.exit(1)
    targets = [("hot", hot_sym), ("cold", cold_sym)]

for kind, (addr, name) in targets:
    r = subprocess.run([sym_bin, "--inlines", "--demangle", "-e", so_path, f"0x{addr}"],
                       text=True, capture_output=True, check=True)
    if not re.search(r"dw8_chunk_\d+\.c:\d+", r.stdout):
        sys.stderr.write(f"[ERR] llvm-symbolizer failed to resolve {kind} {name} (0x{addr}) to dw8_chunk_*.c:line:\n{r.stdout}\n")
        sys.exit(1)
    first_loc = [ln.strip() for ln in r.stdout.splitlines() if "dw8_chunk_" in ln][0]
    print(f"[gate 7/9] llvm-symbolizer ({bolt_mode}:{kind}) {name} @ 0x{addr} -> {first_loc}")
PY
fi

echo "    Auditing DT_NEEDED of libdw8recomp.so..."
NEEDED_OUT="$("$READELF_BIN" -d "$CMAKE_DIR/libdw8recomp.so" | grep NEEDED || true)"
printf '%s\n' "$NEEDED_OUT"
if ! grep -q "libvulkan.so" <<<"$NEEDED_OUT"; then
    echo "[ERR] libvulkan.so missing from DT_NEEDED of libdw8recomp.so!"
    exit 1
fi
if grep -qE "libdxvk_d3d9\.so|libhook_impl\.so|libadrenotools" <<<"$NEEDED_OUT"; then
    echo "[ERR] Forbidden RP6/Turnip/DXVK library in DT_NEEDED!"
    exit 1
fi

# ---------------------------------------------------------------------------
# 5. Shader lift self-test (and optional prewarm SPIR-V cache when DW8_BUNDLE_PREWARM=1)
# ---------------------------------------------------------------------------
mkdir -p "$PREWARM_DIR"
PREWARM_SPV="$PREWARM_DIR/shaders_v1.dw8spv"
CLI_BIN="$REPO_ROOT/build/host_pc/dw8_shader_lift_cli"

if [[ ! -x "$CLI_BIN" ]] || \
   [[ "$REPO_ROOT/tools/shader_lift/sm3_ir.cpp" -nt "$CLI_BIN" ]] || \
   [[ "$REPO_ROOT/tools/shader_lift/sm3_ir.h" -nt "$CLI_BIN" ]] || \
   [[ "$REPO_ROOT/tools/shader_lift/sm3_spv_emit.cpp" -nt "$CLI_BIN" ]] || \
   [[ "$REPO_ROOT/tools/shader_lift/sm3_spv_emit.h" -nt "$CLI_BIN" ]] || \
   [[ "$REPO_ROOT/runtime/w32_modern/rhi/re_spirv/re-spirv.cpp" -nt "$CLI_BIN" ]] || \
   [[ "$REPO_ROOT/runtime/w32_modern/rhi/re_spirv/re-spirv.h" -nt "$CLI_BIN" ]] || \
   [[ "$REPO_ROOT/tools/shader_lift/dw8_shader_lift_cli.cpp" -nt "$CLI_BIN" ]]; then
    mkdir -p "$REPO_ROOT/build/host_pc"
    HOST_CXX="$(command -v clang++ || command -v g++)"
    "$HOST_CXX" -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter \
        -I"$REPO_ROOT/tools/shader_lift" \
        -I"$REPO_ROOT/runtime/w32_modern/rhi/re_spirv" \
        -I"$REPO_ROOT/third_party/dxvk/include/spirv/include" \
        "$REPO_ROOT/tools/shader_lift/sm3_ir.cpp" \
        "$REPO_ROOT/tools/shader_lift/sm3_spv_emit.cpp" \
        "$REPO_ROOT/runtime/w32_modern/rhi/re_spirv/re-spirv.cpp" \
        "$REPO_ROOT/tools/shader_lift/dw8_shader_lift_cli.cpp" \
        -lpthread -o "$CLI_BIN"
fi

if [[ "$BUNDLE_PREWARM" == "1" ]]; then
    echo "[5/8] Verifying prewarm SPIR-V shader cache (v2 dual-key, 0x8034A01F)..."
    if [[ ! -s "$PREWARM_SPV" ]] || ! "$CLI_BIN" --check-cache "$PREWARM_SPV" >/dev/null 2>&1; then
        echo "    [INFO] Re-emitting $PREWARM_SPV with unified dw8_vk_default_prewarm_opts()..."
        EXTRACTED_SHADERS="$REPO_ROOT/build/extracted_shaders"
        if [[ ! -d "$EXTRACTED_SHADERS" ]] || ! compgen -G "$EXTRACTED_SHADERS/*.vs3" >/dev/null; then
            /opt/dw8-venv/bin/python "$REPO_ROOT/tools/shader_lift/extract_dw8_shaders.py" \
                "$GAME_DIR" "$EXTRACTED_SHADERS"
        fi
        "$CLI_BIN" \
            --verify-dir "$EXTRACTED_SHADERS" \
            --spirv-val \
            --emit-cache "$PREWARM_SPV"
    fi

    "$CLI_BIN" --check-cache "$PREWARM_SPV"

    python3 - "$PREWARM_SPV" <<'PY'
import struct, sys
from pathlib import Path
p = Path(sys.argv[1])
raw = p.read_bytes()
hdr = struct.unpack("<4I", raw[:16])
assert hdr[0] == 0x56505338, f"Bad dw8spv magic: {hex(hdr[0])}"
assert hdr[1] == 2, f"Frozen dw8spv version must be 2, got {hdr[1]}"
assert hdr[2] == 0x8034A01F, f"Expected driver 0x8034A01F, got {hex(hdr[2])}"
assert hdr[3] > 0, "Empty dw8spv entry table"
zero_opts = 0
for i in range(hdr[3]):
    fields = struct.unpack_from("<Q13I4x", raw, 16 + i * 64)
    if fields[1] == 0:
        zero_opts += 1
assert zero_opts == 0, f"Found {zero_opts} entries with options_hash32 == 0 in {p}"
print(f"    [OK] {p.name}: magic=8SPV ver={hdr[1]} driver=0x{hdr[2]:08X} entries={hdr[3]} zero_opt_hash=0 ({p.stat().st_size} B)")
PY
else
    echo "[5/8] Prewarm bundling OFF (DW8_BUNDLE_PREWARM=0); running dw8_shader_lift_cli --self-test & binary SPIR-V LRZ gate..."
    "$CLI_BIN" --self-test
    AOT_HARNESS_PY="${AOT_HARNESS_PY:-$REPO_ROOT/../aot-skills/harness/aot_harness.py}"
    if [[ -f "$AOT_HARNESS_PY" ]]; then
        LRZ_TMP="$(mktemp -d)"
        "$CLI_BIN" --dump-lrz-fixtures "$LRZ_TMP"
        ALLOW_TK="$(paste -sd, "$LRZ_TMP/texkill_allowlist.txt")"
        python3 "$AOT_HARNESS_PY" --scan-spv "$LRZ_TMP" --allow-texkill "$ALLOW_TK"
        rm -rf "$LRZ_TMP"
    fi
fi

# ---------------------------------------------------------------------------
# 6. Compile Android resources and link manifest via aapt2 (SDK 36)
# ---------------------------------------------------------------------------
echo "[6/8] Compiling resources & Kotlin/Java sources (SDK 36 / JVM 17)..."
rm -rf "$APK_WORK"
mkdir -p "$APK_WORK/res_flat" "$APK_WORK/gen_java" "$APK_WORK/classes" "$APK_WORK/dex" \
         "$APK_WORK/stage/lib/arm64-v8a" "$APK_WORK/stage/assets/prewarm"

python3 - "$REPO_ROOT/android/app/src/main/AndroidManifest.xml" "$APK_WORK/AndroidManifest.xml" "$BUILD_TYPE" <<'PY'
import re, sys
from pathlib import Path
src, dst, variant = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
text = src.read_text(encoding="utf-8")
if 'package="' not in text:
    text = text.replace('<manifest ', '<manifest package="com.dw8recomp" ', 1)
if variant == "debug-repro":
    if 'android:debuggable=' in text:
        text = re.sub(r'android:debuggable="[^"]*"', 'android:debuggable="true"', text)
    else:
        text = re.sub(r'<application(\s)', r'<application android:debuggable="true"\1', text, count=1)
dst.write_text(text, encoding="utf-8")
PY

"$AAPT2" compile --dir "$REPO_ROOT/android/app/src/main/res" -o "$APK_WORK/res_flat/resources.zip"
"$AAPT2" link \
    -I "$ANDROID_JAR" \
    --manifest "$APK_WORK/AndroidManifest.xml" \
    --min-sdk-version "$EXPECTED_MIN_SDK" \
    --target-sdk-version "$EXPECTED_TARGET_SDK" \
    --version-code "$EXPECTED_VERSION_CODE" \
    --version-name "$EXPECTED_VERSION_NAME" \
    --java "$APK_WORK/gen_java" \
    --auto-add-overlay \
    -o "$APK_WORK/base.apk" \
    "$APK_WORK/res_flat/resources.zip"

# Gate 5: aapt2 manifest attribute lock (game category, non-resizeable, sensorLandscape)
XMLTREE_OUT="$("$AAPT2" dump xmltree "$APK_WORK/base.apk" --file AndroidManifest.xml)"
python3 - "$XMLTREE_OUT" "$BUILD_TYPE" <<'PY'
import re, sys
xmltree, variant = sys.argv[1], sys.argv[2]
checks = [
    ("appCategory=0",        r"appCategory\(0x01010545\)=(?:\(type 0x10\)0x0|0)\b"),
    ("resizeableActivity=false", r"resizeableActivity\(0x010104f6\)=(?:\(type 0x12\)0x0|false)\b"),
    ("screenOrientation=6",  r"screenOrientation\(0x0101001e\)=(?:\(type 0x10\)0x6|6)\b"),
]
if variant == "debug-repro":
    checks.append(("debuggable=true", r"debuggable\(0x0101000f\)=(?:\(type 0x12\)0xffffffff|true)\b"))
for label, pat in checks:
    if not re.search(pat, xmltree):
        sys.stderr.write(f"[ERR] Gate 5 FAIL: AndroidManifest.xml missing expected attribute '{label}'\n")
        sys.exit(1)
print(f"[gate 5/9] aapt2 manifest attributes ({variant}): PASS")
PY

R_FILES="$(find "$APK_WORK/gen_java" -name '*.java' || true)"
if [[ -n "$R_FILES" ]]; then
    javac --release 17 -classpath "$ANDROID_JAR" -d "$APK_WORK/classes" $R_FILES
fi

KT_SOURCES=()
while IFS= read -r -d '' f; do
    KT_SOURCES+=("$f")
done < <(find "$REPO_ROOT/android/app/src/main/java" -name '*.kt' -print0 | sort -z)

"$JAVA_HOME/bin/java" -Xmx2048m \
    -cp "$GRADLE_HOME/lib/*" \
    org.jetbrains.kotlin.cli.jvm.K2JVMCompiler \
    -no-stdlib \
    -jvm-target 17 \
    -classpath "$ANDROID_JAR:$KOTLIN_STDLIB_JAR:$APK_WORK/classes" \
    -d "$APK_WORK/classes" \
    "${KT_SOURCES[@]}"

# ---------------------------------------------------------------------------
# 7. Dex + strip + ISA gate + stage assets/prewarm + package + sign
# ---------------------------------------------------------------------------
echo "[7/8] Dexing (--min-api 29), stripping, ISA gating, staging assets/prewarm, and signing..."
CLASS_FILES=()
while IFS= read -r -d '' f; do
    CLASS_FILES+=("$f")
done < <(find "$APK_WORK/classes" -name '*.class' -print0)

if [[ "$BUILD_TYPE" == "release" ]]; then
    "$D8" --release --min-api 29 \
        --lib "$ANDROID_JAR" \
        --output "$APK_WORK/dex" \
        "${CLASS_FILES[@]}" \
        "$KOTLIN_STDLIB_JAR"
else
    "$D8" --debug --min-api 29 \
        --lib "$ANDROID_JAR" \
        --output "$APK_WORK/dex" \
        "${CLASS_FILES[@]}" \
        "$KOTLIN_STDLIB_JAR"
fi

LIBCPP_SHARED="$NDK_HOME/toolchains/llvm/prebuilt/$NDK_HOST_TAG/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"
ABI_DIR="$APK_WORK/stage/lib/arm64-v8a"
ASSETS_PREWARM_DIR="$APK_WORK/stage/assets/prewarm"

cp -f "$CMAKE_DIR/libdw8recomp.so"       "$ABI_DIR/"
cp -f "$BUILD_ROOT/sdl2/lib/libSDL2.so" "$ABI_DIR/"
cp -f "$LIBCPP_SHARED"                   "$ABI_DIR/"

if [[ "$BUILD_TYPE" == "debug-repro" ]]; then
    VVL_SO="${DW8_ANDROID_VVL_SO:-}"
    if [[ -z "$VVL_SO" ]]; then
        VVL_SO="$(find "$NDK_HOME" -path '*arm64-v8a*' -name 'libVkLayer_khronos_validation.so' 2>/dev/null | head -n 1 || true)"
    fi
    if [[ -z "$VVL_SO" ]]; then
        for base in "$REPO_ROOT/build/host_tools/vvl_arm64" /mnt/d/tools "$HOME/.local/y700_android_vvl"; do
            if [[ -d "$base" ]]; then
                VVL_SO="$(find "$base" -name 'libVkLayer_khronos_validation.so' 2>/dev/null | head -n 1 || true)"
                [[ -n "$VVL_SO" ]] && break
            fi
        done
    fi
    if [[ -z "$VVL_SO" || ! -f "$VVL_SO" ]]; then
        echo "[ERR] debug-repro requires arm64-v8a libVkLayer_khronos_validation.so (set DW8_ANDROID_VVL_SO)" >&2
        exit 1
    fi
    python3 - "$VVL_SO" <<'PY'
import struct, sys
from pathlib import Path
raw = Path(sys.argv[1]).read_bytes()[:20]
assert raw[:4] == b"\x7fELF" and raw[4] == 2 and struct.unpack("<H", raw[18:20])[0] == 183, \
    f"Expected ELF64 EM_AARCH64 for VVL: {sys.argv[1]}"
PY
    cp -f "$VVL_SO" "$ABI_DIR/libVkLayer_khronos_validation.so"
    echo "    [OK] Staged Android Khronos VVL layer: $VVL_SO"

    if [[ "$DEBUG_HWASAN" == "1" ]]; then
        HWASAN_RT="$(find "$NDK_HOME/toolchains/llvm/prebuilt/$NDK_HOST_TAG/lib" -name 'libclang_rt.hwasan-aarch64-android.so' 2>/dev/null | head -n 1 || true)"
        if [[ -z "$HWASAN_RT" || ! -f "$HWASAN_RT" ]]; then
            echo "[ERR] debug-repro requires libclang_rt.hwasan-aarch64-android.so in NDK $NDK_HOME" >&2
            exit 1
        fi
        cp -f "$HWASAN_RT" "$ABI_DIR/libclang_rt.hwasan-aarch64-android.so"
        cat <<'WRAP' > "$ABI_DIR/wrap.sh"
#!/system/bin/sh
HERE="$(cd "$(dirname "$0")" && pwd)"
export LD_HWASAN=1
export HWASAN_OPTIONS="halt_on_error=0:log_path=/data/data/com.dw8recomp/files/diagnostics/hwasan.log"
export LD_PRELOAD="${HERE}/libclang_rt.hwasan-aarch64-android.so"
exec "$@"
WRAP
        chmod 0755 "$ABI_DIR/wrap.sh"
    fi
fi

if [[ "$BUNDLE_PREWARM" == "1" ]]; then
    cp -f "$PREWARM_SPV" "$ASSETS_PREWARM_DIR/shaders_v1.dw8spv"
    if [[ -f "$PREWARM_DIR/pipeline_cache_0x8034A01F.cache" ]]; then
        cp -f "$PREWARM_DIR/pipeline_cache_0x8034A01F.cache" "$ASSETS_PREWARM_DIR/"
    fi
    if [[ -f "$PREWARM_DIR/pso_manifest_0x8034A01F.dw8vk" ]]; then
        cp -f "$PREWARM_DIR/pso_manifest_0x8034A01F.dw8vk" "$ASSETS_PREWARM_DIR/"
    fi
fi

if [[ "$BUILD_TYPE" == "release" && -x "$STRIP_BIN" ]]; then
    echo "    Stripping unneeded symbols from arm64-v8a .so libs..."
    "$STRIP_BIN" --strip-unneeded "$ABI_DIR"/*.so
fi

# Gate 6: Identical NT_GNU_BUILD_ID between archived BOLT unstripped and stripped staged .so
BUILD_ID_STAGED="$(get_gnu_build_id "$ABI_DIR/libdw8recomp.so")"
if [[ "$BUILD_ID_STAGED" != "$BUILD_ID_BOLT" ]]; then
    echo "[ERR] Gate 6 FAIL: staged NT_GNU_BUILD_ID ($BUILD_ID_STAGED) != bolt ($BUILD_ID_BOLT)!" >&2
    exit 1
fi
echo "[gate 6/9] NT_GNU_BUILD_ID match (bolt == staged): $BUILD_ID_STAGED (prebolt=$BUILD_ID_PREBOLT)"

if [[ "$BUILD_TYPE" == "release" && "$ENABLE_BOLT" == "1" ]]; then
    mkdir -p "$BUILD_ROOT/release_staged"
    cp -f "$ABI_DIR/libdw8recomp.so" "$BUILD_ROOT/release_staged/libdw8recomp.so"
    echo "    [OK] Preserved stripped release .so -> $BUILD_ROOT/release_staged/libdw8recomp.so"
fi

ANDROID_NDK_HOME="$NDK_HOME" DW8_REQUIRE_NDK_28=1 bash "$SCRIPT_DIR/check_arm64_isa.sh" "$ABI_DIR"/*.so
echo "[gate 2/9] check_arm64_isa.sh (SVE=0 MOPS=0 CSSC=0): PASS"
NEEDED_STAGED="$("$READELF_BIN" -d "$ABI_DIR/libdw8recomp.so" | grep NEEDED || true)"
if ! grep -q "libvulkan.so" <<<"$NEEDED_STAGED"; then
    echo "[ERR] Staged libdw8recomp.so missing libvulkan.so!"
    exit 1
fi

python3 - "$APK_WORK/base.apk" "$APK_WORK/dex" "$ABI_DIR" "$ASSETS_PREWARM_DIR" "$APK_WORK/unaligned.apk" <<'PY'
import sys, zipfile
from pathlib import Path

base_apk    = Path(sys.argv[1])
dex_dir     = Path(sys.argv[2])
abi_dir     = Path(sys.argv[3])
prewarm_dir = Path(sys.argv[4])
out_apk     = Path(sys.argv[5])

with zipfile.ZipFile(base_apk, "r") as zin, \
     zipfile.ZipFile(out_apk, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zout:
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

    wrap_sh = abi_dir / "wrap.sh"
    if wrap_sh.is_file():
        zi = zipfile.ZipInfo("lib/arm64-v8a/wrap.sh")
        zi.compress_type = zipfile.ZIP_STORED
        zi.create_system = 3  # Unix
        zi.external_attr = 0o100755 << 16
        zout.writestr(zi, wrap_sh.read_bytes())

    for asset in sorted(prewarm_dir.iterdir()):
        if asset.is_file():
            # Store prewarm caches uncompressed for zero-copy mmap/read
            zout.write(asset, f"assets/prewarm/{asset.name}", compress_type=zipfile.ZIP_STORED)
PY

"$ZIPALIGN" -f -p 4 "$APK_WORK/unaligned.apk" "$APK_WORK/aligned.apk"

"$APKSIGNER" sign \
    --ks "$KEYSTORE" \
    --ks-key-alias "$KEY_ALIAS" \
    --ks-pass "pass:$KEYSTORE_PASS" \
    --key-pass "pass:$KEY_PASS" \
    --v1-signing-enabled true \
    --v2-signing-enabled true \
    --v3-signing-enabled true \
    --out "$OUT_APK" \
    "$APK_WORK/aligned.apk"

# ---------------------------------------------------------------------------
# 8. Verify APK contents, zero commercial game assets, and certificate anchor
# ---------------------------------------------------------------------------
echo ""
echo "[8/8] Verifying $OUT_APK..."
REQUIRED_ENTRIES=(
    "AndroidManifest.xml"
    "classes.dex"
    "lib/arm64-v8a/libdw8recomp.so"
    "lib/arm64-v8a/libSDL2.so"
    "lib/arm64-v8a/libc++_shared.so"
)
if [[ "$BUNDLE_PREWARM" == "1" ]]; then
    REQUIRED_ENTRIES+=("assets/prewarm/shaders_v1.dw8spv")
fi
if [[ "$BUILD_TYPE" == "debug-repro" ]]; then
    REQUIRED_ENTRIES+=(
        "lib/arm64-v8a/libVkLayer_khronos_validation.so"
    )
    if [[ "$DEBUG_HWASAN" == "1" ]]; then
        REQUIRED_ENTRIES+=(
            "lib/arm64-v8a/libclang_rt.hwasan-aarch64-android.so"
            "lib/arm64-v8a/wrap.sh"
        )
    fi
fi

APK_LIST="$(unzip -l "$OUT_APK")"
for entry in "${REQUIRED_ENTRIES[@]}"; do
    if ! (set +o pipefail; printf '%s\n' "$APK_LIST" | grep -q "[[:space:]]${entry}$"); then
        echo "[ERR] Missing expected APK entry: $entry"
        exit 1
    fi
done
if [[ "$BUILD_TYPE" == "release" ]]; then
    if (set +o pipefail; printf '%s\n' "$APK_LIST" | grep -qiE "libVkLayer_khronos_validation|hwasan|wrap\.sh"); then
        echo "[ERR] Forbidden debug/VVL/HWASan entry found in release APK!"
        exit 1
    fi
fi
if (set +o pipefail; printf '%s\n' "$APK_LIST" | grep -qiE "turnip|libdxvk_d3d9|libhook_impl|adrenotools|Launch\.exe|LINKDATA|\.dpk|\.bin$"); then
    echo "[ERR] Forbidden RP6/Turnip/DXVK or commercial game asset found in APK!"
    exit 1
fi

VERIFY_OUT="$("$APKSIGNER" verify --verbose --print-certs "$OUT_APK")"
printf '%s\n' "$VERIFY_OUT"
ACTUAL_CERT_SHA256="$(printf '%s\n' "$VERIFY_OUT" | python3 -c '
import re, sys
txt = sys.stdin.read()
m = re.search(r"Signer #1 certificate SHA-256 digest:\s*([0-9A-Fa-f:]+)", txt)
if not m:
    sys.exit(1)
print(m.group(1).replace(":", "").strip().lower())
' || true)"
if [[ "$ACTUAL_CERT_SHA256" != "$EXPECTED_CERT_SHA256" ]]; then
    echo "[ERR] Signer #1 SHA-256 mismatch! expected=$EXPECTED_CERT_SHA256 actual=${ACTUAL_CERT_SHA256:-<missing>}" >&2
    rm -f "$OUT_APK"
    exit 1
fi
echo "[gate 8/9] Signer #1 SHA-256 matches anchor: $ACTUAL_CERT_SHA256"
if [[ "$BUILD_TYPE" == "debug-repro" ]]; then
    if [[ "$DEBUG_HWASAN" == "1" ]]; then
        WRAP_MODE="$(python3 - "$OUT_APK" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "r") as z:
    zi = z.getinfo("lib/arm64-v8a/wrap.sh")
    print(oct((zi.external_attr >> 16) & 0o777))
PY
)"
        if [[ "$WRAP_MODE" != "0o755" ]]; then
            echo "[ERR] Gate 9 FAIL: wrap.sh mode expected 0o755, got $WRAP_MODE" >&2
            exit 1
        fi
        echo "[gate 9/9] debug-repro packaging integrity (VVL + HWASan + debuggable + wrap.sh 0755): PASS"
    else
        echo "[gate 9/9] debug-repro packaging integrity (VVL + debuggable, HWASan=0): PASS"
    fi
fi
echo "BUILD_ID=$BUILD_ID_STAGED"
echo "BOLT_MATCH_RATE=$BOLT_MATCH_RATE"
ls -lh "$OUT_APK"
