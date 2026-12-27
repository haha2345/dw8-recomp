#!/usr/bin/env bash
# tests/acceptance/verify_clean_baseline.sh
#
# Black-box clean-baseline & Gate-1 toolchain/binary audit for dw8-recomp (Y700 Gen 5).
# Checks:
#   1. Zero RP6 / Turnip / adrenotools / deploy_rp6 artifacts
#   2. NDK 28.2.13676358 + Android SDK 36 + VK_LAYER_KHRONOS_validation
#   3. DT_NEEDED of libdw8recomp.so (libvulkan.so present; zero libdxvk_d3d9.so / libhook_impl.so)
#      and APK contents + signature
#   4. check_arm64_isa.sh (SVE=0 MOPS=0 CSSC=0) on all built ARM64 ELF/.so/.a artifacts
#   5. 0 RECOMP_TODO across all 25,901 .text functions in generated/chunks/
#
# Usage:
#   verify_clean_baseline.sh [--stage0 | --gate1]
#     --stage0 : allow unbuilt libdw8recomp.so / APK / ARM64 archives (reports PENDING)
#     --gate1  : (default) fail if any Gate-1 deliverable is missing or fails
set -euo pipefail

MODE="gate1"
if [[ "${1:-}" == "--stage0" ]]; then
    MODE="stage0"
elif [[ "${1:-}" == "--gate1" || -z "${1:-}" ]]; then
    MODE="gate1"
else
    echo "Usage: $0 [--stage0 | --gate1]" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

PASS=0
FAIL=0
PENDING=0

ok()      { PASS=$((PASS + 1)); echo "[PASS] $*"; }
fail()    { FAIL=$((FAIL + 1)); echo "[FAIL] $*" >&2; }
pending() { PENDING=$((PENDING + 1)); echo "[PENDING] $*"; }

echo "=== DW8-Recomp Clean Baseline & Binary Audit (mode=${MODE}) ==="
echo "Repo: ${REPO_ROOT}"
echo ""

# ---------------------------------------------------------------------------
# 1. Zero RP6 / Turnip / adrenotools / deploy_rp6 artifacts
# ---------------------------------------------------------------------------
RP6_FILES="$(find "${REPO_ROOT}/android" "${REPO_ROOT}/tools" "${REPO_ROOT}/runtime" "${REPO_ROOT}/host_pc" \
    \( -iname '*turnip*' -o -iname '*adrenotools*' -o -iname '*deploy_rp6*' -o -iname '*adreno_driver*' -o -iname '*rp6_glyphs*' -o -iname '*dw8_rp6*' \) \
    2>/dev/null || true)"
if [[ -n "${RP6_FILES}" ]]; then
    fail "RP6/Turnip/adrenotools legacy files still present:"
    printf '%s\n' "${RP6_FILES}" >&2
else
    ok "Zero RP6/Turnip/adrenotools/deploy_rp6 files in android/, tools/, runtime/, host_pc/"
fi

# Check active build/source files for accidental Turnip/adrenotools/RP6 references
# (ignore negative-guard grep assertions that explicitly forbid those names)
RP6_REFS="$(grep -rnE 'libadrenotools|adreno_driver|deploy_rp6|Turnip_.*\.zip|rp6_glyphs|dw8_rp6_release\.jks' \
    "${REPO_ROOT}/CMakeLists.txt" \
    "${REPO_ROOT}/android/app/build.gradle.kts" \
    "${REPO_ROOT}/android/app/src/main/cpp/CMakeLists.txt" \
    "${REPO_ROOT}/android/app/src/main/AndroidManifest.xml" \
    "${REPO_ROOT}/tools/android/build_apk.sh" \
    "${REPO_ROOT}/host_pc/build_host.sh" 2>/dev/null | \
    grep -vE 'grep -[a-zA-Z]*E.*(libdxvk_d3d9|libadrenotools|adrenotools|turnip)' || true)"
