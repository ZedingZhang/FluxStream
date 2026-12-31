#requires -Version 7.2
[CmdletBinding()]
param()
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if (!$IsWindows -or [Runtime.InteropServices.RuntimeInformation]::OSArchitecture -ne 'X64') {
    throw 'The pinned offline scoring tools require Windows x64.'
}

# The embedded Python distribution ignores PATH, PYTHONPATH and user packages.
# Install only the pinned binary wheels and the line recognizer, without pip.
$root = Split-Path -Parent $PSScriptRoot
$pin = (Get-Content -LiteralPath "$root/deps.lock.json" -Raw | ConvertFrom-Json).quality_windows_x64
$base = "$root/out/tools/quality"
$cache = "$base/cache"
$python = "$base/python"
$null = New-Item -Path $cache -ItemType Directory -Force
$stamp = "$python/installed.json"
$version = $pin | ConvertTo-Json -Depth 4 -Compress
$model = "$python/recognizer.onnx"
$modelHash = (Get-Content -LiteralPath "$root/presets/quality-baseline.json" -Raw | ConvertFrom-Json).model_sha256
$install = !(Test-Path -LiteralPath $stamp) -or (Get-Content -LiteralPath $stamp -Raw).Trim() -cne $version -or
    !(Test-Path -LiteralPath "$python/python.exe") -or !(Test-Path -LiteralPath $model) -or
    (Get-FileHash -LiteralPath $model).Hash -ne $modelHash
if ($install) {
    foreach ($item in $pin.psobject.Properties) {
        $url = $item.Value.url
        $digest = $item.Value.sha256
        $file = Join-Path $cache (Split-Path -Leaf $url)
        if (!(Test-Path -LiteralPath $file)) {
            Invoke-WebRequest -Uri $url -OutFile "$file.part" -TimeoutSec 300 -MaximumRetryCount 2
            if ((Get-FileHash -LiteralPath "$file.part").Hash -ne $digest) { throw "Invalid download $url" }
            Move-Item -LiteralPath "$file.part" -Destination $file
        }
        if ((Get-FileHash -LiteralPath $file).Hash -ne $digest) { throw "Unexpected hash for $file" }
        if ($item.Name -eq 'python') {
            [IO.Compression.ZipFile]::ExtractToDirectory($file, $python, $true)
        } elseif ($item.Name -eq 'rapidocr') {
            $archive = [IO.Compression.ZipFile]::OpenRead($file)
            try {
                $entry = $archive.GetEntry('rapidocr_onnxruntime/models/ch_PP-OCRv4_rec_infer.onnx')
                [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $model, $true)
            } finally { $archive.Dispose() }
        } else {
            [IO.Compression.ZipFile]::ExtractToDirectory($file, "$python/Lib/site-packages", $true)
        }
    }
    @('python312.zip', '.', 'Lib/site-packages') | Set-Content -LiteralPath "$python/python312._pth" -Encoding ascii
}
& "$python/python.exe" -B -X utf8 -c 'import cv2, numpy, onnxruntime, PIL, sys; print("Quality tools:", sys.version.split()[0], "OpenCV", cv2.__version__, "NumPy", numpy.__version__, "Pillow", PIL.__version__, "ONNX Runtime", onnxruntime.__version__)'
if ($LASTEXITCODE -or (Get-FileHash -LiteralPath $model).Hash -ne $modelHash) {
    throw 'The pinned quality tools could not be loaded.'
}
if ($install) { $version | Set-Content -LiteralPath $stamp -Encoding utf8 }
