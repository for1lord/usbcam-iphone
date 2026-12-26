param(
    [string]$Tag = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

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

Write-Host "Info.plist: $plistVersion"
Write-Host "CHANGELOG.md: $changelogVersion"

if ($plistVersion -ne $changelogVersion) {
    throw "Version mismatch: Info.plist=$plistVersion, CHANGELOG.md=$changelogVersion"
}

if ($Tag) {
    $tagVersion = $Tag -replace '^v', ''
    if ($tagVersion -ne $plistVersion) {
        throw "Tag $Tag does not match project version $plistVersion"
    }
}
