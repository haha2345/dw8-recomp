#!/usr/bin/env bash
# tools/android/deploy_and_verify_y700.sh
#
# One-click Lenovo Legion Y700 Gen 5 (TB323FU) deployment & hardware acceptance suite.
#
# 1. Verifies adb connection to Y700 Gen 5 (arm64-v8a / TB323FU).
# 2. Pushes/mounts external DW8 assets (Launch.exe, LINKDATA.IDX, LINKDATA0..3.BIN,
#    RES/ excluding H*.bin, DW8_DLC_00..03.dpk, and dw8_save/TecmoKoei) to /sdcard/DW8.
# 3. Installs build/android_arm64/dw8-recomp-y700.apk and grants MANAGE_EXTERNAL_STORAGE.
# 4. Runs live gameplay + lock-screen/background swapchain hot-recovery stress test.
# 5. Parses logcat + on-device sysfs telemetry and asserts:
#    - VK_GOOGLE_display_timing 120 Hz 2:1 lock -> 60.0 FPS (+/-0.5)
#    - P99 < 17.5 ms
#    - pso_misses == 0
#    - Heavy-scene total device power < 7.0 W
#    - Battery < 36.0 C, Skin < 40.0 C
#    - Swapchain hot-recovery < 20.0 ms
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

GAME_DIR="${DW8_GAME_DIR:-/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_RP6_Test/DW8}"
if [[ ! -d "$GAME_DIR" ]]; then
    GAME_DIR="/mnt/d/BaiduNetdiskDownload/wushuang7/DW8"
fi
APK_PATH="${DW8_APK_PATH:-$REPO_ROOT/build/android_arm64/dw8-recomp-y700.apk}"
REMOTE_DIR="/sdcard/DW8"
DURATION_SEC=45
SKIP_PUSH=0
FORCE_PUSH=0
LOGCAT_FILE=""
DRY_RUN=0
ADB_BIN="${ADB_BIN:-adb}"

usage() {
    cat <<EOF
Usage: $0 [options]
  --game-dir <path>     External DW8 game directory (default: DW8_RP6_Test/DW8)
  --apk <path>          APK path (default: build/android_arm64/dw8-recomp-y700.apk)
  --remote-dir <path>   Device external storage dir (default: /sdcard/DW8)
  --duration <sec>      Telemetry capture duration (default: 45)
  --skip-push           Skip pushing external game assets
  --force-push          Force re-push all external assets
  --logcat-file <path>  Parse & verify an existing logcat capture offline
  --dry-run             Run built-in telemetry parser self-test without adb device
  -h, --help            Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --game-dir)    GAME_DIR="$2"; shift 2 ;;
        --apk)         APK_PATH="$2"; shift 2 ;;
        --remote-dir)  REMOTE_DIR="$2"; shift 2 ;;
        --duration)    DURATION_SEC="$2"; shift 2 ;;
        --skip-push)   SKIP_PUSH=1; shift ;;
        --force-push)  FORCE_PUSH=1; shift ;;
        --logcat-file) LOGCAT_FILE="$2"; shift 2 ;;
        --dry-run)     DRY_RUN=1; shift ;;
        -h|--help)     usage; exit 0 ;;
        *)             echo "[ERR] Unknown option: $1" >&2; usage; exit 2 ;;
    esac
done

