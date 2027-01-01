#requires -Version 7.2
# Record only the two RTC windows started by the local demo launcher.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^\d{8}-\d{6}-soak-[0-9a-f]{32}\z')][string]$Soak,
    [Parameter(Mandatory)][string]$Package
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$root = (Resolve-Path -LiteralPath $Package).Path
$hostExe, $viewerExe, $plan = "$root/Host.exe", "$root/Viewer.exe", "$root/ai/text-roi.plan"
$baseline = "$repo/runs/$Soak"
$measurement = Get-Content -LiteralPath "$baseline/manifest.json" -Raw | ConvertFrom-Json
if ($measurement.case -ne 'soak' -or $measurement.run_id -ne $Soak -or $measurement.seconds -ne 1800 -or
    !(Test-Path -LiteralPath "$baseline/soak.json")) {
    throw 'Run the 30 minute soak before recording.'
}
foreach ($item in @{'Host.exe'=$measurement.host_sha256; 'Viewer.exe'=$measurement.viewer_sha256;
         'flux_rtc.dll'=$measurement.bridge_sha256; 'ai/flux_ai.dll'=$measurement.plugin_sha256;
         'ai/text-roi.plan'=$measurement.plan_sha256}.GetEnumerator()) {
    if ((Get-FileHash -LiteralPath "$root/$($item.Key)").Hash -ne $item.Value) {
        throw "Package does not match the measured build: $($item.Key)"
    }
}
$launcher = "$root/Start-FluxStream.ps1"
if ((Get-FileHash -LiteralPath $launcher).Hash -ne (Get-FileHash -LiteralPath "$PSScriptRoot/demo/Start-FluxStream.ps1").Hash) {
    throw 'Rebuild the package from this checkout.'
}
& $launcher -AI -VerifyOnly
$lock = Get-Content -LiteralPath "$repo/deps.lock.json" -Raw | ConvertFrom-Json
$ffmpeg = "$repo/out/tools/ffmpeg-$($lock.ffmpeg.version)-essentials_build/bin/ffmpeg.exe"
if (!(Test-Path $ffmpeg)) { throw 'Run tools/setup-video.ps1 first.' }
$python = if ($env:FLUXSTREAM_PYTHON) { (Resolve-Path $env:FLUXSTREAM_PYTHON).Path }
    elseif (Test-Path "$repo/.venv/Scripts/python.exe") { "$repo/.venv/Scripts/python.exe" }
    else { "$repo/out/tools/ml/venv/Scripts/python.exe" }
Push-Location $repo
try {
    & $python -B -X utf8 -c 'import sys; from pathlib import Path; from ml.demo import verified_report; verified_report(Path(sys.argv[1]))' $baseline
    if ($LASTEXITCODE) { throw 'Verify the soak logs, summary and ML Python environment before recording.' }
} finally {
    Pop-Location
}
$runId = '{0:yyyyMMdd-HHmmss}-demo-{1}' -f [datetime]::UtcNow, [guid]::NewGuid().ToString('N')
$runDir = (New-Item -ItemType Directory -Path "$repo/runs/$runId").FullName
Write-Host "Run directory: $runDir"

. "$PSScriptRoot/local-video.ps1"
. "$PSScriptRoot/rtc-smoke.ps1"
. "$PSScriptRoot/rtc-gpu.ps1"
. "$PSScriptRoot/rtc-interaction.ps1"
. "$PSScriptRoot/rate-step.ps1"
. "$PSScriptRoot/ai-overload.ps1"
. "$repo/tests/rtc-interaction.ps1"

function Get-DemoSource($Child, [string]$Role) {
    $p = $Child.process
    $p.Refresh()
    $window = $p.MainWindowHandle.ToInt64()
    if ($p.HasExited -or $window -le 0 -or $p.MainWindowTitle -cne "FluxStream | $Role · 已连接 · 只读") {
        throw "No verified $Role client area"
    }
    # Supplying the HWND is mandatory. Never fall back to a monitor or capture a cursor.
    "gfxcapture=hwnd=$($window):capture_cursor=0:capture_border=0:max_framerate=30," +
    "hwdownload,format=bgra,setpts=PTS-STARTPTS,fps=30," +
    "scale=884:632:force_original_aspect_ratio=decrease:force_divisible_by=2:flags=lanczos," +
    "pad=884:632:(ow-iw)/2:(oh-ih)/2:color=0x0b1521,setsar=1"
}

