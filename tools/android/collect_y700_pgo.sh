#!/usr/bin/env bash
# tools/android/collect_y700_pgo.sh
#
# Real-device LLVM PGO trace re-collection & APK re-optimization for
# Lenovo Legion Y700 Gen 5 (TB323FU, SM8850P Oryon 2+6, Adreno 840).
#
# Workflow:
#   1) Build an instrumented APK with -flto=thin -fprofile-generate=<device_dir>/dw8_%p.profraw
#   2) Install and run on Y700 via adb while capturing real battle/menu traces
#   3) Pull .profraw -> merge with NDK 28 llvm-profdata -> build/pgo/dw8_y700_hw.profdata
#   4) Re-optimize release APK via build_apk.sh (ThinLTO + -fprofile-use + llvm-bolt)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

DURATION_SEC=90
DEVICE_PGO_DIR="/data/local/tmp/dw8_pgo"
DEVICE_GAME_DIR="/sdcard/DW8"
OUT_PROFDATA="$REPO_ROOT/build/pgo/dw8_y700_hw.profdata"
SKIP_REPACK=0
DRY_RUN=0
ADB_BIN="${ADB_BIN:-adb}"

usage() {
    cat <<EOF
Usage: $0 [options]
  --duration <sec>      Gameplay capture duration on Y700 (default: 90)
  --device-dir <path>   On-device .profraw directory (default: /data/local/tmp/dw8_pgo)
  --game-dir <path>     On-device external DW8 directory (default: /sdcard/DW8)
  --out <path>          Merged profdata output (default: build/pgo/dw8_y700_hw.profdata)
  --skip-repack         Only collect and merge profdata; skip release APK rebuild
  --dry-run             Validate toolchain & print planned commands without adb device
  -h, --help            Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --duration)    DURATION_SEC="$2"; shift 2 ;;
        --device-dir)  DEVICE_PGO_DIR="$2"; shift 2 ;;
        --game-dir)    DEVICE_GAME_DIR="$2"; shift 2 ;;
        --out)         OUT_PROFDATA="$2"; shift 2 ;;
        --skip-repack) SKIP_REPACK=1; shift ;;
        --dry-run)     DRY_RUN=1; shift ;;
        -h|--help)     usage; exit 0 ;;
        *)             echo "[ERR] Unknown option: $1" >&2; usage; exit 2 ;;
    esac
done

SDK_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME}" ]]; then
    NDK_HOME="${ANDROID_NDK_HOME}"
elif [[ -d "${SDK_HOME}/ndk/28.2.13676358" ]]; then
    NDK_HOME="${SDK_HOME}/ndk/28.2.13676358"
else
    NDK_HOME="/opt/android-ndk/current"
fi

NDK_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin"
PROFDATA_BIN="$NDK_BIN/llvm-profdata"
if [[ ! -x "$PROFDATA_BIN" ]]; then
    echo "[ERR] NDK llvm-profdata not found at: $PROFDATA_BIN" >&2
    exit 1
fi

BUILD_ROOT="$REPO_ROOT/build/android_arm64"
HW_RAW_DIR="$REPO_ROOT/build/pgo/device_raw"
PGO_GEN_FLAG="-fprofile-generate=${DEVICE_PGO_DIR}/dw8_%p.profraw"

echo "=== DW8-Recomp Y700 Hardware PGO Collection ==="
echo "NDK:            $NDK_HOME"
echo "Device PGO dir: $DEVICE_PGO_DIR"
echo "Duration:       ${DURATION_SEC}s"
echo "Out profdata:   $OUT_PROFDATA"

