#!/usr/bin/env bash
# tools/android/build_ffmpeg_arm64.sh
#
# Cross-compiles minimal LGPL v2.1+ FFmpeg 6.1.2 static PIC libraries fo
# Android arm64-v8a (android-29) into build/android_arm64/ffmpeg/{include,lib}.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

SDK_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME}" ]]; then
    NDK_HOME="${ANDROID_NDK_HOME}"
elif [[ -d "${SDK_HOME}/ndk/28.2.13676358" ]]; then
    NDK_HOME="${SDK_HOME}/ndk/28.2.13676358"
else
    NDK_HOME="/opt/android-ndk/current"
fi
if [[ ! -f "${NDK_HOME}/source.properties" ]] || ! grep -q "28.2.13676358" "${NDK_HOME}/source.properties"; then
    echo "[build_ffmpeg_arm64] ERROR: Expected Android NDK 28.2.13676358 at ${NDK_HOME}" >&2
    exit 1
fi
TOOLCHAIN_BIN="${NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin"
CC_BIN="${TOOLCHAIN_BIN}/aarch64-linux-android29-clang"
CXX_BIN="${TOOLCHAIN_BIN}/aarch64-linux-android29-clang++"
AR_BIN="${TOOLCHAIN_BIN}/llvm-ar"
RANLIB_BIN="${TOOLCHAIN_BIN}/llvm-ranlib"
STRIP_BIN="${TOOLCHAIN_BIN}/llvm-strip"
NM_BIN="${TOOLCHAIN_BIN}/llvm-nm"
READELF_BIN="${TOOLCHAIN_BIN}/llvm-readelf"

FFMPEG_VER="6.1.2"
THIRD_PARTY="${REPO_ROOT}/third_party"
FFMPEG_SRC="${THIRD_PARTY}/ffmpeg"
TARBALL_XZ="${THIRD_PARTY}/ffmpeg-${FFMPEG_VER}.tar.xz"
TARBALL_GZ="${THIRD_PARTY}/ffmpeg-${FFMPEG_VER}.tar.gz"
PREFIX="${REPO_ROOT}/build/android_arm64/ffmpeg"
WORK_DIR="${PREFIX}/work"
JOBS="${DW8_JOBS:-16}"

for req in "${CC_BIN}" "${CXX_BIN}" "${AR_BIN}" "${RANLIB_BIN}" "${STRIP_BIN}" "${NM_BIN}" "${READELF_BIN}"; do
    if [[ ! -x "${req}" ]]; then
        echo "[build_ffmpeg_arm64] ERROR: Missing NDK tool: ${req}" >&2
        exit 1
    fi
done

mkdir -p "${THIRD_PARTY}" "${PREFIX}"

if [[ ! -f "${FFMPEG_SRC}/configure" ]]; then
    if [[ ! -s "${TARBALL_XZ}" && ! -s "${TARBALL_GZ}" ]]; then
        echo "[build_ffmpeg_arm64] Downloading FFmpeg ${FFMPEG_VER} from ffmpeg.org..."
        if curl -fL --retry 3 --connect-timeout 20 \
            "https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VER}.tar.xz" \
            -o "${TARBALL_XZ}.part"; then
            mv -f "${TARBALL_XZ}.part" "${TARBALL_XZ}"
        else
            rm -f "${TARBALL_XZ}.part"
            echo "[build_ffmpeg_arm64] ffmpeg.org failed; trying GitHub mirror..."
            curl -fL --retry 3 --connect-timeout 20 \
                "https://codeload.github.com/FFmpeg/FFmpeg/tar.gz/refs/tags/n${FFMPEG_VER}" \
                -o "${TARBALL_GZ}.part"
            mv -f "${TARBALL_GZ}.part" "${TARBALL_GZ}"
        fi
    fi

    EXTRACT_TMP="${THIRD_PARTY}/.ffmpeg_extract_tmp"
    rm -rf "${EXTRACT_TMP}" "${FFMPEG_SRC}"
    mkdir -p "${EXTRACT_TMP}"
    if [[ -s "${TARBALL_XZ}" ]]; then
        echo "[build_ffmpeg_arm64] Extracting ${TARBALL_XZ}..."
        tar -xf "${TARBALL_XZ}" -C "${EXTRACT_TMP}"
    else
        echo "[build_ffmpeg_arm64] Extracting ${TARBALL_GZ}..."
        tar -xzf "${TARBALL_GZ}" -C "${EXTRACT_TMP}"
    fi
    EXTRACTED_SUB="$(find "${EXTRACT_TMP}" -mindepth 1 -maxdepth 1 -type d | head -n 1)"
    if [[ -z "${EXTRACTED_SUB}" || ! -f "${EXTRACTED_SUB}/configure" ]]; then
        echo "[build_ffmpeg_arm64] ERROR: Failed to locate extracted FFmpeg configure script" >&2
        exit 1
    fi
    mv "${EXTRACTED_SUB}" "${FFMPEG_SRC}"
    rm -rf "${EXTRACT_TMP}"