function Start-DemoRecording($Sender, $Receiver) {
    $left = Get-DemoSource $Sender Host
    $right = Get-DemoSource $Receiver Viewer
    $graph = "$left,pad=908:632:0:0:color=0x08141f[a];$right[b];[a][b]hstack=shortest=1,format=yuv420p[v]"
    $opts = @('-hide_banner','-nostdin','-v','error','-nostats','-stats_period','0.2',
              '-progress',"$runDir/capture.txt",'-filter_complex_threads','3','-filter_complex',$graph,
              '-map','[v]','-an','-c:v','libx264','-threads','3','-preset','ultrafast','-tune','zerolatency',
              '-crf','14','-frames:v','1470','-map_metadata','-1',"$runDir/panels.mp4")
    New-VideoProcess $ffmpeg $opts
}

function Get-RecordingStart {
    $deadline = (Get-GpuTimeUs) + 10000000
    while ((Get-GpuTimeUs) -lt $deadline) {
        Assert-VideoRunning $sender $receiver
        if ($camera.process.HasExited) { throw "Window capture failed. $($camera.errors.Result)" }
        if (Test-Path "$runDir/capture.txt") {
            $pts = Get-Content "$runDir/capture.txt" -Tail 20 | Select-String '^out_time_us=(\d+)$' | Select-Object -Last 1
            if ($pts) { return (Get-GpuTimeUs) - [long]$pts.Matches[0].Groups[1].Value }
        }
        Start-Sleep -Milliseconds 30
    }
    throw 'No timestamp from the two-window recorder'
}

function Wait-DemoCue([double]$Second) {
    $until = $start + [long]($Second * 1000000)
    while (($remaining = $until - (Get-GpuTimeUs)) -gt 0) {
        Assert-VideoRunning $sender $receiver
        if ($camera.process.HasExited) { throw "Recording ended early. $($camera.errors.Result)" }
        Start-Sleep -Milliseconds ([Math]::Min(80, [Math]::Ceiling($remaining / 1000.0)))
    }
}

function Invoke-DemoActions {
    [CanvasReplay]::Post($receiver.process, 7)
    Wait-DemoCue 15.4
    [CanvasReplay]::Post($sender.process, 0x100, 0x77, 1)
    $null = Wait-CanvasEvent $viewerLog grant
    Wait-DemoCue 17
    Send-CanvasClick ([CanvasReplay]::Position($receiver.process, .135, .43))
    $click = Wait-CanvasEvent $viewerLog down
    if (!(Wait-CanvasEvent $viewerLog visible $click.seq)) { throw 'No visible click response' }

    Wait-DemoCue 19.2
    [CanvasReplay]::Post($receiver.process, 0x201, 1, [CanvasReplay]::Position($receiver.process, .135, .43))
    $null = Wait-CanvasEvent $hostLog down
    for ($i = 1; $i -le 72; ++$i) {
        Wait-DemoCue (19.2 + $i/24)
        $x = .135 + .287 * (1 - [Math]::Cos([Math]::PI * $i / 72)) / 2
        [CanvasReplay]::Post($receiver.process, 0x200, 1, [CanvasReplay]::Position($receiver.process, $x, .43))
    }
    Wait-DemoCue 23
    [CanvasReplay]::Post($receiver.process, 0x202, 0, [CanvasReplay]::Position($receiver.process, .422, .43))
    $i = 0
    foreach ($letter in 'FluxStream 183.50 mm'.ToCharArray()) {
        Wait-DemoCue (24.2 + $i++ * .17)
        [CanvasReplay]::Post($receiver.process, 0x102, [uint32]$letter, 1)
    }
    Wait-DemoCue 28.5
    [CanvasReplay]::Post($receiver.process, 0x20a, (120 -shl 16), [CanvasReplay]::Position($receiver.process, .7, .6, $true))
    $wheel = Wait-CanvasEvent $viewerLog wheel
    if (!(Wait-CanvasEvent $viewerLog visible $wheel.seq)) { throw 'No visible wheel response' }
    Wait-DemoCue 31.4
    [CanvasReplay]::Post($sender.process, 0x100, 0x77, 1)
    $null = Wait-CanvasEvent $viewerLog revoke
    Wait-RtcPanel $receiver '已连接 · 只读'
    Send-CanvasClick ([CanvasReplay]::Position($receiver.process, .26, .8))
    Wait-DemoCue 35.4
    Send-RateKey $sender 50
    Wait-DemoCue 39.5
    Send-RateKey $sender 118
    Wait-DemoCue 43.5
    Send-RateKey $sender 118
    Wait-DemoCue 45
    Send-RateKey $sender 118
}

