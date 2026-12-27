#!/usr/bin/env bash
# tools/sim/verify_y700_sim_env.sh
#
# Full Green + Yellow Zone Y700 Gen 5 (TB323FU / SM8850P / Adreno 840 Vulkan 1.4.295)
# Digital Twin verification suite (Gates A..E).
#
# Does NOT modify production build/android_arm64/prewarm/shaders_v1.dw8spv!
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
OUT_DIR="${REPO_ROOT}/build/host_pc"
WORK_DIR="${DW8_SIM_VERIFY_DIR:-${HOME}/dw8_y700_sim_verify}"
REPORT_JSON="${OUT_DIR}/y700_sim_env_report.json"
GAME_DIR="${DW8_GAME_DIR:-${HOME}/workspace/DW8_Canonical}"
if [[ ! -d "${GAME_DIR}" ]]; then GAME_DIR="/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_RP6_Test/DW8"; fi
SIM_KIT_ROOT="${Y700_SIM_KIT_DIR:-${HOME}/workspace/y700-sim-kit}"
SIM_PRELOAD="${SIM_KIT_ROOT}/build/liby700_preload.so"
ALLOWLIST="${SIM_KIT_ROOT}/device_profile/y700_vk_allowlist.txt"
if [[ ! -f "${ALLOWLIST}" ]]; then ALLOWLIST="${REPO_ROOT}/tools/sim/y700_vk_allowlist.txt"; fi
PERF_MODEL="${SIM_KIT_ROOT}/device_profile/y700_calibrated_perf_model.json"
DZN_DIR="${HOME}/.local/y700_sim_dzn"
if [[ ! -f "${DZN_DIR}/dzn_icd.json" ]]; then DZN_DIR="${HOME}/.local/dw8_dzn_rtx4090"; fi
DZN_ICD="${DZN_DIR}/dzn_icd.json"
DZN_LIB="${DZN_DIR}/lib"
LVP_ICD="/usr/share/vulkan/icd.d/lvp_icd.json"
if [[ ! -f "${LVP_ICD}" ]]; then LVP_ICD="/usr/share/vulkan/icd.d/lvp_icd.x86_64.json"; fi

rm -rf "${WORK_DIR}"
mkdir -p "${WORK_DIR}/dzn_w" "${WORK_DIR}/lvp_w" "${WORK_DIR}/dzn_pw" "${WORK_DIR}/lvp_pw" "${OUT_DIR}"

export Y700_SIM=1
export Y700_SIM_TOPO="oryon_2p6"
export Y700_SIM_FAULT_INJECT="io_uring,addr_2gb"
export Y700_SIM_ALLOWLIST="${ALLOWLIST}"
export Y700_PERF_MODEL_JSON="${PERF_MODEL}"
export DW8_Y700_SIM=1
export DW8_Y700_SIM_ALLOWLIST="${ALLOWLIST}"
if [[ -f "${SIM_PRELOAD}" && "${Y700_PRELOAD_DISABLE:-0}" != "1" ]]; then
    export LD_PRELOAD="${SIM_PRELOAD}${LD_PRELOAD:+:${LD_PRELOAD}}"
fi

GATE_A="SKIP"
GATE_B="FAIL"
GATE_C="FAIL"
GATE_D="FAIL"
GATE_E="FAIL"

echo "=== [Gate A] ARM64v9.2 ISA Safety (SVE/MOPS/CSSC == 0) & QEMU Smoke ==="
ARM64_SO="${REPO_ROOT}/build/android_arm64/jniLibs/arm64-v8a/libdw8recomp.so"
if [[ ! -f "${ARM64_SO}" ]]; then
    ARM64_SO="${REPO_ROOT}/build/android_arm64/cmake_arm64/libdw8recomp.so"
fi
OBJDUMP_BIN="$(command -v llvm-objdump || true)"
if [[ -z "${OBJDUMP_BIN}" && -x "/opt/android-ndk/current/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-objdump" ]]; then
    OBJDUMP_BIN="/opt/android-ndk/current/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-objdump"
