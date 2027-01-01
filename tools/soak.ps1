# Dot-sourced by lab.ps1. No video, desktop pixels or signaling are recorded.
# Consume stdout continuously, including during the gaps between process
# samples. Use receipt QPC, never the time a queued row is later inspected.
Add-Type -TypeDefinition @'
using System.Diagnostics;
using System.IO;
using System.Threading.Tasks;

public sealed class FluxGpuSampler {
    public sealed class Sample {
        public readonly long TimeUs;
        public readonly string Row;
        public Sample(string row) {
            TimeUs = (long)(Stopwatch.GetTimestamp() * (1e6 / Stopwatch.Frequency));
            Row = row;
        }
    }
    public volatile Sample Latest;
    public async Task ReadAsync(StreamReader input) {
        string row;
        while ((row = await input.ReadLineAsync().ConfigureAwait(false)) != null)
            Latest = new Sample(row);
    }
}
'@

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
    $pump = $null
    try {
        $started = $smi.Start()
        if (!$started) { throw 'Cannot start GPU sampler' }
        $output = [IO.StreamWriter]::new("$Directory/resources.csv", $false, [Text.UTF8Encoding]::new($false))
        $output.AutoFlush = $true
        $output.WriteLine('second,time_us,gpu_time_us,host_private_bytes,viewer_private_bytes,host_handles,viewer_handles,gpu_mib,temperature_c,gpu_percent,encoder_percent,decoder_percent')
        $sampler = [FluxGpuSampler]::new()
        $pump = $sampler.ReadAsync($smi.StandardOutput)
        $deadline = (Get-GpuTimeUs) + 5000000L
        while (!$sampler.Latest) {
            Assert-VideoRunning $Sender $Receiver
            if ($pump.IsCompleted -or (Get-GpuTimeUs) -ge $deadline) { throw 'GPU sampler did not start' }
            Start-Sleep -Milliseconds 10
        }
        $start = Get-GpuTimeUs
        for ($i = 0; $i -lt $Duration; ++$i) {
            $second = $start + 1000000L * $i
            $end = $second + 1000000L
            Wait-SoakUntil $Sender $Receiver ($second + 250000)
            do {
                Assert-VideoRunning $Sender $Receiver
                if ($pump.IsCompleted -or $smi.HasExited) { throw "GPU sampler stopped at second $i" }
                $sample = $sampler.Latest
                if ($sample.TimeUs -ge $second) { break }
                if ((Get-GpuTimeUs) -ge $end) { throw "No new GPU sample at second $i" }
                Start-Sleep -Milliseconds 10
            } while ($true)
            $row = $sample.Row
            if ($row -notmatch '^\s*\d+(,\s*\d+){4}\s*$') { throw "Missing GPU counters at second $i" }
            $now = Get-GpuTimeUs
            if ($now -ge $end) { throw "Resource measurement missed second $i" }
            $tx, $rx = $Sender.process, $Receiver.process
            $tx.Refresh()
            $rx.Refresh()
            $values = @($i, $now, $sample.TimeUs, $tx.PrivateMemorySize64, $rx.PrivateMemorySize64,
                        $tx.HandleCount, $rx.HandleCount, ($row -replace '\s',''))
            $output.WriteLine(($values -join ','))
            if ($i % 60 -eq 0) {
                Write-Host "Soak $i / $Duration s, private bytes $($values[3]) + $($values[4]), GPU $row"
            }
        }
        Wait-SoakUntil $Sender $Receiver ($start + $Duration * 1000000L)
        return $start
    } finally {
        try {
            if ($output) { $output.Dispose() }
        } finally {
            try {
                if ($started -and !$smi.HasExited) {
                    $smi.Kill()
                    if (!$smi.WaitForExit(5000)) { throw 'Cannot stop the GPU sampler' }
                }
                if ($pump -and !$pump.Wait(5000)) { throw 'GPU sampler pipe did not close' }
            } finally { $smi.Dispose() }
        }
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
        if ($a.reason -ne 'local_close' -or $b.reason -ne 'peer_close' -or
            $a.selected_pair.local_port -ne $b.selected_pair.remote_port -or
            $a.selected_pair.remote_port -ne $b.selected_pair.local_port) { throw "$Label close or selected pair mismatch" }
        foreach ($role in 'host','viewer') {
            $trace = @(Import-Csv -LiteralPath "$dir/$role-input.csv")
            if ($trace.Count -ne 1 -or $trace[0].event -ne 'close' -or $trace[0].epoch -ne '0') {
                throw "Expected read-only $role throughout $Label"
            }
        }
        [ordered]@{
            mode = 'rtc'; ai = 'apply'; fps = 60; seconds = $Duration
            warm_us = $warm; start_us = $start; end_us = $start + $Duration * 1000000L
            closed = $local; peer_reason = $b.reason
        } | ConvertTo-Json | Set-Content -LiteralPath "$dir/run.json" -Encoding utf8
        Write-Host "$Label completed, closed $local and observed $($b.reason)"
    } finally {
        Complete-GpuTrial $dir $sender $receiver
    }
}

function Invoke-Soak([string]$Python) {
    & $python -B -X utf8 -c 'import sys; sys.exit(sys.version_info < (3, 10))'
    if ($LASTEXITCODE) { throw 'Set FLUXSTREAM_PYTHON to a Python 3.10+ executable.' }
    $session = [guid]::NewGuid().ToString('N')
    Invoke-GuardedGpuTrial "$runDir/live" { Invoke-SoakSession $session live $manifest.seconds }
    # A clean reconnect must work even if the same local pipe name is reused.
    Invoke-GuardedGpuTrial "$runDir/reconnect" { Invoke-SoakSession $session reconnect $manifest.live.reconnect_seconds }
    & $python -B -X utf8 -m ml.soak $runDir
    if ($LASTEXITCODE) { throw "Soak verification failed. Inspect $runDir" }
    Write-Host "Completed $Minutes minute(s). See $runDir/report.html"
}
