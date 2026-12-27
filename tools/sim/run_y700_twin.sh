#!/usr/bin/env bash
# tools/sim/run_y700_twin.sh
#
# Phase 0..5 4-Layer Y700 Offline Digital Twin runner:
#   - Layer 1: ARM64 ISA gate (check_arm64_isa.sh) + qemu-aarch64 execution
#   - Layer 2: Mesa Lavapipe + VK_LAYER_KHRONOS_validation + DW8_Y700_SIM
#   - Layer 3: Oryon 2+6 topology + io_uring EACCES & <2GiB fault injection
#   - Layer 4: SDK 36 lifecycle / hot-recovery stress
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
GAME_DIR="${1:-/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_RP6_Test/DW8}"

if [[ ! -d "${GAME_DIR}" ]]; then
    GAME_DIR="/mnt/d/BaiduNetdiskDownload/wushuang7/DW8"
fi

echo "======================================================================"
echo "  DW8-Recomp 4-Layer Y700 Offline Digital Twin"
echo "======================================================================"
echo "Repo root: ${REPO_ROOT}"
echo "Game dir:  ${GAME_DIR}"
echo ""

# 1. Build host_pc targets (smoke_test + y700_twin_selftest + optional dw8_host)
echo "[1/4] Building host_pc targets..."
bash "${REPO_ROOT}/host_pc/build_host.sh"

# 2. Run Layer 2/3/4 selftest natively on Lavapipe + Validation Layers
echo "[2/4] Running y700_twin_selftest under Lavapipe + VK_LAYER_KHRONOS_validation..."
LVP_ICD="/usr/share/vulkan/icd.d/lvp_icd.x86_64.json"
if [[ ! -f "${LVP_ICD}" ]]; then
    LVP_ICD="/usr/share/vulkan/icd.d/lvp_icd.json"
fi
PPM_OUT="${REPO_ROOT}/build/host_pc/y700_twin_3040x1904.ppm"
mkdir -p "$(dirname "${PPM_OUT}")"

VK_ICD_FILENAMES="${LVP_ICD}" \
VK_INSTANCE_LAYERS="VK_LAYER_KHRONOS_validation" \
DW8_Y700_SIM=1 \
DW8_Y700_SIM_TOPO=oryon_2p6 \
DW8_Y700_SIM_FAULT_INJECT=io_uring,addr_2gb \
DW8_Y700_SIM_ALLOWLIST="${REPO_ROOT}/tools/sim/y700_vk_allowlist.txt" \
DW8_Y700_SIM_DUMP_FRAME="${PPM_OUT}" \
    "${REPO_ROOT}/build/host_pc/y700_twin_selftest"

# 3. Run host_pc smoke_test if Launch.exe is available
if [[ -f "${GAME_DIR}/Launch.exe" ]]; then
    echo "[3/4] Running host_pc smoke_test..."
    "${REPO_ROOT}/build/host_pc/smoke_test" "${GAME_DIR}/Launch.exe"
else
    echo "[3/4] Skipping smoke_test (Launch.exe not found in ${GAME_DIR})"
fi

# 4. Run Layer 1 AArch64 ISA gate + QEMU execution if lifted archive & Launch.exe exist
LIFTED_ARM64="${REPO_ROOT}/build/android_arm64/libdw8_lifted_arm64.a"
if [[ -f "${LIFTED_ARM64}" && -f "${GAME_DIR}/Launch.exe" ]]; then
    echo "[4/4] Running AArch64 QEMU verification (tools/android/run_arm64_qemu_test.sh)..."
    bash "${REPO_ROOT}/tools/android/run_arm64_qemu_test.sh" "${GAME_DIR}"
else
    echo "[4/4] Skipping full AArch64 QEMU boot (missing ${LIFTED_ARM64} or Launch.exe)"
fi

echo ""
echo "[OK] 4-Layer Y700 Offline Digital Twin baseline checks passed."
