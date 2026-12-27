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
# Full pipeline:
#   1) Build & run ARM64 PGO harness (dw8_pgo_harness_arm64) under qemu-aarch64
#      (DW8_Y700_SIM=1) -> .profraw -> NDK llvm-profdata merge -> build/pgo/dw8_y700_sim.profdata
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
        -h|--help)
            echo "Usage: $0 [--variant release|debug-repro]"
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

# [HOOK FOR glue-integrator / Wave 2 - AUDIT #20]
# Do NOT enable this fatal Hor+ grep gate until MainActivity.kt:111 and :1930
# are updated to "16:10 视口（待 Vert+）":
#   if grep -rn "Hor+" "$REPO_ROOT/android/app/src/main/java/"; then
#       echo "[ERR] stale Hor+ UI text found" >&2
#       exit 1
#   fi

SDK_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME}" ]]; then
    NDK_HOME="${ANDROID_NDK_HOME}"
elif [[ -d "${SDK_HOME}/ndk/28.2.13676358" ]]; then
    NDK_HOME="${SDK_HOME}/ndk/28.2.13676358"
else
    NDK_HOME="/opt/android-ndk/current"
fi
GRADLE_HOME="${GRADLE_HOME:-$HOME/gradle-8.7}"

if [[ -d /usr/lib/jvm/java-21-openjdk-amd64 ]]; then
    export JAVA_HOME="${JAVA_HOME_21:-/usr/lib/jvm/java-21-openjdk-amd64}"
fi
export ANDROID_HOME="$SDK_HOME"
export ANDROID_SDK_ROOT="$SDK_HOME"
export PATH="$JAVA_HOME/bin:$SDK_HOME/build-tools/36.0.0:$PATH"

BUILD_TOOLS="$SDK_HOME/build-tools/36.0.0"
ANDROID_JAR="$SDK_HOME/platforms/android-36/android.jar"
AAPT2="$BUILD_TOOLS/aapt2"
D8="$BUILD_TOOLS/d8"
ZIPALIGN="$BUILD_TOOLS/zipalign"
APKSIGNER="$BUILD_TOOLS/apksigner"

NDK_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin"
CLANG_C="$NDK_BIN/aarch64-linux-android29-clang"
CLANG_CXX="$NDK_BIN/aarch64-linux-android29-clang++"
AR_BIN="$NDK_BIN/llvm-ar"
PROFDATA_BIN="$NDK_BIN/llvm-profdata"
NM_BIN="$NDK_BIN/llvm-nm"
OBJDUMP_BIN="$NDK_BIN/llvm-objdump"
READELF_BIN="$NDK_BIN/llvm-readelf"
STRIP_BIN="$NDK_BIN/llvm-strip"
BOLT_BIN="$NDK_BIN/llvm-bolt"
QEMU_AARCH64="${QEMU_AARCH64:-/usr/bin/qemu-aarch64}"

KOTLIN_COMPILER_JAR="$(ls "$GRADLE_HOME"/lib/kotlin-compiler-embeddable-*.jar 2>/dev/null | head -n 1 || true)"
KOTLIN_STDLIB_JAR="$(ls "$GRADLE_HOME"/lib/kotlin-stdlib-*.jar 2>/dev/null | grep -v -E 'jdk7|jdk8' | head -n 1 || true)"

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

ENABLE_THINLTO="${DW8_ENABLE_THINLTO:-1}"
ENABLE_BOLT="${DW8_ENABLE_BOLT:-1}"
PGO_FRAMES="${DW8_PGO_FRAMES:-20}"
EXTRA_VARIANT_CFLAGS=""
EXTRA_VARIANT_LDFLAGS=""
if [[ "$BUILD_TYPE" == "release" ]]; then
    OUT_APK="$BUILD_ROOT/dw8-recomp-y700.apk"
    CMAKE_BUILD_TYPE="Release"
else
    OUT_APK="$BUILD_ROOT/dw8-recomp-y700-debug-repro.apk"
    CMAKE_BUILD_TYPE="RelWithDebInfo"
    ENABLE_BOLT=0
    EXTRA_VARIANT_CFLAGS="-fsanitize=hwaddress -fno-omit-frame-pointer -O1 -gdwarf-4 -gline-tables-only"
    EXTRA_VARIANT_LDFLAGS="-fsanitize=hwaddress"
fi
JOBS="${DW8_JOBS:-16}"
ISA_FLAGS="-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 -ffixed-x28 -DDW8_USE_FIXED_X28=1"

