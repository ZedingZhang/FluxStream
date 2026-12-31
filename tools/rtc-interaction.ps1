# Dot-sourced after local-video.ps1 and rtc-smoke.ps1. Keep recovery inputs
# out of the latency population by using a second, independent connection.
function Open-CanvasLog([string]$Path) {
    $reader = [IO.StreamReader]::new([IO.File]::Open($Path, 'Open', 'Read', 'ReadWrite'))
    @{ path = $Path; reader = $reader; header = $reader.ReadLine().Split(',') }
}

function Invoke-InteractionTrial([string]$Trial) {
    $dir = (New-Item -ItemType Directory -Path "$runDir/$Trial").FullName
    $options = @('--rtc-gpu', [guid]::NewGuid().ToString('N'), 60, $dir)
    $sender = $receiver = $hostLog = $viewerLog = $null
    try {
        $sender = New-VideoProcess $hostExe $options
        $receiver = New-VideoProcess $viewerExe $options
        $timer = [Diagnostics.Stopwatch]::StartNew()
        while (!(Test-Path "$dir/host.ready") -or !(Test-Path "$dir/viewer.ready")) {
            Assert-VideoRunning $sender $receiver
            if ($timer.Elapsed.TotalSeconds -gt 25) { throw "WebRTC startup timed out during $Trial" }
            Start-Sleep -Milliseconds 25
        }
        $tx = Read-RtcReport $dir host live -GpuFps 60
        $rx = Read-RtcReport $dir viewer live -GpuFps 60
        if (!$tx.motion_open -or !$rx.motion_open) { throw 'WebRTC motion channel unavailable' }
        if ($tx.selected_pair.local_port -ne $rx.selected_pair.remote_port -or
            $tx.selected_pair.remote_port -ne $rx.selected_pair.local_port) { throw 'Unmatched ICE ports' }
        Wait-RtcPanel $sender '已连接 · 只读'
        Wait-RtcPanel $receiver '已连接 · 只读'
        $hostLog = Open-CanvasLog "$dir/host-input.csv"
        $viewerLog = Open-CanvasLog "$dir/viewer-input.csv"
        [CanvasReplay]::Post($receiver.process, 7) # WM_SETFOCUS
        if ($Trial -eq 'recovery') {
            Send-CanvasClick ([CanvasReplay]::Position($receiver.process, .5, .5))
            Start-Sleep -Milliseconds 100
        }
        [CanvasReplay]::Post($sender.process, 0x100, 0x77, 1) # Host's F8
        if ($Trial -eq 'clicks') { Invoke-CanvasClicks } else { Invoke-CanvasRecovery }
        Close-VideoProcess $receiver
        Close-VideoProcess $sender -WaitOnly
        $tx = Get-Content "$dir/host.json" -Raw | ConvertFrom-Json
        $rx = Get-Content "$dir/viewer.json" -Raw | ConvertFrom-Json
        if ($tx.reason -notin 'peer_close','signaling_closed','peer_disconnected' -or $rx.reason -ne 'local_close' -or
            $tx.cpu_frame_readbacks -or $rx.cpu_frame_readbacks -or $tx.leased -or $rx.leased) {
            throw "Unexpected shutdown or GPU readback during $Trial"
        }
    } finally {
        foreach ($log in $hostLog,$viewerLog) {
            if ($log) { $log.reader.Dispose() }
        }
        foreach ($child in $sender,$receiver) {
            if ($child -and $child.process) {
                if (!$child.process.HasExited) { $child.process.Kill(); $child.process.WaitForExit(5000) | Out-Null }
                $child.process.Dispose()
            }
        }
    }
}

