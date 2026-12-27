@echo off
setlocal EnableExtensions EnableDelayedExpansion
set "SCRIPT=%~dp0safety_guard.py"

REM 1. Prefer real python / python3 on PATH (skip Microsoft Store WindowsApps stubs)
for /f "delims=" %%I in ('where python 2^>nul') do (
    set "CAND=%%I"
    if /I "!CAND:WindowsApps=!"=="!CAND!" (
        "!CAND!" "%SCRIPT%" %*
        exit /b !ERRORLEVEL!
    )
)
for /f "delims=" %%I in ('where python3 2^>nul') do (
    set "CAND=%%I"
    if /I "!CAND:WindowsApps=!"=="!CAND!" (
        "!CAND!" "%SCRIPT%" %*
        exit /b !ERRORLEVEL!
    )
)

REM 2. Check Python Launcher `py`
where py >nul 2>nul
if not errorlevel 1 (
    py -3 "%SCRIPT%" %*
    exit /b !ERRORLEVEL!
)

REM 3. Reuse verified native Windows Python 3.13 bundled locally (~31 ms warm start)
set "LOCAL_PY=%LOCALAPPDATA%\Programs\WorkBuddy\resources\vendor\python\python.exe"
if exist "%LOCAL_PY%" (
    "%LOCAL_PY%" "%SCRIPT%" %*
    exit /b !ERRORLEVEL!
)

REM 4. Final fallback: WSL2 Ubuntu-24.04 python3 (suppress WSL stderr notice)
wsl.exe -d Ubuntu-24.04 -- python3 /mnt/d/BaiduNetdiskDownload/wushuang7/dw8-recomp/.agents/hooks/safety_guard.py %* 2>nul
exit /b !ERRORLEVEL!
