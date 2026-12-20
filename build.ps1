param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [switch]$RunTests
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$env:PATH = "$env:USERPROFILE\.cargo\bin;$env:PATH"

# Locate CMake (PATH or Visual Studio installation)
$cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
if (-not $cmake) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vsPath = & $vswhere -latest -products * -property installationPath
        $cand = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
        if (Test-Path $cand) { $cmake = $cand }
    }
}
if (-not $cmake) { throw "CMake not found. Install CMake or Visual Studio C++ CMake tools." }

Write-Host "==> Building AVX2+FMA DeepFilterNet 3 DLL (BssDeepFilter)..." -ForegroundColor Cyan
Push-Location (Join-Path $root "BssDeepFilter")
try {
    $prevFlags = $env:RUSTFLAGS
    $env:RUSTFLAGS = "-C target-cpu=x86-64-v3"
    if ($Configuration -eq "Release") { cargo build --release } else { cargo build }
    $env:RUSTFLAGS = $prevFlags
    if ($LASTEXITCODE -ne 0) { throw "BssDeepFilter build failed" }
} finally {
    Pop-Location
}

Write-Host "==> Building native C++20 BssAudioEngine ($Configuration x64)..." -ForegroundColor Cyan
$engSrc = Join-Path $root "BssAudioEngine"
$engBld = Join-Path $engSrc "build"
if (-not (Test-Path (Join-Path $engBld "CMakeCache.txt"))) {
    & $cmake -S $engSrc -B $engBld -A x64
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed" }
}
& $cmake --build $engBld --config $Configuration --parallel
if ($LASTEXITCODE -ne 0) { throw "BssAudioEngine build failed" }

if ($RunTests) {
    Write-Host "==> Running C++ DSP & Engine unit tests..." -ForegroundColor Cyan
    Copy-Item -Force (Join-Path $root "BssDeepFilter\target\$($Configuration.ToLower())\bss_deepfilter.dll") (Join-Path $engBld "$Configuration\bss_deepfilter.dll")
    & (Join-Path $engBld "$Configuration\BssEngineTests.exe")
    if ($LASTEXITCODE -ne 0) { throw "C++ unit tests failed" }
}

Write-Host "==> Building native Rust BettterSoundSystem ($Configuration x64)..." -ForegroundColor Cyan
Push-Location (Join-Path $root "BssRust")
try {
    if ($Configuration -eq "Release") { cargo build --release } else { cargo build }
    if ($LASTEXITCODE -ne 0) { throw "Rust app build failed" }
} finally {
    Pop-Location
}

$cfgLower = $Configuration.ToLower()
$outDir = Join-Path $root "BssRust\target\$cfgLower"
Copy-Item -Force (Join-Path $engBld "$Configuration\BssAudioEngine.dll") (Join-Path $outDir "BssAudioEngine.dll")
Copy-Item -Force (Join-Path $engBld "$Configuration\BssVstScanner.exe") (Join-Path $outDir "BssVstScanner.exe")
Copy-Item -Force (Join-Path $root "BssDeepFilter\target\$cfgLower\bss_deepfilter.dll") (Join-Path $outDir "bss_deepfilter.dll")

Write-Host "`nBuild succeeded! Executable:" -ForegroundColor Green
Write-Host "  $(Join-Path $outDir 'BettterSoundSystem.exe')"
