#!/usr/bin/env bash
# tools/android/build_faudio_arm64.sh
#
# Cross-compiles FAudio (third_party/FAudio) as a static PIC library fo
# Android arm64-v8a (android-29) against our cross-compiled ARM64 SDL2.
#
# Output:
#   build/android_arm64/faudio/libFAudio.a
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

SDK_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME}" ]]; then
    NDK_HOME="${ANDROID_NDK_HOME}"
elif [[ -d "${SDK_HOME}/ndk/28.2.13676358" ]]; then
    NDK_HOME="${SDK_HOME}/ndk/28.2.13676358"
else
    NDK_HOME="/opt/android-ndk/current"
fi
if [[ ! -f "$NDK_HOME/source.properties" ]] || ! grep -q "28.2.13676358" "$NDK_HOME/source.properties"; then
    echo "[ERR] Expected Android NDK 28.2.13676358 at $NDK_HOME"
    exit 1
fi
TOOLCHAIN_CMAKE="$NDK_HOME/build/cmake/android.toolchain.cmake"
READELF_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"
NM_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm"

FAUDIO_SRC="$REPO_ROOT/third_party/FAudio"
SDL2_PREFIX="$REPO_ROOT/build/android_arm64/sdl2"
BUILD_DIR="$REPO_ROOT/build/android_arm64/faudio"
JOBS="${DW8_JOBS:-16}"

if [[ ! -f "$TOOLCHAIN_CMAKE" ]]; then
    echo "[ERR] Android NDK toolchain not found: $TOOLCHAIN_CMAKE"
    exit 1
fi

if [[ ! -f "$FAUDIO_SRC/CMakeLists.txt" ]]; then
    echo "[ERR] FAudio source not found: $FAUDIO_SRC"
    exit 1
fi

if [[ ! -f "$SDL2_PREFIX/lib/libSDL2.so" || ! -f "$SDL2_PREFIX/include/SDL2/SDL.h" ]]; then
    echo "[ERR] ARM64 SDL2 not found in $SDL2_PREFIX; run tools/android/build_sdl2_arm64.sh first."
    exit 1
fi

echo "=== Cross-Compiling FAudio for Android arm64-v8a (android-29) ==="
echo "NDK:    $NDK_HOME"
echo "Source: $FAUDIO_SRC"
echo "SDL2:   $SDL2_PREFIX"
echo "Build:  $BUILD_DIR"
echo ""

# Idempotently patch upstream FAudio concurrency hazard caught by Android 13 Scudo:
# 1) FAudio_INTERNAL_DecodeBuffers cached `dst = voice->audio->decoded_audio + ...` BEFORE
#    start_buffer(), which unlocks audio->sourceLock during OnBufferStart — allowing a concurrent
#    CreateSourceVoice() -> resize_decoded_audio_buffer() -> realloc() to move decoded_audio
#    and turn `dst` into a dangling pointer (use-after-realloc -> Scudo chunk header corruption).
# 2) Pre-allocate decoded_audio to 32768 floats (128 KiB) instead of 1 float in FAudio_Initialize
#    so mid-gameplay source voice creation never needs to realloc decoded_audio.
python3 - "$FAUDIO_SRC/src/FAudio_internal.c" "$FAUDIO_SRC/src/FAudio.c" <<'PY'
import sys
from pathlib import Path

internal_c = Path(sys.argv[1])
faudio_c = Path(sys.argv[2])

def patch(path: Path, marker: str, old: str, new: str) -> None:
    raw = path.read_bytes()
    nl = "\r\n" if b"\r\n" in raw else "\n"
    text = raw.decode("utf-8").replace("\r\n", "\n")
    if marker in text:
        print(f"[INFO] Already patched ({marker}): {path.name}")
        return
    if old not in text:
        raise RuntimeError(f"Pattern not found for {marker} in {path}")
    text = text.replace(old, new, 1)
    path.write_bytes(text.replace("\n", nl).encode("utf-8"))
    print(f"[OK] Patched ({marker}): {path.name}")

