@echo off
setlocal
title GIGA-BLOOD v4.0.5 Installer
echo Installing GIGA-BLOOD v4.0.5...
echo.
if not exist "%~dp0INSTALL-DESKTOP.ps1" goto :from_zip
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0INSTALL-DESKTOP.ps1" %*
goto :done

:from_zip
echo Detected launch from inside an unextracted ZIP archive.
echo Searching Downloads and Desktop to extract automatically...
powershell.exe -NoProfile -ExecutionPolicy Bypass -Command "$dirs = @((Join-Path $env:USERPROFILE 'Downloads'), (Join-Path $env:USERPROFILE 'Desktop'), (Join-Path $env:USERPROFILE 'OneDrive\Downloads')); $z = $dirs | Where-Object { Test-Path $_ } | ForEach-Object { Get-ChildItem $_ -Filter 'GIGA-BLOOD*.zip' -File -ErrorAction SilentlyContinue } | Sort-Object LastWriteTime -Descending | Select-Object -First 1; if (-not $z) { Write-Host ''; Write-Host 'Could not locate GIGA-BLOOD-v4.0.5-WIN64.zip automatically.' -ForegroundColor Yellow; Write-Host 'Please right-click the ZIP file, choose Extract All, then double-click Install-GigaBlood.cmd.' -ForegroundColor White; exit 2 }; Write-Host ('Extracting ' + $z.FullName + ' ...') -ForegroundColor Cyan; $ext = Join-Path $env:TEMP 'GigaBlood-Install'; Remove-Item $ext -Recurse -Force -ErrorAction SilentlyContinue; Expand-Archive -Path $z.FullName -DestinationPath $ext -Force; $ps = Join-Path $ext 'INSTALL-DESKTOP.ps1'; if (-not (Test-Path $ps)) { Write-Host 'INSTALL-DESKTOP.ps1 not found inside ZIP.' -ForegroundColor Red; exit 3 }; & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $ps; exit $LASTEXITCODE"

:done
if errorlevel 1 goto :failed
echo.
echo GIGA-BLOOD v4.0.5 is installed and running!
ping -n 3 127.0.0.1 >nul
exit /b 0

:failed
set "EC=%errorlevel%"
echo.
echo Installation did not complete (exit code %EC%).
pause
exit /b %EC%
