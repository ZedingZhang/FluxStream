#requires -Version 7.2
[CmdletBinding()]
param()
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if (!$IsWindows -or [Runtime.InteropServices.RuntimeInformation]::OSArchitecture -ne 'X64') {
    throw 'The pinned FFmpeg build requires Windows x64.'
}
$root = Split-Path -Parent $PSScriptRoot
$pin = (Get-Content -LiteralPath "$root/deps.lock.json" -Raw | ConvertFrom-Json).ffmpeg
$version = $pin.version
if ($version -notmatch '^[0-9]+(\.[0-9]+){1,2}$') { throw 'Invalid FFmpeg version' }
$name = "ffmpeg-$version-essentials_build"
$tools = "$root/out/tools"
$null = New-Item -Path $tools -ItemType Directory -Force
$zip = "$tools/$name.zip"
if (!(Test-Path -LiteralPath $zip)) {
    $url = "https://github.com/GyanD/codexffmpeg/releases/download/$version/$name.zip"
    $part = "$zip.part"
    Invoke-WebRequest -Uri $url -OutFile $part -TimeoutSec 300
    if ((Get-FileHash -LiteralPath $part -Algorithm SHA256).Hash -ne $pin.windows_essentials_sha256) {
        throw "Checksum mismatch for downloaded $name"
    }
    Move-Item -LiteralPath $part -Destination $zip
}
if ((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash -ne $pin.windows_essentials_sha256) {
    throw "Checksum mismatch for $zip. Inspect the archive and deps.lock.json."
}

# Only install the two command-line tools in this workspace.
$archive = [IO.Compression.ZipFile]::OpenRead($zip)
try {
    $null = New-Item -Path "$tools/$name/bin" -ItemType Directory -Force
    foreach ($tool in 'ffmpeg','ffprobe') {
        $entry = $archive.GetEntry("$name/bin/$tool.exe")
        $exe = "$tools/$name/bin/$tool.exe"
        [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $exe, $true)
        $report = & $exe -version
        if ($LASTEXITCODE) {throw "Cannot run $exe"}
        $report[0]
    }
} finally {
    $archive.Dispose()
}
