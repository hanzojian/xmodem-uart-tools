#include "updateinstall.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUuid>

#ifdef Q_OS_WIN
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#endif

namespace {
constexpr qint64 MaxZipSize = 256ll * 1024 * 1024;
constexpr auto ReleaseExe = "uart-tool-cpp.exe";

#ifdef Q_OS_WIN
const char *const HelperScript = R"PS1(
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$zipPath = Join-Path $root 'package.zip'
$ready = Join-Path $root 'ready'
$stage = Join-Path $root 'stage'
$exeName = 'uart-tool-cpp.exe'
$ordinal = [StringComparison]::Ordinal
$ignoreCase = [StringComparison]::OrdinalIgnoreCase
$maxZip = 256MB
$maxEntry = 128MB
$maxExpanded = 512MB
$maxEntries = 256
$rootTrusted = $false

function Log([string]$message) {
    # Diagnostics must never interrupt rollback or change the commit outcome.
    if (-not $rootTrusted) { return }
    try {
        Check-Ancestors $root
        $path = Join-Path $root 'update.log'
        $null = Check-Node $path $false $false
        [IO.File]::AppendAllText($path, ('{0:o} {1}' -f [DateTime]::UtcNow,$message) + [Environment]::NewLine)
    } catch {}
}

function Attributes([string]$path) {
    try { return [int][IO.File]::GetAttributes($path) }
    catch [IO.FileNotFoundException] { return -1 }
    catch [IO.DirectoryNotFoundException] { return -1 }
}

function Check-Node([string]$path, [bool]$directory, [bool]$required) {
    $attr = Attributes $path
    if ($attr -eq -1) {
        if ($required) { throw "Missing path: $path" }
        return $false
    }
    if (($attr -band 0x440) -ne 0 -or ((($attr -band 0x10) -ne 0) -ne $directory)) {
        throw "Unexpected file type or reparse point: $path"
    }
    return $true
}

function Check-Ancestors([string]$path) {
    for ($p = $path; $p; $p = [IO.Path]::GetDirectoryName($p)) {
        $null = Check-Node $p $true $true
    }
}

function Check-Child([string]$parent, [string]$name, [bool]$directory) {
    $path = [IO.Path]::Combine($parent, $name)
    $exists = Check-Node $path $directory $false
    # Enumerate Windows' matches as well as checking attributes. Reject alternate
    # casing, DOS short-name aliases, and case twins even in case-sensitive dirs.
    $exact = $false
    foreach ($match in [IO.Directory]::EnumerateFileSystemEntries($parent)) {
        $actual = [IO.Path]::GetFileName($match)
        if ($actual.Equals($name, $ignoreCase)) {
            if (-not $actual.Equals($name, $ordinal)) { throw "Path case collision: $path" }
            $exact = $true
        }
    }
    if ($exact -ne $exists) { throw "Path alias or concurrent change: $path" }
    return $exists
}

function Wait-OldProcess {
    try { $old = [Diagnostics.Process]::GetProcessById([int]$waitPid) }
    catch [ArgumentException] { return }
    try {
        if ($old.HasExited) { return }
        try { $start = $old.StartTime.ToFileTimeUtc() }
        catch { if ($old.HasExited) { return }; throw }
        if ($start -ne [long]$waitStart) { return } # PID was reused.
        if (-not $old.WaitForExit(120000)) { throw 'The original application did not exit within 120 seconds.' }
    } finally { $old.Dispose() }
}

function Check-ZipDirectory([IO.Stream]$stream) {
    # Bounded, single-disk ZIP32, with no archive comment, as produced by release.ps1.
    # Check the central directory before ZipArchive allocates entries for it.
    $end = $stream.Length - 22
    if ($end -lt 0 -or $stream.Length -gt $maxZip) { throw 'Invalid ZIP size.' }
    $reader = [IO.BinaryReader]::new($stream, [Text.Encoding]::UTF8, $true)
    try {
        $stream.Position = $end
        if ($reader.ReadUInt32() -ne 0x06054b50 -or $reader.ReadUInt16() -ne 0 -or $reader.ReadUInt16() -ne 0) {
            throw 'Unsupported ZIP end record.'
        }
        $diskCount = $reader.ReadUInt16()
        $count = $reader.ReadUInt16()
        $size = $reader.ReadUInt32()
        $offset = $reader.ReadUInt32()
        if ($count -eq 0 -or $count -gt $maxEntries -or $count -ne $diskCount -or
            $reader.ReadUInt16() -ne 0 -or $size -gt 128KB -or ([long]$offset + $size) -ne $end) {
            throw 'Invalid or oversized ZIP directory.'
        }
        $stream.Position = $offset
        for ($i = 0; $i -lt $count; $i++) {
            $record = $stream.Position
            if ($record + 46 -gt $end -or $reader.ReadUInt32() -ne 0x02014b50) { throw 'Invalid ZIP directory entry.' }
            $stream.Position = $record + 28
            $nameBytes = $reader.ReadUInt16()
            $extraBytes = $reader.ReadUInt16()
            $commentBytes = $reader.ReadUInt16()
            $next = $record + 46 + $nameBytes + $extraBytes + $commentBytes
            if ($nameBytes -eq 0 -or $nameBytes -gt 161 -or $next -gt $end -or $reader.ReadUInt16() -ne 0) {
                throw 'Invalid ZIP entry bounds.'
            }
            $stream.Position = $next
        }
        if ($stream.Position -ne $end) { throw 'ZIP directory entry count mismatch.' }
        $stream.Position = 0
        return $count
    } finally { $reader.Dispose() }
}

function Get-PackagePlan {
    $null = Check-Node $zipPath $false $true
    $stream = [IO.File]::Open($zipPath, 'Open', 'Read', 'Read')
    try {
        $count = Check-ZipDirectory $stream
        $sha = [Security.Cryptography.SHA256]::Create()
        try { $digest = [BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', '') }
        finally { $sha.Dispose() }
        if (-not $digest.Equals($expectedHash, $ignoreCase)) { throw 'Update package SHA-256 mismatch.' }
        $stream.Position = 0
        $zip = [IO.Compression.ZipArchive]::new($stream, 'Read', $true)
        try {
            $pluginDirs = @('platforms','imageformats','iconengines','styles','tls','networkinformation','generic')
            $allowedDirs = $pluginDirs + @('licenses','examples')
            $rootFiles = @($exeName,'D3Dcompiler_47.dll','opengl32sw.dll','libgcc_s_seh-1.dll',
                'libstdc++-6.dll','libwinpthread-1.dll','LICENSE.txt','README.md','RELEASE_CHECKLIST.md','UI_ASSET_NOTICES.md')
            $required = @($exeName,'Qt6Core.dll','Qt6Gui.dll','Qt6Network.dll','Qt6SerialPort.dll','Qt6Svg.dll',
                'Qt6Widgets.dll','libgcc_s_seh-1.dll','libstdc++-6.dll','libwinpthread-1.dll','platforms/qwindows.dll')
            $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
            $entries = [Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)
            [long]$expanded = 0
            if ($zip.Entries.Count -ne $count) { throw 'ZIP entry count mismatch.' }
            foreach ($entry in $zip.Entries) {
                $name = $entry.FullName
                $dir = $name.EndsWith('/', $ordinal)
                if ($dir) { $name = $name.Substring(0, $name.Length - 1) }
                $parts = $name.Split('/')
                foreach ($part in $parts) {
                    if ($part -cnotmatch '\A[A-Za-z0-9][A-Za-z0-9_.+-]{0,79}\z' -or $part.EndsWith('.') -or
                        $part -match '\A(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])(\.|\z)') {
                        throw "Invalid Windows path in ZIP: $name"
                    }
                }
                if (-not $seen.Add($name)) { throw "Duplicate or case-colliding ZIP path: $name" }
                $attr = $entry.ExternalAttributes
                $unixType = ($attr -shr 16) -band 0xf000
                if (($attr -band 0x440) -ne 0 -or ((($attr -band 0x10) -ne 0) -and -not $dir) -or
                    ($unixType -ne 0 -and (($dir -and $unixType -ne 0x4000) -or (-not $dir -and $unixType -ne 0x8000)))) {
                    throw "Unsupported ZIP entry type: $name"
                }
                if ($dir) {
                    if ($parts.Count -ne 1 -or $allowedDirs -cnotcontains $name -or $entry.Length -ne 0) { throw "Unexpected ZIP directory: $name" }
                    continue
                }
                $allowed = $false
                if ($parts.Count -eq 1) {
                    $allowed = ($rootFiles -ccontains $name -or $name -cmatch '\AQt6[A-Za-z0-9]+\.dll\z')
                } elseif ($parts.Count -eq 2) {
                    $allowed = (($pluginDirs -ccontains $parts[0] -and $parts[1] -cmatch '\Aq[A-Za-z0-9_-]+\.dll\z') -or
                        ($parts[0] -ceq 'licenses' -and $parts[1] -cmatch '\A[A-Za-z0-9_-]+\.(md|txt)\z') -or
                        $name -ceq 'examples/wifi_sta_ap_stress.py')
                }
                if (-not $allowed) { throw "Unexpected ZIP file: $name" }
                if ($entry.Length -le 0 -or $entry.Length -gt $maxEntry -or $entry.CompressedLength -le 0 -or
                    $entry.CompressedLength -gt $stream.Length) { throw "Invalid ZIP entry size: $name" }
                $expanded += $entry.Length
                if ($expanded -gt $maxExpanded) { throw 'Uncompressed ZIP size exceeds the limit.' }
                $entries.Add($name, $entry)
            }
            foreach ($name in $required) { if (-not $entries.ContainsKey($name)) { throw "Required release file is missing: $name" } }

            $null = [IO.Directory]::CreateDirectory($stage)
            $buffer = [byte[]]::new(65536)
            $plan = [Collections.Generic.List[object]]::new()
            foreach ($name in ($entries.Keys | Sort-Object -CaseSensitive)) {
                $entry = $entries[$name]
                $item = [pscustomobject]@{ Name=$name; Index=$plan.Count; Target=$null; Parent=$null; Present=$false; Saved=$false; Published=$false }
                $staged = Join-Path $stage ([string]$item.Index)
                $inputStream = $entry.Open()
                try {
                    $output = [IO.File]::Open($staged, 'CreateNew', 'Write', 'None')
                    try {
                        [long]$written = 0
                        while (($n = $inputStream.Read($buffer, 0, $buffer.Length)) -gt 0) {
                            $written += $n
                            if ($written -gt $entry.Length) { throw "ZIP entry exceeds declared size: $name" }
                            $output.Write($buffer, 0, $n)
                        }
                        if ($written -ne $entry.Length) { throw "Truncated ZIP entry: $name" }
                    } finally { $output.Dispose() }
                } finally { $inputStream.Dispose() }
                if ($name -ceq $exeName) {
                    $ver = [Diagnostics.FileVersionInfo]::GetVersionInfo($staged)
                    if ($ver.FileVersion -cne ($expectedVersion + '.0')) { throw 'Staged executable version mismatch.' }
                }
                $plan.Add($item)
            }
            return $plan.ToArray()
        } finally { $zip.Dispose() }
    } finally { $stream.Dispose() }
}

function Start-App([string]$arguments) {
    Check-Ancestors $install
    if (-not (Check-Child $install $exeName $false)) { throw 'Executable missing before launch.' }
    $info = [Diagnostics.ProcessStartInfo]::new($exePath, $arguments)
    $info.WorkingDirectory = $install
    $info.UseShellExecute = $false
    # Don't impose the helper's restricted module search path on the application.
    if ($originalModulePath) { $info.EnvironmentVariables['PSModulePath'] = $originalModulePath }
    else { $info.EnvironmentVariables.Remove('PSModulePath') }
    $proc = [Diagnostics.Process]::Start($info)
    if ($null -eq $proc) { throw 'Application launch returned no process.' }
    return $proc
}

function Wait-Ready($proc) {
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while ($clock.ElapsedMilliseconds -lt 30000) {
        if ($proc.HasExited) { throw "Replacement exited before acknowledgement ($($proc.ExitCode))." }
        if (Check-Node $ready $false $false) {
            $ack = [IO.File]::Open($ready, 'Open', 'Read', 'Read')
            try {
                if ($ack.Length -ne 32) { throw 'Invalid ready marker length.' }
                $reader = [IO.StreamReader]::new($ack, [Text.Encoding]::ASCII, $false)
                try { if ($reader.ReadToEnd() -cne $token) { throw 'Invalid ready token.' } }
                finally { $reader.Dispose() }
            } finally { $ack.Dispose() }
            if ($proc.HasExited) { throw 'Replacement exited while acknowledging startup.' }
            return
        }
        [Threading.Thread]::Sleep(100)
    }
    throw 'Replacement did not acknowledge startup within 30 seconds.'
}

function Clear-WorkFiles([string]$dir, [string]$pattern) {
    Check-Ancestors ([IO.Path]::GetDirectoryName($dir))
    if (-not (Check-Node $dir $true $false)) { return }
    foreach ($path in [IO.Directory]::EnumerateFileSystemEntries($dir)) {
        if ([IO.Path]::GetFileName($path) -cnotmatch $pattern) { throw "Unexpected transaction artifact: $path" }
        if (Check-Node $path $false $false) { [IO.File]::Delete($path) }
    }
    [IO.Directory]::Delete($dir, $false)
}

$mutex = $null
$held = $false
$restartOld = $false
$ownsPending = $false
$preservePending = $false
$started = $null
$plan = @()
$createdDirs = [Collections.Generic.List[string]]::new()
$result = 1
try {
    Check-Ancestors $root
    $rootTrusted = $true
    if ($install -cnotmatch '\A[A-Za-z]:\\' -or $install.Length -gt 220) { throw 'Installation path is not a supported local path.' }
    $drive = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($install))
    if ($drive.DriveType -notin @([IO.DriveType]::Fixed, [IO.DriveType]::Removable)) { throw 'Installation must be on a local disk.' }
    Check-Ancestors $install
    $exePath = Join-Path $install $exeName
    $pendingName = '.uart-tool-ota-pending'
    $pending = Join-Path $install $pendingName
    $mutex = [Threading.Mutex]::new($false, ('Global\uart-tool-ota-' + $lockId))
    try { $held = $mutex.WaitOne(0) }
    catch [Threading.AbandonedMutexException] { $held = $true }
    if (-not $held) { throw 'Another helper already owns this installation.' }
    if (Check-Child $install $pendingName $true) { throw "An interrupted transaction requires inspection: $pending" }
    Log 'Waiting for the original application.'
    Wait-OldProcess
    $restartOld = $true
    if (-not (Check-Child $install $exeName $false)) { throw 'Installed application is missing.' }

    Add-Type -AssemblyName System.IO.Compression
    Log 'Validating SHA-256, package layout, and executable version.'
    $plan = @(Get-PackagePlan)
    $dirs = [Collections.Generic.Dictionary[string,bool]]::new([StringComparer]::Ordinal)
    foreach ($item in $plan) {
        $parts = $item.Name.Split('/')
        $item.Parent = $install
        $parentExists = $true
        if ($parts.Count -eq 2) {
            if (-not $dirs.ContainsKey($parts[0])) { $dirs.Add($parts[0], (Check-Child $install $parts[0] $true)) }
            $parentExists = $dirs[$parts[0]]
            $item.Parent = Join-Path $install $parts[0]
        }
        $item.Target = Join-Path $item.Parent $parts[-1]
        if ($item.Target.Length -gt 240) { throw "Installation target path is too long: $($item.Target)" }
        if ($parentExists) { $item.Present = Check-Child $item.Parent $parts[-1] $false }
    }
    if (Check-Child $install $pendingName $true) { throw 'Another transaction directory appeared.' }
    # Prepare complete replacements on the installation volume before touching
    # the live files. Original files are moved, not overwritten or copied back.
    # The on-disk plan plus numbered originals are retained if rollback cannot finish.
    New-Item -Path $pending -ItemType Directory -ErrorAction Stop | Out-Null
    $ownsPending = $true
    Check-Ancestors $pending
    $journal = [Collections.Generic.List[string]]::new()
    foreach ($dir in $dirs.Keys) { if (-not $dirs[$dir]) { $journal.Add("directory`t$dir") } }
    foreach ($item in $plan) {
        [IO.File]::Copy((Join-Path $stage ([string]$item.Index)), (Join-Path $pending ('new-' + $item.Index)), $false)
        $journal.Add("$($item.Index)`t$($item.Present)`t$($item.Name)")
    }
    [IO.File]::WriteAllLines((Join-Path $pending 'plan.tsv'), $journal)
    Log 'Publishing replacement files.'
    foreach ($dir in $dirs.Keys) {
        if (-not $dirs[$dir]) {
            Check-Ancestors $install
            if (Check-Child $install $dir $true) { throw "Installation directory appeared during update: $dir" }
            New-Item -Path (Join-Path $install $dir) -ItemType Directory -ErrorAction Stop | Out-Null
            $createdDirs.Add((Join-Path $install $dir))
        }
    }
    foreach ($item in $plan) {
        Check-Ancestors $pending
        Check-Ancestors $item.Parent
        $exists = Check-Child $item.Parent ([IO.Path]::GetFileName($item.Target)) $false
        if ($exists -ne $item.Present) { throw "Installation changed during update: $($item.Target)" }
        if ($item.Present) {
            [IO.File]::Move($item.Target, (Join-Path $pending ('old-' + $item.Index)))
            $item.Saved = $true
        }
        [IO.File]::Move((Join-Path $pending ('new-' + $item.Index)), $item.Target)
        $item.Published = $true
    }
    if ((Attributes $ready) -ne -1) { throw 'Ready marker unexpectedly exists.' }
    Log 'Starting replacement and waiting for acknowledgement.'
    $started = Start-App ('--ota-ready "' + $ready + '" ' + $token)
    Wait-Ready $started
    [IO.File]::WriteAllText((Join-Path $pending 'committed'), $token)
    $restartOld = $false
    $result = 0
    Log 'Update acknowledged and committed.'
} catch {
    Log ('Update failed: ' + $_.Exception.Message)
    if ($ownsPending) {
        if ($null -ne $started) {
            try {
                if (-not $started.HasExited) {
                    try { $started.Kill() } catch { if (-not $started.HasExited) { throw } }
                    if (-not $started.WaitForExit(10000)) { throw 'Replacement did not stop.' }
                }
            } catch { $preservePending = $true; Log ('Could not stop replacement: ' + $_.Exception.Message) }
        }
        # Try every restore even if a different path failed to roll back.
        for ($i = $plan.Count - 1; $i -ge 0; $i--) {
            $item = $plan[$i]
            if (-not ($item.Saved -or $item.Published)) { continue }
            try {
                Check-Ancestors $item.Parent
                $exists = Check-Child $item.Parent ([IO.Path]::GetFileName($item.Target)) $false
                $backup = $null
                if ($item.Saved) {
                    Check-Ancestors $pending
                    $backup = Join-Path $pending ('old-' + $item.Index)
                    $null = Check-Node $backup $false $true
                }
                if ($item.Published -and $exists) { [IO.File]::Delete($item.Target) }
                if ($backup) { [IO.File]::Move($backup, $item.Target) }
            } catch { $preservePending = $true; Log ('Rollback failed for ' + $item.Name + ': ' + $_.Exception.Message) }
        }
        for ($i = $createdDirs.Count - 1; $i -ge 0; $i--) {
            try {
                Check-Ancestors $install
                if (Check-Node $createdDirs[$i] $true $false) { [IO.Directory]::Delete($createdDirs[$i], $false) }
            } catch { $preservePending = $true; Log ('Could not remove newly created directory: ' + $_.Exception.Message) }
        }
        if ($preservePending) {
            $restartOld = $false
            Log "Recovery incomplete; retained originals and plan at $pending. Not restarting a partially restored installation."
        } else { Log 'Rollback complete.' }
    }
    if ($restartOld) {
        try { (Start-App '').Dispose() }
        catch { Log ('Could not restart original application: ' + $_.Exception.Message) }
    }
} finally {
    if ($null -ne $started) { $started.Dispose() }
    if ($ownsPending -and -not $preservePending) {
        try { Clear-WorkFiles $pending '\A((old|new)-[0-9]+|plan\.tsv|committed)\z' }
        catch { Log ('Could not remove transaction artifacts: ' + $_.Exception.Message) }
    }
    if ($held) { $mutex.ReleaseMutex() }
    if ($null -ne $mutex) { $mutex.Dispose() }
    try { Clear-WorkFiles $stage '\A[0-9]+\z' } catch { Log ('Stage cleanup failed: ' + $_.Exception.Message) }
    foreach ($p in @($zipPath, $ready)) {
        try {
            Check-Ancestors $root
            if (Check-Node $p $false $false) { [IO.File]::Delete($p) }
        } catch { Log ('Temporary cleanup failed: ' + $_.Exception.Message) }
    }
}
exit $result
)PS1";

QByteArray psValue(const char *name, const QString &value)
{
    // Only Base64 and static text enter the script grammar. This avoids -File
    // parameter parsing ambiguities and insertion of executable PowerShell text.
    return QByteArray("$") + name + " = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('"
        + value.toUtf8().toBase64() + "'))\n";
}

QString trustedSystemDirectory()
{
    wchar_t path[MAX_PATH];
    const UINT len = GetSystemDirectoryW(path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
        return {};
    return QString::fromWCharArray(path, len);
}

bool noReparseAncestors(const QString &path)
{
    QString current = QDir::fromNativeSeparators(path);
    for (;;) {
        const QString native = QDir::toNativeSeparators(current);
        const DWORD attr = GetFileAttributesW(reinterpret_cast<const wchar_t *>(native.utf16()));
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT))
            return false;
        QDir dir(current);
        if (dir.isRoot())
            return true;
        if (!dir.cdUp() || dir.absolutePath() == current)
            return false;
        current = dir.absolutePath();
    }
}

