#!/usr/bin/env bash
# tools/sim/run_y700_battle_sim.sh
#
# Full end-to-end Y700 Gen 5 digital twin 3D battlefield simulation:
#   Boot -> Opening FMV (M*.bin FFmpeg) -> Title Screen -> Main Menu ->
#   Story Mode (Lu Bu) -> Campaign Briefing (B00418.bin) -> Officer Select /
#   Battle Prep -> Real-Time 3D Cutscene -> Live 3D Battlefield Combat
#   (Battle of the Ten Eunuchs, >1,000 draws/frame)
#
# Runs on native Y700 production stack (dw8_host_y700: vk_adreno + ktgl_hook +
# FAudio + SDL2 + FFmpeg, ZERO dxvk-native) under Mesa Lavapipe 3040x1904 +
# VK_LAYER_KHRONOS_validation + DW8_Y700_SIM=1 + Oryon 2+6 topology +
# io_uring/addr_2gb fault injection.
#
# Usage:
#   ./tools/sim/run_y700_battle_sim.sh [output_png_dir] [dw8_game_dir]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
OUT_DIR="${1:-${REPO_ROOT}/build/host_pc/y700_battle_shots}"
GAME_DIR="${2:-/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_RP6_Test/DW8}"
HOST_BIN="${REPO_ROOT}/build/host_pc/dw8_host_y700"
PREWARM_DIR="${DW8_VK_PREWARM_DIR:-${REPO_ROOT}/build/android_arm64/prewarm}"
SAVE_PREWARM_DIR="${DW8_VK_SAVE_PREWARM_DIR:-${PREWARM_DIR}}"
MAX_FRAMES="${DW8_BATTLE_MAX_FRAMES:-2400}"
LOG_PATH="${DW8_BATTLE_LOG:-${OUT_DIR}/y700_battle_sim.log}"

if [[ ! -d "${GAME_DIR}" ]]; then
    GAME_DIR="/mnt/d/BaiduNetdiskDownload/wushuang7/DW8"
fi
if [[ ! -x "${HOST_BIN}" ]]; then
    echo "[battle-sim] Building dw8_host_y700..."
    bash "${REPO_ROOT}/host_pc/build_host.sh"
fi

LVP_ICD="/usr/share/vulkan/icd.d/lvp_icd.x86_64.json"
if [[ ! -f "${LVP_ICD}" ]]; then
    LVP_ICD="/usr/share/vulkan/icd.d/lvp_icd.json"
fi

mkdir -p "${OUT_DIR}" "${PREWARM_DIR}"
TMP_DIR="$(mktemp -d /tmp/dw8_y700_battle.XXXXXX)"
trap 'rm -rf "${TMP_DIR}"' EXIT

# Scripted input timeline (SPACE skips opening FMVs M00000/M00001/M00036; RETURN navigates menus -> Lu Bu Story -> Ten Eunuchs 3D combat)
INPUT_SCRIPT="${DW8_BATTLE_INPUT_SCRIPT:-70:SPACE:8,160:SPACE:8,260:SPACE:8,340:SPACE:8,500:RETURN:8,700:RETURN:8,800:RETURN:8,900:RETURN:8,1020:RETURN:8,1140:RETURN:8,1520:SPACE:10,1780:RETURN:10,1920:RETURN:10,2240:SPACE:10,2270:W:90,2290:J:12,2315:J:12,2340:J:12,2365:I:15}"

F_MENU="${DW8_F_MENU:-660}"
F_SELECT="${DW8_F_SELECT:-1860}"
F_CUTSCENE="${DW8_F_CUTSCENE:-2200}"
F_COMBAT="${DW8_F_COMBAT:-2380}"

echo "======================================================================"
echo "  DW8 Y700 Gen 5 Digital Twin — Full 3D Battlefield Simulation"
echo "======================================================================"
echo "Host bin:    ${HOST_BIN}"
echo "Game dir:    ${GAME_DIR}"
echo "Resolution:  3040x1904 (native, DRS=off, SGSR2=off)"
echo "ICD:         ${LVP_ICD}"
echo "Prewarm dir: ${PREWARM_DIR} (save -> ${SAVE_PREWARM_DIR})"
echo "Max frames:  ${MAX_FRAMES}"
echo "Shots dir:   ${OUT_DIR}"
echo "Log path:    ${LOG_PATH}"
echo ""

