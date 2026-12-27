#Requires -Version 5.1
<#
.SYNOPSIS
One-click Lenovo Legion Y700 Gen 5 (TB323FU) deployment & hardware acceptance suite.

.DESCRIPTION
1. Verifies adb connection to Y700 Gen 5 (arm64-v8a / TB323FU).
2. Pushes/mounts external DW8 assets (Launch.exe, LINKDATA.IDX, LINKDATA0..3.BIN,
   RES/ without H*.bin, DW8_DLC_00..03.dpk, and dw8_save/TecmoKoei) to /sdcard/DW8.
3. Installs build/android_arm64/dw8-recomp-y700.apk and grants MANAGE_EXTERNAL_STORAGE.
4. Runs live gameplay + lock-screen / background swapchain hot-recovery stress test.
5. Parses logcat + on-device sysfs telemetry and asserts:
   - VK_GOOGLE_display_timing 120 Hz 2:1 lock -> 60.0 FPS (+/-0.5)
   - P99 frame time < 17.5 ms
   - pso_misses == 0
   - Heavy-scene total device power < 7.0 W
   - Battery < 36.0 C, Skin < 40.0 C
   - Swapchain hot-recovery < 20.0 ms
#>
[CmdletBinding()]
param(
    [string]$GameDir = "D:\BaiduNetdiskDownload\wushuang7\DW8_RP6_Test\DW8",
    [string]$ApkPath = "",
    [string]$RemoteDir = "/sdcard/DW8",
    [int]$DurationSec = 45,
    [switch]$SkipPush,
    [switch]$ForcePush,
    [string]$LogcatFile = "",
    [switch]$DryRun
)

$ErrorActionPreference = "Stop"

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot = (Resolve-Path (Join-Path $ScriptDir "..\..")).Path
if ([string]::IsNullOrWhiteSpace($ApkPath)) {
    $ApkPath = Join-Path $RepoRoot "build\android_arm64\dw8-recomp-y700.apk"
}
if (-not (Test-Path $GameDir)) {
    $FallbackDir = "D:\BaiduNetdiskDownload\wushuang7\DW8"
    if (Test-Path $FallbackDir) { $GameDir = $FallbackDir }
}