if [[ -n "${RP6_REFS}" ]]; then
    fail "Legacy RP6/Turnip/adrenotools references found in build/manifest files:"
    printf '%s\n' "${RP6_REFS}" >&2
else
    ok "Zero RP6/Turnip/adrenotools references in CMakeLists/Gradle/Manifest/build scripts"
fi

# ---------------------------------------------------------------------------
# 2. NDK 28.2.13676358 + Android SDK 36 + VK_LAYER_KHRONOS_validation
# ---------------------------------------------------------------------------
SDK_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME}" ]]; then
    NDK_HOME="${ANDROID_NDK_HOME}"
elif [[ -d "${SDK_HOME}/ndk/28.2.13676358" ]]; then
    NDK_HOME="${SDK_HOME}/ndk/28.2.13676358"
else
    NDK_HOME="/opt/android-ndk/current"
fi

if [[ -f "${NDK_HOME}/source.properties" ]] && grep -q "28.2.13676358" "${NDK_HOME}/source.properties"; then
    ok "NDK 28.2.13676358 present at ${NDK_HOME}"
else
    fail "NDK 28.2.13676358 missing (checked ${NDK_HOME})"
fi

CLANG29="${NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
if [[ -x "${CLANG29}" ]]; then
    ok "NDK compiler aarch64-linux-android29-clang present"
else
    fail "Missing aarch64-linux-android29-clang at ${CLANG29}"
fi

SDK36_OK=1
for f in \
    "${SDK_HOME}/platforms/android-36/android.jar" \
    "${SDK_HOME}/build-tools/36.0.0/aapt2" \
    "${SDK_HOME}/build-tools/36.0.0/d8" \
    "${SDK_HOME}/build-tools/36.0.0/zipalign" \
    "${SDK_HOME}/build-tools/36.0.0/apksigner"; do
    if [[ ! -e "$f" ]]; then
        fail "Missing SDK 36 artifact: $f"
        SDK36_OK=0
    fi
done
if [[ "${SDK36_OK}" -eq 1 ]]; then
    ok "Android SDK 36 platform + build-tools 36.0.0 complete"
fi

if grep -q 'compileSdk = 36' "${REPO_ROOT}/android/app/build.gradle.kts" && \
   grep -q 'targetSdk = 36' "${REPO_ROOT}/android/app/build.gradle.kts" && \
   grep -q 'ndkVersion = "28.2.13676358"' "${REPO_ROOT}/android/app/build.gradle.kts"; then
    ok "build.gradle.kts specifies compileSdk=36, targetSdk=36, ndkVersion=28.2.13676358"
else
    fail "build.gradle.kts SDK/NDK versions do not match Y700 baseline"
fi

VVL_FOUND=0
if command -v vulkaninfo >/dev/null 2>&1; then
    if vulkaninfo --summary 2>/dev/null | grep -q "VK_LAYER_KHRONOS_validation" || \
       vulkaninfo 2>/dev/null | grep -q "VK_LAYER_KHRONOS_validation"; then
        VVL_FOUND=1
    fi
fi
if [[ "${VVL_FOUND}" -eq 0 ]]; then
    for p in /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json \
             /etc/vulkan/explicit_layer.d/VkLayer_khronos_validation.json; do
        if [[ -f "$p" ]]; then
            VVL_FOUND=1
            break
        fi
    done
fi
if [[ "${VVL_FOUND}" -eq 1 ]]; then
    ok "VK_LAYER_KHRONOS_validation available"
else
    fail "VK_LAYER_KHRONOS_validation not installed (install vulkan-validationlayers)"
fi

# ---------------------------------------------------------------------------
# 3. DT_NEEDED audit on libdw8recomp.so and APK inspection
# ---------------------------------------------------------------------------
READELF_BIN="${NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"
if [[ ! -x "${READELF_BIN}" ]] && command -v llvm-readelf >/dev/null 2>&1; then
    READELF_BIN="$(command -v llvm-readelf)"
