#!/usr/bin/env bash
# tools/android/run_arm64_qemu_test.sh
#
# End-to-end AArch64 execution verification under QEMU user-mode emulation.
#
# Links the ACTUAL Android NDK r27c AArch64 static archive:
#   build/android_arm64/libdw8_lifted_arm64.a  (all 31,709 lifted Launch.exe functions)
# with headless runtime/ + host_pc/ compiled for aarch64-linux-gnu, and executes:
#   1) smoke_test_arm64 (27 runtime/PE/CTAB/D3D9/VCOMP checks on real AArch64)
#   2) dw8_host_arm64 --max-frames 30 (real AArch64 lifted Launch.exe 30-frame boot)
# under /usr/bin/qemu-aarch64 -L /usr/aarch64-linux-gnu.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

GAME_DIR="${1:-/mnt/d/BaiduNetdiskDownload/wushuang7/DW8}"
MAX_FRAMES="${DW8_QEMU_MAX_FRAMES:-30}"
BOOT_TIMEOUT="${DW8_QEMU_TIMEOUT:-120}"

LIFTED_LIB="${REPO_ROOT}/build/android_arm64/libdw8_lifted_arm64.a"
OUT_DIR="${REPO_ROOT}/build/android_arm64/qemu_test"
OBJ_DIR="${OUT_DIR}/obj"
LOG_DIR="${OUT_DIR}/logs"

CC="${AARCH64_CC:-aarch64-linux-gnu-gcc}"
CXX="${AARCH64_CXX:-aarch64-linux-gnu-g++}"
AR="${AARCH64_AR:-aarch64-linux-gnu-ar}"
NM="${AARCH64_NM:-aarch64-linux-gnu-nm}"
READELF="${AARCH64_READELF:-aarch64-linux-gnu-readelf}"
QEMU="${QEMU_AARCH64:-/usr/bin/qemu-aarch64}"
SYSROOT="${AARCH64_SYSROOT:-/usr/aarch64-linux-gnu}"

for tool in "${CC}" "${CXX}" "${AR}" "${NM}" "${READELF}" "${QEMU}"; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "[ERR] Required tool not found: ${tool}"
        echo "      Install: apt-get install -y gcc-aarch64-linux-gnu g++-aarch64-linux-gnu binutils-aarch64-linux-gnu qemu-user"
        exit 1
    fi
done

if [[ ! -d "${SYSROOT}" ]]; then
    echo "[ERR] AArch64 glibc sysroot not found at: ${SYSROOT}"
    exit 1
fi

if [[ ! -f "${LIFTED_LIB}" ]]; then
    echo "[ERR] Android ARM64 lifted archive not found: ${LIFTED_LIB}"
    echo "      Run tools/android/build_android_arm64.sh first."
    exit 1
fi

if [[ ! -f "${GAME_DIR}/Launch.exe" ]]; then
    echo "[ERR] Launch.exe not found in game directory: ${GAME_DIR}"
    exit 1
fi

rm -rf "${OBJ_DIR}" "${LOG_DIR}"
mkdir -p "${OBJ_DIR}" "${LOG_DIR}"

echo "======================================================================"
echo "  DW8-Recomp AArch64 QEMU Execution Verification"
echo "======================================================================"
echo "Repo root:   ${REPO_ROOT}"
echo "Game dir:    ${GAME_DIR}"
echo "Lifted lib:  ${LIFTED_LIB}"
echo "Output dir:  ${OUT_DIR}"
echo "Toolchain:   ${CC} / ${CXX}"
echo "QEMU:        ${QEMU} -L ${SYSROOT}"
echo "Max frames:  ${MAX_FRAMES} (timeout ${BOOT_TIMEOUT}s)"
echo ""

echo "[1/5] Auditing Android NDK r27c archive: ${LIFTED_LIB}"
ARCHIVE_OBJS="$("${AR}" t "${LIFTED_LIB}" | wc -l)"
AARCH64_OBJS="$("${READELF}" -h "${LIFTED_LIB}" | grep -c "Machine:.*AArch64" || true)"
NON_AARCH64_OBJS="$("${READELF}" -h "${LIFTED_LIB}" | grep "Machine:" | grep -cv "AArch64" || true)"
DEFINED_L_FUNCS="$("${NM}" --defined-only "${LIFTED_LIB}" | awk 'NF==3 && $3 ~ /^L_[0-9A-Fa-f]+$/{print $3}' | sort -u | wc -l)"

