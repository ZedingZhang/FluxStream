# Dot-sourced by lab.ps1. All paths below the run directory are local to one fresh run.
function Invoke-VideoTool([string[]]$Arguments) {
    Invoke-LabProcess $tools.ffmpeg.path (@('-nostdin','-v','error','-xerror') + $Arguments) 60 $runDir
}

function Get-StageTiming($Rows, [string]$Start, [string]$End) {
    $ms = @($Rows | ForEach-Object { ([long]$_.$End - [long]$_.$Start) / 1000 } | Sort-Object)
    [ordered]@{ p50 = $ms[[Math]::Ceiling($ms.Count * 0.5) - 1]
               p95 = $ms[[Math]::Ceiling($ms.Count * 0.95) - 1]
               p99 = $ms[[Math]::Ceiling($ms.Count * 0.99) - 1] }
}

function Test-VideoFile([string]$Name) {
    $summary = Get-Content -LiteralPath "$runDir/$Name.json" -Raw | ConvertFrom-Json
    $caps = $summary.encoder
    $rows = @(Import-Csv -LiteralPath "$runDir/$Name.csv")
    $file = Get-Item -LiteralPath "$runDir/$Name.h264"
    $serial = $Name -in 'serial','direct'
    $burst = $Name -eq 'burst'
    $live = $Name -eq 'sample'
    $fixture = $Name -in 'off','zero','left','right'
    $format = if ($Name -eq 'direct') { 'ARGB' } else { 'NV12' }
    $size = if ($fixture) { '1920x1080' } else { '1280x720' }
    $slots = if ($serial) { 1 } else { 4 }
    if ($summary.submitted -ne $rows.Count -or $summary.emitted -ne $rows.Count -or
        $summary.bytes -ne $file.Length -or $summary.overwritten -lt 0 -or
        $caps.slots -ne $slots -or $caps.async -ne (!$serial) -or !$caps.h264 -or !$caps.nv12 -or
        $caps.input_format -ne $format -or $summary.cpu_frame_readbacks -ne 0 -or $summary.cpu_frame_bytes -ne 0 -or
        $summary.marker_bytes -ne 288 * 8 * 4 * $summary.marker_reads -or (!$live -and $summary.marker_reads) -or
        $caps.fps -ne 30 -or $caps.bitrate -ne 2000000 -or $caps.gop -ne 60 -or
        $caps.qp_map -ne ($Name -in 'zero','left','right')) { throw "Invalid encoder summary for $Name" }
    if (($serial -and $rows.Count -ne 30) -or ($fixture -and $rows.Count -ne 120) -or
        ($burst -and ($rows.Count -ne 5 -or $summary.overwritten -ne 7)) -or
        ($live -and ($summary.elapsed_us -lt 10000000 -or $summary.elapsed_us -gt 11000000 -or
                      $rows.Count -lt 24 * ($summary.elapsed_us / 1e6) -or $summary.marker_reads -lt $rows.Count))) {
        throw "Unexpected duration or frame count for $Name"
    }

    # Probe the actual elementary stream, including frame-by-frame decoding.
    $fields = 'stream=codec_name,width,height,has_b_frames,profile,pix_fmt,field_order,color_range,color_space,color_primaries,color_transfer,nb_read_frames:frame=pkt_size,key_frame,pict_type'
    $raw = Invoke-LabProcess $tools.ffprobe.path @('-v','error','-framerate','30','-count_frames',
        '-show_entries',$fields,'-of','json',$file.FullName) 45
    $raw | Set-Content -LiteralPath "$runDir/$Name.probe.json" -Encoding utf8
    $probe = $raw | ConvertFrom-Json
    $s = $probe.streams[0]
    if ($probe.streams.Count -ne 1 -or $s.codec_name -ne 'h264' -or $s.profile -ne 'High' -or
        "$($s.width)x$($s.height)" -ne $size -or $s.has_b_frames -ne 0 -or $s.pix_fmt -ne 'yuv420p' -or
        $s.field_order -ne 'progressive' -or $s.color_range -ne 'tv' -or $s.color_space -ne 'bt709' -or
        $s.color_primaries -ne 'bt709' -or $s.color_transfer -ne 'bt709' -or
        $probe.frames.Count -ne $rows.Count -or [int]$s.nb_read_frames -ne $rows.Count) {
        throw "Decoded video disagrees with encoder settings for $Name"
    }
    $last = $total = $idrs = 0
    $lastIdr = -60
    $free = @(0L,0L,0L,0L)
    for ($i = 0; $i -lt $rows.Count; $i++) {
        $r = $rows[$i]
        $frame = $probe.frames[$i]
        $force = $i -eq 0 -or ($serial -and $i -eq 15) -or ($live -and $i -eq 45)
        $slot = $i % $slots
        $expected = if ($burst -and $i -eq 4) { 12 } else { $i + 1 }
        if ([long]$r.frame -le $last -or (!$live -and [long]$r.frame -ne $expected) -or
            [int]$r.slot -ne $slot -or [long]$r.copy_us -lt $free[$slot] -or
            [long]$r.bytes -ne [long]$frame.pkt_size -or [long]$r.bytes -le 0 -or
            [int]$r.requested -ne [int]$force -or ($force -and $r.idr -ne '1') -or
            [int]$r.idr -ne $frame.key_frame -or $frame.pict_type -notin 'I','P') {
            throw "Invalid slot, frame or access unit at index $i in $Name"
        }
        $time = 0L
        foreach ($key in 'received_us','conversion_us','copy_us','submit_us','ready_us','output_us') {
            if ($r.$key -notmatch '^\d+$' -or [long]$r.$key -lt $time) { throw "Invalid $key in $Name frame $i" }
            $time = [long]$r.$key
        }
        if ($frame.key_frame) { $idrs++; $lastIdr = $i }
        if ($i - $lastIdr -ge 60) { throw "Missing periodic IDR in $Name" }
        $last = [long]$r.frame
        $free[$slot] = $time
        $total += [long]$r.bytes
    }
    if ($total -ne $file.Length -or $idrs -ne $summary.idrs) { throw "Byte or IDR mismatch in $Name" }
    $null = Invoke-VideoTool @('-framerate','30','-i',$file.FullName,'-f','null','-')
    $pick = if ($burst) { 4 } else { 29 }
    $null = Invoke-VideoTool @('-framerate','30','-i',$file.FullName,'-vf',"select=eq(n\,$pick)",
        '-frames:v','1','-update','1',"$Name.png")
    [ordered]@{
        frames = $rows.Count; idrs = $idrs; overwritten = $summary.overwritten
        actual_kbps = [Math]::Round(8 * $total * 30 / $rows.Count / 1000, 3)
        stage_ms = [ordered]@{
            before_conversion = Get-StageTiming $rows received_us conversion_us
            conversion_call = Get-StageTiming $rows conversion_us copy_us
            copy_and_map = Get-StageTiming $rows copy_us submit_us
            submit_to_lock = Get-StageTiming $rows submit_us ready_us
            extract = Get-StageTiming $rows ready_us output_us
            received_to_output = Get-StageTiming $rows received_us output_us
        }
    }
}

