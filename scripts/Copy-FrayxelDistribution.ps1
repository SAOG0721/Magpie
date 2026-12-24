#Requires -Version 5.1
param(
    [Parameter(Mandatory)][string]$RuntimeDirectory,
    [Parameter(Mandatory)][string]$PackageDirectory
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$runtimeRoot = [System.IO.Path]::GetFullPath($RuntimeDirectory)
$packageRoot = [System.IO.Path]::GetFullPath($PackageDirectory)

if (!(Test-Path -LiteralPath $runtimeRoot -PathType Container)) {
    throw "Missing Frayxel FG runtime directory: $runtimeRoot"
}

$files = @(
    @{ Name = 'frayxel_gpu.dll'; CheckVersion = $true },
    @{ Name = 'LICENSE-FRAYXEL.txt'; CheckVersion = $false }
)

foreach ($file in $files) {
    $sourcePath = [System.IO.Path]::GetFullPath((Join-Path $runtimeRoot $file.Name))
    if (!(Test-Path -LiteralPath $sourcePath -PathType Leaf)) {
        throw "Missing Frayxel FG distribution input: $sourcePath"
    }
    if ($file.CheckVersion) {
        $vi = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($sourcePath)
        $numericOk = ($vi.FileMajorPart -eq 0 -and $vi.FileMinorPart -eq 8 -and $vi.FileBuildPart -eq 3 -and $vi.FilePrivatePart -eq 0)
        $stringOk = ($vi.FileVersion -in @('0.8.3', '0.8.3.0'))
        if (!$numericOk -or !$stringOk) {
            throw "Unexpected $($file.Name) version (numeric=$($vi.FileMajorPart).$($vi.FileMinorPart).$($vi.FileBuildPart).$($vi.FilePrivatePart), string='$($vi.FileVersion)'; expected 0.8.3.0 / '0.8.3') at $sourcePath"
        }
    } else {
        $licenseText = Get-Content -LiteralPath $sourcePath -Raw -Encoding UTF8
        if ($licenseText -notmatch 'MIT License' -or $licenseText -notmatch 'shiquc') {
            throw "Frayxel MIT license notice appears incomplete: $sourcePath"
        }
    }
    $file.Source = $sourcePath
    $file.Hash = (Get-FileHash -LiteralPath $sourcePath -Algorithm SHA256).Hash
}

New-Item -ItemType Directory -Path $packageRoot -Force | Out-Null
foreach ($file in $files) {
    $destination = [System.IO.Path]::GetFullPath((Join-Path $packageRoot $file.Name))
    if ($destination -ine $file.Source) {
        Copy-Item -LiteralPath $file.Source -Destination $destination -Force
    }
    if ((Get-FileHash -LiteralPath $destination -Algorithm SHA256).Hash -ne $file.Hash) {
        throw "Frayxel FG distribution copy mismatch: $destination"
    }
}

Write-Host "Frayxel FG distribution inputs copied and verified: $packageRoot"
