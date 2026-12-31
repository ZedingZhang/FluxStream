#requires -Version 7.2
[CmdletBinding()]
param()

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
if (-not $IsWindows -or [Runtime.InteropServices.RuntimeInformation]::OSArchitecture -ne 'X64') {
    throw 'The WebRTC SDK and Chromium toolchain require Windows x64.'
}

$root = Split-Path -Parent $PSScriptRoot
$lock = Get-Content -LiteralPath "$root/deps.lock.json" -Raw | ConvertFrom-Json
$pin = $lock.webrtc_sdk
$gnRevision = $lock.webrtc.gn_revision
foreach ($rev in $gnRevision, $pin.revision, $pin.libcxx_revision, $pin.buildtools_revision) {
    if ($rev -cnotmatch '^[a-f0-9]{40}$') { throw 'Expected immutable WebRTC SDK toolchain revisions.' }
}
$gnDir = "$root/out/rtc/gn-$gnRevision"
$sdk = [IO.Path]::GetFullPath("$root/out/rtc/sdk-w04")
$null = New-Item -ItemType Directory -Force -Path $gnDir, $sdk
[IO.File]::Delete("$sdk/setup.stamp")

function Assert-FileHash([string]$File, [string]$Sha256) {
    if ((Get-FileHash -LiteralPath $File -Algorithm SHA256).Hash -ne $Sha256) {
        throw "Checksum mismatch. Inspect deps.lock.json and $File before retrying."
    }
}

function Get-CachedFile([string]$Url, [string]$File, [string]$Sha256, [switch]$Base64, [scriptblock]$VerifyArchive) {
    $download = -not (Test-Path -LiteralPath $File -PathType Leaf)
    $path = if ($download) { "$File.$PID.part" } else { $File }
    try {
        if ($download) {
            Write-Host "Fetching $Url"
            Invoke-WebRequest -Uri $Url -OutFile $path -TimeoutSec 1200 -MaximumRetryCount 2
            if ($Base64) {
                [IO.File]::WriteAllBytes($path, [Convert]::FromBase64String([IO.File]::ReadAllText($path)))
            }
        }
        if ($VerifyArchive) { & $VerifyArchive $path } else { Assert-FileHash $path $Sha256 }
        if ($download) { [IO.File]::Move($path, $File) }
    } finally {
        if ($download) { [IO.File]::Delete($path) }
    }
}

# Gitiles regenerates tarballs. Hash the extracted files in ordinal path order,
# using UTF-8 lines of "UPPERCASE_SHA256  relative/path" terminated by LF.
function Assert-HeaderTree([string]$Directory, [string]$Sha256, [switch]$Libcxx) {
    $base = [IO.Path]::GetFullPath("$Directory/")
    [string[]]$files = foreach ($file in [IO.Directory]::EnumerateFiles($base, '*', 'AllDirectories')) {
        $name = $file.Substring($base.Length).Replace('\', '/')
        # Chromium supplies the two libc++ configuration headers separately.
        if ($Libcxx -and $name -cin '__config_site', '__assertion_handler') { continue }
        $name
    }
    [Array]::Sort($files, [StringComparer]::Ordinal)
    $manifest = foreach ($name in $files) {
        $hash = [Security.Cryptography.SHA256]::HashData([IO.File]::ReadAllBytes("$base$name"))
        "$([Convert]::ToHexString($hash))  $name`n"
    }
    $digest = [Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($manifest -join ''))
    if ([Convert]::ToHexString($digest) -ne $Sha256) { throw "Header tree mismatch in $Directory." }
}

function Expand-WebRtc([string]$Zip, [string]$Destination) {
    $base = [IO.Path]::GetFullPath("$Destination/webrtc/")
    $selected = '^webrtc/(?:VERSIONS$|DEPS$|NOTICE$|lib/webrtc\.lib$|include/(?!third_party/)|' +
                'include/third_party/(?:abseil-cpp|libyuv/include|libsrtp/include|boringssl/src/include|jsoncpp/source/include)/)'
    $archive = [IO.Compression.ZipFile]::OpenRead($Zip)
    try {
        foreach ($entry in $archive.Entries) {
            if (-not $entry.Name -or $entry.FullName -cnotmatch $selected) { continue }
            $path = [IO.Path]::GetFullPath("$Destination/$($entry.FullName)")
            if (-not $path.StartsWith($base, [StringComparison]::OrdinalIgnoreCase)) {
                throw "Invalid SDK archive entry $($entry.FullName)."
            }
            $null = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($path))
            [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $path)
        }
    } finally {
        $archive.Dispose()
    }
}

