# Dot-sourced by lab.ps1. Use the same process helpers as the W03 scenario.
function Assert-GpuDrained($Report) {
    $message = "Incomplete GPU or input cleanup on $($Report.role)"
    foreach ($name in 'drained','ai_pending_at_close','ai_selected_at_close','ai_pending','ai_selected',
                      'input_authorized','input_dragging') {
        if (!$Report.psobject.Properties[$name] -or $Report.$name -isnot [bool]) { throw $message }
        if (!$name.EndsWith('_at_close') -and $Report.$name -ne ($name -eq 'drained')) { throw $message }
    }
    foreach ($name in 'leased','input_keys','input_pending') {
        if (!$Report.psobject.Properties[$name] -or
            ($Report.$name -isnot [long] -and $Report.$name -isnot [int]) -or $Report.$name -ne 0) {
            throw $message
        }
    }
}

function Read-RtcReport([string]$Directory, [string]$Role, [string]$ExpectedState, [switch]$H264, [int]$GpuFps = 0, [switch]$WithInput) {
    $raw = Get-Content -LiteralPath "$Directory/$Role.json" -Raw
    if ($raw -match 'a=(ice-|candidate:|fingerprint:)|v=0|candidate:|ice-pwd|ice-ufrag|password') {
        throw 'Sensitive signaling text in RTC report'
    }
    $result = $raw | ConvertFrom-Json
    if ($GpuFps) { $H264 = $true }
    $fps = if ($GpuFps) { $GpuFps } else { 30 }
    $codec = if ($H264) { 'H264' } else { 'VP8' }
    $width, $height = if ($H264) { 1920, 1080 } else { 1280, 720 }
    $messages = if ($H264 -and !$GpuFps -and $ExpectedState -eq 'disconnected') { 3 } else { 1 }
    $sent, $received = if ($Role -eq 'host') { $messages, 1 } else { 1, $messages }
    if ($result.role -ne $Role -or $result.state -ne $ExpectedState -or $result.transport -ne 'webrtc' -or
        $result.codec -ne $codec -or !$result.dtls_srtp -or $result.width -ne $width -or
        $result.height -ne $height -or $result.target_fps -ne $fps -or $result.frames -lt 1 -or
        ((!$H264 -or $Role -eq 'viewer' -or $GpuFps) -and $result.pixel_frame -lt 1) -or $result.rtp_frames -lt 1 -or $result.rtp_bytes -lt 1 -or
        $result.ice_in -lt 1 -or $result.ice_out -lt 1 -or !$result.channel_open -or !$result.control_ok -or
        ($WithInput -and ($result.messages_sent -lt 2 -or $result.messages_received -lt 2)) -or
        (!$WithInput -and ($result.messages_sent -ne $sent -or $result.messages_received -ne $received)) -or
        $result.connected_ms -le 0 -or $result.first_frame_ms -le 0 -or
        $result.first_frame_ms -gt $result.verified_ms -or $result.connected_ms -gt $result.verified_ms) {
        throw "Incomplete $Role RTC evidence in $Directory"
    }
    if ($ExpectedState -eq 'disconnected') {
        if ($result.reason -notin 'local_close','peer_close' -or $result.exit_kind -ne $result.reason) {
            throw "Unexpected $Role disconnect in $Directory"
        }
        if ($GpuFps) { Assert-GpuDrained $result }
    }
    if ($H264) {
        $implementation = if ($Role -eq 'host') { 'NVENC' } elseif ($GpuFps) { 'D3D11VA' } else { 'FFmpeg software' }
        $profile = if ($fps -eq 60) { '64002a' } else { '640028' }
        if ($result.implementation -ne $implementation -or $result.profile_level_id -ne $profile -or
            $result.packetization_mode -ne 1 -or !$result.codec_frames -or !$result.idrs -or
            $result.cpu_frame_readbacks -or $result.to_i420 -or $result.scaled -or
            ($ExpectedState -eq 'disconnected' -and $result.leased)) {
            throw "Unexpected H.264 codec, conversion or native frame lifetime in $Role"
        }
    }
    $pair = $result.selected_pair
    if (!$pair -or $pair.state -ne 'succeeded' -or $pair.protocol -ne 'udp' -or
        $pair.local_type -ne 'host' -or $pair.remote_type -ne 'host' -or
        $pair.local_ip -ne '127.0.0.1' -or $pair.remote_ip -ne '127.0.0.1' -or
        $pair.local_port -lt 1 -or $pair.local_port -gt 65535 -or
        $pair.remote_port -lt 1 -or $pair.remote_port -gt 65535 -or
        $pair.local_port -eq $pair.remote_port) {
        throw "Missing selected loopback pair for $Role"
    }
    return $result
}

