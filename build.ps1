param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [switch]$Deploy,
    [switch]$SkipBuild,
    [string]$DeployDirectory,
    [string]$QtRoot = "$env:USERPROFILE\dev\Qt\6.8.3\mingw_64",
    [string]$MinGwRoot = "$env:USERPROFILE\dev\Qt\Tools\mingw1310_64",
    [string]$BuildDirectory
)

$ErrorActionPreference = "Stop"
$ProjectRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = if ($BuildDirectory) {
    $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($BuildDirectory)
} else {
    Join-Path $ProjectRoot "build"
}
$DistDir = Join-Path $ProjectRoot "dist"
$Compiler = Join-Path $MinGwRoot "bin\g++.exe"
$DeployTool = Join-Path $QtRoot "bin\windeployqt.exe"
$Ninja = (Get-Command ninja -ErrorAction Stop).Source

foreach ($RequiredPath in @($QtRoot, $Compiler, $DeployTool, $Ninja)) {
    if (-not (Test-Path $RequiredPath)) {
        throw "Required tool not found: $RequiredPath"
    }
}

if (-not $SkipBuild) {
    cmake -S $ProjectRoot -B $BuildDir -G Ninja `
        "-DCMAKE_BUILD_TYPE=$Configuration" `
        "-DCMAKE_PREFIX_PATH=$QtRoot" `
        "-DCMAKE_CXX_COMPILER=$Compiler" `
        "-DCMAKE_MAKE_PROGRAM=$Ninja"
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed: $LASTEXITCODE" }

    cmake --build $BuildDir
    if ($LASTEXITCODE -ne 0) { throw "CMake build failed: $LASTEXITCODE" }
}

$Executable = Join-Path $BuildDir "uart-tool-cpp.exe"
if (-not (Test-Path -LiteralPath $Executable -PathType Leaf)) {
    throw "Missing build executable: $Executable"
}
Write-Host "Build executable: $Executable"

if ($Deploy) {
    if ($DeployDirectory) {
        $DistDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($DeployDirectory)
        if (Test-Path -LiteralPath $DistDir) { throw "Deployment target already exists: $DistDir" }
    } elseif (Test-Path -LiteralPath $DistDir) {
        $locked = Get-Process -Name 'uart-tool-cpp' -ErrorAction SilentlyContinue |
            Where-Object { $_.Path -eq (Join-Path $DistDir 'uart-tool-cpp.exe') }
        if ($locked) { throw "Close the instance running from $DistDir before deploying there" }
    }
    if (Test-Path -LiteralPath $DistDir) {
        Get-ChildItem $DistDir -Force |
            Where-Object { $_.Name -ne "auto-gen" } |
            Remove-Item -Recurse -Force
    } else {
        New-Item -ItemType Directory -Path $DistDir | Out-Null
    }
    $DeployedExecutable = Join-Path $DistDir "uart-tool-cpp.exe"
    Copy-Item $Executable $DeployedExecutable
    & $DeployTool --release --compiler-runtime --no-translations $DeployedExecutable
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    $licenses = Join-Path $DistDir 'licenses'
    New-Item -ItemType Directory -Path $licenses -Force | Out-Null
    foreach ($notice in @('assets/fonts/LICENSE-Hack.md',
                          'assets/fonts/LICENSE-WenYuanFonts.md',
                          'assets/icons/easycom/LICENSE-Codicons.txt',
                          'assets/icons/easycom/LICENSE-Easycom.txt')) {
        Copy-Item -LiteralPath (Join-Path $ProjectRoot $notice) -Destination $licenses
    }
    # 图标来源与逐项映射，随包改名以便与许可证目录并排阅读。
    Copy-Item -LiteralPath (Join-Path $ProjectRoot 'assets/icons/easycom/ATTRIBUTION.md') `
        -Destination (Join-Path $licenses 'Easycom-Codicons-ATTRIBUTION.md')
    Copy-Item -LiteralPath (Join-Path $ProjectRoot 'UI_ASSET_NOTICES.md') -Destination $DistDir
    Write-Host "Deployed: $DeployedExecutable"
}