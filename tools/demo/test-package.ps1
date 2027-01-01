#requires -Version 7.2
# Reuse the lab's validators but launch only the files extracted from the ZIP.
[CmdletBinding()]
param([switch]$IncludeAI, [switch]$VerifyOnly)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$tools = Split-Path -Parent $PSScriptRoot
$root = Split-Path -Parent $tools
. "$tools/local-video.ps1"
. "$tools/rtc-smoke.ps1"
. "$tools/video-lab.ps1"

function Assert-PackagedModules($Process, [string[]]$Names) {
    $Process.Refresh()
    $paths = @($Process.Modules | ForEach-Object FileName)
    foreach ($name in $Names) {
        $path = [IO.Path]::GetFullPath("$package/$name")
        if ($paths -notcontains $path) { throw "Missing local module $name in $($Process.ProcessName)" }
    }
}

function Test-LocalSession([string]$FirstClose, [bool]$EnableAI) {
    $dir = "$runDir/close-$FirstClose"
    $fps = if ($FirstClose -eq 'viewer') { 60 } else { 30 }
    $pair = & $launcher -Fps $fps -AI:$EnableAI -ProbeDirectory $dir
    $sender, $receiver = $pair.sender, $pair.receiver
    try {
        $timer = [Diagnostics.Stopwatch]::StartNew()
        while (!(Test-Path -LiteralPath "$dir/host.ready") -or !(Test-Path -LiteralPath "$dir/viewer.ready")) {
            Assert-VideoRunning $sender $receiver
            if ($timer.Elapsed.TotalSeconds -gt 25) { throw "Package startup timeout in $dir" }
            Start-Sleep -Milliseconds 50
        }
        foreach ($child in $sender, $receiver) { Wait-RtcPanel $child '已连接 · 只读' }
        $null = Read-RtcReport $dir host live -GpuFps $fps
        $null = Read-RtcReport $dir viewer live -GpuFps $fps
        if ($EnableAI) {
            while (!(Select-String -LiteralPath "$dir/ai.csv" -Pattern ',live,applied,\d+,\d+,[1-9]\d*,' -Quiet)) {
                Assert-VideoRunning $sender $receiver
                if ($timer.Elapsed.TotalSeconds -gt 40) { throw "AI startup timeout. Inspect $dir/ai.csv" }
                Start-Sleep -Milliseconds 100
            }
        }
        Start-Sleep -Seconds 2
        Assert-VideoRunning $sender $receiver
        Assert-PackagedModules $sender.process @('Host.exe', 'flux_rtc.dll')
        Assert-PackagedModules $receiver.process @('Viewer.exe', 'flux_rtc.dll', 'avcodec-63.dll', 'avutil-61.dll', 'swresample-7.dll')
        if ($EnableAI) {
            Assert-PackagedModules $sender.process @('ai/flux_ai.dll', 'ai/cudart64_12.dll', 'ai/nvinfer_10.dll')
        } elseif (Test-Path -LiteralPath "$dir/ai.csv") {
            throw 'AI unexpectedly enabled for a plain session.'
        }
        if ($FirstClose -eq 'viewer') {
            Close-VideoProcess $receiver
            Close-VideoProcess $sender -WaitOnly
        } else {
            Close-VideoProcess $sender
            Close-VideoProcess $receiver -WaitOnly
        }
        $tx = Read-RtcReport $dir host disconnected -GpuFps $fps
        $rx = Read-RtcReport $dir viewer disconnected -GpuFps $fps
        $local, $peer = if ($FirstClose -eq 'viewer') { $rx, $tx } else { $tx, $rx }
        if ($local.reason -ne 'local_close' -or $peer.reason -notin 'peer_close','signaling_closed','peer_disconnected' -or
            $tx.selected_pair.local_port -ne $rx.selected_pair.remote_port -or
            $tx.selected_pair.remote_port -ne $rx.selected_pair.local_port -or $rx.presented -lt $fps) {
            throw 'Unexpected package shutdown, loopback pair or frame count.'
        }
        $applied = 0
        if ($EnableAI) {
            $decisions = @(Import-Csv -LiteralPath "$dir/ai.csv")
            $encoded = @(Import-Csv -LiteralPath "$dir/encoded.csv")
            $applied = Get-EncodedSelectionCount $decisions $encoded
            if (!$applied) { throw 'No frame used a real AI map.' }
        }
        [ordered]@{
            fps = $fps; closed_first = $FirstClose; peer_reason = $peer.reason
            first_frame_ms = $rx.first_frame_ms; presented = $rx.presented
            encoder = $tx.implementation; decoder = $rx.implementation; codec = $rx.codec
            path = 'loopback/udp'; ai = $EnableAI; applied = $applied
        }
    } finally {
        foreach ($child in $sender, $receiver) {
            if (!$child.process) { continue }
            if (!$child.process.HasExited) { $child.process.Kill(); $null = $child.process.WaitForExit(5000) }
            $child.process.Dispose()
        }
    }
}

