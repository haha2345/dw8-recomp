#!/usr/bin/env bash
# tools/android/setup_android_ndk.sh
#
# Reproducible installer for Android NDK r27c (Linux x86_64) into WSL2 /opt/android-ndk/current.
# Uses a pre-downloaded zip in third_party/android-ndk-r27c-linux.zip if present (recommended on
# Windows hosts where PowerShell curl.exe downloads faster than WSL2 NAT), or downloads directly.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

NDK_VERSION="r27c"
NDK_DIR_NAME="android-ndk-${NDK_VERSION}"
NDK_ZIP_NAME="${NDK_DIR_NAME}-linux.zip"
NDK_URL="https://dl.google.com/android/repository/${NDK_ZIP_NAME}"
LOCAL_ZIP="${DW8_NDK_ZIP:-$REPO_ROOT/third_party/$NDK_ZIP_NAME}"
INSTALL_BASE="${DW8_NDK_INSTALL_BASE:-/opt/android-ndk}"
TARGET_DIR="${INSTALL_BASE}/${NDK_DIR_NAME}"
CURRENT_LINK="${INSTALL_BASE}/current"
PROFILE_SCRIPT="/etc/profile.d/android-ndk.sh"

SUDO=""
if [[ "${EUID:-$(id -u)}" -ne 0 ]]; then
    SUDO="sudo"
fi

echo "[1/4] Checking for ${NDK_ZIP_NAME}..."
mkdir -p "$(dirname "$LOCAL_ZIP")"
if [[ ! -f "$LOCAL_ZIP" ]]; then
    echo "      Not found locally at $LOCAL_ZIP; downloading from $NDK_URL..."
    echo "      (Tip: on Windows+WSL2, downloading via Windows curl.exe into third_party/ is faster.)"
    curl -fL --retry 3 -o "$LOCAL_ZIP" "$NDK_URL"
else
    echo "      Using local archive: $LOCAL_ZIP ($(stat -c '%s' "$LOCAL_ZIP") bytes)"
fi

echo "[2/4] Extracting ${NDK_ZIP_NAME} into ${INSTALL_BASE}..."
$SUDO mkdir -p "$INSTALL_BASE"
if [[ -x "$TARGET_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang" && "${DW8_NDK_FORCE:-0}" != "1" ]]; then
    echo "      $TARGET_DIR already installed (set DW8_NDK_FORCE=1 to re-extract)."
else
    $SUDO unzip -q -o "$LOCAL_ZIP" -d "$INSTALL_BASE"
fi

echo "[3/4] Updating symlink ${CURRENT_LINK} -> ${TARGET_DIR} and ${PROFILE_SCRIPT}..."
$SUDO ln -sfn "$TARGET_DIR" "$CURRENT_LINK"
$SUDO tee "$PROFILE_SCRIPT" >/dev/null <<'EOF'
export ANDROID_NDK_HOME=/opt/android-ndk/current
export ANDROID_NDK_ROOT=/opt/android-ndk/current
export PATH="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin:$PATH"
EOF
$SUDO chmod 644 "$PROFILE_SCRIPT"

echo "[4/4] Verifying aarch64-linux-android29-clang..."
CLANG_BIN="$CURRENT_LINK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
"$CLANG_BIN" --version
cat "$CURRENT_LINK/source.properties"
echo "[OK] Android NDK ${NDK_VERSION} ready at ${CURRENT_LINK}"