for req in "$AAPT2" "$D8" "$ZIPALIGN" "$APKSIGNER" "$ANDROID_JAR" "$CLANG_C" "$CLANG_CXX" "$PROFDATA_BIN" "$NM_BIN" "$OBJDUMP_BIN" "$READELF_BIN" "$STRIP_BIN" "$BOLT_BIN" "$QEMU_AARCH64"; do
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

echo "=== dw8-recomp Android ARM64 Y700 APK Build (Stage-2 ThinLTO + PGO + BOLT) ==="
echo "Variant:      $BUILD_TYPE"
echo "JAVA_HOME:    $JAVA_HOME"
echo "ANDROID_HOME: $SDK_HOME"
echo "NDK_HOME:     $NDK_HOME"
echo "Kotlin JAR:   $(basename "$KOTLIN_COMPILER_JAR")"
echo "Game Dir:     $GAME_DIR"
echo "Keystore:     $KEYSTORE (alias=$KEY_ALIAS)"
echo "ThinLTO/BOLT: ThinLTO=$ENABLE_THINLTO  BOLT=$ENABLE_BOLT"
echo ""

# D-01 Option B asset preflight check
ASSET_CHECKER="$REPO_ROOT/tools/sim/check_dw8_assets.py"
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
if [[ ! -f "$BUILD_ROOT/faudio/libFAudio.a" ]]; then
    "$SCRIPT_DIR/build_faudio_arm64.sh"
fi
if [[ ! -f "$BUILD_ROOT/ffmpeg/lib/libavcodec.a" ]]; then
    "$SCRIPT_DIR/build_ffmpeg_arm64.sh"
fi

# ---------------------------------------------------------------------------
# 2. Stage 1 PGO collection via dw8_pgo_harness_arm64 under qemu-aarch64
# ---------------------------------------------------------------------------
PROFDATA_PATH="${DW8_PGO_PROFDATA:-$PGO_DIR/dw8_y700_sim.profdata}"
mkdir -p "$PGO_DIR" "$PGO_RAW_DIR"

if [[ "${DW8_SKIP_PGO_COLLECT:-0}" == "1" && -s "$PROFDATA_PATH" ]]; then
    echo "[1/8] Reusing existing PGO profdata: $PROFDATA_PATH"
elif [[ -n "${DW8_PGO_PROFDATA:-}" && -s "$DW8_PGO_PROFDATA" ]]; then
    echo "[1/8] Using provided hardware/custom PGO profdata: $PROFDATA_PATH"
