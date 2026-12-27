#!/usr/bin/env bash
# host_pc/build_y700_sanitizers.sh
#
# Yellow-zone ARM64 weak-memory-model & UB sanitizer verification suite:
#   1. ASan + UBSan (-fsanitize=address,undefined -fno-sanitize-recover=undefined -funsigned-char)
#      -> y700_twin_selftest_asan_ubsan & smoke_test_asan_ubsan
#   2. TSan (-fsanitize=thread -funsigned-char)
#      -> smoke_test_tsan (4-thread VCOMP OpenMP + SpscEncRing weak-ordering race check)
#
# Outputs live strictly in build/host_pc_san/ (never touches build/host_pc/).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SAN_ROOT="${REPO_ROOT}/build/host_pc_san"
mkdir -p "${SAN_ROOT}/asan_ubsan/obj" "${SAN_ROOT}/tsan/obj"

CC="${CC:-/usr/bin/clang}"
CXX="${CXX:-/usr/bin/clang++}"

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

BASE_INC="-I${REPO_ROOT}/runtime/core -I${REPO_ROOT}/runtime/hooks -I${REPO_ROOT}/runtime/sim -I${REPO_ROOT}/runtime/win32 -I${REPO_ROOT}/runtime/d3d9_bridge -I${REPO_ROOT}/runtime/debug"
CXX_INC="${BASE_INC} -I${REPO_ROOT}/runtime/d3d9_bridge/sal_compat -I${REPO_ROOT}/third_party/DirectXMath/Inc"

DEBUG_C_SOURCES=(
    "runtime/debug/dw8_crash_handler.c"
    "runtime/debug/dw8_ring_log.c"
)

build_and_archive() {
    local mode="$1"
    local san_flags="$2"
    local out_dir="${SAN_ROOT}/${mode}"
    local cflags="-std=c11 -O1 -g -fno-omit-frame-pointer -funsigned-char ${san_flags} ${BASE_INC} ${MOD_CFLAGS}"
    local cxxflags="-std=c++20 -O1 -g -fno-omit-frame-pointer -funsigned-char ${san_flags} ${CXX_INC} ${MOD_CXXFLAGS}"
    local objs=()

    echo "[san:${mode}] Compiling C sources..."
    for src in "${C_SOURCES[@]}"; do
        local obj="${out_dir}/obj/$(basename "${src}").o"
        ${CC} ${cflags} -c "${REPO_ROOT}/${src}" -o "${obj}"
        objs+=("${obj}")
    done
    echo "[san:${mode}] Compiling non-x28 debug observability C sources..."
    for src in "${DEBUG_C_SOURCES[@]}"; do
        local obj="${out_dir}/obj/$(basename "${src}").o"
        local extra_w=""
        if [[ "${src}" == "runtime/debug/dw8_crash_handler.c" ]]; then
            extra_w="-Wframe-larger-than=4096"
        fi
        ${CC} ${cflags} ${extra_w} -c "${REPO_ROOT}/${src}" -o "${obj}"
        objs+=("${obj}")
    done
    echo "[san:${mode}] Compiling C++ sources..."
    for src in "${CXX_SOURCES[@]}"; do
        local obj="${out_dir}/obj/$(basename "${src}").o"
        ${CXX} ${cxxflags} -c "${REPO_ROOT}/${src}" -o "${obj}"
        objs+=("${obj}")
    done
    rm -f "${out_dir}/libdw8_runtime_${mode}.a"
    ar rcs "${out_dir}/libdw8_runtime_${mode}.a" "${objs[@]}"
}

# 1. ASan + UBSan
ASAN_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-sanitize=alignment -fno-sanitize=vptr"
build_and_archive "asan_ubsan" "${ASAN_FLAGS}"

