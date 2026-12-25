param(
    [Parameter(Mandatory)][string]$BuildRoot,
    [Parameter(Mandatory)][string]$OutputDirectory
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$buildRootAbs = (Resolve-Path -LiteralPath $BuildRoot).Path
$outDir = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

# Locate Magpie.Core.lib and CL.command.1.tlog inside BuildRoot (supports both verifier-test and release layouts).
$coreLibCandidates = @(
    (Join-Path $buildRootAbs 'build-out\Magpie.Core.lib'),
    (Join-Path $buildRootAbs 'build\Magpie.Core.lib'),
    (Join-Path $buildRootAbs 'bin\x64\Release\Magpie.Core.lib'),
    (Join-Path $buildRootAbs 'Magpie-Experimental-x64\Magpie.Core.lib'),
    (Join-Path $buildRootAbs 'Magpie.Core.lib')
)
$coreLib = $coreLibCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $coreLib) { throw "Magpie.Core.lib not found under $buildRootAbs" }

$tlogCandidates = @(
    (Join-Path $buildRootAbs 'build-obj\Magpie.Core\Magpie.Core.tlog\CL.command.1.tlog'),
    (Join-Path $buildRootAbs 'obj\Magpie.Core\Magpie.Core.tlog\CL.command.1.tlog'),
    (Join-Path $buildRootAbs 'obj\x64\Release\Magpie.Core\Magpie.Core.tlog\CL.command.1.tlog')
)
$clTlog = $tlogCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $clTlog) { throw "Magpie.Core CL.command.1.tlog not found under $buildRootAbs" }