function Parse-And-AssertTelemetry {
    param(
        [string[]]$LogLines,
        [double]$SysfsPowerW = -1.0,
        [double]$SysfsBatC = -1.0,
        [double]$SysfsSkinC = -1.0
    )

    $fpsVals = New-Object System.Collections.Generic.List[double]
    $p99Vals = New-Object System.Collections.Generic.List[double]
    $psoMissVals = New-Object System.Collections.Generic.List[long]
    $pwrVals = New-Object System.Collections.Generic.List[double]
    $batVals = New-Object System.Collections.Generic.List[double]
    $skinVals = New-Object System.Collections.Generic.List[double]
    $recovVals = New-Object System.Collections.Generic.List[double]
    $vuidVals = New-Object System.Collections.Generic.List[long]

    foreach ($line in $LogLines) {
        if ($line -match '(?:fps|FPS)\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)') {
            $fpsVals.Add([double]$Matches[1])
        }
        if ($line -match '(?:p99_ms|P99|p99)\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)\s*(?:ms)?') {
            $p99Vals.Add([double]$Matches[1])
        }
        if ($line -match 'pso_misses\s*[:=]\s*([0-9]+)') {
            $psoMissVals.Add([long]$Matches[1])
        }
        if ($line -match '(?:vuid_errors|vuid)\s*[:=]\s*([0-9]+)') {
            $vuidVals.Add([long]$Matches[1])
        }
        if ($line -match 'power_w\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)') {
            $pwrVals.Add([double]$Matches[1])
        } elseif ($line -match 'Pwr=([0-9]+(?:\.[0-9]+)?)W') {
            $pwrVals.Add([double]$Matches[1])
        }
        if ($line -match 'bat_c\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)') {
            $batVals.Add([double]$Matches[1])
        } elseif ($line -match 'Bat=([0-9]+(?:\.[0-9]+)?)C') {
            $batVals.Add([double]$Matches[1])
        }
        if ($line -match 'skin_c\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)') {
            $skinVals.Add([double]$Matches[1])
        } elseif ($line -match 'Skin=([0-9]+(?:\.[0-9]+)?)C') {
            $skinVals.Add([double]$Matches[1])
        }
        if ($line -match 'hot_recovery_ms\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)') {
            $recovVals.Add([double]$Matches[1])
        } elseif ($line -match 'nativeSetSurface\(create\)\s+completed\s+in\s+([0-9]+(?:\.[0-9]+)?)\s*ms') {
            $recovVals.Add([double]$Matches[1])
        }
    }

    if ($SysfsPowerW -ge 0.0) { $pwrVals.Add($SysfsPowerW) }
    if ($SysfsBatC   -ge 0.0) { $batVals.Add($SysfsBatC) }
    if ($SysfsSkinC  -ge 0.0) { $skinVals.Add($SysfsSkinC) }

    $failures = New-Object System.Collections.Generic.List[string]

    if ($fpsVals.Count -eq 0) {
        $failures.Add("Missing FPS telemetry in logcat (expected 60.0 FPS +/-0.5)")
    } else {
        $avgFps = ($fpsVals | Measure-Object -Average).Average
        Write-Host ("[METRIC] FPS (120Hz 2:1): {0:N2} FPS (samples={1})" -f $avgFps, $fpsVals.Count)
        if ($avgFps -lt 59.5 -or $avgFps -gt 60.5) {
            $failures.Add(("FPS {0:N2} outside 60.0 +/- 0.5" -f $avgFps))
        }
    }

    if ($p99Vals.Count -eq 0) {
        $failures.Add("Missing P99 frame latency telemetry in logcat (expected < 17.5 ms)")
    } else {
        $maxP99 = ($p99Vals | Measure-Object -Maximum).Maximum
        Write-Host ("[METRIC] P99 frame time:  {0:N2} ms (limit < 17.5 ms)" -f $maxP99)
        if ($maxP99 -ge 17.5) {
            $failures.Add(("P99 {0:N2} ms >= 17.5 ms" -f $maxP99))
        }
    }

    if ($psoMissVals.Count -eq 0) {
        $failures.Add("Missing pso_misses telemetry in logcat (expected pso_misses == 0)")
    } else {
        $maxMiss = ($psoMissVals | Measure-Object -Maximum).Maximum
        Write-Host ("[METRIC] PSO misses:      {0} (limit == 0)" -f $maxMiss)
        if ($maxMiss -ne 0) {
            $failures.Add("pso_misses == $maxMiss (expected 0)")
        }
    }

    if ($vuidVals.Count -gt 0) {
        $maxVuid = ($vuidVals | Measure-Object -Maximum).Maximum
        Write-Host ("[METRIC] VUID errors:     {0} (limit == 0)" -f $maxVuid)
        if ($maxVuid -ne 0) {
            $failures.Add("vuid_errors == $maxVuid (expected 0)")
        }
    }

    if ($pwrVals.Count -eq 0) {
        $failures.Add("Missing device power telemetry (expected < 7.0 W)")
    } else {
        $avgPwr = ($pwrVals | Measure-Object -Average).Average
        Write-Host ("[METRIC] Device power:    {0:N2} W (limit < 7.0 W)" -f $avgPwr)
        if ($avgPwr -ge 7.0) {
            $failures.Add(("Power {0:N2} W >= 7.0 W" -f $avgPwr))
        }
    }

    if ($batVals.Count -eq 0) {
        $failures.Add("Missing battery temperature telemetry (expected < 36.0 C)")
    } else {
        $maxBat = ($batVals | Measure-Object -Maximum).Maximum
        Write-Host ("[METRIC] Battery temp:    {0:N1} C (limit < 36.0 C)" -f $maxBat)
        if ($maxBat -ge 36.0) {
            $failures.Add(("Battery temp {0:N1} C >= 36.0 C" -f $maxBat))
        }
    }

    if ($skinVals.Count -eq 0) {
        $failures.Add("Missing skin temperature telemetry (expected < 40.0 C)")
    } else {
        $maxSkin = ($skinVals | Measure-Object -Maximum).Maximum
        Write-Host ("[METRIC] Skin temp:       {0:N1} C (limit < 40.0 C)" -f $maxSkin)
        if ($maxSkin -ge 40.0) {
            $failures.Add(("Skin temp {0:N1} C >= 40.0 C" -f $maxSkin))
        }
    }

    if ($recovVals.Count -eq 0) {
        $failures.Add("Missing swapchain hot-recovery timing (expected < 20.0 ms)")
    } else {
        $maxRec = ($recovVals | Measure-Object -Maximum).Maximum
        Write-Host ("[METRIC] Hot-recovery:    {0:N2} ms (limit < 20.0 ms)" -f $maxRec)
        if ($maxRec -ge 20.0) {
            $failures.Add(("Hot-recovery {0:N2} ms >= 20.0 ms" -f $maxRec))
        }
    }

    if ($failures.Count -gt 0) {
        Write-Error ("Y700 ACCEPTANCE FAILED:`n - " + ($failures -join "`n - "))
        exit 1
    }
    Write-Host "[PASS] ALL Y700 ON-DEVICE ACCEPTANCE GATES PASSED."
}

