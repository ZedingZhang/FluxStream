# Dot-sourced after local-video.ps1 and rtc-smoke.ps1. Use the same QPC epoch
# as the two programs, so connection setup and shutdown have no bearing on fps.
function Get-GpuTimeUs {
    [long][Math]::Floor([Diagnostics.Stopwatch]::GetTimestamp() * (1e6 / [Diagnostics.Stopwatch]::Frequency))
}

# PDH is optional. Take one-second samples off the application and harness
# threads. Keep only our two PIDs' counters on the adapter selected by Host.
function Get-EngineSamples {
    param($SenderId, $ReceiverId, $Adapter, $Duration, $Samples)
    $luid = $Adapter.Substring(2).PadLeft(16, '0')
    $pattern = '^pid_(\d+)_luid_0x([0-9a-f]+)_0x([0-9a-f]+)_phys_(\d+)_eng_(\d+)_engtype_(\w+)$'
    Get-Counter '\GPU Engine(*)\Utilization Percentage' -SampleInterval 1 -MaxSamples ($Duration - 1) -ErrorAction SilentlyContinue |
        ForEach-Object {
            $now = [long][Math]::Floor([Diagnostics.Stopwatch]::GetTimestamp() * (1e6 / [Diagnostics.Stopwatch]::Frequency))
            $engines = @{}
            foreach ($c in $_.CounterSamples) {
                if ($c.Status -notin 0,1 -or $c.InstanceName -notmatch $pattern -or
                    $Matches[2] + $Matches[3] -ne $luid -or [int]$Matches[1] -notin $SenderId,$ReceiverId -or
                    ![double]::IsFinite($c.CookedValue) -or $c.CookedValue -lt 0) { continue }
                $key = "$($Matches[6]).$($Matches[4]).$($Matches[5])"
                if (!$engines[$key]) {
                    $engines[$key] = [pscustomobject]@{ time_us = $now; engine = $key; host_pct = $null; viewer_pct = $null }
                }
                $role = if ([int]$Matches[1] -eq $SenderId) { 'host_pct' } else { 'viewer_pct' }
                $engines[$key].$role = [Math]::Round($c.CookedValue, 3)
            }
            foreach ($sample in $engines.Values) { $Samples.Enqueue($sample) }
        }
}

function Start-EngineProbe($Sender, $Receiver, [int]$Duration) {
    try {
        $samples = [Collections.Concurrent.ConcurrentQueue[object]]::new()
        $worker = [PowerShell]::Create()
        $null = $worker.AddScript((Get-Command Get-EngineSamples).Definition).AddArgument($Sender.process.Id).
            AddArgument($Receiver.process.Id).AddArgument($gpu.adapter_luid).AddArgument($Duration).AddArgument($samples)
        @{ worker = $worker; task = $worker.BeginInvoke(); samples = $samples }
    } catch { Write-Warning 'Unable to start GPU counter sampling.' }
}

function Stop-EngineProbe($Probe, [string]$Dir) {
    if (!$Probe) { return 'counter_start_failed' }
    try {
        if (!$Probe.task.IsCompleted) { $null = $Probe.worker.BeginStop($null, $null) }
        $samples = $Probe.samples.ToArray()
        if (!$samples.Count) {
            if ($Probe.worker.Streams.Error.Count) { return 'counter_unavailable' }
            return 'no_matching_pdh_counters'
        }
        $samples | Export-Csv -LiteralPath "$Dir/engine.csv" -UseQuotes AsNeeded -Encoding utf8
        return 'sampled'
    } catch { return 'counter_unavailable' }
    finally {
        if ($Probe.task.AsyncWaitHandle.WaitOne(500)) { $Probe.worker.Dispose() }
    }
}

