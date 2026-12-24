#Requires -Version 5.1
param(
    [string]$BuildRoot = (Split-Path $PSScriptRoot -Parent),
    [string]$CoreLibrary = '',
    [string]$OutputDirectory = (Join-Path $env:TEMP ('Magpie-LaminarProvider-' + [guid]::NewGuid()))
)
$ErrorActionPreference = 'Stop'

$repo = Split-Path $PSScriptRoot -Parent
$root = [IO.Path]::GetFullPath($BuildRoot)
if (!$CoreLibrary) {
    $CoreLibrary = Join-Path $root 'bin\x64\Release\Magpie.Core.lib'
}
$coreLib = [IO.Path]::GetFullPath($CoreLibrary)
if (!(Test-Path -LiteralPath $coreLib)) {
    throw "Magpie.Core.lib not found at $coreLib. Build Release|x64 first."
}
$outDir = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $outDir -Force | Out-Null

$clLogPath = Join-Path $root 'obj\x64\Release\Magpie.Core\Magpie.Core.tlog\CL.command.1.tlog'
$linkLogPath = Join-Path $root 'obj\x64\Release\Magpie\Magpie.tlog\link.command.1.tlog'
if (!(Test-Path -LiteralPath $clLogPath) -or !(Test-Path -LiteralPath $linkLogPath)) {
    throw "Build tlogs missing under $root\obj\x64\Release. Build Magpie.slnx Release|x64 first."
}

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products * -prerelease -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
if (!$vs) { throw 'Visual Studio C++ tools not found.' }
Import-Module (Join-Path $vs 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null

$exe = Join-Path $outDir 'LaminarOpticalFlowProviderTests.exe'
$obj = Join-Path $outDir 'LaminarOpticalFlowProviderTests.obj'

# Invoke cl.exe through Python subprocess so Win32 CreateProcess quoting handles spaces in paths cleanly on PowerShell 5.1.
& python -c @"
import ctypes, pathlib, subprocess, sys
shell = ctypes.windll.shell32
shell.CommandLineToArgvW.argtypes = [ctypes.c_wchar_p, ctypes.POINTER(ctypes.c_int)]
shell.CommandLineToArgvW.restype = ctypes.POINTER(ctypes.c_wchar_p)
ctypes.windll.kernel32.LocalFree.argtypes = [ctypes.c_void_p]
def parse_tlog(p):
    text = '\n'.join(l for l in pathlib.Path(p).read_text(encoding='utf-16').splitlines() if not l.startswith('^'))
    c = ctypes.c_int()
    ptr = shell.CommandLineToArgvW('tool ' + text, ctypes.byref(c))
    res = [ptr[i] for i in range(1, c.value)]
    ctypes.windll.kernel32.LocalFree(ptr)
    return res
repo, cl_log, link_log, src_cpp, exe_path, obj_path, core_lib = sys.argv[1:8]
cl = parse_tlog(cl_log)
includes = list(dict.fromkeys(a for a in cl if a.lower().startswith('/i')))
defs = list(dict.fromkeys(cl[i+1] for i, a in enumerate(cl) if a == '/D' and cl[i+1] != 'NDEBUG'))
link = parse_tlog(link_log)
libs = list(dict.fromkeys(a for a in link if a.lower().endswith('.lib') or a.lower().startswith('/libpath:')))
libs = [a for a in libs if pathlib.Path(a).name.lower() not in ('magpie.lib', 'magpie.core.lib')]
cmd = [
    'cl.exe', '/nologo', '/std:c++20', '/EHsc', '/utf-8', '/MT', '/O2', '/W4', '/bigobj',
    '/I' + str(pathlib.Path(repo) / 'src/Magpie.Core'),
    '/I' + str(pathlib.Path(repo) / 'src/Magpie.Core/include'),
] + includes + [x for d in defs for x in ('/D', d)] + [
    src_cpp, '/Fe:' + exe_path, '/Fo:' + obj_path, '/link', '/LTCG',
] + libs + [core_lib, 'd3d11.lib', 'd3dcompiler.lib', 'dxgi.lib', 'WindowsApp.lib']
sys.exit(subprocess.run(cmd, cwd=str(pathlib.Path(repo) / 'src/Magpie.Core')).returncode)
"@ $repo $clLogPath $linkLogPath (Join-Path $PSScriptRoot 'LaminarOpticalFlowProviderTests.cpp') $exe $obj $coreLib
if ($LASTEXITCODE -ne 0) { throw "Compilation failed with exit code $LASTEXITCODE." }

Push-Location $outDir
try {
    & $exe
    if ($LASTEXITCODE -ne 0) { throw "LaminarOpticalFlowProviderTests failed with exit code $LASTEXITCODE." }
} finally {
    Pop-Location
}