QString directoryIdentity(const QString &nativePath)
{
    const HANDLE dir = CreateFileW(reinterpret_cast<const wchar_t *>(nativePath.utf16()), 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (dir == INVALID_HANDLE_VALUE)
        return {};
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(dir, &info);
    CloseHandle(dir);
    if (!ok || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return {};
    return QStringLiteral("%1-%2-%3").arg(info.dwVolumeSerialNumber).arg(info.nFileIndexHigh).arg(info.nFileIndexLow);
}
#endif

bool fail(QString *error, const QString &message)
{
    if (error != nullptr)
        *error = message;
    return false;
}
} // namespace

namespace UpdateInstall {

QString workRoot()
{
    return QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation))
        .filePath(QStringLiteral("uart-tool-update"));
}

bool looksLikeReleaseZip(const QString &zipPath, QString *error)
{
    const QFileInfo info(zipPath);
    if (!info.isFile() || info.isSymLink() || info.size() <= 0 || info.size() > MaxZipSize)
        return fail(error, QStringLiteral("安装包不存在，不是普通文件，或大小超出限制。"));
    if (!info.fileName().endsWith(QStringLiteral(".zip"), Qt::CaseInsensitive))
        return fail(error, QStringLiteral("安装包不是 ZIP 文件。"));
    return true;
}