"${NM}" -u "${LIFTED_LIB}" | awk '/ U /{print $2}' | sort -u > "${LOG_DIR}/undef_all.txt"
"${NM}" --defined-only "${LIFTED_LIB}" | awk 'NF==3{print $3}' | sort -u > "${LOG_DIR}/def_all.txt"
comm -23 "${LOG_DIR}/undef_all.txt" "${LOG_DIR}/def_all.txt" > "${LOG_DIR}/external_undef.txt"
EXT_UNDEF_COUNT="$(wc -l < "${LOG_DIR}/external_undef.txt")"

echo "  Archive members:       ${ARCHIVE_OBJS} (${AARCH64_OBJS} AArch64 ELF64, ${NON_AARCH64_OBJS} non-AArch64)"
echo "  Defined L_* functions: ${DEFINED_L_FUNCS}"
echo "  External undefined symbols (${EXT_UNDEF_COUNT}):"
sed 's/^/    - /' "${LOG_DIR}/external_undef.txt"

if [[ "${AARCH64_OBJS}" -ne "${ARCHIVE_OBJS}" || "${NON_AARCH64_OBJS}" -ne 0 ]]; then
    echo "[ERR] Archive contains non-AArch64 objects!"
    exit 1
fi

BIONIC_SYMS="$(grep -E '(__android|__bionic|__sF|__errno|__aeabi|__stack_chk)' "${LOG_DIR}/external_undef.txt" || true)"
if [[ -n "${BIONIC_SYMS}" ]]; then
    echo "[ERR] Unexpected bionic/Android-specific symbols found in lifted archive:"
    echo "${BIONIC_SYMS}"
    exit 1
fi
echo "  [OK] Zero bionic/Android-specific symbols in libdw8_lifted_arm64.a"
echo ""

echo "[2/5] Cross-compiling headless runtime/ for aarch64-linux-gnu..."
CFLAGS="-std=c11 -O3 -g -Wall -Wextra -I${REPO_ROOT}/runtime/core -I${REPO_ROOT}/runtime/win32 -I${REPO_ROOT}/runtime/d3d9_bridge"
CXXFLAGS="-std=c++20 -O3 -g -Wall -Wextra -I${REPO_ROOT}/runtime/d3d9_bridge -I${REPO_ROOT}/runtime/d3d9_bridge/sal_compat -I${REPO_ROOT}/third_party/DirectXMath/Inc"

C_SOURCES=(
    "runtime/core/mem.c"
    "runtime/core/dispatch.c"
    "runtime/core/pe_loader.c"
    "runtime/win32/kernel32_shim.c"
    "runtime/win32/user32_gdi32_shim.c"
    "runtime/win32/misc_win32_shim.c"
    "runtime/win32/steam_api_shim.c"
    "runtime/vcomp/vcomp_shim.c"
    "runtime/d3d9_bridge/d3d9_ctab.c"
    "runtime/d3d9_bridge/d3d9_shim.c"
    "runtime/d3d9_bridge/rp6_glyphs.c"
    "runtime/audio/xaudio2_shim.c"
    "runtime/video/dshow_shim.c"
    "runtime/input/dinput8_shim.c"
)

CXX_SOURCES=(
    "runtime/d3d9_bridge/d3dx9_math.cpp"
    "runtime/d3d9_bridge/d3dx9_c_bridge.cpp"
)

OBJS=()
for src in "${C_SOURCES[@]}"; do
    obj="${OBJ_DIR}/$(basename "${src}").o"
    ${CC} ${CFLAGS} -c "${REPO_ROOT}/${src}" -o "${obj}"
    OBJS+=("${obj}")
done

for src in "${CXX_SOURCES[@]}"; do
    obj="${OBJ_DIR}/$(basename "${src}").o"
    ${CXX} ${CXXFLAGS} -c "${REPO_ROOT}/${src}" -o "${obj}"
    OBJS+=("${obj}")
done

RUNTIME_LIB="${OUT_DIR}/libdw8_runtime_arm64.a"
rm -f "${RUNTIME_LIB}"
"${AR}" rcs "${RUNTIME_LIB}" "${OBJS[@]}"
echo "  [OK] Built ${RUNTIME_LIB} (${#OBJS[@]} objects)"
echo ""

echo "[3/5] Linking smoke_test_arm64 and dw8_host_arm64 (with NDK libdw8_lifted_arm64.a)..."
SMOKE_BIN="${OUT_DIR}/smoke_test_arm64"
HOST_BIN="${OUT_DIR}/dw8_host_arm64"

