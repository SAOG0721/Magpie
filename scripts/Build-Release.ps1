param(
    [string]$PackageName = "Magpie-Experimental-x64",
    [string]$ReleaseDirectory,
    [string]$Configuration = "Release",
    [string]$Platform = "x64",
    [string]$Version,
    [ValidateRange(1, 64)]
    [int]$MaxCpuCount = 2,
    [ValidateRange(1, 64)]
    [int]$MaxCompilerProcesses = 1,
    [switch]$AllowDirtySource,
    [switch]$IncludeSymbols,
    [switch]$SkipBuild,
    [switch]$PrepareRelease,
    [switch]$RequireMagpieClosed,
    [switch]$EnableFrameTrace,
    [ValidateSet('Minimal', 'Full')]
    [string]$NvidiaVfxRuntimeLayout = 'Minimal'
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

$sourceRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))

function Get-RelativePathCompat([string]$BaseDir, [string]$TargetPath) {
    $baseFull = [System.IO.Path]::GetFullPath($BaseDir).TrimEnd('\', '/') + [System.IO.Path]::DirectorySeparatorChar
    $targetFull = [System.IO.Path]::GetFullPath($TargetPath)
    $baseUri = New-Object System.Uri($baseFull)
    $targetUri = New-Object System.Uri($targetFull)
    return [System.Uri]::UnescapeDataString($baseUri.MakeRelativeUri($targetUri).ToString())
}

function Get-FullPathCompat([string]$PathValue, [string]$BaseDir) {
    if ([System.IO.Path]::IsPathRooted($PathValue)) {
        return [System.IO.Path]::GetFullPath($PathValue)
    }
    return [System.IO.Path]::GetFullPath((Join-Path $BaseDir $PathValue))
}

$featureOptions = [ordered]@{}
$buildOptionsPath = Join-Path $sourceRoot "src\BuildOptions.props"
[xml]$buildOptions = Get-Content -LiteralPath $buildOptionsPath
$supportedFeatureOptions = @{}
$buildOptions.Project.PropertyGroup.ChildNodes | Where-Object {
    $_.Name -like "Enable*"
} | ForEach-Object {
    $supportedFeatureOptions[$_.Name] = $true
    if ($_.InnerText -in @("true", "false")) {
        $featureOptions[$_.Name] = [string]$_.InnerText
    }
}
$userOptionsPath = Join-Path $sourceRoot "src\BuildOptions.props.user"
if (Test-Path -LiteralPath $userOptionsPath) {
    [xml]$userOptions = Get-Content -LiteralPath $userOptionsPath
    $properties = $userOptions.Project.PropertyGroup.ChildNodes | Where-Object {
        $_.Name -like "Enable*" -and $supportedFeatureOptions.ContainsKey($_.Name)
    }
    foreach ($property in $properties) {
        $featureOptions[$property.Name] = [string]$property.InnerText
    }
}
# Read the same runtime override used by MSBuild. The checked-in default is
# relative to BuildOptions.props, while local worktrees can use an absolute path.
$dlssnrRuntimeNode = $buildOptions.SelectSingleNode("//*[local-name()='DLSSNRRuntimeDir']")
$dlssnrRuntimeDirectory = if ($dlssnrRuntimeNode) { $dlssnrRuntimeNode.InnerText } else { '' }
if (Test-Path -LiteralPath $userOptionsPath) {
    $dlssnrRuntimeNode = $userOptions.SelectSingleNode("//*[local-name()='DLSSNRRuntimeDir']")
    if ($dlssnrRuntimeNode) { $dlssnrRuntimeDirectory = $dlssnrRuntimeNode.InnerText }
}
if ($dlssnrRuntimeDirectory) {
    $dlssnrRuntimeDirectory = $dlssnrRuntimeDirectory.Replace('$(MSBuildThisFileDirectory)', (Join-Path $sourceRoot 'src/'))
    $dlssnrRuntimeDirectory = Get-FullPathCompat $dlssnrRuntimeDirectory (Join-Path $sourceRoot 'src')
}
$dlssnrAmdRuntimeNode = $buildOptions.SelectSingleNode("//*[local-name()='DlssnrAmdRuntimeDir' and not(@Condition)]")
$dlssnrAmdRuntimeDirectory = if ($dlssnrAmdRuntimeNode) { $dlssnrAmdRuntimeNode.InnerText } else { '' }
if (Test-Path -LiteralPath $userOptionsPath) {
    $userAmdNode = $userOptions.SelectSingleNode("//*[local-name()='DlssnrAmdRuntimeDir']")
    if ($userAmdNode -and $userAmdNode.InnerText) { $dlssnrAmdRuntimeDirectory = $userAmdNode.InnerText }
}
if ($dlssnrAmdRuntimeDirectory) {
    $dlssnrAmdRuntimeDirectory = $dlssnrAmdRuntimeDirectory.Replace('$(MSBuildThisFileDirectory)', (Join-Path $sourceRoot 'src/'))
    $dlssnrAmdRuntimeDirectory = Get-FullPathCompat $dlssnrAmdRuntimeDirectory (Join-Path $sourceRoot 'src')
}
$frayxelFgRuntimeNode = $buildOptions.SelectSingleNode("//*[local-name()='FrayxelFgRuntimeDir' and not(@Condition)]")
$frayxelFgRuntimeDirectory = if ($frayxelFgRuntimeNode) { $frayxelFgRuntimeNode.InnerText } else { '' }
if (Test-Path -LiteralPath $userOptionsPath) {
    $userFrayxelNode = $userOptions.SelectSingleNode("//*[local-name()='FrayxelFgRuntimeDir']")
    if ($userFrayxelNode -and $userFrayxelNode.InnerText) { $frayxelFgRuntimeDirectory = $userFrayxelNode.InnerText }
}
if ($frayxelFgRuntimeDirectory) {
    $frayxelFgRuntimeDirectory = $frayxelFgRuntimeDirectory.Replace('$(MSBuildThisFileDirectory)', (Join-Path $sourceRoot 'src/'))
    $frayxelFgRuntimeDirectory = Get-FullPathCompat $frayxelFgRuntimeDirectory (Join-Path $sourceRoot 'src')
}
# Match the compatibility defaults as well as explicit user overrides.
if (!$featureOptions.Contains("EnableDLSSSR") -and
    $featureOptions.Contains("EnableDLSSZeroMV")) {
    $featureOptions["EnableDLSSSR"] = $featureOptions["EnableDLSSZeroMV"]
}
if (!$featureOptions.Contains("EnableAmdOpticalFlow")) {
    $featureOptions["EnableAmdOpticalFlow"] = if ($featureOptions["EnableFSR3FrameGeneration"] -eq 'true') {
        'true'
    } else { $featureOptions["EnableFSR3ZeroMV"] }
}
if ($Platform -eq 'x64' -and $featureOptions["EnableFSR3FrameGeneration"] -eq 'true' -and
    $featureOptions["EnableAmdOpticalFlow"] -ne 'true') {
    throw 'FSR3 FG requires EnableAmdOpticalFlow=true, including -SkipBuild packages.'
}


function Find-MSBuild {
    $command = Get-Command msbuild.exe -ErrorAction SilentlyContinue
    if ($command) {
        $amd64Command = Join-Path (Split-Path $command.Source -Parent) "amd64\MSBuild.exe"
        if (Test-Path -LiteralPath $amd64Command) { return $amd64Command }
        return $command.Source
    }

    $vswhereCandidates = @(
        (Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"),
        (Join-Path $env:ProgramFiles "Microsoft Visual Studio\Installer\vswhere.exe")
    ) | Where-Object { $_ -and (Test-Path -LiteralPath $_) }

    foreach ($vswhere in $vswhereCandidates) {
        $installationPath = & $vswhere -latest -products * `
            -requires Microsoft.Component.MSBuild -property installationPath |
            Select-Object -First 1
        if ($installationPath) {
            $amd64MsBuild = Join-Path $installationPath "MSBuild\Current\Bin\amd64\MSBuild.exe"
            if (Test-Path -LiteralPath $amd64MsBuild) { return $amd64MsBuild }
        }

        $result = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild `
            -find "MSBuild\**\Bin\MSBuild.exe" | Select-Object -First 1
        if ($result -and (Test-Path -LiteralPath $result)) { return $result }
    }
    throw "MSBuild was not found. Install the Visual Studio C++ build tools."
}

function Add-ConanToPath {
    if (Get-Command conan -ErrorAction SilentlyContinue) { return }

    $roots = @(
        (Join-Path $env:LOCALAPPDATA "Programs\Python"),
        (Join-Path $env:APPDATA "Python")
    ) | Where-Object { $_ -and (Test-Path -LiteralPath $_) }

    foreach ($root in $roots) {
        $conan = Get-ChildItem -LiteralPath $root -Filter conan.exe -File -Recurse `
            -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($conan) {
            $env:Path = "$($conan.DirectoryName);$env:Path"
            return
        }
    }
    throw "Conan was not found. Install Conan 2 and make conan.exe available on PATH."
}

function Add-CMakeToPath {
    if (Get-Command cmake.exe -ErrorAction SilentlyContinue) { return }

    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        $installations = & $vswhere -products * -property installationPath
        foreach ($installation in $installations) {
            $cmakeDir = Join-Path $installation "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
            if (Test-Path -LiteralPath (Join-Path $cmakeDir "cmake.exe")) {
                $env:Path = "$cmakeDir;$env:Path"
                return
            }
        }
    }
    throw "CMake was not found. Install the Visual Studio CMake component or add cmake.exe to PATH."
}

function Find-Git {
    $command = Get-Command git.exe -ErrorAction SilentlyContinue
    if ($command) { return $command.Source }

    $candidates = @((Join-Path $env:ProgramFiles "Git\cmd\git.exe"))
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        foreach ($installation in (& $vswhere -products * -property installationPath)) {
            $candidates += Join-Path $installation `
                "Common7\IDE\CommonExtensions\Microsoft\TeamFoundation\Team Explorer\Git\cmd\git.exe"
        }
    }
    return $candidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
}

$gitPath = Find-Git
function Invoke-Git([string[]]$Arguments) {
    if (!$gitPath) { return $null }
    $previousErrorAction = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $value = & $gitPath -c "safe.directory=$sourceRoot" -C $sourceRoot @Arguments 2>$null
        $exitCode = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $previousErrorAction
    }
    if ($exitCode -ne 0) { return $null }
    return ($value | Out-String).Trim()
}