function Test-ColorBar([string]$Name, [switch]$Diagnostic, [switch]$Scaled) {
    $image = [Windows.Media.Imaging.BitmapFrame]::Create([uri]"$runDir/$Name.png")
    $bitmap = [Windows.Media.Imaging.FormatConvertedBitmap]::new(
        $image, [Windows.Media.PixelFormats]::Bgra32, $null, 0)
    $width = $bitmap.PixelWidth
    if ($width * 9 -ne $bitmap.PixelHeight * 16 -or (!$Scaled -and $width -ne 1280)) {
        throw 'Unexpected color bar dimensions'
    }
    $scale = $width / 1280
    $line = [byte[]]::new($width * 4)
    $bitmap.CopyPixels([Windows.Int32Rect]::new(0, [int](691 * $scale), $width, 1), $line, $width * 4, 0)
    $colors = 'FFFFFF','FFFF00','00FFFF','00FF00','FF00FF','FF0000','0000FF','000000',
              '101010','303030','505050','707070','909090','B0B0B0','D0D0D0','EBEBEB'
    $previous = -1
    $measurements = for ($i = 0; $i -lt $colors.Count; $i++) {
        $pos = [int]((141 + 30 * $i) * $scale) * 4
        $rgb = @($line[$pos + 2], $line[$pos + 1], $line[$pos])
        $errors = for ($c = 0; $c -lt 3; $c++) {
            [Math]::Abs($rgb[$c] - [Convert]::ToInt32($colors[$i].Substring(2 * $c, 2),16))
        }
        $errorMax = ($errors | Measure-Object -Maximum).Maximum
        if (!$Diagnostic -and ($errorMax -gt 12 -or ($i -ge 8 -and $rgb[1] -le $previous))) {
            throw "Bad decoded swatch $i in $Name"
        }
        $previous = $rgb[1]
        [ordered]@{ target_rgb = $colors[$i]; decoded_rgb = $rgb; max_error = $errorMax }
    }
    return $measurements
}

