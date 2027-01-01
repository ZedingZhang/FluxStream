# W16. Run one pair at a time, with W14 device guards and no implicit retries.
function Measure-ReadingStep([string]$Dir, [int]$Repeat, [int]$VbvFrames) {
    $options = @('--rtc-gpu', [guid]::NewGuid().ToString('N'), 60, $Dir)
    $extra = @('--snapshot','--ai', $plan)
    if ($VbvFrames -eq 1) { $extra += '--lab-vbv-one' }
    $sender = $receiver = $null
    try {
        $sender = New-VideoProcess $hostExe ($options + $extra)
        $receiver = New-VideoProcess $viewerExe $options
        $deadline = (Get-GpuTimeUs) + 25000000
        while (!(Test-Path "$Dir/host.ready") -or !(Test-Path "$Dir/viewer.ready")) {
            Assert-VideoRunning $sender $receiver
            if ((Get-GpuTimeUs) -gt $deadline) { throw 'GPU WebRTC negotiation timed out' }
            Start-Sleep -Milliseconds 20
        }
        $null = Read-RtcReport $Dir host live -GpuFps 60
        $null = Read-RtcReport $Dir viewer live -GpuFps 60
        $warm = Get-GpuTimeUs
        # Match W11's 30 s warm-up and 120 s baseline before issuing the two steps.
        Wait-FinalWindow $sender $receiver ($warm + 150000000)
        foreach ($key in 50,51) {
            Send-RateKey $sender $key
            $expected = if ($key -eq 50) { 2000000 } else { 4000000 }
            $deadline = (Get-GpuTimeUs) + 2500000
            while (!(Select-String -LiteralPath "$Dir/host-commands.csv" -Pattern ",budget,$expected$" -Quiet)) {
                Assert-VideoRunning $sender $receiver
                if ((Get-GpuTimeUs) -gt $deadline) { throw 'Step command not applied' }
                Start-Sleep -Milliseconds 20
            }
            # Hold from acknowledgement. Only the first seven complete seconds are scored.
            Wait-FinalWindow $sender $receiver ((Get-GpuTimeUs) + 8000000)
        }
        $end = Get-GpuTimeUs
        Close-VideoProcess $receiver
        Close-VideoProcess $sender -WaitOnly
        $tx = Read-RtcReport $Dir host disconnected -GpuFps 60
        $rx = Read-RtcReport $Dir viewer disconnected -GpuFps 60
        if ($tx.selected_pair.local_port -ne $rx.selected_pair.remote_port -or
            $tx.selected_pair.remote_port -ne $rx.selected_pair.local_port -or
            $tx.reason -ne 'peer_close' -or $rx.reason -ne 'local_close') { throw 'Invalid step session' }
        [ordered]@{
            fps = 60; ai = 'apply'; vbv_frames = $VbvFrames; repeat = $Repeat; warm_us = $warm; end_us = $end
        } | ConvertTo-Json | Set-Content -LiteralPath "$Dir/run.json" -Encoding utf8
    } finally {
        Complete-GpuTrial $Dir $sender $receiver
    }
}

function Invoke-ReadingAnalysis([string]$Action) {
    $script:readingStage = $Action
    & $qualityPython -B -X utf8 -u -m ml.reading_replay $runDir $Action 2>&1 |
        Tee-Object -FilePath "$runDir/$Action.log" -Append
    if ($LASTEXITCODE) { throw "Reading replay $Action failed. Inspect $runDir" }
}

function Invoke-ReadingDocument([string]$Trial, [string]$Mode, [int]$Budget) {
    $script:readingStage = $Trial
    $dir = (New-Item -ItemType Directory -Path "$runDir/$Trial").FullName
    Write-Host "$(Get-Date -AsUTC -Format T) UTC  1080p30  $Trial  cap $Budget bps"
    Invoke-GuardedGpuTrial $dir { Start-ReplayTrial $dir $Mode $Budget -Reading }
}

function Invoke-ReadingPairs {
    foreach ($series in 'fixed','matched') {
        if ($series -eq 'matched') {
            do {
                Invoke-ReadingAnalysis calibrate
                $decision = Get-Content -Raw -LiteralPath "$runDir/decision.json" | ConvertFrom-Json
                if ($decision.locked) { break }
                Invoke-ReadingDocument $decision.trial $decision.mode $decision.budget_bps
            } while ($true)
        }
        foreach ($repeat in 1..3) {
            $modes = if ($repeat -eq 2) { 'apply','off' } else { 'off','apply' }
            foreach ($mode in $modes) {
                $cap = if ($series -eq 'fixed') { 2000000 } else { $decision.budgets.$mode }
                Invoke-ReadingDocument "$series/$mode-$repeat" $mode $cap
            }
        }
    }
}

function Invoke-ReadingSteps {
    foreach ($repeat in 1..3) {
        $buffers = if ($repeat -eq 2) { 1,2 } else { 2,1 }
        foreach ($vbv in $buffers) {
            $script:readingStage = "steps/vbv$vbv-$repeat"
            $dir = (New-Item -ItemType Directory -Path "$runDir/$script:readingStage").FullName
            Write-Host "$(Get-Date -AsUTC -Format T) UTC  WGC 1080p60  VBV $vbv  repeat $repeat"
            Invoke-GuardedGpuTrial $dir { Measure-ReadingStep $dir $repeat $vbv }
        }
    }
    Invoke-ReadingAnalysis steps
}

function Invoke-ReadingReplay {
    try {
        Invoke-ReadingAnalysis prepare
        Invoke-ReadingSteps
        $script:readingStage = 'documents'
        # Disallow edits until the last pair exits.
        $tape = [IO.File]::OpenRead("$runDir/quality/streams/source.nv12")
        try { Invoke-ReadingPairs } finally { $tape.Dispose() }
        Invoke-ReadingAnalysis report
        Write-Host "Reading experiment completed. See $runDir/report.md"
    } catch {
        [ordered]@{
            stage = $script:readingStage; reason = $_.Exception.Message; utc = [datetime]::UtcNow.ToString('o')
        } | ConvertTo-Json | Set-Content -LiteralPath "$runDir/failure.json" -Encoding utf8
        throw
    }
}
