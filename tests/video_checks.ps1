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
