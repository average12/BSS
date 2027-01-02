# GIGA-BLOOD 1-Line In-Place Patcher (Windows 10/11 x64)
# Hot-swaps Giga.exe and GigaUI.exe to the latest release while preserving config.json & virtual USB drivers.
function Invoke-GigaBloodPatch {
    param(
        [string]$Repo = "Namiumm/BSS",
        [string]$FallbackVersion = "v4.0.6"
    )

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

    $ver = $FallbackVersion
    $zipUrl = "https://github.com/$Repo/releases/download/$ver/GIGA-BLOOD-$ver-WIN64.zip"

    Write-Host "==> Checking latest GIGA-BLOOD release on github.com/$Repo..." -ForegroundColor Cyan
    try {
        $rel = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/releases/latest" -Headers @{ "User-Agent" = "GigaBlood-Patcher" } -TimeoutSec 15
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

    try {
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
Start-Sleep -Milliseconds 600
Copy-Item '$newGiga' '$installDir\Giga.exe' -Force
Copy-Item '$newUi' '$installDir\GigaUI.exe' -Force
"@

        $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
            [Security.Principal.WindowsBuiltInRole]::Administrator
        )
        Write-Host "==> Patching $installDir (preserving config.json & routing)..." -ForegroundColor Cyan
        if ($isAdmin) {
            Invoke-Expression $swapScript
        } else {
            $p = Start-Process powershell.exe -ArgumentList "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", "`"$swapScript`"" -Verb RunAs -Wait -PassThru
            if ($p.ExitCode -ne 0) { throw "Elevated binary swap failed (exit code $($p.ExitCode))" }
        }

        Start-Process -FilePath "$installDir\Giga.exe" -ArgumentList "--minimized" -WorkingDirectory $installDir
        Start-Sleep -Milliseconds 1200
        if ($wasUiRunning) {
            Start-Process -FilePath "$installDir\GigaUI.exe" -WorkingDirectory $installDir
        }

        Write-Host "Patched GIGA-BLOOD to $ver cleanly! Config preserved." -ForegroundColor Green
    } finally {
        Remove-Item $tmpRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}

Invoke-GigaBloodPatch