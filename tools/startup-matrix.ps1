# Dot-sourced by lab.ps1. Each directory is one attempt, including failures.
function Set-StartupManifest {
    $boot = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.ToUniversalTime()
    $manifest.boot_utc = $boot.ToString('o')
    # Absence of files cannot prove that a portable copy wasn't run elsewhere.
    $prior = Get-ChildItem "$root/runs" -Directory | Where-Object LastWriteTimeUtc -GE $boot |
        ForEach-Object { Get-ChildItem $_.FullName -File -Recurse -Include viewer.json,host-startup.csv,viewer-startup.csv } |
        Where-Object LastWriteTimeUtc -GE $boot | Select-Object -First 1
    if ($prior -and $FirstAfterBoot) { throw 'Prior session evidence exists for this boot. Omit -FirstAfterBoot.' }
    $manifest.first_sample = if ($prior) { 'reopen' } elseif ($FirstAfterBoot) { 'first_after_boot' } else { 'first_observed' }
}

function Save-StartupAttempt($Attempt, [string]$Directory) {
    $Attempt | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath "$Directory/attempt.tmp" -Encoding utf8
    [IO.File]::Move("$Directory/attempt.tmp", "$Directory/attempt.json", $true)
}

function Get-StartupDriverEvents($Attempt) {
    $start = [datetime]::Parse($Attempt.utc).ToLocalTime()
    $filter = @{
        LogName = 'System'; ProviderName = @('Display','nvlddmkm')
        StartTime = $start; EndTime = [datetime]::Now
    }
    $Attempt.driver_query = 'ok'
    try {
        foreach ($entry in Get-WinEvent -FilterHashtable $filter -ErrorAction Stop) {
            if ($entry.Level -in 1,2,3 -or $entry.Id -in 153,4101) {
                # Record only the correlation, never the message or the event XML.
                $Attempt.driver_events += @{
                    provider = $entry.ProviderName; id = $entry.Id
                    offset_ms = [Math]::Round(($entry.TimeCreated - $start).TotalMilliseconds, 3)
                }
            }
        }
    } catch {
        if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound,*') {
            $Attempt.driver_query = 'unavailable'
            Write-Warning 'Display event query unavailable. Driver health is unknown.'
        }
    }
}

function Test-StartupDeviceError([string]$Directory) {
    # DXGI device removed/hung/reset/internal error, D2D target loss, or a
    # failing GetDeviceRemovedReason. A simulated E_FAIL has no real device.
    foreach ($log in Get-ChildItem "$Directory/*-startup.csv") {
        $simulated = $false
        foreach ($row in Import-Csv -LiteralPath $log.FullName) {
            if ($row.event -eq 'test_device_removed') { $simulated = $true }
            if ($row.event -eq 'exit' -and $row.detail -eq 'device_lost' -and !$simulated) { return $true }
            if ($row.event -notlike 'failure*') { continue }
            $fields = $row.detail -split '\|'
            if ($fields[1] -match '^0x(887A00(05|06|07|20)|8899000C)$' -or $fields[2] -match '^0x[89A-F]') {
                return $true
            }
        }
    }
    return $false
}

# Share the matrix stop rule with the other W14 multi-session tests. Always
# retain evidence, including when a trial throws before writing its report.
function Invoke-GuardedGpuTrial([string]$Directory, [scriptblock]$Run) {
    $health = [ordered]@{ utc = [datetime]::UtcNow.ToString('o'); driver_events = @(); driver_query = 'unavailable' }
    try {
        & $Run
    } finally {
        Start-Sleep -Seconds 3
        Get-StartupDriverEvents $health
        $health.device_error = Test-StartupDeviceError $Directory
        $health | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath "$Directory/health.json" -Encoding utf8
        if ($health.driver_events.Count -or $health.device_error) {
            throw "Display device incident. Batch stopped. Inspect the desktop and $Directory before another run."
        }
    }
}