function Invoke-DemoPanels {
    $dir = "$runDir/live"
    $pair = & $launcher -AI -Fps 60 -ProbeDirectory $dir
    $sender, $receiver = $pair.sender, $pair.receiver
    $hostLog = $viewerLog = $camera = $null
    try {
        $timer = [Diagnostics.Stopwatch]::StartNew()
        while (!(Test-Path "$dir/host.ready") -or !(Test-Path "$dir/viewer.ready") -or
               !(Select-String -LiteralPath "$dir/ai.csv" -SimpleMatch ',live,applied,' -Quiet)) {
            Assert-VideoRunning $sender $receiver
            if ($timer.Elapsed.TotalSeconds -gt 40) { throw 'Demo startup timed out' }
            Start-Sleep -Milliseconds 50
        }
        $tx = Read-RtcReport $dir host live -GpuFps 60
        $rx = Read-RtcReport $dir viewer live -GpuFps 60
        if (!$tx.motion_open -or !$rx.motion_open -or $tx.selected_pair.local_port -ne $rx.selected_pair.remote_port -or
            $tx.selected_pair.remote_port -ne $rx.selected_pair.local_port) { throw 'Check motion and ICE' }
        Wait-RtcPanel $sender '已连接 · 只读'
        Wait-RtcPanel $receiver '已连接 · 只读'
        $hostLog = Open-CanvasLog "$dir/host-input.csv"
        $viewerLog = Open-CanvasLog "$dir/viewer-input.csv"
        Send-RateKey $sender 118 # F7. Begin at 8 Mbps with ROI disabled.
        Start-Sleep -Milliseconds 500
        $camera = Start-DemoRecording $sender $receiver
        $start = Get-RecordingStart
        Invoke-DemoActions
        if (!$camera.process.WaitForExit(12000)) { throw 'Window capture timed out' }
        if ($camera.process.ExitCode) { throw "Recording failed. $($camera.errors.Result)" }
        Close-VideoProcess $receiver
        Close-VideoProcess $sender -WaitOnly
        $tx = Get-Content "$dir/host.json" -Raw | ConvertFrom-Json
        $rx = Get-Content "$dir/viewer.json" -Raw | ConvertFrom-Json
        if ($tx.reason -notin 'peer_close','signaling_closed','peer_disconnected' -or $rx.reason -ne 'local_close' -or
            $tx.cpu_frame_readbacks -or $rx.cpu_frame_readbacks -or $tx.leased -or $rx.leased) {
            throw 'Unexpected shutdown or GPU readback during recording'
        }
        @{
            start_us = $start
            soak = $Soak
            manifest_sha256 = (Get-FileHash -LiteralPath "$baseline/manifest.json").Hash
        } | ConvertTo-Json | Set-Content "$runDir/recording.json"
    } finally {
        foreach ($log in $hostLog,$viewerLog) {
            if ($log) { $log.reader.Dispose() }
        }
        foreach ($child in $camera,$sender,$receiver) {
            if ($child -and $child.process) {
                if (!$child.process.HasExited) { $child.process.Kill(); $null = $child.process.WaitForExit(5000) }
                $child.process.Dispose()
            }
        }
    }
}

Invoke-DemoPanels
Invoke-AiTrial 'overload' | ConvertTo-Json -Depth 8 | Set-Content "$runDir/overload.json"
Push-Location $repo
try {
    & $python -B -X utf8 -m ml.demo $runDir $baseline
    if ($LASTEXITCODE) { throw 'Unable to render the demo' }
} finally {
    Pop-Location
}
