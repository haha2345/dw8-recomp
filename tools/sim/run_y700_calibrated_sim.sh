#!/usr/bin/env bash
# tools/sim/run_y700_calibrated_sim.sh
#
# Turnkey permanent entrypoint for dw8-recomp on the calibrated WSL2
# Lenovo Legion Y700 Gen 5 (TB323FU / SM8850P / Adreno 840) simulation environment.
#
# Usage:
#   ./tools/sim/run_y700_calibrated_sim.sh [--mode gates|phase-b-gates|phase-c-gates|quick|full|vvl]
#                                          [--workers 6]
#                                          [--sync-from-win]
#                                          [--sync-to-win]
#                                          [--skip-build]
#                                          [--work-dir DIR]
#                                          [--game-dir DIR]
set -euo pipefail
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:$PATH"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

WIN_REPO="/mnt/d/BaiduNetdiskDownload/wushuang7/dw8-recomp"
SIM_KIT_ROOT="${Y700_SIM_KIT_DIR:-${HOME}/workspace/y700-sim-kit}"
GAME_DIR="${DW8_GAME_DIR:-${HOME}/workspace/DW8_Canonical}"
WORK_DIR="${DW8_PARALLEL_DIR:-${HOME}/workspace/dw8_y700_calibrated_run}"
MODE="full"
WORKERS="${DW8_SIM_WORKERS:-6}"
SYNC_FROM_WIN=0
SYNC_TO_WIN=0
SKIP_BUILD=0

# Canonical VVL scenario mapping (ERR-B25 / NEW-B17):
#   sim-kit profile (profiles/dw8_y700_matrix.json) <-> matrix fast-track ID
VVL_SIM_KIT_PROFILE_ID="S7_LavapipeVVL_StrictAudit"
VVL_MATRIX_SCENARIO_ID="S9_LavapipeVVL_StrictAudit"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --mode) MODE="$2"; shift 2 ;;
        --workers) WORKERS="$2"; shift 2 ;;
        --work-dir) WORK_DIR="$2"; shift 2 ;;
        --game-dir) GAME_DIR="$2"; shift 2 ;;
        --sync-from-win) SYNC_FROM_WIN=1; shift ;;
        --sync-to-win) SYNC_TO_WIN=1; shift ;;
        --skip-build) SKIP_BUILD=1; shift ;;
        -h|--help)
            sed -n '2,14p' "$0"
            exit 0
            ;;
        *)
            echo "[ERR] Unknown argument: $1" >&2
            exit 1
            ;;
    esac
done

export Y700_SIM_KIT_DIR="${SIM_KIT_ROOT}"
export Y700_SIM=1
export Y700_SIM_TOPO="oryon_2p6"
export Y700_SIM_FAULT_INJECT="io_uring,addr_2gb"
export Y700_SIM_ALLOWLIST="${SIM_KIT_ROOT}/device_profile/y700_vk_allowlist.txt"
export Y700_PERF_MODEL_JSON="${SIM_KIT_ROOT}/device_profile/y700_calibrated_perf_model.json"
export DW8_Y700_SIM=1
export DW8_Y700_SIM_TOPO="oryon_2p6"
export DW8_Y700_SIM_FAULT_INJECT="io_uring,addr_2gb"
export DW8_Y700_SIM_ALLOWLIST="${Y700_SIM_ALLOWLIST}"
export DW8_GAME_DIR="${GAME_DIR}"
export DW8_SIM_WORKERS="${WORKERS}"
export DW8_SIM_DISPLAY=":99"
export CC=/usr/bin/clang
export CXX=/usr/bin/clang++

PRELOAD_SO="${SIM_KIT_ROOT}/build/liby700_preload.so"
LVP_ICD="/usr/share/vulkan/icd.d/lvp_icd.x86_64.json"
if [[ ! -f "${LVP_ICD}" ]]; then LVP_ICD="/usr/share/vulkan/icd.d/lvp_icd.json"; fi

if [[ ${SYNC_FROM_WIN} -eq 1 && -d "${WIN_REPO}" && "${REPO_ROOT}" != "${WIN_REPO}" ]]; then
    echo "=== [sync] Syncing source edits from Windows -> WSL2 (${REPO_ROOT}) ==="
    rsync -a \
        --exclude='build/' \
        --exclude='.git/' \
        --exclude='*.log' \
        --exclude='__pycache__/' \
        "${WIN_REPO}/" "${REPO_ROOT}/"
fi

echo "=== [preflight] Checking D-01 Option B canonical assets in ${GAME_DIR} ==="
mkdir -p "${REPO_ROOT}/build/host_pc/y700_matrix_out"
python3 "${REPO_ROOT}/tools/sim/check_dw8_assets.py" \
    "${GAME_DIR}" \
    "${REPO_ROOT}/build/host_pc/y700_matrix_out/preflight_assets.json"

if [[ ${SKIP_BUILD} -eq 0 ]]; then
    echo "=== [build] Building dw8_host_y700 + tests linked to y700-sim-kit (-j$(nproc)) ==="
    DW8_SKIP_DXVK_FULL=1 JOBS="$(nproc)" bash "${REPO_ROOT}/host_pc/build_host.sh"