function Measure-EngineLoad([string]$Dir, $Run) {
    if (!$Run.psobject.Properties['engine_probe']) { return @{ status = 'not_requested' } }
    if ($Run.engine_probe -ne 'sampled') { return @{ status = $Run.engine_probe } }
    $rows = Import-Csv -LiteralPath "$Dir/engine.csv" | Where-Object {
        [long]$_.time_us -ge $Run.start_us -and [long]$_.time_us -lt $Run.end_us
    }
    if (!$rows) { return @{ status = 'outside_measurement' } }
    # A common positive interval suggests shared load. It cannot prove stalls.
    $loads = @(foreach ($engine in ($rows | Group-Object engine)) {
        $both = @($engine.Group | Where-Object { $_.host_pct -ne '' -and $_.viewer_pct -ne '' })
        [ordered]@{
            engine = $engine.Name
            host_peak_pct = ($engine.Group | Where-Object host_pct -ne '' | ForEach-Object { [double]$_.host_pct } | Measure-Object -Maximum).Maximum
            viewer_peak_pct = ($engine.Group | Where-Object viewer_pct -ne '' | ForEach-Object { [double]$_.viewer_pct } | Measure-Object -Maximum).Maximum
            paired = $both.Count
            both_active = if ($both.Count) { @($both | Where-Object { [double]$_.host_pct -gt 0 -and [double]$_.viewer_pct -gt 0 }).Count }
            combined_peak_pct = ($both | ForEach-Object { [double]$_.host_pct + [double]$_.viewer_pct } | Measure-Object -Maximum).Maximum
        }
    })
    @{ status = 'sampled'; engines = $loads }
}

function Invoke-GpuTrial([string]$Mode, [int]$Fps) {
    $dir = (New-Item -ItemType Directory -Path "$runDir/$Mode$Fps").FullName
    $name = [guid]::NewGuid().ToString('N')
    $sender = $receiver = $probe = $null
    Write-Host "Running $Mode 1080p$Fps for $Seconds seconds"
    try {
        if ($Mode -eq 'rtc') {
            $options = @('--rtc-gpu', $name, $Fps, $dir)
            $sender = New-VideoProcess $hostExe $options
            $receiver = New-VideoProcess $viewerExe $options
            $startup = [Diagnostics.Stopwatch]::StartNew()
            while (!(Test-Path "$dir/host.ready") -or !(Test-Path "$dir/viewer.ready")) {
                Assert-VideoRunning $sender $receiver
                if ($startup.Elapsed.TotalSeconds -gt 25) { throw 'GPU WebRTC negotiation timed out' }
                Start-Sleep -Milliseconds 20
            }
            $null = Read-RtcReport $dir host live -GpuFps $Fps
            $null = Read-RtcReport $dir viewer live -GpuFps $Fps
        } else {
            $sender = New-VideoProcess $hostExe @('--local-video', $name, 1080, $dir, 1337, $Fps)
            $receiver = New-VideoProcess $viewerExe @('--local-video', $name, $dir, 0, $Fps)
            $null = Wait-VideoSignal "$dir/viewer-0.ready" $sender $receiver
        }
        $probe = Start-EngineProbe $sender $receiver $Seconds
        $start = Get-GpuTimeUs
        $end = $start + $Seconds * 1000000L
        while ((Get-GpuTimeUs) -lt $end) {
            Assert-VideoRunning $sender $receiver
            Start-Sleep -Milliseconds 100
        }
        if ($Mode -eq 'rtc') {
            Close-VideoProcess $receiver
            Close-VideoProcess $sender -WaitOnly
        } else {
            Close-VideoProcess $sender
            Close-VideoProcess $receiver -WaitOnly
        }
        $status = Stop-EngineProbe $probe $dir
        $probe = $null
        [ordered]@{
            mode = $Mode; fps = $Fps; seconds = $Seconds; start_us = $start; end_us = $end; engine_probe = $status
        } | ConvertTo-Json | Set-Content -LiteralPath "$dir/run.json" -Encoding utf8
    } finally {
        if ($probe) { $null = Stop-EngineProbe $probe $dir }
        foreach ($child in $receiver, $sender) {
            if ($child -and $child.process) {
                if (!$child.process.HasExited) { $child.process.Kill(); $child.process.WaitForExit(5000) | Out-Null }
                $child.process.Dispose()
            }
        }
    }
}

# These logs contain integers only. In particular, don't let an empty marker,
# timestamp, hardware slice or byte count silently turn into a valid zero.
function Read-GpuRows([string]$Path) {
    foreach ($row in Import-Csv -LiteralPath $Path) {
        foreach ($field in $row.psobject.Properties) {
            if ($field.Value -notmatch '^\d+$') { throw "Invalid $($field.Name) in $Path" }
            $field.Value = [long]$field.Value
        }
        $row
    }
}