set +e
VK_ICD_FILENAMES="${LVP_ICD}" \
VK_INSTANCE_LAYERS="VK_LAYER_KHRONOS_validation" \
DW8_Y700_SIM=1 \
DW8_Y700_SIM_TOPO=oryon_2p6 \
DW8_Y700_SIM_FAULT_INJECT=io_uring,addr_2gb \
DW8_Y700_SIM_ALLOWLIST="${REPO_ROOT}/tools/sim/y700_vk_allowlist.txt" \
DW8_VK_PREWARM_DIR="${PREWARM_DIR}" \
DW8_VK_SAVE_PREWARM_DIR="${SAVE_PREWARM_DIR}" \
DW8_SKIP_MOVIES="${DW8_SKIP_MOVIES:-1}" \
DW8_FORCE_WINDOWED=1 \
SDL_AUDIODRIVER="${SDL_AUDIODRIVER:-dummy}" \
SDL_VIDEODRIVER="${SDL_VIDEODRIVER:-x11}" \
xvfb-run -a "${HOST_BIN}" \
    --max-frames "${MAX_FRAMES}" \
    --input-script "${INPUT_SCRIPT}" \
    --dump-frame "${F_MENU}"     "${TMP_DIR}/y700_sim_01_main_menu_3040x1904.ppm" \
    --dump-frame "${F_SELECT}"   "${TMP_DIR}/y700_sim_02_officer_select_3040x1904.ppm" \
    --dump-frame "${F_CUTSCENE}" "${TMP_DIR}/y700_sim_03_3d_cutscene_3040x1904.ppm" \
    --dump-frame "${F_COMBAT}"   "${TMP_DIR}/y700_sim_04_3d_battle_combat_3040x1904.ppm" \
    "${GAME_DIR}" 2>&1 | tee "${LOG_PATH}"
RC="${PIPESTATUS[0]}"
set -e

if [[ "${RC}" -ne 0 ]]; then
    echo "[battle-sim][ERR] dw8_host_y700 exited with code ${RC}"
    exit "${RC}"
fi

echo ""
echo "[battle-sim] Converting captured 3040x1904 PPMs to PNGs in ${OUT_DIR}..."
python3 - "${TMP_DIR}" "${OUT_DIR}" <<'PY'
import os, struct, sys, zlib

src_dir, dst_dir = sys.argv[1], sys.argv[2]
names = [
    "y700_sim_01_main_menu_3040x1904",
    "y700_sim_02_officer_select_3040x1904",
    "y700_sim_03_3d_cutscene_3040x1904",
    "y700_sim_04_3d_battle_combat_3040x1904",
]

def ppm_to_png(src, dst):
    if not os.path.exists(src):
        print(f"[battle-sim][WARN] Missing {src}")
        return
    with open(src, "rb") as f:
        magic = f.readline().strip()
        assert magic == b"P6", f"unexpected PPM magic: {magic}"
        line = f.readline()
        while line.startswith(b"#"):
            line = f.readline()
        w, h = map(int, line.split())
        int(f.readline().strip())
        data = f.read(w * h * 3)
    # Strided stats for speed at 3040x1904
    px_step = 3 * 13
    non_black = 0
    total_s = 0
    for i in range(0, len(data), px_step):
        total_s += 1
        if data[i] or data[i + 1] or data[i + 2]:
            non_black += 1
    pct = 100.0 * non_black / max(1, total_s)
    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)
        raw.extend(data[y * stride:(y + 1) * stride])
    def chunk(tag, body):
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 3)) + chunk(b"IEND", b"")
    with open(dst, "wb") as f:
        f.write(png)
    print(f"[battle-sim] Saved {dst} ({w}x{h}, {pct:.1f}% non-black sample)")

for name in names:
    ppm_to_png(os.path.join(src_dir, f"{name}.ppm"), os.path.join(dst_dir, f"{name}.png"))
PY

echo "[battle-sim] Checking telemetry invariants..."
grep -E '\[vk_adreno\] Frame #' "${LOG_PATH}" || true
grep -E '\[d3d9\] Stats:' "${LOG_PATH}" || true
echo "[battle-sim] Done!"
