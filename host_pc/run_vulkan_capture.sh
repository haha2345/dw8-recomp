#!/usr/bin/env bash
set -euo pipefail

export PATH="/usr/bin:/bin:/usr/local/bin:$PATH"
REPO="/mnt/d/BaiduNetdiskDownload/wushuang7/dw8-recomp"
GAME="${1:-/mnt/d/BaiduNetdiskDownload/wushuang7/DW8}"
FRAMES="${2:-185}"
DUMP_FRAME="${3:-180}"
OUT_PPM="${4:-$REPO/build/host_pc/dw8_title_frame.ppm}"
OUT_PNG="${5:-$REPO/build/host_pc/dw8_title_frame.png}"

cd "$REPO"
if [[ "${SKIP_BUILD:-0}" != "1" ]]; then
    sed -i 's/\r$//' host_pc/build_host.sh
    bash host_pc/build_host.sh
fi

LVP_ICD="$(ls /usr/share/vulkan/icd.d/lvp_icd*.json 2>/dev/null | head -n 1 || true)"
echo "[capture] Using Vulkan ICD: ${LVP_ICD:-default}"
rm -f "$OUT_PPM" "$OUT_PNG"

timeout 120 env \
    ${LVP_ICD:+VK_ICD_FILENAMES="$LVP_ICD"} \
    DXVK_WSI_DRIVER=SDL2 \
    DW8_FORCE_WINDOWED=1 \
    SDL_AUDIODRIVER=dummy \
    DXVK_LOG_LEVEL=warn \
    xvfb-run -a ./build/host_pc/dw8_host_full \
        --max-frames "$FRAMES" \
        --dump-frame "$DUMP_FRAME" "$OUT_PPM" \
        "$GAME" 2>&1 | tail -n 25

if [[ -f "$OUT_PPM" ]]; then
    python3 - "$OUT_PPM" "$OUT_PNG" <<'PYEOF'
import sys, struct, zlib
with open(sys.argv[1], 'rb') as f:
    assert f.readline().strip() == b'P6'
    line = f.readline().strip()
    while line.startswith(b'#'): line = f.readline().strip()
    w, h = map(int, line.split())
    assert f.readline().strip() == b'255'
    raw = f.read()
non_black = sum(1 for i in range(0, len(raw), 3) if raw[i] or raw[i+1] or raw[i+2])
total = w * h
print(f"[capture] PPM {w}x{h} non_black={non_black}/{total} ({100.0*non_black/max(1,total):.1f}%)")
def chunk(tag, data):
    return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff)
rows = bytearray()
stride = w * 3
for y in range(h):
    rows.append(0)
    rows.extend(raw[y*stride:(y+1)*stride])
png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(bytes(rows), 6)) + chunk(b'IEND', b'')
with open(sys.argv[2], 'wb') as f:
    f.write(png)
print(f"[capture] Wrote PNG {sys.argv[2]} ({w}x{h}, {len(png)} bytes)")
PYEOF
fi