# Linked worktrees share the primary checkout's .git directory. Their own
# parent directories are not the workspace root.
$commonGitDirectory = Invoke-Git @("rev-parse", "--path-format=absolute", "--git-common-dir")
if (!$commonGitDirectory) {
    throw "Cannot resolve the shared Git directory for $sourceRoot. Run from a Git checkout."
}
$primarySourceRoot = Split-Path ([System.IO.Path]::GetFullPath($commonGitDirectory)) -Parent
$workspaceRoot = Split-Path $primarySourceRoot -Parent
$releaseRoot = [System.IO.Path]::GetFullPath((Join-Path $workspaceRoot "release"))

$commit = Invoke-Git @("rev-parse", "HEAD")
$shortCommit = Invoke-Git @("rev-parse", "--short=12", "HEAD")
$commitTimeText = Invoke-Git @("show", "-s", "--format=%cI", "HEAD")
$exactTag = Invoke-Git @("describe", "--tags", "--exact-match", "HEAD")
$sourceStatus = Invoke-Git @("status", "--porcelain=v1", "--untracked-files=all")
if (!$commit -or !$shortCommit -or !$commitTimeText -or $null -eq $sourceStatus) {
    throw "Cannot verify the source identity for $sourceRoot."
}
$sourceDirty = [bool]$sourceStatus
if ($PrepareRelease -and ($sourceDirty -or $Configuration -ne 'Release')) {
    throw 'Release preparation requires a clean checkout and the Release configuration.'
}
if ($sourceDirty -and !$AllowDirtySource) {
    throw "The source tree has uncommitted changes. Commit them first, or use -AllowDirtySource for a local test package."
}