function Measure-GpuBuffer([string]$Dir, $Run) {
    Set-StrictMode -Version Latest
    $stats = @(Read-GpuRows "$Dir/stats.csv")
    if ($stats.Count -lt 2) { throw 'Missing WebRTC reception statistics' }
    $prev = $stats[0]
    $first = $last = $null
    $intervals = foreach ($s in $stats[1..($stats.Count - 1)]) {
        $emitted = $s.jitter_emitted - $prev.jitter_emitted
        $delay = $s.jitter_buffer_delay_us - $prev.jitter_buffer_delay_us
        if ($emitted -lt 0 -or $delay -lt 0 -or $s.time_us -le $prev.time_us) { throw 'WebRTC counters regressed' }
        # A cumulative delta cannot be split at the run boundary. Include it
        # only when both sample timestamps fall in the measured window.
        $included = $prev.time_us -ge $Run.start_us -and $s.time_us -lt $Run.end_us
        if ($included) {
            if (!$first) { $first = $prev }
            $last = $s
        }
        [pscustomobject]@{
            elapsed_ms = ($s.time_us - $Run.start_us) / 1000
            interval_ms = ($s.time_us - $prev.time_us) / 1000
            included = [int]$included
            emitted = $emitted
            # The cumulative delay is a sum over frames. An empty interval has no mean.
            jitter_ms = if ($emitted) { [Math]::Round($delay / $emitted / 1000, 3) }
            rtt_ms = $s.rtt_us / 1000
            frames_dropped = $s.frames_dropped - $prev.frames_dropped
            packets_lost = $s.packets_lost - $prev.packets_lost
            retransmitted = $s.retransmitted_packets - $prev.retransmitted_packets
        }
        $prev = $s
    }
    $intervals | Export-Csv -LiteralPath "$Dir/buffer.csv" -UseQuotes AsNeeded -Encoding utf8
    if ($first -and $last.jitter_emitted -gt $first.jitter_emitted) {
        [Math]::Round(($last.jitter_buffer_delay_us - $first.jitter_buffer_delay_us) /
            ($last.jitter_emitted - $first.jitter_emitted) / 1000, 3)
    }
}

function Get-GpuTimeline($Sent, $Shown, [bool]$Rtc, [int[]]$Budgets = @(8000000)) {
    # Enforce the same missing-column checks during standalone replays as in lab.ps1.
    Set-StrictMode -Version Latest
    # One session per directory and a fixed epoch. Join the WGC and decoded
    # pixel markers, never assume that the RTP timestamps on both sides match.
    $byContent = @{}
    $last = $lastOutput = 0
    foreach ($s in $Sent) {
        if ($Rtc) {
            $content, $source, $media, $output = $s.frame, $s.draw_us, $s.source_us, $s.output_us
            if ($s.budget_bps -notin $Budgets -or !$s.target_bps -or $s.target_bps -gt $s.budget_bps) {
                throw "Unexpected WebRTC rate at $content"
            }
        } else {
            $content, $source, $media, $output = $s.content, $s.source_us, $s.media_us, $s.encoded_us
            if ($s.replay -or $s.epoch -or $s.width -ne 1920 -or $s.height -ne 1080) { throw "Invalid pipe frame $content" }
        }
        if ($content -le $last -or $output -le $lastOutput -or !$s.bytes -or !$source -or
            $source -gt $s.capture_us -or $s.capture_us -gt $media -or $media -gt $s.submit_us -or
            $s.submit_us -gt $output) { throw "Invalid source or encode timestamp at $content" }
        $byContent[$content] = $s
        $last, $lastOutput = $content, $output
    }
    $last = $lastPresent = 0
    foreach ($v in $Shown) {
        $content = $v.pixel_frame
        $s = $byContent[$content]
        if (!$s -or $v.pixel_epoch -ne 0 -or $content -lt $last -or $v.present_us -le $lastPresent -or
            $v.slice -lt 0 -or $v.slice -ge $v.array_size) { throw "Invalid decoded pixel marker or surface at $content" }
        if ($Rtc) {
            $source, $output = $s.draw_us, $s.output_us
            if ($v.converted_us -gt $v.sink_us -or $v.sink_us -gt $v.pull_us -or
                $v.pull_us -gt $v.draw_us -or $v.draw_us -gt $v.present_us) { throw "Invalid sink timing at $content" }
        } else {
            $source, $output = $s.source_us, $s.encoded_us
            foreach ($field in 'session','frame','epoch','content','width','height','source_us','capture_us','media_us') {
                if ($s.$field -ne $v.$field) { throw "Pipe metadata mismatch at $content ($field)" }
            }
        }
        if ($output -gt $v.received_us -or $v.received_us -gt $v.decoded_us -or
            $v.decoded_us -gt $v.converted_us -or $v.converted_us -gt $v.present_us -or
            $v.present_us -gt $v.returned_us) { throw "Invalid decoder or display timing at $content" }
        [pscustomobject][ordered]@{
            content = $content; duplicate = [int]($content -eq $last)
            source_us = $source; wgc_us = $s.wgc_us; capture_us = $s.capture_us
            submit_us = $s.submit_us; encoded_us = $output; received_us = $v.received_us
            decoded_us = $v.decoded_us; converted_us = $v.converted_us
            sink_us = if ($Rtc) { $v.sink_us }
            pull_us = if ($Rtc) { $v.pull_us }
            draw_us = if ($Rtc) { $v.draw_us }
            present_us = $v.present_us; returned_us = $v.returned_us
            source_to_present_us = $v.present_us - $source
            capture_to_present_us = $v.present_us - $s.capture_us
            idr = $s.idr; bytes = $s.bytes
        }
        $last, $lastPresent = $content, $v.present_us
    }
}

