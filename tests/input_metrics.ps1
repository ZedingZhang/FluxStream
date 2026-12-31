#requires -Version 7.2
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/../tools/rtc-interaction.ps1"

# Synthetic QPC values. Sequence numbers intentionally skip heartbeats and
# releases. The response remains on screen for more than one video frame.
$dir = Join-Path ([IO.Path]::GetTempPath()) ("flux-input-" + [guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $dir
try {
    $tx = @('time_us,event,epoch,seq,x,y,buttons,keys,response,characters')
    $rx = @('time_us,event,epoch,seq,x,y,pixel_frame', '1,grant,1,0,0,0,0')
    $encoded = @('frame,draw_us')
    $frames = @('pixel_frame,present_us,pixel_response')
    foreach ($i in 0..199) {
        $seq = 3 * $i + 1
        $cell = $i * 73 % 200
        $x = 48 + 96 * ($cell % 20)
        $y = 54 + 108 * [Math]::Floor($cell / 20)
        $time = 10000000000L + $i * 600000
        $frame = 2 * $i + 30
        $present = $time + 20000 + 100 * $i
        $rx += "$time,down,1,$seq,$x,$y,0"
        $tx += "$($time+1000),down,1,$seq,$x,$y,1,0,$seq,0"
        $tx += "$($time+2000),up,1,$($seq+1),$x,$y,0,0,$seq,0"
        $encoded += "$frame,$($time+5000)"
        $frames += "$frame,$present,$seq"
        $frames += "$($frame+1),$($present+16000),$seq"
        $rx += "$present,visible,1,$seq,0,0,$frame"
    }
    $encoded | Set-Content -LiteralPath "$dir/encoded.csv"
    $frames | Set-Content -LiteralPath "$dir/viewer.csv"
    $tx | Set-Content -LiteralPath "$dir/host-input.csv"
    $rx | Set-Content -LiteralPath "$dir/viewer-input.csv"
    $result = Measure-CanvasClicks $dir 500
    if ($result.input_ms.p50 -ne 29.9 -or $result.input_ms.p95 -ne 38.9 -or !$result.released -or
        !$result.p95_goal_met -or $result.executed -ne 200 -or $result.visible -ne 200 -or $result.timeouts) {
        throw 'Incorrect latency or click accounting'
    }

    # Substituting a later occurrence of the same response must fail.
    $rx[-1] = "$($present+16000),visible,1,$seq,0,0,$($frame+1)"
    $rx | Set-Content -LiteralPath "$dir/viewer-input.csv"
    try { $null = Measure-CanvasClicks $dir 500; throw 'Accepted a later response' }
    catch { if ($_.Exception.Message -notlike 'Invalid first response*') { throw } }

    # Last click executed but no visible response. A repeated earlier
    # execution must not offset that missing result in the totals.
    $rx[0..($rx.Count - 2)] | Set-Content -LiteralPath "$dir/viewer-input.csv"
    $frames[0..($frames.Count - 3)] | Set-Content -LiteralPath "$dir/viewer.csv"
    $tx[1] | Add-Content -LiteralPath "$dir/host-input.csv"
    $result = Measure-CanvasClicks $dir 500
    if ($result.visible -ne 199 -or $result.executed -ne 200 -or $result.duplicates -ne 1 -or
        $result.timeouts -ne 1 -or $result.p95_goal_met) { throw 'Unmatched response accounting failed' }
} finally {
    foreach ($file in 'encoded.csv','viewer.csv','host-input.csv','viewer-input.csv','timeline.csv') {
        Remove-Item -LiteralPath (Join-Path $dir $file) -ErrorAction SilentlyContinue
    }
    Remove-Item -LiteralPath $dir
}
