# Build and package into a fresh release directory without touching dist or user data.
param(
    [switch]$SkipBuild,
    [string]$QtRoot,
    [string]$MinGwRoot,
    [string]$BuildDirectory
)

$ErrorActionPreference = 'Stop'
$ProjectRoot = $PSScriptRoot
$ReleaseRoot = Join-Path $ProjectRoot 'release'
$cmakeLists = Get-Content (Join-Path $ProjectRoot 'CMakeLists.txt') -Raw
if ($cmakeLists -notmatch 'project\(\s*\w+\s+VERSION\s+(\d+\.\d+\.\d+)') {
    throw 'Cannot read project version from CMakeLists.txt'
}
$version = $Matches[1]
$name = "uart-tool-cpp-v$version"
$packageDir = Join-Path $ReleaseRoot $name
$zipPath = Join-Path $ReleaseRoot "$name.zip"
if ((Test-Path -LiteralPath $packageDir) -or (Test-Path -LiteralPath $zipPath)) {
    throw "Release $name already exists; refusing to overwrite an existing release or its user data"
}
New-Item -ItemType Directory -Path $ReleaseRoot -Force | Out-Null
$staging = Join-Path $ReleaseRoot ('.staging-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $staging | Out-Null
try {
    $payload = Join-Path $staging 'payload'
    $archive = Join-Path $staging "$name.zip"
    $options = @{Deploy = $true; SkipBuild = $SkipBuild; DeployDirectory = $payload}
    if ($QtRoot) { $options.QtRoot = $QtRoot }
    if ($MinGwRoot) { $options.MinGwRoot = $MinGwRoot }
    if ($BuildDirectory) { $options.BuildDirectory = $BuildDirectory }
    & (Join-Path $ProjectRoot 'build.ps1') @options
    $exe = Get-Item -LiteralPath (Join-Path $payload 'uart-tool-cpp.exe')
    if ($exe.VersionInfo.FileVersion -ne "$version.0") {
        throw "Expected executable version $version.0, got $($exe.VersionInfo.FileVersion); rebuild before packaging"
    }
    foreach ($doc in @('README.md', 'RELEASE_CHECKLIST.md')) {
        Copy-Item -LiteralPath (Join-Path $ProjectRoot $doc) -Destination $payload
    }
    Copy-Item -LiteralPath (Join-Path $ProjectRoot 'LICENSE') -Destination (Join-Path $payload 'LICENSE.txt')
    $examples = Join-Path $payload 'examples'
    New-Item -ItemType Directory -Path $examples | Out-Null
    $wifiSample = Join-Path $ProjectRoot 'examples/wifi_sta_ap_stress.py'
    $wifiText = Get-Content -LiteralPath $wifiSample -Raw -Encoding UTF8
    foreach ($setting in @('STA_SSID', 'STA_PASSWORD', 'AP_SSID', 'AP_PASSWORD')) {
        if ($wifiText -cnotmatch ('(?m)^' + $setting + ' = "YOUR_' + $setting + '"\r?$')) {
            throw "Wi-Fi example contains local settings ($setting). Build from a clean checkout and keep personal settings in a separate script."
        }
    }
    Copy-Item -LiteralPath $wifiSample -Destination $examples
    Compress-Archive -Path (Join-Path $payload '*') -DestinationPath $archive
    # Rename (rather than copy into a destination that might have appeared since the preflight).
    [IO.Directory]::Move($payload, $packageDir)
    [IO.File]::Move($archive, $zipPath)
} finally {
    # Only remove the exact private staging directory created above.
    if ((Get-Item -LiteralPath $staging).FullName -eq $staging) {
        Remove-Item -LiteralPath $staging -Recurse -Force
    }
}
Write-Host "[OK] $zipPath"
Write-Host "[OK] Extract the entire ZIP and run uart-tool-cpp.exe"
