#requires -Version 7.2
# This file also runs outside the checkout. Never infer an executable path from JSON.
[CmdletBinding()]
param(
    [ValidateSet(30,60)] [int]$Fps = 60,
    [switch]$AI,
    [switch]$VerifyOnly,
    [string]$ProbeDirectory
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$manifest = Get-Content -LiteralPath "$PSScriptRoot/manifest.json" -Raw | ConvertFrom-Json -AsHashtable
if ($manifest.schema -ne 1 -or $manifest.ai -isnot [bool]) { throw 'Invalid FluxStream package manifest.' }
if ($AI -and !$manifest.ai) { throw 'Rebuild the local package with -IncludeAI to use -AI.' }

$runtime = @('Host.exe', 'Viewer.exe', 'flux_rtc.dll', 'avcodec-63.dll', 'avutil-61.dll', 'swresample-7.dll')
if ($manifest.ai) {
    $runtime += 'ai/flux_ai.dll', 'ai/nvinfer_10.dll', 'ai/cudart64_12.dll', 'ai/text-roi.plan'
}
foreach ($name in $runtime) {
    if (!$manifest.files.Contains($name)) { throw "Missing manifest entry for $name" }
}
foreach ($entry in $manifest.files.GetEnumerator()) {
    $name = $entry.Key
    if ($name -cnotmatch '^(?:[a-zA-Z0-9_-]+/)*[a-zA-Z0-9_-][a-zA-Z0-9_.-]*$' -or
        $entry.Value -notmatch '^[0-9a-f]{64}$' -or
        (Get-FileHash -LiteralPath "$PSScriptRoot/$name").Hash -ne $entry.Value) {
        throw "Invalid file or SHA-256 mismatch for $name"
    }
}
if ($VerifyOnly) {
    Write-Host "Verified $($manifest.files.Count) files. Local AI included = $($manifest.ai)"
    return
}

function Start-DemoWindow([string]$Program, [string[]]$Options) {
    $start = [Diagnostics.ProcessStartInfo]::new()
    $start.FileName = "$PSScriptRoot/$Program.exe"
    $start.WorkingDirectory = $PSScriptRoot
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardError = [bool]$ProbeDirectory
    foreach ($arg in $Options) { $start.ArgumentList.Add($arg) }
    $p = [Diagnostics.Process]::Start($start)
    if (!$p) { throw "Could not start $Program" }
    return @{ process = $p; errors = if ($ProbeDirectory) { $p.StandardError.ReadToEndAsync() } }
}

$options = @('--rtc-gpu', [guid]::NewGuid().ToString('N'), $Fps)
# Only the automated smoke test requests per-frame logs. Normal sessions write nothing.
if ($ProbeDirectory) {
    $options += (New-Item -ItemType Directory -Path $ProbeDirectory).FullName
}
$hostOptions = $options
if ($AI) { $hostOptions += '--ai', "$PSScriptRoot/ai/text-roi.plan" }
$sender = $receiver = $null
try {
    $sender = Start-DemoWindow Host $hostOptions
    $receiver = Start-DemoWindow Viewer $options
    if ($ProbeDirectory) { return @{ sender = $sender; receiver = $receiver } }

    Write-Host "Host $($sender.process.Id) and Viewer $($receiver.process.Id) started at 1080p$Fps."
    Write-Host 'Press F8 on Host to allow or revoke canvas control. Close both windows to exit.'
    do {
        $waiting = $false
        foreach ($child in $sender, $receiver) {
            $p = $child.process
            if (!$p.HasExited) { $waiting = $true }
            elseif ($p.ExitCode) { throw "$($p.StartInfo.FileName) exited with code $($p.ExitCode)." }
        }
        if ($waiting) { Start-Sleep -Milliseconds 200 }
    } while ($waiting)
} finally {
    # The smoke harness takes ownership only after both launches succeed.
    if (!$ProbeDirectory -or !$receiver) {
        foreach ($child in $sender, $receiver) {
            if (!$child) { continue }
            $p = $child.process
            if (!$p.HasExited) {
                if (!$p.CloseMainWindow() -or !$p.WaitForExit(5000)) { $p.Kill() }
            }
            $p.Dispose()
        }
    }
}
