#Requires -Version 5.1
<#
.SYNOPSIS
One-click Lenovo Legion Y700 Gen 5 (TB323FU) deployment & hardware acceptance suite.

.DESCRIPTION
1. Runs binary SPIR-V LRZ & pure-FP32 preflight gate via aot_harness.py --scan-spv.
2. Verifies adb connection to Y700 Gen 5 (arm64-v8a / TB323FU).
3. Pushes/mounts external DW8 assets (Launch.exe, LINKDATA.IDX, LINKDATA0..3.BIN,
   full RES/ including all 47 H*.bin HD FMVs, DW8_DLC_00..03.dpk) to /sdcard/DW8,
   and initializes isolated QA save vault /sdcard/DW8/qa_sandbox (leaving user
   saves in /sdcard/DW8/dw8_save untouched).
4. Installs build/android_arm64/dw8-recomp-y700.apk and grants MANAGE_EXTERNAL_STORAGE.
5. Runs live gameplay in isolated qa_sandbox + lock-screen / background swapchain
   hot-recovery stress test, scans any dumped on-device .spv via aot_harness.py --scan-spv,
   and asserts telemetry (FPS 60.0 +/-0.5, P99 < 17.5 ms, VUID == 0, high_risk_hits == 0,
   power < 7.0 W, Battery < 36.0 C, Skin < 40.0 C, hot_recovery_ms < 20.0 ms).