parse_and_assert_telemetry() {
    local log_path="$1"
    local sysfs_pwr="${2:--1}"
    local sysfs_bat="${3:--1}"
    local sysfs_skin="${4:--1}"
    python3 - "$log_path" "$sysfs_pwr" "$sysfs_bat" "$sysfs_skin" <<'PY'
import re, sys
from pathlib import Path

log_text = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
sysfs_pwr = float(sys.argv[2])
sysfs_bat = float(sys.argv[3])
sysfs_skin = float(sys.argv[4])

fps_vals = [float(m) for m in re.findall(r"(?:fps|FPS)\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)", log_text)]
p99_vals = [float(m) for m in re.findall(r"(?:p99_ms|P99|p99)\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)\s*(?:ms)?", log_text)]
pso_vals = [int(m)   for m in re.findall(r"pso_misses\s*[:=]\s*([0-9]+)", log_text)]
vuid_vals = [int(m)  for m in re.findall(r"(?:vuid_errors|vuid)\s*[:=]\s*([0-9]+)", log_text)]
pwr_vals = [float(m) for line in log_text.splitlines()
            for m in (re.findall(r"power_w\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)", line)
                      or re.findall(r"Pwr=([0-9]+(?:\.[0-9]+)?)W", line))]
bat_vals = [float(m) for line in log_text.splitlines()
            for m in (re.findall(r"bat_c\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)", line)
                      or re.findall(r"Bat=([0-9]+(?:\.[0-9]+)?)C", line))]
skin_vals = [float(m) for line in log_text.splitlines()
             for m in (re.findall(r"skin_c\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)", line)
                       or re.findall(r"Skin=([0-9]+(?:\.[0-9]+)?)C", line))]
recov_vals = [float(m) for line in log_text.splitlines()
              for m in (re.findall(r"hot_recovery_ms\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)", line)
                        or re.findall(r"nativeSetSurface\(create\)\s+completed\s+in\s+([0-9]+(?:\.[0-9]+)?)\s*ms", line))]

if sysfs_pwr >= 0.0:
    pwr_vals.append(sysfs_pwr)
if sysfs_bat >= 0.0:
    bat_vals.append(sysfs_bat)
if sysfs_skin >= 0.0:
    skin_vals.append(sysfs_skin)

failures = []

if not fps_vals:
    failures.append("Missing FPS telemetry (expected 60.0 FPS +/- 0.5)")
else:
    avg_fps = sum(fps_vals) / len(fps_vals)
    print(f"[METRIC] FPS (120Hz 2:1): {avg_fps:.2f} FPS (samples={len(fps_vals)})")
    if not (59.5 <= avg_fps <= 60.5):
        failures.append(f"FPS {avg_fps:.2f} outside 60.0 +/- 0.5")

if not p99_vals:
    failures.append("Missing P99 frame latency telemetry (expected < 17.5 ms)")
else:
    max_p99 = max(p99_vals)
    print(f"[METRIC] P99 frame time:  {max_p99:.2f} ms (limit < 17.5 ms)")
    if max_p99 >= 17.5:
        failures.append(f"P99 {max_p99:.2f} ms >= 17.5 ms")

if not pso_vals:
    failures.append("Missing pso_misses telemetry (expected pso_misses == 0)")
else:
    max_miss = max(pso_vals)
    print(f"[METRIC] PSO misses:      {max_miss} (limit == 0)")
    if max_miss != 0:
        failures.append(f"pso_misses == {max_miss} (expected 0)")

if vuid_vals:
    max_vuid = max(vuid_vals)
    print(f"[METRIC] VUID errors:     {max_vuid} (limit == 0)")
    if max_vuid != 0:
        failures.append(f"vuid_errors == {max_vuid} (expected 0)")

if not pwr_vals:
    failures.append("Missing device power telemetry (expected < 7.0 W)")
else:
    avg_pwr = sum(pwr_vals) / len(pwr_vals)
    print(f"[METRIC] Device power:    {avg_pwr:.2f} W (limit < 7.0 W)")
    if avg_pwr >= 7.0:
        failures.append(f"Power {avg_pwr:.2f} W >= 7.0 W")

if not bat_vals:
    failures.append("Missing battery temp telemetry (expected < 36.0 C)")
else:
    max_bat = max(bat_vals)
    print(f"[METRIC] Battery temp:    {max_bat:.1f} C (limit < 36.0 C)")
    if max_bat >= 36.0:
        failures.append(f"Battery temp {max_bat:.1f} C >= 36.0 C")

if not skin_vals:
    failures.append("Missing skin temp telemetry (expected < 40.0 C)")
else:
    max_skin = max(skin_vals)
    print(f"[METRIC] Skin temp:       {max_skin:.1f} C (limit < 40.0 C)")
    if max_skin >= 40.0:
        failures.append(f"Skin temp {max_skin:.1f} C >= 40.0 C")

if not recov_vals:
    failures.append("Missing swapchain hot-recovery latency (expected < 20.0 ms)")
else:
    max_rec = max(recov_vals)
    print(f"[METRIC] Hot-recovery:    {max_rec:.2f} ms (limit < 20.0 ms)")
    if max_rec >= 20.0:
        failures.append(f"Hot-recovery {max_rec:.2f} ms >= 20.0 ms")

if failures:
    print("[FAIL] Y700 ACCEPTANCE FAILED:\n - " + "\n - ".join(failures), file=sys.stderr)
    sys.exit(1)

print("[PASS] ALL Y700 ON-DEVICE ACCEPTANCE GATES PASSED.")
PY
}

if [[ -n "$LOGCAT_FILE" ]]; then
    if [[ ! -f "$LOGCAT_FILE" ]]; then
        echo "[ERR] Logcat file not found: $LOGCAT_FILE" >&2
        exit 1
    fi
    parse_and_assert_telemetry "$LOGCAT_FILE"
    exit 0
fi

if [[ "$DRY_RUN" == "1" ]]; then
    echo "=== DW8-Recomp Y700 Deploy & Verify (DRY RUN) ==="
    echo "APK:       $APK_PATH (exists=$( [[ -f "$APK_PATH" ]] && echo yes || echo no ))"
    echo "GameDir:   $GAME_DIR (exists=$( [[ -d "$GAME_DIR" ]] && echo yes || echo no ))"
    echo "RemoteDir: $REMOTE_DIR"
    TMP_LOG="$(mktemp)"
    cat >"$TMP_LOG" <<'EOF'
