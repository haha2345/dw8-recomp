#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${REPO_ROOT}/build/host_pc"
mkdir -p "${BUILD_DIR}/obj"

if [[ -z "${CC:-}" ]]; then
    if [[ -x "/usr/bin/clang" ]]; then
        CC="/usr/bin/clang"
    else
        CC="clang"
    fi
fi
if [[ -z "${CXX:-}" ]]; then
    if [[ -x "/usr/bin/clang++" ]]; then
        CXX="/usr/bin/clang++"
    else
        CXX="clang++"
    fi
fi
HOST_OPT="${DW8_HOST_OPT:--O3}"
CFLAGS="-std=c11 ${HOST_OPT} -g -ffunction-sections -fdata-sections -Wall -Wextra -I${REPO_ROOT}/runtime/core -I${REPO_ROOT}/runtime/win32 -I${REPO_ROOT}/runtime/d3d9_bridge"
CXXFLAGS="-std=c++20 ${HOST_OPT} -g -ffunction-sections -fdata-sections -Wall -Wextra -I${REPO_ROOT}/runtime/d3d9_bridge -I${REPO_ROOT}/runtime/d3d9_bridge/sal_compat -I${REPO_ROOT}/third_party/DirectXMath/Inc"
LDFLAGS_GC="-Wl,--gc-sections"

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
${CC} ${CFLAGS} ${LDFLAGS_GC} "${REPO_ROOT}/host_pc/smoke_test.c" \
    "${BUILD_DIR}/libdw8_runtime.a" \
    -o "${BUILD_DIR}/smoke_test" -lstdc++ -lpthread -lm

LIFTED_LIB="${REPO_ROOT}/build/lifted/libdw8_lifted.a"
if [[ -f "${LIFTED_LIB}" ]]; then
    echo "[build_host] Found ${LIFTED_LIB}; building dw8_host..."
    ${CC} ${CFLAGS} ${LDFLAGS_GC} -rdynamic "${REPO_ROOT}/host_pc/main.c" \
        "${LIFTED_LIB}" \
        "${BUILD_DIR}/libdw8_runtime.a" \
        -o "${BUILD_DIR}/dw8_host" -lstdc++ -lpthread -lm -ldl
    echo "[build_host] Built: ${BUILD_DIR}/dw8_host"
else
    echo "[build_host] Note: ${LIFTED_LIB} not present yet (skipping dw8_host link; smoke_test ready)"
fi

# Optional full-backend build (dxvk-native + FAudio + SDL2 + FFmpeg)
DXVK_DIR="${REPO_ROOT}/build/dxvk_native_x64"
FAUDIO_LIB="${REPO_ROOT}/build/faudio_x64/libFAudio.a"
FFMPEG_DIR="${REPO_ROOT}/build/ffmpeg_x64"
if [[ -f "${LIFTED_LIB}" && -f "${DXVK_DIR}/lib/libdxvk_d3d9.so" && -f "${FAUDIO_LIB}" ]]; then
    if [[ ! -f "${FFMPEG_DIR}/lib/libavcodec.a" ]]; then
        echo "[build_host] FFmpeg x64 not built yet; running tools/build_ffmpeg_x64.sh..."
        bash "${REPO_ROOT}/tools/build_ffmpeg_x64.sh"
    fi
    echo "[build_host] Building full-backend dw8_host_full (dxvk-native + FAudio + SDL2 + FFmpeg)..."
    mkdir -p "${BUILD_DIR}/obj_full"
    SDL_CFLAGS="$(sdl2-config --cflags)"
    SDL_LIBS="$(sdl2-config --libs)"
    FULL_DEFS="-DDW8_ENABLE_DXVK_NATIVE -DDW8_ENABLE_FAUDIO -DDW8_ENABLE_SDL2 -DDW8_ENABLE_FFMPEG"
    FULL_C_FLAGS="${CFLAGS} ${FULL_DEFS} ${SDL_CFLAGS} -I${REPO_ROOT}/third_party/FAudio/include -I${FFMPEG_DIR}/include"
    FULL_CXX_FLAGS="${CXXFLAGS} ${FULL_DEFS} ${SDL_CFLAGS} -I${REPO_ROOT}/runtime/core -I${REPO_ROOT}/runtime/win32 -I${DXVK_DIR}/include/dxvk -I${FFMPEG_DIR}/include"

    FULL_C_SOURCES=(
        "${C_SOURCES[@]}"
        "runtime/audio/faudio_backend.c"
        "runtime/input/sdl_input_backend.c"
    )
    FULL_CXX_SOURCES=(
        "${CXX_SOURCES[@]}"
        "runtime/d3d9_bridge/dxvk_backend.cpp"
    )
    FULL_OBJS=()
    for src in "${FULL_C_SOURCES[@]}"; do
        obj="${BUILD_DIR}/obj_full/$(basename "${src}").o"
        ${CC} ${FULL_C_FLAGS} -c "${REPO_ROOT}/${src}" -o "${obj}"
        FULL_OBJS+=("${obj}")
    done
    for src in "${FULL_CXX_SOURCES[@]}"; do
        obj="${BUILD_DIR}/obj_full/$(basename "${src}").o"
        ${CXX} ${FULL_CXX_FLAGS} -c "${REPO_ROOT}/${src}" -o "${obj}"
        FULL_OBJS+=("${obj}")
    done
    ar rcs "${BUILD_DIR}/libdw8_runtime_full.a" "${FULL_OBJS[@]}"
    ${CC} ${FULL_C_FLAGS} ${LDFLAGS_GC} -rdynamic "${REPO_ROOT}/host_pc/main.c" \
        "${LIFTED_LIB}" \
        "${BUILD_DIR}/libdw8_runtime_full.a" \
        "${FAUDIO_LIB}" \
        -L"${DXVK_DIR}/lib" -Wl,-rpath,"${DXVK_DIR}/lib" -ldxvk_d3d9 \
        ${SDL_LIBS} -lstdc++ \
        "${FFMPEG_DIR}/lib/libavformat.a" \
        "${FFMPEG_DIR}/lib/libavcodec.a" \
        "${FFMPEG_DIR}/lib/libswresample.a" \
        "${FFMPEG_DIR}/lib/libswscale.a" \
        "${FFMPEG_DIR}/lib/libavutil.a" \
        -lpthread -lm -ldl \
        -o "${BUILD_DIR}/dw8_host_full"
    echo "[build_host] Built: ${BUILD_DIR}/dw8_host_full"
fi

echo "[build_host] Done: ${BUILD_DIR}/smoke_test"
