#!/usr/bin/env bash
# tools/lift/build_lifted.sh
#
# Full DW8 .text static lift + parallel Clang compilation into build/lifted/libdw8_lifted.a
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

PYTHON_BIN="${DW8_PYTHON:-/opt/dw8-venv/bin/python}"
CLANG_BIN="${DW8_CLANG:-clang}"
PE_PATH="${DW8_PE_PATH:-/mnt/d/BaiduNetdiskDownload/wushuang7/DW8/Launch.exe}"
FUNCS_TXT="$REPO_ROOT/analysis/Launch_funcs.txt"
CHUNKS_DIR="$REPO_ROOT/generated/chunks"
BUILD_DIR="$REPO_ROOT/build/lifted"
OBJ_DIR="$BUILD_DIR/obj"
ARCHIVE_PATH="$BUILD_DIR/libdw8_lifted.a"
CHUNK_SIZE="${DW8_CHUNK_SIZE:-500}"
MAX_TU_BYTES="${DW8_MAX_TU_BYTES:-3000000}"
DEFAULT_JOBS="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 8)"
JOBS="${DW8_JOBS:-$DEFAULT_JOBS}"
OPT_LEVEL="${DW8_OPT_LEVEL:--O3}"
SKIP_RELIFT="${DW8_SKIP_RELIFT:-0}"
CLUSTER_CG="${DW8_CLUSTER_CG:-1}"

ARCH_FLAGS=""
HOST_ARCH="$(uname -m)"
if [[ "$(uname -s)" != "Darwin" && ( "${HOST_ARCH}" == "aarch64" || "${HOST_ARCH}" == "arm64" ) ]]; then
    ARCH_FLAGS="-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 -ffixed-x28 -DDW8_USE_FIXED_X28=1"
fi

if command -v llvm-ar >/dev/null 2>&1; then
    AR_BIN="llvm-ar"
else
    AR_BIN="ar"
fi

if [[ "$SKIP_RELIFT" == "1" ]]; then
    echo "[1/4] DW8_SKIP_RELIFT=1: reusing existing C chunks in $CHUNKS_DIR..."
else
    echo "[1/4] Lifting Launch.exe (.text) into chunked C sources..."
    LIFT_EXTRA=()
    if [[ "$CLUSTER_CG" == "1" ]]; then
        LIFT_EXTRA+=(--cluster-cg --max-tu-bytes "$MAX_TU_BYTES")
    else
        LIFT_EXTRA+=(--no-cluster-cg)
    fi
    "$PYTHON_BIN" "$SCRIPT_DIR/dw8_lift.py" \
        --pe "$PE_PATH" \
        --funcs "$FUNCS_TXT" \
        --out-dir "$CHUNKS_DIR" \
        --chunk-size "$CHUNK_SIZE" \
        "${LIFT_EXTRA[@]}"
fi

echo "[2/4] Verifying RECOMP_TODO count across generated/chunks/..."
TODO_COUNT="$((grep -c "RECOMP_TODO(" "$CHUNKS_DIR"/dw8_chunk_*.c || true) | awk -F: '{s+=$2} END{print s+0}')"
echo "      RECOMP_TODO total: $TODO_COUNT"
if [[ "$TODO_COUNT" -ne 0 ]]; then
    echo "[FAIL] Expected 0 RECOMP_TODOs, found $TODO_COUNT!" >&2
    exit 1
fi

echo "[3/4] Compiling chunks + table in parallel ($JOBS jobs) with $CLANG_BIN $OPT_LEVEL..."
rm -rf "$OBJ_DIR"
mkdir -p "$OBJ_DIR" "$BUILD_DIR"

COMPILE_START_NS="$(date +%s%N)"
export CLANG_BIN REPO_ROOT OBJ_DIR OPT_LEVEL ARCH_FLAGS
find "$CHUNKS_DIR" -maxdepth 1 -name 'dw8_*.c' -print0 | sort -z | \
    xargs -0 -P "$JOBS" -I {} bash -c '
        src="$1"
        base="$(basename "$src" .c)"
        "$CLANG_BIN" $OPT_LEVEL -std=c11 $ARCH_FLAGS \
            -ffunction-sections -fdata-sections \
            -I"$REPO_ROOT/runtime/core" \
            -Wno-unused-label \
            -Wno-unused-variable \
            -Wno-parentheses-equality \
            -c "$src" -o "$OBJ_DIR/$base.o"
    ' _ {}
COMPILE_END_NS="$(date +%s%N)"
COMPILE_MS="$(( (COMPILE_END_NS - COMPILE_START_NS) / 1000000 ))"

OBJ_COUNT="$(find "$OBJ_DIR" -maxdepth 1 -name '*.o' | wc -l)"
MAX_CHUNK_BYTES="$(find "$CHUNKS_DIR" -maxdepth 1 -name 'dw8_chunk_*.c' -printf '%s\n' | sort -nr | head -n 1)"
echo "      Compiled $OBJ_COUNT object files in ${COMPILE_MS} ms (max chunk: ${MAX_CHUNK_BYTES} B, 0 errors)."

echo "[4/4] Archiving into $ARCHIVE_PATH via $AR_BIN..."
LINK_START_NS="$(date +%s%N)"
rm -f "$ARCHIVE_PATH"
find "$OBJ_DIR" -maxdepth 1 -name '*.o' | sort | xargs "$AR_BIN" rcs "$ARCHIVE_PATH"
LINK_END_NS="$(date +%s%N)"
LINK_MS="$(( (LINK_END_NS - LINK_START_NS) / 1000000 ))"
TOTAL_MS="$(( (LINK_END_NS - COMPILE_START_NS) / 1000000 ))"

ARCHIVE_SIZE="$(stat -c '%s' "$ARCHIVE_PATH" 2>/dev/null || stat -f '%z' "$ARCHIVE_PATH")"
echo "[OK] Built $ARCHIVE_PATH ($ARCHIVE_SIZE bytes, $OBJ_COUNT objects, compile=${COMPILE_MS} ms, archive=${LINK_MS} ms, total=${TOTAL_MS} ms, $TODO_COUNT TODOs)"
