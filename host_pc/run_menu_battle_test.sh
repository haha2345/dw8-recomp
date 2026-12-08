#!/usr/bin/env bash
# host_pc/run_menu_battle_test.sh
#
# Reproducible live Vulkan (dxvk-native + lavapipe + FAudio + SDL2) gameplay bring-up
# test driving Dynasty Warriors 8 from Title Screen -> Main Menu -> Story Mode ->
# Lu Bu Officer Select -> Battle Prep -> Real-Time 3D Cutscene -> Live 3D Battlefield Combat.
#
# Usage:
#   ./host_pc/run_menu_battle_test.sh [output_png_dir] [dw8_game_dir]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT_DIR="${1:-/tmp/dw8_p5_shots}"
GAME_DIR="${2:-/mnt/d/BaiduNetdiskDownload/wushuang7/DW8}"
HOST_BIN="${REPO_ROOT}/build/host_pc/dw8_host_full"

if [ ! -x "${HOST_BIN}" ]; then
    echo "[test] Building dw8_host_full..."
    "${SCRIPT_DIR}/build_host.sh"
fi

mkdir -p "${OUT_DIR}"
TMP_DIR="$(mktemp -d /tmp/dw8_p5_ppm.XXXXXX)"
trap 'rm -rf "${TMP_DIR}"' EXIT

# Scripted input timeline (1280x720 default widescreen):
#   f200  RETURN : Title Screen -> Main Menu
#   f320  RETURN : Main Menu -> Story Mode (info dialog)
#   f400  RETURN : Dismiss dialog -> Story Select (Lu Bu Story)
#   f480  RETURN : Select Lu Bu Story -> New Game
#   f580  RETURN : New Game -> Difficulty (Normal)
#   f680  RETURN : Start -> 3D China Campaign Map Briefing
#   f1020 SPACE  : Skip briefing -> Officer Select (Battle of the Ten Eunuchs - Lu Bu)
#   f1260 RETURN : Confirm Lu Bu -> Battle Preparation ("Start Battle")
#   f1380 RETURN : Start Battle -> Real-Time 3D Intro Cutscene -> Live 3D Battlefield (~f2000)
#   f2050..f2380 : Sprint forward (W) + Normal/Strong/Musou attacks (J/I/L)
INPUT_SCRIPT="200:RETURN:6,320:RETURN:6,400:RETURN:6,480:RETURN:6,580:RETURN:6,680:RETURN:6,1020:SPACE:8,1260:RETURN:8,1380:RETURN:8,2050:W:180,2100:J:12,2130:J:12,2160:J:12,2190:I:15,2260:W:120,2300:J:12,2330:J:12,2360:L:15"

echo "[test] Running dw8_host_full (2450 frames) against ${GAME_DIR}..."
VK_ICD_FILENAMES="${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json}" \
DXVK_WSI_DRIVER=SDL2 \
DW8_FORCE_WINDOWED=1 \
SDL_AUDIODRIVER="${SDL_AUDIODRIVER:-dummy}" \
xvfb-run -a "${HOST_BIN}" \
    --max-frames 2450 \
    --input-script "${INPUT_SCRIPT}" \
    --dump-frame 310  "${TMP_DIR}/dw8_p5_menu.ppm" \
    --dump-frame 1340 "${TMP_DIR}/dw8_p5_select.ppm" \
    --dump-frame 1980 "${TMP_DIR}/dw8_p5_cutscene.ppm" \
    --dump-frame 2060 "${TMP_DIR}/dw8_p5_battle.ppm" \
    --dump-frame 2400 "${TMP_DIR}/dw8_p5_combat.ppm" \
    "${GAME_DIR}"

echo "[test] Converting captured PPM frames to PNGs in ${OUT_DIR}..."
python3 - "${TMP_DIR}" "${OUT_DIR}" <<'PY'
import os, struct, sys, zlib

src_dir, dst_dir = sys.argv[1], sys.argv[2]
names = ["dw8_p5_menu", "dw8_p5_select", "dw8_p5_cutscene", "dw8_p5_battle", "dw8_p5_combat"]

def ppm_to_png(src, dst):
    with open(src, "rb") as f:
        magic = f.readline().strip()
        assert magic == b"P6", f"unexpected PPM magic: {magic}"
        line = f.readline()
        while line.startswith(b"#"):
            line = f.readline()
        w, h = map(int, line.split())
        int(f.readline().strip())
        data = f.read(w * h * 3)
    non_black = sum(1 for i in range(0, len(data), 3) if data[i] or data[i+1] or data[i+2])
    pct = 100.0 * non_black / (w * h)
    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)
        raw.extend(data[y * stride:(y + 1) * stride])
    def chunk(tag, body):
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")
    with open(dst, "wb") as f:
        f.write(png)
    print(f"[test] Saved {dst} ({w}x{h}, {pct:.1f}% non-black)")

for name in names:
    ppm_to_png(os.path.join(src_dir, f"{name}.ppm"), os.path.join(dst_dir, f"{name}.png"))
PY

echo "[test] Done!"