function Invoke-RtcTrial([int]$Index) {
    $dir = (New-Item -ItemType Directory -Path ('{0}/{1:00}' -f $runDir, $Index)).FullName
    $options = @('--rtc', [guid]::NewGuid().ToString('N'), $dir)
    if ($Index -le 2) { $options += '--snapshot' }
    $sender = $receiver = $null
    try {
        if ($Index % 2) {
            $sender = New-VideoProcess $hostExe $options
            $receiver = New-VideoProcess $viewerExe $options
        } else {
            $receiver = New-VideoProcess $viewerExe $options
            $sender = New-VideoProcess $hostExe $options
        }
        $timer = [Diagnostics.Stopwatch]::StartNew()
        while (!(Test-Path "$dir/host.ready") -or !(Test-Path "$dir/viewer.ready")) {
            Assert-VideoRunning $sender $receiver
            if ($timer.Elapsed.TotalSeconds -gt 25) { throw "Timeout waiting for RTC trial $Index" }
            Start-Sleep -Milliseconds 25
        }
        $null = Read-RtcReport $dir host live
        $null = Read-RtcReport $dir viewer live
        Start-Sleep -Milliseconds 450
        Assert-VideoRunning $sender $receiver
        if ($Index % 2) {
            $closed = 'host'
            Close-VideoProcess $sender
            Close-VideoProcess $receiver -WaitOnly
        } else {
            $closed = 'viewer'
            Close-VideoProcess $receiver
            Close-VideoProcess $sender -WaitOnly
        }
        $tx = Read-RtcReport $dir host disconnected
        $rx = Read-RtcReport $dir viewer disconnected
        if ($tx.selected_pair.local_port -ne $rx.selected_pair.remote_port -or
            $tx.selected_pair.remote_port -ne $rx.selected_pair.local_port -or
            $tx.ice_in -ne $rx.ice_out -or $tx.ice_out -ne $rx.ice_in -or
            $rx.pixel_frame -gt $tx.frames -or $rx.frames -gt $tx.frames) {
            throw "Host and Viewer disagree on media or ICE in trial $Index"
        }
        foreach ($report in $tx, $rx) {
            if ($report.role -eq $closed) {
                if ($report.reason -ne 'local_close') { throw "Unexpected local exit in trial $Index" }
            } elseif ($report.reason -ne 'peer_close') {
                throw "Missing peer disconnect in trial $Index"
            }
        }
        if ($Index -le 2) {
            $other = if ($closed -eq 'host') { 'viewer' } else { 'host' }
            foreach ($file in 'host.png','viewer.png',"$other-closed.png") {
                if (!(Get-Item -LiteralPath "$dir/$file").Length) { throw "Missing screenshot $file" }
            }
        }
        Write-Host "Trial $Index passed, $($rx.frames) frames, first frame $($rx.first_frame_ms) ms"
        [pscustomobject]@{
            trial = $Index; connected_ms = $rx.connected_ms; first_frame_ms = $rx.first_frame_ms
            verified_ms = $rx.verified_ms; source_frames = $tx.frames; received_frames = $rx.frames
            rtp_bytes = $rx.rtp_bytes; codec = $rx.codec; transport = $rx.selected_pair.protocol
            local_ip = $rx.selected_pair.local_ip; remote_ip = $rx.selected_pair.remote_ip
            local_type = $rx.selected_pair.local_type; remote_type = $rx.selected_pair.remote_type
            pongs = $rx.messages_received; closed_first = $closed
        }
    } catch {
        'rtc_trial_failed' | Set-Content -LiteralPath "$dir/failure.txt" -Encoding utf8
        throw
    } finally {
        foreach ($child in $receiver, $sender) {
            if ($child -and $child.process) {
                if (!$child.process.HasExited) { $child.process.Kill(); $child.process.WaitForExit(5000) | Out-Null }
                $child.process.Dispose()
            }
        }
    }
}