function Wait-StartupPair($Attempt, $Children, [string]$Directory) {
    $tx, $rx = $Children.host.process, $Children.viewer.process
    while (!(Test-Path "$Directory/host.ready") -or !(Test-Path "$Directory/viewer.ready")) {
        if ($tx.HasExited -or $rx.HasExited) { return 'early_exit' }
        if ((Get-GpuTimeUs) - $Attempt.start_us -gt 25000000) { return 'timeout' }
        Start-Sleep -Milliseconds 25
    }
    foreach ($role in 'host','viewer') {
        $null = Read-RtcReport $Directory $role live -GpuFps $Attempt.fps
    }
    # A missing ROI is a separate observation. Never gate the first display
    # timestamp on TensorRT loading or on the first useful region.
    Start-Sleep -Milliseconds 450
    if ($Attempt.ai) {
        $limit = (Get-GpuTimeUs) + 8000000
        while ((Get-GpuTimeUs) -lt $limit) {
            if ($tx.HasExited -or $rx.HasExited) { return 'early_exit' }
            if (Select-String -LiteralPath "$Directory/host-startup.csv" -Pattern '^(roi_nonempty|ai_failed),' -Quiet) { break }
            Start-Sleep -Milliseconds 100
        }
    }
    if ($tx.HasExited -or $rx.HasExited) { return 'early_exit' }
    $rx.Refresh()
    if (!$rx.CloseMainWindow() -or !$rx.WaitForExit(5000) -or !$tx.WaitForExit(5000) -or
        $rx.ExitCode -or $tx.ExitCode) { return 'close_error' }
    $a = Read-RtcReport $Directory host disconnected -GpuFps $Attempt.fps
    $b = Read-RtcReport $Directory viewer disconnected -GpuFps $Attempt.fps
    if ($b.reason -ne 'local_close' -or $a.reason -ne 'peer_close' -or
        $a.selected_pair.local_port -ne $b.selected_pair.remote_port -or
        $a.selected_pair.remote_port -ne $b.selected_pair.local_port) { return 'invalid_report' }
    return 'ok'
}

function Close-StartupChildren($Children, $Attempt, [string]$Directory) {
    $clean = $true
    foreach ($role in $Children.Keys) {
        $p = $Children[$role].process
        try {
            try {
                # Give the surviving peer a chance to report its own exit reason.
                if (!$p) {
                    # Close-VideoProcess already confirmed a normal exit.
                    $Attempt[$role].exit_code = $Children[$role].exit_code
                } elseif (!$p.HasExited -and !$p.WaitForExit(5000)) {
                    $p.Kill()
                    $Attempt[$role].killed = $true
                    if (!$p.WaitForExit(5000)) { throw "Cannot stop $role" }
                }
                if ($p) { $Attempt[$role].exit_code = $p.ExitCode }
                $Children[$role].errors.Result | Set-Content -LiteralPath "$Directory/$role-stderr.txt" -Encoding utf8
            } finally { if ($p) { $p.Dispose() } }
        } catch {
            # An I/O error or a process that raced Kill must not skip its peer.
            $Attempt[$role].cleanup_error = $true
            $clean = $false
            Write-Warning "Failed to finalize $role. $($_.Exception.Message)"
        }
    }
    return $clean
}

# Keep evidence for both endpoints even if the first process failed before
# .ready. A surviving peer gets a chance to report the disconnect on its own.
function Complete-GpuTrial([string]$Directory, $Sender, $Receiver) {
    $children = @{}
    $attempt = [ordered]@{}
    if ($Sender) { $children.host = $Sender }
    if ($Receiver) { $children.viewer = $Receiver }
    foreach ($role in $children.Keys) {
        $child = $children[$role]
        $attempt[$role] = @{ pid = $child.pid; killed = $child.killed; exit_code = $null }
    }
    if ($Sender -and $Sender.process -and $Receiver -and $Receiver.process) {
        try {
            if (!$Sender.process.HasExited -and !$Receiver.process.HasExited) {
                $null = $Receiver.process.CloseMainWindow()
            }
        } catch { Write-Warning "Cannot request normal close in $Directory" }
    }
    $clean = Close-StartupChildren $children $attempt $Directory
    $attempt | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath "$Directory/children.json" -Encoding utf8
    if (!$clean) { throw "Child cleanup failed in $Directory" }
}

