#!/usr/bin/env bash
# tools/android/deploy_and_verify_y700.sh
#
# One-click Lenovo Legion Y700 Gen 5 (TB323FU) deployment & hardware acceptance suite.
#
# 1. Runs binary SPIR-V LRZ & pure-FP32 preflight gate via aot_harness.py --scan-spv.
# 2. Verifies adb connection to Y700 Gen 5 (arm64-v8a / TB323FU).
# 3. Pushes/mounts external DW8 assets (Launch.exe, LINKDATA.IDX, LINKDATA0..3.BIN,
#    full RES/ including all 47 H*.bin HD FMVs, DW8_DLC_00..03.dpk) to /sdcard/DW8,
#    and initializes isolated QA save vault /sdcard/DW8/qa_sandbox (leaving user
#    saves in /sdcard/DW8/dw8_save and /sdcard/DW8_Backups/saves untouched).
# 4. Installs build/android_arm64/dw8-recomp-y700.apk and grants MANAGE_EXTERNAL_STORAGE.
# 5. Runs live gameplay in isolated qa_sandbox + lock-screen/background swapchain
#    hot-recovery stress test, scans any dumped on-device .spv via aot_harness.py --scan-spv,
#    and asserts telemetry (FPS 60.0 +/-0.5, P99 < 17.5 ms, VUID == 0, high_risk_hits == 0,
#    power < 7.0 W, Bat < 36.0 C, Skin < 40.0 C, hot_recovery_ms < 20.0 ms).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

GAME_DIR="${DW8_GAME_DIR:-}"
if [[ -z "$GAME_DIR" ]]; then
    for cand_g in \
        "$REPO_ROOT/game_data/DW8" \
        "$HOME/DW8" \
        "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_RP6_Test/DW8" \
        "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8"; do
        if [[ -d "$cand_g" ]]; then
            GAME_DIR="$cand_g"
            break
        fi
    done
    [[ -z "$GAME_DIR" ]] && GAME_DIR="$HOME/DW8"
fi
APK_PATH="${DW8_APK_PATH:-$REPO_ROOT/build/android_arm64/dw8-recomp-y700.apk}"
REMOTE_DIR="/sdcard/DW8"
QA_SANDBOX_DIR=""
SPV_DIR=""
ALLOW_TEXKILL="sm3_ps_source_texkill"
AOT_HARNESS_PY="${AOT_HARNESS_PY:-$REPO_ROOT/../aot-skills/harness/aot_harness.py}"
STAGE1_COLD_PSO=0
DURATION_SEC=45
SKIP_PUSH=0
FORCE_PUSH=0
LOGCAT_FILE=""
DRY_RUN=0
SPV_GATE_ONLY=0
ADB_BIN="${ADB_BIN:-}"
if [[ -z "$ADB_BIN" ]]; then
    if command -v adb >/dev/null 2>&1; then
        ADB_BIN="adb"
    else
        for cand_adb in \
            "${ANDROID_HOME:-}/platform-tools/adb" \
            "${ANDROID_SDK_ROOT:-}/platform-tools/adb" \
            "$HOME/Library/Android/sdk/platform-tools/adb" \
            "$HOME/Android/Sdk/platform-tools/adb" \
            "$HOME/android-sdk/platform-tools/adb"; do
            if [[ -x "$cand_adb" ]]; then
                ADB_BIN="$cand_adb"
                break
            fi
        done
        [[ -z "$ADB_BIN" ]] && ADB_BIN="adb"
    fi
fi
host_file_size() { stat -c '%s' "$1" 2>/dev/null || stat -f '%z' "$1"; }

