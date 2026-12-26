param(
    [string]$Clang = "clang",
    [string]$Sdk = "",
    [string]$OutDir = (Join-Path $PSScriptRoot "..\dist")
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$infoPlist = Join-Path $PSScriptRoot "Info.plist"

if (-not (Get-Command $Clang -ErrorAction SilentlyContinue)) {
    throw "Compiler not found: $Clang. Put clang from llvm-mingw on PATH or pass -Clang <path>."
}
if (-not (Test-Path $infoPlist)) { throw "Info.plist not found: $infoPlist" }

$plist = Get-Content $infoPlist -Raw
if ($plist -notmatch '<key>MinimumOSVersion</key>\s*<string>([^<]+)</string>') {
    throw "MinimumOSVersion not found in Info.plist"
}
$minVersion = $Matches[1]
if ($plist -notmatch '<key>CFBundleExecutable</key>\s*<string>([^<]+)</string>') {
    throw "CFBundleExecutable not found in Info.plist"
}
$appName = $Matches[1]

if (-not $Sdk) {
    $candidates = New-Object System.Collections.Generic.List[string]
    if ($env:IOS_SDK) { $candidates.Add($env:IOS_SDK) }
    $sdkDirs = @((Join-Path $root "sdk"))
    if ($env:THEOS) { $sdkDirs += (Join-Path $env:THEOS "sdks") }
    foreach ($dir in $sdkDirs) {
        if ($dir -and (Test-Path $dir)) {
            Get-ChildItem $dir -Directory -Filter "iPhoneOS*.sdk" |
                Sort-Object Name -Descending |
                ForEach-Object { $candidates.Add($_.FullName) }
        }
    }
    if (Get-Command xcrun -ErrorAction SilentlyContinue) {
        $xcrunSdk = & xcrun --sdk iphoneos --show-sdk-path 2>$null
        if ($LASTEXITCODE -eq 0 -and $xcrunSdk -and (Test-Path $xcrunSdk)) { $candidates.Add($xcrunSdk) }
    }
    foreach ($candidate in $candidates) {
        if ($candidate -and (Test-Path $candidate)) { $Sdk = $candidate; break }
    }
}
if (-not $Sdk -or -not (Test-Path $Sdk)) {
    throw "iOS SDK not found. Pass -Sdk <path>, set IOS_SDK or THEOS, or place iPhoneOS*.sdk under sdk\."
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$workDir = Join-Path $OutDir "iphone-build"
New-Item -ItemType Directory -Force -Path $workDir | Out-Null

$target = "arm64-apple-ios$minVersion"
$minFlag = "-miphoneos-version-min=$minVersion"
$obj = Join-Path $workDir "$appName.o"
$bin = Join-Path $workDir $appName
$ipa = Join-Path $OutDir "$appName.ipa"

& $Clang "--target=$target" -fobjc-arc -isysroot $Sdk $minFlag -O2 -Wall `
    -c (Join-Path $PSScriptRoot "main.m") -o $obj
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& $Clang "--target=$target" -isysroot $Sdk $minFlag -fuse-ld=lld `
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
        @($bin, "Payload/$appName.app/$appName"),
        @($infoPlist, "Payload/$appName.app/Info.plist")
    )
    foreach ($pair in $files) {
        $entry = $zip.CreateEntry($pair[1], [System.IO.Compression.CompressionLevel]::Optimal)
        $es = $entry.Open()
        $fs = [System.IO.File]::OpenRead($pair[0])
        try { $fs.CopyTo($es) } finally { $fs.Close(); $es.Close() }
    }
} finally {
    $zip.Dispose()
}
Write-Host "Built: $ipa (min iOS $minVersion, SDK $Sdk)"