function Invoke-StartupAttempt([int]$Index, [int]$Fps, [bool]$Ai, [string]$Mode = 'normal') {
    $label = if ($Mode -eq 'normal') { '{0:00}' -f $Index } else { $Mode }
    $dir = (New-Item -ItemType Directory -Path "$runDir/$label").FullName
    $order = if ($Index % 2) { 'host','viewer' } else { 'viewer','host' }
    $options = @('--rtc-gpu', [guid]::NewGuid().ToString('N'), $Fps, $dir)
    $attempt = [ordered]@{
        index = $Index; fps = $Fps; ai = $Ai; mode = $Mode; first = $order[0]
        boot_sample = if ($Index -eq 1) { $manifest.first_sample } else { 'reopen' }
        start_us = $null; utc = $null; end_us = $null; outcome = 'running'
        driver_events = @(); driver_query = 'unavailable'
    }
    foreach ($role in $order) {
        $attempt[$role] = @{ pid = $null; launch_us = $null; exit_code = $null; killed = $false }
    }
    $children = @{}
    Save-StartupAttempt $attempt $dir
    try {
        foreach ($role in $order) {
            $file = if ($role -eq 'host') { $hostExe } else { $viewerExe }
            $arguments = $options
            if ($role -eq 'host' -and $Ai) { $arguments += '--ai', $plan }
            $inject = if (($Mode -eq 'init_failure' -and $role -eq 'host') -or
                          ($Mode -eq 'early_exit' -and $role -eq 'viewer')) { $Mode }
            if (!$attempt.utc) { $attempt.utc = [datetime]::UtcNow.ToString('o') }
            $children[$role] = New-VideoProcess $file $arguments $attempt[$role] $inject
        }
        $attempt.start_us = $attempt[$order[0]].launch_us
        Save-StartupAttempt $attempt $dir
        $attempt.outcome = Wait-StartupPair $attempt $children $dir
    } catch {
        $attempt.outcome = if ($children.Count -lt 2) { 'launch_error' } else { 'invalid_report' }
        Write-Warning $_.Exception.Message
    } finally {
        $attempt.start_us = $attempt[$order[0]].launch_us
        $clean = Close-StartupChildren $children $attempt $dir
        if (!$clean -and $attempt.outcome -eq 'ok') { $attempt.outcome = 'close_error' }
        $attempt.end_us = Get-GpuTimeUs
        Save-StartupAttempt $attempt $dir
    }
    # Include delayed event publication and space out independent GPU sessions.
    Start-Sleep -Seconds 3
    Get-StartupDriverEvents $attempt
    Save-StartupAttempt $attempt $dir
    Write-Host "$label  $Fps fps  AI=$Ai  $($attempt.first) first  $($attempt.outcome)"
    if (!$clean) { throw "Cleanup failed in $dir. No further sessions will be started." }
    if ($attempt.driver_events.Count -or (Test-StartupDeviceError $dir)) {
        throw "Display device incident at $label. Batch stopped. Inspect the desktop and $dir before another run."
    }
}

function Invoke-StartupMatrix([string]$Python) {
    & $Python -B -X utf8 -c 'import sys; sys.exit(sys.version_info < (3, 10))'
    if ($LASTEXITCODE) { throw 'Set FLUXSTREAM_PYTHON to a Python 3.10+ executable.' }
    try {
        # Rotate the four cells. Each has five Host-first and five Viewer-first launches.
        for ($i = 0; $i -lt 40; ++$i) {
            $cell = ($i + [Math]::Floor($i / 4)) % 4
            $fps = if ($cell -lt 2) { 30 } else { 60 }
            Invoke-StartupAttempt ($i + 1) $fps ([bool]($cell % 2))
        }
        Invoke-StartupAttempt 41 30 $false init_failure
        Invoke-StartupAttempt 42 30 $false early_exit
    } finally {
        # Produce partial counts even if a display event stopped the batch.
        & $Python -B -X utf8 -m ml.startup $runDir
    }
    if ($LASTEXITCODE) { throw "Startup verification failed. Inspect $runDir" }
    Write-Host "Startup evidence saved to $runDir/report.md"
    $result = Get-Content -LiteralPath "$runDir/startup.json" -Raw | ConvertFrom-Json
    if ($result.successes -ne 40 -or $result.groups.Count -ne 4 -or
        ($result.groups | Where-Object target_met -NE $true)) {
        throw 'Startup evidence is complete, but the 40/40 or per-group p95 target was missed.'
    }
}