usage() {
    cat <<EOF
Usage: $0 [options]
  --game-dir <path>         External DW8 game directory (default: DW8_Canonical / DW8)
  --apk <path>              APK path (default: build/android_arm64/dw8-recomp-y700.apk)
  --remote-dir <path>       Device external storage dir (default: /sdcard/DW8)
  --qa-sandbox-dir <path>   Isolated on-device QA save vault (default: <remote-dir>/qa_sandbox)
  --spv-dir <path>          Directory of .spv modules to audit via aot_harness.py --scan-spv
  --allow-texkill <stems>   Comma-separated source OP_TEXKILL stems allowed to carry OpKill
  --aot-harness <path>      Path to aot_harness.py
  --stage1-cold-pso         Allow cold PSO misses > 0 during Stage 1 unprewarmed baseline runs
  --duration <sec>          Telemetry capture duration (default: 45)
  --skip-push               Skip pushing external game assets
  --force-push              Force re-push all external assets
  --logcat-file <path>      Parse & verify an existing logcat capture offline
  --spv-gate-only           Run only the built-in SPIR-V LRZ/FP32 gate and exit
  --dry-run                 Run built-in SPIR-V gate + qa_sandbox + telemetry parser self-test
  -h, --help                Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --game-dir)         GAME_DIR="$2"; shift 2 ;;
        --apk)              APK_PATH="$2"; shift 2 ;;
        --remote-dir)       REMOTE_DIR="$2"; shift 2 ;;
        --qa-sandbox-dir)   QA_SANDBOX_DIR="$2"; shift 2 ;;
        --spv-dir)          SPV_DIR="$2"; shift 2 ;;
        --allow-texkill)    ALLOW_TEXKILL="$2"; shift 2 ;;
        --aot-harness)      AOT_HARNESS_PY="$2"; shift 2 ;;
        --stage1-cold-pso)  STAGE1_COLD_PSO=1; shift ;;
        --duration)         DURATION_SEC="$2"; shift 2 ;;
        --skip-push)        SKIP_PUSH=1; shift ;;
        --force-push)       FORCE_PUSH=1; shift ;;
        --logcat-file)      LOGCAT_FILE="$2"; shift 2 ;;
        --spv-gate-only)    SPV_GATE_ONLY=1; shift ;;
        --dry-run)          DRY_RUN=1; shift ;;
        -h|--help)          usage; exit 0 ;;
        *)                  echo "[ERR] Unknown option: $1" >&2; usage; exit 2 ;;
    esac
done

if [[ -z "$QA_SANDBOX_DIR" ]]; then
    QA_SANDBOX_DIR="${REMOTE_DIR%/}/qa_sandbox"
fi

