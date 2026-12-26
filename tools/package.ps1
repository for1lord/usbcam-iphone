param(
    [string]$Clang = "clang++",
    [string]$IosClang = "clang",
    [string]$Sdk = "",
    [string]$OutDir = (Join-Path $PSScriptRoot "..\dist")
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

& (Join-Path $PSScriptRoot "check-version.ps1")

$version = (Get-Content (Join-Path $root "VERSION") -Raw).Trim()
$plist = Get-Content (Join-Path $root "iphone\Info.plist") -Raw
if ($plist -notmatch '<key>CFBundleExecutable</key>\s*<string>([^<]+)</string>') {
    throw "CFBundleExecutable not found in iphone\Info.plist"
}
$appName = $Matches[1]

& (Join-Path $root "pc\build.ps1") -Clang $Clang -OutDir $OutDir
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& (Join-Path $root "iphone\build.ps1") -Clang $IosClang -Sdk $Sdk -OutDir $OutDir
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$zip = Join-Path $OutDir "USBCam-v$version.zip"
Remove-Item $zip -ErrorAction SilentlyContinue
$files = @(
    (Join-Path $OutDir "USBCamPC.exe"),
    (Join-Path $OutDir "USBCamVirtualCam.dll"),
    (Join-Path $OutDir "$appName.ipa"),
    (Join-Path $OutDir "README.txt")
)
foreach ($file in $files) {
    if (-not (Test-Path $file)) { throw "Missing build artifact: $file" }
}
Compress-Archive -Path $files -DestinationPath $zip -CompressionLevel Optimal

$hash = (Get-FileHash -Path $zip -Algorithm SHA256).Hash.ToLowerInvariant()
$sumFile = "$zip.sha256"
Set-Content -Path $sumFile -Value "$hash  $(Split-Path -Leaf $zip)" -Encoding ascii
Write-Host "Package: $zip"
Write-Host "SHA256:  $hash"
