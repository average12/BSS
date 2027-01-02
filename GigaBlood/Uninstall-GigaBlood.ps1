<#
.SYNOPSIS
    Cleanly uninstalls GIGA-BLOOD (binaries, shortcuts, Startup key, Add/Remove Programs entry).
    User audio routing config (%APPDATA%\BettterSoundSystem\config.json) is preserved unless -PurgeConfig is set.
#>
param(
    [string]$InstallDir = "C:\Program Files\Giga",
    [switch]$PurgeConfig
)

$ErrorActionPreference = 'Stop'

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator
)
if (-not $isAdmin) {
    $argList = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"", "-InstallDir", "`"$InstallDir`"")
    if ($PurgeConfig) { $argList += "-PurgeConfig" }
    $p = Start-Process -FilePath "powershell.exe" -ArgumentList $argList -Verb RunAs -Wait -PassThru
    exit $p.ExitCode
}

Write-Host "==> Stopping GIGA-BLOOD processes..." -ForegroundColor Cyan
Get-Process GigaUI, Giga -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 500

Remove-ItemProperty -Path "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run" -Name "Giga" -ErrorAction SilentlyContinue
Remove-Item -Path "HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\GigaBlood" -Recurse -Force -ErrorAction SilentlyContinue
Remove-Item (Join-Path $env:ProgramData "Microsoft\Windows\Start Menu\Programs\GIGA BLOOD.lnk") -Force -ErrorAction SilentlyContinue
Remove-Item (Join-Path ([Environment]::GetFolderPath("CommonDesktopDirectory")) "GIGA BLOOD.lnk") -Force -ErrorAction SilentlyContinue

if ($PurgeConfig) {
    Remove-Item (Join-Path $env:APPDATA "BettterSoundSystem") -Recurse -Force -ErrorAction SilentlyContinue
}

if (Test-Path $InstallDir) {
    $inInstallDir = $PSScriptRoot.TrimEnd('\').Equals($InstallDir.TrimEnd('\'), [System.StringComparison]::OrdinalIgnoreCase)
    if ($inInstallDir) {
        Start-Process -FilePath "cmd.exe" -ArgumentList "/c timeout /t 2 /nobreak >nul & rmdir /s /q `"$InstallDir`"" -WindowStyle Hidden
    } else {
        Remove-Item $InstallDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

Write-Host "GIGA-BLOOD uninstalled cleanly." -ForegroundColor Green