if (-not [string]::IsNullOrWhiteSpace($LogcatFile)) {
    if (-not (Test-Path $LogcatFile)) {
        throw "LogcatFile not found: $LogcatFile"
    }
    $lines = Get-Content -Path $LogcatFile
    Parse-And-AssertTelemetry -LogLines $lines
    exit 0
}

if ($DryRun) {
    Write-Host "=== DW8-Recomp Y700 Deploy & Verify (DRY RUN) ==="
    Write-Host "RepoRoot:  $RepoRoot"
    Write-Host "ApkPath:   $ApkPath (exists=$(Test-Path $ApkPath))"
    Write-Host "GameDir:   $GameDir (exists=$(Test-Path $GameDir))"
    Write-Host "RemoteDir: $RemoteDir"
    $sampleLog = @(
        "I/DW8JNI  ( 1000): fps=60.0 p99_ms=14.20 pso_misses=0 vuid_errors=0 Pwr=5.85W power_w=5.85 Bat=33.4C bat_c=33.4 Skin=37.2C skin_c=37.2 hot_recovery_ms=11.40 frames=1800",
        "I/DW8Vk   ( 1000): frame=1800 fps=60.00 p99_ms=14.10 pso_misses=0 hot_recovery_ms=11.40 vuid=0",
        "I/DW8Sched( 1000): fps=60.0 p99_ms=14.20 frames=1800 target_ns=13333333 actual_ns=13200000",
        "I/DW8Telemetry( 1000): Pwr=5.85W power_w=5.85 Bat=33.4C bat_c=33.4 Skin=37.2C skin_c=37.2 SoC=58.0C gpu=Adreno840v2 busy=62% (Bypass) gov=NORMAL pe=1 fdm=0 drs=0",
        "I/DW8JNI  ( 1000): nativeSetSurface(create) completed in 11.40 ms hot_recovery_ms=11.40"
    )
    Parse-And-AssertTelemetry -LogLines $sampleLog
    exit 0
}

if (-not (Test-Path $ApkPath)) {
    throw "APK not found at $ApkPath. Run tools/android/build_apk.sh first."
}
if (-not (Get-Command adb -ErrorAction SilentlyContinue)) {
    throw "adb executable not found in PATH."
}