bool launch(const QString &zipPath, const QString &installDir, const QString &exeName,
            const QString &expectedVersion, const QString &sha256, QString *error, QString *helperDir)
{
#ifndef Q_OS_WIN
    Q_UNUSED(zipPath); Q_UNUSED(installDir); Q_UNUSED(exeName); Q_UNUSED(expectedVersion);
    Q_UNUSED(sha256); Q_UNUSED(helperDir);
    return fail(error, QStringLiteral("自动安装仅支持 Windows。"));
#else
    if (!looksLikeReleaseZip(zipPath, error))
        return false;
    static const QRegularExpression versionPattern(QStringLiteral("\\A(0|[1-9][0-9]{0,4})\\.(0|[1-9][0-9]{0,4})\\.(0|[1-9][0-9]{0,4})\\z"));
    static const QRegularExpression hashPattern(QStringLiteral("\\A[0-9a-fA-F]{64}\\z"));
    if (exeName != QLatin1String(ReleaseExe) || !versionPattern.match(expectedVersion).hasMatch() || !hashPattern.match(sha256).hasMatch())
        return fail(error, QStringLiteral("更新的程序名、版本或校验值无效。"));
    for (const QString &part : expectedVersion.split(QLatin1Char('.'))) {
        if (part.toUInt() > 65535)
            return fail(error, QStringLiteral("更新版本超出 Windows 文件版本范围。"));
    }

    const QString install = QDir::toNativeSeparators(QDir::cleanPath(installDir));
    if (install.size() < 3 || install.size() > 220 || !install[0].isLetter() || install[1] != QLatin1Char(':')
        || install[2] != QLatin1Char('\\') || install != QDir::toNativeSeparators(QDir::cleanPath(QCoreApplication::applicationDirPath()))
        || GetDriveTypeW(reinterpret_cast<const wchar_t *>(install.left(3).utf16())) == DRIVE_REMOTE
        || !noReparseAncestors(install))
        return fail(error, QStringLiteral("安装目录无效或包含重解析点。"));
    const QString pending = QDir(install).filePath(QStringLiteral(".uart-tool-ota-pending"));
    const QString nativePending = QDir::toNativeSeparators(pending);
    const DWORD pendingAttributes = GetFileAttributesW(reinterpret_cast<const wchar_t *>(nativePending.utf16()));
    if (pendingAttributes != INVALID_FILE_ATTRIBUTES)
        return fail(error, QStringLiteral("安装目录存在未清理的更新事务，请先检查：%1").arg(nativePending));
    const QString lockId = directoryIdentity(install);
    FILETIME created{}, exited{}, kernel{}, user{};
    if (lockId.isEmpty() || !GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
        return fail(error, QStringLiteral("无法确认更新进程或安装目录标识。"));
    ULARGE_INTEGER creationTime{};
    creationTime.LowPart = created.dwLowDateTime;
    creationTime.HighPart = created.dwHighDateTime;

    const QString systemDir = trustedSystemDirectory();
    const QDir psDir(QDir(systemDir).filePath(QStringLiteral("WindowsPowerShell/v1.0")));
    const QString powershell = psDir.absoluteFilePath(QStringLiteral("powershell.exe"));
    if (systemDir.isEmpty() || !QFileInfo(powershell).isFile())
        return fail(error, QStringLiteral("找不到 Windows 系统 PowerShell。"));

    const QString tempParent = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    if (tempParent.isEmpty() || !noReparseAncestors(tempParent))
        return fail(error, QStringLiteral("临时目录无效或包含重解析点。"));
    QTemporaryDir root(QDir(tempParent).filePath(QStringLiteral("uart-tool-ota-XXXXXXXXXXXX")));
    if (!root.isValid())
        return fail(error, QStringLiteral("无法创建更新助手专用目录。"));
    const QDir helper(root.path());
    // Copy before returning: the caller may own the download in a QTemporaryDir.
    // Bound the copy itself in case its source changes after the initial check.
    {
        QFile input(zipPath);
        QFile output(helper.filePath(QStringLiteral("package.zip")));
        if (!input.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            return fail(error, QStringLiteral("无法为更新助手复制安装包。"));
        qint64 copied = 0;
        char buffer[64 * 1024];
        for (;;) {
            const qint64 n = input.read(buffer, sizeof buffer);
            if (n == 0)
                break;
            if (n < 0 || (copied += n) > MaxZipSize || output.write(buffer, n) != n)
                return fail(error, QStringLiteral("复制安装包失败或大小超出限制。"));
        }
        if (copied <= 0 || !output.flush())
            return fail(error, QStringLiteral("无法保存更新助手的安装包。"));
    }

    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    const QString script = helper.filePath(QStringLiteral("apply-update.ps1"));
    {
        const QByteArray contents = QByteArray("\xEF\xBB\xBF")
            + psValue("install", install)
            + psValue("lockId", lockId)
            + psValue("waitPid", QString::number(QCoreApplication::applicationPid()))
            + psValue("waitStart", QString::number(creationTime.QuadPart))
            + psValue("expectedVersion", expectedVersion)
            + psValue("expectedHash", sha256)
            + psValue("token", QUuid::createUuid().toString(QUuid::Id128).toLower())
            + psValue("originalModulePath", environment.value(QStringLiteral("PSModulePath")))
            + HelperScript;
        QFile file(script);
        if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly) || file.write(contents) != contents.size() || !file.flush())
            return fail(error, QStringLiteral("无法保存更新脚本。"));
    }

    // Start without a profile, user modules, shell resolution or an elevation verb.
    environment.insert(QStringLiteral("PSModulePath"), QDir::toNativeSeparators(psDir.filePath(QStringLiteral("Modules"))));
    QProcess process;
    process.setProgram(powershell);
    process.setArguments({QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
                          QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
                          QStringLiteral("-WindowStyle"), QStringLiteral("Hidden"),
                          QStringLiteral("-File"), QDir::toNativeSeparators(script)});
    process.setProcessEnvironment(environment);
    process.setWorkingDirectory(root.path());
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags = (args->flags & ~CREATE_NEW_CONSOLE) | CREATE_NO_WINDOW;
    });
    if (!process.startDetached())
        return fail(error, QStringLiteral("无法启动更新助手。"));
    root.setAutoRemove(false);
    if (helperDir != nullptr)
        *helperDir = root.path();
    return true;
#endif
}

} // namespace UpdateInstall