if [[ "$DRY_RUN" == "1" ]]; then
    echo "[DRY-RUN] Verified NDK 28 llvm-profdata ($PROFDATA_BIN) and PGO instrumentation flags:"
    echo "  1. Build libdw8_lifted_arm64_hw_pgo.a + libdw8recomp.so with $PGO_GEN_FLAG -flto=thin"
    echo "  2. adb install -r -g dw8-recomp-y700-pgo.apk && launch com.dw8recomp/.MainActivity"
    echo "  3. Pull ${DEVICE_PGO_DIR}/*.profraw -> $HW_RAW_DIR -> llvm-profdata merge -> $OUT_PROFDATA"
    echo "  4. Re-run DW8_PGO_PROFDATA=$OUT_PROFDATA bash tools/android/build_apk.sh"
    exit 0
fi

if ! command -v "$ADB_BIN" >/dev/null 2>&1; then
    echo "[ERR] adb not found in PATH" >&2
    exit 1
fi

DEVICE_SERIAL="$("$ADB_BIN" get-serialno 2>/dev/null || true)"
if [[ -z "$DEVICE_SERIAL" || "$DEVICE_SERIAL" == "unknown" ]]; then
    echo "[ERR] No connected Android device via adb." >&2
    exit 1
fi
MODEL="$("$ADB_BIN" shell getprop ro.product.model | tr -d '\r')"
ABI="$("$ADB_BIN" shell getprop ro.product.cpu.abi | tr -d '\r')"
echo "Connected device: serial=$DEVICE_SERIAL model=$MODEL abi=$ABI"
if [[ "$ABI" != "arm64-v8a" ]]; then
    echo "[ERR] Expected arm64-v8a device, got $ABI" >&2
    exit 1
fi

# 1. Build PGO-instrumented lifted archive + libdw8recomp.so (debuggable, non-BOLT)
echo "[1/5] Building PGO-instrumented ARM64 APK..."
DW8_ANDROID_OBJ_DIR="$BUILD_ROOT/obj_hw_pgo" \
DW8_ANDROID_ARCHIVE_OUT="$BUILD_ROOT/libdw8_lifted_arm64_hw_pgo.a" \
DW8_PGO_CFLAGS="$PGO_GEN_FLAG" \
DW8_ENABLE_THINLTO=1 \
    bash "$SCRIPT_DIR/build_android_arm64.sh"

HW_CMAKE_DIR="$BUILD_ROOT/cmake_arm64_hw_pgo"
rm -rf "$HW_CMAKE_DIR"
cmake -G Ninja \
    -S "$REPO_ROOT/android/app/src/main/cpp" \
    -B "$HW_CMAKE_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_C_FLAGS="$PGO_GEN_FLAG" \
    -DCMAKE_CXX_FLAGS="$PGO_GEN_FLAG" \
    -DCMAKE_SHARED_LINKER_FLAGS="$PGO_GEN_FLAG" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_shared \
    -DDW8_LIFTED_ARCHIVE="$BUILD_ROOT/libdw8_lifted_arm64_hw_pgo.a" \
    -DDW8_LINK_RUNTIME=ON \
    -DDW8_LINK_LIFTED_ARCHIVE=ON \
    -DDW8_ENABLE_SDL2=ON \
    -DDW8_ENABLE_FAUDIO=ON \
    -DDW8_ENABLE_FFMPEG=ON \
    -DDW8_ENABLE_THINLTO=ON

cmake --build "$HW_CMAKE_DIR" -j "${DW8_JOBS:-16}"

# Repackage a clean instrumented APK without overwriting release build
PGO_APK="$BUILD_ROOT/dw8-recomp-y700-pgo-inst.apk"
mkdir -p "$BUILD_ROOT/logs"
if [[ -s "$REPO_ROOT/build/pgo/dw8_pgo.profdata" ]]; then
    DW8_ENABLE_BOLT=0 DW8_ENABLE_PGO=1 DW8_SKIP_PGO_COLLECT=1 DW8_PGO_PROFDATA="$REPO_ROOT/build/pgo/dw8_pgo.profdata" \
        bash "$SCRIPT_DIR/build_apk.sh" 2>&1 | tee "$BUILD_ROOT/logs/collect_y700_pgo_base.log"
