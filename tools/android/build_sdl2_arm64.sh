#!/usr/bin/env bash
# tools/android/build_sdl2_arm64.sh
#
# Cross-compiles SDL2 (third_party/SDL2) for Android arm64-v8a (android-29)
# targeting Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740) using Android NDK r27c.
#
# Output prefix:
#   build/android_arm64/sdl2/
#     lib/libSDL2.so
#     lib/libSDL2.a
#     lib/pkgconfig/sdl2.pc
#     include/SDL2/SDL.h ...
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

NDK_HOME="${ANDROID_NDK_HOME:-/opt/android-ndk/current}"
TOOLCHAIN_CMAKE="$NDK_HOME/build/cmake/android.toolchain.cmake"
READELF_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"

SDL2_SRC="$REPO_ROOT/third_party/SDL2"
BUILD_DIR="$REPO_ROOT/build/android_arm64/sdl2_build"
INSTALL_PREFIX="$REPO_ROOT/build/android_arm64/sdl2"
JOBS="${DW8_JOBS:-16}"

if [[ ! -f "$TOOLCHAIN_CMAKE" ]]; then
    echo "[ERR] Android NDK toolchain not found: $TOOLCHAIN_CMAKE"
    echo "      Run tools/android/setup_android_ndk.sh first."
    exit 1
fi

if [[ ! -f "$SDL2_SRC/CMakeLists.txt" ]]; then
    echo "[ERR] SDL2 source not found at: $SDL2_SRC"
    echo "      Clone via: git clone --depth 1 --branch release-2.30.11 https://github.com/libsdl-org/SDL.git third_party/SDL2"
    exit 1
fi

echo "=== Cross-Compiling SDL2 for Android arm64-v8a (android-29) ==="
echo "NDK:     $NDK_HOME"
echo "Source:  $SDL2_SRC"
echo "Build:   $BUILD_DIR"
echo "Install: $INSTALL_PREFIX"
echo ""

rm -rf "$BUILD_DIR" "$INSTALL_PREFIX"
mkdir -p "$BUILD_DIR" "$INSTALL_PREFIX"

cmake -G Ninja \
    -S "$SDL2_SRC" \
    -B "$BUILD_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN_CMAKE" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_shared \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$INSTALL_PREFIX" \
    -DCMAKE_C_FLAGS="-O2 -march=armv8.2-a+crypto+fp16" \
    -DSDL_SHARED=ON \
    -DSDL_STATIC=ON \
    -DSDL_TEST=OFF \
    -DSDL_AUDIO=ON \
    -DSDL_VULKAN=ON \
    -DSDL_AAUDIO=ON \
    -DSDL_OPENSLES=ON \
    -DSDL_JOYSTICK=ON \
    -DSDL_HIDAPI=ON \
    -DSDL_DISABLE_INSTALL_DOCS=ON

cmake --build "$BUILD_DIR" -j "$JOBS"
cmake --install "$BUILD_DIR"

# Verify libSDL2.so (handle symlinked soname if any) and libSDL2.a
SDL2_SO="$(readlink -f "$INSTALL_PREFIX/lib/libSDL2.so")"
SDL2_A="$INSTALL_PREFIX/lib/libSDL2.a"
SDL2_PC="$INSTALL_PREFIX/lib/pkgconfig/sdl2.pc"

if [[ ! -f "$SDL2_SO" || ! -f "$SDL2_A" || ! -f "$SDL2_PC" ]]; then
    echo "[ERR] Expected SDL2 install artifacts missing in $INSTALL_PREFIX/lib"
    ls -la "$INSTALL_PREFIX/lib" "$INSTALL_PREFIX/lib/pkgconfig" || true
    exit 1
fi

# Ensure pkg-config returns clean -lSDL2 (strip -lSDL2main so shared libraries like dxvk-native don't pull SDL_main)
if grep -q -- '-lSDL2main' "$SDL2_PC"; then
    sed -i 's/-lSDL2main[[:space:]]*//g' "$SDL2_PC"
fi

echo ""
echo "=== Verifying ARM64 ELF Headers ==="
"$READELF_BIN" -h "$SDL2_SO" | grep -E "Class:|Type:|Machine:"
SO_ARCH="$("$READELF_BIN" -h "$SDL2_SO" | grep -c "Machine:.*AArch64" || true)"
if [[ "$SO_ARCH" -ne 1 ]]; then
    echo "[ERR] libSDL2.so is not AArch64!"
    exit 1
fi

A_ARCH_COUNT="$("$READELF_BIN" -h "$SDL2_A" | grep -c "Machine:.*AArch64" || true)"
A_NON_ARCH="$("$READELF_BIN" -h "$SDL2_A" | grep "Machine:" | grep -cv "AArch64" || true)"
if [[ "$A_ARCH_COUNT" -eq 0 || "$A_NON_ARCH" -ne 0 ]]; then
    echo "[ERR] libSDL2.a ELF verification failed (AArch64=$A_ARCH_COUNT, non-AArch64=$A_NON_ARCH)"
    exit 1
fi

echo ""
echo "=== Verifying pkg-config (sdl2) ==="
PKG_CONFIG_LIBDIR="$INSTALL_PREFIX/lib/pkgconfig" pkg-config --modversion sdl2
PKG_CONFIG_LIBDIR="$INSTALL_PREFIX/lib/pkgconfig" pkg-config --cflags --libs sdl2

echo ""
echo "[OK] SDL2 Android arm64-v8a build succeeded:"
ls -lh "$SDL2_SO" "$SDL2_A" "$SDL2_PC"
echo "     libSDL2.a AArch64 objects: $A_ARCH_COUNT"
