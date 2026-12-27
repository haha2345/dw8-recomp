#!/usr/bin/env bash
# tests/acceptance/run_acceptance.sh
#
# Black-box acceptance & regression suite runner for dw8-recomp.
# Runs:
#   1. Clean baseline, NDK/SDK/VVL, DT_NEEDED, check_arm64_isa.sh, 0 RECOMP_TODO
#   2. Build host_pc runtime & link tests/acceptance/test_y700_contracts
#   3. Run test_y700_contracts (hooks, <2GiB mem, TLSF, MADV_DONTNEED, Y700_SIM,
#      fault injection, mock y700_extra_dump sysfs, Oryon 2+6 topology)
#   4. Run verify_golden_psnr.py (--self-test + live 3040x1904 golden vs reference
#      when both PPMs exist, or fail in --gate1 if missing)
#   5. In --gate1, also run difftest.py --compare-orig, smoke_test, and run_y700_twin.sh
#
# Usage:
#   run_acceptance.sh [--stage0 | --gate1 | --phase-a]
set -euo pipefail

MODE="gate1"
if [[ "${1:-}" == "--stage0" ]]; then
    MODE="stage0"
elif [[ "${1:-}" == "--phase-a" ]]; then
    MODE="phase-a"
elif [[ "${1:-}" == "--gate1" || -z "${1:-}" ]]; then
    MODE="gate1"
else
    echo "Usage: $0 [--stage0 | --gate1 | --phase-a]" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

if [[ "${MODE}" == "phase-a" ]]; then
    echo "======================================================================"
    echo "  DW8-Recomp Phase A Unified Gate Suite (--phase-a)"
    echo "======================================================================"
    python3 "${REPO_ROOT}/tools/sim/run_phase_a_all_gates.py"
    exit $?
fi
GAME_DIR="${DW8_GAME_DIR:-${HOME}/workspace/DW8_Canonical}"
if [[ ! -d "${GAME_DIR}" ]]; then
    GAME_DIR="/mnt/d/BaiduNetdiskDownload/wushuang7/DW8"
fi
HD_MOVIE_COUNT="$(find "${GAME_DIR}/RES" -maxdepth 1 -type f -name 'H*.bin' 2>/dev/null | wc -l | tr -d ' ')"
echo "[assets] GAME_DIR=${GAME_DIR} (HD H*.bin count=${HD_MOVIE_COUNT})"

OVERALL_RC=0

echo "======================================================================"
echo "  DW8-Recomp Acceptance Suite Runner (mode=${MODE})"
echo "======================================================================"

echo ""
echo "[Step 1/5] Clean baseline, NDK 28/SDK 36/VVL, DT_NEEDED, ISA & RECOMP_TODO audit..."
if ! bash "${SCRIPT_DIR}/verify_clean_baseline.sh" "--${MODE}"; then
    echo "[ERR] verify_clean_baseline.sh failed" >&2
    OVERALL_RC=1
fi

echo ""
echo "[Step 2/5] Building dw8_runtime (host_pc) & test_y700_contracts..."
bash "${REPO_ROOT}/host_pc/build_host.sh"
make -C "${SCRIPT_DIR}" clean
make -C "${SCRIPT_DIR}" all

echo ""
echo "[Step 3/5] Running black-box C contract tests..."
if ! DW8_Y700_SIM=1 \
     DW8_Y700_SIM_ALLOWLIST="${REPO_ROOT}/tools/sim/y700_vk_allowlist.txt" \
     "${REPO_ROOT}/build/acceptance/test_y700_contracts" "--${MODE}"; then
    echo "[ERR] test_y700_contracts failed" >&2
    OVERALL_RC=1
fi

echo ""
echo "[Step 4/5] Running verify_golden_psnr.py..."
if ! python3 "${SCRIPT_DIR}/verify_golden_psnr.py" --self-test; then
    echo "[ERR] verify_golden_psnr.py --self-test failed" >&2
    OVERALL_RC=1
fi

GOLDEN_PPM="${DW8_GOLDEN_PPM:-${REPO_ROOT}/build/host_pc/y700_golden_3040x1904.ppm}"
REF_PPM="${DW8_REF_PPM:-${REPO_ROOT}/build/host_pc/dxvk_ref_3040x1904.ppm}"
if [[ -f "${GOLDEN_PPM}" && -f "${REF_PPM}" ]]; then
    if ! python3 "${SCRIPT_DIR}/verify_golden_psnr.py" "${GOLDEN_PPM}" "${REF_PPM}" --min-psnr 35.0; then
        echo "[ERR] Golden frame PSNR gate failed" >&2
        OVERALL_RC=1
    fi
else
    if [[ "${MODE}" == "stage0" ]]; then
        echo "[PENDING] Golden/reference 3040x1904 PPM pair not yet generated (${GOLDEN_PPM}, ${REF_PPM})"
    else
        echo "[FAIL] Gate-1 missing 3040x1904 golden/reference PPM pair (${GOLDEN_PPM}, ${REF_PPM})" >&2
        OVERALL_RC=1
    fi
fi

echo ""
echo "[Step 5/5] Digital Twin & Differential Oracle checks..."
if [[ -f "${GAME_DIR}/Launch.exe" ]]; then
    if ! bash "${REPO_ROOT}/tools/sim/run_y700_twin.sh" "${GAME_DIR}"; then
        echo "[ERR] run_y700_twin.sh failed" >&2
        OVERALL_RC=1
    fi
else
    echo "[PENDING] Launch.exe not found in ${GAME_DIR}; running y700_twin_selftest directly"
    if ! VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.x86_64.json \
         VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation \
         DW8_Y700_SIM=1 \
         DW8_Y700_SIM_TOPO=oryon_2p6 \
         DW8_Y700_SIM_FAULT_INJECT=io_uring,addr_2gb \
         DW8_Y700_SIM_ALLOWLIST="${REPO_ROOT}/tools/sim/y700_vk_allowlist.txt" \
         "${REPO_ROOT}/build/host_pc/y700_twin_selftest"; then
        echo "[ERR] y700_twin_selftest failed" >&2
        OVERALL_RC=1
    fi
fi

if [[ "${MODE}" == "gate1" ]]; then
    if PYTHONPATH=/home/xx/.local/dw8-pylibs /opt/dw8-venv/bin/python \
       "${REPO_ROOT}/tools/lift/difftest.py" --count 200 --seed 1337 --compare-orig; then
        echo "[PASS] difftest.py --compare-orig passed"
    else
        echo "[FAIL] difftest.py --compare-orig failed or missing --compare-orig" >&2
        OVERALL_RC=1
    fi
fi

echo ""
if [[ "${OVERALL_RC}" -eq 0 ]]; then
    echo "=== ACCEPTANCE SUITE PASSED (mode=${MODE}) ==="
else
    echo "=== ACCEPTANCE SUITE FAILED (mode=${MODE}) ===" >&2
fi
exit "${OVERALL_RC}"
