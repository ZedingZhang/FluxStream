# Dot-sourced by lab.ps1. Deliver keyboard messages only to our own Host.
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class RtcTestWindow {
   [DllImport("user32.dll", EntryPoint="PostMessageW", SetLastError=true)]
   public static extern bool Post(IntPtr hwnd, uint message, UIntPtr code, IntPtr data);
}
'@

function Send-RateKey($Sender, [int]$Code) {
    $p = $Sender.process
    $p.Refresh()
    if ($p.HasExited -or !$p.MainWindowHandle -or
        ![RtcTestWindow]::Post($p.MainWindowHandle, 0x0100, [uint32]$Code, 0)) {
        throw 'Could not send a command to the test Host'
    }
}

function Test-RateTimeline($Tx, $Rx) {
    $caps = Get-Content "$runDir/nvenc.json" -Raw | ConvertFrom-Json
    if (!$caps.h264 -or !$caps.dynamic_bitrate -or $caps.requested_level -ne 40 -or
        $caps.input_format -ne 'NV12' -or $caps.bitrate -ne 8000000 -or !$Tx.set_rates_calls -or
        $Tx.reconfigurations -lt 2 -or $Tx.selected_pair.local_port -ne $Rx.selected_pair.remote_port -or
        $Tx.selected_pair.remote_port -ne $Rx.selected_pair.local_port -or
        $Tx.reason -notin 'peer_close','signaling_closed','peer_disconnected' -or $Rx.reason -ne 'local_close') {
        throw 'Missing NVENC, rate callbacks, matched ICE ports or clean exit'
    }

    $log = @(Import-Csv "$runDir/host-commands.csv")
    if (($log.event -join ',') -ne 'start,request_key,budget,budget,pause,resume' -or
        ($log.budget_bps -join ',') -ne '8000000,8000000,2000000,4000000,0,4000000') {
        throw 'Unexpected rate command sequence'
    }
    $request, $pause, $resume = [long]$log[1].time_us, [long]$log[4].time_us, [long]$log[5].time_us
    $previous = $key = $resumed = $null
    $applied = [long]$caps.bitrate
    $frames = @(foreach ($row in Import-Csv "$runDir/encoded.csv") {
        foreach ($value in $row.psobject.Properties) {
            if ($value.Value -notmatch '^\d+$') { throw "Invalid frame column $($value.Name)" }
            $value.Value = [long]$value.Value
        }
        if ($row.source_us -gt $row.submit_us -or $row.submit_us -gt $row.output_us -or
            !$row.bytes -or $row.in_use -notin 1,2,3,4 -or $row.idr -notin 0,1 -or
            $row.reconfigured -ne [int]($row.target_bps -ne $applied) -or
            $row.force_idr -notin 0,1 -or $row.request_key -notin 0,1 -or
            ($row.force_idr -and !$row.idr) -or ($row.request_key -and !$row.force_idr) -or
            $row.target_bps -ne [Math]::Min($row.allocation_bps, $row.budget_bps) -or !$row.target_bps -or
            ($row.source_us -gt $pause + 100000 -and $row.source_us -lt $resume)) {
            throw "Invalid encoder result at frame $($row.frame)"
        }
        if ($previous) {
            $rtpDelta = ($row.rtp - $previous.rtp + 4294967296L) % 4294967296L
            if ($row.frame -le $previous.frame -or $row.output_us -le $previous.output_us -or
                !$rtpDelta -or $rtpDelta -gt 2147483647) { throw 'Frame or RTP timestamp out of order' }
        } elseif (!$row.idr) { throw 'First encoded frame was not an IDR' }
        if (!$key -and $row.request_key -and $row.output_us -ge $request) { $key = $row }
        if (!$resumed -and $row.output_us -ge $resume) { $resumed = $row }
        $row | Add-Member -NotePropertyName queue_us -NotePropertyValue ($row.submit_us - $row.source_us)
        $applied = $row.target_bps
        $previous = $row
        $row
    })
    if (($frames | Measure-Object reconfigured -Sum).Sum -ne $Tx.reconfigurations) {
        throw 'NVENC reconfiguration count disagrees with frame timeline'
    }
    if (!$key -or $key.output_us - $request -gt 1000000 -or
        !$resumed -or !$resumed.idr -or !$resumed.force_idr -or $resumed.output_us - $resume -gt 1000000 -or
        $resume - $pause -lt 3000000 -or $Rx.pixel_frame -lt $resumed.frame -or $Rx.pixel_frame -gt $Tx.frames -or
        $Rx.frames -gt $frames.Count -or $Rx.idrs -lt 3) {
        throw 'Keyframe request, pause or decoded recovery failed'
    }

    # Use complete, non-overlapping one-second windows from each command.
    # Report NVENC access unit bytes, separately from WebRTC's allocation.
    $stages = @($log[0], $log[2], $log[3], $log[4], $log[5])
    $windows = @(for ($i = 0; $i -lt $stages.Count; $i++) {
        $start = [long]$stages[$i].time_us
        $end = if ($i + 1 -lt $stages.Count) { [long]$stages[$i + 1].time_us } else { $frames[-1].output_us }
        $budget = [long]$stages[$i].budget_bps
        if ($i -in 1,2) {
            $changed = $frames | Where-Object {
                $_.submit_us -ge $start -and $_.submit_us -lt $end -and
                $_.budget_bps -eq $budget -and $_.reconfigured
            } | Select-Object -First 1
            if (!$changed) { throw "No NVENC reconfiguration for budget $budget" }
        }
        for ($second = 1; $start + 1000000 -le $end; $second++) {
            $stop = $start + 1000000
            $batch = @($frames | Where-Object { $_.output_us -ge $start -and $_.output_us -lt $stop })
            $queue = @($batch | ForEach-Object queue_us | Sort-Object)
            if ($budget -and (!$batch.Count -or $batch[-1].budget_bps -ne $budget)) {
                throw "No output for budget $budget in second $second"
            }
            [pscustomobject]@{
                stage = $i + 1; second = $second
                start_ms = [Math]::Round(($start - [long]$log[0].time_us) / 1000, 3)
                budget_bps = $budget
                mean_nvenc_bps = if ($batch.Count) { [Math]::Round(($batch | Measure-Object target_bps -Average).Average) } else { 0 }
                effective_bps = if ($batch.Count) { 8 * [long]($batch | Measure-Object bytes -Sum).Sum } else { 0 }
                frames = $batch.Count
                queue_p95_us = if ($queue.Count) { $queue[[Math]::Ceiling(.95 * $queue.Count) - 1] }
                peak_leases = if ($batch.Count) { [int]($batch | Measure-Object in_use -Maximum).Maximum } else { 0 }
                idrs = if ($batch.Count) { [int]($batch | Measure-Object idr -Sum).Sum } else { 0 }
            }
            $start = $stop
        }
    })
    $windows | Export-Csv "$runDir/seconds.csv" -UseQuotes AsNeeded -Encoding utf8
    $frames | Where-Object idr -eq 1 | Select-Object frame, rtp,
        @{n='time_ms';e={($_.output_us - [long]$log[0].time_us) / 1000}},
        budget_bps, target_bps, bytes, request_key, force_idr |
        Export-Csv "$runDir/keyframes.csv" -UseQuotes AsNeeded -Encoding utf8

    $targets = @()
    $means = @(foreach ($phase in 1,2,3) {
        $stable = @($windows | Where-Object { $_.stage -eq $phase -and $_.second -gt 1 })
        if ($stable.Count -lt 3) { throw 'Missing steady one-second windows' }
        $targets += [int]($stable | Measure-Object mean_nvenc_bps -Average).Average
        [int]($stable | Measure-Object effective_bps -Average).Average
    })
    if ($targets[1] -ge $targets[0] -or $targets[1] -ge $targets[2]) { throw 'NVENC target did not follow rate commands' }
    if ($means[1] -ge $means[0] -or $means[1] -ge $means[2]) { throw 'No measurable rate decrease and recovery' }
    $metrics = [ordered]@{
        codec = $Tx.codec; encoder = $Tx.implementation; decoder = $Rx.implementation
        profile_level_id = $Tx.profile_level_id; encoded = $frames.Count; decoded = $Rx.frames
        set_rates_calls = $Tx.set_rates_calls; reconfigurations = $Tx.reconfigurations
        budgets_bps = @(8000000,2000000,4000000); steady_nvenc_bps = $targets; steady_effective_bps = $means
        key_response_ms = ($key.output_us - $request) / 1000
        pause_ms = ($resume - $pause) / 1000
        resume_idr_ms = ($resumed.output_us - $resume) / 1000
        cpu_frame_readbacks = $Tx.cpu_frame_readbacks; to_i420 = $Tx.to_i420
        scaled = $Tx.scaled; pool_drops = $Tx.pool_drops
    }
    $metrics | ConvertTo-Json | Set-Content "$runDir/metrics.json" -Encoding utf8
    Write-Host "H.264 rate step passed. Mean encoded bitrates $($means -join ' / ') bps."
}

