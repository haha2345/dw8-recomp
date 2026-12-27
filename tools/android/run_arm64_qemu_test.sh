#!/usr/bin/env bash
# tools/android/run_arm64_qemu_test.sh
#
# End-to-end AArch64 execution verification under QEMU user-mode emulation.
#
# Verifies NDK 28.2.13676358 (r28c), enforces Y700 ARMv9.2+nosve+ffixed-x28 flags
# and SVE=0/MOPS=0/CSSC=0 via check_arm64_isa.sh, links:
#   build/android_arm64/libdw8_lifted_arm64.a
# with headless runtime/ + host_pc/ + tools/sim/, and executes under qemu-aarch64:
#   1) smoke_test_arm64
#   2) y700_twin_selftest_arm64
#   3) dw8_host_arm64 --max-frames 30
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

GAME_DIR="${1:-/mnt/d/BaiduNetdiskDownload/wushuang7/DW8}"
MAX_FRAMES="${DW8_QEMU_MAX_FRAMES:-30}"
BOOT_TIMEOUT="${DW8_QEMU_TIMEOUT:-120}"

SDK_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME}" ]]; then
    NDK_HOME="${ANDROID_NDK_HOME}"
elif [[ -d "${SDK_HOME}/ndk/28.2.13676358" ]]; then
    NDK_HOME="${SDK_HOME}/ndk/28.2.13676358"
else
    NDK_HOME="/opt/android-ndk/current"
fi

if [[ ! -f "${NDK_HOME}/source.properties" ]] || ! grep -q "28.2.13676358" "${NDK_HOME}/source.properties"; then
    echo "[ERR] Expected NDK 28.2.13676358 at ${NDK_HOME}; run tools/android/setup_android_ndk.sh first."
    exit 1
fi

LIFTED_LIB="${REPO_ROOT}/build/android_arm64/libdw8_lifted_arm64.a"
OUT_DIR="${REPO_ROOT}/build/android_arm64/qemu_test"
OBJ_DIR="${OUT_DIR}/obj"
LOG_DIR="${OUT_DIR}/logs"

CC="${AARCH64_CC:-/usr/bin/clang}"
CXX="${AARCH64_CXX:-/usr/bin/clang++}"
LD_BIN="${AARCH64_LD:-/usr/bin/ld.lld}"
AR="${AARCH64_AR:-$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-ar}"
NM="${AARCH64_NM:-$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm}"
READELF="${AARCH64_READELF:-$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf}"
QEMU="${QEMU_AARCH64:-/usr/bin/qemu-aarch64}"
SYSROOT="${AARCH64_SYSROOT:-/usr/aarch64-linux-gnu}"
GCC_CROSS_DIR="${AARCH64_GCC_DIR:-/usr/lib/gcc-cross/aarch64-linux-gnu/13}"

for tool in "${CC}" "${CXX}" "${LD_BIN}" "${AR}" "${NM}" "${READELF}" "${QEMU}"; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "[ERR] Required tool not found: ${tool}"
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
echo "  DW8-Recomp AArch64 QEMU Verification (NDK 28.2.13676358)"
echo "======================================================================"
echo "Repo root:   ${REPO_ROOT}"
echo "NDK home:    ${NDK_HOME}"
echo "Game dir:    ${GAME_DIR}"
echo "Lifted lib:  ${LIFTED_LIB}"
echo "Output dir:  ${OUT_DIR}"
echo "Compiler:    ${CC} / ${CXX} (--target=aarch64-linux-gnu)"
echo "QEMU:        ${QEMU} -L ${SYSROOT}"
echo "Max frames:  ${MAX_FRAMES} (timeout ${BOOT_TIMEOUT}s)"
echo ""

echo "[1/6] Auditing archive: ${LIFTED_LIB}"
ARCHIVE_OBJS="$("${AR}" t "${LIFTED_LIB}" | wc -l)"
AARCH64_OBJS="$("${READELF}" -h "${LIFTED_LIB}" 2>/dev/null | grep -c "Machine:.*AArch64" || true)"
NON_AARCH64_OBJS="$("${READELF}" -h "${LIFTED_LIB}" 2>/dev/null | grep "Machine:" | grep -cv "AArch64" || true)"
DEFINED_L_FUNCS="$("${NM}" --defined-only "${LIFTED_LIB}" | awk 'NF==3 && $3 ~ /^L_[0-9A-Fa-f]+$/{print $3}' | sort -u | wc -l)"

"${NM}" -u "${LIFTED_LIB}" | awk '/ U /{print $2}' | sort -u > "${LOG_DIR}/undef_all.txt"
"${NM}" --defined-only "${LIFTED_LIB}" | awk 'NF==3{print $3}' | sort -u > "${LOG_DIR}/def_all.txt"
comm -23 "${LOG_DIR}/undef_all.txt" "${LOG_DIR}/def_all.txt" > "${LOG_DIR}/external_undef.txt"
EXT_UNDEF_COUNT="$(wc -l < "${LOG_DIR}/external_undef.txt")"

