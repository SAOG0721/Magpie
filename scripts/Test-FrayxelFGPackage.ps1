#Requires -Version 5.1
param(
    [Parameter(Mandatory)][string]$PackageDirectory,
    [string]$ExpectedDllSha256 = 'B94F3DACC6081A7702DE9B7ACDB299A7154094899E7B0A6461B199434CB59DE2',
    [uint32]$ExpectedRuntimeVersion = 0x00080003,
    [switch]$SkipHashPin
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Read-PeMetadata([string]$Path) {
    $bytes = [System.IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -lt 0x100 -or $bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) {
        throw "Not a valid PE file: $Path"
    }
    $peOff = [System.BitConverter]::ToInt32($bytes, 0x3C)
    if ($peOff -le 0 -or ($peOff + 264) -gt $bytes.Length -or
        $bytes[$peOff] -ne 0x50 -or $bytes[$peOff + 1] -ne 0x45 -or
        $bytes[$peOff + 2] -ne 0 -or $bytes[$peOff + 3] -ne 0) {
        throw "Invalid PE header signature: $Path"
    }
    $coffOff = $peOff + 4
    $machine = [System.BitConverter]::ToUInt16($bytes, $coffOff)
    $numSec = [System.BitConverter]::ToUInt16($bytes, $coffOff + 2)
    $optSize = [System.BitConverter]::ToUInt16($bytes, $coffOff + 16)
    $optOff = $coffOff + 20
    $magic = [System.BitConverter]::ToUInt16($bytes, $optOff)
    if ($machine -ne 0x8664 -or $magic -ne 0x20B) {
        throw "Expected PE32+ x64 DLL (machine=0x$($machine.ToString('X')), magic=0x$($magic.ToString('X'))): $Path"
    }

    $ddOff = $optOff + 112
    $expRva = [System.BitConverter]::ToUInt32($bytes, $ddOff)
    $impRva = [System.BitConverter]::ToUInt32($bytes, $ddOff + 8)

    $secOff = $optOff + $optSize
    $sections = New-Object System.Collections.Generic.List[object]
    for ($i = 0; $i -lt $numSec; ++$i) {
        $s = $secOff + $i * 40
        $sections.Add([pscustomobject]@{
            VirtualAddress = [System.BitConverter]::ToUInt32($bytes, $s + 12)
            SizeOfRawData  = [System.BitConverter]::ToUInt32($bytes, $s + 16)
            PointerToRaw   = [System.BitConverter]::ToUInt32($bytes, $s + 20)
        })
    }

    $rvaToOff = {
        param([uint32]$Rva)
        foreach ($sec in $sections) {
            if ($Rva -ge $sec.VirtualAddress -and $Rva -lt ($sec.VirtualAddress + $sec.SizeOfRawData)) {
                return [int]($sec.PointerToRaw + ($Rva - $sec.VirtualAddress))
            }
        }
        return -1
    }
    $readCStr = {
        param([int]$Offset)
        if ($Offset -lt 0 -or $Offset -ge $bytes.Length) { return '' }
        $end = $Offset
        while ($end -lt $bytes.Length -and $bytes[$end] -ne 0) { ++$end }
        return [System.Text.Encoding]::ASCII.GetString($bytes, $Offset, $end - $Offset)
    }

    $exports = New-Object System.Collections.Generic.List[string]
    if ($expRva -ne 0) {
        $eo = & $rvaToOff $expRva
        if ($eo -ge 0) {
            $numNames = [System.BitConverter]::ToUInt32($bytes, $eo + 24)
            $namesRva = [System.BitConverter]::ToUInt32($bytes, $eo + 32)
            $namesOff = & $rvaToOff $namesRva
            for ($i = 0; $i -lt $numNames; ++$i) {
                $nrva = [System.BitConverter]::ToUInt32($bytes, $namesOff + $i * 4)
                $exports.Add((& $readCStr (& $rvaToOff $nrva)))
            }
        }
    }

    $imports = New-Object System.Collections.Generic.List[string]
    if ($impRva -ne 0) {
        $io = & $rvaToOff $impRva
        while ($io -ge 0 -and ($io + 20) -le $bytes.Length) {
            $nameRva = [System.BitConverter]::ToUInt32($bytes, $io + 12)
            if ($nameRva -eq 0) { break }
            $imports.Add((& $readCStr (& $rvaToOff $nameRva)))
            $io += 20
        }
    }

    return [pscustomobject]@{
        Exports = @($exports)
        Imports = @($imports)
    }
}

function Invoke-FrayxelGetVersion([string]$DllPath) {
    if (!('FrayxelVersionProbe' -as [type])) {
        Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class FrayxelVersionProbe {
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate uint GetVersionDelegate();

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr LoadLibraryExW(string lpFileName, IntPtr hFile, uint dwFlags);

    [DllImport("kernel32.dll", CharSet = CharSet.Ansi, SetLastError = true)]
    private static extern IntPtr GetProcAddress(IntPtr hModule, string procName);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool FreeLibrary(IntPtr hModule);

    public static uint Query(string path) {
        // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR (0x100) | LOAD_LIBRARY_SEARCH_SYSTEM32 (0x800)
        IntPtr mod = LoadLibraryExW(path, IntPtr.Zero, 0x00000900u);
        if (mod == IntPtr.Zero) {
            throw new InvalidOperationException("LoadLibraryExW failed with Win32 error " + Marshal.GetLastWin32Error());
        }
        try {
            IntPtr proc = GetProcAddress(mod, "fxGetVersion");
            if (proc == IntPtr.Zero) {
                throw new InvalidOperationException("Export fxGetVersion not found.");
            }
            var fn = (GetVersionDelegate)Marshal.GetDelegateForFunctionPointer(proc, typeof(GetVersionDelegate));
            return fn();
        } finally {
            FreeLibrary(mod);
        }
    }
}
"@
    }
    return [FrayxelVersionProbe]::Query($DllPath)
}

function Assert-HlslRangeParam([string]$Marker, [string]$Name, [int]$Default, [int]$Min, [int]$Max) {
    $m = [regex]::Match($Marker, "(?s)//!PARAMETER((?:(?!//!PARAMETER).)*)int\s+$Name\s*;")
    if (!$m.Success -or
        $m.Groups[1].Value -notmatch "(?m)^//!DEFAULT\s+$Default\r?$" -or
        $m.Groups[1].Value -notmatch "(?m)^//!MIN\s+$Min\r?$" -or
        $m.Groups[1].Value -notmatch "(?m)^//!MAX\s+$Max\r?$") {
        throw "FrayxelFG marker parameter '$Name' does not match contract (DEFAULT $Default, MIN $Min, MAX $Max)."
    }
}

function Assert-HlslChoiceParam([string]$Marker, [string]$Name, [int]$Default, [int]$OptionCount) {
    $m = [regex]::Match($Marker, "(?s)//!PARAMETER((?:(?!//!PARAMETER).)*)int\s+$Name\s*;")
    if (!$m.Success -or $m.Groups[1].Value -notmatch "(?m)^//!DEFAULT\s+$Default\r?$") {
        throw "FrayxelFG marker choice parameter '$Name' does not match contract (DEFAULT $Default)."
    }
    for ($i = 0; $i -lt $OptionCount; ++$i) {
        if ($m.Groups[1].Value -notmatch "(?m)^//!OPTION\s+$i\s+\S") {
            throw "FrayxelFG marker choice parameter '$Name' is missing //!OPTION $i."
        }
    }
    if ($m.Groups[1].Value -match "(?m)^//!OPTION\s+$OptionCount\b") {
        throw "FrayxelFG marker choice parameter '$Name' has unexpected extra option $OptionCount."
    }
}

$packageRoot = [System.IO.Path]::GetFullPath($PackageDirectory)
$dllPath = Join-Path $packageRoot 'frayxel_gpu.dll'
$licensePath = Join-Path $packageRoot 'LICENSE-FRAYXEL.txt'
$markerPath = Join-Path $packageRoot 'effects\FrayxelFG\Frayxel_FrameGeneration.hlsl'

foreach ($required in @($dllPath, $licensePath, $markerPath)) {
    if (!(Test-Path -LiteralPath $required -PathType Leaf)) {
        throw "FrayxelFG package is missing $([System.IO.Path]::GetFileName($required)) ($required)"
    }
}

$actualHash = (Get-FileHash -LiteralPath $dllPath -Algorithm SHA256).Hash
if (!$SkipHashPin -and $ExpectedDllSha256 -and $actualHash -ne $ExpectedDllSha256) {
    throw "FrayxelFG frayxel_gpu.dll SHA-256 mismatch: got $actualHash, expected $ExpectedDllSha256. Re-verify ABI/parity before updating the pin."
}

$verInfo = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($dllPath)
$numericVersion = "$($verInfo.FileMajorPart).$($verInfo.FileMinorPart).$($verInfo.FileBuildPart).$($verInfo.FilePrivatePart)"
if ($numericVersion -ne '0.8.3.0' -or
    $verInfo.FileVersion -notin @('0.8.3', '0.8.3.0') -or
    $verInfo.ProductVersion -notin @('0.8.3', '0.8.3.0')) {
    throw "FrayxelFG frayxel_gpu.dll version metadata mismatch: numeric='$numericVersion', FileVersion='$($verInfo.FileVersion)', ProductVersion='$($verInfo.ProductVersion)' (expected 0.8.3.0 / '0.8.3')."
}

$pe = Read-PeMetadata $dllPath
foreach ($requiredExport in @(
    'fxGetRealtimeApiD3D11',
    'fxSubmitPhasesD3D11',
    'fxGetVersion',
    'fxPrepareD3D11',
    'fxPollSceneCutD3D11',
    'fxCreateD3D11Ex',
    'fxDestroy',
    'fxLastError'
)) {
    if ($pe.Exports -notcontains $requiredExport) {
        throw "FrayxelFG frayxel_gpu.dll is missing required v0.8.3 export: $requiredExport"
    }
}
foreach ($imp in $pe.Imports) {
    if ($imp -match '^(?i)(MSVCP140|VCRUNTIME140|api-ms-win-crt-|D3DCOMPILER_47)') {
        throw "FrayxelFG frayxel_gpu.dll has forbidden dynamic runtime dependency '$imp' (must be static /MT with FX_OPTIONAL_COMPILER)."
    }
}

$runtimeVer = Invoke-FrayxelGetVersion $dllPath
if ($runtimeVer -ne $ExpectedRuntimeVersion) {
    throw ("FrayxelFG fxGetVersion() returned 0x{0:X8}, expected 0x{1:X8}." -f $runtimeVer, $ExpectedRuntimeVersion)
}

$licenseText = Get-Content -LiteralPath $licensePath -Raw -Encoding UTF8
if ($licenseText -notmatch 'MIT License' -or $licenseText -notmatch 'shiquc') {
    throw "FrayxelFG LICENSE-FRAYXEL.txt is missing required MIT copyright/permission text."
}

$marker = Get-Content -LiteralPath $markerPath -Raw -Encoding UTF8
Assert-HlslChoiceParam $marker 'generationMode'       0   2
Assert-HlslRangeParam  $marker 'multiplier'           2   2   4
Assert-HlslChoiceParam $marker 'adaptiveTargetSource' 0   2
Assert-HlslRangeParam  $marker 'adaptiveRefreshRatio' 100 50  100
Assert-HlslRangeParam  $marker 'adaptiveTargetFps'    120 30  360
Assert-HlslRangeParam  $marker 'qualityPreset'        1   0   2

foreach ($unexpected in @('midpoint.hlsl', 'midpoint-performance.hlsl', 'motion.json')) {
    if (Test-Path -LiteralPath (Join-Path $packageRoot $unexpected)) {
        throw "Unexpected external Frayxel asset in package root: $unexpected (runtime uses embedded DXBC only)."
    }
}

Write-Output ("FrayxelFG payload verified (v0.8.3 /MT, fxGetVersion=0x{0:X8}, {1} exports, imports: {2}, SHA256={3}); GPU execution is validated by tests/Run-FrayxelFrameGeneratorTests.ps1." -f $runtimeVer, $pe.Exports.Count, ($pe.Imports -join ', '), $actualHash)
