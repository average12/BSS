$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$stage = Join-Path $PSScriptRoot "stage"
$driverStage = Join-Path $stage "driver"
$distDir = Join-Path $root "dist"
$outMsi = Join-Path $distDir "BettterSoundSystem-4.0.5-x64.msi"

Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $driverStage, $distDir | Out-Null

# 1. Stage 100% Pure-Blood GIGA-BLOOD v4.0.3 binaries & icon (zero external engine DLLs!)
$gigaDist = Join-Path $root "GigaBlood\dist"
Copy-Item (Join-Path $gigaDist "Giga.exe") $stage -Force
Copy-Item (Join-Path $gigaDist "GigaUI.exe") $stage -Force
Copy-Item (Join-Path $root "GigaBlood\assets\giga.ico") (Join-Path $stage "giga.ico") -Force
Copy-Item (Join-Path $root "GigaBlood\assets\giga.ico") (Join-Path $stage "app.ico") -Force

# 2. Stage app-local VCRUNTIME140 CRT DLLs (zero VCRedist prerequisite on users' PCs)
$crtDir = (Get-ChildItem "C:\Program Files*\Microsoft Visual Studio\*\*\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT" -Directory -ErrorAction SilentlyContinue | Sort-Object FullName -Descending | Select-Object -First 1).FullName
if (!$crtDir) { $crtDir = "$env:SystemRoot\System32" }
foreach ($dll in @("vcruntime140.dll", "vcruntime140_1.dll")) {
    $p = Join-Path $crtDir $dll
    if (!(Test-Path $p)) { $p = Join-Path "$env:SystemRoot\System32" $dll }
    Copy-Item $p $stage -Force
}

# 3. Stage USB/IP CLI + WHQL-signed usbip2_ude driver package (~2.3 MB)
$usbipDir = @("C:\Program Files\USBip", "C:\Program Files\Giga", "C:\Program Files\Bettter Sound System") | Where-Object { Test-Path (Join-Path $_ "usbip.exe") } | Select-Object -First 1
if (!$usbipDir) { throw "Could not find usbip.exe / devnode.exe for Virtual USB Audio driver." }
foreach ($f in @("usbip.exe", "devnode.exe", "libusbip.dll", "resources.dll")) {
    Copy-Item (Join-Path $usbipDir $f) $stage -Force
}
$udeDir = (Get-ChildItem "C:\Windows\System32\DriverStore\FileRepository\usbip2_ude.inf_*" -Directory -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName
if (!$udeDir) { throw "Could not find WHQL usbip2_ude driver package in DriverStore." }
foreach ($f in @("usbip2_ude.inf", "usbip2_ude.cat", "usbip2_ude.sys")) {
    Copy-Item (Join-Path $udeDir $f) $driverStage -Force
}
$fltDir = (Get-ChildItem "C:\Windows\System32\DriverStore\FileRepository\usbip2_filter.inf_*" -Directory -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName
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