else
    DW8_ENABLE_BOLT=0 \
        bash "$SCRIPT_DIR/build_apk.sh" 2>&1 | tee "$BUILD_ROOT/logs/collect_y700_pgo_base.log"
fi
if [[ ! -f "$BUILD_ROOT/dw8-recomp-y700.apk" ]]; then
    echo "ERROR: Baseline APK build failed to produce $BUILD_ROOT/dw8-recomp-y700.apk" >&2
    exit 1
fi

# Swap instrumented libdw8recomp.so into a re-signed instrumented APK
PGO_WORK="$BUILD_ROOT/apk_hw_pgo_work"
rm -rf "$PGO_WORK"
mkdir -p "$PGO_WORK/lib/arm64-v8a"
cp -f "$BUILD_ROOT/dw8-recomp-y700.apk" "$PGO_WORK/base.apk"
cp -f "$HW_CMAKE_DIR/libdw8recomp.so" "$PGO_WORK/lib/arm64-v8a/libdw8recomp.so"
(
    cd "$PGO_WORK"
    zip -q -u base.apk lib/arm64-v8a/libdw8recomp.so
)
"$SDK_HOME/build-tools/36.0.0/zipalign" -f -p 4 "$PGO_WORK/base.apk" "$PGO_WORK/aligned.apk"

# Mandatory permanent personal keystore (D-05 / P-04: zero fallback to temporary SDK keystore!)
EXPECTED_CERT_FILE="$SCRIPT_DIR/expected_signing_cert_sha256.txt"
KS_PROPS_FILE="$REPO_ROOT/android/keystore.properties"
read_ks_prop() {
    local key="$1"
    if [[ -f "$KS_PROPS_FILE" ]]; then
        grep -E "^${key}=" "$KS_PROPS_FILE" | tail -n 1 | cut -d'=' -f2- | tr -d '\r' || true
    fi
}
KEYSTORE="${DW8_KEYSTORE_PATH:-$(read_ks_prop storeFile)}"
if [[ -z "$KEYSTORE" ]]; then
    KEYSTORE="$HOME/.dw8_y700_personal.jks"
fi
KEY_ALIAS="${DW8_KEY_ALIAS:-$(read_ks_prop keyAlias)}"
if [[ -z "$KEY_ALIAS" ]]; then
    KEY_ALIAS="dw8_y700_personal"
fi
KEYSTORE_PASS="${DW8_KEYSTORE_PASS:-$(read_ks_prop storePassword)}"
PASS_FILE="${DW8_KEYSTORE_PASS_FILE:-$HOME/.dw8_y700_personal.pass}"
if [[ -z "$KEYSTORE_PASS" && -s "$PASS_FILE" ]]; then
    KEYSTORE_PASS="$(tr -d '\r\n' < "$PASS_FILE")"
fi
KEY_PASS="${DW8_KEY_PASS:-$(read_ks_prop keyPassword)}"
if [[ -z "$KEY_PASS" ]]; then
    KEY_PASS="$KEYSTORE_PASS"
fi
if [[ ! -f "$KEYSTORE" || ! -r "$KEYSTORE" ]]; then
    echo "[ERR] Permanent personal keystore missing or unreadable: $KEYSTORE (zero personal-key fallback)" >&2
    exit 1
fi
if [[ -z "$KEYSTORE_PASS" || -z "$KEY_PASS" ]]; then
    echo "[ERR] Keystore password missing (set DW8_KEYSTORE_PASS, DW8_KEYSTORE_PASS_FILE, or android/keystore.properties)" >&2
    exit 1
fi
if [[ ! -s "$EXPECTED_CERT_FILE" ]]; then
    echo "[ERR] Missing signing cert anchor file: $EXPECTED_CERT_FILE" >&2
    exit 1
