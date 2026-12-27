#!/usr/bin/env bash
# tools/android/setup_android_ndk.sh
#
# Provision Android NDK r28c (28.2.13676358), platforms;android-36, and
# build-tools;36.0.0 for Lenovo Legion Y700 Gen 5 (arm64-v8a) builds, and
# link /opt/android-ndk/current -> $ANDROID_SDK_ROOT/ndk/28.2.13676358.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

NDK_REV="r28c"
NDK_PKG_VER="28.2.13676358"
ANDROID_PLATFORM_PKG="platforms;android-36"
BUILD_TOOLS_PKG="build-tools;36.0.0"
BUILD_TOOLS_VER="36.0.0"
PLATFORM_VER="android-36"

SDK_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
SDKMANAGER="${SDK_HOME}/cmdline-tools/latest/bin/sdkmanager"
INSTALL_BASE="${DW8_NDK_INSTALL_BASE:-/opt/android-ndk}"
SDK_NDK_DIR="${SDK_HOME}/ndk/${NDK_PKG_VER}"
LOCAL_ZIP="${DW8_NDK_ZIP:-$REPO_ROOT/third_party/android-ndk-${NDK_REV}-linux.zip}"
CURRENT_LINK="${INSTALL_BASE}/current"
PROFILE_SCRIPT="/etc/profile.d/android-ndk.sh"

SUDO=""
if [[ "${EUID:-$(id -u)}" -ne 0 ]]; then
    if command -v sudo >/dev/null 2>&1 && sudo -n true 2>/dev/null; then
        SUDO="sudo"
    fi
fi

echo "[1/4] Provisioning NDK ${NDK_PKG_VER} (${NDK_REV}), ${ANDROID_PLATFORM_PKG}, ${BUILD_TOOLS_PKG}..."
if [[ -x "${SDK_NDK_DIR}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang" && \
      -f "${SDK_HOME}/platforms/${PLATFORM_VER}/android.jar" && \
      -x "${SDK_HOME}/build-tools/${BUILD_TOOLS_VER}/apksigner" && \
      "${DW8_NDK_FORCE:-0}" != "1" ]]; then
    echo "      Already installed under ${SDK_HOME}."
elif [[ -x "${SDKMANAGER}" ]]; then
    yes | "${SDKMANAGER}" --sdk_root="${SDK_HOME}" \
        "ndk;${NDK_PKG_VER}" "${ANDROID_PLATFORM_PKG}" "${BUILD_TOOLS_PKG}"
elif [[ -f "${LOCAL_ZIP}" ]]; then
    echo "      Using local NDK archive: ${LOCAL_ZIP}"
    mkdir -p "${SDK_HOME}/ndk"
    unzip -q -o "${LOCAL_ZIP}" -d "${SDK_HOME}/ndk"
    if [[ -d "${SDK_HOME}/ndk/android-ndk-${NDK_REV}" && ! -e "${SDK_NDK_DIR}" ]]; then
        mv "${SDK_HOME}/ndk/android-ndk-${NDK_REV}" "${SDK_NDK_DIR}"
    fi
else
    echo "[ERR] Neither ${SDKMANAGER} nor ${LOCAL_ZIP} found."
    exit 1
fi

echo "[2/4] Updating symlink ${CURRENT_LINK} -> ${SDK_NDK_DIR}..."
if [[ -w "$(dirname "${CURRENT_LINK}")" || -n "${SUDO}" || "${EUID:-$(id -u)}" -eq 0 ]]; then
    $SUDO mkdir -p "${INSTALL_BASE}"
    $SUDO ln -sfn "${SDK_NDK_DIR}" "${CURRENT_LINK}"
    $SUDO tee "${PROFILE_SCRIPT}" >/dev/null <<EOF
export ANDROID_HOME=${SDK_HOME}
export ANDROID_SDK_ROOT=${SDK_HOME}
export ANDROID_NDK_HOME=${CURRENT_LINK}
export ANDROID_NDK_ROOT=${CURRENT_LINK}
export PATH="\$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin:\$PATH"
EOF
    $SUDO chmod 644 "${PROFILE_SCRIPT}"
else
    echo "[WARN] No root/sudo permission to update ${CURRENT_LINK}; set ANDROID_NDK_HOME=${SDK_NDK_DIR}"
fi

echo "[3/4] Verifying NDK ${NDK_PKG_VER} & SDK 36 artifacts..."
CLANG_BIN="${SDK_NDK_DIR}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
if [[ ! -x "${CLANG_BIN}" ]]; then
    echo "[ERR] Missing ${CLANG_BIN}"
    exit 1
fi
"${CLANG_BIN}" --version | head -n 3
cat "${SDK_NDK_DIR}/source.properties"

for req in \
    "${SDK_HOME}/platforms/${PLATFORM_VER}/android.jar" \
    "${SDK_HOME}/build-tools/${BUILD_TOOLS_VER}/aapt2" \
    "${SDK_HOME}/build-tools/${BUILD_TOOLS_VER}/d8" \
    "${SDK_HOME}/build-tools/${BUILD_TOOLS_VER}/zipalign" \
    "${SDK_HOME}/build-tools/${BUILD_TOOLS_VER}/apksigner"; do
    if [[ ! -e "${req}" ]]; then
        echo "[ERR] Missing SDK 36 artifact: ${req}"
        exit 1
    fi
done

echo "[4/4] Checking Vulkan Validation Layers..."
if command -v vulkaninfo >/dev/null 2>&1; then
    if vulkaninfo --summary 2>/dev/null | grep -q "VK_LAYER_KHRONOS_validation"; then
        echo "      [OK] VK_LAYER_KHRONOS_validation detected"
    else
        echo "      [WARN] VK_LAYER_KHRONOS_validation not found in vulkaninfo (install vulkan-validationlayers)"
    fi
fi

echo "[OK] Android NDK ${NDK_PKG_VER} (${NDK_REV}) + SDK ${PLATFORM_VER} + build-tools ${BUILD_TOOLS_VER} ready."