echo "  Archive members:       ${ARCHIVE_OBJS} (${AARCH64_OBJS} AArch64 ELF64, ${NON_AARCH64_OBJS} non-AArch64)"
echo "  Defined L_* functions: ${DEFINED_L_FUNCS}"
echo "  External undefined symbols (${EXT_UNDEF_COUNT})"

if [[ "${NON_AARCH64_OBJS}" -ne 0 ]]; then
    echo "[ERR] Archive contains non-AArch64 ELF objects!"
    exit 1
fi
if [[ "${AARCH64_OBJS}" -eq 0 ]]; then
    if [[ "${DEFINED_L_FUNCS}" -eq 0 ]]; then
        echo "[ERR] Archive contains neither AArch64 ELF objects nor ThinLTO bitcode L_* symbols!"
        exit 1
    fi
    echo "  [INFO] Archive contains ThinLTO LLVM bitcode (${DEFINED_L_FUNCS} L_* symbols); linking via lld + verifying final ELF."
elif [[ "${AARCH64_OBJS}" -ne "${ARCHIVE_OBJS}" ]]; then
    echo "[ERR] Mixed object types in archive (${AARCH64_OBJS}/${ARCHIVE_OBJS})!"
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

echo "[2/6] Cross-compiling headless runtime/ for aarch64-linux-gnu (ARMv9.2+nosve -ffixed-x28)..."
ISA_FLAGS="-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 -ffixed-x28"
INC_FLAGS="-isystem ${SYSROOT}/include -I${REPO_ROOT}/runtime/core -I${REPO_ROOT}/runtime/hooks -I${REPO_ROOT}/runtime/sim -I${REPO_ROOT}/runtime/win32 -I${REPO_ROOT}/runtime/d3d9_bridge"
MOD_DEFS=""
if [[ -d "${REPO_ROOT}/runtime/sched" ]]; then
    INC_FLAGS="${INC_FLAGS} -I${REPO_ROOT}/runtime/sched"
    MOD_DEFS="${MOD_DEFS} -DDW8_HAVE_Y700_SCHED=1 -DDW8_HAVE_Y700_TELEMETRY=1"
fi
CFLAGS="--target=aarch64-linux-gnu -std=c11 -O3 -g ${ISA_FLAGS} ${MOD_DEFS} -Wall -Wextra -Wno-unused-parameter ${INC_FLAGS}"
CXXFLAGS="--target=aarch64-linux-gnu -std=c++20 -O3 -g ${ISA_FLAGS} ${MOD_DEFS} -Wall -Wextra -Wno-unused-parameter ${INC_FLAGS} -I${REPO_ROOT}/runtime/d3d9_bridge/sal_compat -I${REPO_ROOT}/third_party/DirectXMath/Inc"

C_SOURCES=(
    "runtime/core/mem.c"
    "runtime/core/dispatch.c"
    "runtime/core/pe_loader.c"
    "runtime/hooks/dw8_hooks.c"
    "runtime/sim/y700_sim.c"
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
)
for opt_c in \
    "runtime/win32/seh_unwinder.c" \
    "runtime/sched/dw8_sched.c" \
    "runtime/sched/dw8_telemetry.c"; do
    if [[ -f "${REPO_ROOT}/${opt_c}" ]]; then
        C_SOURCES+=("${opt_c}")
    fi
done

CXX_SOURCES=(
    "runtime/d3d9_bridge/d3dx9_math.cpp"
    "runtime/d3d9_bridge/d3dx9_c_bridge.cpp"
)

OBJS=()
for src in "${C_SOURCES[@]}"; do
    obj="${OBJ_DIR}/$(basename "${src}").o"
    extra_defs=""
    if [[ "${src}" == "runtime/core/dispatch.c" ]]; then
        extra_defs="-DDW8_USE_FIXED_X28=1"
    fi
    ${CC} ${CFLAGS} ${extra_defs} -c "${REPO_ROOT}/${src}" -o "${obj}"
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

echo "[3/6] Linking smoke_test_arm64, y700_twin_selftest_arm64, and dw8_host_arm64..."
SMOKE_BIN="${OUT_DIR}/smoke_test_arm64"
TWIN_BIN="${OUT_DIR}/y700_twin_selftest_arm64"
HOST_BIN="${OUT_DIR}/dw8_host_arm64"

LINK_FLAGS=(
    --target=aarch64-linux-gnu
    "-fuse-ld=${LD_BIN}"
    "-B${GCC_CROSS_DIR}"
    "-L${GCC_CROSS_DIR}"
    "-L${SYSROOT}/lib"
)