$linkTlogCandidates = @(
    (Join-Path $buildRootAbs 'build-obj\Magpie\Magpie.tlog\link.command.1.tlog'),
    (Join-Path $buildRootAbs 'obj\Magpie\Magpie.tlog\link.command.1.tlog'),
    (Join-Path $buildRootAbs 'obj\x64\Release\Magpie\Magpie.tlog\link.command.1.tlog')
)
$linkTlog = $linkTlogCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationPath | Select-Object -First 1
Import-Module (Join-Path $vs 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null

# Parse include paths, defines, and link libs cleanly via Python.
$pyScript = @'
import ctypes, json, sys
from pathlib import Path

shell32 = ctypes.windll.shell32
shell32.CommandLineToArgvW.argtypes = [ctypes.c_wchar_p, ctypes.POINTER(ctypes.c_int)]
shell32.CommandLineToArgvW.restype = ctypes.POINTER(ctypes.c_wchar_p)
ctypes.windll.kernel32.LocalFree.argtypes = [ctypes.c_void_p]

def parse_args(text):
    count = ctypes.c_int()
    ptr = shell32.CommandLineToArgvW("tool " + text, ctypes.byref(count))
    res = [ptr[i] for i in range(1, count.value)]
    ctypes.windll.kernel32.LocalFree(ptr)
    return res

def read_tlog(path):
    lines = Path(path).read_text(encoding="utf-16").splitlines()
    for line in lines:
        if line and not line.startswith("^"):
            return line
    return ""

cl_args = parse_args(read_tlog(sys.argv[1]))
includes = list(dict.fromkeys(a for a in cl_args if a.lower().startswith("/i")))
defines = []
i = 0
while i < len(cl_args):
    if cl_args[i] == "/D" and i + 1 < len(cl_args):
        if cl_args[i + 1] != "NDEBUG":
            defines.append(cl_args[i + 1])
        i += 2
    else:
        i += 1
defines = list(dict.fromkeys(defines))

libs = []
if len(sys.argv) > 2 and sys.argv[2]:
    link_args = parse_args(read_tlog(sys.argv[2]))
    for a in link_args:
        al = a.lower()
        if al.startswith("/libpath:") or al.endswith(".lib"):
            if Path(a).name.lower() not in ("magpie.lib", "magpie.core.lib"):
                libs.append(a)
    libs = list(dict.fromkeys(libs))

print(json.dumps({"includes": includes, "defines": defines, "libs": libs}))
'@

$parseScriptPath = Join-Path $outDir 'parse_tlog.py'
Set-Content -Path $parseScriptPath -Value $pyScript -Encoding UTF8
$linkArg = if ($linkTlog) { $linkTlog } else { '' }
$metaJson = & python $parseScriptPath $clTlog $linkArg
if ($LASTEXITCODE -ne 0) { throw "Failed to parse tlog build metadata" }
$meta = $metaJson | ConvertFrom-Json

$dlssInc = $meta.includes | Where-Object { $_ -match 'DLSS-MAIN' } | Select-Object -First 1
if (-not $dlssInc) { throw "DLSS-MAIN include path not found in tlog" }

# 1. Build mock_external_ngx.dll, mock_missing_exports.dll, and mock_pinned_external_ngx.dll
$mockSrc = Join-Path $repo 'tests\MockExternalNgxDll.cpp'
$mockDll = Join-Path $outDir 'mock_external_ngx.dll'
$missingDll = Join-Path $outDir 'mock_missing_exports.dll'
$pinnedDll = Join-Path $outDir 'mock_pinned_external_ngx.dll'

Write-Output "Building mock_external_ngx.dll..."
& cl.exe /nologo /LD /W4 /WX /std:c++20 /EHsc /MD /O2 /utf-8 $dlssInc $mockSrc "/Fe:$mockDll" "/Fo:$outDir\mock_external_ngx.obj"
if ($LASTEXITCODE -ne 0) { throw "Failed to compile mock_external_ngx.dll" }

# Verify mock_external_ngx.dll does NOT import GetModuleFileNameW (proving IAT hook is bypassed).
$importsOut = & dumpbin.exe /NOLOGO /IMPORTS $mockDll 2>&1
if ($LASTEXITCODE -ne 0) { throw "dumpbin /IMPORTS failed" }
if (($importsOut | Out-String) -match '\bGetModuleFileNameW\b') {
    throw "mock_external_ngx.dll unexpectedly imports GetModuleFileNameW!"
}
Write-Output "Verified: mock_external_ngx.dll has ZERO GetModuleFileNameW import."

Write-Output "Building mock_missing_exports.dll..."
& cl.exe /nologo /LD /W4 /WX /std:c++20 /EHsc /MD /O2 /utf-8 /DMOCK_MISSING_EXPORTS $dlssInc $mockSrc "/Fe:$missingDll" "/Fo:$outDir\mock_missing_exports.obj"
if ($LASTEXITCODE -ne 0) { throw "Failed to compile mock_missing_exports.dll" }

Write-Output "Building mock_pinned_external_ngx.dll..."
& cl.exe /nologo /LD /W4 /WX /std:c++20 /EHsc /MD /O2 /utf-8 /DMOCK_EXPORT_D3D12_HOOK_SYMBOL $dlssInc $mockSrc "/Fe:$pinnedDll" "/Fo:$outDir\mock_pinned_external_ngx.obj"
if ($LASTEXITCODE -ne 0) { throw "Failed to compile mock_pinned_external_ngx.dll" }
$pinnedExportsOut = & dumpbin.exe /NOLOGO /EXPORTS $pinnedDll 2>&1
if ($LASTEXITCODE -ne 0) { throw "dumpbin /EXPORTS failed" }
if (($pinnedExportsOut | Out-String) -notmatch '\bNR_OrigD3D12DeviceCreateCL\b') {
    throw "mock_pinned_external_ngx.dll missing NR_OrigD3D12DeviceCreateCL export!"
}

# 2. Build tiny mock_extract_model.exe into OutputDirectory (never into repo)
$mockExtractSrc = Join-Path $outDir 'mock_extract_model.cpp'
$mockExtractExe = Join-Path $outDir 'mock_extract_model.exe'
@'
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) return 2;
    std::wstring src, outDir;
    bool onlySmallFp8 = false;
    for (int i = 1; i < argc; ++i) {
        std::wstring a(argv[i]);
        if (a == L"--only-small-fp8") { onlySmallFp8 = true; continue; }
        if (src.empty()) src = a;
        else if (outDir.empty()) outDir = a;
    }
    if (!onlySmallFp8 || src.empty() || outDir.empty()) return 2;

    wchar_t logPath[1024]{};
    if (GetEnvironmentVariableW(L"MOCK_EXTRACT_LOG_FILE", logPath, 1024) > 0) {
        std::ofstream log(logPath, std::ios::app);
        log << "called\n";
    }
    wchar_t failFlag[16]{};
    if (GetEnvironmentVariableW(L"MOCK_EXTRACT_FORCE_FAIL", failFlag, 16) > 0 && failFlag[0] == L'1') {
        std::cerr << "forced mock extraction failure\n";
        return 1;
    }
    if (!std::filesystem::is_regular_file(src)) return 1;
    std::filesystem::create_directories(outDir);
    std::ofstream out(std::filesystem::path(outDir) / L"CC_SMALL_FP8.bin", std::ios::binary);
    out << "NRMODEL1_MOCK_CC_SMALL_FP8_PAYLOAD";
    return out.good() ? 0 : 1;
}
'@ | Set-Content -Path $mockExtractSrc -Encoding UTF8
& cl.exe /nologo /W4 /WX /std:c++20 /EHsc /MT /O2 /utf-8 $mockExtractSrc "/Fe:$mockExtractExe" "/Fo:$outDir\mock_extract_model.obj"
if ($LASTEXITCODE -ne 0) { throw "Failed to compile mock_extract_model.exe" }