function Test-RtcFailure([string]$Label, [string]$Expected, [int]$HeaderBytes) {
    $dir = (New-Item -ItemType Directory -Path "$runDir/$Label").FullName
    $name = [guid]::NewGuid().ToString('N')
    $server = $child = $null
    try {
        if ($HeaderBytes) {
            # Send only part of a header, or a complete header with a bad version.
            $options = [IO.Pipes.PipeOptions]::Asynchronous -bor [IO.Pipes.PipeOptions]::CurrentUserOnly
            $server = [IO.Pipes.NamedPipeServerStream]::new("FluxStream.Signal-$name",
                [IO.Pipes.PipeDirection]::InOut, 1, [IO.Pipes.PipeTransmissionMode]::Byte, $options)
            $pending = $server.WaitForConnectionAsync()
        }
        $child = New-VideoProcess $viewerExe @('--rtc', $name, $dir)
        if ($server) {
            if (!$pending.Wait(5000)) { throw "Viewer did not connect during $Label" }
            $server.Write([byte[]]::new($HeaderBytes), 0, $HeaderBytes)
        }
        $limit = if ($HeaderBytes) { 5000 } else { 16000 }
        if (!$child.process.WaitForExit($limit) -or $child.process.ExitCode -ne 1) {
            throw "Expected a bounded error exit during $Label"
        }
        $result = Get-Content "$dir/viewer.json" -Raw | ConvertFrom-Json
        $kind = if ($Expected.EndsWith('_timeout')) { 'timeout' } else { 'error' }
        if ($result.state -ne 'failed' -or $result.reason -ne $Expected -or $result.exit_kind -ne $kind -or
            $result.frames -or $result.selected_pair -or (Test-Path "$dir/viewer.ready")) {
            throw "Incorrect RTC diagnostic during $Label"
        }
    } finally {
        if ($server) { $server.Dispose() }
        if ($child) {
            if (!$child.process.HasExited) { $child.process.Kill(); $child.process.WaitForExit(5000) | Out-Null }
            $child.process.Dispose()
        }
    }
}

function Wait-RtcPanel($Child, [string]$State) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        $Child.process.Refresh()
        if ($Child.process.HasExited) { throw "Window closed before reaching $State" }
        if ($Child.process.MainWindowTitle.EndsWith(" · $State")) { return }
        Start-Sleep -Milliseconds 50
    } while ($timer.Elapsed.TotalSeconds -lt 15)
    throw "Window did not reach $State"
}

# Interactive mode keeps a disconnected panel visible. Restart just one side
# with the same name and verify that the old panel cannot silently go live.
function Test-RtcRestart([string]$First, [string]$Other) {
    $options = @('--rtc', [guid]::NewGuid().ToString('N'))
    $one = $two = $null
    try {
        $one = New-VideoProcess "$build/$First.exe" $options
        $two = New-VideoProcess "$build/$Other.exe" $options
        Wait-RtcPanel $one '已连接 · 只读'
        Wait-RtcPanel $two '已连接 · 只读'
        Close-VideoProcess $one
        Wait-RtcPanel $two '已断开'
        $one = New-VideoProcess "$build/$First.exe" $options
        Wait-RtcPanel $one '等待连接'
        Start-Sleep -Milliseconds 500
        Wait-RtcPanel $two '已断开'
        Close-VideoProcess $one
        Close-VideoProcess $two
        Write-Host "Restarted $First, original $Other stayed disconnected."
    } finally {
        foreach ($child in $one, $two) {
            if ($child -and $child.process) {
                if (!$child.process.HasExited) { $child.process.Kill(); $child.process.WaitForExit(5000) | Out-Null }
                $child.process.Dispose()
            }
        }
    }
}

function Invoke-RtcSmoke {
    $trials = @(foreach ($i in 1..10) { Invoke-RtcTrial $i })
    $trials | Export-Csv "$runDir/trials.csv" -UseQuotes AsNeeded -Encoding utf8
    Test-RtcRestart 'Host' 'Viewer'
    Test-RtcRestart 'Viewer' 'Host'
    Test-RtcFailure 'invalid-header' 'invalid_signaling' 16
    Test-RtcFailure 'stalled-header' 'signaling_io_timeout' 1
    Test-RtcFailure 'no-host' 'signaling_timeout' 0
    $times = @($trials.first_frame_ms | Sort-Object)
    $metrics = [ordered]@{
        passed = $trials.Count
        interactive_restarts = @('Host', 'Viewer')
        expected_failures = @('invalid_signaling', 'signaling_io_timeout', 'signaling_timeout')
        first_frame_ms = [ordered]@{ min = $times[0]; p50 = $times[4]; p95 = $times[9]; max = $times[9] }
        received_frames = ($trials.received_frames | Measure-Object -Sum).Sum
        control_replies = ($trials.pongs | Measure-Object -Sum).Sum
    }
    $metrics | ConvertTo-Json | Set-Content "$runDir/metrics.json" -Encoding utf8
    Write-Host "RTC passed: 10/10, Viewer first frame p50 $($times[4]) ms, p95 $($times[9]) ms. Three failure cases verified."
}