fi

LIB_SO="${REPO_ROOT}/build/android_arm64/cmake_arm64/libdw8recomp.so"
if [[ -f "${LIB_SO}" ]]; then
    NEEDED="$("${READELF_BIN}" -d "${LIB_SO}" | grep NEEDED || true)"
    if grep -q "libvulkan\.so" <<<"${NEEDED}"; then
        ok "libdw8recomp.so DT_NEEDED contains libvulkan.so"
    else
        fail "libdw8recomp.so DT_NEEDED missing libvulkan.so"
    fi
    if grep -qE "libdxvk_d3d9\.so|libhook_impl\.so|libadrenotools" <<<"${NEEDED}"; then
        fail "libdw8recomp.so DT_NEEDED contains forbidden RP6/DXVK library"
    else
        ok "libdw8recomp.so DT_NEEDED clean (zero libdxvk_d3d9.so / libhook_impl.so / libadrenotools)"
    fi
else
    if [[ "${MODE}" == "stage0" ]]; then
        pending "libdw8recomp.so not yet built (${LIB_SO})"
    else
        fail "Gate-1 missing libdw8recomp.so (${LIB_SO})"
    fi
fi

APK_PATH="${REPO_ROOT}/build/android_arm64/dw8-recomp-y700.apk"
if [[ -f "${APK_PATH}" ]]; then
    APK_LIST="$(unzip -l "${APK_PATH}")"
    if grep -q "lib/arm64-v8a/libdw8recomp\.so" <<<"${APK_LIST}"; then
        ok "APK contains lib/arm64-v8a/libdw8recomp.so"
    else
        fail "APK missing lib/arm64-v8a/libdw8recomp.so"
    fi
    if grep -qiE "libdxvk_d3d9\.so|libhook_impl\.so|turnip|adrenotools|Launch\.exe|LINKDATA|\.dpk" <<<"${APK_LIST}"; then
        fail "APK contains forbidden RP6/DXVK/Turnip or commercial game asset entries"
    else
        ok "APK clean (zero libdxvk_d3d9.so / libhook_impl.so / Turnip / game assets)"
    fi
    if "${SDK_HOME}/build-tools/36.0.0/apksigner" verify --verbose "${APK_PATH}" >/dev/null 2>&1; then
        ok "APK signature verified (apksigner verify)"
    else
        fail "APK signature verification failed (${APK_PATH})"
    fi
    # Extract .so files from APK into temp dir to verify DT_NEEDED + ISA directly on packaged libs
    TMP_APK_SO="$(mktemp -d)"
    unzip -q -o -j "${APK_PATH}" "lib/arm64-v8a/*.so" -d "${TMP_APK_SO}" || true
    if [[ -f "${TMP_APK_SO}/libdw8recomp.so" ]]; then
        APK_NEEDED="$("${READELF_BIN}" -d "${TMP_APK_SO}/libdw8recomp.so" | grep NEEDED || true)"
        if grep -q "libvulkan\.so" <<<"${APK_NEEDED}" && \
           ! grep -qE "libdxvk_d3d9\.so|libhook_impl\.so|libadrenotools" <<<"${APK_NEEDED}"; then
            ok "Packaged APK libdw8recomp.so DT_NEEDED verified"
        else
            fail "Packaged APK libdw8recomp.so DT_NEEDED invalid"
        fi
    fi
    if compgen -G "${TMP_APK_SO}/*.so" >/dev/null; then
        if ANDROID_NDK_HOME="${NDK_HOME}" DW8_REQUIRE_NDK_28=1 \
           bash "${REPO_ROOT}/tools/android/check_arm64_isa.sh" "${TMP_APK_SO}"/*.so >/dev/null; then
            ok "Packaged APK lib/arm64-v8a/*.so passed check_arm64_isa.sh (SVE=0 MOPS=0 CSSC=0)"
        else
            fail "Packaged APK lib/arm64-v8a/*.so failed check_arm64_isa.sh"
        fi
    fi
    rm -rf "${TMP_APK_SO}"
else
    if [[ "${MODE}" == "stage0" ]]; then
        pending "Y700 APK not yet built (${APK_PATH})"
    else
        fail "Gate-1 missing Y700 APK (${APK_PATH})"
    fi
fi

# ---------------------------------------------------------------------------
# 4. ARM64 ISA gate (SVE=0 MOPS=0 CSSC=0) on any built ARM64 artifacts
# ---------------------------------------------------------------------------
ARM64_ARTIFACTS=()
for cand in \
    "${REPO_ROOT}/build/android_arm64/cmake_arm64/libdw8recomp.so" \
    "${REPO_ROOT}/build/android_arm64/sdl2/lib/libSDL2.so" \
    "${REPO_ROOT}/build/android_arm64/libdw8_lifted_arm64.a" \
    "${REPO_ROOT}/build/android_arm64/faudio/libFAudio.a" \
    "${REPO_ROOT}/build/android_arm64/smoke_test_arm64" \
    "${REPO_ROOT}/build/android_arm64/dw8_pgo_harness_arm64"; do
    if [[ -f "${cand}" ]]; then
        ARM64_ARTIFACTS+=("${cand}")
    fi
done

if [[ "${#ARM64_ARTIFACTS[@]}" -gt 0 ]]; then
    if ANDROID_NDK_HOME="${NDK_HOME}" DW8_REQUIRE_NDK_28=1 \
       bash "${REPO_ROOT}/tools/android/check_arm64_isa.sh" "${ARM64_ARTIFACTS[@]}"; then
        ok "All ${#ARM64_ARTIFACTS[@]} built ARM64 artifact(s) passed check_arm64_isa.sh (SVE=0 MOPS=0 CSSC=0)"
    else
        fail "check_arm64_isa.sh failed on built ARM64 artifacts"
    fi
else
    if [[ "${MODE}" == "stage0" ]]; then
        pending "No ARM64 binaries built yet under build/android_arm64/"
    else
        fail "Gate-1 found zero ARM64 artifacts under build/android_arm64/"
    fi
fi

# ---------------------------------------------------------------------------
# 5. Lifter completeness: 0 RECOMP_TODO across all 25,901 .text functions
# ---------------------------------------------------------------------------
CHUNKS_DIR="${REPO_ROOT}/generated/chunks"
if compgen -G "${CHUNKS_DIR}/dw8_chunk_*.c" >/dev/null; then
    TODO_COUNT="$( { grep -ch "RECOMP_TODO(" "${CHUNKS_DIR}"/dw8_chunk_*.c || true; } | awk '{s+=$1} END{print s+0}' )"
    FUNC_DEFS="$( { grep -chE '^void L_[0-9A-Fa-f]+\(CPU \*' "${CHUNKS_DIR}"/dw8_chunk_*.c || true; } | awk '{s+=$1} END{print s+0}' )"
    if [[ "${TODO_COUNT}" -eq 0 ]]; then
        ok "RECOMP_TODO count across generated/chunks/dw8_chunk_*.c == 0"
    else
        fail "RECOMP_TODO count == ${TODO_COUNT} (expected 0)"
    fi
    if [[ "${FUNC_DEFS}" -ge 25901 ]]; then
        ok "Unique lifted .text functions == ${FUNC_DEFS} (>= 25,901)"
    else
        fail "Lifted .text function count == ${FUNC_DEFS} (< 25,901)"
    fi
else
    fail "Missing generated/chunks/dw8_chunk_*.c"
fi

echo ""
echo "=== Baseline Audit Summary: PASS=${PASS} FAIL=${FAIL} PENDING=${PENDING} ==="
if [[ "${FAIL}" -ne 0 ]]; then
    exit 1
fi
if [[ "${MODE}" == "gate1" && "${PENDING}" -ne 0 ]]; then
    exit 1
fi
exit 0
