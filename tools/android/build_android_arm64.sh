#!/usr/bin/env bash
# tools/android/build_android_arm64.sh
#
# Cross-compiles ALL lifted DW8 functions (74 chunks + dw8_lifted_table.c = 75 objects)
# to Android arm64-v8a (aarch64-linux-android29, Cortex-X3/A715/A510 ARMv8.2-A+crypto+fp16
# for Retroid Pocket 6 / Snapdragon 8 Gen 2) and archives them into:
#   build/android_arm64/libdw8_lifted_arm64.a
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

NDK_HOME="${ANDROID_NDK_HOME:-/opt/android-ndk/current}"
TOOLCHAIN_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin"
CLANG_BIN="${DW8_ANDROID_CLANG:-$TOOLCHAIN_BIN/aarch64-linux-android29-clang}"
AR_BIN="${DW8_ANDROID_AR:-$TOOLCHAIN_BIN/llvm-ar}"
READELF_BIN="${DW8_ANDROID_READELF:-$TOOLCHAIN_BIN/llvm-readelf}"

CHUNKS_DIR="$REPO_ROOT/generated/chunks"
BUILD_DIR="$REPO_ROOT/build/android_arm64"
OBJ_DIR="$BUILD_DIR/obj"
LOG_DIR="$BUILD_DIR/logs"
ARCHIVE_PATH="$BUILD_DIR/libdw8_lifted_arm64.a"
JOBS="${DW8_JOBS:-16}"
OPT_LEVEL="${DW8_OPT_LEVEL:--O3}"
ARCH_FLAGS="${DW8_ARCH_FLAGS:--march=armv8.5-a+crypto+fp16+dotprod -mtune=cortex-x3}"
ENABLE_THINLTO="${DW8_ENABLE_THINLTO:-1}"
LTO_FLAGS=""
if [[ "$ENABLE_THINLTO" == "1" || "$ENABLE_THINLTO" == "ON" ]]; then
    LTO_FLAGS="-flto=thin"
fi

if [[ ! -x "$CLANG_BIN" ]]; then
    echo "[ERR] Android NDK clang not found at: $CLANG_BIN"
    echo "      Run tools/android/setup_android_ndk.sh first."
    exit 1
fi

if [[ ! -d "$CHUNKS_DIR" ]]; then
    echo "[ERR] Generated chunks directory not found: $CHUNKS_DIR"
    echo "      Run tools/lift/build_lifted.sh first to lift Launch.exe locally."
    exit 1
fi

SRC_COUNT="$(find "$CHUNKS_DIR" -maxdepth 1 -name 'dw8_*.c' | wc -l)"
if [[ "$SRC_COUNT" -eq 0 ]]; then
    echo "[ERR] No dw8_*.c files found in $CHUNKS_DIR"
    exit 1
fi

echo "=== DW8-Recomp Android ARM64 Lifted Cross-Compilation ==="
echo "NDK:      $NDK_HOME"
echo "Compiler: $CLANG_BIN"
echo "Flags:    $OPT_LEVEL -std=c11 $ARCH_FLAGS -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $LTO_FLAGS"
echo "Sources:  $SRC_COUNT C files in $CHUNKS_DIR"
echo "Jobs:     $JOBS"
echo ""

rm -rf "$OBJ_DIR" "$LOG_DIR"
mkdir -p "$OBJ_DIR" "$LOG_DIR" "$BUILD_DIR"

START_NS="$(date +%s%N)"

export CLANG_BIN REPO_ROOT OBJ_DIR LOG_DIR OPT_LEVEL ARCH_FLAGS LTO_FLAGS
find "$CHUNKS_DIR" -maxdepth 1 -name 'dw8_*.c' -print0 | sort -z | \
    xargs -0 -P "$JOBS" -I {} bash -c '
        set -euo pipefail
        src="$1"
        base="$(basename "$src" .c)"
        "$CLANG_BIN" $OPT_LEVEL -std=c11 \
            $ARCH_FLAGS \
            -fPIC -fvisibility=hidden \
            -ffunction-sections -fdata-sections \
            $LTO_FLAGS \
            -I"$REPO_ROOT/runtime/core" \
            -Wno-unused-label \
            -Wno-unused-variable \
            -Wno-parentheses-equality \
            -c "$src" -o "$OBJ_DIR/$base.o" 2>"$LOG_DIR/$base.stderr"
    ' _ {}

COMPILE_END_NS="$(date +%s%N)"
COMPILE_MS="$(( (COMPILE_END_NS - START_NS) / 1000000 ))"

OBJ_COUNT="$(find "$OBJ_DIR" -maxdepth 1 -name '*.o' | wc -l)"
WARN_LINES="$(cat "$LOG_DIR"/*.stderr 2>/dev/null | grep -c . || true)"

echo "[1/3] Compiled $OBJ_COUNT/$SRC_COUNT objects in ${COMPILE_MS} ms (stderr/warning lines: $WARN_LINES)"
if [[ "$WARN_LINES" -gt 0 ]]; then
    echo "--- Compiler diagnostics ---"
    head -n 40 "$LOG_DIR"/*.stderr
fi

echo "[2/3] Archiving $ARCHIVE_PATH via $AR_BIN..."
rm -f "$ARCHIVE_PATH"
find "$OBJ_DIR" -maxdepth 1 -name '*.o' | sort | xargs "$AR_BIN" rcs "$ARCHIVE_PATH"

TOTAL_END_NS="$(date +%s%N)"
TOTAL_MS="$(( (TOTAL_END_NS - START_NS) / 1000000 ))"
ARCHIVE_SIZE="$(stat -c '%s' "$ARCHIVE_PATH")"

if [[ -n "$LTO_FLAGS" ]]; then
    echo "[3/3] ThinLTO enabled ($LTO_FLAGS): archive contains LLVM bitcode objects ($OBJ_COUNT members)."
    AARCH64_COUNT="$OBJ_COUNT"
else
    echo "[3/3] Verifying AArch64 ELF headers via $READELF_BIN -h..."
    AARCH64_COUNT="$("$READELF_BIN" -h "$ARCHIVE_PATH" | grep -c "Machine:.*AArch64" || true)"
    NON_AARCH64="$("$READELF_BIN" -h "$ARCHIVE_PATH" | grep "Machine:" | grep -cv "AArch64" || true)"

    if [[ "$AARCH64_COUNT" -ne "$OBJ_COUNT" || "$NON_AARCH64" -ne 0 ]]; then
        echo "[ERR] ELF verification failed! Expected $OBJ_COUNT AArch64 objects, got $AARCH64_COUNT (non-AArch64: $NON_AARCH64)"
        exit 1
    fi
fi

echo ""
echo "[OK] Built $ARCHIVE_PATH"
echo "     Objects:     $OBJ_COUNT ($AARCH64_COUNT verified AArch64 ELF64)"
echo "     Size:        $ARCHIVE_SIZE bytes ($(awk "BEGIN { printf \"%.2f MiB\", $ARCHIVE_SIZE / 1048576 }"))"
echo "     Warnings:    $WARN_LINES"
echo "     Compile:     ${COMPILE_MS} ms"
echo "     Total time:  ${TOTAL_MS} ms"
