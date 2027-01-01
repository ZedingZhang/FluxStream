#requires -Version 7.2
# No GPU, window or event log access. Use an isolated directory under the build.
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/../tools/startup-matrix.ps1"
. "$PSScriptRoot/../tools/rtc-gpu.ps1"
. "$PSScriptRoot/../tools/local-video.ps1"

$root = $PWD.Path
$dir = (New-Item -ItemType Directory -Path "startup-cases-$([guid]::NewGuid().ToString('N'))").FullName
$attempt = @{ start_us = (Get-GpuTimeUs) - 26000000 }
$children = @{ host = @{process = @{HasExited = $false}}; viewer = @{process = @{HasExited = $false}} }
if ((Wait-StartupPair $attempt $children $dir) -ne 'timeout') { throw 'Missed launcher deadline' }
$children.host.process.HasExited = $true
if ((Wait-StartupPair $attempt $children $dir) -ne 'early_exit') { throw 'Missed early exit' }

$file = "$dir/host-startup.csv"
'event,time_us,detail','failure,1,test_device_init|0x80004005|na' | Set-Content $file
if (Test-StartupDeviceError $dir) { throw 'Simulated initialization fault treated as a real reset' }
'failure_canvas,2,canvas|0x8899000C|0x00000000' | Add-Content $file
if (!(Test-StartupDeviceError $dir)) { throw 'Missed target loss on a secondary failure' }
'event,time_us,detail','failure,1,roi|0x80004005|0x887A0005' | Set-Content $file
if (!(Test-StartupDeviceError $dir)) { throw 'Missed device removal reason' }

# The injected value belongs to exactly one child, not to the parent or peer.
foreach ($fault in 'early_exit','') {
    $launch = @{launch_us = $null; pid = $null}
    $child = New-VideoProcess "$PSHOME/pwsh.exe" @('-NoProfile','-NonInteractive','-Command',
        '[Console]::Error.Write($env:FLUXSTREAM_STARTUP_TEST)') $launch $fault
    try {
        if (!$child.process.WaitForExit(10000)) { throw 'Child process timeout' }
        if ($child.process.ExitCode -or $child.errors.Result -cne $fault -or
            $launch.pid -ne $child.process.Id -or $launch.launch_us -le 0) { throw 'Incorrect child launch record' }
    } finally {
        if (!$child.process.HasExited) { $child.process.Kill() }
        $child.process.Dispose()
    }
}
# A failure writing the first child's stderr must not leak either process.
$children = [ordered]@{}
$attempt = @{}
foreach ($role in 'host','viewer') {
    $p = [pscustomobject]@{ HasExited = $true; ExitCode = 1; Disposed = $false }
    $p | Add-Member ScriptMethod Dispose { $this.Disposed = $true }
    $children[$role] = @{ process = $p; errors = @{ Result = 'test' } }
    $attempt[$role] = @{ exit_code = $null }
}
$blocked = (New-Item -ItemType Directory -Path "$dir/host-stderr.txt").FullName
if (Close-StartupChildren $children $attempt $dir 3>$null) { throw 'Missed stderr I/O failure' }
if (!$attempt.host.cleanup_error -or !$children.host.process.Disposed -or !$children.viewer.process.Disposed -or
    $attempt.viewer.exit_code -ne 1 -or !(Test-Path -LiteralPath "$dir/viewer-stderr.txt")) {
    throw 'A failed log write skipped child cleanup'
}
Remove-Item -LiteralPath $blocked
Remove-Item -LiteralPath "$dir/viewer-stderr.txt"
Remove-Item -LiteralPath $file
Remove-Item -LiteralPath $dir
