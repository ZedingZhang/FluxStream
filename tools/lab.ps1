#requires -Version 7.2
[CmdletBinding()]
param(
    [ValidateSet('doctor', 'capture', 'encoder-probe', 'qp-check', 'local-video', 'rtc-smoke', 'rate-step', 'rtc-gpu', 'rtc-interaction', 'recovery', 'ai-overload', 'quality-baseline', 'quality-final', 'soak', 'startup-matrix', 'reference-check', 'reading-replay')] [string]$Case = 'doctor',
    [ValidateRange(15, 600)] [int]$Seconds = 180,
    [ValidateRange(10, 120)] [int]$ResizeCount = 10,
    [uint32]$Seed = 1337,
    [string]$Resume,
    [ValidateRange(1, 30)] [int]$Minutes = 30,
    [switch]$FirstAfterBoot
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
# ValidateSet accepts mixed case. Keep run IDs and JSON consistent with the offline readers.
$Case = $Case.ToLowerInvariant()
$root = Split-Path -Parent $PSScriptRoot
$preset = 'win-release'
$build = Join-Path $root "out/build/$preset"
$hostExe = Join-Path $build 'Host.exe'
$viewerExe = Join-Path $build 'Viewer.exe'

function Invoke-LabProcess([string]$File, [string[]]$Arguments, [int]$Timeout = 15, [string]$WorkingDir = $root) {
    $process = [Diagnostics.Process]::new()
    try {
        $start = $process.StartInfo
        $start.FileName = $File
        $start.WorkingDirectory = $WorkingDir
        $start.UseShellExecute = $false
        $start.CreateNoWindow = $true
        $start.RedirectStandardOutput = $start.RedirectStandardError = $true
        $start.StandardOutputEncoding = $start.StandardErrorEncoding = [Text.Encoding]::UTF8
        foreach ($arg in $Arguments) { $start.ArgumentList.Add($arg) }
        if (!$process.Start()) { throw "Cannot start $File" }
        $stdout = $process.StandardOutput.ReadToEndAsync()
        $stderr = $process.StandardError.ReadToEndAsync()
        if (!$process.WaitForExit($Timeout * 1000)) {
            $process.Kill()
            throw "$File exceeded $Timeout seconds"
        }
        if ($process.ExitCode -ne 0) { throw "$File exited $($process.ExitCode): $($stderr.Result)" }
        $stdout.Result.Trim()
    } finally {
        $process.Dispose()
    }
}

function Get-LabTool([string]$Name, [string]$Cached, [string]$Flag, [string[]]$Fallback) {
    $commands = Get-Command "$Name.exe" -CommandType Application -All -ErrorAction SilentlyContinue
    $paths = @($Cached) + @($commands | ForEach-Object Source) + @($Fallback)
    foreach ($candidate in $paths) {
        if (!$candidate -or $candidate -match '[/\\]Microsoft[/\\]WindowsApps[/\\]') { continue }
        $file = Get-Item -Path $candidate -ErrorAction SilentlyContinue | Select-Object -First 1
        if (!$file) { continue }
        $version = $file.VersionInfo.FileVersion
        if ($Flag) {
            try { $version = ((Invoke-LabProcess $file.FullName @($Flag) 5) -split '\r?\n')[0] }
            catch { Write-Warning $_.Exception.Message }
        }
        return @{ path = $file.FullName; version = $version }
    }
    return $null
}

function Get-LabFonts {
    Add-Type -AssemblyName PresentationCore
    foreach ($name in 'seguisb.ttf', 'msyh.ttc', 'consola.ttf') {
        $file = Join-Path $env:WINDIR "Fonts/$name"
        $font = [ordered]@{ file = $name; version = $null; sha256 = $null }
        if (Test-Path -LiteralPath $file) {
            $font.sha256 = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash
            $font.version = [Windows.Media.GlyphTypeface]::new([uri]$file).Version
        }
        $font
    }
}

function Test-LabLayout($Image, [string]$Name, [bool]$Narrow) {
    # Check the bottom color bar after both the canvas and preview aspect fits.
    $bitmap = [Windows.Media.Imaging.FormatConvertedBitmap]::new(
        $Image, [Windows.Media.PixelFormats]::Bgra32, $null, 0)
    $w, $h = $bitmap.PixelWidth, $bitmap.PixelHeight
    $scale = [Math]::Min($w / 1280, $h / 720)
    if ($Narrow) { $scale = [Math]::Min($w / 960, $h / 720) * 0.75 }
    $pixels = [byte[]]::new($w * $h * 4)
    $bitmap.CopyPixels($pixels, $w * 4, 0)
    $y = [int]($h / 2 + (691 - 360) * $scale)
    foreach ($index in 0, 2, 5) {
        $x = [int]($w / 2 + (141 + 30 * $index - 640) * $scale)
        $offset = ($y * $w + $x) * 4
        $b, $g, $r = $pixels[$offset..($offset + 2)]
        if (($index -eq 0 -and ($b -lt 210 -or $g -lt 210 -or $r -lt 210)) -or
            ($index -eq 2 -and ($b -lt 210 -or $g -lt 210 -or $r -gt 45)) -or
            ($index -eq 5 -and ($b -gt 45 -or $g -gt 45 -or $r -lt 210))) {
            throw "Color swatch $index missing or misplaced in $Name"
        }
    }
}

function Test-LabCapture([string]$Directory) {
    $summary = Get-Content -LiteralPath "$Directory/summary.json" -Raw | ConvertFrom-Json
    foreach ($key in 'frames','resizes','restores','restored_us','stale_presented','crc_errors','transition_blanks','elapsed_ms','overlap_frames','seed') {
        if ($summary.$key -isnot [long] -or $summary.$key -lt 0) { throw "Invalid summary field: $key" }
    }
    if ($summary.seed -ne $Seed -or $summary.resizes -ne $ResizeCount -or $summary.restores -lt 1 -or
        !$summary.overlap_frames -or $summary.stale_presented -or $summary.crc_errors) {
        throw "Capture checks failed: $($summary | ConvertTo-Json -Compress)"
    }
    $elapsed = $summary.elapsed_ms / 1000
    if ($elapsed -lt $Seconds * 0.95 -or $elapsed -gt $Seconds + 5 -or
        $summary.frames -lt 24 * [Math]::Max([double]$Seconds, $elapsed)) {
        throw "Invalid duration or rate: $($summary.frames) frames in $elapsed seconds"
    }
    $rows = @(Import-Csv -LiteralPath "$Directory/frames.csv")
    if ($rows.Count -ne $summary.frames) { throw 'Frame count disagrees with summary' }
    $previous = $epoch = $lastTime = $lastSource = -1
    $size = ''
    foreach ($row in $rows) {
        foreach ($key in 'frame','epoch','width','height','source_us','wgc_us','received_us','present_us') {
            if ($row.$key -notmatch '^\d+$') { throw "Invalid CSV field: $key" }
        }
        $number, $layout = [long]$row.frame, [int]$row.epoch
        $source, $received, $present = [long]$row.source_us, [long]$row.received_us, [long]$row.present_us
        $newSize = "$($row.width)x$($row.height)"
        $expectedSize = if ($layout % 2) { '960x720' } else { '1280x720' }
        if ($number -le $previous -or $layout -lt $epoch -or $layout -gt $epoch + 1 -or
            (($layout -ne $epoch) -ne ($size -ne $newSize)) -or
            $newSize -ne $expectedSize -or
            ($present -ge $summary.restored_us -and $source -lt $summary.restored_us) -or
            $source -lt $lastSource -or $source -gt $received -or $received -gt $present -or $present -lt $lastTime) {
            throw "Invalid frame, layout or timing at frame $number"
        }
        $previous, $epoch, $lastTime, $lastSource, $size = $number, $layout, $present, $source, $newSize
    }
    $span = ($lastTime - [long]$rows[0].present_us) / 1e6
    if ($epoch -ne $ResizeCount -or $span -lt 0.9 * $Seconds -or $span -gt $elapsed + 1 -or
        $summary.restored_us -le [long]$rows[0].present_us -or $lastSource -lt $summary.restored_us) {
        throw "Incomplete capture: last epoch $epoch, span $span s"
    }
    foreach ($name in 'preview','overlap','layout-96-wide','layout-96-narrow','layout-144-wide','layout-144-narrow') {
        $image = [Windows.Media.Imaging.BitmapFrame]::Create([uri]"$Directory/$name.png")
        if (!$image.PixelWidth -or !$image.PixelHeight) { throw "Invalid $name screenshot" }
        $narrow = $name -like '*-narrow'
        if ($name -in 'preview','overlap') {
            $text = if ($name -eq 'preview') { 'source' } else { 'overlap' }
            $header = Get-Content -LiteralPath "$Directory/$text.txt" -TotalCount 1
            if (!$header -or $header -notmatch '\bEPOCH (\d+)\b') { throw "Missing layout in $text.txt" }
            $narrow = [int]$Matches[1] % 2 -eq 1
        }
        Test-LabLayout $image $name $narrow
        if ($name -match '^layout-(\d+)-') {
            $scale = [int]$Matches[1] / 96
            if ($image.PixelWidth -ne 800 * $scale -or $image.PixelHeight -ne 450 * $scale) {
                throw "Unexpected preview size for $name"
            }
        }
    }
    # Percentiles use nearest rank on each matched frame, with no clock clamping.
    $delay = @($rows | ForEach-Object {
        ([long]$_.present_us - [long]$_.source_us) / 1000
    } | Sort-Object)
    $metrics = [ordered]@{
        fps = [Math]::Round($rows.Count / $elapsed, 3)
        source_to_preview_ms = [ordered]@{
            p50 = $delay[[Math]::Ceiling($rows.Count * 0.50) - 1]
            p95 = $delay[[Math]::Ceiling($rows.Count * 0.95) - 1]
            p99 = $delay[[Math]::Ceiling($rows.Count * 0.99) - 1]
        }
    }
    $metrics | ConvertTo-Json | Set-Content -LiteralPath "$Directory/metrics.json" -Encoding utf8
    Write-Host "Capture passed: $($rows.Count) frames in $elapsed s, $($metrics.fps) fps, $Directory/preview.png"
}

if ($Case -ne 'reference-check' -and !(Test-Path -LiteralPath $hostExe)) { throw "Build $preset first. Missing $hostExe" }
if ($Case -ne 'startup-matrix' -and $FirstAfterBoot) { throw '-FirstAfterBoot is only valid for startup-matrix.' }
if ($Case -ne 'soak' -and $PSBoundParameters.ContainsKey('Minutes')) { throw '-Minutes is only valid for soak.' }
if ($Case -eq 'rtc-gpu') {
    if ($PSBoundParameters.ContainsKey('ResizeCount') -or $Seed -ne 1337) {
        throw 'rtc-gpu uses a fixed 1080p canvas with seed 1337. Only -Seconds can be changed.'
    }
    if (!$PSBoundParameters.ContainsKey('Seconds')) { $Seconds = 30 }
}
if ($Case -in 'rtc-smoke','rate-step','rtc-interaction','recovery','ai-overload','quality-baseline','quality-final','soak','startup-matrix','reference-check','reading-replay' -and ($PSBoundParameters.ContainsKey('ResizeCount') -or
    $PSBoundParameters.ContainsKey('Seconds') -or $PSBoundParameters.ContainsKey('Seed'))) {
    throw "$Case uses a fixed sequence. Omit -Seconds, -ResizeCount and -Seed."
}
if ($Case -eq 'local-video' -and (!(Test-Path -LiteralPath $viewerExe) -or
    $PSBoundParameters.ContainsKey('ResizeCount'))) {
    throw 'Local video requires Viewer.exe and fixed dimensions. Omit -ResizeCount.'
}
if ($Case -in 'encoder-probe','qp-check' -and
    ($PSBoundParameters.ContainsKey('Seconds') -or $PSBoundParameters.ContainsKey('ResizeCount'))) {
    throw '-Seconds and -ResizeCount are capture-only options. Video cases have a fixed test sequence.'
}
$runId = '{0:yyyyMMdd-HHmmss}-{1}-{2}' -f [datetime]::UtcNow, $Case, [guid]::NewGuid().ToString('N')
if ($Resume) {
    if ($Case -ne 'quality-final' -or $Resume -cnotmatch '^\d{8}-\d{6}-quality-final-[0-9a-f]{32}\z') {
        throw 'Use -Resume with a quality-final run ID.'
    }
    $runId = $Resume
    $runDir = (Get-Item -LiteralPath "$root/runs/$runId").FullName
} else {
    $runDir = (New-Item -ItemType Directory -Path "$root/runs/$runId").FullName
}
Write-Host "Run directory: $runDir"

if ($Case -eq 'reference-check') {
    # Use the pinned CPU runtime. Its isolated Python ignores PYTHONPATH and the working directory.
    & "$PSScriptRoot/setup-quality.ps1"
    $entry = "import runpy, sys; sys.path.insert(0, sys.argv.pop(1)); runpy.run_module('ml.reference', run_name='__main__')"
    & "$root/out/tools/quality/python/python.exe" -B -X utf8 -u -c $entry $root $runDir
    if ($LASTEXITCODE) { throw "Reference check failed. See $runDir" }
    return
}

# Inspect the build cache as data. Never source a machine-local environment script.
$cache = @{}
if (Test-Path -LiteralPath "$build/CMakeCache.txt") {
    foreach ($line in Get-Content -LiteralPath "$build/CMakeCache.txt") {
        if ($line -match '^(CMAKE_\w+|FLUXSTREAM_RTC|FLUXSTREAM_TENSORRT):\w+=(.*)$') { $cache[$Matches[1]] = $Matches[2] }
    }
}
$dependencies = Get-Content -LiteralPath "$root/deps.lock.json" -Raw | ConvertFrom-Json
$videoBin = "$root/out/tools/ffmpeg-$($dependencies.ffmpeg.version)-essentials_build/bin"
$qualityPython = ''
if ($Case -in 'quality-final','soak','startup-matrix','reading-replay') {
    $qualityPython = if ($env:FLUXSTREAM_PYTHON) { (Resolve-Path -LiteralPath $env:FLUXSTREAM_PYTHON).Path }
        elseif (Test-Path "$root/.venv/Scripts/python.exe") { "$root/.venv/Scripts/python.exe" }
        elseif (Test-Path "$root/out/tools/ml/venv/Scripts/python.exe") { "$root/out/tools/ml/venv/Scripts/python.exe" }
        elseif ($Case -in 'quality-final','reading-replay') { throw 'Set FLUXSTREAM_PYTHON to the project ML environment.' }
        else { '' } # The soak and startup verifiers can also run with system Python.
}
if ($Case -in 'quality-baseline','quality-final') {
    if ($Case -eq 'quality-baseline') { $qualityPython = "$root/out/tools/quality/python/python.exe" }
    & "$PSScriptRoot/setup-quality.ps1"
}
if ($Case -in 'quality-baseline','quality-final','reading-replay' -and !(Test-Path -LiteralPath "$videoBin/ffmpeg.exe")) {
    & "$PSScriptRoot/setup-video.ps1"
}
$tools = [ordered]@{
    msvc   = Get-LabTool cl $cache['CMAKE_CXX_COMPILER']
    sdk_rc = Get-LabTool rc $cache['CMAKE_RC_COMPILER']
    cmake  = Get-LabTool cmake $cache['CMAKE_COMMAND']
    ninja  = Get-LabTool ninja $cache['CMAKE_MAKE_PROGRAM'] '--version'
    python = Get-LabTool python $qualityPython -Flag '--version' -Fallback @(
        "$env:LOCALAPPDATA/Programs/Python/Python*/python.exe", "$env:ProgramFiles/Python*/python.exe")
    ffmpeg = Get-LabTool ffmpeg "$videoBin/ffmpeg.exe" -Flag '-version' -Fallback @(
        "$env:SystemDrive/ffmpeg/bin/ffmpeg.exe", "$env:ProgramFiles/ffmpeg/bin/ffmpeg.exe")
    ffprobe = Get-LabTool ffprobe "$videoBin/ffprobe.exe" -Flag '-version' -Fallback @(
        "$env:SystemDrive/ffmpeg/bin/ffprobe.exe", "$env:ProgramFiles/ffmpeg/bin/ffprobe.exe")
    nvcc   = Get-LabTool nvcc -Fallback @("$env:ProgramFiles/NVIDIA GPU Computing Toolkit/CUDA/v*/bin/nvcc.exe")
    git    = Get-LabTool git -Flag '--version'
}
$git = @{ revision = $null; dirty = $null }
if ($tools.git -and (Test-Path -LiteralPath "$root/.git")) {
    $git.revision = Invoke-LabProcess $tools.git.path @('rev-parse', 'HEAD')
    $git.dirty = [bool](Invoke-LabProcess $tools.git.path @('status', '--porcelain'))
}
if ($Case -in 'soak','startup-matrix') {
    if (!$tools.python) { throw 'Set FLUXSTREAM_PYTHON to a Python 3.10+ executable.' }
    $reportPython = $tools.python.path
}
$gpu = Invoke-LabProcess $hostExe @('--diagnose') | ConvertFrom-Json
$manifest = [ordered]@{
    run_id = $runId; case = $Case; seed = $Seed
    seconds = switch ($Case) { 'capture' { $Seconds } 'encoder-probe' { 10 } 'qp-check' { 4 } 'local-video' { $Seconds } 'rtc-gpu' { $Seconds } 'quality-baseline' { 120 } 'quality-final' { 120 } 'soak' { $Minutes * 60 } }
    resize_count = if ($Case -eq 'capture') { $ResizeCount } else { 0 }
    preset = $preset; build_type = $cache['CMAKE_BUILD_TYPE']; git = $git
    host_sha256 = (Get-FileHash -LiteralPath $hostExe).Hash
    viewer_sha256 = if (Test-Path -LiteralPath $viewerExe) { (Get-FileHash -LiteralPath $viewerExe).Hash }
    free_bytes = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($root)).AvailableFreeSpace
    os = Get-CimInstance Win32_OperatingSystem | Select-Object Caption, Version, BuildNumber, OSArchitecture
    graphics_drivers = @(Get-CimInstance Win32_VideoController | Select-Object Name, DriverVersion)
    gpu = $gpu; fonts = @(Get-LabFonts); tools = $tools
    dependencies = $dependencies
}
if ($Case -in 'rtc-smoke','rate-step','rtc-gpu','rtc-interaction','recovery','ai-overload','quality-final','soak','startup-matrix','reading-replay') {
    $bridge = Join-Path $build 'flux_rtc.dll'
    if ($cache['FLUXSTREAM_RTC'] -ne 'ON' -or !(Test-Path -LiteralPath $bridge) -or !$manifest.viewer_sha256) {
        throw 'Rebuild Host and Viewer with FLUXSTREAM_RTC enabled.'
    }
    $manifest.trials = switch ($Case) { 'rate-step' { 1 } 'rtc-smoke' { 10 } 'rtc-gpu' { 4 } 'rtc-interaction' { 2 } 'recovery' { 13 } 'ai-overload' { 4 } 'quality-final' { 3 } 'soak' { 2 } 'startup-matrix' { 40 } }
    $manifest.session_report = 3
    $manifest.bridge_sha256 = (Get-FileHash -LiteralPath $bridge).Hash
    $manifest.compile_flags = @($cache['CMAKE_CXX_FLAGS'], $cache['CMAKE_CXX_FLAGS_RELEASE'])
    $manifest.bridge_build_sha256 = (Get-FileHash -LiteralPath "$root/rtc_bridge/BUILD.gn").Hash
    $tools.gn = @{ revision = $dependencies.webrtc.gn_revision }
    $tools.clang = @{ version = $dependencies.webrtc_sdk.clang_version }
    foreach ($tool in $tools.Values) { if ($tool) { $tool.Remove('path') } }
}
if ($Case -in 'recovery','ai-overload','quality-final','soak','startup-matrix','reading-replay') {
    $plan = "$root/out/models/text-roi-v1/text-roi.plan"
    $plugin = "$build/ai/flux_ai.dll"
    if ($cache['FLUXSTREAM_TENSORRT'] -ne 'ON' -or !(Test-Path $plan) -or !(Test-Path $plugin)) {
        throw 'Enable FLUXSTREAM_TENSORRT and run python -m ml.export out/models/text-roi-v1 first.'
    }
    $manifest.plan_sha256 = (Get-FileHash -LiteralPath $plan).Hash
    $manifest.plugin_sha256 = (Get-FileHash -LiteralPath $plugin).Hash
}
if ($Case -eq 'quality-baseline') {
    $manifest.trials = 3
    foreach ($tool in $tools.Values) { if ($tool) { $tool.Remove('path') } }
}
if ($Case -in 'recovery','quality-final','soak','startup-matrix','reading-replay') {
    $model = Get-Content -Raw "$root/out/models/text-roi-v1/metrics.json" | ConvertFrom-Json
    if (!$model.passed -or $manifest.plan_sha256 -ne $model.sha256.'text-roi.plan') { throw 'Unexpected TensorRT plan' }
}
if ($Case -in 'recovery','ai-overload','rtc-interaction','soak','startup-matrix','reading-replay') {
    . "$PSScriptRoot/startup-matrix.ps1"
    if ($Case -eq 'startup-matrix') { Set-StartupManifest }
}
if ($Case -in 'quality-final','soak','reading-replay') {
    $manifest.warmup_seconds = 30
    if ($Case -eq 'soak') { $manifest.gpu_sample_clock = 'receipt_qpc' }
    $manifest.live = if ($Case -eq 'soak') {
        @{ fps = 60; budget_mbps = 8; ai = 'apply'; reconnect_seconds = 8 }
    } elseif ($Case -eq 'reading-replay') {
        $replayExe = "$build/quality_replay.exe"
        $manifest.replay_sha256 = (Get-FileHash -LiteralPath $replayExe).Hash
        $manifest.trials = 3
        $manifest.seconds = 120
        $manifest.reading = @{ split = 'dev'; fps = 30; lead = 180; warm = 900; frames = 3600; samples = 380
                               budget_bps = 2000000; modes = @('off','apply'); calibration_limit = 8 }
        @{ fps = 60; ai = 'apply'; baseline_seconds = 120; step_mbps = @(8,2,4); step_seconds = 8; vbv_frames = @(2,1) }
    } else {
        @{ fps = @(30,60); budget_mbps = @(2,8); modes = @('off','observe','apply'); step_mbps = @(8,2,4); step_seconds = 8 }
    }
    $manifest.gpu_id = (& nvidia-smi --query-gpu=name --format=csv,noheader -i 0).Trim()
    $manifest.driver = (& nvidia-smi --query-gpu=driver_version --format=csv,noheader -i 0).Trim()
    $manifest.cpu = (Get-CimInstance Win32_Processor | Select-Object -First 1).Name.Trim()
    if ($gpu.adapter_name -ne $manifest.gpu_id) { throw 'GPU 0 does not match Host' }
}
if ($Resume) {
    $previous = Get-Content -LiteralPath "$runDir/manifest.json" -Raw | ConvertFrom-Json
    foreach ($key in 'run_id','case','preset','host_sha256','viewer_sha256','bridge_sha256','plan_sha256','plugin_sha256','driver','gpu_id','cpu','seconds','warmup_seconds','seed') {
        if ($manifest[$key] -ne $previous.$key) { throw "Cannot resume after $key changed" }
    }
} else {
    $manifest | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath "$runDir/manifest.json" -Encoding utf8
}
Write-Host "GPU: $($gpu | ConvertTo-Json -Compress)"
if ($Case -in 'rtc-smoke','rate-step','rtc-gpu','rtc-interaction','recovery','ai-overload','quality-final','soak','startup-matrix','reading-replay') {
    . "$PSScriptRoot/local-video.ps1"
    . "$PSScriptRoot/rtc-smoke.ps1"
    if ($Case -in 'rtc-gpu','rtc-interaction','recovery','ai-overload','quality-final','soak','startup-matrix','reading-replay') {
        if (!$gpu.wgc_supported -or !$gpu.d3d11va_h264_nv12) { throw 'WGC or D3D11 H.264 NV12 unavailable' }
    }
    if ($Case -eq 'startup-matrix') {
        . "$PSScriptRoot/rtc-gpu.ps1"
        Push-Location $root
        try { Invoke-StartupMatrix $reportPython } finally { Pop-Location }
    } elseif ($Case -eq 'soak') {
        . "$PSScriptRoot/rtc-gpu.ps1"
        . "$PSScriptRoot/soak.ps1"
        Push-Location $root
        try { Invoke-Soak $reportPython } finally { Pop-Location }
    } elseif ($Case -in 'quality-final','reading-replay') {
        . "$PSScriptRoot/rate-step.ps1"
        . "$PSScriptRoot/rtc-gpu.ps1"
        . "$PSScriptRoot/quality-final.ps1"
        Push-Location $root
        try {
            if ($Case -eq 'reading-replay') {
                . "$PSScriptRoot/quality-replay.ps1"
                . "$PSScriptRoot/reading-replay.ps1"
                Invoke-ReadingReplay
            } else { Invoke-FinalBenchmark }
        } finally { Pop-Location }
    } elseif ($Case -eq 'recovery') {
        . "$PSScriptRoot/rtc-interaction.ps1"
        . "$PSScriptRoot/reconnect.ps1"
        . "$PSScriptRoot/recovery.ps1"
        Invoke-Recovery
    } elseif ($Case -eq 'ai-overload') {
        . "$PSScriptRoot/rate-step.ps1"
        . "$PSScriptRoot/ai-overload.ps1"
        Invoke-AiOverload
    } elseif ($Case -eq 'rtc-interaction') {
        . "$PSScriptRoot/rtc-interaction.ps1"
        Invoke-RtcInteraction
    } elseif ($Case -eq 'rtc-gpu') {
        . "$PSScriptRoot/rtc-gpu.ps1"
        Invoke-GpuRuns
    } elseif ($Case -eq 'rate-step') {
        . "$PSScriptRoot/rate-step.ps1"
        Invoke-RateStep
    } else {
        Invoke-RtcSmoke
    }
} elseif ($Case -eq 'quality-baseline') {
    & $qualityPython -B -X utf8 -u "$PSScriptRoot/quality/baseline.py" `
        --run $runDir --host $hostExe --ffmpeg "$videoBin/ffmpeg.exe"
    if ($LASTEXITCODE) { throw "Quality baseline failed. Inspect $runDir" }
    & $qualityPython -B -X utf8 "$PSScriptRoot/quality/report.py" $runDir
    if ($LASTEXITCODE) { throw "Quality report failed. Inspect $runDir" }
    $metrics = Get-Content -LiteralPath "$runDir/metrics.json" -Raw | ConvertFrom-Json
    if ($metrics.route -eq 'inconclusive') { throw "Quality comparison inconclusive. See $runDir/report.html" }
    Write-Host "Quality baseline passed ($($metrics.route)). See $runDir/report.html"
} elseif ($Case -eq 'capture') {
    if (!$gpu.wgc_supported) { throw 'Windows Graphics Capture unavailable' }
    Invoke-LabProcess $hostExe @('--capture-test', $Seconds, $runDir, $Seed, $ResizeCount) ($Seconds + 30)
    Test-LabCapture $runDir
} elseif ($Case -eq 'local-video') {
    if (!$gpu.wgc_supported -or !$gpu.d3d11va_h264_nv12) { throw 'WGC or D3D11 H.264 NV12 unavailable' }
    . "$PSScriptRoot/local-video.ps1"
    Invoke-LocalVideo
} elseif ($Case -in 'encoder-probe','qp-check') {
    if (!$tools.ffmpeg -or !$tools.ffprobe) { throw 'Run pwsh -File tools/setup-video.ps1 first.' }
    . "$PSScriptRoot/video-lab.ps1"
    Invoke-LabProcess $hostExe @("--$Case", $runDir, $Seed) 120
    if ($Case -eq 'encoder-probe') { Test-EncoderProbe } else { Test-QpExperiment }
}