function Measure-GpuWindow($Run, $Timeline, $Sent) {
    $start, $end = $Run.start_us, $Run.end_us
    $rtc = $Run.mode -eq 'rtc'
    $samples = [ordered]@{}
    foreach ($key in 'source_to_present','capture_to_present','source_to_capture','capture_to_submit',
        'encode','transport','decode','convert','ready_to_present','present_call','frame_age') {
        $samples[$key] = [Collections.Generic.List[long]]::new()
    }
    if ($rtc) {
        foreach ($key in 'convert_to_sink','sink_to_pull','swap_wait','draw') {
            $samples[$key] = [Collections.Generic.List[long]]::new()
        }
    }
    $last = $start
    $maxGap = $longGaps = $duplicates = 0
    $displayed = @{}
    $bits = [long[]]::new($Run.seconds)
    $pictures = [int[]]::new($Run.seconds)
    $encoded = $bytes = $missing = 0
    foreach ($t in $Timeline) {
        $p = $t.present_us
        if ($t.duplicate) {
            if ($p -ge $start -and $p -lt $end) { ++$duplicates }
            continue
        }
        $displayed[$t.content] = $true
        if ($p -lt $start -or $p -ge $end) { continue }
        ++$pictures[[Math]::Floor(($p - $start) / 1e6)]
        $gap = $p - $last
        $maxGap = [Math]::Max([long]$maxGap, $gap)
        if ($gap -gt 100000) { ++$longGaps }
        $last = $p
        $samples.source_to_present.Add($t.source_to_present_us)
        $samples.capture_to_present.Add($t.capture_to_present_us)
        $samples.source_to_capture.Add($t.capture_us - $t.source_us)
        $samples.capture_to_submit.Add($t.submit_us - $t.capture_us)
        $samples.encode.Add($t.encoded_us - $t.submit_us)
        $samples.transport.Add($t.received_us - $t.encoded_us)
        $samples.decode.Add($t.decoded_us - $t.received_us)
        $samples.convert.Add($t.converted_us - $t.decoded_us)
        $samples.ready_to_present.Add($p - $t.converted_us)
        $samples.present_call.Add($t.returned_us - $p)
        if ($rtc) {
            $samples.convert_to_sink.Add($t.sink_us - $t.converted_us)
            $samples.sink_to_pull.Add($t.pull_us - $t.sink_us)
            $samples.swap_wait.Add($t.draw_us - $t.pull_us)
            $samples.draw.Add($p - $t.draw_us)
        }
    }
    $maxGap = [Math]::Max([long]$maxGap, $end - $last)
    if ($end - $last -gt 100000) { ++$longGaps }
    foreach ($s in $Sent) {
        if ($rtc) { $out, $content = $s.output_us, $s.frame }
        else { $out, $content = $s.encoded_us, $s.content }
        if ($out -ge $start -and $out -lt $end) {
            ++$encoded
            $bytes += $s.bytes
            $bits[[Math]::Floor(($out - $start) / 1e6)] += 8 * $s.bytes
            if (!$displayed.ContainsKey($content)) { ++$missing }
        }
    }
    # Sample the most recent distinct picture on a fixed grid. This includes
    # the time a frame remains visible when no new picture is presented.
    $index = $frozen = 0
    $latest = $null
    for ($i = 0; $i -lt $Run.fps * $Run.seconds; ++$i) {
        $tick = $start + [long][Math]::Floor($i * 1e6 / $Run.fps)
        while ($index -lt $Timeline.Count -and $Timeline[$index].present_us -le $tick) {
            if (!$Timeline[$index].duplicate) { $latest = $Timeline[$index] }
            ++$index
        }
        if (!$latest) { throw 'No image at the start of measurement' }
        $samples.frame_age.Add($tick - $latest.source_us)
        if ($tick - $latest.present_us -gt 100000) { ++$frozen }
    }
    $distinct = $samples.source_to_present.Count
    if (!$encoded -or !$distinct -or !$samples.frame_age.Count -or $missing -eq $encoded) {
        throw 'No matching video during the measured interval'
    }
    $result = [ordered]@{
        mode = $Run.mode; target_fps = $Run.fps; seconds = $Run.seconds
        fps = [Math]::Round($distinct / $Run.seconds, 3); distinct = $distinct; duplicates = $duplicates
        encoded = $encoded; effective_bps = [Math]::Round(8 * $bytes / $Run.seconds)
        peak_second_bps = ($bits | Measure-Object -Maximum).Maximum
        min_second_frames = ($pictures | Measure-Object -Minimum).Minimum
        not_presented = $missing; missing_fraction = $missing / $encoded
        max_gap_ms = $maxGap / 1000; gaps_over_100ms = $longGaps
        age_samples = $samples.frame_age.Count; frozen_fraction = $frozen / $samples.frame_age.Count
    }
    foreach ($key in $samples.Keys) { $result[$key + '_ms'] = Get-VideoPercentiles $samples[$key] }
    $result
}

