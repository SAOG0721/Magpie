#Requires -Version 5.1
param(
    [string]$OutputDirectory = (Join-Path $env:TEMP ('Magpie-FrameGuidanceErrorMapping-' + [guid]::NewGuid()))
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$outDir = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $outDir -Force | Out-Null

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$vs = & $vswhere -latest -products * -prerelease -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
if (!$vs) { throw 'Visual Studio C++ tools not found.' }
Import-Module (Join-Path $vs 'Common7/Tools/Microsoft.VisualStudio.DevShell.dll')
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null

$exe = Join-Path $outDir 'FrameGuidanceErrorMappingTests.exe'
$obj = Join-Path $outDir 'FrameGuidanceErrorMappingTests.obj'
& cl.exe /nologo /std:c++20 /EHsc /utf-8 /W4 /WX /MT `
    "/I$repo/src/Magpie.Core" `
    (Join-Path $PSScriptRoot 'FrameGuidanceErrorMappingTests.cpp') `
    "/Fe:$exe" "/Fo:$obj"
if ($LASTEXITCODE -ne 0) { throw "Compilation failed with exit code $LASTEXITCODE." }

& $exe (Join-Path $repo 'src/Magpie.Core/Renderer.cpp')
if ($LASTEXITCODE -ne 0) { throw "FrameGuidanceErrorMappingTests failed with exit code $LASTEXITCODE." }