fi
if [[ -f "${ARM64_SO}" && -n "${OBJDUMP_BIN}" ]]; then
    SVE_CNT="$("${OBJDUMP_BIN}" -d --arch=aarch64 "${ARM64_SO}" 2>/dev/null | grep -cE '\b(cntb|cntw|ptrue|whilelt|ld1w|st1w|addvl|rdvl)\b.*\bz[0-9]+' || true)"
    MOPS_CNT="$("${OBJDUMP_BIN}" -d --arch=aarch64 "${ARM64_SO}" 2>/dev/null | grep -cE '\b(cpyfp|cpyfm|cpyfe|setp|setm|sete)\b' || true)"
    CSSC_CNT="$("${OBJDUMP_BIN}" -d --arch=aarch64 "${ARM64_SO}" 2>/dev/null | grep -cE '\b(ctz|cnt|smin|smax|umin|umax)\s+w[0-9]+,\s*w[0-9]+' || true)"
    echo "[Gate A] ISA audit on ${ARM64_SO}: SVE=${SVE_CNT} MOPS=${MOPS_CNT} CSSC=${CSSC_CNT}"
    QEMU_SMOKE="${REPO_ROOT}/build/android_arm64/qemu_test/smoke_test_arm64"
    if [[ "${SVE_CNT}" == "0" && "${MOPS_CNT}" == "0" && "${CSSC_CNT}" == "0" ]]; then
        if [[ -x "${QEMU_SMOKE}" ]] && command -v qemu-aarch64 >/dev/null 2>&1; then
            qemu-aarch64 -L /usr/aarch64-linux-gnu "${QEMU_SMOKE}" > "${WORK_DIR}/gate_a_qemu.log" 2>&1
            echo "[Gate A] qemu-aarch64 -L /usr/aarch64-linux-gnu smoke_test_arm64: PASS"
        fi
        GATE_A="PASS"
    else
        GATE_A="FAIL"
    fi
fi

echo "=== [Gate B] Adreno 840 Contract Selftest + OpQuantizeToF16 SPIR-V 1.4 Val ==="
VK_ICD_FILENAMES="${LVP_ICD}" "${OUT_DIR}/y700_twin_selftest" | tee "${WORK_DIR}/gate_b_twin.log"
"${OUT_DIR}/dw8_shader_lift_cli" --self-test --spirv-val | tee "${WORK_DIR}/gate_b_lift.log"
GATE_B="PASS"

echo "=== [Gate C] RTX 4090 dzn + OpQuantizeToF16 + FTZ + -funsigned-char + 1 MiB Stack + 192f FastAudio ==="
if [[ -f "${DZN_ICD}" && -x "${OUT_DIR}/dw8_host_y700" && -d "${GAME_DIR}" ]]; then
    XVFB_PID=""
    XVFB_DISP=":97"
    Xvfb "${XVFB_DISP}" -screen 0 3040x1904x24 -nolisten tcp >/dev/null 2>&1 &
    XVFB_PID=$!
    sleep 1
    set +e
    DISPLAY="${XVFB_DISP}" \
    LD_LIBRARY_PATH="${DZN_LIB}:/usr/lib/wsl/lib:${LD_LIBRARY_PATH:-}" \
    VK_ICD_FILENAMES="${DZN_ICD}" \
    DW8_VK_SIM_QUANTIZE_FP16=1 \
    DW8_Y700_SIM_FAST_AUDIO=1 \
    DW8_VK_PREWARM_DIR="${REPO_ROOT}/build/android_arm64/prewarm" \
    DW8_VK_SAVE_PREWARM_DIR="${WORK_DIR}/dzn_pw" \
    DW8_SKIP_MOVIES=1 \
    DW8_VCOMP_THREADS=4 \
    DW8_AUDIO_DUMP_WAV="${WORK_DIR}/gate_c.wav" \
    timeout 240 "${OUT_DIR}/dw8_host_y700" \
        --writable-dir "${WORK_DIR}/dzn_w" \
        --max-frames 3120 \
        --input-script "70:SPACE:8,160:SPACE:8,260:SPACE:8,340:SPACE:8,500:RETURN:8,700:RETURN:8,800:RETURN:8,900:RETURN:8,1020:RETURN:8,1140:RETURN:8,1520:SPACE:10,1780:RETURN:10,1920:RETURN:10,2240:SPACE:10,2420:RETURN:10,2560:RETURN:10,2880:SPACE:10,2920:W:100,2950:J:10,2980:K:10,3010:L:12" \
        --dump-frame 2840 "${WORK_DIR}/gate_c_2840.ppm" \
        --dump-frame 3100 "${WORK_DIR}/gate_c_3100.ppm" \
        "${GAME_DIR}" > "${WORK_DIR}/gate_c.log" 2>&1
    RC_C=$?
    set -e
    if [[ -n "${XVFB_PID}" ]]; then kill "${XVFB_PID}" 2>/dev/null || true; wait "${XVFB_PID}" 2>/dev/null || true; fi
    tail -n 15 "${WORK_DIR}/gate_c.log"
    if [[ ${RC_C} -eq 0 ]] && grep -q "sim_viol=0" "${WORK_DIR}/gate_c.log"; then
        GATE_C="PASS"
    else
        echo "[Gate C] FAILED rc=${RC_C}"
    fi
