# Dot-sourced by lab.ps1. Each run owns a private pipe name and fresh files.
function New-VideoProcess([string]$File, [string[]]$Arguments, $Launch, [string]$Injection, [string]$Recovery) {
    $p = [Diagnostics.Process]::new()
    $start = $p.StartInfo
    $start.FileName = $File
    $start.WorkingDirectory = $root
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardError = $true
    foreach ($arg in $Arguments) { $start.ArgumentList.Add($arg) }
    $null = $start.Environment.Remove('FLUXSTREAM_STARTUP_TEST')
    $null = $start.Environment.Remove('FLUXSTREAM_RECOVERY_TEST')
    if ($Recovery) { $start.Environment['FLUXSTREAM_RECOVERY_TEST'] = $Recovery }
    if ($Launch) {
        if ($Injection) { $start.Environment['FLUXSTREAM_STARTUP_TEST'] = $Injection }
        $Launch.launch_us = Get-GpuTimeUs
    }
    try {
        if (!$p.Start()) { throw "Cannot start $File" }
    } catch {
        $p.Dispose()
        throw
    }
    if ($Launch) { $Launch.pid = $p.Id }
    return @{ process = $p; pid = $p.Id; killed = $false; errors = $p.StandardError.ReadToEndAsync() }
}

function Assert-VideoRunning($Sender, $Receiver) {
    foreach ($child in $Sender, $Receiver) {
        $p = $child.process
        if ($p.HasExited) {
            throw "$($p.StartInfo.FileName) exited early ($($p.ExitCode)): $($child.errors.Result)"
        }
    }
}

function Wait-VideoSignal([string]$Path, $Sender, $Receiver) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        Assert-VideoRunning $Sender $Receiver
        if (Test-Path -LiteralPath $Path) {
            $value = Get-Content -LiteralPath $Path -Raw -ErrorAction SilentlyContinue
            if ($value -match '^\d+$') { return [long]$value }
        }
        Start-Sleep -Milliseconds 20
    } while ($timer.Elapsed.TotalSeconds -lt 12)
    throw "Timeout waiting for $Path"
}

function Close-VideoProcess($Child, [switch]$WaitOnly) {
    $p = $Child.process
    $p.Refresh()
    if ((!$WaitOnly -and !$p.CloseMainWindow()) -or !$p.WaitForExit(5000)) {
        throw "Could not close $($p.StartInfo.FileName) cleanly"
    }
    if ($p.ExitCode) { throw "$($p.StartInfo.FileName) exited $($p.ExitCode): $($Child.errors.Result)" }
    $Child.exit_code = $p.ExitCode
    $p.Dispose()
    $Child.process = $null
}

function Invoke-VideoRun([int]$Height, [int]$Duration, [int]$Restarts) {
    $dir = (New-Item -ItemType Directory -Path "$runDir/$($Height)p").FullName
    $name = [guid]::NewGuid().ToString('N')
    $sender = $receiver = $null
    $timing = [ordered]@{ seconds = $Duration; frozen = 0; first_ms = @(); pids = @() }
    Write-Host "Running $($Height)p30 for $Duration seconds with $Restarts Viewer restarts"
    try {
        $sender = New-VideoProcess $hostExe @('--local-video', $name, $Height, $dir, $Seed)
        for ($i = 0; $i -le $Restarts; ++$i) {
            $startup = [Diagnostics.Stopwatch]::StartNew()
            $receiver = New-VideoProcess $viewerExe @('--local-video', $name, $dir, $i)
            $content = Wait-VideoSignal "$dir/viewer-$i.ready" $sender $receiver
            $timing.first_ms += $startup.ElapsedMilliseconds
            $timing.pids += $receiver.process.Id
            if (!$i) {
                $active = [Diagnostics.Stopwatch]::StartNew()
                while ($active.Elapsed.TotalSeconds -lt $Duration) {
                    Assert-VideoRunning $sender $receiver
                    Start-Sleep -Milliseconds 100
                }
                $timing.elapsed_ms = $active.ElapsedMilliseconds
                if ($Restarts) {
                    New-Item -ItemType File -Path "$dir/freeze" | Out-Null
                    $timing.frozen = Wait-VideoSignal "$dir/frozen.txt" $sender $receiver
                }
            } else {
                if ($content -ne $timing.frozen) { throw "Restart $i recovered wrong content $content" }
                Write-Host "Restart $i recovered frame $content in $($timing.first_ms[$i]) ms"
                Start-Sleep -Milliseconds 150
            }
            if ($i -lt $Restarts) { Close-VideoProcess $receiver }
        }
        if ($Restarts) {
            New-Item -ItemType File -Path "$dir/resume" | Out-Null
            Start-Sleep -Seconds 1
            Assert-VideoRunning $sender $receiver
        }
        if ($Restarts) {
            Close-VideoProcess $receiver
            Close-VideoProcess $sender
        } else {
            Close-VideoProcess $sender
            Close-VideoProcess $receiver -WaitOnly
        }
        $timing | ConvertTo-Json | Set-Content -LiteralPath "$dir/run.json" -Encoding utf8
    } finally {
        foreach ($child in $receiver, $sender) {
            if ($child -and $child.process) {
                if (!$child.process.HasExited) { $child.process.Kill(); $child.process.WaitForExit(5000) | Out-Null }
                $child.process.Dispose()
            }
        }
    }
}