fi
EXPECTED_CERT_SHA256="$(tr -d ':\r\n \t' < "$EXPECTED_CERT_FILE" | tr '[:upper:]' '[:lower:]')"
"$SDK_HOME/build-tools/36.0.0/apksigner" sign \
    --ks "$KEYSTORE" \
    --ks-key-alias "$KEY_ALIAS" \
    --ks-pass "pass:$KEYSTORE_PASS" \
    --key-pass "pass:$KEY_PASS" \
    --out "$PGO_APK" \
    "$PGO_WORK/aligned.apk"
ACTUAL_CERT_SHA256="$("$SDK_HOME/build-tools/36.0.0/apksigner" verify --print-certs "$PGO_APK" \
    | grep -E 'Signer #1 certificate SHA-256 digest:' | awk '{print $NF}' | tr -d ':\r\n \t' | tr '[:upper:]' '[:lower:]')"
if [[ "$ACTUAL_CERT_SHA256" != "$EXPECTED_CERT_SHA256" ]]; then
    echo "[ERR] Signed PGO APK cert SHA-256 ($ACTUAL_CERT_SHA256) != expected ($EXPECTED_CERT_SHA256)" >&2
    exit 1
fi

# 2. Deploy and collect trace on physical Y700
echo "[2/5] Installing instrumented APK and preparing $DEVICE_PGO_DIR..."
"$ADB_BIN" shell "mkdir -p '$DEVICE_PGO_DIR' && chmod 777 '$DEVICE_PGO_DIR' && rm -f '$DEVICE_PGO_DIR'/*.profraw"
"$ADB_BIN" install -r -g "$PGO_APK"
"$ADB_BIN" shell "appops set com.dw8recomp MANAGE_EXTERNAL_STORAGE allow || true"

echo "[3/5] Launching com.dw8recomp/.MainActivity (gameDir=$DEVICE_GAME_DIR) for ${DURATION_SEC}s..."
"$ADB_BIN" shell "am force-stop com.dw8recomp || true"
"$ADB_BIN" shell "am start -n com.dw8recomp/.MainActivity --es game_dir '$DEVICE_GAME_DIR' --ez autoLaunch true"
sleep "$DURATION_SEC"

# Send SIGTERM before force-stop so LLVM profile runtime atexit handler flushes .profraw
"$ADB_BIN" shell "PID=\$(pidof com.dw8recomp || true); if [ -n \"\$PID\" ]; then kill -TERM \$PID || true; fi"
sleep 3
"$ADB_BIN" shell "am force-stop com.dw8recomp || true"

# 3. Pull and merge hardware .profraw
echo "[4/5] Pulling hardware .profraw files -> $HW_RAW_DIR..."
rm -rf "$HW_RAW_DIR"
mkdir -p "$HW_RAW_DIR" "$(dirname "$OUT_PROFDATA")"
"$ADB_BIN" pull "$DEVICE_PGO_DIR/." "$HW_RAW_DIR/"

RAW_FILES=("$HW_RAW_DIR"/*.profraw)
if [[ ! -e "${RAW_FILES[0]}" ]]; then
    echo "[ERR] No .profraw files pulled from $DEVICE_PGO_DIR" >&2
    exit 1
fi
"$PROFDATA_BIN" merge -output="$OUT_PROFDATA" "$HW_RAW_DIR"/*.profraw
echo "    Merged hardware PGO profile -> $OUT_PROFDATA ($(stat -c '%s' "$OUT_PROFDATA") bytes)"

# 4. Re-optimize release APK with hardware PGO + BOLT
if [[ "$SKIP_REPACK" == "0" ]]; then
    echo "[5/5] Rebuilding optimized release APK with hardware PGO + llvm-bolt..."
    DW8_PGO_PROFDATA="$OUT_PROFDATA" bash "$SCRIPT_DIR/build_apk.sh"
else
    echo "[5/5] Skipping APK rebuild (--skip-repack set)"
fi

echo "[OK] Hardware PGO collection complete: $OUT_PROFDATA"