function Test-GpuTrial([string]$Dir, [string]$Mode, [int]$Fps, [int[]]$Budgets = @(8000000)) {
    Set-StrictMode -Version Latest
    $run = Get-Content -LiteralPath "$Dir/run.json" -Raw | ConvertFrom-Json
    if ($run.mode -ne $Mode -or $run.fps -ne $Fps -or $run.seconds -lt 15 -or $run.seconds -gt 600 -or
        $run.start_us -le 0 -or $run.end_us - $run.start_us -ne $run.seconds * 1000000L) { throw "Invalid run window in $Dir" }
    $rtc = $Mode -eq 'rtc'
    if ($rtc) {
        $tx = Read-RtcReport $Dir host disconnected -GpuFps $Fps
        $rx = Read-RtcReport $Dir viewer disconnected -GpuFps $Fps
        if ($tx.selected_pair.local_port -ne $rx.selected_pair.remote_port -or
            $tx.selected_pair.remote_port -ne $rx.selected_pair.local_port -or
            $tx.reason -notin 'peer_close','signaling_closed','peer_disconnected' -or $rx.reason -ne 'local_close' -or
            $tx.format -ne 'NV12' -or !$tx.set_rates_calls -or $tx.marker_bytes -ne $tx.markers * 288 * 8 * 4) {
            throw "Incomplete RTC GPU evidence in $Dir"
        }
        $caps = Get-Content -LiteralPath "$Dir/nvenc.json" -Raw | ConvertFrom-Json
        $sent = @(Read-GpuRows "$Dir/encoded.csv")
    } else {
        $tx = Get-Content -LiteralPath "$Dir/host.json" -Raw | ConvertFrom-Json
        $rx = Get-Content -LiteralPath "$Dir/viewer-0.json" -Raw | ConvertFrom-Json
        $caps = $tx.encoder
        $sent = @(Read-GpuRows "$Dir/host.csv")
        if ($tx.connections -ne 1 -or $tx.sent -ne $sent.Count -or $rx.decoder -ne 'd3d11va' -or $rx.processor_fps -ne $Fps -or
            $rx.decoded -ne $rx.presented + $rx.replaced + $rx.pending -or $rx.decoded -gt $tx.sent) {
            throw "Invalid pipe session or hardware decoder in $Dir"
        }
    }
    $shown = @(Read-GpuRows "$Dir/viewer.csv")
    $level = if ($Fps -eq 60) { 42 } else { 40 }
    if (!$caps.h264 -or $caps.input_format -ne 'NV12' -or $caps.bitrate -ne 8000000 -or
        $caps.fps -ne $Fps -or $caps.requested_level -ne $level -or !$sent.Count -or !$sent[0].idr -or
        $tx.cpu_frame_readbacks -ne 0 -or $tx.cpu_frame_bytes -ne 0 -or !$tx.markers -or
        $rx.cpu_frame_readbacks -ne 0 -or $rx.cpu_frame_bytes -ne 0 -or $rx.format -ne 'AV_PIX_FMT_D3D11' -or
        $rx.marker_bytes -ne $rx.markers * 288 * 8 * 4 -or $rx.markers -lt $rx.presented -or
        !$shown.Count -or $shown.Count -ne $rx.presented) { throw "Hardware, marker or readback check failed in $Dir" }
    $timeline = @(Get-GpuTimeline $sent $shown $rtc $Budgets)
    $timeline | Export-Csv -LiteralPath "$Dir/timeline.csv" -UseQuotes AsNeeded -Encoding utf8
    $metrics = Measure-GpuWindow $run $timeline $sent
    $metrics.gpu_engines = Measure-EngineLoad $Dir $run
    $metrics.cpu_frame_readbacks = $tx.cpu_frame_readbacks + $rx.cpu_frame_readbacks
    $metrics.jitter_ms = if ($rtc) { Measure-GpuBuffer $Dir $run }
    if ($rtc) {
        $metrics.frames_dropped = $rx.frames_dropped
        $metrics.rtp_bytes = $rx.rtp_bytes
        $metrics.pool_drops = $tx.pool_drops
    }
    $metrics | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath "$Dir/metrics.json" -Encoding utf8
    Write-Host "$Mode 1080p$Fps measured $($metrics.fps) fps, source p95 $($metrics.source_to_present_ms.p95) ms, capture p95 $($metrics.capture_to_present_ms.p95) ms"
    $metrics
}

