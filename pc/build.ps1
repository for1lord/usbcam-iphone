param(
    [string]$Clang = "clang++",
    [string]$OutDir = (Join-Path $PSScriptRoot "..\dist")
)

$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$exe = Join-Path $OutDir "USBCamPC.exe"
$dll = Join-Path $OutDir "USBCamVirtualCam.dll"

& $Clang --target=x86_64-w64-windows-gnu -std=c++17 -O2 -mwindows -static -o $exe (Join-Path $PSScriptRoot "USBCamPC.cpp") `
    -lws2_32 -lgdiplus -lshlwapi -lole32 -luser32 -lgdi32 -ladvapi32 -lshell32 -lbcrypt `
    -lmfplat -lmfuuid -lwmcodecdspuuid -lstrmiids -lmf
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& $Clang --target=x86_64-w64-windows-gnu -std=c++17 -O2 -shared -static -o $dll (Join-Path $PSScriptRoot "virtualcam.cpp") `
    -lstrmiids -lole32 -loleaut32 -luuid -ladvapi32
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Copy-Item (Join-Path $PSScriptRoot "README.txt") (Join-Path $OutDir "README.txt") -Force
Write-Host "Built: $exe"
Write-Host "Built: $dll"
