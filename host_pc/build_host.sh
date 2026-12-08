#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${REPO_ROOT}/build/host_pc"
mkdir -p "${BUILD_DIR}/obj"

CC="${CC:-clang}"
CXX="${CXX:-clang++}"
CFLAGS="-std=c11 -O2 -g -Wall -Wextra -I${REPO_ROOT}/runtime/core -I${REPO_ROOT}/runtime/win32"
CXXFLAGS="-std=c++20 -O2 -g -Wall -Wextra -I${REPO_ROOT}/runtime/d3d9_bridge"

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
    "runtime/audio/xaudio2_shim.c"
    "runtime/video/dshow_shim.c"
    "runtime/input/dinput8_shim.c"
)

CXX_SOURCES=(
    "runtime/d3d9_bridge/d3dx9_math.cpp"
    "runtime/d3d9_bridge/d3dx9_c_bridge.cpp"
)

OBJS=()

echo "[build_host] Compiling runtime C sources with ${CC}..."
for src in "${C_SOURCES[@]}"; do
    obj="${BUILD_DIR}/obj/$(basename "${src}").o"
    ${CC} ${CFLAGS} -c "${REPO_ROOT}/${src}" -o "${obj}"
    OBJS+=("${obj}")
done

echo "[build_host] Compiling runtime C++ sources with ${CXX}..."
for src in "${CXX_SOURCES[@]}"; do
    obj="${BUILD_DIR}/obj/$(basename "${src}").o"
    ${CXX} ${CXXFLAGS} -c "${REPO_ROOT}/${src}" -o "${obj}"
    OBJS+=("${obj}")
done

echo "[build_host] Archiving ${BUILD_DIR}/libdw8_runtime.a..."
ar rcs "${BUILD_DIR}/libdw8_runtime.a" "${OBJS[@]}"

echo "[build_host] Building smoke_test..."
${CC} ${CFLAGS} "${REPO_ROOT}/host_pc/smoke_test.c" \
    "${BUILD_DIR}/libdw8_runtime.a" \
    -o "${BUILD_DIR}/smoke_test" -lstdc++ -lpthread -lm

LIFTED_LIB="${REPO_ROOT}/build/lifted/libdw8_lifted.a"
if [[ -f "${LIFTED_LIB}" ]]; then
    echo "[build_host] Found ${LIFTED_LIB}; building dw8_host..."
    ${CC} ${CFLAGS} -rdynamic "${REPO_ROOT}/host_pc/main.c" \
        "${LIFTED_LIB}" \
        "${BUILD_DIR}/libdw8_runtime.a" \
        -o "${BUILD_DIR}/dw8_host" -lstdc++ -lpthread -lm
    echo "[build_host] Built: ${BUILD_DIR}/dw8_host"
else
    echo "[build_host] Note: ${LIFTED_LIB} not present yet (skipping dw8_host link; smoke_test ready)"
fi

echo "[build_host] Done: ${BUILD_DIR}/smoke_test"