# Recheck the traces after both processes exit. The response must match a
# decoded frame's actual Present timestamp, not an acknowledgement on SCTP.
function Measure-CanvasClicks([string]$Dir, [int]$TimeoutMs) {
    $tx = @(Import-Csv -LiteralPath "$Dir/host-input.csv")
    $rx = @(Import-Csv -LiteralPath "$Dir/viewer-input.csv")
    $downs = @($rx | Where-Object event -eq down)
    $ups = @($tx | Where-Object event -eq up)
    $grants = @($rx | Where-Object event -eq grant)
    if ($downs.Count -ne 200 -or $grants.Count -ne 1 -or ![long]$grants[0].epoch) {
        throw 'Expected a single authorization and 200 Viewer clicks'
    }
    $draw = @{}
    foreach ($row in Import-Csv -LiteralPath "$Dir/encoded.csv") { $draw[$row.frame] = [long]$row.draw_us }
    $first = @{}
    foreach ($row in Import-Csv -LiteralPath "$Dir/viewer.csv") {
        if ([long]$row.pixel_response -and !$first.ContainsKey($row.pixel_response)) {
            $first[$row.pixel_response] = $row
        }
    }
    $executions = @{}
    $duplicates = 0
    foreach ($row in $tx | Where-Object event -eq down) {
        if ($executions.ContainsKey($row.seq)) { ++$duplicates } else { $executions[$row.seq] = $row }
    }
    $visible = @{}
    foreach ($row in $rx | Where-Object event -eq visible) {
        $frame = $first[$row.seq]
        if ($visible.ContainsKey($row.seq) -or !$frame -or $frame.pixel_frame -ne $row.pixel_frame -or
            $frame.present_us -ne $row.time_us) { throw "Invalid first response frame for $($row.seq)" }
        $visible[$row.seq] = $row
    }
    $last = $ready = $index = 0
    $timeline = @(foreach ($click in $downs) {
        $seq = $click.seq
        $start = [long]$click.time_us
        $exec = $executions[$seq]
        $seen = $visible[$seq]
        # One client pixel can span several source pixels after fitting.
        $cell = ($index++ * 73) % 200
        if ([long]$seq -le $last -or $start -lt $ready -or $click.epoch -ne $grants[0].epoch -or
            [Math]::Abs([int]$click.x - (48 + 96 * ($cell % 20))) -gt 8 -or
            [Math]::Abs([int]$click.y - (54 + 108 * [Math]::Floor($cell / 20))) -gt 8) {
            throw "Invalid click order, position or epoch at $seq"
        }
        if ($exec -and ($exec.epoch -ne $click.epoch -or $exec.x -ne $click.x -or $exec.y -ne $click.y -or
            $exec.response -ne $seq -or $exec.buttons -ne '1' -or [long]$exec.time_us -lt $start)) {
            throw "Host applied the wrong click at $seq"
        }
        if ($seen -and (!$exec -or $seen.epoch -ne $click.epoch -or
            $draw[$seen.pixel_frame] -lt [long]$exec.time_us -or [long]$seen.time_us -lt $draw[$seen.pixel_frame])) {
            throw "Invalid response epoch or time at $seq"
        }
        $last = [long]$seq
        $ready = $start + 1000L * $TimeoutMs
        $late = !$seen -or [long]$seen.time_us -gt $ready
        if (!$late) { $ready = [long]$seen.time_us }
        [pscustomobject]@{
            epoch = $click.epoch; seq = $seq; x = $click.x; y = $click.y; input_us = $start
            executed_us = if ($exec) { $exec.time_us }
            draw_us = if ($seen) { $draw[$seen.pixel_frame] }
            pixel_frame = if ($seen) { $seen.pixel_frame }
            present_us = if ($seen) { $seen.time_us }
            input_ms = if ($seen) { ([long]$seen.time_us - $start) / 1000 }
            timeout = [int]$late
        }
    })
    $timeline | Export-Csv -LiteralPath "$Dir/timeline.csv" -UseQuotes AsNeeded -Encoding utf8
    $times = @($timeline | Where-Object present_us | ForEach-Object input_ms | Sort-Object)
    $executed = @($timeline | Where-Object executed_us).Count
    if ($executions.Count -ne $executed -or $visible.Count -ne $times.Count -or $first.Count -ne $times.Count) { throw 'Unexpected input sequence' }
    $p95 = if ($times.Count) { $times[[Math]::Ceiling(.95 * $times.Count) - 1] }
    [ordered]@{
        clicks = $downs.Count; executed = $executed; duplicates = $duplicates
        visible = $times.Count; timeout_ms = $TimeoutMs; timeouts = [int]($timeline | Measure-Object timeout -Sum).Sum
        input_ms = [ordered]@{ p50 = if ($times.Count) { $times[[Math]::Ceiling(.5 * $times.Count) - 1] }; p95 = $p95 }
        p95_goal_met = $times.Count -eq $downs.Count -and $p95 -le 85
        released = $ups.Count -eq $downs.Count -and !($ups | Where-Object buttons -ne '0')
    }
}

function Invoke-RtcInteraction {
    . "$PSScriptRoot/../tests/rtc-interaction.ps1"
    $timeoutMs = 500
    Invoke-InteractionTrial clicks
    $metrics = Measure-CanvasClicks "$runDir/clicks" $timeoutMs
    Write-Host "200 clicks, $($metrics.executed) executed, $($metrics.duplicates) duplicates, $($metrics.visible) visible, $($metrics.timeouts) timeouts, p50 $($metrics.input_ms.p50) ms, p95 $($metrics.input_ms.p95) ms"
    Invoke-InteractionTrial recovery
    $metrics.recovery = $true
    foreach ($role in 'host','viewer') {
        $trace = Import-Csv -LiteralPath "$runDir/recovery/$role-input.csv"
        if (@($trace | Where-Object event -eq down).Count -ne 3) { $metrics.recovery = $false }
    }
    foreach ($trial in 'clicks','recovery') {
        $close = Import-Csv -LiteralPath "$runDir/$trial/host-input.csv" | Select-Object -Last 1
        if ($close.event -ne 'close' -or $close.keys -ne '0' -or $close.buttons -ne '0') { $metrics.recovery = $false }
    }
    $metrics | ConvertTo-Json | Set-Content -LiteralPath "$runDir/metrics.json" -Encoding utf8
    if (!$metrics.recovery -or !$metrics.released -or $metrics.duplicates -or $metrics.executed -ne 200 -or
        $metrics.visible -ne 200 -or $metrics.timeouts) { throw 'Canvas interaction checks failed; see metrics.json' }
    if (!$metrics.p95_goal_met) { Write-Warning 'Input p95 exceeded the 85 ms performance goal.' }
    Write-Host 'Drag, focus loss, text, wheel, revoke and disconnect checks passed.'
}
