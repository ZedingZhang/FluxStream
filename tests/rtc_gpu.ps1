#requires -Version 7.2
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/../tools/local-video.ps1"
. "$PSScriptRoot/../tools/rtc-smoke.ps1"
. "$PSScriptRoot/../tools/rtc-gpu.ps1"

function Assert-Rejected([scriptblock]$Action, [string]$Pattern) {
    try { $null = & $Action }
    catch {
        if ($_.Exception.Message -like $Pattern) { return }
        throw
    }
    throw "Expected rejection matching $Pattern"
}

# No video devices or desktop required. RTP timestamps intentionally differ.
# A long gap and a repeated painting must affect progress and fixed-grid age.
$sent = @(foreach ($i in 0..30) {
    $start = 10000000L + [long][Math]::Floor($i * 1e6 / 30)
    [pscustomobject]@{
        frame = [long]($i + 1); idr = [int](!$i); rtp = 9000 + 3000 * $i; bytes = 1000
        budget_bps = 8000000; target_bps = 7000000
        draw_us = $start; wgc_us = $start + 9000; capture_us = $start + 4000
        source_us = $start + 5000; submit_us = $start + 6000; output_us = $start + 8000
    }
})
$shown = @(foreach ($s in $sent) {
    if ($s.frame -in 3..8) { continue }
    $start = $s.draw_us
    [pscustomobject]@{
        pixel_frame = $s.frame; pixel_epoch = 0; slice = 1; array_size = 4; rtp = $s.rtp + 111
        received_us = $start + 11000; decoded_us = $start + 12000; converted_us = $start + 13000
        sink_us = $start + 14000; pull_us = $start + 15000; draw_us = $start + 16000
        present_us = $start + 18000; returned_us = $start + 18100
    }
})
$duplicate = $shown[1].psobject.Copy()
$duplicate.present_us += 1000
$duplicate.returned_us += 1000
$shown = $shown[0..1] + $duplicate + $shown[2..($shown.Count - 1)]
$timeline = @(Get-GpuTimeline $sent $shown $true)
$run = @{ mode = 'rtc'; fps = 30; seconds = 1; start_us = 10020000L; end_us = 11020000L }
$metrics = Measure-GpuWindow $run $timeline $sent
if ($metrics.fps -ne 24 -or $metrics.duplicates -ne 1 -or $metrics.not_presented -ne 6 -or
    $metrics.encoded -ne 30 -or $metrics.effective_bps -ne 240000 -or $metrics.gaps_over_100ms -ne 1 -or
    $metrics.source_to_present_ms.p95 -ne 18 -or $metrics.capture_to_present_ms.p50 -ne 14 -or
    $metrics.transport_ms.p99 -ne 3 -or $metrics.swap_wait_ms.p95 -ne 1 -or
    $metrics.age_samples -ne 30 -or $metrics.frame_age_ms.p95 -lt 100 -or !$metrics.frozen_fraction) {
    throw "Frame pairing or stall accounting failed $($metrics | ConvertTo-Json -Compress)"
}
$bad = $shown[0].psobject.Copy()
$bad.pixel_frame = 500L
Assert-Rejected { Get-GpuTimeline $sent @($bad) $true } 'Invalid decoded*'
$bad = $shown[0].psobject.Copy()
$bad.sink_us = $bad.draw_us + 1
Assert-Rejected { Get-GpuTimeline $sent @($bad) $true } 'Invalid sink*'
$bad = $shown[0].psobject.Copy()
$bad.received_us = $sent[0].output_us - 1
Assert-Rejected { Get-GpuTimeline $sent @($bad) $true } 'Invalid decoder*'
$bad = $shown[0].psobject.Copy()
$bad.psobject.Properties.Remove('pixel_epoch')
Assert-Rejected { Get-GpuTimeline $sent @($bad) $true } '*pixel_epoch*'
$bad = $sent[0].psobject.Copy()
$bad.psobject.Properties.Remove('capture_us')
Assert-Rejected { Get-GpuTimeline @($bad) $shown $true } '*capture_us*'

$dir = Join-Path ([IO.Path]::GetTempPath()) ("flux-gpu-" + [guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $dir
try {
    @(
        'time_us,jitter_buffer_delay_us,jitter_emitted,processing_delay_us,frames_dropped,rtt_us,packets_lost,retransmitted_packets'
        '0,0,0,0,0,500,0,0'
        '1000000,100000,1,101000,0,500,0,0'
        '2000000,100000,1,101000,0,500,0,0'
        '3000000,106000,3,108000,1,530,2,1'
        '4000000,110000,7,115000,1,530,2,1'
        '5000000,210000,8,220000,1,530,2,1'
    ) | Set-Content -LiteralPath "$dir/stats.csv"
    # Exclude the two 100 ms boundary spikes. An empty interval is not zero.
    # The two populated in-window intervals must be weighted by emitted count.
    $avg = Measure-GpuBuffer $dir @{ start_us = 1000000; end_us = 5000000 }
    $intervals = @(Import-Csv -LiteralPath "$dir/buffer.csv")
    if ($avg -ne 1.667 -or ($intervals.included -join '') -ne '01110' -or
        $intervals[1].jitter_ms -ne '' -or $intervals[2].jitter_ms -ne '3') {
        throw 'Incorrect jitter buffer measurement window, delta or empty interval'
    }
    if ($null -ne (Measure-GpuBuffer $dir @{ start_us = 1000000; end_us = 3000000 })) {
        throw 'An interval with no emitted frames has no measured delay'
    }
    $report = @{
        role = 'viewer'; state = 'disconnected'; transport = 'webrtc'; codec = 'H264'; dtls_srtp = $true
        width = 1920; height = 1080; target_fps = 60; frames = 5; pixel_frame = 6; rtp_frames = 5; rtp_bytes = 3000
        ice_in = 1; ice_out = 1; channel_open = $true; control_ok = $true; messages_sent = 1; messages_received = 1
        connected_ms = 100; first_frame_ms = 115; verified_ms = 120; implementation = 'D3D11VA'
        profile_level_id = '64002a'; packetization_mode = 1; codec_frames = 5; idrs = 1
        cpu_frame_readbacks = 0; to_i420 = 0; scaled = 0; leased = 0
        selected_pair = @{
            state = 'succeeded'; protocol = 'udp'; local_type = 'host'; remote_type = 'host'
            local_ip = '127.0.0.1'; remote_ip = '127.0.0.1'; local_port = 24500; remote_port = 24501
        }
    }
    $check = {
        $report | ConvertTo-Json | Set-Content -LiteralPath "$dir/viewer.json"
        Read-RtcReport $dir viewer disconnected -GpuFps 60
    }
    $null = & $check
    $report.implementation = 'FFmpeg software'
    Assert-Rejected $check 'Unexpected H.264*'
    $report.implementation = 'D3D11VA'
    $report.cpu_frame_readbacks = 1
    Assert-Rejected $check 'Unexpected H.264*'
} finally {
    foreach ($file in 'stats.csv','buffer.csv','viewer.json') {
        if (Test-Path -LiteralPath "$dir/$file") { Remove-Item -LiteralPath "$dir/$file" }
    }
    [IO.Directory]::Delete($dir)
}