#>
[CmdletBinding()]
param(
    [string]$GameDir = "D:\BaiduNetdiskDownload\wushuang7\DW8_RP6_Test\DW8",
    [string]$ApkPath = "",
    [string]$RemoteDir = "/sdcard/DW8",
    [string]$QaSandboxDir = "",
    [string]$SpvDir = "",
    [string]$AllowTexkill = "sm3_ps_source_texkill",
    [string]$AotHarnessPath = "",
    [switch]$Stage1ColdPso,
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

if ([string]::IsNullOrWhiteSpace($QaSandboxDir)) {
    $QaSandboxDir = ($RemoteDir.TrimEnd('/')) + "/qa_sandbox"
}
if ([string]::IsNullOrWhiteSpace($AotHarnessPath)) {
    $AotHarnessPath = Join-Path (Split-Path -Parent $RepoRoot) "aot-skills\harness\aot_harness.py"
}

function Invoke-SpvLrzFp32Gate {
    param([string]$TargetSpvDir = "")
    if (-not (Test-Path $AotHarnessPath)) {
        throw "aot_harness.py not found at $AotHarnessPath"
    }
    if (-not [string]::IsNullOrWhiteSpace($TargetSpvDir)) {
        Write-Host "[SPV-GATE] Scanning SPIR-V directory via aot_harness.py --scan-spv: $TargetSpvDir"
        if (-not [string]::IsNullOrWhiteSpace($AllowTexkill)) {
            & python $AotHarnessPath --scan-spv $TargetSpvDir --allow-texkill $AllowTexkill
        } else {
            & python $AotHarnessPath --scan-spv $TargetSpvDir
        }
        if ($LASTEXITCODE -ne 0) { throw "aot_harness.py --scan-spv failed on $TargetSpvDir" }
        return
    }
    if (Get-Command wsl -ErrorAction SilentlyContinue) {
        $wslRepo = (& wsl wslpath -a ($RepoRoot -replace '\\','/')).Trim()
        $wslHarness = (& wsl wslpath -a ($AotHarnessPath -replace '\\','/')).Trim()
        Write-Host "[SPV-GATE] Dumping & scanning 19 LRZ/FP32 SPIR-V fixtures via WSL2 + aot_harness.py --scan-spv..."
        & wsl -e bash "$wslRepo/tools/android/deploy_and_verify_y700.sh" --spv-gate-only --aot-harness "$wslHarness"
        if ($LASTEXITCODE -ne 0) { throw "SPIR-V LRZ/FP32 fixture gate failed" }
    } else {
        throw "SpvDir not provided and WSL unavailable to generate SPIR-V fixtures"
    }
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
    $hrVals = New-Object System.Collections.Generic.List[long]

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
        if ($line -match 'high_risk_hits\s*[:=]\s*([0-9]+)') {
            $hrVals.Add([long]$Matches[1])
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
        if (-not $Stage1ColdPso) {
            $failures.Add("Missing pso_misses telemetry in logcat (expected pso_misses == 0)")
        }
    } else {
        $maxMiss = ($psoMissVals | Measure-Object -Maximum).Maximum
        $lbl = if ($Stage1ColdPso) { "stage1 cold allowed" } else { "limit == 0" }
        Write-Host ("[METRIC] PSO misses:      {0} ({1})" -f $maxMiss, $lbl)
        if (-not $Stage1ColdPso -and $maxMiss -ne 0) {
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

    if ($hrVals.Count -gt 0) {
        $maxHr = ($hrVals | Measure-Object -Maximum).Maximum
        Write-Host ("[METRIC] High-risk stubs: {0} (limit == 0)" -f $maxHr)
        if ($maxHr -ne 0) {
            $failures.Add("high_risk_hits == $maxHr (expected 0)")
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
    Write-Host "RepoRoot:     $RepoRoot"
    Write-Host "ApkPath:      $ApkPath (exists=$(Test-Path $ApkPath))"
    Write-Host "GameDir:      $GameDir (exists=$(Test-Path $GameDir))"
    Write-Host "RemoteDir:    $RemoteDir"
    Write-Host "QaSandboxDir: $QaSandboxDir (user dw8_save strictly isolated)"
    Invoke-SpvLrzFp32Gate -TargetSpvDir $SpvDir
    $sampleLog = @(
        "I/DW8JNI  ( 1000): fps=60.0 p99_ms=14.20 pso_misses=0 vuid_errors=0 high_risk_hits=0 Pwr=5.85W power_w=5.85 Bat=33.4C bat_c=33.4 Skin=37.2C skin_c=37.2 hot_recovery_ms=11.40 frames=1800",
        "I/DW8Vk   ( 1000): frame=1800 fps=60.00 p99_ms=14.10 pso_misses=0 hot_recovery_ms=11.40 vuid=0",
        "I/DW8Sched( 1000): fps=60.0 p99_ms=14.20 frames=1800 target_ns=13333333 actual_ns=13200000",
        "I/DW8Telemetry( 1000): Pwr=5.85W power_w=5.85 Bat=33.4C bat_c=33.4 Skin=37.2C skin_c=37.2 SoC=58.0C gpu=Adreno840v2 busy=62% (Bypass) gov=NORMAL pe=1 fdm=0 drs=0",
        "I/DW8JNI  ( 1000): nativeSetSurface(create) completed in 11.40 ms hot_recovery_ms=11.40"
    )
    Parse-And-AssertTelemetry -LogLines $sampleLog
    exit 0
}

Invoke-SpvLrzFp32Gate -TargetSpvDir $SpvDir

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

# 1. Push / mount external game data (full RES/ including all 47 H*.bin, DLC .dpk) + initialize isolated QA sandbox
if (-not $SkipPush) {
    if (-not (Test-Path $GameDir)) {
        throw "Game directory not found: $GameDir"
    }
    Write-Host "[1/5] Syncing external DW8 assets to $RemoteDir (isolated QA vault: $QaSandboxDir) ..."
    & adb shell "mkdir -p '$RemoteDir/RES'" | Out-Null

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

    # Push full RES/ including all 47 H*.bin HD FMVs (D-01 Option B: NEVER strip H*.bin)
    $resDir = Join-Path $GameDir "RES"
    if (Test-Path $resDir) {
        $remResCnt = [int]((& adb shell "ls '$RemoteDir/RES' 2>/dev/null | wc -l" | Out-String).Trim())
        $hasH0 = (& adb shell "[ -f '$RemoteDir/RES/H00000.bin' ] && echo 1 || echo 0" | Out-String).Trim()
        if ($ForcePush -or $remResCnt -lt 240 -or $hasH0 -ne "1") {
            Write-Host "  Pushing full RES/ (including all 47 H*.bin HD FMVs)..."
            & adb push "$resDir/." "$RemoteDir/RES/" | Out-Null
        } else {
            Write-Host "  RES/ already populated on device ($remResCnt files, H00000.bin present); skipping push."
        }
    }

    # Initialize isolated QA save vault (M-09: never touch $RemoteDir/dw8_save)
    Write-Host "  Initializing isolated QA save vault at $QaSandboxDir (leaving $RemoteDir/dw8_save untouched)..."
    & adb shell "rm -rf '$QaSandboxDir' && mkdir -p '$QaSandboxDir/TecmoKoei/Shin Sangokumusou 7 TC/Savedata'" | Out-Null
    $saveSrc = Join-Path $GameDir "dw8_save\TecmoKoei"
    if (Test-Path $saveSrc) {
        Write-Host "  Seeding QA sandbox save data into $QaSandboxDir/TecmoKoei..."
        & adb push "$saveSrc/." "$QaSandboxDir/TecmoKoei/" | Out-Null
    }
} else {
    Write-Host "[1/5] Skipping external asset push (-SkipPush); ensuring isolated QA save vault $QaSandboxDir..."
    & adb shell "mkdir -p '$QaSandboxDir/TecmoKoei/Shin Sangokumusou 7 TC/Savedata'" | Out-Null
}

# 2. Install APK + permissions
Write-Host "[2/5] Installing $ApkPath ..."
& adb install -r -g $ApkPath
& adb shell "appops set com.dw8recomp MANAGE_EXTERNAL_STORAGE allow || true"

# 3. Launch app inside isolated QA save vault & run gameplay + lock-screen/background hot-recovery test
$qaEnvOverride = "DW8_QA_SANDBOX_DIR=$QaSandboxDir;DW8_DOCS_DIR=$QaSandboxDir"
Write-Host "[3/5] Launching com.dw8recomp/.MainActivity (${DurationSec}s telemetry capture, qa_sandbox=$QaSandboxDir)..."
& adb logcat -c
& adb shell "am force-stop com.dw8recomp || true"
& adb shell "am start -n com.dw8recomp/.MainActivity --es game_dir '$RemoteDir' --es dw8_env '$qaEnvOverride' --ez autoLaunch true"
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

# 5. Collect logcat, scan any on-device dumped SPIR-V modules, and verify telemetry
Write-Host "[5/5] Parsing logcat, scanning on-device SPIR-V dumps (if any), & sysfs telemetry..."
$logDump = & adb logcat -d -s DW8JNI:I DW8Vk:I DW8Sched:I DW8Telemetry:I DW8Diag:I
& adb shell "am force-stop com.dw8recomp || true"

$remoteSpvList = (& adb shell "find '$RemoteDir/diag' /sdcard/Download -maxdepth 3 -name '*.spv' 2>/dev/null" | Out-String).Split("`n") | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne "" }
if ($remoteSpvList.Count -gt 0) {
    $devSpvTmp = Join-Path $env:TEMP ("dw8_dev_spv_" + [Guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Path $devSpvTmp | Out-Null
    try {
        foreach ($rspv in $remoteSpvList) {
            $leaf = Split-Path -Leaf $rspv
            & adb pull $rspv (Join-Path $devSpvTmp $leaf) | Out-Null
        }
        Invoke-SpvLrzFp32Gate -TargetSpvDir $devSpvTmp
    } finally {
        Remove-Item -Recurse -Force $devSpvTmp -ErrorAction SilentlyContinue
    }
}

$logOutPath = Join-Path $RepoRoot "build\android_arm64\y700_verify_logcat.txt"
$logDump | Out-File -FilePath $logOutPath -Encoding utf8
Parse-And-AssertTelemetry -LogLines $logDump -SysfsPowerW $sysfsPwrW -SysfsBatC $sysfsBatC -SysfsSkinC $sysfsSkinC