$name = if ($IncludeAI) { 'FluxStream-AI.zip' } else { 'FluxStream.zip' }
$bundle = "$root/out/demo/$name"
$hash = (Get-FileHash -LiteralPath $bundle).Hash
if ((Get-Content -LiteralPath "$bundle.sha256" -Raw).Trim() -ne "$hash  $name") { throw 'Archive SHA-256 mismatch.' }
$runId = '{0:yyyyMMdd-HHmmss}-package-{1}' -f [datetime]::UtcNow, [guid]::NewGuid().ToString('N')
$runDir = (New-Item -ItemType Directory -Path "$root/runs/$runId").FullName
$package = "$runDir/FluxStream 演示"
$launcher = "$package/Start-FluxStream.ps1"
Write-Host "Run directory $runDir"
[IO.Compression.ZipFile]::ExtractToDirectory($bundle, $package)
$manifest = "$package/manifest.json"
$saved = [IO.File]::ReadAllBytes($manifest)
$info = Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json
if ($info.ai -ne [bool]$IncludeAI) { throw 'Wrong demo package variant.' }
foreach ($asset in 'README.md','deps.lock.json','soak.html','quality-final.html','quality-final.png','fluxstream-demo.mp4') {
    if (!$info.files.PSObject.Properties[$asset]) { throw "Missing demo asset $asset" }
}

$originalPath = $env:PATH
Push-Location -LiteralPath $runDir
try {
    $env:PATH = "$env:SystemRoot\System32;$env:SystemRoot"
    & $launcher -VerifyOnly -AI:$IncludeAI
    # Corrupt a hash only in this disposable copy. Verify that launching stops before GPU startup.
    try {
        $info.files.'Viewer.exe' = '0' * 64
        $info | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $manifest -Encoding utf8
        try { & $launcher -VerifyOnly; throw 'The launcher accepted a corrupted package.' }
        catch { if ($_.Exception.Message -notmatch 'SHA-256 mismatch for Viewer.exe') { throw } }
    } finally { [IO.File]::WriteAllBytes($manifest, $saved) }
    if (!$IncludeAI) {
        try { & $launcher -VerifyOnly -AI; throw 'The base package accepted -AI.' }
        catch { if ($_.Exception.Message -notmatch 'Rebuild the local package') { throw } }
    }
    Write-Host 'Integrity checks passed.'
    if ($VerifyOnly) { return }
    $trials = @(Test-LocalSession viewer $false; Test-LocalSession host $IncludeAI)
    [ordered]@{ archive = $name; sha256 = $hash; trials = $trials } |
        ConvertTo-Json -Depth 5 | Set-Content -LiteralPath "$runDir/package.json" -Encoding utf8
    Write-Host "Clean directory sessions passed. See $runDir/package.json"
} finally {
    Pop-Location
    $env:PATH = $originalPath
}
