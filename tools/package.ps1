#requires -Version 7.2
# Create a local, offline copy of an existing Release build. Never collect a
# whole build tree, machine environment, run directory or developer checkout.
[CmdletBinding()]
param([switch]$IncludeAI)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = "$root/out/build/win-release"
$cache = Get-Content -LiteralPath "$build/CMakeCache.txt"
if ($cache -cnotcontains 'CMAKE_BUILD_TYPE:STRING=Release' -or $cache -cnotcontains 'FLUXSTREAM_RTC:BOOL=ON') {
    throw 'Build win-release with FLUXSTREAM_RTC=ON before packaging.'
}
$lock = Get-Content -LiteralPath "$root/deps.lock.json" -Raw | ConvertFrom-Json
$sdk = "$root/out/rtc/sdk-w04/webrtc"
$versions = Get-Content -LiteralPath "$sdk/VERSIONS"
if ($versions -cnotcontains "WEBRTC_COMMIT=$($lock.webrtc_sdk.revision)") { throw 'WebRTC SDK version mismatch.' }
$header = "$root/out/tools/nvcodec/nvEncodeAPI.h"
if ((Get-FileHash -LiteralPath $header).Hash -ne $lock.nvcodec.header_sha256) { throw 'NVENC header mismatch.' }
$copyright = [regex]::Match([IO.File]::ReadAllText($header), '(?s)^/\*.*?\*/')
if (!$copyright.Success) { throw 'Missing NVENC header notice.' }

$ff = "ffmpeg-$($lock.ffmpeg.version)-full_build-shared"
$archive = "$root/out/tools/$ff.zip"
if ((Get-FileHash -LiteralPath $archive).Hash -ne $lock.ffmpeg.windows_shared_sha256) {
    throw 'FFmpeg archive does not match deps.lock.json.'
}

$manifest = [ordered]@{
    schema = 1
    target = 'windows-x64'
    preset = 'win-release'
    ai = [bool]$IncludeAI
    ffmpeg = $lock.ffmpeg.version
    webrtc = $lock.webrtc_sdk.revision
    nvcodec = $lock.nvcodec.tag
    files = [ordered]@{}
}
if (Test-Path -LiteralPath "$root/.git") {
    $manifest.packaging_revision = git -C $root rev-parse HEAD
    if ($LASTEXITCODE) { throw 'Could not identify packaging revision.' }
    $manifest.packaging_dirty = [bool](git -C $root status --porcelain)
    if ($LASTEXITCODE) { throw 'Could not check packaging tree.' }
}
$files = [ordered]@{
    'Host.exe' = "$build/Host.exe"
    'Viewer.exe' = "$build/Viewer.exe"
    'flux_rtc.dll' = "$build/flux_rtc.dll"
    'Start-FluxStream.ps1' = "$PSScriptRoot/demo/Start-FluxStream.ps1"
    'README.md' = "$PSScriptRoot/demo/README.md"
    'deps.lock.json' = "$root/deps.lock.json"
    'notices/WebRTC-NOTICE.txt' = "$sdk/NOTICE"
    'notices/WebRTC-VERSIONS.txt' = "$sdk/VERSIONS"
    'quality-final.html' = "$root/docs/samples/quality-final.html"
    'quality-final.png' = "$root/docs/images/quality-final.png"
    'soak.html' = "$root/docs/samples/soak.html"
    'fluxstream-demo.mp4' = "$root/docs/media/fluxstream-demo.mp4"
}
if ($IncludeAI) {
    if ($cache -cnotcontains 'FLUXSTREAM_TENSORRT:BOOL=ON') { throw 'Build with FLUXSTREAM_TENSORRT=ON first.' }
    $model = "$root/out/models/text-roi-v1"
    $metrics = Get-Content -LiteralPath "$model/metrics.json" -Raw | ConvertFrom-Json
    $weights = "$root/ml/weights/text-roi-v1"
    if ($metrics.passed -isnot [bool] -or !$metrics.passed -or
        (Get-FileHash -LiteralPath "$model/text-roi.plan").Hash -ne $metrics.sha256.'text-roi.plan' -or
        (Get-FileHash -LiteralPath "$weights/weights.npz").Hash -ne $metrics.sha256.'weights.npz' -or
        (Get-FileHash -LiteralPath "$weights/selection.json").Hash -ne $metrics.sha256.'selection.json') {
        throw 'Export and validate the local TensorRT engine with ml.export before packaging.'
    }
    $manifest.engine = [ordered]@{
        device = $metrics.tensorrt.device
        tensorrt = $metrics.tensorrt.version
        cuda = $metrics.tensorrt.cuda
        weights_sha256 = $metrics.sha256.'weights.npz'
        selection_sha256 = $metrics.sha256.'selection.json'
    }
    $trt = "$root/out/tools/ai/TensorRT-$($metrics.tensorrt.version)"
    $cuda = "$root/out/tools/ai/cuda_cudart-windows-x86_64-12.8.90-archive"
    $files['ai/text-roi.plan'] = "$model/text-roi.plan"
    $files['ai/flux_ai.dll'] = "$build/ai/flux_ai.dll"
    $files['ai/nvinfer_10.dll'] = "$build/ai/nvinfer_10.dll"
    $files['ai/cudart64_12.dll'] = "$build/ai/cudart64_12.dll"
    $files['notices/CUDA-LICENSE.txt'] = "$cuda/LICENSE"
    $files['notices/TensorRT-Acknowledgements.txt'] = "$trt/doc/Acknowledgements.txt"
    $files['notices/TensorRT-Readme.txt'] = "$trt/doc/Readme.txt"
    if ((Get-FileHash -LiteralPath "$trt/lib/nvinfer_10.dll").Hash -ne (Get-FileHash -LiteralPath $files['ai/nvinfer_10.dll']).Hash -or
        (Get-FileHash -LiteralPath "$cuda/bin/cudart64_12.dll").Hash -ne (Get-FileHash -LiteralPath $files['ai/cudart64_12.dll']).Hash) {
        throw 'The AI runtime DLLs do not match the SDK used for packaging.'
    }
}

