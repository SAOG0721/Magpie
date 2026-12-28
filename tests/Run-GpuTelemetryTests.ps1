param(
    [string]$OutputDirectory = (Join-Path $env:TEMP ('Magpie-gpu-telemetry-' + [guid]::NewGuid().ToString('N')))
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$coreDir = Join-Path $repo 'src\Magpie.Core'

New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null

try {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path -LiteralPath $vswhere)) {
        throw "vswhere.exe not found at $vswhere"
    }
    $vs = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationPath | Select-Object -First 1
    if (-not $vs) {
        throw 'Visual Studio installation with MSBuild not found.'
    }
    $vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path -LiteralPath $vcvars)) {
        throw "vcvars64.bat not found at $vcvars"
    }

    $testExe = Join-Path $OutputDirectory 'GpuTelemetryTests.exe'
    $sources = @(
        (Join-Path $coreDir 'GpuTelemetryProviders.cpp'),
        (Join-Path $coreDir 'GpuTelemetryAdlxProvider.cpp'),
        (Join-Path $PSScriptRoot 'GpuTelemetryTests.cpp')
    )

    # Match Magpie.Core Release flags (/std:c++20 /W4 /WX /GR- + Common.Post.props defines)
    $defs = '/D_WINDOWS /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DNOGDICAPMASKS /DNOICONS /DNOATOM /DNODRAWTEXT /DNOMETAFILE /DNOOPENFILE /DNOSCROLL /DNOSERVICE /DNOSOUND /DNOTEXTMETRIC /DNOCOMM /DNOKANJI /DNOHELP /DNOPROFILER /DNOMCX /DNO_SHLWAPI_PATH /DUNICODE /D_UNICODE'
    $srcArgs = ($sources | ForEach-Object { "`"$_`"" }) -join ' '
    $clCmd = "`"$vcvars`" >nul 2>&1 && cl.exe /nologo /std:c++20 /EHsc /utf-8 /MT /O2 /W4 /WX /GR- $defs /I`"$coreDir`" $srcArgs dxgi.lib gdi32.lib /Fe:`"$testExe`" /Fo:`"$OutputDirectory\\`""

    $out = cmd /c $clCmd 2>&1
    $ec = $LASTEXITCODE
    if ($ec -ne 0) {
        $out | Select-Object -Last 60
        exit $ec
    }

    $runOut = & $testExe 2>&1
    $runEc = $LASTEXITCODE
    $runOut
    exit $runEc
}
finally {
    if (Test-Path -LiteralPath $OutputDirectory) {
        Remove-Item -LiteralPath $OutputDirectory -Recurse -Force -ErrorAction SilentlyContinue
    }
}