I/DW8Vk   ( 1000): VK_GOOGLE_display_timing 120Hz 2:1 lock active frame=1800 fps=60.0 p99_ms=14.20 pso_misses=0 hot_recovery_ms=11.40 vuid=0
I/DW8Sched( 1000): fps=60.0 p99_ms=14.10
I/DW8Telemetry( 1000): Pwr=5.85W power_w=5.85 (Bypass) | Bat=33.4C bat_c=33.4 Skin=37.2C skin_c=37.2 SoC=58.0C | Adreno840v2 62%
I/DW8JNI  ( 1000): fps=60.0 p99_ms=14.20 pso_misses=0 vuid_errors=0 Pwr=5.85W power_w=5.85 Bat=33.4C bat_c=33.4 Skin=37.2C skin_c=37.2 hot_recovery_ms=11.40 frames=1800
I/DW8JNI  ( 1000): nativeSetSurface(create) completed in 11.40 ms hot_recovery_ms=11.40
EOF
    parse_and_assert_telemetry "$TMP_LOG"
    rm -f "$TMP_LOG"
    exit 0
fi

if [[ ! -f "$APK_PATH" ]]; then
    echo "[ERR] APK not found at $APK_PATH. Run tools/android/build_apk.sh first." >&2
    exit 1
fi
if ! command -v "$ADB_BIN" >/dev/null 2>&1; then
    echo "[ERR] adb not found in PATH." >&2
    exit 1
fi

echo "=== DW8-Recomp Lenovo Legion Y700 Gen 5 Deploy & Verify ==="
SERIAL="$("$ADB_BIN" get-serialno 2>/dev/null || true)"
if [[ -z "$SERIAL" || "$SERIAL" == "unknown" ]]; then
    echo "[ERR] No Android device connected via adb." >&2
    exit 1
fi
MODEL="$("$ADB_BIN" shell getprop ro.product.model | tr -d '\r')"
ABI="$("$ADB_BIN" shell getprop ro.product.cpu.abi | tr -d '\r')"
echo "Device: serial=$SERIAL model=$MODEL abi=$ABI"
if [[ "$ABI" != "arm64-v8a" ]]; then
    echo "[ERR] Unsupported ABI '$ABI' (expected arm64-v8a)." >&2
    exit 1
fi

# 1. Push / mount external DW8 data
if [[ "$SKIP_PUSH" == "0" ]]; then
    if [[ ! -d "$GAME_DIR" ]]; then
        echo "[ERR] Game directory not found: $GAME_DIR" >&2
        exit 1
    fi
    echo "[1/5] Syncing external DW8 assets to $REMOTE_DIR ..."
    "$ADB_BIN" shell "mkdir -p '$REMOTE_DIR/RES' '$REMOTE_DIR/dw8_save/TecmoKoei'"

    for f in Launch.exe LINKDATA.IDX LINKDATA0.BIN LINKDATA1.BIN LINKDATA2.BIN LINKDATA3.BIN; do
        if [[ -f "$GAME_DIR/$f" ]]; then
            local_sz="$(stat -c '%s' "$GAME_DIR/$f")"
            rem_sz="$("$ADB_BIN" shell "stat -c '%s' '$REMOTE_DIR/$f' 2>/dev/null || echo 0" | tr -d '\r')"
            if [[ "$FORCE_PUSH" == "1" || "$rem_sz" != "$local_sz" ]]; then
                echo "  Pushing $f ($local_sz B)..."
                "$ADB_BIN" push "$GAME_DIR/$f" "$REMOTE_DIR/$f" >/dev/null
            fi
        fi
    done

    for dpk in "$GAME_DIR"/DW8_DLC_*.dpk; do
        if [[ -f "$dpk" ]]; then
            bn="$(basename "$dpk")"
            local_sz="$(stat -c '%s' "$dpk")"
            rem_sz="$("$ADB_BIN" shell "stat -c '%s' '$REMOTE_DIR/$bn' 2>/dev/null || echo 0" | tr -d '\r')"
            if [[ "$FORCE_PUSH" == "1" || "$rem_sz" != "$local_sz" ]]; then
                echo "  Pushing $bn ($local_sz B)..."
                "$ADB_BIN" push "$dpk" "$REMOTE_DIR/$bn" >/dev/null
            fi
        fi
    done

    if [[ -d "$GAME_DIR/RES" ]]; then
        rem_res_cnt="$("$ADB_BIN" shell "ls '$REMOTE_DIR/RES' 2>/dev/null | wc -l" | tr -d '\r')"
        if [[ "$FORCE_PUSH" == "1" || "$rem_res_cnt" -lt 200 ]]; then
            STAGE_RES="$(mktemp -d)"
            find "$GAME_DIR/RES" -maxdepth 1 -type f ! -name 'H*.bin' -exec cp -f {} "$STAGE_RES/" \;
            echo "  Pushing RES/ (excluding H*.bin for M*.bin SD fallback)..."
            "$ADB_BIN" push "$STAGE_RES/." "$REMOTE_DIR/RES/" >/dev/null
            rm -rf "$STAGE_RES"
        else
            echo "  RES/ already populated on device ($rem_res_cnt files); skipping push."
        fi
    fi

    if [[ -d "$GAME_DIR/dw8_save/TecmoKoei" ]]; then
        echo "  Syncing dw8_save/TecmoKoei..."
        "$ADB_BIN" push "$GAME_DIR/dw8_save/TecmoKoei/." "$REMOTE_DIR/dw8_save/TecmoKoei/" >/dev/null
    fi
