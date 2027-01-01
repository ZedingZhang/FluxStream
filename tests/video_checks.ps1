#requires -Version 7.2
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/../tools/video-lab.ps1"
$cases = [ordered]@{
    off   = @{ actual_kbps = 2000; left_mse = 20; right_mse = 20 }
    zero  = @{ actual_kbps = 2000; left_mse = 20; right_mse = 20 }
    left  = @{ actual_kbps = 1950; left_mse = 10; right_mse = 25 }
    right = @{ actual_kbps = 2000; left_mse = 25; right_mse = 10 }
}
if (!(Get-QpDecision $cases).usable) {throw 'Expected correctly mirrored selections to pass'}
$cases.right.actual_kbps = 2050
if ((Get-QpDecision $cases).usable) {throw 'Bitrate difference above 3% was accepted'}
$cases.right.actual_kbps = 2000
$cases.zero.left_mse = 22
if ((Get-QpDecision $cases).usable) {throw 'Inconsistent zero map was accepted'}
$cases.zero.left_mse = 20
$cases.right.right_mse = 19.9
if ((Get-QpDecision $cases).usable) {throw 'An insignificant gain was accepted'}
$cases.right.right_mse = 10
$cases.right.left_mse = 9
if ((Get-QpDecision $cases).usable) {throw 'Priority did not follow selection'}

$frames = @(@{ frame = 8; capture_us = 1900; bytes = 360 })
$decisions = @(@{ frame = 8; capture_us = 1900; phase = 'live'; reason = 'applied'; blocks = '0' })
if (Get-EncodedSelectionCount $decisions $frames) { throw 'An empty ROI counted toward package acceptance' }
$decisions[0].blocks = '16'
if ((Get-EncodedSelectionCount $decisions $frames) -ne 1) { throw 'Missing real ROI' }
$frames[0].frame = 9
try {
    $null = Get-EncodedSelectionCount $decisions $frames
    throw 'Mismatched frame accepted'
} catch {
    if ($_.Exception.Message -notlike 'Unmatched AI frame*') { throw }
}
