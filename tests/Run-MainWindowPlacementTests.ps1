param(
	[string]$OutputDir
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
if (-not $OutputDir) {
	$OutputDir = Join-Path (Split-Path $repo -Parent) '.tools/072-beta1/window-placement-tests'
}
New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null

# Extract production AppSettings::_UpdateWindowPlacement() verbatim from AppSettings.cpp
$src = Get-Content -LiteralPath (Join-Path $repo 'src/Magpie/AppSettings.cpp') -Raw -Encoding UTF8
$sig = 'void AppSettings::_UpdateWindowPlacement() noexcept {'
$start = $src.IndexOf($sig)
if ($start -lt 0) { throw 'Failed to locate AppSettings::_UpdateWindowPlacement' }
$brace = $src.IndexOf('{', $start)
$depth = 1
$pos = $brace + 1
while ($depth -gt 0 -and $pos -lt $src.Length) {
	$ch = $src[$pos]
	if ($ch -eq '{') { $depth++ }
	elseif ($ch -eq '}') { $depth-- }
	$pos++
}
if ($depth -ne 0) { throw 'Unbalanced braces extracting AppSettings::_UpdateWindowPlacement' }
$method = $src.Substring($start, $pos - $start)
Set-Content -LiteralPath (Join-Path $OutputDir 'UpdateWindowPlacement.inc') -Value $method -Encoding UTF8

# Also verify MainWindow.cpp placement readiness wiring
$mwSrc = Get-Content -LiteralPath (Join-Path $repo 'src/Magpie/MainWindow.cpp') -Raw -Encoding UTF8
if ($mwSrc -notmatch '_isPlacementReady\s*=\s*false;' -or $mwSrc -notmatch '_isPlacementReady\s*=\s*true;') {
	throw 'MainWindow.cpp missing _isPlacementReady lifecycle transitions'
}

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$vs = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationPath | Select-Object -First 1
if (-not $vs) { throw 'Visual Studio with MSBuild not found' }
$devShell = Join-Path $vs 'Common7/Tools/Microsoft.VisualStudio.DevShell.dll'
if (Test-Path $devShell) {
	Import-Module $devShell
	Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
}

& cl.exe /nologo /std:c++20 /EHsc /utf-8 /W4 /WX /MT "/I$OutputDir" `
	(Join-Path $repo 'tests/MainWindowPlacementTests.cpp') `
	"/Fe:$OutputDir/MainWindowPlacementTests.exe" `
	"/Fo:$OutputDir/MainWindowPlacementTests.obj"
if ($LASTEXITCODE) { throw 'MainWindowPlacementTests compilation failed' }

& (Join-Path $OutputDir 'MainWindowPlacementTests.exe')
if ($LASTEXITCODE) { throw 'MainWindowPlacementTests execution failed' }
