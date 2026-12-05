param(
    [ValidateSet('Run', 'Check', 'Build', 'Deploy', 'Package')]
    [string]$Mode = 'Run',
    [string]$QtRoot,
    [string]$MinGwRoot,
    [switch]$InteractiveSetup
)

$ErrorActionPreference = 'Stop'
$ProjectRoot = $PSScriptRoot

function Select-ToolRoot([string[]]$Candidates, [string]$Probe, [string]$Description) {
    foreach ($candidate in $Candidates) {
        if (!$candidate) { continue }
        if (Test-Path -LiteralPath (Join-Path $candidate $Probe) -PathType Leaf) {
            return (Get-Item -LiteralPath $candidate).FullName
        }
    }
    if ($Description) { throw "$Description not found. See README.md for installation and path options." }
}

function Get-ToolVersion([string]$Executable) {
    $lines = @(& $Executable --version)
    if ($LASTEXITCODE -ne 0 -or !$lines.Count) { throw "Version check failed: $Executable" }
    return [string]$lines[0]
}

$OriginalPath = $env:PATH
try {
    # Use the known desktop SDK and its matching tools. Explicit paths override discovery.
    $SdkRoots = @((Join-Path $env:USERPROFILE 'dev\Qt'), (Join-Path $env:USERPROFILE 'Qt'), 'C:\Qt')
    $QtKit = '6.8.3\mingw_64'
    $DeployTool = 'bin\windeployqt.exe'
    if ($QtRoot -or $env:QT_ROOT) {
        $QtCandidates = if ($QtRoot) { @($QtRoot) } else { @($env:QT_ROOT) }
        $QtRoot = Select-ToolRoot $QtCandidates $DeployTool 'Qt MinGW x64 SDK (-QtRoot / QT_ROOT)'
    } else {
        $QtCandidates = @($SdkRoots | ForEach-Object { Join-Path $_ $QtKit })
        $onPath = Get-Command windeployqt.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($onPath) {
            $pathKit = Split-Path (Split-Path $onPath.Source -Parent) -Parent
            if ((Split-Path $pathKit -Leaf) -eq 'mingw_64') { $QtCandidates += $pathKit }
        }
        $QtRoot = Select-ToolRoot $QtCandidates $DeployTool ''
        if (!$QtRoot -and $InteractiveSetup) {
            Write-Host 'Qt was not found automatically. If Qt is installed, enter the Qt folder (for example D:\Qt).'
            $location = (Read-Host 'Qt folder, or Enter for installation instructions').Trim().Trim('"')
            if ($location) {
                $QtRoot = Select-ToolRoot @((Join-Path $location $QtKit), $location) $DeployTool 'Qt MinGW x64 SDK in the specified folder'
            }
        }
        if (!$QtRoot) {
            throw 'Install Qt 6.8.3 MinGW 64-bit, Qt Serial Port, MinGW 13.1.0, CMake and Ninja from https://www.qt.io/download-qt-installer, then run this script again.'
        }
    }
    $SdkHome = Split-Path (Split-Path $QtRoot -Parent) -Parent
    $MinGwCandidates = if ($MinGwRoot) { @($MinGwRoot) } elseif ($env:MINGW_ROOT) { @($env:MINGW_ROOT) } else {
        @(@($SdkHome) + $SdkRoots | ForEach-Object { Join-Path $_ 'Tools\mingw1310_64' })
    }
    $MinGwRoot = Select-ToolRoot $MinGwCandidates 'bin\g++.exe' 'MinGW-w64 compiler (-MinGwRoot / MINGW_ROOT)'
    foreach ($component in @('Qt6', 'Qt6Widgets', 'Qt6SerialPort')) {
        $config = Join-Path $QtRoot "lib\cmake\$component\${component}Config.cmake"
        if (!(Test-Path -LiteralPath $config -PathType Leaf)) {
            throw "Missing $component in $QtRoot. Install the Qt MinGW 64-bit desktop kit and Qt Serial Port."
        }
    }

    $paths = @((Join-Path $QtRoot 'bin'), (Join-Path $MinGwRoot 'bin'))
    foreach ($sdkDirectory in @($SdkHome) + $SdkRoots) {
        foreach ($relative in @('Tools\CMake_64\bin', 'Tools\Ninja')) {
            $path = Join-Path $sdkDirectory $relative
            if (Test-Path -LiteralPath $path -PathType Container) { $paths += $path }
        }
    }
    $env:PATH = ($paths + $OriginalPath) -join [IO.Path]::PathSeparator
    $cmake = (Get-Command cmake.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1)
    $ninja = (Get-Command ninja.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1)
    if (!$cmake -or !$ninja) { throw 'Both CMake 3.21+ and Ninja are required. Install them with Qt, or put them on PATH.' }
    $cmakeVersion = Get-ToolVersion $cmake.Source
    if ($cmakeVersion -notmatch '^cmake version (\d+\.\d+\.\d+)' -or [version]$Matches[1] -lt [version]'3.21') {
        throw "CMake 3.21 or newer is required; found: $cmakeVersion"
    }
    $compiler = Join-Path $MinGwRoot 'bin\g++.exe'
    $target = [string](& $compiler -dumpmachine)
    if ($LASTEXITCODE -ne 0 -or $target -cne 'x86_64-w64-mingw32') {
        throw "An x64 MinGW-w64 compiler is required; found target: $target"
    }
    $gcc = Get-ToolVersion $compiler
    $qt = Get-ToolVersion (Join-Path $QtRoot 'bin\windeployqt.exe')
    $ninjaVersion = Get-ToolVersion $ninja.Source
    Write-Host "Qt:    $qt  ($QtRoot)"
    Write-Host "MinGW: $gcc  ($MinGwRoot)"
    Write-Host "CMake: $cmakeVersion"
    Write-Host "Ninja: $ninjaVersion"
    if ($Mode -eq 'Check') { return }

    $options = @{ QtRoot = $QtRoot; MinGwRoot = $MinGwRoot }
    if ($Mode -eq 'Package') {
        & (Join-Path $ProjectRoot 'release.ps1') @options
        if ($LASTEXITCODE -ne 0) { throw "Packaging failed: $LASTEXITCODE" }
        return
    }
    if ($Mode -in @('Run', 'Deploy')) { $options.Deploy = $true }
    & (Join-Path $ProjectRoot 'build.ps1') @options
    if ($LASTEXITCODE -ne 0) { throw "Build or deployment failed: $LASTEXITCODE" }
} finally {
    $env:PATH = $OriginalPath
}

if ($Mode -eq 'Run') {
    $dist = Join-Path $ProjectRoot 'dist'
    Start-Process -FilePath (Join-Path $dist 'uart-tool-cpp.exe') -WorkingDirectory $dist
}
