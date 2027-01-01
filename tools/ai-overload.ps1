# Dot-sourced by lab.ps1. All keyboard messages target this run's Host.
function Test-AiTimeline([string]$Dir, [string]$Mode, $Tx, $Rx) {
    $reason = if ($Mode -eq 'corrupt') { 'load' } else { $Mode }
    $rows = @(Import-Csv "$Dir/ai.csv")
    $encoded = @(Import-Csv "$Dir/encoded.csv")
    $shown = @(Import-Csv "$Dir/viewer.csv")
    $caps = Get-Content -Raw "$Dir/nvenc.json" | ConvertFrom-Json
    if ($rows.Count -lt 15 -or $rows.Count -ne $encoded.Count -or $shown.Count -lt 10 -or
        $Tx.selected_pair.local_port -ne $Rx.selected_pair.remote_port -or
        $Tx.selected_pair.remote_port -ne $Rx.selected_pair.local_port -or
        $Rx.reason -ne 'local_close' -or $Tx.reason -ne 'peer_close') {
        throw "Missing two-process GPU evidence for $Mode"
    }
    $maps = [IO.File]::ReadAllBytes("$Dir/ai.qp")
    if (!$caps.qp_map -or $maps.Length -ne (8160 * $rows.Count)) { throw 'Wrong H.264 QP map count' }
    $pending = $ready = $readyMap = $null
    $lastStart = $accepted = $stalls = $late = $age = $lastFrame = 0
    $index = @{}
    $reasons = [ordered]@{}
    $times = @()
    $duringStalls = @()
    for ($i = 0; $i -lt $rows.Count; ++$i) {
        $r = $rows[$i]
        $e = $encoded[$i]
        foreach ($field in $r.psobject.Properties) {
            if ($field.Name -in 'phase','reason') { continue }
            if ($field.Value -notmatch '^\d+$') { throw "Invalid AI field $($field.Name)" }
            $field.Value = [long]$field.Value
        }
        if ($r.frame -le $lastFrame -or $r.frame -ne $e.frame -or $r.capture_us -ne $e.capture_us -or
            $r.decision_us -lt $r.capture_us -or $r.decision_us -gt $e.submit_us -or
            $r.blocks -gt 1200 -or !$r.reason) { throw "Invalid AI timeline at $i" }
        if ($Mode -eq 'overload') {
            $map = [Convert]::ToHexString($maps, 8160 * $i, 8160)
            if ($map -cnotmatch '^(?:00|FB)+$' -or
                $map.Replace('00', '').Length -ne (2 * $r.blocks)) {
                throw "Unexpected QP values or block count at $i"
            }
        }
        $lastFrame = $r.frame
        $index[$r.frame] = $r
        $reasons[$r.reason] = 1 + [int]$reasons[$r.reason]
        if ($r.completed) {
            if (!$pending -or $r.slot -notin 0,1 -or !$r.total_us -or $r.total_us -lt $r.gpu_us) {
                throw "Invalid CUDA completion at $i"
            }
            if ($pending.phase -eq 'delay') {
                if ($r.total_us -lt 245000 -or $r.accepted) { throw 'Delayed job was reused or accepted' }
                $fresh = @($shown | Where-Object {
                    [long]$_.present_us -ge $pending.decision_us -and
                    [long]$_.present_us -lt ($pending.decision_us + 245000) -and
                    [long]$_.pixel_frame -ge $pending.frame
                } | Select-Object -ExpandProperty pixel_frame -Unique)
                if ($fresh.Count -lt 2) { throw 'Viewer stalled while the CUDA event was pending' }
                $duringStalls += $fresh.Count
                ++$stalls
            } else {
                $times += $r.total_us
            }
            if (!$r.accepted) { ++$late }
            $pending = $null
        } elseif ($r.accepted) { throw 'Consumed a map before completion' }
        if ($r.accepted) {
            ++$accepted
            if ($r.reason -ne 'applied' -or $r.source -ne $lastTicket) { throw "Unmatched map at $i" }
            $ready = $index[$r.source]
            $readyMap = $map
        }
        if ($r.start) {
            if ($pending -or ($r.decision_us - $lastStart) -lt 100000 -or !$r.signature -or
                $r.width -ne 1920 -or $r.height -ne 1080 -or $r.revision % 2) { throw "Illegal AI launch at $i" }
            $lastStart = $r.decision_us
            $lastTicket = $r.frame
            $pending = $r
        }
        if ($r.pending -ne [int][bool]$pending) { throw "Recycled a pending slot at $i" }
        if ($r.reason -eq 'applied') {
            if (!$ready -or $map -cne $readyMap -or $r.source -ne $ready.frame -or $r.source -ge $r.frame -or
                $r.age_us -ne ($r.decision_us - $ready.capture_us) -or $r.age_us -gt 150000 -or
                $r.layout -ne $ready.layout -or $r.revision -ne $ready.revision -or !$r.signature -or
                $r.width -ne $ready.width -or $r.height -ne $ready.height) { throw "Stale map at $i" }
            $age = [Math]::Max([long]$age, $r.age_us)
        } else {
            $ready = $null
            if ($r.source -or $r.blocks -or $r.age_us) { throw "Nonzero fallback map at $i" }
        }
        if (($r.phase -eq 'gpu_busy' -and $r.reason -ne 'gpu_busy') -or
            ($r.phase -eq 'reset' -and $r.reason -ne 'reset') -or
            ($r.phase -eq 'resize' -and ($r.reason -ne 'size' -or $r.width -ne 1280 -or $r.height -ne 720))) {
            throw "Wrong fallback at $i"
        }
    }
    $seen = @{}
    $delayed = $during = $previous = 0
    foreach ($v in $shown) {
        $n = [long]$v.pixel_frame
        if ($n -lt $previous -or !$index.ContainsKey($n) -or [int]$v.pixel_epoch) { throw "Bad Viewer marker $n" }
        if ($seen.ContainsKey($n)) { continue }
        $previous = $n
        $seen[$n] = $true
        if ($index[$n].phase -eq 'delay') { ++$delayed }
        if ($index[$n].reason -eq $reason) { ++$during }
    }
    if ($Mode -eq 'overload') {
        $keys = @(Import-Csv "$Dir/host-commands.csv")
        if (!$caps.qp_map -or $stalls -lt 3 -or $delayed -lt 15 -or $accepted -lt 4 -or
            ($keys.event -join ',') -ne 'start,budget,toggle_ai,toggle_ai' -or
            !($encoded | Where-Object budget_bps -eq '2000000') -or
            !($rows | Where-Object { $_.phase -eq 'recover' -and $_.blocks }) -or
            !($rows | Where-Object { $_.revision -eq 2 -and $_.blocks })) {
            throw 'Expected real QP maps, live frames during stalls, recovery and two local F7 transitions'
        }
        foreach ($reason in 'applied','expired','gpu_busy','size','reset','motion','disabled') {
            if (!$reasons[$reason]) { throw "Untested fallback or state $reason" }
        }
    } else {
        $trace = @(Import-Csv "$Dir/host-startup.csv")
        $loaded = @($trace | Where-Object event -eq ai_plugin_loaded).Count
        $mapped = @($trace | Where-Object event -eq cuda_mapping).Count
        $failed = $trace | Where-Object event -eq ai_failed
        $start = $trace | Where-Object event -eq ai_load_start
        $first = $trace | Where-Object event -eq first_encode
        $expectsPlugin = [int]($Mode -eq 'corrupt')
        if ($Tx.ai_failure -ne $reason -or $during -lt 8 -or $lastStart -or $accepted -or
            $loaded -ne $expectsPlugin -or $mapped -ne $expectsPlugin -or $failed.detail -ne $reason -or
            [long]$first.time_us -gt [long]$start.time_us -or [long]$start.time_us -gt [long]$failed.time_us -or
            ($rows | Where-Object { $_.reason -notin $reason,'loading' }) -or
            [Convert]::ToHexString($maps) -match '[^0]') {
            throw "Expected uninterrupted ordinary video after $Mode"
        }
    }
    $times = @($times | Sort-Object)
    [ordered]@{
        mode = $Mode; frames = $rows.Count; displayed = $seen.Count; viewer_first_ms = $Rx.first_frame_ms
        delayed_frames_displayed = $delayed; delayed_completions = $stalls; accepted = $accepted
        fresh_frames_per_stall = $duringStalls
        discarded = $late; max_age_us = $age; reasons = $reasons
        job_p95_us = if ($times.Count) { $times[[Math]::Ceiling($times.Count * 0.95) - 1] }
        stale_surfaces = $Rx.stale_surfaces
        full_readbacks = $Tx.cpu_frame_readbacks + $Rx.cpu_frame_readbacks
    }
}