function Get-VideoPercentiles([Collections.Generic.List[long]]$Samples) {
    $Samples.Sort()
    $stats = [ordered]@{}
    foreach ($rank in 50, 95, 99) {
        $stats["p$rank"] = $Samples[[Math]::Ceiling($Samples.Count * $rank / 100) - 1] / 1000
    }
    return $stats
}

function Test-VideoRun([int]$Height, [int]$Restarts) {
    $dir = "$runDir/$($Height)p"
    $run = Get-Content -LiteralPath "$dir/run.json" -Raw | ConvertFrom-Json
    $tx = Get-Content -LiteralPath "$dir/host.json" -Raw | ConvertFrom-Json
    $sent = @(Import-Csv -LiteralPath "$dir/host.csv")
    $shown = @(Import-Csv -LiteralPath "$dir/viewer.csv")
    if ($tx.connections -ne $Restarts + 1 -or $tx.sent -ne $sent.Count -or
        !$tx.encoder.h264 -or $tx.encoder.input_format -ne 'NV12' -or !$tx.markers -or
        $tx.cpu_frame_readbacks -ne 0 -or $tx.cpu_frame_bytes -ne 0 -or !$shown.Count -or
        $run.elapsed_ms -lt $run.seconds * 1000 -or $run.elapsed_ms -gt $run.seconds * 1000 + 2000) {
        throw "Failed Host or duration checks at $($Height)p"
    }

    $byFrame = @{}
    $lastFrame = $lastMedia = 0
    foreach ($s in $sent) {
        if ([long]$s.frame -le $lastFrame -or [long]$s.media_us -le $lastMedia -or
            [int]$s.height -ne $Height -or [int]$s.width -ne $Height * 16 / 9 -or
            [int]$s.bytes -gt 4MB -or [int]$s.bytes -le 0 -or
            [long]$s.source_us -le 0 -or [long]$s.source_us -gt [long]$s.capture_us -or
            [long]$s.capture_us -gt [long]$s.media_us -or [long]$s.media_us -gt [long]$s.submit_us -or
            [long]$s.submit_us -gt [long]$s.encoded_us -or [long]$s.encoded_us -gt [long]$s.write_us) {
            throw "Invalid Host row at frame $($s.frame)"
        }
        $byFrame[$s.frame] = $s
        $lastFrame, $lastMedia = [long]$s.frame, [long]$s.media_us
    }

    $sessions = @{}
    $decoded = $replaced = $pending = 0
    for ($i = 0; $i -le $Restarts; ++$i) {
        $rx = Get-Content -LiteralPath "$dir/viewer-$i.json" -Raw | ConvertFrom-Json
        if ($rx.pid -ne $run.pids[$i] -or $sessions.ContainsKey($rx.session) -or !$rx.requests -or
            $rx.decoder -ne 'd3d11va' -or $rx.format -ne 'AV_PIX_FMT_D3D11' -or
            $rx.cpu_frame_readbacks -ne 0 -or $rx.cpu_frame_bytes -ne 0 -or
            !$rx.presented -or $rx.decoded -ne $rx.presented + $rx.replaced + $rx.pending -or
            $rx.markers -ne $rx.presented -or
            $rx.marker_bytes -ne 288 * 8 * 4 * $rx.markers) {
            throw "Failed hardware decode or readback checks on Viewer $i"
        }
        $sessions[$rx.session] = @{ index = $i; count = 0; expected = $rx.presented }
        $decoded += $rx.decoded
        $replaced += $rx.replaced
        $pending += $rx.pending
    }

    $samples = [ordered]@{}
    foreach ($stage in 'source_to_present','capture_to_present','encode','receive_to_decode','present_call') {
        $samples[$stage] = [Collections.Generic.List[long]]::new()
    }
    $lastFrame = $lastContent = $lastPresent = $replays = 0
    $maxGap = $longGaps = 0
    $requestMs = @()
    $frozen = $null
    foreach ($v in $shown) {
        $s = $byFrame[$v.frame]
        $session = $sessions[[long]$v.session]
        if (!$s -or !$session -or [long]$v.frame -le $lastFrame -or [long]$v.present_us -le $lastPresent -or
            [int]$v.viewer -ne $session.index -or [int]$v.pid -ne $run.pids[$session.index] -or
            [int]$v.slice -lt 0 -or [int]$v.slice -ge [int]$v.array_size -or
            $v.pixel_frame -ne $v.content -or $v.pixel_epoch -ne $v.epoch) {
            throw "Invalid Viewer row at frame $($v.frame)"
        }
        foreach ($key in 'session','content','epoch','idr','replay','width','height','source_us','capture_us','media_us') {
            if ($v.$key -ne $s.$key) { throw "Mismatched $key at frame $($v.frame)" }
        }
        # A read can finish before the sender observes write completion.
        if ([long]$s.encoded_us -gt [long]$v.received_us -or [long]$v.received_us -gt [long]$v.decoded_us -or
            [long]$v.decoded_us -gt [long]$v.converted_us -or [long]$v.converted_us -gt [long]$v.present_us -or
            [long]$v.present_us -gt [long]$v.returned_us -or
            [long]$v.age_us -ne [long]$v.present_us - [long]$v.source_us) {
            throw "Invalid QPC ordering at frame $($v.frame)"
        }
        if (!$session.count) {
            if ($v.idr -ne '1' -or [int]$v.replay -ne [int]($session.index -gt 0) -or
                [long]$v.request_us -le 0 -or [long]$v.request_us -gt [long]$v.media_us) {
                throw "Expected a fresh IDR on Viewer $($v.viewer)"
            }
            $requestMs += ([long]$v.present_us - [long]$v.request_us) / 1000
        } elseif (!$session.index) {
            $gap = [long]$v.present_us - $lastPresent
            if ($gap -gt $maxGap) { $maxGap = $gap }
            if ($gap -gt 100000) { ++$longGaps }
        }
        ++$session.count
        $lastFrame, $lastPresent = [long]$v.frame, [long]$v.present_us
        if ($v.replay -eq '1') {
            if (!$frozen -or $session.count -ne 1 -or $v.content -ne $frozen.content -or
                $v.source_us -ne $frozen.source_us -or $v.capture_us -ne $frozen.capture_us) {
                throw "Replayed frame $($v.frame) lost the original source or capture timestamp"
            }
            ++$replays
            continue
        }
        if ([long]$v.content -le $lastContent) { throw "Repeated motion frame $($v.content)" }
        $lastContent = [long]$v.content
        if ($lastContent -eq $run.frozen) { $frozen = $v }
        $samples.source_to_present.Add([long]$v.age_us)
        $samples.capture_to_present.Add([long]$v.present_us - [long]$v.capture_us)
        $samples.encode.Add([long]$s.encoded_us - [long]$s.submit_us)
        $samples.receive_to_decode.Add([long]$v.decoded_us - [long]$v.received_us)
        $samples.present_call.Add([long]$v.returned_us - [long]$v.present_us)
    }
    foreach ($session in $sessions.Values) {
        if ($session.count -ne $session.expected) { throw 'Viewer CSV count mismatch' }
    }
    # Count continuous motion before the deliberate freeze, including any drops.
    $initial = $sessions[[long]$shown[0].session].count
    $span = ([long]$shown[$initial - 1].present_us - [long]$shown[0].present_us) / 1e6
    if ($span -le 0) { throw 'No continuous motion' }
    $distinct = $shown.Count - $replays
    $fps = ($initial - 1) / $span
    if ($replays -ne $Restarts -or $lastContent -le $run.frozen -or $span -lt 0.9 * $run.seconds -or
        $fps -lt 24 -or $decoded -gt $tx.sent -or (!$Restarts -and $pending)) {
        throw "Incomplete video run: $distinct distinct frames over $span seconds, $replays replays"
    }
    $metrics = [ordered]@{
        motion_seconds = $span; motion_frames = $initial; fps = [Math]::Round($fps, 3)
        max_motion_gap_ms = $maxGap / 1000; gaps_over_100ms = $longGaps
        sent = $tx.sent; decoded = $decoded; pending_at_exit = $pending
        presented = $shown.Count; distinct = $distinct; replaced = $replaced; replays = $replays
        first_ms = $run.first_ms; request_to_present_ms = $requestMs
        cpu_frame_readbacks = $tx.cpu_frame_readbacks
    }
    foreach ($key in $samples.Keys) { $metrics[$key + '_ms'] = Get-VideoPercentiles $samples[$key] }
    $metrics | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath "$dir/metrics.json" -Encoding utf8
    Write-Host "$($Height)p passed: $distinct distinct frames, $($metrics.fps) fps, p95 $($metrics.source_to_present_ms.p95) ms"
}

function Invoke-LocalVideo {
    Invoke-VideoRun 720 $Seconds 3
    Invoke-VideoRun 1080 ([Math]::Min(15, [int]($Seconds / 3))) 0
    Test-VideoRun 720 3
    Test-VideoRun 1080 0
}