function Expand-SdkTar([string]$Archive, [string]$Directory) {
    $null = [IO.Directory]::CreateDirectory($Directory)
    & tar.exe -xf $Archive -C $Directory
    if ($LASTEXITCODE) { throw "Cannot extract $Archive (tar exit $LASTEXITCODE)." }
}

# Reuse the W01 GN package without fetching the source probe.
if (-not (Test-Path -LiteralPath "$gnDir/gn.exe")) {
    $url = "https://chrome-infra-packages.appspot.com/dl/gn/gn/windows-amd64/+/git_revision:$gnRevision"
    Get-CachedFile $url "$gnDir/gn.zip" $lock.webrtc.gn_windows_amd64_sha256
    $archive = [IO.Compression.ZipFile]::OpenRead("$gnDir/gn.zip")
    try {
        [IO.Compression.ZipFileExtensions]::ExtractToFile($archive.GetEntry('gn.exe'), "$gnDir/gn.exe")
    } finally {
        $archive.Dispose()
    }
}
Assert-FileHash "$gnDir/gn.exe" $pin.gn_exe_sha256

# Extract into private directories so interrupted downloads and extraction
# failures cannot be mistaken for a complete installation on the next build.
$stage = [IO.Path]::GetFullPath("$sdk/setup-$([IO.Path]::GetRandomFileName())")
if ([IO.Path]::GetDirectoryName($stage) -ne $sdk) { throw 'Unexpected SDK staging path.' }
try {
    if (-not (Test-Path -LiteralPath "$sdk/webrtc")) {
        $name = 'webrtc.windows_x86_64.zip'
        $url = "https://github.com/shiguredo-webrtc-build/webrtc-build/releases/download/$($pin.tag)/$name"
        Get-CachedFile $url "$sdk/$name" $pin.windows_x86_64_sha256
        Expand-WebRtc "$sdk/$name" $stage
        [IO.Directory]::Move("$stage/webrtc", "$sdk/webrtc")
    }
    $versions = Get-Content -LiteralPath "$sdk/webrtc/VERSIONS"
    if ($versions -cnotcontains "WEBRTC_COMMIT=$($pin.revision)" -or
        $versions -cnotcontains "WEBRTC_SRC_BUILDTOOLS_COMMIT=$($pin.buildtools_revision)" -or
        $versions -cnotcontains "WEBRTC_SRC_THIRD_PARTY_LIBCXX_SRC_COMMIT=$($pin.libcxx_revision)") {
        throw 'WebRTC VERSIONS does not match deps.lock.json.'
    }
    Assert-FileHash "$sdk/webrtc/lib/webrtc.lib" $pin.webrtc_lib_sha256
    Assert-HeaderTree "$sdk/webrtc/include" $pin.include_tree_sha256

    if (-not (Test-Path -LiteralPath "$sdk/llvm")) {
        $url = "https://commondatastorage.googleapis.com/chromium-browser-clang/Win/clang-$($pin.clang_version).tar.xz"
        Get-CachedFile $url "$sdk/clang.tar.xz" $pin.clang_windows_sha256
        Expand-SdkTar "$sdk/clang.tar.xz" "$stage/llvm"
        [IO.Directory]::Move("$stage/llvm", "$sdk/llvm")
    }
    Assert-FileHash "$sdk/llvm/bin/clang-cl.exe" $pin.clang_cl_sha256
    Assert-FileHash "$sdk/llvm/bin/lld-link.exe" $pin.lld_link_sha256

    $libcxx = "$sdk/libcxx"
    if (-not (Test-Path -LiteralPath $libcxx)) {
        $url = "https://chromium.googlesource.com/external/github.com/llvm/llvm-project/libcxx/+archive/$($pin.libcxx_revision)/include.tar.gz"
        Get-CachedFile $url "$sdk/libcxx-headers.tar.gz.raw" -VerifyArchive {
            param($source)
            Expand-SdkTar $source "$stage/libcxx"
            Assert-HeaderTree "$stage/libcxx" $pin.libcxx_include_tree_sha256
        }
        [IO.Directory]::Move("$stage/libcxx", $libcxx)
    } else {
        Assert-HeaderTree $libcxx $pin.libcxx_include_tree_sha256 -Libcxx
    }
    $url = "https://chromium.googlesource.com/chromium/src/buildtools/+/$($pin.buildtools_revision)/third_party/libc++"
    Get-CachedFile "$url/__config_site?format=TEXT" "$libcxx/__config_site" $pin.config_site_sha256 -Base64
    Get-CachedFile "$url/__assertion_handler?format=TEXT" "$libcxx/__assertion_handler" $pin.assertion_handler_sha256 -Base64
} finally {
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
}

Set-Content -LiteralPath "$sdk/setup.stamp" -Encoding ascii -Value $pin.revision
Write-Host "WebRTC SDK $($pin.tag) and GN $gnRevision verified."