function Invoke-AiTrial([string]$Mode) {
    $dir = (New-Item -Type Directory -Path "$runDir/$Mode").FullName
    $model = if ($Mode -eq 'overload') { $plan } else { "$dir/absent.plan" }
    if ($Mode -eq 'load') { 'truncated engine' | Set-Content -LiteralPath $model }
    # Generated locally, large enough to exercise failure inside the plugin.
    if ($Mode -eq 'corrupt') { [IO.File]::WriteAllBytes($model, [byte[]]::new(4096)) }
    $opts = @('--rtc-gpu', [guid]::NewGuid().ToString('N'), '30', $dir)
    $sender = $receiver = $null
    try {
        $sender = New-VideoProcess $hostExe ($opts + @('--ai', $model, '--ai-test'))
        $receiver = New-VideoProcess $viewerExe $opts
        $timer = [Diagnostics.Stopwatch]::StartNew()
        $condition = switch ($Mode) { overload { ',normal,applied,' } corrupt { ',load,' } default { ",$Mode," } }
        while (!(Test-Path "$dir/host.ready") -or !(Test-Path "$dir/viewer.ready") -or
               !(Select-String -LiteralPath "$dir/ai.csv" -SimpleMatch $condition -Quiet)) {
            Assert-VideoRunning $sender $receiver
            if ($timer.Elapsed.TotalSeconds -gt 40) { throw "AI startup timeout in $Mode. Inspect $dir/ai.csv" }
            Start-Sleep -Milliseconds 50
        }
        if ($Mode -eq 'overload') {
            Send-RateKey $sender 50 # 2 Mbps
            Start-Sleep -Milliseconds 6500
            Send-RateKey $sender 118 # F7 off
            Start-Sleep -Milliseconds 600
            Send-RateKey $sender 118 # F7 on
        }
        Start-Sleep -Milliseconds 900
        Assert-VideoRunning $sender $receiver
        Close-VideoProcess $receiver
        Close-VideoProcess $sender -WaitOnly
        $tx = Read-RtcReport $dir host disconnected -GpuFps 30
        $rx = Read-RtcReport $dir viewer disconnected -GpuFps 30
        Test-AiTimeline $dir $Mode $tx $rx
    } finally {
        Complete-GpuTrial $dir $sender $receiver
    }
}

function Invoke-AiOverload {
    $results = @(foreach ($mode in 'missing','load','corrupt','overload') {
        Invoke-GuardedGpuTrial "$runDir/$mode" { Invoke-AiTrial $mode }
    })
    $results | ConvertTo-Json -Depth 6 | Set-Content "$runDir/ai-summary.json" -Encoding utf8
    Write-Host "AI overload passed. See $runDir/ai-summary.json"
}