function Invoke-RateStep {
    $options = @('--rtc-h264', [guid]::NewGuid().ToString('N'), $runDir, '--snapshot')
    $sender = $receiver = $null
    try {
        $sender = New-VideoProcess $hostExe $options
        $receiver = New-VideoProcess $viewerExe $options
        $timer = [Diagnostics.Stopwatch]::StartNew()
        while (!(Test-Path "$runDir/host.ready") -or !(Test-Path "$runDir/viewer.ready")) {
            Assert-VideoRunning $sender $receiver
            if ($timer.Elapsed.TotalSeconds -gt 25) { throw 'WebRTC H.264 negotiation timed out' }
            Start-Sleep -Milliseconds 25
        }
        $null = Read-RtcReport $runDir host live -H264
        $null = Read-RtcReport $runDir viewer live -H264
        Write-Host 'Requesting IDR and changing the budget from 8 to 2 to 4 Mbps'
        Start-Sleep -Milliseconds 1500
        Send-RateKey $sender 82 # R
        Start-Sleep -Milliseconds 2700
        Send-RateKey $sender 50 # 2
        Start-Sleep -Milliseconds 4400
        Assert-VideoRunning $sender $receiver
        Send-RateKey $sender 51 # 3
        Start-Sleep -Milliseconds 4400
        Send-RateKey $sender 32 # Space
        Wait-RtcPanel $receiver '已暂停'
        Start-Sleep -Milliseconds 3400
        Send-RateKey $sender 32
        Wait-RtcPanel $receiver '已连接 · 只读'
        Start-Sleep -Milliseconds 2400
        Assert-VideoRunning $sender $receiver
        Close-VideoProcess $receiver
        Close-VideoProcess $sender -WaitOnly
        $tx = Read-RtcReport $runDir host disconnected -H264
        $rx = Read-RtcReport $runDir viewer disconnected -H264
        Test-RateTimeline $tx $rx
    } finally {
        foreach ($child in $sender, $receiver) {
            if ($child -and $child.process) {
                if (!$child.process.HasExited) { $child.process.Kill(); $child.process.WaitForExit(5000) | Out-Null }
                $child.process.Dispose()
            }
        }
    }
}
