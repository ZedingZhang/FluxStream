# Produce a portable figure and per-second data using only validated logs.
function Write-GpuReport([string]$Directory, $Results) {
    $order = 'pipe30','rtc30','pipe60','rtc60'
    $series = foreach ($id in $order) {
        $run = Get-Content "$Directory/$id/run.json" -Raw | ConvertFrom-Json
        $buckets = @{}
        for ($i = 0; $i -lt $run.seconds; ++$i) {
            $buckets[$i] = [Collections.Generic.List[long]]::new()
        }
        Import-Csv "$Directory/$id/timeline.csv" | ForEach-Object {
            $t = [long]$_.present_us
            if ($_.duplicate -eq '0' -and $t -ge $run.start_us -and $t -lt $run.end_us) {
                $index = [int][Math]::Floor(($t - $run.start_us) / 1e6)
                $buckets[$index].Add([long]$_.source_to_present_us)
            }
        }
        for ($i = 0; $i -lt $run.seconds; ++$i) {
            $bucket = $buckets[$i]
            $p = if ($bucket.Count) { Get-VideoPercentiles $bucket }
            [pscustomobject]@{
                trial = $id; second = $i + 1; distinct = $bucket.Count
                source_p50_ms = if ($p) { $p.p50 }
                source_p95_ms = if ($p) { $p.p95 }
                source_p99_ms = if ($p) { $p.p99 }
            }
        }
    }
    $series | Export-Csv "$Directory/per-second.csv" -UseQuotes AsNeeded -Encoding utf8

    $rows = $Results.trials
    $fast = @($series | Where-Object trial -eq 'rtc60')
    $peak = ($fast | Measure-Object source_p95_ms -Maximum).Maximum
    foreach ($m in $rows.Values) { $peak = [Math]::Max([double]$peak, $m.source_to_present_ms.p99) }
    $limit = 20 * [Math]::Ceiling([Math]::Max(60.0, $peak) / 20)
    $scale = 552 / $limit
    $shapes = @(
        for ($i = 0; $i -le 4; ++$i) {
            $x = 188 + $i * 138
            $tick = $i * $limit / 4
            "<path d='M$x 103V282' stroke='#23384a'/><text x='$x' y='95' text-anchor='middle'>$tick</text>"
        }
        $y = 127
        foreach ($id in $order) {
            $m = $rows[$id]
            $name = if ($m.mode -eq 'rtc') { 'WebRTC' } else { 'Pipe' }
            $color = if ($m.mode -eq 'rtc') { '#54dac2' } else { '#84bcff' }
            $p = $m.source_to_present_ms
            $a, $b, $c = foreach ($v in $p.p50, $p.p95, $p.p99) { [Math]::Round(188 + $scale * $v, 2) }
            "<text x='34' y='$($y+5)' fill='$color'>$name · $($m.target_fps) fps</text>"
            "<path d='M$a $y H$c' stroke='$color' stroke-width='4'/>"
            "<circle cx='$a' cy='$y' r='5' fill='#101c2a' stroke='$color' stroke-width='3'/>"
            "<circle cx='$b' cy='$y' r='7' fill='$color'/>"
            "<path d='M$c $($y-6)v12' stroke='$color' stroke-width='3'/>"
            $x = 815
            foreach ($v in $p.p50, $p.p95, $p.p99) {
                "<text x='$x' y='$($y+5)' text-anchor='end' fill='#eef6ff'>$([Math]::Round($v, 3))</text>"
                $x += 83
            }
            $y += 43
        }
        foreach ($tick in 0,25,50) {
            $y = [Math]::Round(502 - 136 * $tick / $limit, 2)
            $color = if ($tick -eq 50) { '#ffbc72' } else { '#334b61' }
            $label = if ($tick -eq 50) { $color } else { '#acc3d5' }
            "<path d='M80 $y H980' stroke='$color' stroke-dasharray='6 5'/><text x='55' y='$($y+5)' fill='$label' text-anchor='end'>$tick</text>"
        }
        $step = 900 / $fast.Count
        foreach ($s in $fast) {
            $x = [Math]::Round(80 + ($s.second - .9) * $step, 2)
            if ($s.distinct) {
                $h = [Math]::Round(136 * $s.source_p95_ms / $limit, 2)
                $color = if ($s.source_p95_ms -le 50) { '#54dac2' } else { '#ffbc72' }
                "<rect x='$x' y='$(502-$h)' width='$($step*.8)' height='$h' fill='$color'><title>$($s.second) s · $($s.distinct) 帧 · $($s.source_p95_ms) ms</title></rect>"
            } else {
                "<rect x='$x' y='496' width='$($step*.8)' height='6' fill='#ff897d'/>"
            }
        }
    )
    @"
<svg xmlns="http://www.w3.org/2000/svg" width="1024" height="558" viewBox="0 0 1024 558" role="img" aria-labelledby="title desc">
<title id="title">1080p 同机双进程视频延迟</title>
<desc id="desc">按像素编号配对源画布和接收窗口的 Present 调用。每组测量 $($fast.Count) 秒，单位为毫秒。</desc>
<rect width="1024" height="558" rx="12" fill="#101c2a"/>
<g fill="#acc3d5" font-size="16" font-family="Segoe UI, Microsoft YaHei, sans-serif">
<text x="34" y="46" font-size="22" fill="#edf5fb" font-weight="600">1080p / 源画布到 Viewer 提交</text>
<text x="980" y="46" text-anchor="end">每组 $($fast.Count) s  ·  单位 ms  ·  越低越好</text>
<g text-anchor="end"><text x="815" y="95">p50</text><text x="898" y="95">p95</text><text x="981" y="95">p99</text></g>
<path d="M34 296H990" stroke="#2b4154"/>
<text x="34" y="339" font-size="20" fill="#edf5fb" font-weight="600">WebRTC / 60 fps 每秒 p95</text>
<text x="980" y="339" text-anchor="end" fill="#ffbc72">目标 ≤ 50 ms</text>
$($shapes -join [Environment]::NewLine)
<text x="80" y="532">0 s</text><text x="980" y="532" text-anchor="end">$($fast.Count) s</text>
</g></svg>
"@ | Set-Content "$Directory/latency.svg" -Encoding utf8
    $links = foreach ($id in $order) {
        "<li>$id <a href='$id/timeline.csv'>逐帧记录</a> · <a href='$id/metrics.json'>详细指标</a></li>"
    }
    $fps = $rows.rtc60.fps
    $p95 = $rows.rtc60.capture_to_present_ms.p95
    @"
<!doctype html><html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>FluxStream · 硬件视频实测</title>
<style>body{margin:3em auto;background:#0c1521;color:#d8e6f1;max-width:1024px;padding:0 18px;font:16px/1.7 system-ui}
img{width:100%}a{color:#5de1c5}li{padding:3px 0}</style>
<h1>FluxStream / 同机硬件视频实测</h1>
<p>WebRTC 1080p60 每秒提交 $fps 个不同帧，采集到提交 p95 为 $p95 ms。图中从源窗口提交开始计时，含采集等待。</p>
<img src="latency.svg" alt="四档视频延迟分布与 WebRTC 逐秒 p95">
<p>每个点按像素帧号匹配。空心点、实心点和竖线依次表示 p50、p95、p99。下半图若出现红色短条，表示该秒没有新帧。</p>
<p><a href="summary.csv">四档汇总</a> · <a href="per-second.csv">每秒统计</a> · <a href="metrics.json">目标与实测</a></p>
<ul>$($links -join [Environment]::NewLine)</ul></html>
"@ | Set-Content "$Directory/report.html" -Encoding utf8
}