${CC} ${CFLAGS} "${REPO_ROOT}/host_pc/smoke_test.c" \
    "${RUNTIME_LIB}" \
    -o "${SMOKE_BIN}" -lstdc++ -lpthread -lm

${CC} ${CFLAGS} -rdynamic "${REPO_ROOT}/host_pc/main.c" \
    -Wl,--start-group "${LIFTED_LIB}" "${RUNTIME_LIB}" -Wl,--end-group \
    -o "${HOST_BIN}" -lstdc++ -lpthread -lm

echo "  ELF verification:"
for bin in "${SMOKE_BIN}" "${HOST_BIN}"; do
    echo "    $(file "${bin}")"
    "${READELF}" -h "${bin}" | grep -E 'Class:|Data:|Machine:|Type:' | sed 's/^/      /'
    if ! "${READELF}" -h "${bin}" | grep -q "Machine:.*AArch64"; then
        echo "[ERR] ${bin} is not an AArch64 ELF binary!"
        exit 1
    fi
done
echo ""

echo "[4/5] Running smoke_test_arm64 under QEMU AArch64..."
SMOKE_LOG="${LOG_DIR}/smoke_test_arm64.log"
SMOKE_START_MS="$(date +%s%3N)"
set +e
"${QEMU}" -L "${SYSROOT}" "${SMOKE_BIN}" "${GAME_DIR}/Launch.exe" 2>&1 | tee "${SMOKE_LOG}"
SMOKE_RC="${PIPESTATUS[0]}"
set -e
SMOKE_END_MS="$(date +%s%3N)"
SMOKE_ELAPSED_MS="$(( SMOKE_END_MS - SMOKE_START_MS ))"

if [[ "${SMOKE_RC}" -ne 0 ]]; then
    echo "[ERR] smoke_test_arm64 failed with exit code ${SMOKE_RC}"
    exit "${SMOKE_RC}"
fi
if ! grep -q "=== ALL SMOKE TESTS PASSED ===" "${SMOKE_LOG}"; then
    echo "[ERR] smoke_test_arm64 did not emit '=== ALL SMOKE TESTS PASSED ==='"
    exit 1
fi
PASS_COUNT="$(grep -c '^\[PASS\]' "${SMOKE_LOG}" || true)"
echo "  [OK] smoke_test_arm64 passed (${PASS_COUNT} checks, exit=${SMOKE_RC}, wall=${SMOKE_ELAPSED_MS} ms)"
echo ""

echo "[5/5] Booting real AArch64 lifted Launch.exe (${MAX_FRAMES} frames) under QEMU AArch64..."
HOST_LOG="${LOG_DIR}/dw8_host_arm64.log"
HOST_START_MS="$(date +%s%3N)"
set +e
timeout "${BOOT_TIMEOUT}" "${QEMU}" -L "${SYSROOT}" "${HOST_BIN}" --max-frames "${MAX_FRAMES}" "${GAME_DIR}" 2>&1 | tee "${HOST_LOG}"
HOST_RC="${PIPESTATUS[0]}"
set -e
HOST_END_MS="$(date +%s%3N)"
HOST_ELAPSED_MS="$(( HOST_END_MS - HOST_START_MS ))"
HOST_ELAPSED_S="$(awk "BEGIN { printf \"%.2f\", ${HOST_ELAPSED_MS} / 1000.0 }")"

if [[ "${HOST_RC}" -ne 0 ]]; then
    echo "[ERR] dw8_host_arm64 exited with code ${HOST_RC} after ${HOST_ELAPSED_S}s"
    exit "${HOST_RC}"
fi

echo ""
echo "======================================================================"
echo "  AArch64 QEMU Verification Summary"
echo "======================================================================"
echo "  Lifted archive:    ${LIFTED_LIB}"
echo "  AArch64 objects:   ${AARCH64_OBJS}/${ARCHIVE_OBJS} (${DEFINED_L_FUNCS} lifted functions)"
echo "  External symbols:  ${EXT_UNDEF_COUNT} (0 bionic-specific)"
echo "  smoke_test_arm64:  PASS (${PASS_COUNT} checks, exit=0, ${SMOKE_ELAPSED_MS} ms)"
echo "  dw8_host_arm64:    PASS (${MAX_FRAMES} frames, exit=0, ${HOST_ELAPSED_S} s)"
echo "  Logs:              ${LOG_DIR}"
echo "======================================================================"
