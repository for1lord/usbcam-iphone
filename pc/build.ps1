param(
    [string]$Clang = "clang++",
    [string]$OutDir = (Join-Path $PSScriptRoot "..\dist")
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$versionFile = Join-Path $root "VERSION"
if (-not (Test-Path $versionFile)) { throw "VERSION file not found: $versionFile" }
$version = (Get-Content $versionFile -Raw).Trim()
if (-not $version) { throw "VERSION file is empty" }

if (-not (Get-Command $Clang -ErrorAction SilentlyContinue)) {
    throw "Compiler not found: $Clang. Put clang++ from llvm-mingw on PATH or pass -Clang <path>."
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$OutDir = (Resolve-Path $OutDir).Path
$versionHeader = Join-Path $OutDir "usbcam_version.h"
Set-Content -Path $versionHeader -Value "#define USBCAM_VERSION L`"$version`"" -Encoding ascii

$exe = Join-Path $OutDir "USBCamPC.exe"
$dll = Join-Path $OutDir "USBCamVirtualCam.dll"

& $Clang --target=x86_64-w64-windows-gnu -std=c++17 -O2 -mwindows -static -I $OutDir -o $exe (Join-Path $PSScriptRoot "USBCamPC.cpp") `
    -lws2_32 -lgdiplus -lshlwapi -lole32 -luser32 -lgdi32 -ladvapi32 -lshell32 -lbcrypt -lwinmm `
    -ld3d11 -ld3dcompiler_47 -lmfplat -lmfuuid -lwmcodecdspuuid -lstrmiids -lmf
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& $Clang --target=x86_64-w64-windows-gnu -std=c++17 -O2 -shared -static -o $dll (Join-Path $PSScriptRoot "virtualcam.cpp") `
    -lstrmiids -lole32 -loleaut32 -luuid -ladvapi32 -lgdi32 -luser32 -lwinmm
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Copy-Item (Join-Path $PSScriptRoot "README.txt") (Join-Path $OutDir "README.txt") -Force
Write-Host "Built: $exe"
Write-Host "Built: $dll"
Write-Host "Version: $version"
