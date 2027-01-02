<#
.SYNOPSIS
    1-Click Installer for GIGA-BLOOD (Giga.exe, GigaUI.exe, shortcuts, Startup, Add/Remove Programs).
    Installs into C:\Program Files\Giga, preserves existing Rust binaries as backups,
    promotes the Windows 11 system tray icon, and launches Giga.exe in the interactive desktop session.
#>
param(
    [string]$InstallDir = "C:\Program Files\Giga",
    [switch]$NoDesktopShortcut,
    [switch]$NoLaunch
)

$ErrorActionPreference = 'Stop'

# Self-elevate via UAC if not running as Administrator
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator
)
if (-not $isAdmin) {
    $argList = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"", "-InstallDir", "`"$InstallDir`"")
    if ($NoDesktopShortcut) { $argList += "-NoDesktopShortcut" }
    if ($NoLaunch) { $argList += "-NoLaunch" }
    try {
        $p = Start-Process -FilePath "powershell.exe" -ArgumentList $argList -Verb RunAs -Wait -PassThru
        exit $p.ExitCode
    } catch {
        Write-Host "Administrator permission (UAC) is required to install GIGA-BLOOD into $InstallDir." -ForegroundColor Red
        Write-Host $_ -ForegroundColor Yellow
        exit 1
    }
}

try {
    $root = $PSScriptRoot
    $binDir = if (Test-Path (Join-Path $root "prebuilt\Giga.exe")) {
        Join-Path $root "prebuilt"
    } elseif (Test-Path (Join-Path $root "dist\Giga.exe")) {
        Join-Path $root "dist"
    } else {
        throw "Prebuilt binaries not found in .\prebuilt or .\dist. Run .\BUILD-FROM-SOURCE.ps1 first."
    }

    $assetDir = Join-Path $root "assets"
    $gigaExe = Join-Path $binDir "Giga.exe"
    $uiExe = Join-Path $binDir "GigaUI.exe"
    $icoFile = if (Test-Path (Join-Path $binDir "giga.ico")) { Join-Path $binDir "giga.ico" } else { Join-Path $assetDir "giga.ico" }

    New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null

    Write-Host "Stopping running Giga / GigaUI processes..." -ForegroundColor Cyan
    Get-Process Giga, GigaUI, BettterSoundSystem -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 500

    if ((Test-Path "$InstallDir\Giga.exe") -and -not (Test-Path "$InstallDir\Giga.rust.bak.exe")) {
        Copy-Item "$InstallDir\Giga.exe" "$InstallDir\Giga.rust.bak.exe" -Force
    }
    if ((Test-Path "$InstallDir\GigaUI.exe") -and -not (Test-Path "$InstallDir\GigaUI.rust.bak.exe")) {
        Copy-Item "$InstallDir\GigaUI.exe" "$InstallDir\GigaUI.rust.bak.exe" -Force
    }
    if ((Test-Path "$InstallDir\giga.ico") -and -not (Test-Path "$InstallDir\giga.orig.bak.ico")) {
        Copy-Item "$InstallDir\giga.ico" "$InstallDir\giga.orig.bak.ico" -Force
    }

    Copy-Item $gigaExe "$InstallDir\Giga.exe" -Force
    Copy-Item $uiExe "$InstallDir\GigaUI.exe" -Force
    if (Test-Path $icoFile) {
        Copy-Item $icoFile "$InstallDir\giga.ico" -Force
        Copy-Item $icoFile "$InstallDir\app.ico" -Force
    }

    # Copy bundled engine/runtime DLLs if present in .\runtime or $binDir
    $runtimeDir = Join-Path $root "runtime"
    if (Test-Path $runtimeDir) {
        Get-ChildItem $runtimeDir -File | ForEach-Object {
            $dst = Join-Path $InstallDir $_.Name
            if (-not (Test-Path $dst)) {
                Copy-Item $_.FullName $dst -Force
            }
        }
    }
    foreach ($aux in @("vcruntime140.dll", "vcruntime140_1.dll", "usbip.exe", "devnode.exe", "libusbip.dll", "resources.dll")) {
        $auxSrc = Join-Path $binDir $aux
        if (Test-Path $auxSrc) {
            Copy-Item $auxSrc (Join-Path $InstallDir $aux) -Force
        }
    }

    # Copy uninstaller scripts into InstallDir so Add/Remove Programs works cleanly
    foreach ($un in @("Uninstall-GigaBlood.ps1", "Uninstall-GigaBlood.cmd")) {
        $unSrc = Join-Path $root $un
        if (Test-Path $unSrc) {
            Copy-Item $unSrc (Join-Path $InstallDir $un) -Force
        }
    }

    # Install WHQL-signed Virtual USB Audio driver if bundled alongside binaries
    $drvSrc = Join-Path $binDir "driver"
    if (Test-Path $drvSrc) {
        $drvDst = Join-Path $InstallDir "driver"
        New-Item -ItemType Directory -Force -Path $drvDst | Out-Null
        Copy-Item "$drvSrc\*" $drvDst -Force
        $drvCmd = Join-Path $drvDst "install_usb_mic_driver.cmd"
        if (Test-Path $drvCmd) {
            $prevPref = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            & cmd.exe /d /c "`"$drvCmd`""
            $ErrorActionPreference = $prevPref
        }
    }

    # Create Start Menu & optional Desktop shortcuts
    $wsh = New-Object -ComObject WScript.Shell
    $startMenuDir = Join-Path $env:ProgramData "Microsoft\Windows\Start Menu\Programs"
    $smLnk = $wsh.CreateShortcut((Join-Path $startMenuDir "GIGA BLOOD.lnk"))
    $smLnk.TargetPath = "$InstallDir\GigaUI.exe"
    $smLnk.WorkingDirectory = $InstallDir
    $smLnk.Description = "GIGA-BLOOD - Pure-Blood Windows Audio Mixer"
    if (Test-Path "$InstallDir\giga.ico") { $smLnk.IconLocation = "$InstallDir\giga.ico,0" }
    $smLnk.Save()

    if (-not $NoDesktopShortcut) {
        $pubDesktop = [Environment]::GetFolderPath("CommonDesktopDirectory")
        $dtLnk = $wsh.CreateShortcut((Join-Path $pubDesktop "GIGA BLOOD.lnk"))
        $dtLnk.TargetPath = "$InstallDir\GigaUI.exe"
        $dtLnk.WorkingDirectory = $InstallDir
        $dtLnk.Description = "GIGA-BLOOD - Pure-Blood Windows Audio Mixer"
        if (Test-Path "$InstallDir\giga.ico") { $dtLnk.IconLocation = "$InstallDir\giga.ico,0" }
        $dtLnk.Save()
    }

    # Ensure Windows Startup points to Giga.exe (never GigaUI.exe)
    $runKey = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
    New-Item -Path $runKey -Force | Out-Null
    Set-ItemProperty -Path $runKey -Name "Giga" -Value "`"$InstallDir\Giga.exe`" --minimized"

    # Register Add/Remove Programs uninstall entry
    $arpKey = "HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\GigaBlood"
    New-Item -Path $arpKey -Force | Out-Null
    Set-ItemProperty -Path $arpKey -Name "DisplayName" -Value "GIGA-BLOOD"
    Set-ItemProperty -Path $arpKey -Name "Publisher" -Value "GIGA-BLOOD"
    Set-ItemProperty -Path $arpKey -Name "InstallLocation" -Value $InstallDir
    if (Test-Path "$InstallDir\giga.ico") {
        Set-ItemProperty -Path $arpKey -Name "DisplayIcon" -Value "$InstallDir\giga.ico"
    }
    if (Test-Path "$InstallDir\Uninstall-GigaBlood.cmd") {
        Set-ItemProperty -Path $arpKey -Name "UninstallString" -Value "`"$InstallDir\Uninstall-GigaBlood.cmd`""
    }
    Set-ItemProperty -Path $arpKey -Name "NoModify" -Value 1 -Type DWord
    Set-ItemProperty -Path $arpKey -Name "NoRepair" -Value 1 -Type DWord

    Write-Host "Installed GIGA-BLOOD cleanly to $InstallDir" -ForegroundColor Green

    if (-not $NoLaunch) {
        # Launch Giga.exe in the interactive desktop user session (limited token) so the
        # Windows 11 system tray icon registers cleanly under Explorer even after UAC elevation.
        $launchedInteractive = $false
        try {
            $tn = "GigaBloodLaunchOnce"
            Unregister-ScheduledTask -TaskName $tn -Confirm:$false -ErrorAction SilentlyContinue
            $act = New-ScheduledTaskAction -Execute "$InstallDir\Giga.exe" -Argument "--minimized" -WorkingDirectory $InstallDir
            $princ = New-ScheduledTaskPrincipal -UserId "$env:USERDOMAIN\$env:USERNAME" -LogonType Interactive -RunLevel Limited
            Register-ScheduledTask -TaskName $tn -Action $act -Principal $princ -Force | Out-Null
            Start-ScheduledTask -TaskName $tn
            Start-Sleep -Milliseconds 1400
            Unregister-ScheduledTask -TaskName $tn -Confirm:$false -ErrorAction SilentlyContinue
            $launchedInteractive = $true
        } catch {}
        if (-not $launchedInteractive) {
            Start-Process -FilePath "$InstallDir\Giga.exe" -ArgumentList "--minimized" -WorkingDirectory $InstallDir
            Start-Sleep -Milliseconds 1400
        }
        $nis = "HKCU:\Control Panel\NotifyIconSettings"
        if (Test-Path $nis) {
            Get-ChildItem $nis -ErrorAction SilentlyContinue | ForEach-Object {
                $p = Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue
                if (($p.ExecutablePath -like "*\Giga.exe") -or ($p.InitialTooltip -like "*GIGA-BLOOD*")) {
                    Set-ItemProperty -Path $_.PSPath -Name "IsPromoted" -Value 1 -Type DWord -ErrorAction SilentlyContinue
                }
            }
        }
        Start-Process -FilePath "$InstallDir\GigaUI.exe" -WorkingDirectory $InstallDir
        Write-Host "Launched Giga.exe (System Tray) + GigaUI.exe!" -ForegroundColor Red
    }
} catch {
    Write-Host ""
    Write-Host "INSTALL FAILED: $_" -ForegroundColor Red
    if ([Environment]::UserInteractive) {
        Read-Host "Press Enter to close"
    }
    exit 1
}