else
    echo "[1/5] Skipping external asset push (--skip-push)"
fi

# 2. Install APK & permissions
echo "[2/5] Installing $APK_PATH ..."
"$ADB_BIN" install -r -g "$APK_PATH"
"$ADB_BIN" shell "appops set com.dw8recomp MANAGE_EXTERNAL_STORAGE allow || true"

# 3. Launch & capture telemetry
echo "[3/5] Launching com.dw8recomp/.MainActivity (${DURATION_SEC}s telemetry capture)..."
"$ADB_BIN" logcat -c
"$ADB_BIN" shell "am force-stop com.dw8recomp || true"
"$ADB_BIN" shell "am start -n com.dw8recomp/.MainActivity --es game_dir '$REMOTE_DIR' --ez autoLaunch true"
SLEEP_MAIN=$(( DURATION_SEC > 10 ? DURATION_SEC - 10 : 10 ))
sleep "$SLEEP_MAIN"

# Direct Y700 sysfs sampling
SYSFS_STR="$("$ADB_BIN" shell '
bat=$(cat /sys/class/thermal/thermal_zone67/temp 2>/dev/null || echo -1)
sf=$(cat /sys/class/thermal/thermal_zone60/temp 2>/dev/null || echo -1)
sb=$(cat /sys/class/thermal/thermal_zone61/temp 2>/dev/null || echo -1)
su=$(cat /sys/class/thermal/thermal_zone65/temp 2>/dev/null || echo -1)
vn=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null || echo 0)
in=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null || echo 0)
pn=$(cat /sys/class/power_supply/battery/power_now 2>/dev/null || echo 0)
echo "$bat $sf $sb $su $vn $in $pn"
' | tr -d '\r')"
read -r BAT_MC SK_F SK_B SK_U V_NOW I_NOW P_NOW <<<"$SYSFS_STR"
SYSFS_BAT="$(awk "BEGIN { if ($BAT_MC > 0) printf \"%.2f\", $BAT_MC/1000.0; else print -1 }")"
SYSFS_SKIN="$(awk "BEGIN { m=$SK_F; if ($SK_B>m) m=$SK_B; if ($SK_U>m) m=$SK_U; if (m>0) printf \"%.2f\", m/1000.0; else print -1 }")"
SYSFS_PWR="$(awk "BEGIN { if ($P_NOW > 0) printf \"%.3f\", $P_NOW/1e6; else if ($V_NOW > 0 && $I_NOW != 0) { p=($V_NOW*$I_NOW)/1e12; if (p<0) p=-p; printf \"%.3f\", p; } else print -1 }")"

# 4. Background & lock-screen swapchain hot-recovery stress test
echo "[4/5] Running background & lock-screen swapchain hot-recovery stress test..."
"$ADB_BIN" shell "input keyevent KEYCODE_HOME"
sleep 2
"$ADB_BIN" shell "am start -n com.dw8recomp/.MainActivity"
sleep 3
"$ADB_BIN" shell "input keyevent KEYCODE_POWER"
sleep 2
"$ADB_BIN" shell "input keyevent KEYCODE_WAKEUP && wm dismiss-keyguard && am start -n com.dw8recomp/.MainActivity"
sleep 5

# 5. Collect and parse logcat
echo "[5/5] Parsing logcat & sysfs telemetry..."
LOG_OUT="$REPO_ROOT/build/android_arm64/y700_verify_logcat.txt"
"$ADB_BIN" logcat -d -s DW8JNI:I DW8Vk:I DW8Sched:I DW8Telemetry:I > "$LOG_OUT"
"$ADB_BIN" shell "am force-stop com.dw8recomp || true"

parse_and_assert_telemetry "$LOG_OUT" "$SYSFS_PWR" "$SYSFS_BAT" "$SYSFS_SKIN"