else
    echo "[Gate C] SKIP (dzn ICD or dw8_host_y700 or game dir missing)"
    GATE_C="SKIP"
fi

echo "=== [Gate D] Lavapipe D24_UNORM_S8_UINT + Khronos VVL (VUID == 0) + OpQuantizeToF16 ==="
if [[ -f "${LVP_ICD}" && -x "${OUT_DIR}/dw8_host_y700" && -d "${GAME_DIR}" ]]; then
    XVFB_PID=""
    XVFB_DISP=":96"
    Xvfb "${XVFB_DISP}" -screen 0 3040x1904x24 -nolisten tcp >/dev/null 2>&1 &
    XVFB_PID=$!
    sleep 1
    set +e
    DISPLAY="${XVFB_DISP}" \
    VK_ICD_FILENAMES="${LVP_ICD}" \
    VK_INSTANCE_LAYERS="VK_LAYER_KHRONOS_validation" \
    DW8_VK_VALIDATION=1 \
    DW8_VK_SIM_QUANTIZE_FP16=1 \
    DW8_VK_PREWARM_DIR="${REPO_ROOT}/build/android_arm64/prewarm" \
    DW8_VK_SAVE_PREWARM_DIR="${WORK_DIR}/lvp_pw" \
    DW8_SKIP_MOVIES=1 \
    DW8_VCOMP_THREADS=4 \
    LP_NUM_THREADS=4 \
    timeout 300 "${OUT_DIR}/dw8_host_y700" \
        --writable-dir "${WORK_DIR}/lvp_w" \
        --max-frames 180 \
        --input-script "70:SPACE:8,140:SPACE:8" \
        --dump-frame 120 "${WORK_DIR}/gate_d_120.ppm" \
        "${GAME_DIR}" > "${WORK_DIR}/gate_d.log" 2>&1
    RC_D=$?
    set -e
    if [[ -n "${XVFB_PID}" ]]; then kill "${XVFB_PID}" 2>/dev/null || true; wait "${XVFB_PID}" 2>/dev/null || true; fi
    tail -n 15 "${WORK_DIR}/gate_d.log"
    if [[ ${RC_D} -eq 0 ]] && grep -q "vuid=0" "${WORK_DIR}/gate_d.log" && \
       grep -q "sim_viol=0" "${WORK_DIR}/gate_d.log" && grep -q "depth_fmt=129" "${WORK_DIR}/gate_d.log"; then
        GATE_D="PASS"
    else
        echo "[Gate D] FAILED rc=${RC_D}"
    fi
else
    echo "[Gate D] SKIP (lvp ICD or dw8_host_y700 or game dir missing)"
    GATE_D="SKIP"
fi

echo "=== [Gate E] ASan + UBSan + TSan (Weak Memory Model & UB Audit) ==="
if bash "${REPO_ROOT}/host_pc/build_y700_sanitizers.sh" | tee "${WORK_DIR}/gate_e_san.log"; then
    GATE_E="PASS"
else
    GATE_E="FAIL"
fi

python3 - "${REPORT_JSON}" "${GATE_A}" "${GATE_B}" "${GATE_C}" "${GATE_D}" "${GATE_E}" "${WORK_DIR}" <<'PYEOF'
import json, os, sys
report_path, ga, gb, gc, gd, ge, wdir = sys.argv[1:8]
def tail_metric(logname):
    p = os.path.join(wdir, logname)
    if not os.path.isfile(p):
        return ""
    with open(p, "r", errors="replace") as f:
        lines = [ln.strip() for ln in f if "[y700_host_metrics]" in ln]
    return lines[-1] if lines else ""
data = {
    "gates": {
        "GateA_ARM64_ISA_Safety": ga,
        "GateB_Adreno840_Contract_And_OpQuantizeToF16_SPIRV": gb,
        "GateC_RTX4090_dzn_OpQuantizeToF16_FTZ_FastAudio": gc,
        "GateD_Lavapipe_D24S8_VVL_OpQuantizeToF16": gd,
        "GateE_ASan_UBSan_TSan_WeakOrdering": ge,
    },
    "gate_c_metrics": tail_metric("gate_c.log"),
    "gate_d_metrics": tail_metric("gate_d.log"),
    "work_dir": wdir,
}
with open(report_path, "w") as f:
    json.dump(data, f, indent=2)
print("\n=== Y700 SIM ENV REPORT ===")
print(json.dumps(data, indent=2))
if any(v == "FAIL" for v in data["gates"].values()):
    sys.exit(1)
PYEOF
