#requires -Version 7.2
# Hardware regression, separate from performance tests because it reads one full frame.
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = "$root/out/build/win-release"
. "$root/tools/local-video.ps1"
. "$root/tools/video-lab.ps1"
Add-Type -AssemblyName PresentationCore

$name = [guid]::NewGuid().ToString('N')
$runDir = (New-Item -ItemType Directory -Path "$root/runs/viewer-test-$name").FullName
Write-Host "Viewer test directory: $runDir"
$sender = $receiver = $null
try {
    $sender = New-VideoProcess "$build/Host.exe" @('--local-video', $name, 1080)
    $receiver = New-VideoProcess "$build/Viewer.exe" @('--local-video', $name, $runDir, 0, '--snapshot')
    $null = Wait-VideoSignal "$runDir/viewer-0.ready" $sender $receiver
    $timer = [Diagnostics.Stopwatch]::StartNew()
    while (!(Test-Path -LiteralPath "$runDir/viewer.png")) {
        Assert-VideoRunning $sender $receiver
        if ($timer.Elapsed.TotalSeconds -gt 5) { throw 'No decoded preview' }
        Start-Sleep -Milliseconds 50
    }
    # Simulate a crash of this test's own sender, after at least one good picture.
    $sender.process.Kill()
    if (!$receiver.process.WaitForExit(5000) -or $receiver.process.ExitCode -ne 1 -or
        $receiver.errors.Result -notmatch 'Pipe transfer failed') {
        throw 'Viewer failed to report an unexpected midstream disconnect'
    }
    $colors = Test-ColorBar viewer -Scaled
    $colors | ConvertTo-Json | Set-Content -LiteralPath "$runDir/colors.json" -Encoding utf8
    $errorMax = ($colors.max_error | Measure-Object -Maximum).Maximum
    Write-Host "Viewer passed: unexpected disconnect reported, 16 color patches, max RGB error $errorMax"
} finally {
    foreach ($child in $receiver, $sender) {
        if ($child) {
            if (!$child.process.HasExited) { $child.process.Kill(); $child.process.WaitForExit(5000) | Out-Null }
            $child.process.Dispose()
        }
    }
}
