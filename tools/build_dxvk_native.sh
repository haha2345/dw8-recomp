#!/usr/bin/env bash
# tools/build_dxvk_native.sh
#
# Builds D3D9-only dxvk-native (libdxvk_d3d9.so) with SDL2 WSI for Linux x86_64
# and installs the shared library, headers, and pkg-config file into:
#   build/dxvk_native_x64/
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
DXVK_SRC="${REPO_ROOT}/third_party/dxvk"
INSTALL_PREFIX="${REPO_ROOT}/build/dxvk_native_x64"
MESON_BUILD_DIR="${DW8_DXVK_BUILD_DIR:-/tmp/dw8_dxvk_native_x64_build}"
JOBS="${JOBS:-16}"

# Explicitly prefer system Linux host toolchain over Android NDK in PATH.
export PATH="/usr/local/bin:/usr/bin:/bin:${PATH}"
export CC="${DW8_HOST_CC:-/usr/bin/gcc}"
export CXX="${DW8_HOST_CXX:-/usr/bin/g++}"

if [[ ! -f "${DXVK_SRC}/meson.build" ]]; then
    echo "[build_dxvk_native] ERROR: ${DXVK_SRC}/meson.build not found." >&2
    exit 1
fi

# Guard against Windows git CRLF checkout breaking python3 shebangs in subprojects.
if [[ -f "${DXVK_SRC}/subprojects/libdisplay-info/tool/gen-search-table.py" ]]; then
    sed -i 's/\r$//' "${DXVK_SRC}/subprojects/libdisplay-info/tool/gen-search-table.py"
fi

echo "[build_dxvk_native] Source:  ${DXVK_SRC}"
echo "[build_dxvk_native] Build:   ${MESON_BUILD_DIR}"
echo "[build_dxvk_native] Install: ${INSTALL_PREFIX}"
echo "[build_dxvk_native] CC=${CC} CXX=${CXX} JOBS=${JOBS}"

MESON_ARGS=(
    --buildtype=release
    --prefix="${INSTALL_PREFIX}"
    --libdir=lib
    --strip
    -Denable_dxgi=false
    -Denable_d3d8=false
    -Denable_d3d9=true
    -Denable_d3d10=false
    -Denable_d3d11=false
    -Dnative_sdl2=enabled
    -Dnative_sdl3=disabled
    -Dnative_glfw=disabled
    -Dnative_xcb=disabled
    -Dnative_wayland=disabled
)

if [[ -f "${MESON_BUILD_DIR}/build.ninja" && "${DW8_DXVK_RECONFIGURE:-0}" != "1" ]]; then
    echo "[build_dxvk_native] Reusing existing Meson build dir (${MESON_BUILD_DIR})..."
    meson configure "${MESON_BUILD_DIR}" "${MESON_ARGS[@]}"
else
    rm -rf "${MESON_BUILD_DIR}"
    meson setup "${MESON_BUILD_DIR}" "${DXVK_SRC}" "${MESON_ARGS[@]}"
fi

echo "[build_dxvk_native] Compiling libdxvk_d3d9.so with ninja -j${JOBS}..."
ninja -C "${MESON_BUILD_DIR}" -j"${JOBS}"

echo "[build_dxvk_native] Installing into ${INSTALL_PREFIX}..."
mkdir -p "${INSTALL_PREFIX}"
meson install -C "${MESON_BUILD_DIR}" --no-rebuild

# Also verify the installed shared library
echo "[build_dxvk_native] Installed artifacts:"
ls -lh "${INSTALL_PREFIX}/lib/"libdxvk_d3d9.so*
ls -lh "${INSTALL_PREFIX}/lib/pkgconfig/dxvk-d3d9.pc"
echo "[build_dxvk_native] Exported Direct3DCreate9 symbol check:"
nm -D "${INSTALL_PREFIX}/lib/libdxvk_d3d9.so" | grep -E "Direct3DCreate9"
echo "[build_dxvk_native] Done."
