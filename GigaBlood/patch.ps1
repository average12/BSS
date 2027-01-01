<#
.SYNOPSIS
    1-Line In-Place Patcher for existing GIGA-BLOOD installs (Windows 10/11 x64).
    Hot-swaps Giga.exe and GigaUI.exe to the latest release while preserving your config.json,
    virtual USB audio driver, and shortcuts untouched.
    Usage: irm https://raw.githubusercontent.com/Namiumm/GIGA-BLOOD/main/patch.ps1 | iex
#>
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$installDir = "C:\Program Files\Giga"
if (-not (Test-Path $installDir)) {
    if (Test-Path "C:\Program Files\Bettter Sound System\Giga.exe") {
        $installDir = "C:\Program Files\Bettter Sound System"
    } else {
        New-Item -ItemType Directory -Force -Path $installDir | Out-Null
    }
}

$repo = "Namiumm/GIGA-BLOOD"
$fallbackUrl = "https://github.com/Namiumm/GIGA-BLOOD/releases/download/v4.0.5/GIGA-BLOOD-v4.0.5-WIN64.zip"
$zipUrl = $fallbackUrl
$ver = "v4.0.5"

Write-Host "==> Checking latest GIGA-BLOOD release..." -ForegroundColor Cyan
try {
    $rel = Invoke-RestMethod -Uri "https://api.github.com/repos/$repo/releases/latest" -Headers @{ "User-Agent" = "GigaBlood-Patcher" } -TimeoutSec 15
    $asset = $rel.assets | Where-Object { $_.name -like "GIGA-BLOOD-*-WIN64.zip" } | Select-Object -First 1
    if ($asset -and $asset.browser_download_url) {
        $zipUrl = $asset.browser_download_url
        $ver = $rel.tag_name
        Write-Host "    Found $ver ($($asset.name))" -ForegroundColor Gray
    }
} catch {
    Write-Host "    Using direct $ver release URL..." -ForegroundColor DarkGray
}

$tmpRoot = Join-Path $env:TEMP "GigaBlood-Patch"
$zipFile = Join-Path $tmpRoot "GIGA-BLOOD-PATCH.zip"
$extDir  = Join-Path $tmpRoot "pkg"

Remove-Item $tmpRoot -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $extDir | Out-Null

Write-Host "==> Downloading $ver..." -ForegroundColor Cyan
Invoke-WebRequest -Uri $zipUrl -OutFile $zipFile -UseBasicParsing
Expand-Archive -Path $zipFile -DestinationPath $extDir -Force

$newGiga = Join-Path $extDir "prebuilt\Giga.exe"
$newUi   = Join-Path $extDir "prebuilt\GigaUI.exe"
if (-not (Test-Path $newGiga) -or -not (Test-Path $newUi)) {
    throw "Prebuilt binaries not found inside downloaded release archive."
}

$wasUiRunning = @(Get-Process -Name GigaUI -ErrorAction SilentlyContinue).Count -gt 0

$swapScript = @"
`$ErrorActionPreference = 'Stop'
Get-Process GigaUI, Giga -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 450
Copy-Item '$newGiga' '$installDir\Giga.exe' -Force
Copy-Item '$newUi' '$installDir\GigaUI.exe' -Force
"@

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator
)
Write-Host "==> Patching $installDir (your config.json & routing stay untouched)..." -ForegroundColor Cyan
if ($isAdmin) {
    Invoke-Expression $swapScript
} else {
    $p = Start-Process powershell.exe -ArgumentList "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", "`"$swapScript`"" -Verb RunAs -Wait -PassThru
    if ($p.ExitCode -ne 0) { throw "Elevated binary swap failed (exit code $($p.ExitCode))" }
}

# Launch Giga.exe on the interactive user desktop (unelevated when possible so Explorer tray never hits UIPI!)
$launchedInteractive = $false
if ($isAdmin) {
    try {
        $tn = "GigaBloodLaunchOnce"
        Unregister-ScheduledTask -TaskName $tn -Confirm:$false -ErrorAction SilentlyContinue
        $act = New-ScheduledTaskAction -Execute "$installDir\Giga.exe" -Argument "--minimized" -WorkingDirectory $installDir
        $princ = New-ScheduledTaskPrincipal -UserId "$env:USERDOMAIN\$env:USERNAME" -LogonType Interactive -RunLevel Limited
        Register-ScheduledTask -TaskName $tn -Action $act -Principal $princ -Force | Out-Null
        Start-ScheduledTask -TaskName $tn
        Start-Sleep -Milliseconds 1200
        Unregister-ScheduledTask -TaskName $tn -Confirm:$false -ErrorAction SilentlyContinue
        $launchedInteractive = $true
    } catch {}
}
if (-not $launchedInteractive) {
    Start-Process -FilePath "$installDir\Giga.exe" -ArgumentList "--minimized" -WorkingDirectory $installDir
    Start-Sleep -Milliseconds 1200
}

# Pin GIGA-BLOOD directly visible on Windows 11 taskbar tray (not hidden inside ^ overflow)
$nis = "HKCU:\Control Panel\NotifyIconSettings"
if (Test-Path $nis) {
    Get-ChildItem $nis -ErrorAction SilentlyContinue | ForEach-Object {
        $p = Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue
        if (($p.ExecutablePath -like "*\Giga.exe") -or ($p.InitialTooltip -like "*GIGA-BLOOD*")) {
            Set-ItemProperty -Path $_.PSPath -Name "IsPromoted" -Value 1 -Type DWord -ErrorAction SilentlyContinue
        }
    }
}

if ($wasUiRunning) {
    Start-Process -FilePath "$installDir\GigaUI.exe" -WorkingDirectory $installDir
}

Remove-Item $tmpRoot -Recurse -Force -ErrorAction SilentlyContinue
Write-Host "Patched GIGA-BLOOD to $ver cleanly! Config preserved." -ForegroundColor Green
