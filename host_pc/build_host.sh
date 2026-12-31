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

JOBS="${JOBS:-$(nproc 2>/dev/null || echo 8)}"

ARCH_BASE_FLAGS=""
ARCH_FLAGS=""
HOST_ARCH="$(uname -m)"
if [[ "${HOST_ARCH}" == "aarch64" || "${HOST_ARCH}" == "arm64" ]]; then
    ARCH_BASE_FLAGS="-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 -gdwarf-4 -gline-tables-only -fno-omit-frame-pointer"
    ARCH_FLAGS="${ARCH_BASE_FLAGS} -ffixed-x28 -DDW8_USE_FIXED_X28=1"
fi

# Auto-detect unified y700-sim-kit for host/WSL2 builds
SIM_KIT_DIR="${Y700_SIM_KIT_DIR:-}"
if [[ -z "${SIM_KIT_DIR}" ]]; then
    for cand in \
        "${HOME}/workspace/y700-sim-kit" \
        "${REPO_ROOT}/../y700-sim-kit" \
        "/mnt/d/BaiduNetdiskDownload/y700_universal_sim_kit_bundle/y700-sim-kit"; do
        if [[ -f "${cand}/include/y700_sim.h" && -f "${cand}/build/liby700_sim.a" ]]; then
            SIM_KIT_DIR="${cand}"
            break
        fi
    done
fi

SIM_KIT_CFLAGS=""
SIM_KIT_LIBS=""
USE_SIM_KIT=0
if [[ -n "${SIM_KIT_DIR}" && -f "${SIM_KIT_DIR}/include/y700_sim.h" && -f "${SIM_KIT_DIR}/build/liby700_sim.a" ]]; then
    USE_SIM_KIT=1
    SIM_KIT_CFLAGS="-DDW8_USE_Y700_SIM_KIT=1 -I${SIM_KIT_DIR}/include"
    SIM_KIT_LIBS="${SIM_KIT_DIR}/build/liby700_sim.a"
    echo "[build_host] Linked unified y700-sim-kit: ${SIM_KIT_DIR}"
else
    echo "[build_host] y700-sim-kit not found; using bundled runtime/sim/y700_sim.c"
fi

# Single global test automation macro (RT-C08): Host defaults to 1, overridable via DW8_TEST_AUTOMATION=0.
DW8_TEST_AUTOMATION="${DW8_TEST_AUTOMATION:-1}"
if [[ "${DW8_TEST_AUTOMATION}" != "0" && "${DW8_TEST_AUTOMATION}" != "1" ]]; then
    echo "[build_host] ERROR: DW8_TEST_AUTOMATION must be 0 or 1 (got '${DW8_TEST_AUTOMATION}')" >&2
    exit 1
fi
echo "[build_host] DW8_TEST_AUTOMATION=${DW8_TEST_AUTOMATION}"

HOST_OPT="${DW8_HOST_OPT:--O3}"
COMMON_INC="-I${REPO_ROOT}/runtime/core -I${REPO_ROOT}/runtime/hooks -I${REPO_ROOT}/runtime/sim -I${REPO_ROOT}/runtime/win32 -I${REPO_ROOT}/runtime/d3d9_bridge -I${REPO_ROOT}/runtime/debug"
CFLAGS="-std=c11 ${HOST_OPT} ${ARCH_FLAGS} -DDW8_TEST_AUTOMATION=${DW8_TEST_AUTOMATION} -g -fno-omit-frame-pointer -ffunction-sections -fdata-sections -Wall -Wextra ${SIM_KIT_CFLAGS} ${COMMON_INC}"
CFLAGS_NO_X28="-std=c11 ${HOST_OPT} ${ARCH_BASE_FLAGS} -DDW8_TEST_AUTOMATION=${DW8_TEST_AUTOMATION} -g -fno-omit-frame-pointer -ffunction-sections -fdata-sections -Wall -Wextra ${SIM_KIT_CFLAGS} ${COMMON_INC}"
CXXFLAGS="-std=c++20 ${HOST_OPT} ${ARCH_FLAGS} -DDW8_TEST_AUTOMATION=${DW8_TEST_AUTOMATION} -g -fno-omit-frame-pointer -ffunction-sections -fdata-sections -Wall -Wextra ${SIM_KIT_CFLAGS} ${COMMON_INC} -I${REPO_ROOT}/runtime/d3d9_bridge/sal_compat -I${REPO_ROOT}/third_party/DirectXMath/Inc"
LDFLAGS_GC="-Wl,--gc-sections"