if (!$Version) {
    if ($exactTag) {
        $Version = $exactTag -replace '^v', ''
    } elseif ($shortCommit) {
        $Version = "0.0.0-dev+$shortCommit"
    } else {
        $Version = "0.0.0-dev"
    }
}

$versionMatch = [regex]::Match($Version, '^(?:v)?(\d+)\.(\d+)\.(\d+)')
if (!$versionMatch.Success) {
    throw "Version must begin with major.minor.patch: $Version"
}

if (!$ReleaseDirectory) {
    $ReleaseDirectory = if ($Version.StartsWith('v', [System.StringComparison]::OrdinalIgnoreCase)) {
        $Version
    } else {
        "v$Version"
    }
}
$releaseContainer = [System.IO.Path]::GetFullPath((Join-Path $releaseRoot $ReleaseDirectory))
if (!$PrepareRelease -and $ReleaseDirectory -ne ("v" + $Version.TrimStart('v'))) {
    throw 'Daily deployments use release/v<Version>; do not add task-name suffixes.'
}
$stagingDir = [System.IO.Path]::GetFullPath((Join-Path $releaseContainer $PackageName))
$buildOutput = $stagingDir
$intermediateRoot = Join-Path $releaseContainer "obj/$Platform/$Configuration"
if ($releaseContainer.TrimEnd('\', '/') -in @(
    (Join-Path $releaseRoot 'v0.6.7-local'), (Join-Path $releaseRoot 'v0.6.8-local'))) {
    throw "Use the matching Deploy-Local script to preserve the local runtime and user settings."
}
$symbolsDir = [System.IO.Path]::GetFullPath((Join-Path $releaseContainer "$PackageName-symbols"))
$zipPath = [System.IO.Path]::GetFullPath((Join-Path $releaseContainer "$PackageName.zip"))