run_spv_lrz_fp32_gate() {
    local target_dir="${1:-$SPV_DIR}"
    if [[ ! -f "$AOT_HARNESS_PY" ]]; then
        echo "[ERR] aot_harness.py not found at $AOT_HARNESS_PY" >&2
        return 1
    fi
    if [[ -n "$target_dir" ]]; then
        echo "[SPV-GATE] Scanning SPIR-V directory via aot_harness.py --scan-spv: $target_dir"
        if [[ -n "$ALLOW_TEXKILL" ]]; then
            python3 "$AOT_HARNESS_PY" --scan-spv "$target_dir" --allow-texkill "$ALLOW_TEXKILL"
        else
            python3 "$AOT_HARNESS_PY" --scan-spv "$target_dir"
        fi
        return 0
    fi

    local cli_bin=""
    for cand in \
        "$REPO_ROOT/build/host_pc/dw8_shader_lift_cli" \
        "$REPO_ROOT/build/tools_shader_lift/dw8_shader_lift_cli"; do
        if [[ -x "$cand" ]]; then
            cli_bin="$cand"
            break
        fi
    done
    local host_cxx=""
    if command -v clang++ >/dev/null 2>&1; then
        host_cxx="clang++"
    elif command -v g++ >/dev/null 2>&1; then
        host_cxx="g++"
    fi
    if [[ -z "$cli_bin" && -n "$host_cxx" ]]; then
        local tmp_cli
        tmp_cli="$(mktemp /tmp/dw8_shader_lift_cli_XXXXXX)"
        "$host_cxx" -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter \
            -I"$REPO_ROOT/tools/shader_lift" \
            -I"$REPO_ROOT/runtime/w32_modern/rhi/re_spirv" \
            -I"$REPO_ROOT/third_party/dxvk/include/spirv/include" \
            "$REPO_ROOT/tools/shader_lift/sm3_ir.cpp" \
            "$REPO_ROOT/tools/shader_lift/sm3_spv_emit.cpp" \
            "$REPO_ROOT/runtime/w32_modern/rhi/re_spirv/re-spirv.cpp" \
            "$REPO_ROOT/tools/shader_lift/dw8_shader_lift_cli.cpp" \
            -lpthread -o "$tmp_cli"
        cli_bin="$tmp_cli"
    fi
    if [[ -z "$cli_bin" || ! -x "$cli_bin" ]]; then
        echo "[ERR] Could not locate or build dw8_shader_lift_cli for SPIR-V LRZ gate" >&2
        return 1
    fi
    local tmp_spv
    tmp_spv="$(mktemp -d)"
    "$cli_bin" --dump-lrz-fixtures "$tmp_spv"
    local allow_arg="$ALLOW_TEXKILL"
    if [[ -f "$tmp_spv/texkill_allowlist.txt" ]]; then
        allow_arg="$(paste -sd, "$tmp_spv/texkill_allowlist.txt")"
    fi
    echo "[SPV-GATE] Scanning 19 LRZ/FP32 SPIR-V fixtures via aot_harness.py --scan-spv..."
    python3 "$AOT_HARNESS_PY" --scan-spv "$tmp_spv" --allow-texkill "$allow_arg"
    rm -rf "$tmp_spv"
    if [[ "$cli_bin" == /tmp/dw8_shader_lift_cli_* ]]; then
        rm -f "$cli_bin"
    fi
}

