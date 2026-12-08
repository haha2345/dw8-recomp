<#
.SYNOPSIS
    One-click Retroid Pocket 6 deployment script for dw8-recomp (BYOG).
.DESCRIPTION
    1. Installs build\android_arm64\dw8-recomp-rp6-debug.apk (which already bundles Turnip v26.0.0-R8 & v25.3.0-R11).
    2. Grants MANAGE_EXTERNAL_STORAGE (All Files Access) via appops so Android 11+ can read /storage/emulated/0/DW8.
    3. Pushes your local DW8 game assets to /storage/emulated/0/DW8 via ADB:
       -Mode Minimal (~7.2 GB, ~3 min): Launch.exe + LINKDATA.IDX + LINKDATA0..3.BIN + RES/B*.bin + RES/J*.bin (BGM/audio; skips 10,594 DLC files & WMV cutscenes for instant Day-1 FPS/render/audio bring-up).
       -Mode Full    (~24 GB): Core + full RES/ (streams via tar over ADB to avoid MTP/loose-file slowdown).
.EXAMPLE
    .\tools\android\deploy_rp6.ps1 -GameDir "D:\BaiduNetdiskDownload\wushuang7\DW8" -Mode Minimal
    .\tools\android\deploy_rp6.ps1 -GameDir "D:\BaiduNetdiskDownload\wushuang7\DW8" -Mode Full
#>
param(
    [string]$GameDir = "D:\BaiduNetdiskDownload\wushuang7\DW8",
    [string]$DeviceDir = "/storage/emulated/0/DW8",
    [ValidateSet("ApkOnly", "Minimal", "Full")]
    [string]$Mode = "Minimal"
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path "$PSScriptRoot\..\..").Path
$ApkPath  = Join-Path $RepoRoot "build\android_arm64\dw8-recomp-rp6-debug.apk"

if (-not (Get-Command adb -ErrorAction SilentlyContinue)) {
    throw "adb not found in PATH. Install Android Platform-Tools and enable USB Debugging on Retroid Pocket 6."
}
if (-not (Test-Path $ApkPath)) {
    throw "APK not found at $ApkPath. Run tools/android/build_apk.sh in WSL2 first."
}

Write-Host "=== [1/3] Checking ADB device ===" -ForegroundColor Cyan
$devs = (& adb devices) -join "`n"
Write-Host $devs
if ($devs -notmatch "\tdevice(\r|\n|$)") {
    throw "No authorized Android device detected. Connect Retroid Pocket 6 and accept USB Debugging."
}

Write-Host "`n=== [2/3] Installing APK (includes Turnip v26.0.0-R8 & v25.3.0-R11) ===" -ForegroundColor Cyan
& adb install -r "$ApkPath"
if ($LASTEXITCODE -ne 0) { throw "adb install failed" }

# Pre-grant All Files Access on Android 11+ (best-effort)
& adb shell appops set --uid com.dw8recomp MANAGE_EXTERNAL_STORAGE allow 2>$null | Out-Null
Write-Host "[OK] Installed com.dw8recomp and requested MANAGE_EXTERNAL_STORAGE." -ForegroundColor Green

if ($Mode -eq "ApkOnly") {
    Write-Host "`nDone (ApkOnly mode)." -ForegroundColor Green
    exit 0
}

Write-Host "`n=== [3/3] Pushing DW8 BYOG assets ($Mode mode) -> $DeviceDir ===" -ForegroundColor Cyan
$CoreFiles = @("Launch.exe", "LINKDATA.IDX", "LINKDATA0.BIN", "LINKDATA1.BIN", "LINKDATA2.BIN", "LINKDATA3.BIN")
foreach ($f in $CoreFiles) {
    $src = Join-Path $GameDir $f
    if (-not (Test-Path $src)) {
        throw "Missing required game file: $src"
    }
}

& adb shell "mkdir -p '$DeviceDir/RES'"
foreach ($f in $CoreFiles) {
    $src = Join-Path $GameDir $f
    Write-Host "  Pushing $f ..."
    & adb push "$src" "$DeviceDir/$f"
    if ($LASTEXITCODE -ne 0) { throw "adb push failed for $f" }
}

$ResDir = Join-Path $GameDir "RES"
if ($Mode -eq "Minimal") {
    Write-Host "  Streaming RES/B*.bin + RES/J*.bin (BGM & audio, ~550 MB)..."
    $TarExe = (Get-Command tar.exe -ErrorAction SilentlyContinue)
    if ($TarExe) {
        Push-Location $ResDir
        try {
            $audioFiles = Get-ChildItem -File | Where-Object { $_.Name -match '^[BJ].*\.bin$' } | ForEach-Object { $_.Name }
            if ($audioFiles.Count -gt 0) {
                & tar.exe -cf - -- $audioFiles | & adb shell "tar -xf - -C '$DeviceDir/RES'"
            }
        } finally {
            Pop-Location
        }
    } else {
        Get-ChildItem -Path $ResDir -File | Where-Object { $_.Name -match '^[BJ].*\.bin$' } | ForEach-Object {
            & adb push $_.FullName "$DeviceDir/RES/$($_.Name)" | Out-Null
        }
    }
    Write-Host "`n[OK] Minimal Day-1 package ready on RP6 (~7.2 GB)!" -ForegroundColor Green
    Write-Host "     Open 'DW8 Recomp (RP6)' on your handheld -> Launch Game."
} else {
    Write-Host "  Streaming full RES/ (10,909 files, ~17.4 GB) via tar pipe over ADB (much faster than MTP)..."
    & tar.exe -C "$GameDir" -cf - RES | & adb shell "tar -xf - -C '$DeviceDir'"
    if ($LASTEXITCODE -ne 0) { throw "tar stream push failed for RES/" }
    Write-Host "`n[OK] Full DW8 package ready on RP6 (~24.1 GB)!" -ForegroundColor Green
}

Write-Host "`nTip: To watch live logs on PC while testing:" -ForegroundColor Yellow
Write-Host "  adb logcat -s DW8JNI DW8Adreno AdrenoTools SDL" -ForegroundColor Gray
