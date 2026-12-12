#!/usr/bin/env bash
# tools/build_ffmpeg_x64.sh
#
# Downloads FFmpeg 6.1.2 (if not cached in third_party/) and builds minimal
# LGPL v2.1+ static PIC libraries (WMV3/VC-1 + WMAv2/WMAPro/PCM + ASF + swscale + swresample)
# into build/ffmpeg_x64/{include,lib}.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

FFMPEG_VER="6.1.2"
THIRD_PARTY="${REPO_ROOT}/third_party"
FFMPEG_SRC="${THIRD_PARTY}/ffmpeg"
TARBALL_XZ="${THIRD_PARTY}/ffmpeg-${FFMPEG_VER}.tar.xz"
TARBALL_GZ="${THIRD_PARTY}/ffmpeg-${FFMPEG_VER}.tar.gz"
PREFIX="${REPO_ROOT}/build/ffmpeg_x64"
WORK_DIR="${PREFIX}/work"
JOBS="${DW8_JOBS:-$(nproc)}"

mkdir -p "${THIRD_PARTY}" "${PREFIX}"

if [[ ! -f "${FFMPEG_SRC}/configure" ]]; then
    if [[ ! -s "${TARBALL_XZ}" && ! -s "${TARBALL_GZ}" ]]; then
        echo "[build_ffmpeg_x64] Downloading FFmpeg ${FFMPEG_VER} from ffmpeg.org..."
        if curl -fL --retry 3 --connect-timeout 20 \
            "https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VER}.tar.xz" \
            -o "${TARBALL_XZ}.part"; then
            mv -f "${TARBALL_XZ}.part" "${TARBALL_XZ}"
        else
            rm -f "${TARBALL_XZ}.part"
            echo "[build_ffmpeg_x64] ffmpeg.org failed; trying GitHub mirror..."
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
        echo "[build_ffmpeg_x64] Extracting ${TARBALL_XZ}..."
        tar -xf "${TARBALL_XZ}" -C "${EXTRACT_TMP}"
    else
        echo "[build_ffmpeg_x64] Extracting ${TARBALL_GZ}..."
        tar -xzf "${TARBALL_GZ}" -C "${EXTRACT_TMP}"
    fi
    EXTRACTED_SUB="$(find "${EXTRACT_TMP}" -mindepth 1 -maxdepth 1 -type d | head -n 1)"
    if [[ -z "${EXTRACTED_SUB}" || ! -f "${EXTRACTED_SUB}/configure" ]]; then
        echo "[build_ffmpeg_x64] ERROR: Failed to locate extracted FFmpeg configure script" >&2
        exit 1
    fi
    mv "${EXTRACTED_SUB}" "${FFMPEG_SRC}"
    rm -rf "${EXTRACT_TMP}"
fi

rm -rf "${WORK_DIR}"
mkdir -p "${WORK_DIR}"

YASM_BIN="/opt/android-ndk/current/toolchains/llvm/prebuilt/linux-x86_64/bin/yasm"
ASM_ARG="--disable-x86asm"
if [[ -x "${YASM_BIN}" ]]; then
    ASM_ARG="--x86asmexe=${YASM_BIN}"
fi

echo "[build_ffmpeg_x64] Configuring FFmpeg ${FFMPEG_VER} (out-of-tree) -> ${PREFIX}..."
cd "${WORK_DIR}"
"${FFMPEG_SRC}/configure" \
    --prefix="${PREFIX}" \
    --cc=/usr/bin/clang \
    --cxx=/usr/bin/clang++ \
    --ar=/usr/bin/ar \
    --ranlib=/usr/bin/ranlib \
    --strip=/usr/bin/strip \
    --nm=/usr/bin/nm \
    ${ASM_ARG} \
    --extra-cflags="-O3 -fPIC -ffunction-sections -fdata-sections" \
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

echo "[build_ffmpeg_x64] Building and installing (-j${JOBS})..."
make -j"${JOBS}"
make install

for lib in libavformat.a libavcodec.a libswresample.a libswscale.a libavutil.a; do
    if [[ ! -f "${PREFIX}/lib/${lib}" ]]; then
        echo "[build_ffmpeg_x64] ERROR: Missing expected library ${PREFIX}/lib/${lib}" >&2
        exit 1
    fi
done

echo "[build_ffmpeg_x64] Done:"
ls -lh "${PREFIX}/lib/"*.a
