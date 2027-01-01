# Faults are scoped to the children of this run. Never reset a driver, inject
# global input, or kill by name. End every trial before checking the event log.
function Wait-RecoveryMark($Sender, $Receiver, [string]$Path, [string]$Pattern) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    while (!(Select-String -LiteralPath $Path -Pattern $Pattern -Quiet)) {
        Assert-VideoRunning $Sender $Receiver
        if ($timer.Elapsed.TotalSeconds -gt 9) { throw "Missing $Pattern in $Path" }
        Start-Sleep -Milliseconds 25
    }
}

function Test-ModelTimeout([string]$Dir, $Tx, $Rx) {
    $trace = @(Import-Csv "$Dir/host-startup.csv")
    $start = [long]($trace | Where-Object event -eq ai_load_start).time_us
    $failed = $trace | Where-Object event -eq ai_failed
    $end = [long]$failed.time_us
    $present = [long](Import-Csv "$Dir/viewer-startup.csv" | Where-Object event -eq present_return).time_us
    $frames = @(Import-Csv "$Dir/viewer.csv")
    $decisions = @(Import-Csv "$Dir/ai.csv")
    $maps = [IO.File]::ReadAllBytes("$Dir/ai.qp")
    if ($maps.Length -ne $decisions.Count * 8160 -or [Convert]::ToHexString($maps) -match '[^0]') {
        throw 'Expected one all-zero QP map per frame while the model is unavailable'
    }
    $before = @($frames | Where-Object { [long]$_.present_us -lt $end } | Select-Object -ExpandProperty pixel_frame -Unique)
    $after = @($frames | Where-Object { [long]$_.present_us -ge $end } | Select-Object -ExpandProperty pixel_frame -Unique)
    if (!$start -or $end - $start -lt 5000000 -or $failed.detail -ne 'load_timeout' -or
        $Tx.ai_failure -ne 'load_timeout' -or $Tx.ai_pending_at_close -or !$present -or $present -ge $end -or
        $before.Count -lt 10 -or $after.Count -lt 10 -or $Rx.presented -ne $frames.Count -or
        $decisions.Count -ne @(Import-Csv "$Dir/encoded.csv").Count -or $decisions[-1].reason -ne 'load_timeout' -or
        ($trace | Where-Object event -in 'ai_loaded','roi_nonempty') -or
        ($decisions | Where-Object { $_.reason -notin 'loading','load_timeout' -or $_.blocks -ne '0' -or
                                     $_.pending -ne '0' -or $_.start -ne '0' })) {
        throw 'No ordinary video during or after the isolated loader timeout'
    }
    [ordered]@{
        present_after_load_start_ms = ($present - $start) / 1000
        timeout_ms = ($end - $start) / 1000
        visible_before = $before.Count; visible_after = $after.Count
    }
}

