param(
    [switch]$KeepRuntimeData,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
$ProjectRoot = $PSScriptRoot
$LogRoot = Join-Path $ProjectRoot 'logs'
$Timestamp = Get-Date -Format 'yyyyMMdd_HHmmss'

function Remove-Target([string]$Path, [string]$Reason) {
    if (-not (Test-Path -LiteralPath $Path)) { return }
    if ($DryRun) {
        Write-Host "[DryRun] 将删除: $Path ($Reason)"
        return
    }
    Write-Host "删除: $Path ($Reason)"
    Remove-Item -LiteralPath $Path -Recurse -Force
}

# 与 easycom 的 scripts/clean.py 对应：清理运行数据；本工程额外清理可再生成的构建产物。
# 不触碰 release/（发行 ZIP 与最新可运行目录）和 logs/（历史日志归档）。
$buildDirs = Get-ChildItem -LiteralPath $ProjectRoot -Directory -Force -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -eq 'build' -or $_.Name -like 'build-*' }
$distDir = Join-Path $ProjectRoot 'dist'
$rootAutoGen = Join-Path $ProjectRoot 'auto-gen'

if (-not $KeepRuntimeData) {
    Remove-Target $rootAutoGen '项目根目录运行配置/日志'
}

foreach ($target in @($buildDirs) + @((Get-Item -LiteralPath $distDir -ErrorAction SilentlyContinue))) {
    if ($null -eq $target) { continue }
    $autoGen = Join-Path $target.FullName 'auto-gen'
    if ($KeepRuntimeData -and (Test-Path -LiteralPath $autoGen)) {
        if ($DryRun) {
            Write-Host "[DryRun] 将保留运行数据: $autoGen"
        } else {
            $backupRoot = Join-Path $LogRoot ("clean-backup-" + $Timestamp)
            New-Item -ItemType Directory -Path $backupRoot -Force | Out-Null
            $dest = Join-Path $backupRoot ($target.Name + '-auto-gen')
            Move-Item -LiteralPath $autoGen -Destination $dest
            Write-Host "保留运行数据: $dest"
        }
    }
    Remove-Target $target.FullName '可再生成的构建/部署目录'
}

if ($DryRun) {
    Write-Host '[DryRun] 未删除任何文件。'
} else {
    Write-Host '清理完成。默认不会触碰 release/ 和 logs/。'
}