else
    echo "[1/8] Stage-1 PGO: building & running dw8_pgo_harness_arm64 under qemu-aarch64 (${PGO_FRAMES} frames)..."
    rm -f "$PGO_RAW_DIR"/*.profraw "$PGO_DIR/dw8_y700_sim.profdata"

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
        -DDW8_M2_MEMORY_GOV=1
        -DDW8_M2_STREAM_POOL_MIB=640
        -DDW8_M2_ORYON_PERF_MASK=0x1E
        -DDW8_ENABLE_VK_ADRENO=1
        -DDW8_ENABLE_KTGL_HOOK=1
        -DDW8_HAVE_Y700_SCHED=1
        -DDW8_HAVE_Y700_TELEMETRY=1
    )
    PGO_INCS=(
        "-I$REPO_ROOT/runtime/core"
        "-I$REPO_ROOT/runtime/hooks"
        "-I$REPO_ROOT/runtime/sim"
        "-I$REPO_ROOT/runtime/win32"
        "-I$REPO_ROOT/runtime/d3d9_bridge"
        "-I$REPO_ROOT/runtime/d3d9_bridge/sal_compat"
        "-I$REPO_ROOT/third_party/DirectXMath/Inc"
        "-I$REPO_ROOT/runtime/audio"
        "-I$REPO_ROOT/runtime/input"
        "-I$REPO_ROOT/runtime/ktgl_hook"
        "-I$REPO_ROOT/runtime/vk_adreno"
        "-I$REPO_ROOT/tools/shader_lift"
        "-I$REPO_ROOT/runtime/sched"
    )
    PGO_LTO=""
    if [[ "$ENABLE_THINLTO" == "1" || "$ENABLE_THINLTO" == "ON" ]]; then
        PGO_LTO="-flto=thin"
    fi

    PGO_C_SRCS=(
        "runtime/core/mem.c"
        "runtime/core/dispatch.c"
        "runtime/core/pe_loader.c"
        "runtime/hooks/dw8_hooks.c"
        "runtime/sim/y700_sim.c"
        "runtime/win32/seh_unwinder.c"
        "runtime/win32/kernel32_shim.c"
        "runtime/win32/archive_vfs.c"
        "runtime/win32/user32_gdi32_shim.c"
        "runtime/win32/misc_win32_shim.c"
        "runtime/win32/steam_api_shim.c"
        "runtime/vcomp/vcomp_shim.c"
        "runtime/d3d9_bridge/d3d9_ctab.c"
        "runtime/d3d9_bridge/d3d9_shim.c"
        "runtime/d3d9_bridge/y700_glyphs.c"
        "runtime/audio/xaudio2_shim.c"
        "runtime/video/dshow_shim.c"
        "runtime/input/dinput8_shim.c"
        "runtime/sched/dw8_sched.c"
        "runtime/sched/dw8_telemetry.c"
        "host_pc/dw8_pgo_harness.c"
    )
    PGO_CXX_SRCS=(
        "runtime/d3d9_bridge/d3dx9_math.cpp"
        "runtime/d3d9_bridge/d3dx9_c_bridge.cpp"
        "runtime/ktgl_hook/ktgl_hook.cpp"
        "runtime/vk_adreno/vk_adreno_core.cpp"
        "runtime/vk_adreno/vk_adreno_ops.cpp"
        "tools/shader_lift/sm3_ir.cpp"
        "tools/shader_lift/sm3_spv_emit.cpp"
    )

    PGO_OBJS=()
    for src in "${PGO_C_SRCS[@]}"; do
        obj="$PGO_RT_OBJ_DIR/$(basename "$src").o"
        "$CLANG_C" -O3 -std=c11 $ISA_FLAGS -ffunction-sections -fdata-sections \
            $PGO_LTO "$PGO_GEN_FLAG" "${PGO_COMMON_DEFS[@]}" "${PGO_INCS[@]}" \
            -Wno-unused-parameter -Wno-unused-function \
            -c "$REPO_ROOT/$src" -o "$obj"
        PGO_OBJS+=("$obj")
    done
    for src in "${PGO_CXX_SRCS[@]}"; do
        obj="$PGO_RT_OBJ_DIR/$(basename "$src").o"
        "$CLANG_CXX" -O3 -std=c++20 $ISA_FLAGS -ffunction-sections -fdata-sections \
            $PGO_LTO "$PGO_GEN_FLAG" "${PGO_COMMON_DEFS[@]}" "${PGO_INCS[@]}" \
            -Wno-unused-parameter -Wno-missing-field-initializers -Wno-unused-function \
            -c "$REPO_ROOT/$src" -o "$obj"
        PGO_OBJS+=("$obj")
    done

    PGO_RT_LIB="$BUILD_ROOT/libdw8_runtime_pgo_arm64.a"
    rm -f "$PGO_RT_LIB"
    "$AR_BIN" rcs "$PGO_RT_LIB" "${PGO_OBJS[@]}"

    PGO_HARNESS_BIN="$BUILD_ROOT/dw8_pgo_harness_arm64"
    "$CLANG_CXX" -static $ISA_FLAGS $PGO_LTO "$PGO_GEN_FLAG" \
        -Wl,--gc-sections \
        -Wl,--start-group "$BUILD_ROOT/libdw8_lifted_arm64_pgo.a" "$PGO_RT_LIB" -Wl,--end-group \
        -static-libstdc++ -lz -lm -ldl \
        -o "$PGO_HARNESS_BIN"

    ANDROID_NDK_HOME="$NDK_HOME" DW8_REQUIRE_NDK_28=1 \
        bash "$SCRIPT_DIR/check_arm64_isa.sh" "$PGO_HARNESS_BIN"

    echo "    Executing dw8_pgo_harness_arm64 under $QEMU_AARCH64 (DW8_Y700_SIM=1)..."
    LLVM_PROFILE_FILE="$PGO_RAW_DIR/dw8_%p.profraw" \
    DW8_Y700_SIM=1 \
    DW8_Y700_SIM_TOPO=oryon_2p6 \
    DW8_Y700_SIM_ALLOWLIST="$REPO_ROOT/tools/sim/y700_vk_allowlist.txt" \
    DW8_HEADLESS=1 \
    DW8_PGO_FRAMES="$PGO_FRAMES" \
        "$QEMU_AARCH64" "$PGO_HARNESS_BIN" --max-frames "$PGO_FRAMES" "$GAME_DIR"

    PROFRAW_LIST=("$PGO_RAW_DIR"/*.profraw)
    if [[ ! -e "${PROFRAW_LIST[0]}" ]]; then
        echo "[ERR] No .profraw files emitted by dw8_pgo_harness_arm64!"
        exit 1
    fi
    "$PROFDATA_BIN" merge -output="$PROFDATA_PATH" "$PGO_RAW_DIR"/*.profraw
    echo "    Merged PGO profile -> $PROFDATA_PATH ($(stat -c '%s' "$PROFDATA_PATH") bytes)"
fi

# ---------------------------------------------------------------------------
# 3. Stage 2: Build PGO-optimized libdw8_lifted_arm64.a + libdw8recomp.so
# ---------------------------------------------------------------------------
PGO_USE_FLAGS="-fprofile-use=$PROFDATA_PATH -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled"

echo "[2/8] Rebuilding libdw8_lifted_arm64.a with ThinLTO + -fprofile-use..."
DW8_PGO_CFLAGS="$PGO_USE_FLAGS" \
DW8_ENABLE_THINLTO="$ENABLE_THINLTO" \
DW8_JOBS="$JOBS" \
    bash "$SCRIPT_DIR/build_android_arm64.sh"

echo "[3/8] Building libdw8recomp.so (ThinLTO + -fprofile-use + -Wl,--emit-relocs)..."
# Reconfigure cleanly when PGO/emit-relocs flags change
rm -rf "$CMAKE_DIR"
cmake -G Ninja \
    -S "$REPO_ROOT/android/app/src/main/cpp" \
    -B "$CMAKE_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
    -DCMAKE_C_FLAGS="$PGO_USE_FLAGS $EXTRA_VARIANT_CFLAGS" \
    -DCMAKE_CXX_FLAGS="$PGO_USE_FLAGS $EXTRA_VARIANT_CFLAGS" \
    -DCMAKE_SHARED_LINKER_FLAGS="-Wl,--emit-relocs $PGO_USE_FLAGS $EXTRA_VARIANT_LDFLAGS" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_shared \
    -DDW8_LINK_RUNTIME=ON \
    -DDW8_LINK_LIFTED_ARCHIVE=ON \
    -DDW8_ENABLE_SDL2=ON \
    -DDW8_ENABLE_FAUDIO=ON \
    -DDW8_ENABLE_FFMPEG=ON \
    -DDW8_ENABLE_THINLTO="$ENABLE_THINLTO"

cmake --build "$CMAKE_DIR" -j "$JOBS"

cp -f "$CMAKE_DIR/libdw8recomp.so" "$CMAKE_DIR/libdw8recomp.so.prebolt"

# ---------------------------------------------------------------------------
# 4. BOLT optimization + strip + ISA gate + DT_NEEDED audit
# ---------------------------------------------------------------------------
if [[ "$ENABLE_BOLT" == "1" ]]; then
    echo "[4/8] Generating BOLT .fdata and running llvm-bolt on libdw8recomp.so..."
    if ! "$READELF_BIN" -S "$CMAKE_DIR/libdw8recomp.so.prebolt" | grep -q '\.rela\.text'; then
        echo "[ERR] .rela.text section missing in libdw8recomp.so.prebolt (-Wl,--emit-relocs required for BOLT)"
        exit 1
    fi

    FDATA_PATH="$PGO_DIR/dw8_recomp.fdata"
    python3 "$SCRIPT_DIR/gen_bolt_fdata_from_pgo.py" \
        --llvm-profdata "$PROFDATA_BIN" \
        --llvm-nm "$NM_BIN" \
        --llvm-objdump "$OBJDUMP_BIN" \
        --profdata "$PROFDATA_PATH" \
        --so "$CMAKE_DIR/libdw8recomp.so.prebolt" \
        --out "$FDATA_PATH"

    "$BOLT_BIN" "$CMAKE_DIR/libdw8recomp.so.prebolt" \
        -o "$CMAKE_DIR/libdw8recomp.so.bolt" \
        --data="$FDATA_PATH" \
        --lite \
        --reorder-blocks=ext-tsp \
        --reorder-functions=cdsort \
        --split-functions \
        --split-all-cold \
        --dyno-stats

    cp -f "$CMAKE_DIR/libdw8recomp.so.bolt" "$CMAKE_DIR/libdw8recomp.so"
    echo "    [OK] BOLT optimization applied -> $CMAKE_DIR/libdw8recomp.so"
else
    echo "[4/8] Skipping llvm-bolt (DW8_ENABLE_BOLT=$ENABLE_BOLT)"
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
# 5. Ensure prewarm SPIR-V cache (keyed to 0x8034A01F) exists
# ---------------------------------------------------------------------------
echo "[5/8] Verifying prewarm SPIR-V shader cache (0x8034A01F)..."
mkdir -p "$PREWARM_DIR"
PREWARM_SPV="$PREWARM_DIR/shaders_v1.dw8spv"
if [[ ! -s "$PREWARM_SPV" ]]; then
    if [[ ! -x "$REPO_ROOT/build/host_pc/dw8_shader_lift_cli" ]]; then
        bash "$REPO_ROOT/host_pc/build_host.sh"
    fi
    EXTRACTED_SHADERS="$REPO_ROOT/build/extracted_shaders"
    if [[ ! -d "$EXTRACTED_SHADERS" ]] || ! compgen -G "$EXTRACTED_SHADERS/*.vs3" >/dev/null; then
        /opt/dw8-venv/bin/python "$REPO_ROOT/tools/shader_lift/extract_dw8_shaders.py" \
            "$GAME_DIR" "$EXTRACTED_SHADERS"
    fi
    "$REPO_ROOT/build/host_pc/dw8_shader_lift_cli" \
        --verify-dir "$EXTRACTED_SHADERS" \
        --spirv-val \
        --emit-cache "$PREWARM_SPV"
fi

python3 - "$PREWARM_SPV" <<'PY'
import struct, sys
from pathlib import Path
p = Path(sys.argv[1])
hdr = struct.unpack("<4I", p.read_bytes()[:16])
assert hdr[0] == 0x56505338, f"Bad dw8spv magic: {hex(hdr[0])}"
assert hdr[2] == 0x8034A01F, f"Expected driver 0x8034A01F, got {hex(hdr[2])}"
print(f"    [OK] {p.name}: magic=8SPV ver={hdr[1]} driver=0x{hdr[2]:08X} entries={hdr[3]} ({p.stat().st_size} B)")
PY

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
        text = text.replace('<application ', '<application android:debuggable="true" ', 1)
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

LIBCPP_SHARED="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"
ABI_DIR="$APK_WORK/stage/lib/arm64-v8a"
ASSETS_PREWARM_DIR="$APK_WORK/stage/assets/prewarm"

cp -f "$CMAKE_DIR/libdw8recomp.so"       "$ABI_DIR/"
cp -f "$BUILD_ROOT/sdl2/lib/libSDL2.so" "$ABI_DIR/"
cp -f "$LIBCPP_SHARED"                   "$ABI_DIR/"

if [[ "$BUILD_TYPE" == "debug-repro" ]]; then
    HWASAN_RT="$(find "$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/lib" -name 'libclang_rt.hwasan-aarch64-android.so' 2>/dev/null | head -n 1 || true)"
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

cp -f "$PREWARM_SPV" "$ASSETS_PREWARM_DIR/shaders_v1.dw8spv"
if [[ -f "$PREWARM_DIR/pipeline_cache_0x8034A01F.cache" ]]; then
    cp -f "$PREWARM_DIR/pipeline_cache_0x8034A01F.cache" "$ASSETS_PREWARM_DIR/"
fi
if [[ -f "$PREWARM_DIR/pso_manifest_0x8034A01F.dw8vk" ]]; then
    cp -f "$PREWARM_DIR/pso_manifest_0x8034A01F.dw8vk" "$ASSETS_PREWARM_DIR/"
fi

if [[ "$BUILD_TYPE" == "release" && -x "$STRIP_BIN" ]]; then
    echo "    Stripping unneeded symbols from arm64-v8a .so libs..."
    "$STRIP_BIN" --strip-unneeded "$ABI_DIR"/*.so
fi

ANDROID_NDK_HOME="$NDK_HOME" DW8_REQUIRE_NDK_28=1 bash "$SCRIPT_DIR/check_arm64_isa.sh" "$ABI_DIR"/*.so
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
    "assets/prewarm/shaders_v1.dw8spv"
)
if [[ "$BUILD_TYPE" == "debug-repro" ]]; then
    REQUIRED_ENTRIES+=(
        "lib/arm64-v8a/libclang_rt.hwasan-aarch64-android.so"
        "lib/arm64-v8a/wrap.sh"
    )
fi

APK_LIST="$(unzip -l "$OUT_APK")"
for entry in "${REQUIRED_ENTRIES[@]}"; do
    if ! printf '%s\n' "$APK_LIST" | grep -q "[[:space:]]${entry}$"; then
        echo "[ERR] Missing expected APK entry: $entry"
        exit 1
    fi
done
if printf '%s\n' "$APK_LIST" | grep -qiE "turnip|libdxvk_d3d9|libhook_impl|adrenotools|Launch\.exe|LINKDATA|\.dpk|\.bin$"; then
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
echo "    [OK] Signer #1 SHA-256 matches anchor: $ACTUAL_CERT_SHA256"
ls -lh "$OUT_APK"