fi

rm -rf "${WORK_DIR}"
mkdir -p "${WORK_DIR}"

echo "[build_ffmpeg_arm64] Configuring FFmpeg ${FFMPEG_VER} for Android arm64-v8a -> ${PREFIX}..."
cd "${WORK_DIR}"
"${FFMPEG_SRC}/configure" \
    --prefix="${PREFIX}" \
    --enable-cross-compile \
    --arch=aarch64 \
    --cpu=armv8.2-a \
    --target-os=android \
    --enable-neon \
    --enable-asm \
    --cc="${CC_BIN}" \
    --cxx="${CXX_BIN}" \
    --ar="${AR_BIN}" \
    --ranlib="${RANLIB_BIN}" \
    --strip="${STRIP_BIN}" \
    --nm="${NM_BIN}" \
    --extra-cflags="-O3 -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4" \
    --enable-static \
    --disable-shared \
    --enable-pic \
    --disable-programs \
    --disable-doc \
    --disable-avdevice \
    --disable-postproc \
    --disable-avfilter \
    --disable-network \
    --disable-autodetect \
    --disable-zlib \
    --disable-bzlib \
    --disable-lzma \
    --disable-iconv \
    --disable-everything \
    --enable-pthreads \
    --enable-swscale \
    --enable-swresample \
    --enable-protocol=file \
    --enable-demuxer=asf \
    --enable-parser=vc1 \
    --enable-decoder=wmv3,vc1,wmav2,wmapro,pcm_s16le

echo "[build_ffmpeg_arm64] Building and installing (-j${JOBS})..."
make -j"${JOBS}"
make install

echo ""
echo "=== Verifying AArch64 ELF64 objects in FFmpeg static archives ==="
for lib in libavformat.a libavcodec.a libswresample.a libswscale.a libavutil.a; do
    ARCHIVE="${PREFIX}/lib/${lib}"
    if [[ ! -f "${ARCHIVE}" ]]; then
        echo "[build_ffmpeg_arm64] ERROR: Missing expected library ${ARCHIVE}" >&2
        exit 1
    fi
    AARCH64_COUNT="$("${READELF_BIN}" -h "${ARCHIVE}" | grep -c "Machine:.*AArch64" || true)"
    NON_AARCH64="$("${READELF_BIN}" -h "${ARCHIVE}" | grep "Machine:" | grep -cv "AArch64" || true)"
    ELF64_COUNT="$("${READELF_BIN}" -h "${ARCHIVE}" | grep -c "Class:.*ELF64" || true)"
    if [[ "${AARCH64_COUNT}" -eq 0 || "${NON_AARCH64}" -ne 0 || "${ELF64_COUNT}" -ne "${AARCH64_COUNT}" ]]; then
        echo "[build_ffmpeg_arm64] ERROR: ELF verification failed for ${lib} (AArch64=${AARCH64_COUNT}, ELF64=${ELF64_COUNT}, non-AArch64=${NON_AARCH64})" >&2
        exit 1
    fi
    echo "  [OK] ${lib}: ${AARCH64_COUNT} AArch64 ELF64 objects"
done

echo ""
echo "=== Running ARM64 ISA Gate (Zero SVE/MOPS/CSSC) ==="
DW8_REQUIRE_NDK_28=1 ANDROID_NDK_HOME="${NDK_HOME}" bash "${SCRIPT_DIR}/check_arm64_isa.sh" \
    "${PREFIX}/lib/libavformat.a" \
    "${PREFIX}/lib/libavcodec.a" \
    "${PREFIX}/lib/libswresample.a" \
    "${PREFIX}/lib/libswscale.a" \
    "${PREFIX}/lib/libavutil.a"

echo "[build_ffmpeg_arm64] Done:"
ls -lh "${PREFIX}/lib/"*.a
