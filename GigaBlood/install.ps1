<#
.SYNOPSIS
    1-Line Web Installer for GIGA-BLOOD (Windows 10/11 x64).
    Usage: irm https://raw.githubusercontent.com/Namiumm/GIGA-BLOOD/main/install.ps1 | iex
#>
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$repo = "Namiumm/GIGA-BLOOD"
$fallbackUrl = "https://github.com/Namiumm/GIGA-BLOOD/releases/download/v4.0.5/GIGA-BLOOD-v4.0.5-WIN64.zip"
$zipUrl = $fallbackUrl

Write-Host "==> Fetching latest GIGA-BLOOD release..." -ForegroundColor Cyan
try {
    $rel = Invoke-RestMethod -Uri "https://api.github.com/repos/$repo/releases/latest" -Headers @{ "User-Agent" = "GigaBlood-Installer" } -TimeoutSec 15
    $asset = $rel.assets | Where-Object { $_.name -like "GIGA-BLOOD-*-WIN64.zip" } | Select-Object -First 1
    if ($asset -and $asset.browser_download_url) {
        $zipUrl = $asset.browser_download_url
        Write-Host "    Found $($rel.tag_name): $($asset.name)" -ForegroundColor Gray
    }
} catch {
    Write-Host "    Using direct v4.0.5 release URL..." -ForegroundColor DarkGray
}

$tmpRoot = Join-Path $env:TEMP "GigaBlood-WebInstall"
$zipFile = Join-Path $tmpRoot "GIGA-BLOOD-WIN64.zip"
$extDir  = Join-Path $tmpRoot "pkg"

Remove-Item $tmpRoot -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $extDir | Out-Null

Write-Host "==> Downloading $zipUrl ..." -ForegroundColor Cyan
Invoke-WebRequest -Uri $zipUrl -OutFile $zipFile -UseBasicParsing

Write-Host "==> Extracting package..." -ForegroundColor Cyan
Expand-Archive -Path $zipFile -DestinationPath $extDir -Force

$installer = Join-Path $extDir "INSTALL-DESKTOP.ps1"
if (-not (Test-Path $installer)) {
    throw "INSTALL-DESKTOP.ps1 not found inside downloaded archive."
}

Write-Host "==> Running GIGA-BLOOD installer (accept the UAC prompt)..." -ForegroundColor Cyan
& powershell.exe -NoProfile -ExecutionPolicy Bypass -File $installer
$ec = $LASTEXITCODE

Remove-Item $tmpRoot -Recurse -Force -ErrorAction SilentlyContinue
if ($ec -ne 0) {
    throw "Installer exited with code $ec"
}