function Test-RecoveryExit([string]$Dir, [string]$Scenario, $Children) {
    $summary = [ordered]@{}
    $negotiating = $Scenario -in 'pre_offer','negotiation_host','negotiation_viewer'
    $fatal = $negotiating -or $Scenario -in 'canvas_repeat','device_removed','signaling_timeout','viewer_init'
    foreach ($role in $Children.Keys) {
        $report = Get-Content "$Dir/$role.json" -Raw | ConvertFrom-Json
        if ($Scenario -eq 'viewer_init') {
            Assert-GpuDrained $report
        } else {
            Assert-InputClosed $report @(Import-Csv "$Dir/$role-input.csv")
        }
        if ($Children[$role].process.ExitCode -ne [int]$fatal) { throw "Unexpected $role exit in $Scenario" }
        if ($fatal) {
            if ($report.state -ne 'failed' -or
                ($report.reason -ne 'local_close' -and ($role -eq 'host' -or $Scenario -ne 'device_removed') -and
                 !(Get-Item "$Dir/$role-closed.png").Length)) {
                throw "No $role terminal evidence in $Scenario"
            }
        } else {
            $report = Read-RtcReport $Dir $role disconnected -GpuFps 30
            $expected = if ($role -eq 'host') { 'peer_close' } else { 'local_close' }
            if ($report.reason -ne $expected) { throw "Unexpected $role close in $Scenario" }
        }
        $summary[$role] = $report.exit_kind
        if ($role -eq 'host') { $tx = $report } else { $rx = $report }
    }
    if ($Scenario -eq 'viewer_init') {
        $events = @(Import-Csv "$Dir/viewer-startup.csv" | ForEach-Object event)
        if ($rx.reason -ne 'viewer_initialization' -or $rx.verified_ms -or $rx.frames -or
            $events -notcontains 'test_viewer_init' -or $events -notcontains 'viewer_init_failed' -or
            $events -contains 'pipe_connected') { throw 'Missing pre-session Viewer diagnosis' }
        return $summary
    }
    if ($negotiating) {
        $local = if ($Scenario -eq 'negotiation_viewer') { 'viewer' } else { 'host' }
        $expected = if ($Scenario -eq 'pre_offer') { 'unexpected_disconnect' } else { 'peer_close' }
        $mark = if ($Scenario -eq 'pre_offer') { 'test_pre_offer_close' } else { 'test_close_during_negotiation' }
        $remote = if ($local -eq 'host') { 'viewer' } else { 'host' }
        if ($summary[$local] -ne 'local_close' -or $summary[$remote] -ne $expected -or
            $rx.verified_ms -or $tx.verified_ms -or $rx.connected_ms -or $tx.connected_ms -or
            !(Select-String -LiteralPath "$Dir/$local-startup.csv" -Pattern "^$mark," -Quiet)) {
            throw 'Wrong close classification before ICE connection'
        }
        return $summary
    }
    if ($Scenario -eq 'signaling_timeout') {
        if ($rx.reason -ne 'signaling_timeout' -or $rx.exit_kind -ne 'timeout' -or $rx.verified_ms) {
            throw 'Missing signaling timeout'
        }
        return $summary
    }
    $timeline = @(Import-Csv "$Dir/host-startup.csv")
    $events = @($timeline.event)
    if ($Scenario -in 'model_cancel','model_timeout','device_removed') {
        $canvas = $timeline | Where-Object event -eq canvas_device
        $device = $timeline | Where-Object event -eq device_created
        $encoded = $timeline | Where-Object event -eq first_encode
        $loading = $timeline | Where-Object event -eq ai_load_start
        if (!$canvas -or $canvas.detail -eq 'na' -or $canvas.detail -ne $device.detail -or
            !$encoded -or !$loading -or [long]$loading.time_us -lt [long]$encoded.time_us) {
            throw 'Missing isolation between first video and AI initialization'
        }
    }
    $shown = @(Import-Csv "$Dir/viewer-startup.csv" | ForEach-Object event)
    if ($fatal -and $rx.exit_kind -ne 'unexpected_disconnect') { throw 'Missing peer failure' }
    switch ($Scenario) {
        canvas_target {
            if ($events -notcontains 'test_canvas_target' -or $events -notcontains 'canvas_recovered') {
                throw 'Host did not rebuild and redraw the canvas'
            }
        }
        viewer_target {
            if ($shown -notcontains 'test_viewer_target' -or $shown -notcontains 'viewer_recovered') {
                throw 'Viewer did not redraw and present the same frame'
            }
        }
        canvas_repeat {
            if ($events -notcontains 'test_canvas_target' -or $events -notcontains 'test_canvas_repeat' -or
                $events -contains 'canvas_recovered' -or $tx.reason -ne 'render_target_lost' -or $tx.frames) {
                throw 'Repeated target loss did not terminate capture'
            }
        }
        model_cancel {
            if ($events -notcontains 'ai_load_start' -or !$tx.ai_pending_at_close -or $tx.ai_failure -or
                $events -contains 'ai_loaded' -or
                $events -contains 'ai_failed') { throw 'Did not close during a pending load' }
        }
        model_timeout { $summary.fallback = Test-ModelTimeout $Dir $tx $rx }
        device_removed {
            $last = Import-Csv "$Dir/ai.csv" | Select-Object -Last 1
            if ($tx.reason -ne 'device_lost' -or !$tx.ai_pending_at_close -or !$tx.ai_selected_at_close -or
                !$rx.verified_ms -or $last.reason -ne 'applied' -or ![int]$last.blocks -or $last.pending -ne '1' -or
                $events -notcontains 'test_device_removed' -or $events -notcontains 'roi_nonempty' -or
                $events -notcontains 'test_ai_pending' -or $events -contains 'canvas_recovered') {
                throw 'Expected simulated device loss during a real inference job'
            }
        }
    }
    $summary
}

