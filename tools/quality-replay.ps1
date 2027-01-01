# The diagnostic Host substitutes a fixed synthetic source for WGC. Its AI
# recording contains the exact encoded access units sent in both conditions.
function Start-ReplayTrial([string]$Dir, [string]$Mode, [int]$Budget = 2000000, [switch]$Reading) {
    $options = @('--rtc-gpu', [guid]::NewGuid().ToString('N'), 30, $Dir)
    $hostOptions = $options + @('--snapshot', '--ai', $plan)
    if ($Reading) { $hostOptions += @('--budget-bps', $Budget) }
    $sender = $receiver = $null
    try {
        $sender = New-VideoProcess $replayExe $hostOptions
        $receiver = New-VideoProcess $viewerExe $options
        $deadline = (Get-GpuTimeUs) + 25000000
        while (!(Test-Path "$Dir/host.ready") -or !(Test-Path "$Dir/viewer.ready")) {
            Assert-VideoRunning $sender $receiver
            if ((Get-GpuTimeUs) -gt $deadline) { throw 'Replay negotiation timed out' }
            Start-Sleep -Milliseconds 20
        }
        $null = Read-RtcReport $Dir host live -GpuFps 30
        $null = Read-RtcReport $Dir viewer live -GpuFps 30
        Send-RateKey $sender 50
        $deadline = (Get-GpuTimeUs) + 2500000
        while (!(Select-String -LiteralPath "$Dir/host-commands.csv" -Pattern ",budget,$Budget$" -Quiet)) {
            Assert-VideoRunning $sender $receiver
            if ((Get-GpuTimeUs) -gt $deadline) { throw 'Replay budget command not applied' }
            Start-Sleep -Milliseconds 20
        }
        # Keep the QP-capable encoder and recording path identical. F7 sends
        # all-zero maps in the control and prevents further inference work.
        if ($Mode -eq 'off') { Send-RateKey $sender 118 }
        $deadline = (Get-GpuTimeUs) + 245000000
        while (!(Test-Path "$Dir/tape.done")) {
            Assert-VideoRunning $sender $receiver
            if ((Get-GpuTimeUs) -gt $deadline) { throw 'Replay did not reach the end of the tape' }
            Start-Sleep -Milliseconds 100
        }
        Close-VideoProcess $receiver
        Close-VideoProcess $sender -WaitOnly
        $tx = Read-RtcReport $Dir host disconnected -GpuFps 30
        $rx = Read-RtcReport $Dir viewer disconnected -GpuFps 30
        if ($tx.selected_pair.local_port -ne $rx.selected_pair.remote_port -or
            $tx.selected_pair.remote_port -ne $rx.selected_pair.local_port -or
            $tx.reason -notin 'peer_close','signaling_closed','peer_disconnected' -or $rx.reason -ne 'local_close') {
            throw 'Incomplete replay connection or shutdown'
        }
        $commands = Import-Csv -LiteralPath "$Dir/host-commands.csv"
        $expected = if ($Mode -eq 'off') { 'start,budget,toggle_ai' } else { 'start,budget' }
        if (($commands.event -join ',') -ne $expected) { throw 'Unexpected replay commands' }
        # Publish the resume marker only after the complete shutdown record is on disk.
        [ordered]@{ mode = $Mode; presented = $rx.presented; budget_bps = $Budget } |
            ConvertTo-Json | Set-Content -LiteralPath "$Dir/finished.tmp" -Encoding utf8
        Rename-Item -LiteralPath "$Dir/finished.tmp" -NewName 'finished.json'
    } finally {
        if ($Reading) {
            Complete-GpuTrial $Dir $sender $receiver
        } else {
            foreach ($child in $receiver, $sender) {
                if ($child -and $child.process) {
                    if (!$child.process.HasExited) { $child.process.Kill(); $null = $child.process.WaitForExit(5000) }
                    $child.process.Dispose()
                }
            }
        }
    }
}

function Invoke-QualityReplay {
    $folder = "$runDir/replay"
    $null = New-Item -ItemType Directory -Path $folder -Force
    $inputs = Get-Content "$runDir/quality/inputs.json" -Raw | ConvertFrom-Json
    $record = [ordered]@{
        replay_sha256 = (Get-FileHash -LiteralPath $replayExe).Hash
        source_sha256 = $inputs.'streams/source.nv12'
        plan_sha256 = (Get-FileHash -LiteralPath $plan).Hash
        fps = 30; lead = 180; warm = 900; frames = 3600; budget = 2000000
    }
    $stamp = "$folder/manifest.json"
    if (Test-Path -LiteralPath $stamp) {
        $saved = Get-Content -Raw -LiteralPath $stamp | ConvertFrom-Json
        foreach ($k in $record.Keys) { if ($saved.$k -ne $record[$k]) { throw "Replay $k changed" } }
    } else {
        $record | ConvertTo-Json | Set-Content -LiteralPath $stamp -Encoding utf8
    }
    foreach ($repeat in 1..3) {
        $modes = if ($repeat -eq 2) { 'apply','off' } else { 'off','apply' }
        foreach ($mode in $modes) {
            $dir = "$folder/$mode-$repeat"
            if (Test-Path -LiteralPath "$dir/finished.json") { continue }
            foreach ($attempt in 1,2) {
                if (Test-Path -LiteralPath $dir) {
                    Rename-Item -LiteralPath $dir -NewName "$mode-$repeat-failed-$([guid]::NewGuid().ToString('N'))"
                }
                $null = New-Item -ItemType Directory -Path $dir
                Write-Host "$(Get-Date -AsUTC -Format T) UTC  WebRTC document replay  $mode  repeat $repeat"
                try {
                    Start-ReplayTrial $dir $mode
                    break
                } catch {
                    if ($attempt -eq 2) { throw }
                    Write-Warning $_
                }
            }
        }
    }
}
