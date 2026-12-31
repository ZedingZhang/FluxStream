#requires -Version 7.0
[CmdletBinding()]
param([switch] $Fetch)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if (-not $IsWindows -or [Runtime.InteropServices.RuntimeInformation]::OSArchitecture -ne 'X64') {
    throw 'The pinned GN package and this probe target Windows x64.'
}

$root = Split-Path -Parent $PSScriptRoot
$pin = (Get-Content -LiteralPath "$root/deps.lock.json" -Raw | ConvertFrom-Json).webrtc
foreach ($rev in @($pin.revision, $pin.depot_tools_revision, $pin.gn_revision)) {
    if ($rev -notmatch '^[a-f0-9]{40}$') { throw 'Expected immutable WebRTC, depot_tools and GN revisions.' }
}
foreach ($tool in @('cl.exe', 'link.exe', 'ninja.exe')) {
    if (-not (Get-Command -Name $tool -CommandType Application -ErrorAction SilentlyContinue)) {
        throw "$tool missing. Use an x64 Native Tools environment with Ninja on PATH."
    }
}
$base = "$root/out/rtc"
$source = "$base/$($pin.revision)"
$gnDir = "$base/gn-$($pin.gn_revision)"
$gn = "$gnDir/gn.exe"

function Get-CheckedFile {
    param([string]$Url, [string]$File, [string]$Sha256, [switch]$Gitiles)

    if (-not (Test-Path -LiteralPath $File -PathType Leaf)) {
        if (-not $Fetch) { throw "Missing $File. Repeat with -Fetch to populate the cache." }
        $response = Invoke-WebRequest -Uri $Url -UserAgent 'FluxStream-Probe/1' -TimeoutSec 45
        $bytes = $response.Content
        if ($Gitiles) { $bytes = [Convert]::FromBase64String($bytes) }
        $null = New-Item -Type Directory -Force -Path (Split-Path -Parent $File)
        [IO.File]::WriteAllBytes($File, [byte[]]$bytes)
    }
    if ((Get-FileHash -LiteralPath $File -Algorithm SHA256).Hash -ne $Sha256) {
        throw "Checksum mismatch. Inspect the lock and cached file before retrying: $File"
    }
}

# No depot_tools bootstrap, Git hooks, or Chromium dependency sync in this check.
$files = @{
    'DEPS' = 'e9520bd4140c2e060cafcab24ac2045ca20cd6f359ec5bd0010d33a14093b18a'
    'LICENSE' = 'ab00a482b6a3902e40211b43c5d0441962ea99b6cc7c25c0f243fa270b78d482'
    'PATENTS' = '01462e2068d1a04c2274f3389773014c14ed9bc3446b28303543bd3e3c064145'
    'rtc_base/numerics/exp_filter.h' = '5c3e047bb15a72a6f5ca7c6a030d15cc722b3549c2ad8285b6c7fcec8694562c'
    'rtc_base/numerics/exp_filter.cc' = '25537a4da76754a84b2b7f2ea532b7b8cd3d6c0a724d7891d4deef18ad4414df'
    'modules/rtp_rtcp/source/byte_io.h' = '41229ee7e782df1f8d3c2e66a2786d11efaef5a53575b7ddcd6b9e586772049d'
}
foreach ($item in $files.GetEnumerator()) {
    $url = "https://webrtc.googlesource.com/src/+/$($pin.revision)/$($item.Key)?format=TEXT"
    Get-CheckedFile -Url $url -File "$source/$($item.Key)" -Sha256 $item.Value -Gitiles
}
$deps = Get-Content -Raw -LiteralPath "$source/DEPS"
if (-not $deps.Contains("depot_tools.git@$($pin.depot_tools_revision)") -or
    $deps -notmatch "gn/gn/windows-amd64',\s*'version': 'git_revision:$($pin.gn_revision)'") {
    throw 'depot_tools or GN revision mismatch with pinned WebRTC DEPS.'
}

$package = "https://chrome-infra-packages.appspot.com/dl/gn/gn/windows-amd64/+/git_revision:$($pin.gn_revision)"
Get-CheckedFile -Url $package -File "$gnDir/gn.zip" -Sha256 $pin.gn_windows_amd64_sha256
$archive = [IO.Compression.ZipFile]::OpenRead("$gnDir/gn.zip")
try {
    [IO.Compression.ZipFileExtensions]::ExtractToFile($archive.GetEntry('gn.exe'), $gn, $true)
} finally {
    $archive.Dispose()
}

# Stage the tiny GN project so upstream code and generated files stay in out/.
foreach ($file in @('.gn', 'BUILD.gn', 'BUILDCONFIG.gn', 'probe.cc')) {
    Copy-Item -LiteralPath "$PSScriptRoot/probe/$file" -Destination "$source/$file" -Force
}
Push-Location -LiteralPath $source
try {
    Write-Host "WebRTC $($pin.revision), GN $(& $gn --version), Ninja $(& ninja.exe --version)"
    & $gn gen build --check
    if ($LASTEXITCODE) { throw "GN failed with exit code $LASTEXITCODE." }
    & ninja.exe -C build rtc_probe
    if ($LASTEXITCODE) { throw "Ninja failed with exit code $LASTEXITCODE." }
    & '.\build\rtc_probe.exe'
    if ($LASTEXITCODE) { throw "WebRTC source check failed with exit code $LASTEXITCODE." }
} finally {
    Pop-Location
}
