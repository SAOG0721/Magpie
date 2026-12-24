#Requires -Version 5.1
param(
    [string]$RuntimeDir = '',
    [string]$OutputDirectory = ''
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path

if ([string]::IsNullOrWhiteSpace($RuntimeDir)) {
    $candidates = @(
        (Join-Path $repo 'dependencies\frayxel-fg-runtime'),
        (Join-Path (Split-Path $repo -Parent) 'dependencies\frayxel-fg-runtime'),
        (Join-Path (Split-Path (Split-Path $repo -Parent) -Parent) 'dependencies\frayxel-fg-runtime')
    )
    $RuntimeDir = $candidates | Where-Object { Test-Path -LiteralPath (Join-Path $_ 'frayxel_gpu.dll') } | Select-Object -First 1
}
if ([string]::IsNullOrWhiteSpace($RuntimeDir) -or !(Test-Path -LiteralPath (Join-Path $RuntimeDir 'frayxel_gpu.dll'))) {
    throw "frayxel_gpu.dll not found. Pass -RuntimeDir pointing to dependencies\frayxel-fg-runtime."
}
$RuntimeDir = (Resolve-Path -LiteralPath $RuntimeDir).Path
$dllPath = Join-Path $RuntimeDir 'frayxel_gpu.dll'
$includeDir = Join-Path $RuntimeDir 'include'
if (!(Test-Path -LiteralPath (Join-Path $includeDir 'frayxel_rt_d3d11.h'))) {
    throw "frayxel_rt_d3d11.h not found under $includeDir"
}

if ([string]::IsNullOrWhiteSpace($OutputDirectory)) {
    $OutputDirectory = Join-Path $env:TEMP ('Magpie-frayxel-fg-tests-' + [guid]::NewGuid().ToString('N'))
}
$OutputDirectory = [System.IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationPath | Select-Object -First 1
if (-not $vs) {
    throw 'Visual Studio installation with MSBuild not found.'
}
Import-Module (Join-Path $vs 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll')
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null

$utf8NoBom = New-Object System.Text.UTF8Encoding($false)

# Minimal test pch.h & Logger.h so production FrayxelFrameGenerator.cpp compiles
# standalone with /W4 /WX without touching full-solution MSBuild outputs.
$pchContent = @'
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <unknwn.h>
#include <winrt/base.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
'@
[System.IO.File]::WriteAllText((Join-Path $OutputDirectory 'pch.h'), $pchContent, $utf8NoBom)

$pchCpp = Join-Path $OutputDirectory 'pch.cpp'
[System.IO.File]::WriteAllText($pchCpp, "#include `"pch.h`"`r`n", $utf8NoBom)

$loggerContent = @'
#pragma once
#include <windows.h>
#include <string_view>

class Logger {
public:
	static Logger& Get() noexcept {
		static Logger instance;
		return instance;
	}
	void Info(std::string_view) noexcept {}
	void Warn(std::string_view) noexcept {}
	void Error(std::string_view) noexcept {}
	void Win32Error(std::string_view) noexcept {}
	void ComWarn(std::string_view, HRESULT) noexcept {}
	void ComError(std::string_view, HRESULT) noexcept {}
};
'@
[System.IO.File]::WriteAllText((Join-Path $OutputDirectory 'Logger.h'), $loggerContent, $utf8NoBom)

$coreDir = Join-Path $repo 'src\Magpie.Core'
$coreIncDir = Join-Path $coreDir 'include'
$fgCpp = Join-Path $coreDir 'FrayxelFrameGenerator.cpp'
$schedTestCpp = Join-Path $repo 'tests\AdaptiveFrameSchedulerTests.cpp'
$schedTestExe = Join-Path $OutputDirectory 'AdaptiveFrameSchedulerTests.exe'
$testCpp = Join-Path $repo 'tests\FrayxelFrameGeneratorTests.cpp'
$testExe = Join-Path $OutputDirectory 'FrayxelFrameGeneratorTests.exe'
$pchFile = Join-Path $OutputDirectory 'pch.pch'
$pchObj = Join-Path $OutputDirectory 'pch.obj'
$disabledObj = Join-Path $OutputDirectory 'FrayxelFrameGenerator_Disabled.obj'
$enabledObj = Join-Path $OutputDirectory 'FrayxelFrameGenerator_Enabled.obj'
$testObj = Join-Path $OutputDirectory 'FrayxelFrameGeneratorTests.obj'

Push-Location $OutputDirectory
try {
    Write-Output "0/5 Running AdaptiveFrameSchedulerTests (/W4 /WX)..."
    & cl.exe /nologo /std:c++20 /EHsc /utf-8 /MT /O2 /W4 /WX /DUNICODE /D_UNICODE `
        "/I$coreIncDir" $schedTestCpp "/Fo:$OutputDirectory\AdaptiveFrameSchedulerTests.obj" "/Fe:$schedTestExe"
    if ($LASTEXITCODE -ne 0) {
        throw "AdaptiveFrameSchedulerTests compile failed (exit $LASTEXITCODE)"
    }
    & $schedTestExe
    if ($LASTEXITCODE -ne 0) {
        throw "AdaptiveFrameSchedulerTests failed (exit $LASTEXITCODE)"
    }

    Write-Output "1/5 Building standalone test PCH (/W4 /WX)..."
    & cl.exe /nologo /c /std:c++20 /EHsc /utf-8 /MT /O2 /W4 /WX /DUNICODE /D_UNICODE `
        /Yc"pch.h" "/Fp:$pchFile" "/I$OutputDirectory" `
        $pchCpp "/Fo:$pchObj"
    if ($LASTEXITCODE -ne 0) {
        throw "PCH compile failed (exit $LASTEXITCODE)"
    }

    Write-Output "2/5 Compile-checking FrayxelFrameGenerator.cpp WITHOUT MP_ENABLE_FRAYXEL_FG (/W4 /WX)..."
    & cl.exe /nologo /c /std:c++20 /EHsc /utf-8 /MT /O2 /W4 /WX /DUNICODE /D_UNICODE `
        /Yu"pch.h" "/Fp:$pchFile" "/I$OutputDirectory" "/I$coreDir" "/I$coreIncDir" `
        $fgCpp "/Fo:$disabledObj"
    if ($LASTEXITCODE -ne 0) {
        throw "Disabled-guard compile check failed (exit $LASTEXITCODE)"
    }

    Write-Output "3/5 Compiling FrayxelFrameGenerator.cpp + FrayxelFrameGeneratorTests.cpp WITH MP_ENABLE_FRAYXEL_FG (/W4 /WX)..."
    & cl.exe /nologo /c /std:c++20 /EHsc /utf-8 /MT /O2 /W4 /WX /DUNICODE /D_UNICODE /DMP_ENABLE_FRAYXEL_FG `
        /Yu"pch.h" "/Fp:$pchFile" "/I$OutputDirectory" "/I$coreDir" "/I$coreIncDir" "/I$includeDir" `
        $fgCpp "/Fo:$enabledObj"
    if ($LASTEXITCODE -ne 0) {
        throw "FrayxelFrameGenerator.cpp compile failed (exit $LASTEXITCODE)"
    }

    & cl.exe /nologo /c /std:c++20 /EHsc /utf-8 /MT /O2 /W4 /WX /DUNICODE /D_UNICODE /DMP_ENABLE_FRAYXEL_FG `
        /Yu"pch.h" "/Fp:$pchFile" "/I$OutputDirectory" "/I$coreDir" "/I$coreIncDir" "/I$includeDir" `
        $testCpp "/Fo:$testObj"
    if ($LASTEXITCODE -ne 0) {
        throw "FrayxelFrameGeneratorTests.cpp compile failed (exit $LASTEXITCODE)"
    }

    Write-Output "4/5 Linking FrayxelFrameGeneratorTests.exe (zero frayxel static lib)..."
    & link.exe /nologo "/OUT:$testExe" $pchObj $enabledObj $testObj d3d11.lib dxgi.lib
    if ($LASTEXITCODE -ne 0) {
        throw "Test link failed (exit $LASTEXITCODE)"
    }

    Write-Output "5/5 Running FrayxelFrameGeneratorTests.exe against $dllPath..."
    & $testExe $dllPath
    if ($LASTEXITCODE -ne 0) {
        throw "FrayxelFrameGeneratorTests.exe failed (exit $LASTEXITCODE)"
    }
} finally {
    Pop-Location
}
