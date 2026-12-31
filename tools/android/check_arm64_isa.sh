#!/usr/bin/env bash
# tools/android/check_arm64_isa.sh
#
# SIGILL gate for the Lenovo Legion Y700 Gen 5 (SM8850P, Oryon 2+6, Adreno 840).
# Delegates streaming disassembly scanning to tools/android/check_arm64_isa.py.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

SDK_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME}" ]]; then
    NDK_HOME="${ANDROID_NDK_HOME}"
elif [[ -d "${SDK_HOME}/ndk/28.2.13676358" ]]; then
    NDK_HOME="${SDK_HOME}/ndk/28.2.13676358"
else
    NDK_HOME="/opt/android-ndk/current"
fi

EXTRA_ARGS=()
if [[ "${DW8_REQUIRE_NDK_28:-0}" == "1" ]]; then
    EXTRA_ARGS+=(--require-ndk-28 --ndk-home "$NDK_HOME")
fi

OBJDUMP="${DW8_ANDROID_OBJDUMP:-$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-objdump}"
if [[ ! -x "$OBJDUMP" && -x "/usr/bin/llvm-objdump" ]]; then
    OBJDUMP="/usr/bin/llvm-objdump"
fi
if [[ -x "$OBJDUMP" ]]; then
    EXTRA_ARGS+=(--objdump "$OBJDUMP")
fi

exec python3 "$SCRIPT_DIR/check_arm64_isa.py" "${EXTRA_ARGS[@]}" "$@"