function Test-GpuRuns([string]$Directory) {
    $trials = [ordered]@{}
    $summary = foreach ($rate in 30,60) {
        foreach ($mode in 'pipe','rtc') {
            $m = Test-GpuTrial "$Directory/$mode$rate" $mode $rate
            $trials["$mode$rate"] = $m
            [pscustomobject]@{
                mode = $mode; target_fps = $rate; seconds = $m.seconds
                fps = $m.fps; distinct = $m.distinct; effective_bps = $m.effective_bps
                source_p50_ms = $m.source_to_present_ms.p50; source_p95_ms = $m.source_to_present_ms.p95
                source_p99_ms = $m.source_to_present_ms.p99; capture_p95_ms = $m.capture_to_present_ms.p95
                encode_p95_ms = $m.encode_ms.p95; transport_p95_ms = $m.transport_ms.p95
                decode_p95_ms = $m.decode_ms.p95; ready_to_present_p95_ms = $m.ready_to_present_ms.p95
                age_p95_ms = $m.frame_age_ms.p95; max_gap_ms = $m.max_gap_ms
                frozen_fraction = $m.frozen_fraction; jitter_ms = $m.jitter_ms; cpu_frame_readbacks = $m.cpu_frame_readbacks
            }
        }
    }
    if (@($summary.seconds | Sort-Object -Unique).Count -ne 1) { throw 'Different measurement durations' }
    $summary | Export-Csv -LiteralPath "$Directory/summary.csv" -UseQuotes AsNeeded -Encoding utf8
    $fast = $trials.rtc60
    # Separate the W03 continuous-motion floor from the W06 60 Hz goals.
    $result = [ordered]@{
        trials = $trials
        rtc30_usable = $trials.rtc30.fps -ge 24
        rtc60_roadmap = $fast.fps -ge 57 -and $fast.capture_to_present_ms.p95 -le 50
        rtc60_source = $fast.fps -ge 57 -and $fast.source_to_present_ms.p50 -le 35 -and $fast.source_to_present_ms.p95 -le 50
    }
    $result | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath "$Directory/metrics.json" -Encoding utf8
    . "$PSScriptRoot/rtc-report.ps1"
    Write-GpuReport $Directory $result
    if (!$result.rtc30_usable) { throw 'RTC 1080p30 below 24 distinct fps' }
    if (!$result.rtc60_roadmap -or !$result.rtc60_source) {
        Write-Warning 'Measured hardware path. 1080p60 performance goals not fully met. See metrics.json.'
    }
}

function Invoke-GpuRuns {
    foreach ($rate in 30,60) {
        Invoke-GpuTrial pipe $rate
        Invoke-GpuTrial rtc $rate
    }
    Test-GpuRuns $runDir
}
