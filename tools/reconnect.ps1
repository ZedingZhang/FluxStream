# Dot-sourced by recovery.ps1. Replay messages only on the owned child windows.
. "$PSScriptRoot/../tests/rtc-interaction.ps1"

function Assert-InputClosed($Report, $Rows) {
    Assert-GpuDrained $Report
    $last = $Rows[-1]
    if ($last.event -ne 'close' -or $last.epoch -ne '0' -or $Report.cpu_frame_readbacks) {
        throw "Incomplete cleanup on $($Report.role)"
    }
    if ($Report.role -eq 'host' -and ($last.keys -ne '0' -or $last.buttons -ne '0' -or
        $last.response -ne '0' -or $last.characters -ne '0')) { throw 'Stale canvas state on close' }
}

function Invoke-CanvasConnection([string]$Name, [string]$Dir, [switch]$Disconnect) {
    $options = @('--rtc-gpu', $Name, 60, $Dir)
    $sender = $receiver = $hostLog = $viewerLog = $null
    try {
        if (!$Disconnect) { $receiver = New-VideoProcess $viewerExe $options }
        $sender = New-VideoProcess $hostExe $options
        if ($Disconnect) { $receiver = New-VideoProcess $viewerExe $options }
        $timer = [Diagnostics.Stopwatch]::StartNew()
        while (!(Test-Path -LiteralPath "$Dir/host.ready") -or !(Test-Path -LiteralPath "$Dir/viewer.ready")) {
            Assert-VideoRunning $sender $receiver
            if ($timer.Elapsed.TotalSeconds -gt 25) { throw 'Canvas connection timed out' }
            Start-Sleep -Milliseconds 25
        }
        $tx = Read-RtcReport $Dir host live -GpuFps 60
        $rx = Read-RtcReport $Dir viewer live -GpuFps 60
        if (!$tx.motion_open -or !$rx.motion_open -or $tx.selected_pair.local_port -ne $rx.selected_pair.remote_port -or
            $tx.selected_pair.remote_port -ne $rx.selected_pair.local_port) { throw 'Canvas endpoints did not pair' }
        Wait-RtcPanel $sender '已连接 · 只读'
        Wait-RtcPanel $receiver '已连接 · 只读'
        $hostLog = Open-CanvasLog "$Dir/host-input.csv"
        $viewerLog = Open-CanvasLog "$Dir/viewer-input.csv"
        [CanvasReplay]::Post($receiver.process, 7) # WM_SETFOCUS
        $end = [CanvasReplay]::Position($receiver.process, .8, .7)
        if (!$Disconnect) {
            # Replay the prior Shift+drag before F8. Neither trace may contain it,
            # even if it was queued and accidentally sent after the new grant.
            [CanvasReplay]::Post($receiver.process, 0x100, 16, 1)
            [CanvasReplay]::Post($receiver.process, 0x201, 5, [CanvasReplay]::Position($receiver.process, .2, .3))
            [CanvasReplay]::Post($receiver.process, 0x200, 5, $end)
            [CanvasReplay]::Post($receiver.process, 0x202, 4, $end)
            [CanvasReplay]::Post($receiver.process, 0x101, 16, 1)
            Start-Sleep -Milliseconds 100
            Wait-RtcPanel $receiver '已连接 · 只读'
            if ($null -ne $hostLog.reader.ReadLine() -or $null -ne $viewerLog.reader.ReadLine()) {
                throw 'Unexpected grant or input before the local F8 command'
            }
        }
        [CanvasReplay]::Post($sender.process, 0x100, 0x77, 1) # Host's F8
        $grant = Wait-CanvasEvent $viewerLog grant
        Wait-RtcPanel $receiver '画布可控'
        if ($Disconnect) {
            $held = Start-CanvasDrag
            [CanvasReplay]::Post($receiver.process, 0x200, 5, $end)
            $drag = Wait-CanvasEvent $hostLog move
            if ($drag.buttons -ne '1' -or $drag.keys -ne '1' -or $drag.epoch -ne $grant.epoch -or
                [int]$drag.x -le [int]$held.x -or [int]$drag.y -le [int]$held.y) { throw 'Shift+drag was not held on Host' }
            Assert-VideoRunning $sender $receiver
            $receiver.process.Kill()
            $receiver.killed = $true
            if (!$receiver.process.WaitForExit(5000) -or !$receiver.process.ExitCode -or
                !$sender.process.WaitForExit(10000) -or $sender.process.ExitCode -ne 1) {
                throw 'Expected a failed Host exit after killing the test Viewer'
            }
            $tx = Get-Content -LiteralPath "$Dir/host.json" -Raw | ConvertFrom-Json
            $rows = @(Import-Csv -LiteralPath "$Dir/host-input.csv")
            Assert-InputClosed $tx $rows
            if ($tx.state -ne 'failed' -or $tx.exit_kind -ne 'unexpected_disconnect' -or
                $tx.reason -notin 'peer_disconnected','signaling_closed' -or
                $rows[-2].buttons -ne '1' -or $rows[-2].keys -ne '1') {
                throw "Unexpected Host state after disconnect ($($tx.reason))"
            }
            return [pscustomobject]@{
                host_exit = $sender.process.ExitCode; viewer_exit = $receiver.process.ExitCode
                reason = $tx.reason; held_keys = [int]$drag.keys; held_buttons = [int]$drag.buttons
            }
        }

        Send-CanvasClick ([CanvasReplay]::Position($receiver.process, .5, .5))
        $down = Wait-CanvasEvent $hostLog down
        $up = Wait-CanvasEvent $hostLog up
        if ($down.epoch -ne $grant.epoch -or $down.keys -ne '0' -or $down.buttons -ne '1' -or
            $up.buttons -ne '0' -or [Math]::Abs([int]$down.x - 960) -gt 8 -or [Math]::Abs([int]$down.y - 540) -gt 8 -or
            !(Wait-CanvasEvent $viewerLog visible $down.seq)) { throw 'Fresh click was not executed and presented' }
        Close-VideoProcess $receiver
        Close-VideoProcess $sender -WaitOnly
        foreach ($role in 'host','viewer') {
            $report = Get-Content -LiteralPath "$Dir/$role.json" -Raw | ConvertFrom-Json
            $rows = @(Import-Csv -LiteralPath "$Dir/$role-input.csv")
            Assert-InputClosed $report $rows
            $expected = if ($role -eq 'host') { 'peer_close' } else { 'local_close' }
            $oldMove = $rows | Where-Object {
                $_.event -eq 'move' -and [Math]::Abs([int]$_.x - 1536) -le 8 -and [Math]::Abs([int]$_.y - 756) -le 8
            }
            if ($report.state -ne 'disconnected' -or $report.exit_kind -ne $expected -or
                $rows[0].event -ne 'grant' -or @($rows | Where-Object event -eq grant).Count -ne 1 -or
                @($rows | Where-Object event -eq down).Count -ne 1 -or @($rows | Where-Object event -eq up).Count -ne 1 -or
                $oldMove -or ($rows | Where-Object { $_.event -in 'key_down','key_up','text','wheel' })) {
                throw "Unexpected exit or stale input on $role after reconnect"
            }
        }
        [pscustomobject]@{ host_exit = 0; viewer_exit = 0; read_only = $true; control_verified = $true }
    } finally {
        foreach ($log in $hostLog,$viewerLog) {
            if ($log) { $log.reader.Dispose() }
        }
        Complete-GpuTrial $Dir $sender $receiver
    }
}
