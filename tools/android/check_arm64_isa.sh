#!/usr/bin/env bash
# tools/android/check_arm64_isa.sh
#
# SIGILL gate for the Lenovo Legion Y700 Gen 5 (SM8850P, Oryon 2+6, Adreno 840).
# The device silicon has SVE2, but FEAT_MOPS=0 and FEAT_CSSC=0 on Y700 Gen 5, and
# deployment policy forbids all three: SVE2 is forced off via +nosve, and
# MOPS/CSSC are excluded from -march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve.
#
# Usage: check_arm64_isa.sh FILE...   (FILE = shared library, object, or archive)
set -euo pipefail

SDK_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME}" ]]; then
    NDK_HOME="${ANDROID_NDK_HOME}"
elif [[ -d "${SDK_HOME}/ndk/28.2.13676358" ]]; then
    NDK_HOME="${SDK_HOME}/ndk/28.2.13676358"
else
    NDK_HOME="/opt/android-ndk/current"
fi

if [[ "${DW8_REQUIRE_NDK_28:-0}" == "1" ]]; then
    if [[ ! -f "${NDK_HOME}/source.properties" ]] || ! grep -q "28.2.13676358" "${NDK_HOME}/source.properties"; then
        echo "[ERR] Expected NDK 28.2.13676358 at ${NDK_HOME}"
        exit 1
    fi
fi

OBJDUMP="${DW8_ANDROID_OBJDUMP:-$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-objdump}"
if [[ ! -x "$OBJDUMP" && -x "/usr/bin/llvm-objdump" ]]; then
    OBJDUMP="/usr/bin/llvm-objdump"
fi

if [[ ! -x "$OBJDUMP" ]]; then
    echo "[ERR] llvm-objdump not found at: $OBJDUMP"
    exit 1
fi

if [[ $# -eq 0 ]]; then
    echo "[ERR] usage: $0 FILE..."
    exit 1
fi

fail=0
for f in "$@"; do
    if [[ ! -f "$f" ]]; then
        echo "[ERR] not a file: $f"
        exit 1
    fi
    res="$("$OBJDUMP" -d --no-show-raw-insn "$f" 2>/dev/null | awk '
        /^[[:space:]]*[0-9a-fA-F]+:[[:space:]]+/ {
            has_insn = 1
            line = $0
            sub(/^[[:space:]]*[0-9a-fA-F]+:[[:space:]]+/, "", line)
            sub(/<[^>]*>/, "", line)
            low = tolower(line)
            if (low ~ /(^|[[:space:],])(z[0-9]+|p[0-9]+)\./) {
                n_sve++
                if (samples < 20) { sample[samples++] = $0 }
            } else if (low ~ /^[[:space:]]*(cpyf?|setg?)[pme][a-z0-9]*([[:space:]]|$)/) {
                n_mops++
                if (samples < 20) { sample[samples++] = $0 }
            } else if (low ~ /^[[:space:]]*(abs|cnt|ctz|smax|smin|umax|umin)[[:space:]]+[wx][0-9]+([[:space:],]|$)/) {
                n_cssc++
                if (samples < 20) { sample[samples++] = $0 }
            }
        }
        END {
            printf "%d %d %d %d\n", has_insn+0, n_sve+0, n_mops+0, n_cssc+0
            for (i = 0; i < samples; i++) print sample[i]
        }
    ')"
    counts="$(head -n 1 <<<"$res")"
    read -r has_insn n_sve n_mops n_cssc <<<"$counts"
    if [[ "$has_insn" -eq 0 ]]; then
        echo "[SKIP] $f (no disassembly; ThinLTO bitcode member?)"
        continue
    fi
    if [[ "$n_sve" -gt 0 || "$n_mops" -gt 0 || "$n_cssc" -gt 0 ]]; then
        echo "[FAIL] $f: SVE=$n_sve MOPS=$n_mops CSSC=$n_cssc"
        tail -n +2 <<<"$res"
        fail=1
    else
        echo "[OK]   $f (SVE=0 MOPS=0 CSSC=0)"
    fi
done

if [[ "$fail" -ne 0 ]]; then
    echo "[ERR] SIGILL gate failed: forbidden SVE/MOPS/CSSC instructions present."
    exit 1
fi
echo "[OK] SIGILL gate passed for all inputs."