if (!$releaseContainer.StartsWith($releaseRoot + [System.IO.Path]::DirectorySeparatorChar,
        [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Release container escaped the release directory."
}
if (!$stagingDir.StartsWith($releaseContainer + [System.IO.Path]::DirectorySeparatorChar,
        [System.StringComparison]::OrdinalIgnoreCase) -or
    !$symbolsDir.StartsWith($releaseContainer + [System.IO.Path]::DirectorySeparatorChar,
        [System.StringComparison]::OrdinalIgnoreCase) -or
    !$zipPath.StartsWith($releaseContainer + [System.IO.Path]::DirectorySeparatorChar,
        [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Release path escaped the release directory."
}

Write-Host "Source directory:  $sourceRoot"
Write-Host "Workspace root:    $workspaceRoot"
Write-Host "Release directory: $stagingDir"
if ($PrepareRelease) { Write-Host "Release ZIP:       $zipPath" }

$runtimeStateNames = @("cache", "logs", "config", "PortableAppData", "config.json")
$manifestPath = Join-Path $stagingDir 'build-manifest.json'
$featureOptions['EnableFrameTrace'] = if ($EnableFrameTrace) { 'true' } else { 'false' }
if ($featureOptions['EnableNvidiaVfx'] -eq 'true') {
    $featureOptions['NvidiaVfxRuntimeLayout'] = $NvidiaVfxRuntimeLayout
}

function Get-StagedPayload {
    Get-ChildItem -LiteralPath $stagingDir -File -Recurse | Where-Object {
        $relative = (Get-RelativePathCompat $stagingDir $_.FullName).Replace('\', '/')
        ($relative.Split('/')[0] -notin $runtimeStateNames) -and $relative -ne 'build-manifest.json'
    } | Sort-Object FullName
}

$toolchain = $null
if ($SkipBuild) {
    if ($sourceDirty -or !(Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
        throw '-SkipBuild requires a clean checkout and a prior build manifest.'
    }
    $existing = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json -AsHashtable
    if ($existing['schemaVersion'] -ne 1 -or $existing['sourceDirty'] -ne $false -or
        $existing['commit'] -ne $commit -or $existing['package'] -ne $PackageName -or
        $existing['version'] -ne $Version -or $existing['configuration'] -ne $Configuration -or
        $existing['platform'] -ne $Platform) {
        throw 'Existing build identity does not match the requested package. Rebuild from this checkout.'
    }
    foreach ($option in $featureOptions.Keys) {
        if ($existing['featureOptions'][$option] -ne $featureOptions[$option]) {
            throw "Existing build option $option does not match. Rebuild from this checkout."
        }
    }
    $expectedFiles = @{}
    foreach ($record in $existing['files']) {
        $expectedFiles.Add([string]$record['path'], $record)
    }
    $stagedFiles = @(Get-StagedPayload)
    if ($stagedFiles.Count -ne $expectedFiles.Count) {
        throw 'Existing package files do not match the manifest. Rebuild from this checkout.'
    }
    foreach ($file in $stagedFiles) {
        $relative = (Get-RelativePathCompat $stagingDir $file.FullName).Replace('\', '/')
        $record = $expectedFiles[$relative]
        if (!$record -or $file.Length -ne $record['bytes'] -or
            (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash -ne $record['sha256']) {
            throw "Existing package file differs from its manifest: $relative. Rebuild from this checkout."
        }
    }
    $toolchain = $existing['toolchain']
}

function Stop-RunningMagpie {
    $running = Get-Process -Name "Magpie" -ErrorAction SilentlyContinue
    if (!$running) { return }

    try {
        $running | Stop-Process -Force -ErrorAction Stop
    } catch {
        $processIds = ($running.Id | ForEach-Object { [string][int]$_ }) -join ','
        $command = "Stop-Process -Id $processIds -Force"
        $elevated = Start-Process -FilePath "powershell.exe" -Verb RunAs -WindowStyle Hidden `
            -ArgumentList @("-NoProfile", "-Command", $command) -Wait -PassThru
        if ($elevated.ExitCode -ne 0) {
            throw "Elevated Magpie shutdown failed with exit code $($elevated.ExitCode)."
        }
    }

    Start-Sleep -Milliseconds 250
    if (Get-Process -Name "Magpie" -ErrorAction SilentlyContinue) {
        throw "Magpie is still running after the shutdown attempt."
    }
}

# Magpie and its PRI must come from the same complete build. Stop the running
# application before Rebuild so MSBuild never falls back to deploying a lone
# replacement executable around a locked output directory.
if ($RequireMagpieClosed -or !$PrepareRelease) {
    # Only the package being rebuilt must be closed. A different local release
    # may remain running while a new distribution is prepared in its own folder.
    $targetExecutable = Join-Path $buildOutput 'Magpie.exe'
    if (Test-Path -LiteralPath $targetExecutable) {
        try {
            $probe = [IO.File]::Open($targetExecutable, [IO.FileMode]::Open,
                [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
            $probe.Dispose()
        } catch {
            throw "Close the Magpie instance using $targetExecutable before rebuilding; no process was terminated."
        }
    }
} else {
    Stop-RunningMagpie
}

# Local iterations update the version's existing runtime directly. A recovery
# copy is outside release/, and runtime settings/logs/cache stay in place.
$backupDirectory = Join-Path $workspaceRoot ("backups/local-deploy/" + (Get-Date -Format 'yyyyMMdd-HHmmss-fff') + "-" + (Split-Path $releaseContainer -Leaf))
if (!$SkipBuild -and (Test-Path -LiteralPath $buildOutput)) {
    New-Item -ItemType Directory -Path $backupDirectory -Force | Out-Null
    Copy-Item -LiteralPath $buildOutput -Destination (Join-Path $backupDirectory $PackageName) -Recurse
    Write-Host "Previous runtime:  $backupDirectory"
}

if (!$SkipBuild) {
    if ($PrepareRelease -and (Test-Path -LiteralPath $buildOutput)) {
        # Explicit distribution preparation starts from clean payload, while
        # keeping local runtime state excluded from the resulting archive.
        if (!(Resolve-Path -LiteralPath $buildOutput).Path.StartsWith(
                $releaseContainer + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase) -or
            ((Get-Item -LiteralPath $buildOutput).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw 'Refusing to clean an output outside the version directory.'
        }
        Get-ChildItem -LiteralPath $buildOutput -Force | Where-Object { $_.Name -notin $runtimeStateNames } |
            ForEach-Object { Remove-Item -LiteralPath $_.FullName -Recurse -Force }
    }
    $msbuild = Find-MSBuild
    Add-ConanToPath
    Add-CMakeToPath
    $toolchain = [ordered]@{
        msbuildVersion = (Get-Item -LiteralPath $msbuild).VersionInfo.ProductVersion
        conanVersion = ((& conan --version | Out-String).Trim() -replace '^Conan version\s+')
    }

    $disablePdb = if ($IncludeSymbols) { "false" } else { "true" }
    $multiToolTask = if ($MaxCompilerProcesses -gt 1) { "true" } else { "false" }
    $buildTarget = if ($PrepareRelease) { 'Rebuild' } else { 'Build' }
    $msbuildArgs = @(
        "Magpie.slnx", "/m:$MaxCpuCount", "/nr:false", "/v:minimal", "/t:$buildTarget", "/restore",
        "/p:RestorePackagesConfig=true",
        "/p:Configuration=$Configuration", "/p:Platform=$Platform",
        "/p:MajorVersion=$($versionMatch.Groups[1].Value)",
        "/p:MinorVersion=$($versionMatch.Groups[2].Value)",
        "/p:PatchVersion=$($versionMatch.Groups[3].Value)",
        "/p:VersionString=$Version", "/p:CommitId=$shortCommit",
        "/p:PreferredToolArchitecture=x64",
        "/p:UseMultiToolTask=$multiToolTask", "/p:CL_MPCount=$MaxCompilerProcesses",
        "/p:MultiProcMaxCount=$MaxCompilerProcesses", "/p:EnforceProcessCountAcrossBuilds=true",
        "/p:DisablePDB=$disablePdb", "/p:ReproducibleBuild=true",
        ('/p:OutDir=' + $buildOutput.Replace('\', '/') + '/'),
        ('/p:MagpieIntermediateRoot=' + $intermediateRoot.Replace('\', '/') + '/')
    )
    $msbuildArgs += "/p:EnableFrameTrace=$($featureOptions['EnableFrameTrace'])"
    $msbuildArgs += "/p:NvidiaVfxRuntimeLayout=$NvidiaVfxRuntimeLayout"
    if ($IncludeSymbols) {
        $msbuildArgs += @(
            "/p:GenerateReleaseSymbols=true"
        )
    }

    Push-Location $sourceRoot
    try {
        & $msbuild @msbuildArgs
        if ($LASTEXITCODE -ne 0) {
            throw "Release build failed with exit code $LASTEXITCODE."
        }
        $propertyArgs = @(
            'src/Magpie/Magpie.vcxproj', '/nologo', "/p:Configuration=$Configuration", "/p:Platform=$Platform",
            '/p:PreferredToolArchitecture=x64', '/getProperty:WindowsTargetPlatformVersion,VCToolsVersion,PlatformToolset'
        )
        $projectProperties = & $msbuild @propertyArgs
        if ($LASTEXITCODE -ne 0) { throw 'Cannot record the toolchain selected for Magpie.' }
        $projectProperties = ($projectProperties | Out-String | ConvertFrom-Json).Properties
        $toolchain['windowsSdkVersion'] = $projectProperties.WindowsTargetPlatformVersion
        $toolchain['vcToolsVersion'] = $projectProperties.VCToolsVersion
        $toolchain['platformToolset'] = $projectProperties.PlatformToolset
    } finally {
        Pop-Location
    }
}

$requiredRuntimePaths = @(
    "Magpie.exe",
    "resources.pri",
    "Microsoft.UI.Xaml.dll",
    "TouchHelper.exe",
    "Updater.exe",
    "effects"
)
$missingRuntimePaths = @($requiredRuntimePaths | Where-Object {
    !(Test-Path -LiteralPath (Join-Path $buildOutput $_))
})
if ($missingRuntimePaths.Count -ne 0) {
    throw "Release runtime layout is incomplete in $buildOutput. Missing: $($missingRuntimePaths -join ', ')"
}
foreach ($executable in @('Magpie.exe', 'TouchHelper.exe', 'Updater.exe')) {
    if ((Get-Item -LiteralPath (Join-Path $buildOutput $executable)).VersionInfo.ProductVersion -cne $Version) {
        throw "The staged $executable does not report product version $Version."
    }
}

if ($Platform -eq 'x64' -and $featureOptions['EnableDLSSNR'] -eq 'true') {
    if (!$dlssnrRuntimeDirectory) { throw 'DLSSNRRuntimeDir must point to the prepared DLSSNR distribution inputs.' }
    if (!$dlssnrAmdRuntimeDirectory) {
        $defaultAmdRuntime = Join-Path $workspaceRoot 'dependencies\dlssnr-amd-runtime'
        if (Test-Path -LiteralPath (Join-Path $defaultAmdRuntime 'dlssnr_core.dll') -PathType Leaf) {
            $dlssnrAmdRuntimeDirectory = $defaultAmdRuntime
        }
    }
    # Also refresh -SkipBuild packages so a stale DLL cannot silently survive.
    $copyDlssnrArgs = @{
        RuntimeDirectory = $dlssnrRuntimeDirectory
        PackageDirectory = $stagingDir
    }
    if ($dlssnrAmdRuntimeDirectory) {
        $copyDlssnrArgs['AmdRuntimeDirectory'] = $dlssnrAmdRuntimeDirectory
    }
    & (Join-Path $PSScriptRoot 'Copy-DlssnrDistribution.ps1') @copyDlssnrArgs
}
if ($Platform -eq 'x64' -and $featureOptions['EnableFrayxelFG'] -eq 'true') {
    if (!$frayxelFgRuntimeDirectory) {
        $defaultFrayxelRuntime = Join-Path $workspaceRoot 'dependencies\frayxel-fg-runtime'
        if (Test-Path -LiteralPath (Join-Path $defaultFrayxelRuntime 'frayxel_gpu.dll') -PathType Leaf) {
            $frayxelFgRuntimeDirectory = $defaultFrayxelRuntime
        }
    }
    if (!$frayxelFgRuntimeDirectory) {
        throw 'FrayxelFgRuntimeDir must point to the prepared Frayxel FG runtime bundle (frayxel_gpu.dll).'
    }
    # Also refresh -SkipBuild packages so a stale DLL cannot silently survive.
    & (Join-Path $PSScriptRoot 'Copy-FrayxelDistribution.ps1') `
        -RuntimeDirectory $frayxelFgRuntimeDirectory `
        -PackageDirectory $stagingDir
}

if ($IncludeSymbols) {
    $requiredSymbolPaths = @("Magpie.pdb", "Magpie.map")
    $missingSymbolPaths = @($requiredSymbolPaths | Where-Object {
        !(Test-Path -LiteralPath (Join-Path $buildOutput $_))
    })
    if ($missingSymbolPaths.Count -ne 0) {
        throw "Required Magpie symbols were not generated in $buildOutput. Missing: $($missingSymbolPaths -join ', ')"
    }

    $symbolFiles = @(Get-ChildItem -LiteralPath $buildOutput -File -Recurse | Where-Object {
        $_.Extension -in ".pdb", ".map"
    })

    if (Test-Path -LiteralPath $symbolsDir) {
        Get-ChildItem -LiteralPath $symbolsDir -Force |
            Remove-Item -Recurse -Force
    } else {
        New-Item -ItemType Directory -Path $symbolsDir | Out-Null
    }

    foreach ($symbolFile in $symbolFiles) {
        $relativePath = $symbolFile.FullName.Substring($buildOutput.Length).TrimStart('\', '/')
        $destination = Join-Path $symbolsDir $relativePath
        $destinationParent = Split-Path $destination -Parent
        New-Item -ItemType Directory -Path $destinationParent -Force | Out-Null
        Copy-Item -LiteralPath $symbolFile.FullName -Destination $destination
    }
}

# The complete build is already in the package directory. Symbols were copied
# above; remove only linker/debug artifacts from the distributable package.
Get-ChildItem -LiteralPath $stagingDir -File | Where-Object {
    $_.Extension -in ".pdb", ".map", ".lib", ".exp" -or $_.Name -eq "Magpie.next.exe"
} | Remove-Item -Force

# Runtime state is retained for direct deployment and excluded from manifests
# and archives below, including when explicitly preparing distribution files.

Copy-Item -LiteralPath (Join-Path $sourceRoot "LICENSE") `
    -Destination (Join-Path $stagingDir "LICENSE-Magpie.txt")
Copy-Item -LiteralPath (Join-Path $sourceRoot "docs\README-EXPERIMENTAL-RELEASE.txt") `
    -Destination (Join-Path $stagingDir "README-Experimental.txt")
$packagedReadmePath = Join-Path $stagingDir "README-Experimental.txt"
$packagedReadme = Get-Content -LiteralPath $packagedReadmePath -Raw -Encoding UTF8
$packagedReadme = $packagedReadme -replace '^Magpie Experimental v[^ ]+ x64', "Magpie Experimental v$Version x64"
Set-Content -LiteralPath $packagedReadmePath -Value $packagedReadme -Encoding UTF8 -NoNewline
Copy-Item -LiteralPath (Join-Path $sourceRoot "docs\THIRD_PARTY_AND_REDISTRIBUTION.md") `
    -Destination (Join-Path $stagingDir "THIRD-PARTY-NOTICES.md")

$releaseNotesSource = $null
$versionNotes = Join-Path $sourceRoot "docs\RELEASE_NOTES_v$Version.md"
if (!(Test-Path -LiteralPath $versionNotes)) {
    $versionNotes = Join-Path $sourceRoot "docs\RELEASE_NOTES_v$Version-experimental.md"
}
if ($PrepareRelease -and (Test-Path -LiteralPath $versionNotes)) {
    Copy-Item -LiteralPath $versionNotes -Destination (Join-Path $stagingDir "RELEASE-NOTES.md")
    $releaseNotesSource = [ordered]@{
        repositoryPath = (Get-RelativePathCompat $sourceRoot $versionNotes).Replace('\', '/')
        commit = $commit
    }
}
$frameSyncGuide = Join-Path $sourceRoot "docs\FRAME_SYNC_GUIDE.md"
if (Test-Path -LiteralPath $frameSyncGuide) {
    Copy-Item -LiteralPath $frameSyncGuide -Destination (Join-Path $stagingDir "FRAME_SYNC_GUIDE.md")
}
$parameterInputGuide = Join-Path $sourceRoot "docs\experimental\testing\PARAMETER-INPUT.md"
if (Test-Path -LiteralPath $parameterInputGuide) {
    Copy-Item -LiteralPath $parameterInputGuide -Destination (Join-Path $stagingDir "PARAMETER-INPUT.md")
}

foreach ($guide in @(
    @{ source = 'docs/DLSSNR-TROUBLESHOOTING.md'; target = 'DLSSNR-TROUBLESHOOTING.md' },
    @{ source = 'docs/experimental/effects/DLSSNR-MULTIPASS.md'; target = 'DLSSNR-MULTIPASS.md' },
    @{ source = 'docs/experimental/effects/XESSFG.md'; target = 'XESSFG.md' },
    @{ source = 'docs/experimental/design/XESSFG-COMPATIBILITY-NOTICE.md'; target = 'XESSFG-COMPATIBILITY-NOTICE.md' }
)) {
    Copy-Item -LiteralPath (Join-Path $sourceRoot $guide.source) -Destination (Join-Path $stagingDir $guide.target)
}
$frayxelGuide = Join-Path $sourceRoot 'docs\experimental\effects\FRAYXELFG.md'
if ($Platform -eq 'x64' -and $featureOptions['EnableFrayxelFG'] -eq 'true' -and (Test-Path -LiteralPath $frayxelGuide -PathType Leaf)) {
    Copy-Item -LiteralPath $frayxelGuide -Destination (Join-Path $stagingDir 'FRAYXELFG.md')
}

if ($featureOptions["EnableDLSSFrameGeneration"] -eq 'true') {
    # Includes -SkipBuild: old native/mixed output must not become a new package.
    & (Join-Path $PSScriptRoot 'Test-DlssgSm86Package.ps1') -PackageDirectory $stagingDir
    . (Join-Path $PSScriptRoot 'DlssgSm86Package.ps1')
    $fgContract = Get-DlssgSm86Contract
    $featureOptions['DLSSFrameGenerationProvider'] = "dlssg_for_sm86/$($fgContract.Version)/$($fgContract.Revision)"
}
if ($featureOptions["EnableNvidiaVfx"] -eq 'true') {
    # Also protects -SkipBuild: a former full-Core output cannot silently be
    # repackaged as the Minimal four-feature distribution.
    & (Join-Path $PSScriptRoot 'Test-NvidiaVfxPackage.ps1') -PackageDirectory $stagingDir -Layout $NvidiaVfxRuntimeLayout
}
if ($Platform -eq 'x64' -and $featureOptions["EnableFSR3FrameGeneration"] -eq 'true') {
    & (Join-Path $PSScriptRoot 'Test-FSR3FGPackage.ps1') -PackageDirectory $stagingDir
}
if ($Platform -eq 'x64' -and $featureOptions["EnableFrayxelFG"] -eq 'true') {
    & (Join-Path $PSScriptRoot 'Test-FrayxelFGPackage.ps1') -PackageDirectory $stagingDir
}
if ($featureOptions["EnableFrameTrace"] -eq "true") {
    $diagnosticsDir = Join-Path $stagingDir "Diagnostics"
    New-Item -ItemType Directory -Path $diagnosticsDir -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $sourceRoot "scripts\Analyze-FrameTrace.py") -Destination $diagnosticsDir
    Copy-Item -LiteralPath (Join-Path $sourceRoot "docs\FRAME_TRACE_GUIDE.md") -Destination (Join-Path $diagnosticsDir "README.md")
}

$fileRecords = Get-StagedPayload | ForEach-Object {
    $relativePath = (Get-RelativePathCompat $stagingDir $_.FullName).Replace('\', '/')
    [ordered]@{
        path = $relativePath
        bytes = $_.Length
        sha256 = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash
        fileVersion = $_.VersionInfo.FileVersion
        productVersion = $_.VersionInfo.ProductVersion
    }
}

$sourceDate = if ($commitTimeText) {
    [DateTimeOffset]::Parse($commitTimeText).UtcDateTime
} else {
    [DateTime]::SpecifyKind([DateTime]"1970-01-01", [DateTimeKind]::Utc)
}
$manifest = [ordered]@{
    schemaVersion = 1
    package = $PackageName
    version = $Version
    commit = $commit
    sourceDirty = $sourceDirty
    sourceDateUtc = $sourceDate.ToString("o")
    configuration = $Configuration
    platform = $Platform
    featureOptions = $featureOptions
    files = @($fileRecords)
}
if ($toolchain) { $manifest['toolchain'] = $toolchain }
if ($releaseNotesSource) { $manifest['releaseNotesSource'] = $releaseNotesSource }
$manifest | ConvertTo-Json -Depth 8 | Set-Content `
    -LiteralPath $manifestPath -Encoding utf8

if (!$PrepareRelease) {
    # Move obsolete release assets out of the active version instead of leaving
    # an old ZIP/note beside a newer executable. Nothing is regenerated here.
    $oldAssets = @($zipPath, (Join-Path $stagingDir 'RELEASE-NOTES.md')) + @(
        'RELEASE_BODY.md', 'RELEASE-REVIEW.md', 'SHA256SUMS.txt', 'PACKAGE-AUDIT.json', 'DLSSNR-DLL-Options.zip' |
        ForEach-Object { Join-Path $releaseContainer $_ })
    foreach ($asset in $oldAssets) {
        if (Test-Path -LiteralPath $asset -PathType Leaf) {
            $archiveDirectory = Join-Path $backupDirectory 'release-materials'
            New-Item -ItemType Directory -Path $archiveDirectory -Force | Out-Null
            Move-Item -LiteralPath $asset -Destination (Join-Path $archiveDirectory (Split-Path $asset -Leaf))
        }
    }
    # RELEASE-NOTES may have been present before this local build's manifest.
    $manifest.files = @($manifest.files | Where-Object { $_.path -ne 'RELEASE-NOTES.md' })
    $manifest | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $manifestPath -Encoding utf8
    [ordered]@{ commit=$commit; version=$Version; runtime=$stagingDir; backup=$backupDirectory;
        distributionPrepared=$false; userStatePreserved=$true } | ConvertTo-Json |
        Set-Content -LiteralPath (Join-Path $releaseContainer 'LOCAL-DEPLOYMENT.json') -Encoding utf8
    Write-Host "Local deployment complete: $stagingDir ($commit)"
    return
}

# Normalize staging timestamps to the source commit time. Combined with the
# manifest this makes repeated packages comparable and avoids local wall-clock
# metadata in the archive.
@($fileRecords.path) + 'build-manifest.json' | ForEach-Object {
    $item = Get-Item -LiteralPath (Join-Path $stagingDir $_)
    $normalized = $false
    for ($attempt = 1; $attempt -le 5; ++$attempt) {
        try {
            $item.LastWriteTimeUtc = $sourceDate
            $normalized = $true
            break
        } catch {
            if ($attempt -lt 5) { Start-Sleep -Milliseconds 200 }
        }
    }
    if (!$normalized) {
        Write-Warning "Could not normalize timestamp for $($item.FullName); ZIP entry time remains normalized."
    }
}
# The staging root can remain briefly open in Explorer or by a recently exited
# GUI process. ZIP entries are created from its children, so the root timestamp
# does not affect archive reproducibility.
try {
    (Get-Item -LiteralPath $stagingDir).LastWriteTimeUtc = $sourceDate
} catch [System.IO.IOException] {
    Write-Warning "Could not normalize the staging root timestamp: $($_.Exception.Message)"
}

if (Test-Path -LiteralPath $zipPath) {
    Remove-Item -LiteralPath $zipPath -Force
}

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$archive = [System.IO.Compression.ZipFile]::Open(
    $zipPath, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    @($fileRecords.path) + 'build-manifest.json' | Sort-Object | ForEach-Object {
        $relativePath = $_
        $entryName = "$PackageName/$relativePath"
        $entry = $archive.CreateEntry(
            $entryName, [System.IO.Compression.CompressionLevel]::Optimal)
        $entry.LastWriteTime = [DateTimeOffset]$sourceDate

        $inputStream = [System.IO.File]::OpenRead((Join-Path $stagingDir $relativePath))
        $outputStream = $entry.Open()
        try {
            $inputStream.CopyTo($outputStream)
        } finally {
            $outputStream.Dispose()
            $inputStream.Dispose()
        }
    }
} finally {
    $archive.Dispose()
}

$zip = Get-Item -LiteralPath $zipPath
$hash = Get-FileHash -LiteralPath $zipPath -Algorithm SHA256
Write-Host "Version:           $Version"
Write-Host "Commit:            $commit"
Write-Host "Release directory: $stagingDir"
if ($IncludeSymbols) {
    Write-Host "Release symbols:   $symbolsDir"
}
Write-Host "Release ZIP:       $zipPath"
Write-Host "ZIP bytes:         $($zip.Length)"
Write-Host "SHA256:            $($hash.Hash)"
