# Dot-sourced by lab.ps1. Only the synthetic RTC canvas is captured.
function Wait-FinalWindow($Sender, $Receiver, [long]$Until) {
    while ((Get-GpuTimeUs) -lt $Until) {
        Assert-VideoRunning $Sender $Receiver
        Start-Sleep -Milliseconds 100
    }
}

function Measure-FinalTrial([string]$Dir, [int]$Fps, [string]$Mode, [int]$Repeat, [int]$Order) {
    $options = @('--rtc-gpu', [guid]::NewGuid().ToString('N'), $Fps, $Dir)
    $extra = @()
    if ($Mode -ne 'off') { $extra = @('--ai', $plan) }
    if ($Mode -eq 'observe') { $extra += '--observe' }
    if ($Mode -eq 'slow') { $extra += '--half-rate' }
    $sender = $receiver = $probe = $smi = $null
    try {
        $sender = New-VideoProcess $hostExe ($options + $extra)
        $receiver = New-VideoProcess $viewerExe $options
        $deadline = (Get-GpuTimeUs) + 25000000
        while (!(Test-Path "$Dir/host.ready") -or !(Test-Path "$Dir/viewer.ready")) {
            Assert-VideoRunning $sender $receiver
            if ((Get-GpuTimeUs) -gt $deadline) { throw 'GPU WebRTC negotiation timed out' }
            Start-Sleep -Milliseconds 20
        }
        $null = Read-RtcReport $Dir host live -GpuFps $Fps
        $null = Read-RtcReport $Dir viewer live -GpuFps $Fps
        if ($Fps -eq 30) { Send-RateKey $sender 50 }
        $warm = Get-GpuTimeUs
        Wait-FinalWindow $sender $receiver ($warm + 30000000)
        $probe = Start-EngineProbe $sender $receiver 120
        $smi = [Diagnostics.Process]::new()
        $smi.StartInfo.FileName = 'nvidia-smi.exe'
        $smi.StartInfo.Arguments = '--query-gpu=memory.used,temperature.gpu,utilization.gpu,utilization.encoder,utilization.decoder --format=csv,noheader,nounits -l 1 -i 0'
        $smi.StartInfo.RedirectStandardOutput = $true
        $smi.StartInfo.UseShellExecute = $false
        $smi.StartInfo.CreateNoWindow = $true
        if (!$smi.Start()) { throw 'Cannot sample GPU' }
        $samples = $smi.StandardOutput.ReadToEndAsync()
        $hostCpu = $sender.process.TotalProcessorTime
        $viewerCpu = $receiver.process.TotalProcessorTime
        $start = Get-GpuTimeUs
        $end = $start + 120000000
        Wait-FinalWindow $sender $receiver $end
        $cpu = foreach ($pair in @($sender,$hostCpu), @($receiver,$viewerCpu)) {
            $p = $pair[0].process
            $p.Refresh()
            [ordered]@{ cpu_seconds = ($p.TotalProcessorTime - $pair[1]).TotalSeconds; working_set = $p.WorkingSet64 }
        }
        if ($smi.HasExited) { throw 'nvidia-smi exited during measurement' }
        $smi.Kill()
        $smi.WaitForExit()
        $samples.Result.Trim() | Set-Content -LiteralPath "$Dir/gpu.csv" -Encoding utf8

        # These two steps are outside the fixed 120-second comparison.
        if ($Fps -eq 60 -and $Mode -eq 'apply') {
            foreach ($key in 50,51) {
                Send-RateKey $sender $key
                Wait-FinalWindow $sender $receiver ((Get-GpuTimeUs) + 8000000)
            }
        }
        Close-VideoProcess $receiver
        Close-VideoProcess $sender -WaitOnly
        $status = Stop-EngineProbe $probe $Dir
        $probe = $null
        [ordered]@{
            mode = 'rtc'; ai = $Mode; fps = $Fps; repeat = $Repeat; order = $Order
            seconds = 120; warm_us = $warm; start_us = $start; end_us = $end
            engine_probe = $status; host = $cpu[0]; viewer = $cpu[1]; processors = [Environment]::ProcessorCount
        } | ConvertTo-Json | Set-Content -LiteralPath "$Dir/run.json" -Encoding utf8
    } finally {
        if ($probe) { $null = Stop-EngineProbe $probe $Dir }
        foreach ($child in $receiver, $sender) {
            if ($child -and $child.process) {
                if (!$child.process.HasExited) { $child.process.Kill(); $null = $child.process.WaitForExit(5000) }
                $child.process.Dispose()
            }
        }
        if ($smi) {
            if (!$smi.HasExited) { $smi.Kill() }
            $smi.Dispose()
        }
    }
}

function Invoke-FinalTrial([int]$Fps, [string]$Mode, [int]$Repeat, [int]$Order) {
    $dir = "$runDir/live/$Fps-$Mode-$Repeat"
    foreach ($attempt in 1,2) {
        if (!(Test-Path -LiteralPath "$dir/run.json")) {
            if (Test-Path -LiteralPath $dir) {
                Rename-Item -LiteralPath $dir -NewName "$Fps-$Mode-$Repeat-failed-$([guid]::NewGuid().ToString('N'))"
            }
            $null = New-Item -ItemType Directory -Path $dir
            Write-Host "$(Get-Date -AsUTC -Format T) UTC  1080p$Fps  $Mode  repeat $Repeat"
            try {
                Measure-FinalTrial $dir $Fps $Mode $Repeat $Order
            } catch {
                if ($attempt -eq 2) { throw }
                Write-Warning $_
                continue
            }
        }
        return Test-GpuTrial $dir rtc $Fps @(8000000,2000000,4000000)
    }
}

function Invoke-FinalBenchmark {
    & $qualityPython -X utf8 -B -c 'from ml.benchmark import preflight; preflight()'
    if ($LASTEXITCODE) { throw 'Check the W10 TensorRT and OCR environments before benchmarking.' }
    $replayExe = "$build/quality_replay.exe"
    if (!(Test-Path -LiteralPath $replayExe)) { throw 'Build quality_replay with RTC and TensorRT first.' }
    $modes = @('off','observe','apply')
    $metrics = @{}
    foreach ($repeat in 1..3) {
        foreach ($fps in 30,60) {
            foreach ($i in 0..2) {
                $mode = $modes[($i + $repeat - 1) % 3]
                $metrics["$fps-$mode-$repeat"] = Invoke-FinalTrial $fps $mode $repeat ($i + 1)
            }
        }
    }
    foreach ($fps in 30,60) {
        foreach ($metric in 'source_to_present_ms','capture_to_present_ms') {
            $deltas = foreach ($r in 1..3) {
                $metrics["$fps-apply-$r"].$metric.p95 - $metrics["$fps-off-$r"].$metric.p95
            }
            # Keep the median as the headline. Investigate even one bad pair.
            if (($deltas | Measure-Object -Maximum).Maximum -gt 3) {
                foreach ($r in 1..3) { $null = Invoke-FinalTrial $fps slow $r 4 }
                break
            }
        }
    }
    & $qualityPython -X utf8 -B -u -m ml.benchmark $runDir prepare
    if ($LASTEXITCODE) { throw "Benchmark preparation failed. Inspect $runDir" }
    . "$PSScriptRoot/quality-replay.ps1"
    Invoke-QualityReplay
    & $qualityPython -X utf8 -B -u -m ml.benchmark $runDir score
    if ($LASTEXITCODE) { throw "Benchmark scoring failed. Inspect $runDir" }
    Write-Host "Final benchmark completed. See $runDir/report.html"
}
