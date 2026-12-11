@echo off
setlocal
REM Idempotent installer for the WHQL-signed usbip-win2 virtual USB host controller
REM Enables unlimited (>3) zero-crosstalk BSS Virtual Audio Microphones via native usbaudio.sys
pnputil /enum-devices /deviceids 2>nul | findstr /i "ROOT\USBIP_WIN2\UDE" >nul
if %errorlevel%==0 (
    exit /b 0
)
if exist "%~dp0usbip2_ude.inf" (
    pnputil /add-driver "%~dp0usbip2_ude.inf" >nul 2>&1
    if exist "%~dp0..\devnode.exe" (
        "%~dp0..\devnode.exe" install "%~dp0usbip2_ude.inf" "ROOT\USBIP_WIN2\UDE" >nul 2>&1
    )
)
exit /b 0