fi

echo "=== [gates] Running core contract selftests (y700-sim-kit + audit + twin) ==="
"${SIM_KIT_ROOT}/build/y700_sim_selftest" >/dev/null
echo "  [PASS] y700_sim_selftest"
python3 "${REPO_ROOT}/tools/sim/audit_sim_quality.py" --self-test
LD_PRELOAD="${PRELOAD_SO}" VK_ICD_FILENAMES="${LVP_ICD}" "${REPO_ROOT}/build/host_pc/y700_twin_selftest" >/dev/null
echo "  [PASS] y700_twin_selftest (LD_PRELOAD + Lavapipe)"

ARM64_SO="${REPO_ROOT}/build/android_arm64/jniLibs/arm64-v8a/libdw8recomp.so"
if [[ -f "${ARM64_SO}" && -x "${SIM_KIT_ROOT}/tools/check_y700_arm64_isa.sh" ]]; then
    bash "${SIM_KIT_ROOT}/tools/check_y700_arm64_isa.sh" "${ARM64_SO}"
fi

case "${MODE}" in
    gates)
        python3 "${REPO_ROOT}/tools/sim/run_phase_a_all_gates.py" --sim-only \
            --out "${REPO_ROOT}/build/host_pc/y700_matrix_out/phase_a_gate_verdict_sim_only.json"
        echo "=== [done] Gates-only mode PASSED ==="
        ;;
    phase-b-gates)
        python3 "${REPO_ROOT}/tools/sim/run_phase_b_all_gates.py" --phase-b
        echo "=== [done] Phase B gates-only mode PASSED ==="
        ;;
    phase-c-gates)
        PHASE_C_GIT_ARGS=()
        if [[ -d "${WIN_REPO}/.git" && "${REPO_ROOT}" != "${WIN_REPO}" ]]; then
            PHASE_C_GIT_ARGS=(--git-repo "${WIN_REPO}")
        fi
        python3 "${REPO_ROOT}/tools/sim/test_phase_c_gates.py"
        python3 "${REPO_ROOT}/tools/sim/run_phase_c_all_gates.py" --stage "${DW8_PHASE_C_STAGE:-m3.0}" "${PHASE_C_GIT_ARGS[@]}"
        echo "=== [done] Phase C gates-only mode PASSED ==="
        ;;
    quick)
        echo "=== [quick] Running S3_XLCombat_VCOMP4 via y700_parallel_runner.py ==="
        python3 "${SIM_KIT_ROOT}/tools/y700_parallel_runner.py" \
            --profile "${SIM_KIT_ROOT}/profiles/dw8_y700_matrix.json" \
            --host-bin "${REPO_ROOT}/build/host_pc/dw8_host_y700" \
            --game-dir "${GAME_DIR}" \
            --out-dir "${WORK_DIR}_quick" \
            --scenes "S3_XLCombat_VCOMP4" \
            --workers 1 \
            --display ":99"
        ;;
    vvl)
        echo "=== [vvl] Running strict Lavapipe + Khronos VVL audit (VUID == 0) ==="
        echo "    [vvl-map] sim-kit profile '${VVL_SIM_KIT_PROFILE_ID}' <-> matrix scenario '${VVL_MATRIX_SCENARIO_ID}'"
        python3 "${SIM_KIT_ROOT}/tools/y700_parallel_runner.py" \
            --profile "${SIM_KIT_ROOT}/profiles/dw8_y700_matrix.json" \
            --host-bin "${REPO_ROOT}/build/host_pc/dw8_host_y700" \
            --game-dir "${GAME_DIR}" \
            --out-dir "${WORK_DIR}_vvl" \
            --scenes "${VVL_SIM_KIT_PROFILE_ID}" \
            --workers 1 \
            --force-lavapipe \
            --display ":99"
        ;;
    full)
        echo "=== [full] Running complete Wave1 + Merge + Wave2 + uncontended VVL matrix ==="
        bash "${REPO_ROOT}/tools/sim/run_y700_full_matrix.sh" \
            --game-dir "${GAME_DIR}" \
            --work-dir "${WORK_DIR}" \
            --workers "${WORKERS}" \
            --display ":99"
        ;;
    *)
        echo "[ERR] Unknown --mode '${MODE}' (expected gates|phase-b-gates|phase-c-gates|quick|full|vvl)" >&2
        exit 1
        ;;
esac

if [[ ${SYNC_TO_WIN} -eq 1 && -d "${WIN_REPO}" && "${REPO_ROOT}" != "${WIN_REPO}" ]]; then
    echo "=== [sync] Mirroring matrix reports & PNGs back to Windows ==="
    mkdir -p "${WIN_REPO}/build/host_pc/y700_matrix_out"
    rsync -a "${REPO_ROOT}/build/host_pc/y700_matrix_out/" "${WIN_REPO}/build/host_pc/y700_matrix_out/"
fi