Write-Host "=== DW8-Recomp Lenovo Legion Y700 Gen 5 Deploy & Verify ==="
$serial = (& adb get-serialno 2>$null | Out-String).Trim()
if ([string]::IsNullOrWhiteSpace($serial) -or $serial -eq "unknown") {
    throw "No Android device connected via adb."
}
$model = (& adb shell getprop ro.product.model | Out-String).Trim()
$abi = (& adb shell getprop ro.product.cpu.abi | Out-String).Trim()
Write-Host "Device: serial=$serial model=$model abi=$abi"
if ($abi -ne "arm64-v8a") {
    throw "Unsupported ABI '$abi' (expected arm64-v8a)."
}
if ($model -notmatch "TB323FU|Y700") {
    Write-Warning "Connected device model '$model' is not TB323FU (Legion Y700 Gen 5)."
}

# 1. Push / mount external game data (RES without H*.bin, DLC .dpk, dw8_save/TecmoKoei)
if (-not $SkipPush) {
    if (-not (Test-Path $GameDir)) {
        throw "Game directory not found: $GameDir"
    }
    Write-Host "[1/5] Syncing external DW8 assets to $RemoteDir ..."
    & adb shell "mkdir -p '$RemoteDir/RES' '$RemoteDir/dw8_save/TecmoKoei'" | Out-Null

    $coreFiles = @("Launch.exe", "LINKDATA.IDX", "LINKDATA0.BIN", "LINKDATA1.BIN", "LINKDATA2.BIN", "LINKDATA3.BIN")
    foreach ($f in $coreFiles) {
        $src = Join-Path $GameDir $f
        if (Test-Path $src) {
            $localSz = (Get-Item $src).Length
            $remSzStr = (& adb shell "stat -c '%s' '$RemoteDir/$f' 2>/dev/null || echo 0" | Out-String).Trim()
            if ($ForcePush -or ($remSzStr -ne "$localSz")) {
                Write-Host "  Pushing $f ($localSz B)..."
                & adb push $src "$RemoteDir/$f" | Out-Null
            }
        }
    }

    # Push DW8_DLC_00..03.dpk shards
    Get-ChildItem -Path $GameDir -Filter "DW8_DLC_*.dpk" -ErrorAction SilentlyContinue | ForEach-Object {
        $remSzStr = (& adb shell "stat -c '%s' '$RemoteDir/$($_.Name)' 2>/dev/null || echo 0" | Out-String).Trim()
        if ($ForcePush -or ($remSzStr -ne "$($_.Length)")) {
            Write-Host "  Pushing $($_.Name) ($($_.Length) B)..."
            & adb push $_.FullName "$RemoteDir/$($_.Name)" | Out-Null
        }
    }

    # Push RES/ excluding H*.bin (forces M*.bin SD movie fallback)
    $resDir = Join-Path $GameDir "RES"
    if (Test-Path $resDir) {
        $remResCnt = [int]((& adb shell "ls '$RemoteDir/RES' 2>/dev/null | wc -l" | Out-String).Trim())
        if ($ForcePush -or $remResCnt -lt 200) {
            $stageRes = Join-Path $env:TEMP "dw8_y700_res_stage"
            if (Test-Path $stageRes) { Remove-Item -Recurse -Force $stageRes }
            New-Item -ItemType Directory -Path $stageRes | Out-Null
            Get-ChildItem -Path $resDir -File | Where-Object { $_.Name -notlike "H*.bin" } | ForEach-Object {
                Copy-Item $_.FullName -Destination (Join-Path $stageRes $_.Name)
            }
            Write-Host "  Pushing RES/ (excluding H*.bin for M*.bin SD fallback)..."
            & adb push "$stageRes/." "$RemoteDir/RES/" | Out-Null
            Remove-Item -Recurse -Force $stageRes
        } else {
            Write-Host "  RES/ already populated on device ($remResCnt files); skipping push."
        }
    }

    # Push dw8_save/TecmoKoei
    $saveSrc = Join-Path $GameDir "dw8_save\TecmoKoei"
    if (Test-Path $saveSrc) {
        Write-Host "  Syncing dw8_save/TecmoKoei..."
        & adb push "$saveSrc/." "$RemoteDir/dw8_save/TecmoKoei/" | Out-Null
    }
} else {
    Write-Host "[1/5] Skipping external asset push (-SkipPush)"
}

