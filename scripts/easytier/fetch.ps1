[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Target,
    [Parameter(Mandatory = $true)][string]$Dest,
    [string]$Cache = (Join-Path $env:LOCALAPPDATA 'TailRemoteDeps\easytier')
)
$ErrorActionPreference = 'Stop'

# Stage the pinned EasyTier binaries for one build target. The pin of record is
# shared/easytier/version.json (version, asset URL, asset sha256, and exactly which
# archive members ship). A cached asset whose hash no longer matches is re-downloaded,
# and the pin is copied next to the staged files so the runtime can re-verify them.

# This script lives in scripts/easytier/, so the repo root is two levels up (unlike
# windows/build.ps1, which sits one level down from it).
$root = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$pinPath = Join-Path $root 'shared\easytier\version.json'
if (!(Test-Path -LiteralPath $pinPath)) { throw "Missing EasyTier pin: $pinPath" }

$pin = Get-Content -LiteralPath $pinPath -Raw | ConvertFrom-Json
$entry = $pin.targets.PSObject.Properties[$Target]
if (-not $entry) {
    $known = ($pin.targets.PSObject.Properties.Name -join ', ')
    throw "Unknown EasyTier target '$Target'; known: $known"
}
$entry = $entry.Value
$version = if ($entry.version) { $entry.version } else { $pin.version }
$url = $entry.url
$sha256 = $entry.sha256
$files = @($entry.files)
foreach ($check in @(@('version', $version), @('url', $url), @('sha256', $sha256), @('files', $files))) {
    if (-not $check[1]) { throw "EasyTier pin for $Target is missing $($check[0])" }
}
if ($sha256 -notmatch '^[0-9a-fA-F]{64}$') { throw "EasyTier pin for $Target has a non-hex or unfilled sha256: $sha256" }

New-Item -ItemType Directory -Force $Cache | Out-Null
New-Item -ItemType Directory -Force $Dest | Out-Null
$archive = Join-Path $Cache (Split-Path $url -Leaf)

function Get-ArchiveHash([string]$path) {
    (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
}

if (!(Test-Path -LiteralPath $archive) -or (Get-ArchiveHash $archive) -ne $sha256.ToLowerInvariant()) {
    Write-Host "Fetching EasyTier $version ($Target)"
    $tmp = "$archive.part"
    Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
    $downloaded = $false
    for ($attempt = 1; $attempt -le 5 -and -not $downloaded; $attempt++) {
        try {
            Invoke-WebRequest -Uri $url -OutFile $tmp -UseBasicParsing -TimeoutSec 300
            $downloaded = $true
        } catch {
            if ($attempt -eq 5) { throw "Failed to download $url : $($_.Exception.Message)" }
            Start-Sleep -Seconds (3 * $attempt)
        }
    }
    Move-Item -LiteralPath $tmp -Destination $archive -Force
    if ((Get-ArchiveHash $archive) -ne $sha256.ToLowerInvariant()) {
        throw "EasyTier asset hash mismatch for $(Split-Path $archive -Leaf): expected $sha256, got $(Get-ArchiveHash $archive)"
    }
}

$staged = Join-Path $Cache ("extract-" + ($sha256.Substring(0, 12)))
Remove-Item -LiteralPath $staged -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $staged | Out-Null
Expand-Archive -LiteralPath $archive -DestinationPath $staged -Force

foreach ($member in $files) {
    $src = Join-Path $staged ($member -replace '/', '\')
    if (!(Test-Path -LiteralPath $src)) {
        throw "EasyTier asset $(Split-Path $archive -Leaf) does not contain $member"
    }
    Copy-Item -LiteralPath $src -Destination (Join-Path $Dest (Split-Path $member -Leaf)) -Force
}
Copy-Item -LiteralPath $pinPath -Destination (Join-Path $Dest 'version.json') -Force

Write-Output $Dest