# 3. Compile modified production TUs + ExternalDlssNrRuntimeTests.cpp and link against Magpie.Core.lib
$coreDir = Join-Path $repo 'src\Magpie.Core'
$commonFlags = @(
    '/nologo', '/c', '/W4', '/WX', '/std:c++20', '/EHsc', '/MT', '/O2', '/utf-8', '/bigobj', '/GR-',
    "/I$coreDir", "/I$(Join-Path $coreDir 'include')"
)
foreach ($inc in $meta.includes) {
    if ($inc -eq '/IINCLUDE' -or $inc -eq '/Iinclude') { continue }
    $cleanInc = '/I' + $inc.Substring(2).TrimEnd('\', '/')
    $commonFlags += $cleanInc
}
foreach ($def in $meta.defines) {
    $commonFlags += '/D'
    $commonFlags += $def
}

$sources = @(
    (Join-Path $coreDir 'DlssNrRuntime.cpp'),
    (Join-Path $coreDir 'DLSSNRFilter.cpp'),
    (Join-Path $coreDir 'NativeEffectBackendFactory.cpp'),
    (Join-Path $coreDir 'DeviceResources.cpp'),
    (Join-Path $repo 'tests\ExternalDlssNrRuntimeTests.cpp')
)

$objs = @()
Push-Location $coreDir
try {
    foreach ($src in $sources) {
        $base = [IO.Path]::GetFileNameWithoutExtension($src)
        $obj = Join-Path $outDir "$base.obj"
        Write-Output "Compiling $base.cpp..."
        & cl.exe @commonFlags "/Fo:$obj" $src
        if ($LASTEXITCODE -ne 0) { throw "Compilation failed for $src" }
        $objs += $obj
    }
} finally {
    Pop-Location
}

$testExe = Join-Path $outDir 'ExternalDlssNrRuntimeTests.exe'
$linkFlags = @('/nologo', '/LTCG', "/OUT:$testExe") + $objs + @($coreLib) + $meta.libs + @(
    'd3d11.lib', 'd3d12.lib', 'd3dcompiler.lib', 'dxgi.lib', 'version.lib', 'shell32.lib', 'ole32.lib', 'WindowsApp.lib'
)
Write-Output "Linking ExternalDlssNrRuntimeTests.exe..."
& link.exe @linkFlags
if ($LASTEXITCODE -ne 0) { throw "Linking ExternalDlssNrRuntimeTests.exe failed" }

Write-Output "Running ExternalDlssNrRuntimeTests.exe..."
$runtimeDir = Split-Path -Parent $coreLib
$priSrc = Join-Path $runtimeDir 'resources.pri'
if (Test-Path $priSrc) {
    Copy-Item -LiteralPath $priSrc -Destination (Join-Path $outDir 'resources.pri') -Force
}
$prevPath = $env:PATH
$env:PATH = "$runtimeDir;$env:PATH"
try {
    & $testExe
    $ec = $LASTEXITCODE
} finally {
    $env:PATH = $prevPath
}
if ($ec -ne 0) { throw "ExternalDlssNrRuntimeTests.exe failed with exit code $ec" }
exit 0
