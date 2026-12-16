param(
    [string]$Clang = "clang",
    [string]$Sdk = (Join-Path $PSScriptRoot "..\sdk\iPhoneOS16.5.sdk"),
    [string]$OutDir = (Join-Path $PSScriptRoot "..\dist")
)

$ErrorActionPreference = "Stop"
if (-not (Test-Path $Sdk)) {
    throw "iOS SDK not found at $Sdk. Extract an iPhoneOS SDK there or pass -Sdk <path>."
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$target = "arm64-apple-ios15.0"
$obj = Join-Path $PSScriptRoot "main.o"
$bin = Join-Path $PSScriptRoot "USBCam"
$ipa = Join-Path $OutDir "USBCam.ipa"

& $Clang "--target=$target" -fobjc-arc -isysroot $Sdk "-miphoneos-version-min=15.0" -O2 -Wall `
    -c (Join-Path $PSScriptRoot "main.m") -o $obj
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& $Clang "--target=$target" -isysroot $Sdk "-miphoneos-version-min=15.0" -fuse-ld=lld `
    -o $bin $obj `
    -framework UIKit -framework AVFoundation -framework CoreImage -framework CoreGraphics `
    -framework Foundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework QuartzCore
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
Remove-Item $ipa -ErrorAction SilentlyContinue
$zip = [System.IO.Compression.ZipFile]::Open($ipa, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    $files = @(
        @("USBCam", "Payload/USBCam.app/USBCam"),
        @("Info.plist", "Payload/USBCam.app/Info.plist")
    )
    foreach ($pair in $files) {
        $entry = $zip.CreateEntry($pair[1], [System.IO.Compression.CompressionLevel]::Optimal)
        $es = $entry.Open()
        $fs = [System.IO.File]::OpenRead((Join-Path $PSScriptRoot $pair[0]))
        try { $fs.CopyTo($es) } finally { $fs.Close(); $es.Close() }
    }
} finally {
    $zip.Dispose()
}
Write-Host "Built: $ipa"
