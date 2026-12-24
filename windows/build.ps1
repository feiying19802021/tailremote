[CmdletBinding()]
param(
    [ValidateSet('x64')][string]$Architecture='x64',
    [string]$Version='2.0.0',
    [string]$Cache=(Join-Path $env:LOCALAPPDATA 'TailRemoteBuild'),
    [switch]$Tests,
    [switch]$UnitTests,
    [switch]$HttpTests
)
$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot -Parent
New-Item -ItemType Directory -Force $Cache | Out-Null
$Cache=(Resolve-Path $Cache).Path

& "$root/tailrtc/scripts/build_mbedtls_min.ps1" -Architecture $Architecture | Out-Host

$build="$Cache/build-$Architecture"
$platform='x64'
$buildUnitTests=if($Tests -or $UnitTests){'ON'}else{'OFF'}
$buildHttpTests=if($HttpTests){'ON'}else{'OFF'}
& cmake -S "$root/windows" -B $build -A $platform `
    "-DTAILREMOTE_BUILD_TESTS=$buildUnitTests" `
    "-DTAILREMOTE_HTTP_TESTS=$buildHttpTests" `
    "-DTAILREMOTE_VERSION=$Version" | Out-Host
if($LASTEXITCODE -ne 0){throw 'CMake configure failed'}
& cmake --build $build --config Release --parallel | Out-Host
if($LASTEXITCODE -ne 0){throw 'Windows build failed'}
$out="$build/Release"
foreach($doc in @('LICENSE','THIRD_PARTY_LICENSES.md')){
    $docPath=Join-Path $root $doc
    if(Test-Path -LiteralPath $docPath){Copy-Item -LiteralPath $docPath -Destination $out -Force}
}
# Stage the pinned EasyTier node binaries next to TailRemote.exe. The installer
# payload and the runtime hash check both read them from here.
& "$root\scripts\easytier\fetch.ps1" -Target 'windows-x86_64' -Dest $out | Out-Host
$easytierPin=Get-Content -LiteralPath (Join-Path $root 'shared\easytier\version.json') -Raw | ConvertFrom-Json
foreach($member in @($easytierPin.targets.'windows-x86_64'.files)){
    $name=Split-Path $member -Leaf
    if(!(Test-Path -LiteralPath (Join-Path $out $name))){throw "EasyTier staging failed: $name is missing from $out"}
}
Write-Output $out