patch(
    internal_c,
    "DW8_FAUDIO_RELOAD_DST_AFTER_START_BUFFER",
    """\twhile (decoded < *toDecode && voice->src.queued_buffer_count)
\t{
\t\tfloat *dst = voice->audio->decoded_audio + (decoded * voice->src.format->nChannels);
\t\tstruct queued_buffer *buffer = &voice->src.queued_buffers[0];
\t\tuint32_t decode_count;

\t\ttry_collect_unaligned_data(voice);

\t\t/* Start-of-buffer behavior */
\t\tstart_buffer(voice, buffer);""",
    """\twhile (decoded < *toDecode && voice->src.queued_buffer_count)
\t{
\t\tfloat *dst;
\t\tstruct queued_buffer *buffer = &voice->src.queued_buffers[0];
\t\tuint32_t decode_count;

\t\ttry_collect_unaligned_data(voice);

\t\t/* Start-of-buffer behavior (may temporarily unlock sourceLock/bufferLock!) */
\t\tstart_buffer(voice, buffer);

\t\t/* DW8_FAUDIO_RELOAD_DST_AFTER_START_BUFFER: reload after lock re-acquire */
\t\tif (!voice->src.queued_buffer_count)
\t\t\tbreak;
\t\tbuffer = &voice->src.queued_buffers[0];
\t\tdst = voice->audio->decoded_audio + (decoded * voice->src.format->nChannels);""",
)

patch(
    faudio_c,
    "DW8_FAUDIO_PREALLOC_DECODE_BUF",
    """\t/* FIXME: This is lazy... */
\taudio->decoded_audio = (float*) audio->pMalloc(sizeof(float));
\taudio->resampled_audio = (float*) audio->pMalloc(sizeof(float));
\taudio->decodeSamples = 1;
\taudio->resampleSamples = 1;""",
    """\t/* DW8_FAUDIO_PREALLOC_DECODE_BUF: pre-size scratch buffers to avoid mid-stream realloc */
\taudio->decodeSamples = 32768;
\taudio->resampleSamples = 32768;
\taudio->decoded_audio = (float*) audio->pMalloc(sizeof(float) * audio->decodeSamples);
\taudio->resampled_audio = (float*) audio->pMalloc(sizeof(float) * audio->resampleSamples);""",
)
PY

rm -rf "$BUILD_DIR"
mkdir -p "$BUILD_DIR"

cmake -G Ninja \
    -S "$FAUDIO_SRC" \
    -B "$BUILD_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN_CMAKE" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_shared \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_C_FLAGS="-O3 -fPIC -march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4" \
    -DBUILD_SHARED_LIBS=OFF \
    -DBUILD_SDL3=OFF \
    -DBUILD_TESTS=OFF \
    -DBUILD_UTILS=OFF \
    -DXNASONG=OFF \
    -DFAUDIO_INSTALL=OFF \
    -DSDL2_INCLUDE_DIRS="$SDL2_PREFIX/include/SDL2" \
    -DSDL2_LIBRARIES="$SDL2_PREFIX/lib/libSDL2.so"

cmake --build "$BUILD_DIR" -j "$JOBS"

FAUDIO_A="$BUILD_DIR/libFAudio.a"
if [[ ! -f "$FAUDIO_A" ]]; then
    echo "[ERR] Expected static library not found: $FAUDIO_A"
    exit 1
fi

echo ""
echo "=== Verifying ARM64 ELF & NEON Symbols in libFAudio.a ==="
AARCH64_COUNT="$("$READELF_BIN" -h "$FAUDIO_A" | grep -c "Machine:.*AArch64" || true)"
NON_AARCH64="$("$READELF_BIN" -h "$FAUDIO_A" | grep "Machine:" | grep -cv "AArch64" || true)"
if [[ "$AARCH64_COUNT" -eq 0 || "$NON_AARCH64" -ne 0 ]]; then
    echo "[ERR] ELF verification failed (AArch64=$AARCH64_COUNT, non-AArch64=$NON_AARCH64)"
    exit 1
fi

NEON_SYMS="$("$NM_BIN" --defined-only "$FAUDIO_A" | grep -i "NEON" || true)"
NEON_COUNT="$(printf '%s\n' "$NEON_SYMS" | grep -c . || true)"
if [[ "$NEON_COUNT" -eq 0 ]]; then
    echo "[ERR] No NEON SIMD symbols found in $FAUDIO_A (expected HAVE_NEON_INTRINSICS=1)!"
    exit 1
fi

echo "NEON SIMD symbols found ($NEON_COUNT):"
printf '%s\n' "$NEON_SYMS" | head -n 15

echo ""
echo "=== Running ARM64 ISA Gate (Zero SVE/MOPS/CSSC) ==="
DW8_REQUIRE_NDK_28=1 ANDROID_NDK_HOME="$NDK_HOME" bash "$SCRIPT_DIR/check_arm64_isa.sh" "$FAUDIO_A"

echo ""
echo "[OK] FAudio Android arm64-v8a build succeeded:"
ls -lh "$FAUDIO_A"
echo "     AArch64 objects: $AARCH64_COUNT"
echo "     NEON symbols:    $NEON_COUNT"
