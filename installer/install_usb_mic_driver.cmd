@echo off
setlocal
set "LOG=%TEMP%\bss_usb_driver_install.log"
set "DRV=%~dp0"
set "APP=%~dp0.."

echo [BSS Virtual Audio Driver Install %DATE% %TIME%] > "%LOG%"
echo DRV=%DRV% >> "%LOG%"
echo APP=%APP% >> "%LOG%"

REM 1. Install WHQL-signed usbip2_filter companion extension INF for USB\ROOT_HUB30
if exist "%DRV%usbip2_filter.inf" (
    echo Installing usbip2_filter.inf... >> "%LOG%"
    "%SystemRoot%\System32\pnputil.exe" /add-driver "%DRV%usbip2_filter.inf" /install >> "%LOG%" 2>&1
)

REM 2. Always stage usbip2_ude.inf into DriverStore
if exist "%DRV%usbip2_ude.inf" (
    echo Staging usbip2_ude.inf... >> "%LOG%"
    "%SystemRoot%\System32\pnputil.exe" /add-driver "%DRV%usbip2_ude.inf" >> "%LOG%" 2>&1
)

REM 3. If VHCI controller is already live & responding, we are done (idempotent upgrade!)
if not exist "%APP%\usbip.exe" goto :install_vhci
set "PORTTMP=%TEMP%\bss_usbip_port_%RANDOM%.tmp"
"%APP%\usbip.exe" port > "%PORTTMP%" 2>&1
set "PORT_EC=%errorlevel%"
type "%PORTTMP%" >> "%LOG%"
if not "%PORT_EC%"=="0" goto :cleanup_porttmp
findstr /i /c:"error" /c:"failed" "%PORTTMP%" >nul 2>&1
if errorlevel 1 (
    del /q "%PORTTMP%" >nul 2>&1
    echo VHCI controller already active and responding. >> "%LOG%"
    exit /b 0
)
:cleanup_porttmp
del /q "%PORTTMP%" >nul 2>&1

:install_vhci

REM 4. Otherwise create & bind the ROOT\USBIP_WIN2\UDE Emulated Host Controller node
if exist "%DRV%usbip2_ude.inf" (
    if exist "%APP%\devnode.exe" (
        echo Running devnode.exe install... >> "%LOG%"
        "%APP%\devnode.exe" install "%DRV%usbip2_ude.inf" "ROOT\USBIP_WIN2\UDE" >> "%LOG%" 2>&1
    )
)

REM 5. Re-apply filter extension INF so it binds cleanly to the new ROOT_HUB30
if exist "%DRV%usbip2_filter.inf" (
    "%SystemRoot%\System32\pnputil.exe" /add-driver "%DRV%usbip2_filter.inf" /install >> "%LOG%" 2>&1
)

REM 6. Final verification
if exist "%APP%\usbip.exe" (
    echo Final usbip.exe port check: >> "%LOG%"
    "%APP%\usbip.exe" port >> "%LOG%" 2>&1
    echo Final exit code: %errorlevel% >> "%LOG%"
)
exit /b 0