# 2. Install APK + permissions
Write-Host "[2/5] Installing $ApkPath ..."
& adb install -r -g $ApkPath
& adb shell "appops set com.dw8recomp MANAGE_EXTERNAL_STORAGE allow || true"

# 3. Launch app & run gameplay + lock-screen/background hot-recovery test
Write-Host "[3/5] Launching com.dw8recomp/.MainActivity and running ${DurationSec}s telemetry capture..."
& adb logcat -c
& adb shell "am force-stop com.dw8recomp || true"
& adb shell "am start -n com.dw8recomp/.MainActivity --es game_dir '$RemoteDir' --ez autoLaunch true"
Start-Sleep -Seconds ([Math]::Max(10, $DurationSec - 10))

# Sample physical Y700 sysfs thermal & power nodes directly during active load
$batMc = [double]((& adb shell "cat /sys/class/thermal/thermal_zone67/temp 2>/dev/null || echo -1" | Out-String).Trim())
$skF = [double]((& adb shell "cat /sys/class/thermal/thermal_zone60/temp 2>/dev/null || echo -1" | Out-String).Trim())
$skB = [double]((& adb shell "cat /sys/class/thermal/thermal_zone61/temp 2>/dev/null || echo -1" | Out-String).Trim())
$skU = [double]((& adb shell "cat /sys/class/thermal/thermal_zone65/temp 2>/dev/null || echo -1" | Out-String).Trim())
$vNow = [double]((& adb shell "cat /sys/class/power_supply/battery/voltage_now 2>/dev/null || echo 0" | Out-String).Trim())
$iNow = [double]((& adb shell "cat /sys/class/power_supply/battery/current_now 2>/dev/null || echo 0" | Out-String).Trim())
$pNow = [double]((& adb shell "cat /sys/class/power_supply/battery/power_now 2>/dev/null || echo 0" | Out-String).Trim())

$sysfsBatC = if ($batMc -gt 0) { $batMc / 1000.0 } else { -1.0 }
$maxSkinMc = (@($skF, $skB, $skU) | Measure-Object -Maximum).Maximum
$sysfsSkinC = if ($maxSkinMc -gt 0) { $maxSkinMc / 1000.0 } else { -1.0 }
$sysfsPwrW = if ($pNow -gt 0) { $pNow / 1e6 } elseif ($vNow -gt 0 -and $iNow -ne 0) { [Math]::Abs($vNow * $iNow) / 1e12 } else { -1.0 }

Write-Host "[4/5] Executing background & lock-screen swapchain hot-recovery stress test..."
& adb shell "input keyevent KEYCODE_HOME"
Start-Sleep -Seconds 2
& adb shell "am start -n com.dw8recomp/.MainActivity"
Start-Sleep -Seconds 3
& adb shell "input keyevent KEYCODE_POWER"
Start-Sleep -Seconds 2
& adb shell "input keyevent KEYCODE_WAKEUP && wm dismiss-keyguard && am start -n com.dw8recomp/.MainActivity"
Start-Sleep -Seconds 5

# 5. Collect and verify logcat telemetry
Write-Host "[5/5] Parsing logcat & sysfs telemetry..."
$logDump = & adb logcat -d -s DW8JNI:I DW8Vk:I DW8Sched:I DW8Telemetry:I
& adb shell "am force-stop com.dw8recomp || true"

$logOutPath = Join-Path $RepoRoot "build\android_arm64\y700_verify_logcat.txt"
$logDump | Out-File -FilePath $logOutPath -Encoding utf8
Parse-And-AssertTelemetry -LogLines $logDump -SysfsPowerW $sysfsPwrW -SysfsBatC $sysfsBatC -SysfsSkinC $sysfsSkinC
