#!/usr/bin/env bash
# tools/android/fetch_turnip_drivers.sh
#
# Fetches and verifies the recommended Mesa Turnip AdrenoTools driver packages for
# Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740, arm64-v8a) into android/drivers/ (gitignored).
#
# Note: On Windows + WSL2 NAT, running Windows PowerShell curl.exe to download into
# android\drivers\ is significantly faster than downloading inside WSL2. This script
# skips existing files whose SHA-256 matches the pinned hash.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
OUT_DIR="${DW8_DRIVERS_DIR:-$REPO_ROOT/android/drivers}"
mkdir -p "$OUT_DIR"

# Pinned Adreno 740 Turnip releases from K11MCH1/AdrenoToolsDrivers
# 1. Stable v25.x baseline (Mesa Turnip v25.3.0-R11, Vulkan 1.4.328, vulkan.ad07xx.so)
V25_FILE="Turnip_v25.3.0_R11.zip"
V25_URL="https://github.com/K11MCH1/AdrenoToolsDrivers/releases/download/v25.3.0-rc.11/${V25_FILE}"
V25_SHA256="0452bdd5e966ca94b58ba7c489db3648df6715d862e38cfa939ec62625293b40"

# 2. Latest v26.x release supporting Adreno 740 (Mesa Turnip v26.0.0-R8, Vulkan 1.4.335, vulkan.ad07xx.so)
V26_FILE="Turnip_v26.0.0_R8.zip"
V26_URL="https://github.com/K11MCH1/AdrenoToolsDrivers/releases/download/v26.0.0-rc08/${V26_FILE}"
V26_SHA256="e634db0f929e2205e95511c769071817d0390180ec72c8e690bc76375e813715"

fetch_and_verify() {
    local filename="$1"
    local url="$2"
    local expected_sha="$3"
    local dest="$OUT_DIR/$filename"

    if [[ -f "$dest" ]]; then
        local actual_sha
        actual_sha="$(sha256sum "$dest" | awk '{print $1}')"
        if [[ "$actual_sha" == "$expected_sha" ]]; then
            echo "[OK] $filename already present and verified (SHA-256: $actual_sha)"
            return 0
        fi
        echo "[WARN] $filename checksum mismatch ($actual_sha != $expected_sha); re-downloading..."
    fi

    echo "[DL] $filename <- $url"
    curl -fL --retry 3 --retry-delay 2 -o "$dest" "$url"

    local actual_sha
    actual_sha="$(sha256sum "$dest" | awk '{print $1}')"
    if [[ "$actual_sha" != "$expected_sha" ]]; then
        echo "[ERR] SHA-256 mismatch for $filename!"
        echo "      expected: $expected_sha"
        echo "      actual:   $actual_sha"
        exit 1
    fi
    echo "[OK] Verified $filename ($(stat -c '%s' "$dest") bytes, SHA-256: $actual_sha)"
}

fetch_and_verify "$V25_FILE" "$V25_URL" "$V25_SHA256"
fetch_and_verify "$V26_FILE" "$V26_URL" "$V26_SHA256"

echo ""
echo "All recommended Adreno 740 Turnip drivers are ready in: $OUT_DIR"
