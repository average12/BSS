$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$stage = Join-Path $PSScriptRoot "stage"
$driverStage = Join-Path $stage "driver"
$distDir = Join-Path $root "dist"
$outMsi = Join-Path $distDir "BettterSoundSystem-2.0.11-x64.msi"

New-Item -ItemType Directory -Force -Path $driverStage, $distDir | Out-Null

# 1. Stage app binaries & icon
$releaseDir = Join-Path $root "BssRust\target\release"
Copy-Item (Join-Path $releaseDir "BettterSoundSystem.exe") $stage -Force
Copy-Item (Join-Path $releaseDir "BssAudioEngine.dll") $stage -Force
Copy-Item (Join-Path $releaseDir "bss_deepfilter.dll") $stage -Force
Copy-Item (Join-Path $releaseDir "BssVstScanner.exe") $stage -Force
Copy-Item (Join-Path $root "assets\app.ico") $stage -Force

# 2. Stage app-local Microsoft VC++ Redistributable CRT DLLs
$crtDir = (Get-ChildItem "C:\Program Files*\Microsoft Visual Studio\*\*\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT" -Directory | Sort-Object FullName -Descending | Select-Object -First 1).FullName
if (!$crtDir) { throw "Could not find MSVC x64 CRT redist directory." }
foreach ($dll in @("msvcp140.dll", "msvcp140_1.dll", "vcruntime140.dll", "vcruntime140_1.dll", "concrt140.dll")) {
    Copy-Item (Join-Path $crtDir $dll) $stage -Force
}

# 3. Stage USB/IP CLI + WHQL-signed usbip2_ude driver package (only ~2.3 MB!)
$usbipDir = "C:\Program Files\USBip"
foreach ($f in @("usbip.exe", "devnode.exe", "libusbip.dll", "resources.dll")) {
    Copy-Item (Join-Path $usbipDir $f) $stage -Force
}
$udeDir = (Get-ChildItem "C:\Windows\System32\DriverStore\FileRepository\usbip2_ude.inf_*" -Directory | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName
if (!$udeDir) { throw "Could not find WHQL usbip2_ude driver package in DriverStore." }
foreach ($f in @("usbip2_ude.inf", "usbip2_ude.cat", "usbip2_ude.sys")) {
    Copy-Item (Join-Path $udeDir $f) $driverStage -Force
}
$fltDir = (Get-ChildItem "C:\Windows\System32\DriverStore\FileRepository\usbip2_filter.inf_*" -Directory | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName
if (!$fltDir) { throw "Could not find WHQL usbip2_filter companion driver package in DriverStore." }
foreach ($f in @("usbip2_filter.inf", "usbip2_filter.cat", "usbip2_filter.sys")) {
    Copy-Item (Join-Path $fltDir $f) $driverStage -Force
}
Copy-Item (Join-Path $PSScriptRoot "install_usb_mic_driver.cmd") $driverStage -Force

# 4. Build standalone compressed x64 MSI with WiX v5
$wix = Join-Path $env:USERPROFILE ".dotnet\tools\wix.exe"
if (!(Test-Path $wix)) { $wix = "wix" }

Push-Location $PSScriptRoot
try {
    & $wix build "BettterSoundSystem.wxs" `
        -arch x64 `
        -ext WixToolset.UI.wixext `
        -ext WixToolset.Util.wixext `
        -out $outMsi
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} finally {
    Pop-Location
}

$fi = Get-Item $outMsi
Write-Output ("Built standalone MSI: {0} ({1:N2} MB)" -f $fi.FullName, ($fi.Length / 1MB))