function Test-EncoderProbe {
    $serial = Test-VideoFile serial
    $direct = Test-VideoFile direct
    $burst = Test-VideoFile burst
    # Check the pixels as well as the submitted ID of the last retained frame.
    $image = [Windows.Media.Imaging.BitmapFrame]::Create([uri]"$runDir/burst.png")
    $bitmap = [Windows.Media.Imaging.FormatConvertedBitmap]::new(
        $image, [Windows.Media.PixelFormats]::Bgra32, $null, 0)
    $line = [byte[]]::new(288 * 4)
    $bitmap.CopyPixels([Windows.Int32Rect]::new(0,4,288,1), $line, 288 * 4, 0)
    $number = 0L
    for ($bit = 0; $bit -lt 32; ++$bit) {
        if ($line[4 * ($bit * 6 + 3) + 1] -gt 127) { $number = $number -bor (1L -shl $bit) }
    }
    if ($number -ne 12) {throw "Last overloaded image is frame $number, expected 12"}
    $live = Test-VideoFile sample
    $null = Invoke-VideoTool @('-fflags','+genpts','-framerate','30','-i','sample.h264',
        '-map','0:v','-c:v','copy','-movflags','+faststart','sample.mp4')
    $summary = Get-Content -LiteralPath "$runDir/sample.json" -Raw | ConvertFrom-Json
    $report = [ordered]@{
        serial = $serial; direct = $direct; burst = $burst; sample = $live
        live_fps = [Math]::Round(1e6 * $live.frames / $summary.elapsed_us, 3)
        live_kbps = [Math]::Round(8000 * $summary.bytes / $summary.elapsed_us, 3)
        colors = Test-ColorBar sample
        serial_colors = Test-ColorBar serial
        direct_colors = Test-ColorBar direct -Diagnostic
    }
    $report | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath "$runDir/metrics.json" -Encoding utf8
    Write-Host "Encoder passed: $($live.frames) H.264 frames, $($report.live_fps) fps, $($report.live_kbps) kbps"
}

function Measure-LocalError([string]$Mode, [string]$Side, $Fixture) {
    $x = if ($Side -eq 'left') { $Fixture.left_x } else { $Fixture.right_x }
    $crop = "crop=$($Fixture.roi_width):$($Fixture.roi_height):$($x):$($Fixture.y)"
    $stats = "$Mode-$Side.txt"
    # Both sides have exactly 120 images. Compare in presentation order, without
    # interpolating the timestamps guessed by the raw H.264 demuxer.
    $filter = "[0:v]extractplanes=y,settb=1/30,setpts=N,$crop[dec];" +
        "[1:v]settb=1/30,setpts=N,$crop[ref];[dec][ref]psnr=stats_file=$($stats):shortest=1:repeatlast=0[out]"
    $null = Invoke-VideoTool @('-framerate','30','-i',"$Mode.h264",'-i','reference.mkv',
        '-filter_complex',$filter,'-map','[out]','-f','null','-')
    $count = 0
    $sum = 0.0
    foreach ($line in Get-Content -LiteralPath "$runDir/$stats") {
        $count++
        if ($line -notmatch '^n:(\d+)\s+mse_avg:([0-9]+(?:\.[0-9]+)?)\s' -or [int]$Matches[1] -ne $count) {
            throw "Malformed PSNR data in $stats"
        }
        $sum += [double]::Parse($Matches[2], [Globalization.CultureInfo]::InvariantCulture)
    }
    if ($count -ne $Fixture.frames -or $sum -le 0) { throw "Invalid frame coverage or MSE in $stats" }
    return [Math]::Round($sum / $count, 6)
}

