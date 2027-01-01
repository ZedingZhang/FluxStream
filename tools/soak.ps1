# Dot-sourced by lab.ps1. No video, desktop pixels or signaling are recorded.
function Wait-SoakUntil($Sender, $Receiver, [long]$Deadline) {
    while (($remaining = $Deadline - (Get-GpuTimeUs)) -gt 0) {
        Assert-VideoRunning $Sender $Receiver
        Start-Sleep -Milliseconds ([Math]::Min(100, [Math]::Ceiling($remaining / 1000.0)))
    }
}

function Measure-SoakResources($Sender, $Receiver, [string]$Directory, [int]$Duration) {
    $smi = [Diagnostics.Process]::new()
    $smi.StartInfo.FileName = 'nvidia-smi.exe'
    $smi.StartInfo.Arguments = '--query-gpu=memory.used,temperature.gpu,utilization.gpu,utilization.encoder,utilization.decoder --format=csv,noheader,nounits -lms 250 -i 0'
    $smi.StartInfo.RedirectStandardOutput = $true
    $smi.StartInfo.UseShellExecute = $false
    $smi.StartInfo.CreateNoWindow = $true
    $output = $null
    $started = $false
    try {
        $started = $smi.Start()
        if (!$started) { throw 'Cannot start GPU sampler' }
        $output = [IO.StreamWriter]::new("$Directory/resources.csv", $false, [Text.UTF8Encoding]::new($false))
        $output.AutoFlush = $true
        $output.WriteLine('second,time_us,host_private_bytes,viewer_private_bytes,host_handles,viewer_handles,gpu_mib,temperature_c,gpu_percent,encoder_percent,decoder_percent')
        $read = $smi.StandardOutput.ReadLineAsync()
        if (!$read.Wait(5000)) { throw 'GPU sampler did not start' }
        $start = Get-GpuTimeUs
        for ($i = 0; $i -lt $Duration; ++$i) {
            # Use absolute deadlines. Drain to the most recent whole-card sample.
            Wait-SoakUntil $Sender $Receiver ($start + 1000000L * $i + 250000)
            $row = $null
            while ($read.IsCompleted) {
                $row = $read.Result
                if (!$row -or $smi.HasExited) { throw "GPU sampler stopped at second $i" }
                $read = $smi.StandardOutput.ReadLineAsync()
            }
            if ($row -notmatch '^\s*\d+(,\s*\d+){4}\s*$') { throw "Missing GPU counters at second $i" }
            $now = Get-GpuTimeUs
            $tx, $rx = $Sender.process, $Receiver.process
            $tx.Refresh()
            $rx.Refresh()
            $values = @($i, $now, $tx.PrivateMemorySize64, $rx.PrivateMemorySize64,
                        $tx.HandleCount, $rx.HandleCount, ($row -replace '\s',''))
            $output.WriteLine(($values -join ','))
            if ($i % 60 -eq 0) {
                Write-Host "Soak $i / $Duration s, private bytes $($values[2]) + $($values[3]), GPU $row"
            }
        }
        Wait-SoakUntil $Sender $Receiver ($start + $Duration * 1000000L)
        return $start
    } finally {
        if ($output) { $output.Dispose() }
        if ($started -and !$smi.HasExited) { $smi.Kill(); $null = $smi.WaitForExit(5000) }
        $smi.Dispose()
    }
}

function Invoke-SoakSession([string]$Name, [string]$Label, [int]$Duration) {
    $dir = (New-Item -ItemType Directory -Path "$runDir/$Label").FullName
    $opts = @('--rtc-gpu', $Name, 60, $dir)
    $sender = $receiver = $null
    $restart = $Label -eq 'reconnect'
    try {
        if ($restart) { $receiver = New-VideoProcess $viewerExe $opts }
        $sender = New-VideoProcess $hostExe ($opts + @('--ai', $plan))
        if (!$restart) { $receiver = New-VideoProcess $viewerExe $opts }
        $deadline = (Get-GpuTimeUs) + 25000000
        while (!(Test-Path "$dir/host.ready") -or !(Test-Path "$dir/viewer.ready")) {
            Assert-VideoRunning $sender $receiver
            if ((Get-GpuTimeUs) -gt $deadline) { throw "$Label negotiation timed out" }
            Start-Sleep -Milliseconds 20
        }
        $null = Read-RtcReport $dir host live -GpuFps 60
        $null = Read-RtcReport $dir viewer live -GpuFps 60
        $warm = Get-GpuTimeUs
        if (!$restart) {
            Write-Host "GPU loopback verified, warming up $($manifest.warmup_seconds) seconds"
            Wait-SoakUntil $sender $receiver ($warm + $manifest.warmup_seconds * 1000000L)
            $start = Measure-SoakResources $sender $receiver $dir $Duration
            Close-VideoProcess $receiver
            Close-VideoProcess $sender -WaitOnly
            $local, $peer = 'viewer', 'host'
        } else {
            $start = $warm
            Wait-SoakUntil $sender $receiver ($start + $Duration * 1000000L)
            Close-VideoProcess $sender
            Close-VideoProcess $receiver -WaitOnly
            $local, $peer = 'host', 'viewer'
        }
        $a = Read-RtcReport $dir $local disconnected -GpuFps 60
        $b = Read-RtcReport $dir $peer disconnected -GpuFps 60
        if ($a.reason -ne 'local_close' -or $b.reason -notin 'peer_close','signaling_closed','peer_disconnected' -or
            $a.selected_pair.local_port -ne $b.selected_pair.remote_port -or
            $a.selected_pair.remote_port -ne $b.selected_pair.local_port) { throw "$Label close or selected pair mismatch" }
        [ordered]@{
            mode = 'rtc'; ai = 'apply'; fps = 60; seconds = $Duration
            warm_us = $warm; start_us = $start; end_us = $start + $Duration * 1000000L
            closed = $local; peer_reason = $b.reason
        } | ConvertTo-Json | Set-Content -LiteralPath "$dir/run.json" -Encoding utf8
        Write-Host "$Label completed, closed $local and observed $($b.reason)"
    } finally {
        foreach ($child in $receiver, $sender) {
            if ($child -and $child.process) {
                # Let the other end flush its own failure report before forced cleanup.
                $p = $child.process
                if (!$p.HasExited -and !$p.WaitForExit(3000)) {
                    $p.Kill()
                    $null = $p.WaitForExit(5000)
                }
                if ($p.HasExited -and $child.errors.Result) { Write-Warning $child.errors.Result }
                $p.Dispose()
            }
        }
    }
}

function Invoke-Soak([string]$Python) {
    & $python -B -X utf8 -c 'import sys; sys.exit(sys.version_info < (3, 10))'
    if ($LASTEXITCODE) { throw 'Set FLUXSTREAM_PYTHON to a Python 3.10+ executable.' }
    $session = [guid]::NewGuid().ToString('N')
    Invoke-SoakSession $session live $manifest.seconds
    # A clean reconnect must work even if the same local pipe name is reused.
    Invoke-SoakSession $session reconnect $manifest.live.reconnect_seconds
    & $python -B -X utf8 -m ml.soak $runDir
    if ($LASTEXITCODE) { throw "Soak verification failed. Inspect $runDir" }
    Write-Host "Completed $Minutes minute(s). See $runDir/report.html"
}
