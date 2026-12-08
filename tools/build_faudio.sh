#!/usr/bin/env bash
# tools/build_faudio.sh
#
# Builds third_party/FAudio as a static library (build/faudio_x64/libFAudio.a)
# using SDL2 on Linux x86_64.
#
# Android ARM64 (NDK r27c, aarch64-linux-android29) cross-compile notes:
#   FAudio requires either SDL2 or SDL3 as its audio/threading platform backend
#   (unless PLATFORM_WIN32=ON). Once SDL2 (e.g. libSDL2.a + headers) is built
#   for Android arm64-v8a, FAudio cross-compiles cleanly with:
#     cmake -S third_party/FAudio -B build/faudio_arm64 -G Ninja \
#       -DCMAKE_TOOLCHAIN_FILE="$NDK_HOME/build/cmake/android.toolchain.cmake" \
#       -DANDROID_ABI=arm64-v8a \
#       -DANDROID_PLATFORM=android-29 \
#       -DCMAKE_BUILD_TYPE=Release \
#       -DBUILD_SHARED_LIBS=OFF \
#       -DBUILD_SDL3=OFF \
#       -DBUILD_TESTS=OFF \
#       -DBUILD_UTILS=OFF \
#       -DXNASONG=OFF \
#       -DFAUDIO_INSTALL=OFF \
#       -DSDL2_INCLUDE_DIRS="<path-to-android-sdl2>/include" \
#       -DSDL2_LIBRARIES="<path-to-android-sdl2>/libSDL2.a"
#   (Note: FAudio's SIMD code in src/FAudio_internal_simd.c automatically uses
#    ARM NEON on aarch64; no x86 SSE flags should be enabled.)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
FAUDIO_SRC="${REPO_ROOT}/third_party/FAudio"
BUILD_DIR="${REPO_ROOT}/build/faudio_x64"

if [[ ! -f "${FAUDIO_SRC}/CMakeLists.txt" ]]; then
    echo "[build_faudio] ERROR: third_party/FAudio not found at ${FAUDIO_SRC}" >&2
    exit 1
fi

# Prefer system host clang (/usr/bin/clang) over Android NDK clang on PATH
if [[ -z "${CC:-}" ]]; then
    if [[ -x "/usr/bin/clang" ]]; then
        CC="/usr/bin/clang"
    elif [[ -x "/usr/bin/gcc" ]]; then
        CC="/usr/bin/gcc"
    else
        CC="cc"
    fi
fi

mkdir -p "${BUILD_DIR}"

echo "[build_faudio] Configuring FAudio (static, SDL2) with CC=${CC}..."
cmake -S "${FAUDIO_SRC}" -B "${BUILD_DIR}" -G Ninja \
    -DCMAKE_C_COMPILER="${CC}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF \
    -DBUILD_SDL3=OFF \
    -DBUILD_TESTS=OFF \
    -DBUILD_UTILS=OFF \
    -DXNASONG=OFF \
    -DFAUDIO_INSTALL=OFF

echo "[build_faudio] Building libFAudio.a..."
cmake --build "${BUILD_DIR}" -j"$(nproc)"

if [[ ! -f "${BUILD_DIR}/libFAudio.a" ]]; then
    echo "[build_faudio] ERROR: Expected ${BUILD_DIR}/libFAudio.a was not produced!" >&2
    exit 1
fi

ls -lh "${BUILD_DIR}/libFAudio.a"
echo "[build_faudio] Done: ${BUILD_DIR}/libFAudio.a"