function Test-QpExperiment {
    $fixture = Get-Content -LiteralPath "$runDir/fixture.json" -Raw | ConvertFrom-Json
    $source = Get-Item -LiteralPath "$runDir/reference.y"
    if ($fixture.width -ne 1920 -or $fixture.height -ne 1080 -or $fixture.frames -ne 120 -or
        $fixture.seed -ne $Seed -or $fixture.delta -ne -5 -or $fixture.blocks -ne 8160 -or
        $fixture.left_x -ne 96 -or $fixture.right_x -ne 1056 -or $fixture.y -ne 192 -or
        $fixture.roi_width -ne 768 -or $fixture.roi_height -ne 672 -or
        $source.Length -ne 1920*1080*120 -or $fixture.reference_readbacks -ne 120 -or
        $fixture.reference_y_bytes -ne $source.Length) { throw 'Unexpected QP fixture or incomplete Y reference' }

    # Replace the temporary raw luma with a verified lossless reference in the same new run.
    $sha = (Get-FileHash -LiteralPath $source.FullName -Algorithm SHA256).Hash
    $null = Invoke-VideoTool @('-f','rawvideo','-pixel_format','gray','-video_size','1920x1080',
        '-framerate','30','-i','reference.y','-c:v','ffv1','-threads','4','reference.mkv')
    $hash = Invoke-VideoTool @('-i','reference.mkv','-pix_fmt','gray','-c:v','rawvideo',
        '-f','hash','-hash','sha256','-')
    if ($hash -ne "SHA256=$sha") { throw 'Decoded reference differs from original Y bytes' }
    Remove-Item -LiteralPath $source.FullName

    $results = [ordered]@{}
    foreach ($mode in 'off','zero','left','right') {
        $item = Test-VideoFile $mode
        $item.left_mse = Measure-LocalError $mode left $fixture
        $item.right_mse = Measure-LocalError $mode right $fixture
        $results[$mode] = $item
        Write-Host "$mode $($item.actual_kbps) kbps, Y MSE left $($item.left_mse), right $($item.right_mse)"
    }
    $checks = Get-QpDecision $results
    $report = [ordered]@{
        gpu = $gpu.adapter_name; drivers = $manifest.graphics_drivers; target_kbps = 2000
        reference_sha256 = $sha; fixture = $fixture; cases = $results; checks = $checks
    }
    $report | ConvertTo-Json -Depth 9 | Set-Content -LiteralPath "$runDir/metrics.json" -Encoding utf8
    if (!$checks.usable) { throw 'ROI effect inconclusive. Inspect metrics.json before training.' }
    Write-Host "QP swap passed: left gain $($checks.left_gain_pct)%, right gain $($checks.right_gain_pct)%"
}

# A completed inference can legitimately select no blocks. Count only
# nonempty regions paired with the actual encoded access unit.
function Get-EncodedSelectionCount($Decisions, $Encoded) {
    if ($Decisions.Count -ne $Encoded.Count) { throw 'AI and encoder trace lengths differ.' }
    $count = 0
    for ($i = 0; $i -lt $Decisions.Count; ++$i) {
        $decision = $Decisions[$i]
        $frame = $Encoded[$i]
        if ($decision.frame -ne $frame.frame -or $decision.capture_us -ne $frame.capture_us -or
            [long]$frame.bytes -le 0) { throw "Unmatched AI frame at index $i." }
        if ($decision.phase -ceq 'live' -and $decision.reason -ceq 'applied' -and [int]$decision.blocks -gt 0) {
            ++$count
        }
    }
    return $count
}

function Get-QpDecision($Results) {
    $off, $zero, $left, $right = $Results.off, $Results.zero, $Results.left, $Results.right
    $rates = $Results.Values | ForEach-Object { $_.actual_kbps } | Measure-Object -Minimum -Maximum
    $rateOk = $rates.Minimum -ge 1900 -and $rates.Maximum -le 2100 -and $rates.Maximum -le 1.03 * $rates.Minimum
    $control = [Math]::Abs($zero.left_mse / $off.left_mse - 1) -le 0.01 -and
               [Math]::Abs($zero.right_mse / $off.right_mse - 1) -le 0.01
    $gainL = 1 - $left.left_mse / $off.left_mse
    $gainR = 1 - $right.right_mse / $off.right_mse
    $swapped = $left.left_mse -lt $left.right_mse -and $right.right_mse -lt $right.left_mse -and
               $left.left_mse -lt $right.left_mse -and $right.right_mse -lt $left.right_mse
    [ordered]@{
        rates_comparable = $rateOk; zero_matches_off = $control; swapped = $swapped
        left_gain_pct = [Math]::Round(100*$gainL, 3); right_gain_pct = [Math]::Round(100*$gainR, 3)
        usable = $rateOk -and $control -and $swapped -and $gainL -ge 0.05 -and $gainR -ge 0.05
    }
}
