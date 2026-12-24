#Requires -Version 5.1
param(
    [Parameter(Mandatory)][string]$RuntimeDirectory,
    [Parameter(Mandatory)][string]$PackageDirectory,
    [string]$OptionsDirectory,
    [string]$AmdRuntimeDirectory
)

$ErrorActionPreference = 'Stop'
# A release uses the same prepared dependency as an ordinary build. Keep the
# optional archive beside the main ZIP, never inside the application directory.
$files = @(@{ Name = 'nvngx_dlssnr.dll'; Directory = $PackageDirectory })
if ($OptionsDirectory) {
    $files += @{ Name = 'DLSSNR-DLL-Options.zip'; Directory = $OptionsDirectory }
}

# Check every source before replacing any destination. The runtime directory
# remains overridable for developer builds; hashes verify copy integrity.
foreach ($file in $files) {
    $file.Source = [IO.Path]::GetFullPath((Join-Path $RuntimeDirectory $file.Name))
    if (!(Test-Path -LiteralPath $file.Source -PathType Leaf)) {
        throw "Missing DLSSNR distribution input: $($file.Source). See docs/experimental/RELEASE-WORKFLOW.md."
    }
    $file.Hash = (Get-FileHash -LiteralPath $file.Source -Algorithm SHA256).Hash
}
foreach ($file in $files) {
    New-Item -ItemType Directory -Path $file.Directory -Force | Out-Null
    $destination = [IO.Path]::GetFullPath((Join-Path $file.Directory $file.Name))
    if ($destination -ine $file.Source) {
        Copy-Item -LiteralPath $file.Source -Destination $destination -Force
    }
    if ((Get-FileHash -LiteralPath $destination -Algorithm SHA256).Hash -ne $file.Hash) {
        throw "DLSSNR distribution copy mismatch: $destination"
    }
}

if ($AmdRuntimeDirectory) {
    $amdSource = [IO.Path]::GetFullPath($AmdRuntimeDirectory)
    if (!(Test-Path -LiteralPath $amdSource -PathType Container)) {
        throw "Missing AMD DLSSNR Preview runtime directory: $amdSource"
    }
    $requiredAmdFiles = @(
        'dlssnr_core.dll',
        'dlssnr_extract_model.exe',
        'LICENSE-DLSSNR-AMD.txt',
        'shaders\shader-constants.txt',
        'aco\rdna4\shell-aliases.txt',
        'aco\rdna3\shell-aliases.txt'
    )
    foreach ($rel in $requiredAmdFiles) {
        $p = Join-Path $amdSource $rel
        if (!(Test-Path -LiteralPath $p -PathType Leaf)) {
            throw "Incomplete AMD DLSSNR Preview runtime; missing: $p"
        }
    }
    foreach ($dirRel in @('aco\rdna4\records', 'aco\rdna3\records')) {
        $dp = Join-Path $amdSource $dirRel
        if (!(Test-Path -LiteralPath $dp -PathType Container)) {
            throw "Incomplete AMD DLSSNR Preview runtime; missing directory: $dp"
        }
    }
    $unexpectedWeights = @(Get-ChildItem -LiteralPath $amdSource -Filter '*.bin' -File -Recurse)
    if ($unexpectedWeights.Count -gt 0) {
        throw "AMD DLSSNR Preview runtime must not bundle .bin model weights: $($unexpectedWeights[0].FullName)"
    }

    $amdDest = [IO.Path]::GetFullPath((Join-Path $PackageDirectory 'dlssnr-amd'))
    if ($amdDest -ine $amdSource) {
        if (Test-Path -LiteralPath $amdDest) {
            Remove-Item -LiteralPath $amdDest -Recurse -Force
        }
        Copy-Item -LiteralPath $amdSource -Destination $amdDest -Recurse -Force
    }
    foreach ($binName in @('dlssnr_core.dll', 'dlssnr_extract_model.exe')) {
        $srcHash = (Get-FileHash -LiteralPath (Join-Path $amdSource $binName) -Algorithm SHA256).Hash
        $dstHash = (Get-FileHash -LiteralPath (Join-Path $amdDest $binName) -Algorithm SHA256).Hash
        if ($srcHash -ne $dstHash) {
            throw "AMD DLSSNR Preview copy mismatch: $(Join-Path $amdDest $binName)"
        }
    }
    Write-Host "AMD DLSSNR Preview runtime copied and verified: $amdDest"
}

Write-Host "DLSSNR distribution inputs copied and verified."
