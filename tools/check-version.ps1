param(
    [string]$Tag = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

$versionFile = Join-Path $root "VERSION"
if (-not (Test-Path $versionFile)) { throw "VERSION file not found" }
$fileVersion = (Get-Content $versionFile -Raw).Trim()
if (-not $fileVersion) { throw "VERSION file is empty" }

$plist = Get-Content (Join-Path $root "iphone\Info.plist") -Raw
if ($plist -notmatch '<key>CFBundleShortVersionString</key>\s*<string>([^<]+)</string>') {
    throw "CFBundleShortVersionString not found in iphone\Info.plist"
}
$plistVersion = $Matches[1]

$changelog = Get-Content (Join-Path $root "CHANGELOG.md") -Raw
if ($changelog -notmatch '(?m)^## \[([^\]]+)\]') {
    throw "Latest version heading not found in CHANGELOG.md"
}
$changelogVersion = $Matches[1]

Write-Host "VERSION: $fileVersion"
Write-Host "Info.plist: $plistVersion"
Write-Host "CHANGELOG.md: $changelogVersion"

if ($fileVersion -ne $plistVersion -or $fileVersion -ne $changelogVersion) {
    throw "Version mismatch: VERSION=$fileVersion, Info.plist=$plistVersion, CHANGELOG.md=$changelogVersion"
}

if ($Tag) {
    $tagVersion = $Tag -replace '^v', ''
    if ($tagVersion -ne $fileVersion) {
        throw "Tag $Tag does not match project version $fileVersion"
    }
}