${CC} ${CFLAGS} -c "${REPO_ROOT}/host_pc/smoke_test.c" -o "${OBJ_DIR}/smoke_test.c.o"
${CC} "${LINK_FLAGS[@]}" "${OBJ_DIR}/smoke_test.c.o" "${RUNTIME_LIB}" -o "${SMOKE_BIN}" -lstdc++ -lpthread -lm -ldl -lz

${CC} ${CFLAGS} -c "${REPO_ROOT}/tools/sim/y700_twin_selftest.c" -o "${OBJ_DIR}/y700_twin_selftest.c.o"
${CC} "${LINK_FLAGS[@]}" "${OBJ_DIR}/y700_twin_selftest.c.o" "${RUNTIME_LIB}" -o "${TWIN_BIN}" -lstdc++ -lpthread -lm -ldl -lz

${CC} ${CFLAGS} -c "${REPO_ROOT}/host_pc/main.c" -o "${OBJ_DIR}/main.c.o"
${CC} "${LINK_FLAGS[@]}" -rdynamic "${OBJ_DIR}/main.c.o" \
    -Wl,--start-group "${LIFTED_LIB}" "${RUNTIME_LIB}" -Wl,--end-group \
    -o "${HOST_BIN}" -lstdc++ -lpthread -lm -ldl -lz

echo "  ELF & SIGILL ISA verification:"
DW8_REQUIRE_NDK_28=1 ANDROID_NDK_HOME="${NDK_HOME}" bash "${SCRIPT_DIR}/check_arm64_isa.sh" \
    "${RUNTIME_LIB}" "${SMOKE_BIN}" "${TWIN_BIN}" "${HOST_BIN}"
echo ""

echo "[4/6] Running smoke_test_arm64 under QEMU AArch64..."
SMOKE_LOG="${LOG_DIR}/smoke_test_arm64.log"
SMOKE_START_MS="$(date +%s%3N)"
set +e
"${QEMU}" -L "${SYSROOT}" "${SMOKE_BIN}" "${GAME_DIR}/Launch.exe" 2>&1 | tee "${SMOKE_LOG}"
SMOKE_RC="${PIPESTATUS[0]}"
set -e
SMOKE_END_MS="$(date +%s%3N)"
SMOKE_ELAPSED_MS="$(( SMOKE_END_MS - SMOKE_START_MS ))"

if [[ "${SMOKE_RC}" -ne 0 ]] || ! grep -q "=== ALL SMOKE TESTS PASSED ===" "${SMOKE_LOG}"; then
    echo "[ERR] smoke_test_arm64 failed (exit=${SMOKE_RC})"
    exit 1
fi
PASS_COUNT="$(grep -c '^\[PASS\]' "${SMOKE_LOG}" || true)"
echo "  [OK] smoke_test_arm64 passed (${PASS_COUNT} checks, ${SMOKE_ELAPSED_MS} ms)"
echo ""

echo "[5/6] Running y700_twin_selftest_arm64 (hooks + 4-layer twin) under QEMU AArch64..."
TWIN_LOG="${LOG_DIR}/y700_twin_selftest_arm64.log"
set +e
DW8_Y700_SIM=1 \
DW8_Y700_SIM_TOPO=oryon_2p6 \
DW8_Y700_SIM_FAULT_INJECT=io_uring,addr_2gb \
DW8_Y700_SIM_ALLOWLIST="${REPO_ROOT}/tools/sim/y700_vk_allowlist.txt" \
    "${QEMU}" -L "${SYSROOT}" "${TWIN_BIN}" --no-vk-icd 2>&1 | tee "${TWIN_LOG}"
TWIN_RC="${PIPESTATUS[0]}"
set -e
if [[ "${TWIN_RC}" -ne 0 ]]; then
    echo "[ERR] y700_twin_selftest_arm64 failed (exit=${TWIN_RC})"
    exit "${TWIN_RC}"
fi
echo ""

echo "[6/6] Booting real AArch64 lifted Launch.exe (${MAX_FRAMES} frames) under QEMU AArch64..."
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
echo "  NDK:               ${NDK_HOME}"
echo "  Lifted archive:    ${LIFTED_LIB} (${DEFINED_L_FUNCS} lifted functions)"
echo "  ISA SIGILL gate:   PASS (SVE=0, MOPS=0, CSSC=0)"
echo "  smoke_test_arm64:  PASS (${PASS_COUNT} checks, ${SMOKE_ELAPSED_MS} ms)"
echo "  twin_selftest:     PASS (hooks + Layers 2/3/4)"
echo "  dw8_host_arm64:    PASS (${MAX_FRAMES} frames, ${HOST_ELAPSED_S} s)"
echo "  Logs:              ${LOG_DIR}"
echo "======================================================================"