parse_and_assert_telemetry() {
    local log_path="$1"
    local sysfs_pwr="${2:--1}"
    local sysfs_bat="${3:--1}"
    local sysfs_skin="${4:--1}"
    python3 - "$log_path" "$sysfs_pwr" "$sysfs_bat" "$sysfs_skin" "$STAGE1_COLD_PSO" <<'PY'
import re, sys
from pathlib import Path

log_text = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
sysfs_pwr = float(sys.argv[2])
sysfs_bat = float(sys.argv[3])
sysfs_skin = float(sys.argv[4])
stage1_cold_pso = int(sys.argv[5]) != 0

fps_vals = [float(m) for m in re.findall(r"(?:fps|FPS)\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)", log_text)]
p99_vals = [float(m) for m in re.findall(r"(?:p99_ms|P99|p99)\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)\s*(?:ms)?", log_text)]
pso_vals = [int(m)   for m in re.findall(r"pso_misses\s*[:=]\s*([0-9]+)", log_text)]
vuid_vals = [int(m)  for m in re.findall(r"(?:vuid_errors|vuid)\s*[:=]\s*([0-9]+)", log_text)]
hr_vals   = [int(m)  for m in re.findall(r"high_risk_hits\s*[:=]\s*([0-9]+)", log_text)]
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
    if not stage1_cold_pso:
        failures.append("Missing pso_misses telemetry (expected pso_misses == 0)")
else:
    max_miss = max(pso_vals)
    limit_lbl = "stage1 cold allowed" if stage1_cold_pso else "limit == 0"
    print(f"[METRIC] PSO misses:      {max_miss} ({limit_lbl})")
    if not stage1_cold_pso and max_miss != 0:
        failures.append(f"pso_misses == {max_miss} (expected 0)")

if vuid_vals:
    max_vuid = max(vuid_vals)
    print(f"[METRIC] VUID errors:     {max_vuid} (limit == 0)")
    if max_vuid != 0:
        failures.append(f"vuid_errors == {max_vuid} (expected 0)")

if hr_vals:
    max_hr = max(hr_vals)
    print(f"[METRIC] High-risk stubs: {max_hr} (limit == 0)")
    if max_hr != 0:
        failures.append(f"high_risk_hits == {max_hr} (expected 0)")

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

if [[ "$SPV_GATE_ONLY" == "1" ]]; then
    run_spv_lrz_fp32_gate "$SPV_DIR"
    exit 0
fi

if [[ "$DRY_RUN" == "1" ]]; then
    echo "=== DW8-Recomp Y700 Deploy & Verify (DRY RUN) ==="
    echo "APK:          $APK_PATH (exists=$( [[ -f "$APK_PATH" ]] && echo yes || echo no ))"
    echo "GameDir:      $GAME_DIR (exists=$( [[ -d "$GAME_DIR" ]] && echo yes || echo no ))"
    echo "RemoteDir:    $REMOTE_DIR"
    echo "QaSandboxDir: $QA_SANDBOX_DIR (user dw8_save strictly isolated)"
    run_spv_lrz_fp32_gate "$SPV_DIR"
    TMP_LOG="$(mktemp)"
    cat >"$TMP_LOG" <<'EOF'
I/DW8Vk   ( 1000): VK_GOOGLE_display_timing 120Hz 2:1 lock active frame=1800 fps=60.0 p99_ms=14.20 pso_misses=0 hot_recovery_ms=11.40 vuid=0
I/DW8Sched( 1000): fps=60.0 p99_ms=14.10
I/DW8Telemetry( 1000): Pwr=5.85W power_w=5.85 (Bypass) | Bat=33.4C bat_c=33.4 Skin=37.2C skin_c=37.2 SoC=58.0C | Adreno840v2 62%
I/DW8JNI  ( 1000): fps=60.0 p99_ms=14.20 pso_misses=0 vuid_errors=0 high_risk_hits=0 Pwr=5.85W power_w=5.85 Bat=33.4C bat_c=33.4 Skin=37.2C skin_c=37.2 hot_recovery_ms=11.40 frames=1800
I/DW8JNI  ( 1000): nativeSetSurface(create) completed in 11.40 ms hot_recovery_ms=11.40
EOF
    parse_and_assert_telemetry "$TMP_LOG"
    rm -f "$TMP_LOG"
    exit 0
fi

run_spv_lrz_fp32_gate "$SPV_DIR"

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
    echo "[1/5] Syncing external DW8 assets to $REMOTE_DIR (isolated QA vault: $QA_SANDBOX_DIR) ..."
    "$ADB_BIN" shell "mkdir -p '$REMOTE_DIR/RES'"

    for f in Launch.exe LINKDATA.IDX LINKDATA0.BIN LINKDATA1.BIN LINKDATA2.BIN LINKDATA3.BIN; do
        if [[ -f "$GAME_DIR/$f" ]]; then
            local_sz="$(host_file_size "$GAME_DIR/$f")"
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
            local_sz="$(host_file_size "$dpk")"
            rem_sz="$("$ADB_BIN" shell "stat -c '%s' '$REMOTE_DIR/$bn' 2>/dev/null || echo 0" | tr -d '\r')"
            if [[ "$FORCE_PUSH" == "1" || "$rem_sz" != "$local_sz" ]]; then
                echo "  Pushing $bn ($local_sz B)..."
                "$ADB_BIN" push "$dpk" "$REMOTE_DIR/$bn" >/dev/null
            fi
        fi
    done

    if [[ -d "$GAME_DIR/RES" ]]; then
        rem_res_cnt="$("$ADB_BIN" shell "ls '$REMOTE_DIR/RES' 2>/dev/null | wc -l" | tr -d '\r')"
        has_h0="$("$ADB_BIN" shell "[ -f '$REMOTE_DIR/RES/H00000.bin' ] && echo 1 || echo 0" | tr -d '\r')"
        if [[ "$FORCE_PUSH" == "1" || "$rem_res_cnt" -lt 240 || "$has_h0" != "1" ]]; then
            echo "  Pushing full RES/ (including all 47 H*.bin HD FMVs)..."
            "$ADB_BIN" push "$GAME_DIR/RES/." "$REMOTE_DIR/RES/" >/dev/null
        else
            echo "  RES/ already populated on device ($rem_res_cnt files, H00000.bin present); skipping push."
        fi
    fi

    echo "  Initializing isolated QA save vault at $QA_SANDBOX_DIR (leaving $REMOTE_DIR/dw8_save untouched)..."
    "$ADB_BIN" shell "rm -rf '$QA_SANDBOX_DIR' && mkdir -p '$QA_SANDBOX_DIR/TecmoKoei/Shin Sangokumusou 7 TC/Savedata'"
    if [[ -d "$GAME_DIR/dw8_save/TecmoKoei" ]]; then
        echo "  Seeding QA sandbox save data into $QA_SANDBOX_DIR/TecmoKoei..."
        "$ADB_BIN" push "$GAME_DIR/dw8_save/TecmoKoei/." "$QA_SANDBOX_DIR/TecmoKoei/" >/dev/null
    fi
else
    echo "[1/5] Skipping external asset push (--skip-push); refreshing isolated QA save vault $QA_SANDBOX_DIR..."
    "$ADB_BIN" shell "mkdir -p '$QA_SANDBOX_DIR/TecmoKoei/Shin Sangokumusou 7 TC/Savedata'"
fi

# 2. Install APK & permissions
echo "[2/5] Installing $APK_PATH ..."
"$ADB_BIN" install -r -g "$APK_PATH"
"$ADB_BIN" shell "appops set com.dw8recomp MANAGE_EXTERNAL_STORAGE allow || true"

# 3. Launch & capture telemetry inside isolated QA save vault (M-09)
QA_ENV_OVERRIDE="DW8_QA_SANDBOX_DIR=$QA_SANDBOX_DIR;DW8_DOCS_DIR=$QA_SANDBOX_DIR"
echo "[3/5] Launching com.dw8recomp/.MainActivity (${DURATION_SEC}s telemetry capture, qa_sandbox=$QA_SANDBOX_DIR)..."
"$ADB_BIN" logcat -c
"$ADB_BIN" shell "am force-stop com.dw8recomp || true"
"$ADB_BIN" shell "am start -n com.dw8recomp/.MainActivity --es game_dir '$REMOTE_DIR' --es dw8_env '$QA_ENV_OVERRIDE' --ez autoLaunch true"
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

# 5. Collect logcat, scan any on-device dumped SPIR-V modules, and assert telemetry
echo "[5/5] Parsing logcat, scanning on-device SPIR-V dumps (if any), & checking sysfs telemetry..."
LOG_OUT="$REPO_ROOT/build/android_arm64/y700_verify_logcat.txt"
"$ADB_BIN" logcat -d -s DW8JNI:I DW8Vk:I DW8Sched:I DW8Telemetry:I DW8Diag:I > "$LOG_OUT"
"$ADB_BIN" shell "am force-stop com.dw8recomp || true"

REMOTE_SPV_COUNT="$("$ADB_BIN" shell "find '$REMOTE_DIR/diag' /sdcard/Download -maxdepth 3 -name '*.spv' 2>/dev/null | wc -l" | tr -d '\r' || echo 0)"
if [[ "${REMOTE_SPV_COUNT:-0}" -gt 0 ]]; then
    DEV_SPV_TMP="$(mktemp -d)"
    while IFS= read -r rspv; do
        rspv="$(printf '%s' "$rspv" | tr -d '\r')"
        [[ -z "$rspv" ]] && continue
        "$ADB_BIN" pull "$rspv" "$DEV_SPV_TMP/$(basename "$rspv")" >/dev/null || true
    done < <("$ADB_BIN" shell "find '$REMOTE_DIR/diag' /sdcard/Download -maxdepth 3 -name '*.spv' 2>/dev/null")
    run_spv_lrz_fp32_gate "$DEV_SPV_TMP"
    rm -rf "$DEV_SPV_TMP"
fi

parse_and_assert_telemetry "$LOG_OUT" "$SYSFS_PWR" "$SYSFS_BAT" "$SYSFS_SKIN"