function Add-PackageText([string]$Name, [byte[]]$Content) {
    $stream = $zip.CreateEntry($Name).Open()
    try { $stream.Write($Content) } finally { $stream.Dispose() }
    if ($Name -ne 'manifest.json') {
        $manifest.files[$Name] = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($Content))
    }
}

$destination = "$root/out/demo"
$null = [IO.Directory]::CreateDirectory($destination)
$name = if ($IncludeAI) { 'FluxStream-AI.zip' } else { 'FluxStream.zip' }
$bundle = "$destination/$name"
$temp = "$bundle.$([guid]::NewGuid().ToString('N')).part"
try {
    $zip = [IO.Compression.ZipFile]::Open($temp, 'Create')
    try {
        Add-PackageText 'notices/NVENC-header.txt' ([Text.Encoding]::UTF8.GetBytes($copyright.Value))
        # CMake extracts only headers and binaries. Read the notices from its pinned archive.
        $source = [IO.Compression.ZipFile]::OpenRead($archive)
        try {
            foreach ($file in 'LICENSE', 'README.txt') {
                $read = $source.GetEntry("$ff/$file").Open()
                $buffer = [IO.MemoryStream]::new()
                try {
                    $read.CopyTo($buffer)
                    Add-PackageText "notices/FFmpeg-$file" $buffer.ToArray()
                } finally { $read.Dispose(); $buffer.Dispose() }
            }
            foreach ($dll in 'avcodec-63.dll', 'avutil-61.dll', 'swresample-7.dll') {
                $read = $source.GetEntry("$ff/bin/$dll").Open()
                try { $expected = (Get-FileHash -InputStream $read).Hash } finally { $read.Dispose() }
                if ((Get-FileHash -LiteralPath "$build/$dll").Hash -ne $expected) { throw "Incorrect FFmpeg DLL $dll" }
                $files[$dll] = "$build/$dll"
            }
        } finally { $source.Dispose() }
        foreach ($item in $files.GetEnumerator()) {
            $manifest.files[$item.Key] = (Get-FileHash -LiteralPath $item.Value).Hash
            $null = [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $item.Value, $item.Key, 'Fastest')
        }
        Add-PackageText 'manifest.json' ([Text.Encoding]::UTF8.GetBytes(($manifest | ConvertTo-Json -Depth 5)))
    } finally { $zip.Dispose() }
    $digest = (Get-FileHash -LiteralPath $temp).Hash
    [IO.File]::Move($temp, $bundle, $true)
    "$digest  $name" | Set-Content -LiteralPath "$bundle.sha256" -Encoding ascii
    Write-Host "Local package $bundle ($($manifest.files.Count) files plus manifest.json)"
    Write-Host "SHA-256 $digest"
} finally {
    if (Test-Path -LiteralPath $temp) { Remove-Item -LiteralPath $temp }
}