ASAN_CFLAGS="-std=c11 -O1 -g -fno-omit-frame-pointer -funsigned-char ${ASAN_FLAGS} ${BASE_INC} ${MOD_CFLAGS}"
echo "[san:asan_ubsan] Compiling & linking y700_twin_selftest_asan_ubsan..."
${CC} ${ASAN_CFLAGS} -c "${REPO_ROOT}/tools/sim/y700_twin_selftest.c" -o "${SAN_ROOT}/asan_ubsan/obj/y700_twin_selftest.c.o"
${CXX} ${ASAN_FLAGS} "${SAN_ROOT}/asan_ubsan/obj/y700_twin_selftest.c.o" \
    "${SAN_ROOT}/asan_ubsan/libdw8_runtime_asan_ubsan.a" \
    -o "${SAN_ROOT}/asan_ubsan/y700_twin_selftest_asan_ubsan" ${MOD_LIBS} -lpthread -lm -ldl -lz

echo "[san:asan_ubsan] Compiling & linking smoke_test_asan_ubsan..."
${CC} ${ASAN_CFLAGS} -c "${REPO_ROOT}/host_pc/smoke_test.c" -o "${SAN_ROOT}/asan_ubsan/obj/smoke_test.c.o"
${CXX} ${ASAN_FLAGS} "${SAN_ROOT}/asan_ubsan/obj/smoke_test.c.o" \
    "${SAN_ROOT}/asan_ubsan/libdw8_runtime_asan_ubsan.a" \
    -o "${SAN_ROOT}/asan_ubsan/smoke_test_asan_ubsan" ${MOD_LIBS} -lpthread -lm -ldl -lz

echo "[san:asan_ubsan] Running y700_twin_selftest_asan_ubsan..."
ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:halt_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
DW8_Y700_SIM=1 \
DW8_Y700_SIM_ALLOWLIST="${REPO_ROOT}/tools/sim/y700_vk_allowlist.txt" \
    "${SAN_ROOT}/asan_ubsan/y700_twin_selftest_asan_ubsan" --no-vk-icd

echo "[san:asan_ubsan] Running smoke_test_asan_ubsan..."
ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:halt_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
DW8_Y700_SIM=1 \
DW8_Y700_SIM_ALLOWLIST="${REPO_ROOT}/tools/sim/y700_vk_allowlist.txt" \
DW8_VCOMP_THREADS=4 \
    "${SAN_ROOT}/asan_ubsan/smoke_test_asan_ubsan"

# 2. TSan (weak-ordering & data-race detection)
TSAN_FLAGS="-fsanitize=thread"
build_and_archive "tsan" "${TSAN_FLAGS}"

TSAN_CFLAGS="-std=c11 -O1 -g -fno-omit-frame-pointer -funsigned-char ${TSAN_FLAGS} ${BASE_INC} ${MOD_CFLAGS}"
echo "[san:tsan] Compiling & linking smoke_test_tsan..."
${CC} ${TSAN_CFLAGS} -c "${REPO_ROOT}/host_pc/smoke_test.c" -o "${SAN_ROOT}/tsan/obj/smoke_test.c.o"
${CXX} ${TSAN_FLAGS} "${SAN_ROOT}/tsan/obj/smoke_test.c.o" \
    "${SAN_ROOT}/tsan/libdw8_runtime_tsan.a" \
    -o "${SAN_ROOT}/tsan/smoke_test_tsan" ${MOD_LIBS} -lpthread -lm -ldl -lz

echo "[san:tsan] Running smoke_test_tsan (4-thread VCOMP + SpscEncRing)..."
TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1:report_thread_leaks=0" \
DW8_Y700_SIM=1 \
DW8_Y700_SIM_ALLOWLIST="${REPO_ROOT}/tools/sim/y700_vk_allowlist.txt" \
DW8_VCOMP_THREADS=4 \
    "${SAN_ROOT}/tsan/smoke_test_tsan"

echo "[build_y700_sanitizers] ALL SANITIZER CHECKS PASSED (ASan+UBSan+TSan = 0 errors)"
