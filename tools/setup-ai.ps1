#requires -Version 7.2
# Standalone SDK archives. No driver install, administrator rights or global PATH edits.
[CmdletBinding()]
param()

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$base = Join-Path (Split-Path -Parent $PSScriptRoot) 'out/tools/ai'
$null = New-Item -Type Directory -Force -Path $base
$cdn = 'https://developer.download.nvidia.com/compute'

function Install-AiArchive([string]$Name, [string]$Version, [string]$Sha256) {
    if ($Name -eq 'TensorRT') {
        $folder = "TensorRT-$Version"
        $url = "$cdn/machine-learning/tensorrt/10.13.3/zip/$folder.Windows.win10.cuda-12.9.zip"
    } else {
        $folder = "$Name-windows-x86_64-$Version-archive"
        $url = "$cdn/cuda/redist/$Name/windows-x86_64/$folder.zip"
    }
    $zip = Join-Path $base "$Name.zip"
    if (!(Test-Path -LiteralPath $zip)) {
        Write-Host "Fetching $folder"
        & curl.exe --fail --location --retry 3 --max-time 1800 --output "$zip.part" $url
        if ($LASTEXITCODE) { throw "Download failed for $folder" }
        if ((Get-FileHash -LiteralPath "$zip.part").Hash -ne $Sha256) { throw "Checksum mismatch for $folder" }
        Move-Item -LiteralPath "$zip.part" -Destination $zip
    } elseif ((Get-FileHash -LiteralPath $zip).Hash -ne $Sha256) {
        throw "Unexpected SHA-256 in $zip"
    }
    if (!(Test-Path -LiteralPath "$base/$folder")) {
        $stage = Join-Path $base ([guid]::NewGuid().ToString('N'))
        [IO.Compression.ZipFile]::ExtractToDirectory($zip, $stage)
        Move-Item -LiteralPath "$stage/$folder" -Destination "$base/$folder"
        [IO.Directory]::Delete($stage)
    }
    Write-Host "$folder ready"
}

# CUDA 12.8 Update 1 redistributables and TensorRT 10.13.3 for CUDA 12.
Install-AiArchive cuda_cudart 12.8.90 4a39058fd8519444a81cfc7ae055d136f48d1a31ffa41ae255b35b2edd61e13b
Install-AiArchive cuda_cccl 12.8.90 bd8548fa1ae82f92910bebc3079e14bd58c5a92aa64596d46bd610a478cb39d7
Install-AiArchive cuda_nvcc 12.8.93 9fdc70b4271ed9aad4d64cd7076a7d96ec36512d074b9995fe638de669197391
Install-AiArchive TensorRT 10.13.3.9 d7fd63dc111dc68bc7bdf3b0b494c669ed50315502b016ec3022ac7cb3ba0615
