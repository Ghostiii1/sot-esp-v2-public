# Build sotdrv.sys + SeaOverlay.exe (v6.3 debug-ring)
# Run as normal user. No admin required for build.

$ErrorActionPreference = 'Stop'
$root    = $PSScriptRoot
$sot_esp = Join-Path $root "sot_esp"

Write-Host "==========================================="
Write-Host " Build driver + overlay (v6.3 debug-ring)"
Write-Host "==========================================="
Write-Host ""

# Resolve msbuild via vswhere
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    Write-Host "FEHLER: vswhere.exe nicht gefunden unter $vswhere" -ForegroundColor Red
    Write-Host "Visual Studio 2019/2022 mit 'Desktop development with C++' + WDK muss da sein."
    Read-Host "Enter zum Beenden"
    exit 1
}
$msbuild = & $vswhere -latest -requires Microsoft.Component.MSBuild -find "MSBuild\**\Bin\MSBuild.exe" | Select-Object -First 1
if (-not $msbuild -or -not (Test-Path $msbuild)) {
    Write-Host "FEHLER: msbuild nicht gefunden via vswhere" -ForegroundColor Red
    Read-Host "Enter zum Beenden"
    exit 1
}
Write-Host "MSBUILD = $msbuild"
Write-Host ""

# 1. Driver
Write-Host "[1/2] Bau Driver (sotdrv.sys)..." -ForegroundColor Cyan
$drvProj = Join-Path $sot_esp "driver\driver.vcxproj"
& $msbuild $drvProj /p:Configuration=Release /p:Platform=x64 /p:SignMode=Off /nologo /verbosity:minimal
if ($LASTEXITCODE -ne 0) {
    Write-Host "DRIVER BUILD FAILED (exit $LASTEXITCODE)" -ForegroundColor Red
    Read-Host "Enter zum Beenden"
    exit 1
}
Write-Host ""

# 2. Overlay - forced /t:Rebuild so config.hpp changes always propagate even
#    when msbuild's incremental tracking misses a header dep.
Write-Host "[2/2] Bau Overlay (SeaOverlay.exe) [FORCED REBUILD]..." -ForegroundColor Cyan
# VS2022 (version 17) emits sea_esp.sln; VS18+ emits sea_esp.slnx. Both work with msbuild.
$sln  = Join-Path $sot_esp "build\sea_esp.sln"
$slnx = Join-Path $sot_esp "build\sea_esp.slnx"
if ((Test-Path $slnx) -and -not (Test-Path $sln)) { $sln = $slnx }
if (-not (Test-Path $sln)) {
    Write-Host "       build\sea_esp.sln fehlt - CMake configure wird einmal ausgefuehrt..." -ForegroundColor Yellow
    # Resolve cmake: PATH first, then VS bundled cmake via vswhere.
    $cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
    if (-not $cmake) {
        $vsRoot = & $vswhere -latest -property installationPath 2>$null | Select-Object -First 1
        if ($vsRoot) {
            $candidate = Join-Path $vsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
            if (Test-Path $candidate) { $cmake = $candidate }
        }
    }
    if (-not $cmake) {
        Write-Host "FEHLER: cmake.exe nicht gefunden (nicht in PATH, nicht in VS)" -ForegroundColor Red
        Read-Host "Enter zum Beenden"
        exit 1
    }
    Write-Host "       CMake: $cmake" -ForegroundColor DarkGray
    $buildDir = Join-Path $sot_esp "build"
    if (-not (Test-Path $buildDir)) { New-Item -ItemType Directory -Path $buildDir | Out-Null }
    Push-Location $buildDir
    & $cmake .. -A x64
    $cmakeExit = $LASTEXITCODE
    Pop-Location
    if (Test-Path $slnx) { $sln = $slnx }
    if ($cmakeExit -ne 0 -or -not (Test-Path $sln)) {
        Write-Host "CMAKE CONFIGURE FAILED (exit $cmakeExit)" -ForegroundColor Red
        Read-Host "Enter zum Beenden"
        exit 1
    }
}
& $msbuild $sln /t:Rebuild /p:Configuration=Release /p:Platform=x64 /nologo /verbosity:minimal
if ($LASTEXITCODE -ne 0) {
    Write-Host "OVERLAY BUILD FAILED (exit $LASTEXITCODE)" -ForegroundColor Red
    Read-Host "Enter zum Beenden"
    exit 1
}
Write-Host ""

Write-Host "==========================================="  -ForegroundColor Green
Write-Host " BUILD OK"                                    -ForegroundColor Green
Write-Host "==========================================="  -ForegroundColor Green

$drvOut = Join-Path $sot_esp "driver\build\x64\Release\sotdrv.sys"
$ovOut  = Join-Path $sot_esp "build\Release\SeaOverlay.exe"

if (Test-Path $drvOut) {
    Get-FileHash $drvOut -Algorithm SHA256 | Format-List Hash
    Get-ChildItem $drvOut | Format-List Name, Length, LastWriteTime
}
if (Test-Path $ovOut) {
    Get-ChildItem $ovOut | Format-List Name, Length, LastWriteTime
}