C_SOURCES=(
    "runtime/core/mem.c"
    "runtime/core/dispatch.c"
    "runtime/core/pe_loader.c"
    "runtime/hooks/dw8_hooks.c"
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
if [[ ${USE_SIM_KIT} -eq 0 ]]; then
    C_SOURCES+=("runtime/sim/y700_sim.c")
fi

CXX_SOURCES=(
    "runtime/d3d9_bridge/d3dx9_math.cpp"
    "runtime/d3d9_bridge/d3dx9_c_bridge.cpp"
)

MOD_C_SOURCES=()
MOD_CXX_SOURCES=()
MOD_CFLAGS=""
MOD_CXXFLAGS=""
MOD_LIBS=""

for m in 1 2 3 4; do
    mod_file="${REPO_ROOT}/host_pc/modules.d/m${m}.sh"
    if [[ -f "${mod_file}" ]]; then
        # shellcheck disable=SC1090
        source "${mod_file}"
    fi
done

C_SOURCES+=("${MOD_C_SOURCES[@]}")
CXX_SOURCES+=("${MOD_CXX_SOURCES[@]}")
CFLAGS="${CFLAGS} ${MOD_CFLAGS}"
CXXFLAGS="${CXXFLAGS} ${MOD_CXXFLAGS}"

compile_batch_parallel() {
    local obj_dir="$1"
    local c_flags="$2"
    local cxx_flags="$3"
    shift 3
    local n_c="$1"
    shift
    local -a c_srcs=("${@:1:$n_c}")
    local -a cxx_srcs=("${@:$((n_c + 1))}")
    local -a pids=()
    local -a objs=()
    local running=0
    local failed=0

    mkdir -p "${obj_dir}"

    for src in "${c_srcs[@]}"; do
        local obj="${obj_dir}/$(basename "${src}").o"
        objs+=("${obj}")
        ${CC} ${c_flags} -c "${REPO_ROOT}/${src}" -o "${obj}" &
        pids+=($!)
        running=$((running + 1))
        if [[ ${running} -ge ${JOBS} ]]; then
            if ! wait "${pids[0]}"; then failed=1; fi
            pids=("${pids[@]:1}")
            running=$((running - 1))
        fi
    done

    for src in "${cxx_srcs[@]}"; do
        local obj="${obj_dir}/$(basename "${src}").o"
        objs+=("${obj}")
        ${CXX} ${cxx_flags} -c "${REPO_ROOT}/${src}" -o "${obj}" &
        pids+=($!)
        running=$((running + 1))
        if [[ ${running} -ge ${JOBS} ]]; then
            if ! wait "${pids[0]}"; then failed=1; fi
            pids=("${pids[@]:1}")
            running=$((running - 1))
        fi
    done

    for pid in "${pids[@]}"; do
        if ! wait "${pid}"; then failed=1; fi
    done
    if [[ ${failed} -ne 0 ]]; then
        echo "[build_host] ERROR: parallel compile failed in ${obj_dir}" >&2
        exit 1
    fi
    COMPILED_OBJS=("${objs[@]}")
}

echo "[build_host] Compiling runtime (${#C_SOURCES[@]} C + ${#CXX_SOURCES[@]} C++) with -j${JOBS}..."
compile_batch_parallel "${BUILD_DIR}/obj" "${CFLAGS}" "${CXXFLAGS}" "${#C_SOURCES[@]}" "${C_SOURCES[@]}" "${CXX_SOURCES[@]}"

echo "[build_host] Compiling non-x28 debug observability objects..."
DEBUG_C_SOURCES=(
    "runtime/debug/dw8_crash_handler.c"
    "runtime/debug/dw8_ring_log.c"
)
DEBUG_OBJS=()
for src in "${DEBUG_C_SOURCES[@]}"; do
    obj="${BUILD_DIR}/obj/$(basename "${src}").o"
    extra_w=""
    if [[ "${src}" == "runtime/debug/dw8_crash_handler.c" ]]; then
        extra_w="-Wframe-larger-than=4096"
    fi
    ${CC} ${CFLAGS_NO_X28} ${extra_w} -c "${REPO_ROOT}/${src}" -o "${obj}"
    DEBUG_OBJS+=("${obj}")
done
rm -f "${BUILD_DIR}/libdw8_debug_obs.a"
ar rcs "${BUILD_DIR}/libdw8_debug_obs.a" "${DEBUG_OBJS[@]}"

echo "[build_host] Archiving ${BUILD_DIR}/libdw8_runtime.a..."
rm -f "${BUILD_DIR}/libdw8_runtime.a"
ar rcs "${BUILD_DIR}/libdw8_runtime.a" "${COMPILED_OBJS[@]}"

HOST_DET_OBJ=""
if [[ "${DW8_TEST_AUTOMATION}" == "1" ]]; then
    ${CC} ${CFLAGS} -c "${REPO_ROOT}/host_pc/dw8_det_runtime.c" -o "${BUILD_DIR}/obj/dw8_det_runtime.c.o"
    ${CC} ${CFLAGS} -c "${REPO_ROOT}/host_pc/dw8_mem_scan.c" -o "${BUILD_DIR}/obj/dw8_mem_scan.c.o"
    ${CC} ${CFLAGS} -c "${REPO_ROOT}/host_pc/dw8_nav_bot.c" -o "${BUILD_DIR}/obj/dw8_nav_bot.c.o"
    ${CC} ${CFLAGS} -c "${REPO_ROOT}/host_pc/dw8_test_bot.c" -o "${BUILD_DIR}/obj/dw8_test_bot.c.o"
    ${CC} ${CFLAGS} -c "${REPO_ROOT}/host_pc/dw8_combat_bot.c" -o "${BUILD_DIR}/obj/dw8_combat_bot.c.o"
    HOST_DET_OBJ="${BUILD_DIR}/obj/dw8_det_runtime.c.o ${BUILD_DIR}/obj/dw8_mem_scan.c.o ${BUILD_DIR}/obj/dw8_nav_bot.c.o ${BUILD_DIR}/obj/dw8_test_bot.c.o ${BUILD_DIR}/obj/dw8_combat_bot.c.o"
fi

echo "[build_host] Building smoke_test..."
${CC} ${CFLAGS} ${LDFLAGS_GC} "${REPO_ROOT}/host_pc/smoke_test.c" ${HOST_DET_OBJ} \
    "${BUILD_DIR}/libdw8_runtime.a" "${BUILD_DIR}/libdw8_debug_obs.a" ${SIM_KIT_LIBS} \
    -o "${BUILD_DIR}/smoke_test" ${MOD_LIBS} -lstdc++ -lpthread -lm -ldl -lz

echo "[build_host] Building y700_twin_selftest..."
${CC} ${CFLAGS} -funsigned-char ${LDFLAGS_GC} "${REPO_ROOT}/tools/sim/y700_twin_selftest.c" ${HOST_DET_OBJ} \
    "${BUILD_DIR}/libdw8_runtime.a" "${BUILD_DIR}/libdw8_debug_obs.a" ${SIM_KIT_LIBS} \
    -o "${BUILD_DIR}/y700_twin_selftest" ${MOD_LIBS} -lstdc++ -lpthread -lm -ldl -lz

LIFTED_WRAP_FLAGS="-Wl,--wrap=L_008AEFA0 -Wl,--wrap=L_008B0500 -Wl,--wrap=L_0086BBF0 -Wl,--wrap=L_0086BAF0 -Wl,--wrap=L_0086BA50 -Wl,--wrap=L_0083B450 -Wl,--wrap=L_008B8410 -Wl,--wrap=L_008B8C00 -Wl,--wrap=L_0086BC90 -Wl,--wrap=L_008A89A0"
if [[ "${DW8_TEST_AUTOMATION}" == "1" ]]; then
    LIFTED_WRAP_FLAGS="${LIFTED_WRAP_FLAGS} -Wl,--wrap=L_00901580"
fi
LIFTED_LIB="${REPO_ROOT}/build/lifted/libdw8_lifted.a"
if [[ -f "${LIFTED_LIB}" ]]; then
    echo "[build_host] Found ${LIFTED_LIB}; building dw8_host..."
    ${CC} ${CFLAGS} ${LDFLAGS_GC} ${LIFTED_WRAP_FLAGS} -rdynamic "${REPO_ROOT}/host_pc/main.c" ${HOST_DET_OBJ} \
        "${LIFTED_LIB}" \
        "${BUILD_DIR}/libdw8_runtime.a" "${BUILD_DIR}/libdw8_debug_obs.a" ${SIM_KIT_LIBS} \
        -o "${BUILD_DIR}/dw8_host" ${MOD_LIBS} -lstdc++ -lpthread -lm -ldl -lz
    echo "[build_host] Built: ${BUILD_DIR}/dw8_host"
else
    echo "[build_host] Note: ${LIFTED_LIB} not present yet (skipping dw8_host link; smoke_test ready)"
fi

# Optional offline x86-64 pixel-reference baseline (dxvk-native + FAudio + SDL2 + FFmpeg)
DXVK_DIR="${REPO_ROOT}/build/dxvk_native_x64"
FAUDIO_SRC="${REPO_ROOT}/third_party/FAudio/src/FAudio_platform_sdl2.c"
FAUDIO_LIB="${REPO_ROOT}/build/faudio_x64/libFAudio.a"
FFMPEG_DIR="${REPO_ROOT}/build/ffmpeg_x64"
if [[ -f "${FAUDIO_SRC}" && ( ! -f "${FAUDIO_LIB}" || "${FAUDIO_SRC}" -nt "${FAUDIO_LIB}" ) ]]; then
    echo "[build_host] FAudio x64 missing or older than ${FAUDIO_SRC}; running tools/build_faudio.sh..."
    bash "${REPO_ROOT}/tools/build_faudio.sh"
fi
if [[ -f "${FAUDIO_LIB}" ]]; then
    if ! strings "${FAUDIO_LIB}" | grep -q "DW8_AUDIO_QUANTUM"; then
        echo "[build_host] ERROR: ${FAUDIO_LIB} missing DW8_AUDIO_QUANTUM (stale libFAudio.a)!" >&2
        exit 1
    fi
fi
if [[ -f "${LIFTED_LIB}" && -f "${DXVK_DIR}/lib/libdxvk_d3d9.so" && -f "${FAUDIO_LIB}" ]]; then
    if [[ ! -f "${FFMPEG_DIR}/lib/libavcodec.a" ]]; then
        echo "[build_host] FFmpeg x64 not built yet; running tools/build_ffmpeg_x64.sh..."
        bash "${REPO_ROOT}/tools/build_ffmpeg_x64.sh"
    fi
    SDL_CFLAGS="$(sdl2-config --cflags)"
    SDL_LIBS="$(sdl2-config --libs)"

    if [[ "${DW8_SKIP_DXVK_FULL:-0}" != "1" ]]; then
        echo "[build_host] Building offline reference dw8_host_full (-j${JOBS})..."
        FULL_DEFS="-DDW8_ENABLE_DXVK_NATIVE -DDW8_ENABLE_FAUDIO -DDW8_ENABLE_SDL2 -DDW8_ENABLE_FFMPEG"
        FULL_C_FLAGS="${CFLAGS} -funsigned-char ${FULL_DEFS} ${SDL_CFLAGS} -I${REPO_ROOT}/third_party/FAudio/include -I${FFMPEG_DIR}/include"
        FULL_CXX_FLAGS="${CXXFLAGS} -funsigned-char ${FULL_DEFS} ${SDL_CFLAGS} -I${REPO_ROOT}/runtime/core -I${REPO_ROOT}/runtime/win32 -I${DXVK_DIR}/include/dxvk -I${FFMPEG_DIR}/include"

        FULL_C_SOURCES=(
            "${C_SOURCES[@]}"
            "runtime/audio/faudio_backend.c"
            "runtime/input/sdl_input_backend.c"
        )
        FULL_CXX_SOURCES=(
            "${CXX_SOURCES[@]}"
            "runtime/d3d9_bridge/dxvk_backend.cpp"
        )
        compile_batch_parallel "${BUILD_DIR}/obj_full" "${FULL_C_FLAGS}" "${FULL_CXX_FLAGS}" "${#FULL_C_SOURCES[@]}" "${FULL_C_SOURCES[@]}" "${FULL_CXX_SOURCES[@]}"
        rm -f "${BUILD_DIR}/libdw8_runtime_full.a"
        ar rcs "${BUILD_DIR}/libdw8_runtime_full.a" "${COMPILED_OBJS[@]}"
        HOST_DET_FULL_OBJ=""
        if [[ "${DW8_TEST_AUTOMATION}" == "1" ]]; then
            ${CC} ${FULL_C_FLAGS} -c "${REPO_ROOT}/host_pc/dw8_det_runtime.c" -o "${BUILD_DIR}/obj_full/dw8_det_runtime.c.o"
            ${CC} ${FULL_C_FLAGS} -c "${REPO_ROOT}/host_pc/dw8_mem_scan.c" -o "${BUILD_DIR}/obj_full/dw8_mem_scan.c.o"
            ${CC} ${FULL_C_FLAGS} -c "${REPO_ROOT}/host_pc/dw8_nav_bot.c" -o "${BUILD_DIR}/obj_full/dw8_nav_bot.c.o"
            ${CC} ${FULL_C_FLAGS} -c "${REPO_ROOT}/host_pc/dw8_test_bot.c" -o "${BUILD_DIR}/obj_full/dw8_test_bot.c.o"
            ${CC} ${FULL_C_FLAGS} -c "${REPO_ROOT}/host_pc/dw8_combat_bot.c" -o "${BUILD_DIR}/obj_full/dw8_combat_bot.c.o"
            HOST_DET_FULL_OBJ="${BUILD_DIR}/obj_full/dw8_det_runtime.c.o ${BUILD_DIR}/obj_full/dw8_mem_scan.c.o ${BUILD_DIR}/obj_full/dw8_nav_bot.c.o ${BUILD_DIR}/obj_full/dw8_test_bot.c.o ${BUILD_DIR}/obj_full/dw8_combat_bot.c.o"
        fi
        ${CC} ${FULL_C_FLAGS} ${LDFLAGS_GC} ${LIFTED_WRAP_FLAGS} -rdynamic "${REPO_ROOT}/host_pc/main.c" ${HOST_DET_FULL_OBJ} \
            "${LIFTED_LIB}" \
            "${BUILD_DIR}/libdw8_runtime_full.a" \
            "${BUILD_DIR}/libdw8_debug_obs.a" \
            ${SIM_KIT_LIBS} \
            "${FAUDIO_LIB}" \
            -L"${DXVK_DIR}/lib" -Wl,-rpath,"${DXVK_DIR}/lib" -ldxvk_d3d9 \
            ${SDL_LIBS} -lstdc++ \
            "${FFMPEG_DIR}/lib/libavformat.a" \
            "${FFMPEG_DIR}/lib/libavcodec.a" \
            "${FFMPEG_DIR}/lib/libswresample.a" \
            "${FFMPEG_DIR}/lib/libswscale.a" \
            "${FFMPEG_DIR}/lib/libavutil.a" \
            ${MOD_LIBS} -lpthread -lm -ldl -lz \
            -o "${BUILD_DIR}/dw8_host_full"
        echo "[build_host] Built: ${BUILD_DIR}/dw8_host_full"
    fi

    # Y700 production-stack simulation host (vk_adreno + ktgl_hook + FAudio + SDL2 + FFmpeg + y700-sim-kit, NO dxvk-native)
    echo "[build_host] Building Y700 production-stack simulator dw8_host_y700 (-j${JOBS})..."
    Y700_DEFS="-DDW8_ENABLE_FAUDIO -DDW8_ENABLE_SDL2 -DDW8_ENABLE_FFMPEG"
    Y700_C_FLAGS="${CFLAGS} -funsigned-char ${Y700_DEFS} ${SDL_CFLAGS} -I${REPO_ROOT}/third_party/FAudio/include -I${FFMPEG_DIR}/include"
    Y700_CXX_FLAGS="${CXXFLAGS} -funsigned-char ${Y700_DEFS} ${SDL_CFLAGS} -I${REPO_ROOT}/runtime/core -I${REPO_ROOT}/runtime/win32 -I${FFMPEG_DIR}/include"
    Y700_C_SOURCES=(
        "${C_SOURCES[@]}"
        "runtime/audio/faudio_backend.c"
        "runtime/input/sdl_input_backend.c"
    )
    Y700_CXX_SOURCES=(
        "${CXX_SOURCES[@]}"
    )
    compile_batch_parallel "${BUILD_DIR}/obj_y700" "${Y700_C_FLAGS}" "${Y700_CXX_FLAGS}" "${#Y700_C_SOURCES[@]}" "${Y700_C_SOURCES[@]}" "${Y700_CXX_SOURCES[@]}"
    rm -f "${BUILD_DIR}/libdw8_runtime_y700.a"
    ar rcs "${BUILD_DIR}/libdw8_runtime_y700.a" "${COMPILED_OBJS[@]}"
    HOST_DET_Y700_OBJ=""
    if [[ "${DW8_TEST_AUTOMATION}" == "1" ]]; then
        ${CC} ${Y700_C_FLAGS} -c "${REPO_ROOT}/host_pc/dw8_det_runtime.c" -o "${BUILD_DIR}/obj_y700/dw8_det_runtime.c.o"
        ${CC} ${Y700_C_FLAGS} -c "${REPO_ROOT}/host_pc/dw8_mem_scan.c" -o "${BUILD_DIR}/obj_y700/dw8_mem_scan.c.o"
        ${CC} ${Y700_C_FLAGS} -c "${REPO_ROOT}/host_pc/dw8_nav_bot.c" -o "${BUILD_DIR}/obj_y700/dw8_nav_bot.c.o"
        ${CC} ${Y700_C_FLAGS} -c "${REPO_ROOT}/host_pc/dw8_test_bot.c" -o "${BUILD_DIR}/obj_y700/dw8_test_bot.c.o"
        ${CC} ${Y700_C_FLAGS} -c "${REPO_ROOT}/host_pc/dw8_combat_bot.c" -o "${BUILD_DIR}/obj_y700/dw8_combat_bot.c.o"
        HOST_DET_Y700_OBJ="${BUILD_DIR}/obj_y700/dw8_det_runtime.c.o ${BUILD_DIR}/obj_y700/dw8_mem_scan.c.o ${BUILD_DIR}/obj_y700/dw8_nav_bot.c.o ${BUILD_DIR}/obj_y700/dw8_test_bot.c.o ${BUILD_DIR}/obj_y700/dw8_combat_bot.c.o"
    fi
    # Force-pull archive members satisfying Phase A weak hooks from vk_adreno/shims
    PHASE_A_FORCE_SYMS="-Wl,-u,dw8_atomic_write_file -Wl,-u,dw8_android_acquire_window_for_present -Wl,-u,dw8_watchdog_heartbeat -Wl,-u,dw8_crash_register_vk_breadcrumbs -Wl,-u,dw8_hitch_record"
    ${CC} ${Y700_C_FLAGS} ${LDFLAGS_GC} ${LIFTED_WRAP_FLAGS} -rdynamic ${PHASE_A_FORCE_SYMS} "${REPO_ROOT}/host_pc/main.c" ${HOST_DET_Y700_OBJ} \
        "${LIFTED_LIB}" \
        "${BUILD_DIR}/libdw8_runtime_y700.a" \
        "${BUILD_DIR}/libdw8_debug_obs.a" \
        ${SIM_KIT_LIBS} \
        "${FAUDIO_LIB}" \
        ${SDL_LIBS} -lstdc++ \
        "${FFMPEG_DIR}/lib/libavformat.a" \
        "${FFMPEG_DIR}/lib/libavcodec.a" \
        "${FFMPEG_DIR}/lib/libswresample.a" \
        "${FFMPEG_DIR}/lib/libswscale.a" \
        "${FFMPEG_DIR}/lib/libavutil.a" \
        ${MOD_LIBS} -lpthread -lm -ldl -lz \
        -o "${BUILD_DIR}/dw8_host_y700"
    echo "[build_host] Built: ${BUILD_DIR}/dw8_host_y700"

    echo "[build_host] Verifying Phase A strong symbols in dw8_host_y700..."
    NM_OUT="$(nm "${BUILD_DIR}/dw8_host_y700")"
    for sym in \
        dw8_atomic_write_file \
        dw8_android_acquire_window_for_present \
        dw8_watchdog_heartbeat \
        dw8_crash_register_vk_breadcrumbs \
        dw8_hitch_record; do
        if ! grep -qE " [Tt] ${sym}\$" <<<"${NM_OUT}"; then
            echo "[build_host] ERROR: Phase A symbol '${sym}' is NOT a strong defined symbol in dw8_host_y700!" >&2
            exit 1
        fi
        if grep -qE " [wU] ${sym}\$" <<<"${NM_OUT}"; then
            echo "[build_host] ERROR: Phase A symbol '${sym}' is still weak/unresolved in dw8_host_y700!" >&2
            exit 1
        fi
    done
    echo "[build_host] Strong symbol gate PASS (5/5 Phase A hooks resolved in dw8_host_y700)"
fi

echo "[build_host] Done: ${BUILD_DIR}/smoke_test"
