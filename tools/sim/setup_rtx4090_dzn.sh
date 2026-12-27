#!/usr/bin/env bash
# tools/sim/setup_rtx4090_dzn.sh
#
# Installs user-space Mesa 26.3.3 Dozen (dzn) Vulkan ICD into
# ~/.local/dw8_dzn_rtx4090 so dw8_host_y700 renders natively on the host
# NVIDIA GeForce RTX 4090 via WSL2 /dev/dxg + libd3d12.so (zero root required).
set -euo pipefail

DEST="${HOME}/.local/dw8_dzn_rtx4090"
LIB_DIR="${DEST}/lib"
ICD_JSON="${DEST}/dzn_icd.json"
WORK="$(mktemp -d)"
trap 'rm -rf "${WORK}"' EXIT

mkdir -p "${LIB_DIR}"

if [[ ! -f "${LIB_DIR}/libvulkan_dzn.so" || ! -f "${LIB_DIR}/libspirv_to_dxil.so" || ! -e "${LIB_DIR}/libdisplay-info.so.1" ]]; then
    echo "[dzn] Downloading Mesa 26.3.3 kisak-mesa + libdisplay-info1 into user-space..."
    cd "${WORK}"
    apt-get download libdisplay-info1 >/dev/null 2>&1 || \
        curl -fsSL "$(apt-get --print-uris download libdisplay-info1 | awk -F"'" '{print $2}' | head -n1)" -o libdisplay-info1.deb
    curl -fsSL "https://ppa.launchpadcontent.net/kisak/kisak-mesa/ubuntu/pool/main/m/mesa/mesa-vulkan-drivers_26.3.3~kisak1~n_amd64.deb" -o mesa-vulkan-drivers.deb

    mkdir -p "${WORK}/ex"
    for deb in "${WORK}"/*.deb; do
        dpkg-deb -x "${deb}" "${WORK}/ex"
    done

    cp -av "${WORK}/ex/usr/lib/x86_64-linux-gnu/libvulkan_dzn.so" "${LIB_DIR}/"
    cp -av "${WORK}/ex/usr/lib/x86_64-linux-gnu/libspirv_to_dxil.so" "${LIB_DIR}/"
    cp -av "${WORK}/ex/usr/lib/x86_64-linux-gnu/libdisplay-info.so"* "${LIB_DIR}/"
fi

cat > "${ICD_JSON}" <<EOF
{
    "file_format_version": "1.0.0",
    "ICD": {
        "library_path": "${LIB_DIR}/libvulkan_dzn.so",
        "api_version": "1.4.303"
    }
}
EOF

echo "[dzn] Verifying Vulkan enumeration via RTX 4090 Dozen ICD..."
LD_LIBRARY_PATH="${LIB_DIR}:/usr/lib/wsl/lib${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}" \
MESA_VK_IGNORE_CONFORMANCE_WARNING=1 \
VK_ICD_FILENAMES="${ICD_JSON}" \
vulkaninfo --summary 2>&1 | grep -E "GPU0:|deviceName|driverName|driverInfo|deviceType" | head -n 10

echo "[dzn] Installed persistently at ${DEST}"
echo "  ICD: ${ICD_JSON}"
echo "  LIB: ${LIB_DIR}"