function Invoke-RecoveryTrial([string]$Dir, [string]$Scenario) {
    $options = @('--rtc-gpu', [guid]::NewGuid().ToString('N'), 30, $Dir)
    $children = @{}
    $viewerOnly = $Scenario -in 'signaling_timeout','viewer_init'
    $endEarly = $viewerOnly -or $Scenario -in 'canvas_repeat','pre_offer','negotiation_host','negotiation_viewer'
    try {
        if (!$viewerOnly) {
            $argsHost = $options + '--snapshot'
            if ($Scenario -in 'model_timeout','model_cancel','device_removed') { $argsHost += '--ai', $plan }
            $simulation = if ($Scenario -eq 'model_cancel') { 'model_timeout' } else { $Scenario }
            $children.host = New-VideoProcess $hostExe $argsHost -Recovery $simulation
        }
        # A live Viewer preview would perform a full-frame readback. Only ask
        # it to save an end screen when no live picture can be presented.
        if ($endEarly) { $options += '--snapshot' }
        $children.viewer = New-VideoProcess $viewerExe $options -Recovery $Scenario
        if (!$endEarly) {
            $sender, $receiver = $children.host, $children.viewer
            $timer = [Diagnostics.Stopwatch]::StartNew()
            while (!(Test-Path "$Dir/host.ready") -or !(Test-Path "$Dir/viewer.ready")) {
                Assert-VideoRunning $sender $receiver
                if ($timer.Elapsed.TotalSeconds -gt 25) { throw "No live picture in $Scenario" }
                Start-Sleep -Milliseconds 25
            }
            foreach ($role in 'host','viewer') { $null = Read-RtcReport $Dir $role live -GpuFps 30 }
            if ($Scenario -eq 'device_removed') {
                Wait-RecoveryMark $sender $receiver "$Dir/host-startup.csv" '^roi_nonempty,'
                [CanvasReplay]::Post($sender.process, 0x100, 0x76, 1) # F7 off
                Wait-RecoveryMark $sender $receiver "$Dir/host-commands.csv" ',toggle_ai,'
                [CanvasReplay]::Post($sender.process, 0x100, 0x76, 1) # F7 on, arm a delayed job
            } else {
                if ($Scenario -eq 'model_timeout') {
                    Wait-RecoveryMark $sender $receiver "$Dir/host-startup.csv" '^ai_failed,\d+,load_timeout'
                    Start-Sleep -Milliseconds 600
                    [CanvasReplay]::Post($sender.process, 0x100, 0x78, 1) # Offscreen Host view (F9)
                    Start-Sleep -Milliseconds 300
                    if (!(Get-Item "$Dir/host-interaction.png").Length) { throw 'No fallback snapshot' }
                }
                if (!$receiver.process.CloseMainWindow()) { throw 'Cannot close Viewer' }
            }
        }
        foreach ($child in $children.Values) {
            if (!$child.process.WaitForExit(15000)) { throw "Process timeout during $Scenario" }
        }
        Test-RecoveryExit $Dir $Scenario $children
    } finally {
        Complete-GpuTrial $Dir $children['host'] $children['viewer']
    }
}

function Invoke-Recovery {
    $session = [guid]::NewGuid().ToString('N')
    $summary = [ordered]@{}
    foreach ($caseName in 'viewer_init','canvas_target','viewer_target','canvas_repeat','signaling_timeout',
                          'pre_offer','negotiation_host','negotiation_viewer',
                          'disconnect','reauthorize','model_cancel','model_timeout','device_removed') {
        $path = (New-Item -ItemType Directory -Path "$runDir/$caseName").FullName
        $summary[$caseName] = Invoke-GuardedGpuTrial $path {
            switch ($caseName) {
                disconnect { Invoke-CanvasConnection $session $path -Disconnect }
                reauthorize { Invoke-CanvasConnection $session $path }
                default { Invoke-RecoveryTrial $path $caseName }
            }
        }
        $summary | ConvertTo-Json -Depth 5 | Set-Content "$runDir/recovery.json" -Encoding utf8
        Write-Host "$caseName passed"
    }
    Write-Host "Recovery checks passed. See $runDir/recovery.json"
}
