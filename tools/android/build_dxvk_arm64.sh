#!/usr/bin/env bash
# tools/android/build_dxvk_arm64.sh
#
# Cross-compiles dxvk-native (D3D9-only: libdxvk_d3d9.so) for Android arm64-v8a
# (android-29, Retroid Pocket 6 / Snapdragon 8 Gen 2 / Adreno 740) using
# Android NDK r27c + Meson + our cross-compiled ARM64 SDL2.
#
# Output:
#   build/android_arm64/dxvk/lib/libdxvk_d3d9.so
#   build/android_arm64/dxvk/include/dxvk/...
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

NDK_HOME="${ANDROID_NDK_HOME:-/opt/android-ndk/current}"
READELF_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"
NM_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm"

DXVK_SRC="$REPO_ROOT/third_party/dxvk"
SDL2_PREFIX="$REPO_ROOT/build/android_arm64/sdl2"
BUILD_DIR="$REPO_ROOT/build/android_arm64/dxvk_build"
INSTALL_PREFIX="$REPO_ROOT/build/android_arm64/dxvk"
CROSS_FILE="$SCRIPT_DIR/meson_dxvk_arm64.txt"
ANDROID_PATCHER="$SCRIPT_DIR/apply_dxvk_android_patch.py"
JOBS="${DW8_JOBS:-16}"
CLEAN_BUILD="${DW8_CLEAN:-0}"

if [[ ! -d "$DXVK_SRC" || ! -f "$DXVK_SRC/meson.build" ]]; then
    echo "[ERR] dxvk source not found at: $DXVK_SRC"
    exit 1
fi

if [[ ! -f "$SDL2_PREFIX/lib/pkgconfig/sdl2.pc" ]]; then
    echo "[ERR] ARM64 SDL2 pkg-config not found at $SDL2_PREFIX/lib/pkgconfig/sdl2.pc"
    echo "      Run tools/android/build_sdl2_arm64.sh first."
    exit 1
fi

# Apply minimal #ifdef __ANDROID__ Turnip/SDL2 WSI compatibility patch idempotently.
# (Zero effect on Linux x86_64 builds; strictly guarded by #if defined(__ANDROID__)).
if [[ -f "$ANDROID_PATCHER" ]]; then
    python3 "$ANDROID_PATCHER" "$DXVK_SRC"
fi

echo "=== Cross-Compiling dxvk-native (D3D9-only) for Android arm64-v8a (android-29) ==="
echo "NDK:     $NDK_HOME"
echo "Source:  $DXVK_SRC"
echo "SDL2:    $SDL2_PREFIX"
echo "Build:   $BUILD_DIR"
echo "Install: $INSTALL_PREFIX"
echo ""

if [[ "$CLEAN_BUILD" == "1" || ! -f "$BUILD_DIR/build.ninja" ]]; then
    rm -rf "$BUILD_DIR" "$INSTALL_PREFIX"
    mkdir -p "$BUILD_DIR"

    PKG_OVERLAY="$BUILD_DIR/meson_sdl2_pkg.txt"
    cat > "$PKG_OVERLAY" <<EOF
[properties]
pkg_config_libdir = '$SDL2_PREFIX/lib/pkgconfig'
EOF

    export PKG_CONFIG_LIBDIR="$SDL2_PREFIX/lib/pkgconfig"
    unset PKG_CONFIG_PATH || true

    meson setup "$BUILD_DIR" "$DXVK_SRC" \
        --cross-file "$CROSS_FILE" \
        --cross-file "$PKG_OVERLAY" \
        --buildtype=release \
        --prefix="$INSTALL_PREFIX" \
        --libdir=lib \
        -Denable_d3d9=true \
        -Denable_dxgi=false \
        -Denable_d3d8=false \
        -Denable_d3d10=false \
        -Denable_d3d11=false \
        -Dnative_sdl2=enabled \
        -Dnative_sdl3=disabled \
        -Dnative_glfw=disabled \
        -Dnative_xcb=disabled \
        -Dnative_wayland=disabled
fi

ninja -C "$BUILD_DIR" -j "$JOBS"
ninja -C "$BUILD_DIR" install

D3D9_SO="$(readlink -f "$INSTALL_PREFIX/lib/libdxvk_d3d9.so")"
if [[ ! -f "$D3D9_SO" ]]; then
    echo "[ERR] Expected libdxvk_d3d9.so not found in $INSTALL_PREFIX/lib"
    ls -la "$INSTALL_PREFIX/lib" || true
    exit 1
fi

echo ""
echo "=== Verifying ARM64 ELF & Exported Symbols in libdxvk_d3d9.so ==="
"$READELF_BIN" -h "$D3D9_SO" | grep -E "Class:|Type:|Machine:"
"$READELF_BIN" -d "$D3D9_SO" | grep -E "SONAME|NEEDED"

ARCH_OK="$("$READELF_BIN" -h "$D3D9_SO" | grep -c "Machine:.*AArch64" || true)"
if [[ "$ARCH_OK" -ne 1 ]]; then
    echo "[ERR] libdxvk_d3d9.so is not AArch64!"
    exit 1
fi

D3D9_SYM="$("$NM_BIN" -D --defined-only "$D3D9_SO" | grep -E ' Direct3DCreate9$| Direct3DCreate9Ex$' || true)"
echo "Exported D3D9 entrypoints:"
printf '%s\n' "$D3D9_SYM"
if ! printf '%s\n' "$D3D9_SYM" | grep -q 'Direct3DCreate9'; then
    echo "[ERR] Direct3DCreate9 symbol not exported by $D3D9_SO!"
    exit 1
fi

echo ""
echo "[OK] dxvk-native Android arm64-v8a build succeeded:"
ls -lh "$INSTALL_PREFIX/lib/libdxvk_d3d9.so" "$D3D9_SO"
