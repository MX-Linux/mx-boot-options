/**********************************************************************
 *  helper.cpp
 **********************************************************************
 * Copyright (C) 2026-2026 MX Authors
 *
 * Authors: Adrian
 *          MX Linux <http://mxlinux.org>
 *          OpenAI Codex
 *
 * This is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this package. If not, see <http://www.gnu.org/licenses/>.
 **********************************************************************/

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>
#include <QStorageInfo>
#include <QTemporaryFile>
#include <QThread>

#include "common.h"

#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
struct ProcessResult
{
    bool started = false;
    bool timedOut = false;
    int exitCode = 1;
    QProcess::ExitStatus exitStatus = QProcess::NormalExit;
    QByteArray standardOutput;
    QByteArray standardError;
};

void writeAndFlush(FILE *stream, const QByteArray &data)
{
    if (!data.isEmpty()) {
        std::fwrite(data.constData(), 1, static_cast<size_t>(data.size()), stream);
        std::fflush(stream);
    }
}

void printError(const QString &message)
{
    writeAndFlush(stderr, message.toUtf8() + '\n');
}

[[nodiscard]] const QHash<QString, QStringList> &allowedCommands()
{
    static const QHash<QString, QStringList> commands {
        {"apt-get", {"/usr/bin/apt-get"}},
        {"cryptsetup", {"/usr/sbin/cryptsetup", "/sbin/cryptsetup", "/usr/bin/cryptsetup"}},
        {"dpkg-query", {"/usr/bin/dpkg-query"}},
        {"grub-editenv", {"/usr/bin/grub-editenv", "/sbin/grub-editenv", "/usr/sbin/grub-editenv"}},
        {"grub-mkconfig", {"/usr/sbin/grub-mkconfig", "/sbin/grub-mkconfig", "/usr/bin/grub-mkconfig"}},
        {"grub-reboot", {"/usr/sbin/grub-reboot", "/sbin/grub-reboot", "/usr/bin/grub-reboot"}},
        {"grub-set-default", {"/usr/sbin/grub-set-default", "/sbin/grub-set-default", "/usr/bin/grub-set-default"}},
        {"journalctl", {"/usr/bin/journalctl", "/bin/journalctl"}},
        {"live-grubsave", {"/usr/local/bin/live-grubsave", "/usr/bin/live-grubsave"}},
        {"lsblk", {"/usr/bin/lsblk", "/bin/lsblk"}},
        {"mkdir", {"/usr/bin/mkdir", "/bin/mkdir"}},
        {"mkinitcpio", {"/usr/bin/mkinitcpio"}},
        {"mount", {"/usr/bin/mount", "/bin/mount"}},
        {"pacman", {"/usr/bin/pacman"}},
        {"plymouth", {"/usr/bin/plymouth", "/bin/plymouth"}},
        {"plymouth-set-default-theme",
         {"/usr/sbin/plymouth-set-default-theme", "/sbin/plymouth-set-default-theme", "/usr/bin/plymouth-set-default-theme"}},
        {"plymouthd", {"/usr/sbin/plymouthd", "/sbin/plymouthd", "/usr/bin/plymouthd"}},
        {"rmdir", {"/usr/bin/rmdir", "/bin/rmdir"}},
        {"true", {"/usr/bin/true", "/bin/true"}},
        {"umount", {"/usr/bin/umount", "/bin/umount"}},
        {"update-grub", {"/usr/sbin/update-grub", "/sbin/update-grub", "/usr/bin/update-grub"}},
        {"update-initramfs", {"/usr/sbin/update-initramfs", "/sbin/update-initramfs", "/usr/bin/update-initramfs"}},
        {"update-rc.d", {"/usr/sbin/update-rc.d", "/sbin/update-rc.d", "/usr/bin/update-rc.d"}},
    };
    return commands;
}

// The unprivileged user on whose behalf the helper runs. pkexec sets PKEXEC_UID to the real caller
// and sanitizes the environment, so the value is trustworthy when running elevated; without it (direct
// invocation, e.g. by root) fall back to the real uid.
[[nodiscard]] uid_t invokingUid()
{
    const QByteArray pkexecUid = qgetenv("PKEXEC_UID");
    if (!pkexecUid.isEmpty()) {
        bool ok = false;
        const uint uid = pkexecUid.toUInt(&ok);
        if (ok) {
            return uid;
        }
    }
    return getuid();
}

// Anything the helper runs or enters as root must not be controllable by the invoking user: not owned
// by them (they cannot create files owned by anyone else without already being root) and not writable
// by group/other. This blocks staged targets (e.g. a crafted chroot tree or a replaced binary) while
// still accepting system files with shifted ownership (NFS root_squash, ID-mapped mounts, containers),
// which a root-ownership requirement would wrongly reject.
[[nodiscard]] bool isSafeFromInvokingUser(const QString &path)
{
    const uid_t callerUid = invokingUid();
    if (callerUid == 0) {
        return QFileInfo::exists(path); // a root caller is fully trusted
    }
    const QFileInfo info(path);
    if (!info.exists() || info.ownerId() == callerUid) {
        return false;
    }
    return !(info.permissions() & (QFile::WriteGroup | QFile::WriteOther));
}

[[nodiscard]] QString resolveHostBinary(const QStringList &candidates, const QString &rootPath = {})
{
    for (const QString &candidate : candidates) {
        const QString fullPath = rootPath.isEmpty() ? candidate : rootPath + candidate;
        const QFileInfo info(fullPath);
        if (info.exists() && info.isExecutable() && isSafeFromInvokingUser(fullPath)) {
            return candidate;
        }
    }
    return {};
}

[[nodiscard]] int commandTimeoutMs(const QString &command)
{
    if (command == QLatin1String("apt-get") || command == QLatin1String("pacman")) {
        return -1;
    }
    if (command == QLatin1String("grub-mkconfig") || command == QLatin1String("update-grub")
        || command == QLatin1String("mkinitcpio") || command == QLatin1String("update-initramfs")) {
        return 10 * 60 * 1000;
    }
    return 60 * 1000;
}

[[nodiscard]] ProcessResult runProcess(const QString &program, const QStringList &args, int timeoutMs = 60 * 1000,
                                       const QByteArray &input = {})
{
    ProcessResult result;

    QProcess process;
    process.start(program, args, QIODevice::ReadWrite);
    if (!process.waitForStarted(30000)) {
        result.standardError = QString("Failed to start %1").arg(program).toUtf8();
        result.exitCode = EXIT_CODE_HELPER_UNAVAILABLE;
        return result;
    }

    result.started = true;
    if (!input.isEmpty()) {
        process.write(input);
    }
    process.closeWriteChannel();

    const bool finished = timeoutMs < 0 ? process.waitForFinished(-1) : process.waitForFinished(timeoutMs);
    if (!finished) {
        result.timedOut = true;
        process.terminate();
        if (!process.waitForFinished(5000)) {
            process.kill();
            process.waitForFinished(5000);
        }
        result.exitCode = 124;
    }
    result.exitStatus = process.exitStatus();
    if (!result.timedOut) {
        result.exitCode = process.exitCode();
    }
    if (result.exitCode == 126 || result.exitCode == 127) {
        result.exitCode = EXIT_CODE_HELPER_UNAVAILABLE;
    }
    result.standardOutput = process.readAllStandardOutput();
    result.standardError = process.readAllStandardError();
    if (result.timedOut) {
        result.standardError += QString("Command timed out after %1 seconds: %2\n")
                                    .arg(timeoutMs / 1000)
                                    .arg(program)
                                    .toUtf8();
    }
    return result;
}

[[nodiscard]] int relayResult(const ProcessResult &result)
{
    writeAndFlush(stdout, result.standardOutput);
    writeAndFlush(stderr, result.standardError);
    if (!result.started) {
        return result.exitCode;
    }
    if (result.timedOut) {
        return result.exitCode;
    }
    return result.exitStatus == QProcess::NormalExit ? result.exitCode : 1;
}

// A --root target must be the root of a mounted system: absolute, and once resolved, not controllable
// by the invoking user. This rejects directories the caller owns or can write to (including /tmp-style
// sticky directories), which they could otherwise populate with binaries for the helper to execute
// via chroot.
[[nodiscard]] bool isValidRootPath(const QString &rootPath)
{
    if (rootPath.isEmpty()) {
        return true;
    }
    if (!QDir::isAbsolutePath(rootPath)) {
        return false;
    }
    const QString canonical = QDir(rootPath).canonicalPath();
    return !canonical.isEmpty() && isSafeFromInvokingUser(canonical);
}

[[nodiscard]] QString pathInTarget(const QString &rootPath, const QString &path)
{
    if (rootPath.isEmpty()) {
        return path;
    }
    return rootPath + path;
}

[[nodiscard]] bool isAllowedReadFilePath(const QString &path)
{
    static const QSet<QString> allowedPaths {
        "/boot/grub/grub.cfg",
        "/etc/default/grub",
        "/run/rc.log",
        "/var/log/boot",
        "/var/log/boot.log",
    };
    return allowedPaths.contains(path);
}

[[nodiscard]] bool isAllowedAppendPath(const QString &path)
{
    return path == QLatin1String("/etc/default/rcS");
}

[[nodiscard]] bool isAllowedWriteFilePath(const QString &path)
{
    return path == QLatin1String("/etc/default/grub");
}

[[nodiscard]] bool resolvesWithinTarget(const QString &rootPath, const QString &requestedPath, const QString &resolvedPath)
{
    if (resolvedPath.isEmpty()) {
        return false;
    }

    if (rootPath.isEmpty()) {
        return resolvedPath == requestedPath;
    }

    const QString canonicalRoot = QDir(rootPath).canonicalPath();
    return !canonicalRoot.isEmpty() && (resolvedPath == canonicalRoot + requestedPath
                                        || resolvedPath.startsWith(canonicalRoot + requestedPath + '/'));
}

[[nodiscard]] QByteArray readHelperInput()
{
    QFile input;
    if (!input.open(stdin, QIODevice::ReadOnly)) {
        return {};
    }
    return input.readAll();
}

[[nodiscard]] QString resolveChrootBinary()
{
    static const QStringList chrootCandidates {"/usr/sbin/chroot", "/usr/bin/chroot", "/bin/chroot"};
    return resolveHostBinary(chrootCandidates);
}

// Mount roots live in /run so a caller cannot rename the directory between
// validation and the privileged mount, backup or unmount operation.
QString targetPrefix() {
    return QStringLiteral("/run/mx-boot-options-%1-").arg(invokingUid());
}

bool isTargetDirectory(const QString &path) {
    static const QRegularExpression suffix(QStringLiteral("^[A-Za-z0-9]{6}$"));
    return path.startsWith(targetPrefix()) && suffix.match(path.mid(targetPrefix().size())).hasMatch();
}

bool trustedDirectory(const QString &path) {
    if (!QDir::isAbsolutePath(path) || QDir::cleanPath(path) != path) {
        return false;
    }
    QFileInfo directory(path);
    while (directory.absoluteFilePath() != "/") {
        if (!directory.isDir() || directory.isSymLink() || !isSafeFromInvokingUser(directory.absoluteFilePath())) {
            return false;
        }
        directory.setFile(directory.absolutePath());
    }
    return true;
}

QString blockDevice(QString name) {
    for (const auto &[tag, directory] : {std::pair{"UUID=", "by-uuid"}, {"LABEL=", "by-label"},
                                         {"PARTUUID=", "by-partuuid"}, {"PARTLABEL=", "by-partlabel"}}) {
        if (name.startsWith(tag)) {
            name = "/dev/disk/" + QString::fromLatin1(directory) + "/" + name.mid(qstrlen(tag));
            break;
        }
    }
    const QString path = QFileInfo(name).canonicalFilePath();
    struct stat info {};
    return path.startsWith("/dev/") && ::stat(QFile::encodeName(path).constData(), &info) == 0 && S_ISBLK(info.st_mode)
        ? path : QString();
}

QStringList liveRoots() {
    QStringList roots {"/run/archiso/bootmnt", "/live/boot-dev", "/live/bios-dev", "/live/to-ram"};
    QFile config("/live/config/initrd.out");
    if (!config.open(QIODevice::ReadOnly)) {
        return roots;
    }
    QHash<QString, QString> values;
    while (!config.atEnd()) {
        const QString line = QString::fromUtf8(config.readLine()).trimmed();
        QString value = line.section('=', 1).trimmed();
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.mid(1, value.size() - 2);
        }
        values.insert(line.section('=', 0, 0), value);
    }
    for (const QString &prefix : {QStringLiteral("BIOS_"), QStringLiteral("BOOT_")}) {
        const QString mount = values.value(prefix + "MP");
        if (QDir::isAbsolutePath(mount) && mount != "/" && QDir::cleanPath(mount) == mount) {
            roots << mount;
        }
        QString device = blockDevice(values.value(prefix + "DEV"));
        if (device.isEmpty() && !values.value(prefix + "UUID").isEmpty()) {
            device = blockDevice("UUID=" + values.value(prefix + "UUID"));
        }
        if (!device.isEmpty()) {
            for (const auto &volume : QStorageInfo::mountedVolumes()) {
                if (volume.rootPath() != "/" && blockDevice(QString::fromLocal8Bit(volume.device())) == device) {
                    roots << volume.rootPath();
                }
            }
        }
    }
    return roots;
}

bool allowedFileCommand(const QString &command, const QStringList &args, const QString &root) {
    static const QSet<QString> fileCommands {"mkdir", "mount", "umount", "rmdir"};
    if (!fileCommands.contains(command)) {
        return true;
    }
    if (!root.isEmpty() || args.isEmpty()) {
        return false;
    }
    const QString dest = args.last();
    if (!QDir::isAbsolutePath(dest) || QDir::cleanPath(dest) != dest) {
        return false;
    }
    const QString mountRoot = "/" + dest.section('/', 1, 2);
    const bool target = isTargetDirectory(mountRoot);
    const QString relative = target ? dest.mid(mountRoot.size()) : dest;
    if (!target) {
        if ((command != "mkdir" && command != "mount") || !liveRoots().contains(dest)) {
            return false;
        }
        const QString parent = QFileInfo(dest).absolutePath();
        if (!trustedDirectory(QDir(parent).canonicalPath()) || QFileInfo(dest).isSymLink()) {
            return false;
        }
        return (command == "mkdir" && args == QStringList{"-p", dest})
            || (command == "mount" && args.size() == 2 && !blockDevice(args.first()).isEmpty()
                && trustedDirectory(QDir(dest).canonicalPath()));
    }
    const QStringList virtualDirs {mountRoot + "/dev", mountRoot + "/sys", mountRoot + "/proc", mountRoot + "/run"};
    if (command == "mkdir") {
        if (args != QStringList{"-p", mountRoot + "/run/udev"} && args != QStringList{"-p"} + virtualDirs) {
            return false;
        }
        for (const QString &dir : args.mid(1)) {
            if (!trustedDirectory(QFileInfo(dir).absolutePath()) || QFileInfo(dir).isSymLink()) {
                return false;
            }
        }
        return true;
    }
    if (!trustedDirectory(dest)) {
        return false;
    }
    if (command == "rmdir") {
        return relative.isEmpty() && args.size() == 1;
    }
    if (command == "umount") {
        return (relative == "/boot/efi" && args.size() == 1)
            || ((relative.isEmpty() || virtualDirs.contains(dest)) && args == QStringList{"-R", dest});
    }
    if (command == "mount") {
        return ((relative.isEmpty() || relative == "/boot") && args.size() == 2 && !blockDevice(args.first()).isEmpty())
            || ((relative == "/dev" || relative == "/sys" || relative == "/proc" || relative == "/run/udev")
                && args == QStringList{"--rbind", relative, dest})
            || ((relative == "/dev" || relative == "/sys") && args == QStringList{"--make-rslave", dest})
            || (relative == "/run" && args == QStringList{"-t", "tmpfs", "-o", "size=100m,nodev,mode=755", "tmpfs", dest});
    }
    return false;
}

int writeLiveFile(const QString &root, const QString &relative, const QByteArray &data) {
    static const QRegularExpression allowed(QRegularExpression::anchoredPattern(QStringLiteral(
        R"(/boot/(?:grub/(?:grub\.cfg|config/[^/]+\.cfg|theme/(?:[^/]+\.txt|background\.(?:png|jpe?g|tga)))|syslinux/(?:syslinux\.cfg|readme\.msg)|isolinux/(?:isolinux\.cfg|readme\.msg)))")));
    if (!liveRoots().contains(root) || !allowed.match(relative).hasMatch()) {
        return 1;
    }
    // Anchor each directory lookup to the previous descriptor. A symlink on
    // the media must never redirect a privileged write to a host path.
    const QString actualRoot = QDir(root).canonicalPath();
    if (actualRoot.isEmpty() || actualRoot == "/" || !trustedDirectory(QFileInfo(actualRoot).absolutePath())) {
        return 1;
    }
    int directory = ::open(QFile::encodeName(actualRoot).constData(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    const QStringList parts = relative.split('/', Qt::SkipEmptyParts);
    for (const QString &part : parts.sliced(0, parts.size() - 1)) {
        if (directory < 0) {
            return 1;
        }
        const int next = ::openat(directory, QFile::encodeName(part).constData(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(directory);
        directory = next;
    }
    if (directory < 0) {
        return 1;
    }
    // Pin the destination directory throughout the write, even if a live
    // mount disappears. The final rename is confined to this same directory.
    const QString dirPath = QStringLiteral("/proc/self/fd/%1").arg(directory);
    bool replaced = false;
    {
        QTemporaryFile temp(dirPath + "/.mxbo-live.XXXXXX");
        if (temp.open() && temp.write(data) == data.size() && temp.flush()
            && ::fchmod(temp.handle(), 0644) == 0 && ::fsync(temp.handle()) == 0) {
            const QByteArray from = QFile::encodeName(QFileInfo(temp.fileName()).fileName());
            const QByteArray to = QFile::encodeName(parts.last());
            temp.close();
            if (temp.error() == QFileDevice::NoError
                && ::renameat(directory, from.constData(), directory, to.constData()) == 0) {
                temp.setAutoRemove(false);
                replaced = ::fsync(directory) == 0;
            }
        }
    }
    ::close(directory);
    return replaced ? 0 : 1;
}

[[nodiscard]] int runAllowedCommand(const QString &rootPath, const QString &command, const QStringList &commandArgs,
                                    const QByteArray &input = {})
{
    const auto commandIt = allowedCommands().constFind(command);
    if (commandIt == allowedCommands().constEnd()) {
        printError(QString("Command is not allowed: %1").arg(command));
        return EXIT_FAILURE;
    }

    if (!allowedFileCommand(command, commandArgs, rootPath)) {
        printError(QStringLiteral("Invalid file operation"));
        return 1;
    }

    const QString resolvedCommand = resolveHostBinary(commandIt.value(), rootPath);
    if (resolvedCommand.isEmpty()) {
        printError(QString("Command is not available: %1").arg(command));
        return EXIT_CODE_HELPER_UNAVAILABLE;
    }

    if (rootPath.isEmpty()) {
        return relayResult(runProcess(resolvedCommand, commandArgs, commandTimeoutMs(command), input));
    }

    const QString chrootBinary = resolveChrootBinary();
    if (chrootBinary.isEmpty()) {
        printError(QStringLiteral("Unable to find chroot executable"));
        return EXIT_CODE_HELPER_UNAVAILABLE;
    }

    QStringList chrootArgs {rootPath, resolvedCommand};
    chrootArgs += commandArgs;
    return relayResult(runProcess(chrootBinary, chrootArgs, commandTimeoutMs(command), input));
}

[[nodiscard]] int handleReadFile(const QString &rootPath, const QStringList &args)
{
    if (args.size() != 1) {
        printError(QStringLiteral("read-file requires exactly one path"));
        return 1;
    }

    const QString path = args.constFirst();
    if (!QDir::isAbsolutePath(path)) {
        printError(QStringLiteral("read-file path must be absolute"));
        return 1;
    }
    if (!isAllowedReadFilePath(path)) {
        printError(QString("read-file path is not allowed: %1").arg(path));
        return 1;
    }

    const QString fullPath = pathInTarget(rootPath, path);
    const QString canonicalPath = QFileInfo(fullPath).canonicalFilePath();
    if (!resolvesWithinTarget(rootPath, path, canonicalPath)) {
        printError(QString("read-file path resolves outside the allowed target: %1").arg(path));
        return 1;
    }

    QFile file(canonicalPath);
    if (!file.open(QIODevice::ReadOnly)) {
        printError(QString("Unable to read %1").arg(path));
        return 1;
    }

    const QByteArray data = file.readAll();
    return file.error() == QFileDevice::NoError && std::fwrite(data.constData(), 1, data.size(), stdout) == static_cast<size_t>(data.size())
        && std::fflush(stdout) == 0 ? 0 : 1;
}

[[nodiscard]] int handlePackageInstalled(const QString &rootPath, const QStringList &args)
{
    if (args.size() != 2) {
        printError(QStringLiteral("package-installed requires manager and package"));
        return 1;
    }

    const QString manager = args.at(0);
    const QString package = args.at(1);
    static const QRegularExpression packageNameRx(
        QRegularExpression::anchoredPattern(QStringLiteral(R"([A-Za-z0-9.+:_-]+)")));
    if (!packageNameRx.match(package).hasMatch()) {
        printError(QString("Invalid package name: %1").arg(package));
        return 1;
    }

    ProcessResult result;
    if (manager == QLatin1String("apt")) {
        const QString executable = resolveHostBinary(allowedCommands().value("dpkg-query"), rootPath);
        if (executable.isEmpty()) {
            printError(QStringLiteral("dpkg-query is not available"));
            return EXIT_CODE_HELPER_UNAVAILABLE;
        }
        if (rootPath.isEmpty()) {
            result = runProcess(executable, {"--show", "--showformat=${db:Status-Abbrev}", package});
        } else {
            const QString chrootBinary = resolveChrootBinary();
            if (chrootBinary.isEmpty()) {
                printError(QStringLiteral("Unable to find chroot executable"));
                return EXIT_CODE_HELPER_UNAVAILABLE;
            }
            result = runProcess(chrootBinary,
                                {rootPath, executable, "--show", "--showformat=${db:Status-Abbrev}", package});
        }
        return result.started && result.exitStatus == QProcess::NormalExit && result.exitCode == 0
            && result.standardOutput.trimmed().startsWith("ii")
            ? 0
            : 1;
    } else if (manager == QLatin1String("pacman")) {
        const QString executable = resolveHostBinary(allowedCommands().value("pacman"), rootPath);
        if (executable.isEmpty()) {
            printError(QStringLiteral("pacman is not available"));
            return EXIT_CODE_HELPER_UNAVAILABLE;
        }
        if (rootPath.isEmpty()) {
            result = runProcess(executable, {"-Q", package});
        } else {
            const QString chrootBinary = resolveChrootBinary();
            if (chrootBinary.isEmpty()) {
                printError(QStringLiteral("Unable to find chroot executable"));
                return EXIT_CODE_HELPER_UNAVAILABLE;
            }
            result = runProcess(chrootBinary, {rootPath, executable, "-Q", package});
        }
    } else {
        printError(QString("Unsupported package manager: %1").arg(manager));
        return 1;
    }

    return result.started && result.exitStatus == QProcess::NormalExit ? result.exitCode : 1;
}

[[nodiscard]] int handleAppendIfMissing(const QString &rootPath, const QStringList &args)
{
    if (args.size() != 3) {
        printError(QStringLiteral("append-if-missing requires path, needle, and content"));
        return 1;
    }

    const QString path = args.at(0);
    if (!QDir::isAbsolutePath(path)) {
        printError(QStringLiteral("append-if-missing path must be absolute"));
        return 1;
    }
    if (!isAllowedAppendPath(path)) {
        printError(QString("append-if-missing path is not allowed: %1").arg(path));
        return 1;
    }

    const QString fullPath = pathInTarget(rootPath, path);
    const QString canonicalPath = QFileInfo(fullPath).canonicalFilePath();
    if (!resolvesWithinTarget(rootPath, path, canonicalPath)) {
        printError(QString("append-if-missing path resolves outside the allowed target: %1").arg(path));
        return 1;
    }

    QFile file(canonicalPath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        printError(QString("Unable to read %1").arg(path));
        return 1;
    }

    const QString existingContent = QString::fromUtf8(file.readAll());
    file.close();

    if (existingContent.contains(args.at(1))) {
        return 0;
    }

    if (!file.open(QIODevice::Append | QIODevice::Text)) {
        printError(QString("Unable to append to %1").arg(path));
        return 1;
    }

    QByteArray appendedContent;
    if (!existingContent.isEmpty() && !existingContent.endsWith('\n')) {
        appendedContent.append('\n');
    }
    appendedContent.append(args.at(2).toUtf8());
    if (!appendedContent.endsWith('\n')) {
        appendedContent.append('\n');
    }
    if (file.write(appendedContent) != appendedContent.size() || !file.flush()) {
        printError(QString("Failed to append to %1: %2").arg(path, file.errorString()));
        return 1;
    }
    file.close();
    return file.error() == QFileDevice::NoError ? 0 : 1;
}

// Use a new inode even for rotating backups. Existing backup modes and links
// must not dictate access to the new copy.
bool copyGrubBackup(const QString &source, const QString &destination) {
    QFile input(source);
    struct stat st {};
    if (!input.open(QIODevice::ReadOnly) || ::fstat(input.handle(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    QTemporaryFile temp(QFileInfo(destination).absolutePath() + "/.mxbo-backup.XXXXXX");
    if (!temp.open()) {
        return false;
    }
    const QByteArray data = input.readAll();
    if (input.error() != QFileDevice::NoError || temp.write(data) != data.size() || !temp.flush()
        || ::fchown(temp.handle(), st.st_uid, st.st_gid) != 0 || ::fchmod(temp.handle(), st.st_mode & 07777) != 0
        || ::fsync(temp.handle()) != 0) {
        return false;
    }
    const QByteArray from = QFile::encodeName(temp.fileName());
    if (::rename(from.constData(), QFile::encodeName(destination).constData()) != 0) {
        return false;
    }
    temp.setAutoRemove(false);
    return true;
}

int backupGrub(const QString &root) {
    const QString source = pathInTarget(root, "/etc/default/grub");
    const QString backup = source + ".bak";
    if (!trustedDirectory(QFileInfo(source).absolutePath()) || QFileInfo(source).isSymLink()
        || QFileInfo(backup).isSymLink()) {
        return 1;
    }
    if (QFileInfo::exists(backup) && !copyGrubBackup(backup, backup + ".0")) {
        return 1;
    }
    return copyGrubBackup(source, backup) ? 0 : 1;
}

// Replace the defaults atomically, preserving their original ownership and mode.
[[nodiscard]] int handleWriteFile(const QString &rootPath, const QStringList &args, const QByteArray &content)
{
    if (args.size() != 1) {
        printError(QStringLiteral("write-file requires exactly one path"));
        return 1;
    }

    const QString path = args.constFirst();
    if (!QDir::isAbsolutePath(path)) {
        printError(QStringLiteral("write-file path must be absolute"));
        return 1;
    }
    if (!isAllowedWriteFilePath(path)) {
        printError(QString("write-file path is not allowed: %1").arg(path));
        return 1;
    }

    const QString fullPath = pathInTarget(rootPath, path);
    if (!QFileInfo::exists(fullPath)) {
        printError(QString("write-file target does not exist: %1").arg(path));
        return 1;
    }
    const QString canonicalPath = QFileInfo(fullPath).canonicalFilePath();
    if (!resolvesWithinTarget(rootPath, path, canonicalPath)) {
        printError(QString("write-file path resolves outside the allowed target: %1").arg(path));
        return 1;
    }

    struct stat original {};
    if (::stat(QFile::encodeName(canonicalPath).constData(), &original) != 0 || !S_ISREG(original.st_mode)) {
        return 1;
    }

    const QString dirPath = QFileInfo(canonicalPath).absolutePath();
    QTemporaryFile tmpFile(dirPath + "/.mxbo-write.XXXXXX");
    tmpFile.setAutoRemove(false);
    if (!tmpFile.open()) {
        printError(QString("Unable to create a temporary file in %1").arg(dirPath));
        return 1;
    }
    const QString tmpPath = tmpFile.fileName();

    bool ok = tmpFile.write(content) == content.size() && tmpFile.flush() && ::fsync(tmpFile.handle()) == 0;

    const QByteArray tmpPathUtf8 = tmpPath.toUtf8();
    if (ok) {
        ok = ::fchown(tmpFile.handle(), original.st_uid, original.st_gid) == 0
            && ::fchmod(tmpFile.handle(), original.st_mode & 07777) == 0;
    }
    if (ok) {
        // chmod/chown do not touch file data, but fsync again after them so the rename below is never
        // reached with unsynced content still sitting in the page cache.
        ok = ::fsync(tmpFile.handle()) == 0;
    }
    tmpFile.close();
    if (ok) {
        ok = ::rename(tmpPathUtf8.constData(), canonicalPath.toUtf8().constData()) == 0;
    }
    if (!ok) {
        printError(QString("Failed to write %1").arg(path));
        QFile::remove(tmpPath);
        return 1;
    }

    // fsync the containing directory so the rename is durable across a crash. The rename already succeeded at
    // this point, so failures here are reported as durability-uncertain rather than a plain write failure.
    const int dirFd = ::open(dirPath.toUtf8().constData(), O_RDONLY | O_DIRECTORY);
    if (dirFd < 0) {
        printError(QString("Failed to open %1 to make the write to %2 durable").arg(dirPath, path));
        return EXIT_CODE_WRITE_FILE_DURABILITY_UNCERTAIN;
    }
    const bool dirSynced = ::fsync(dirFd) == 0;
    ::close(dirFd);
    if (!dirSynced) {
        printError(QString("Failed to fsync %1 to make the write to %2 durable").arg(dirPath, path));
        return EXIT_CODE_WRITE_FILE_DURABILITY_UNCERTAIN;
    }

    return 0;
}

[[nodiscard]] int handlePreviewPlymouth()
{
    int exitCode = runAllowedCommand({}, "plymouthd", {});
    if (exitCode != 0) {
        return exitCode;
    }

    exitCode = runAllowedCommand({}, "plymouth", {"--show-splash"});
    if (exitCode != 0) {
        const int quitExitCode = runAllowedCommand({}, "plymouth", {"quit"});
        Q_UNUSED(quitExitCode);
        return exitCode;
    }

    for (int i = 0; i < 4; ++i) {
        exitCode = runAllowedCommand({}, "plymouth", {QString("--update=test%1").arg(i)});
        if (exitCode != 0) {
            break;
        }
        QThread::sleep(1);
    }

    const int quitExitCode = runAllowedCommand({}, "plymouth", {"quit"});
    return exitCode == 0 ? quitExitCode : exitCode;
}

[[nodiscard]] int handleExec(const QString &rootPath, const QStringList &args)
{
    if (args.isEmpty()) {
        printError(QStringLiteral("exec requires a command name"));
        return 1;
    }
    return runAllowedCommand(rootPath, args.constFirst(), args.mid(1), readHelperInput());
}
} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    const QStringList arguments = app.arguments().mid(1);
    if (arguments.isEmpty()) {
        printError(QStringLiteral("Missing helper action"));
        return 1;
    }

    QStringList remainingArgs = arguments;
    const QString action = remainingArgs.takeFirst();

    QString rootPath;
    if (!remainingArgs.isEmpty() && remainingArgs.constFirst() == QLatin1String("--root")) {
        if (remainingArgs.size() < 2) {
            printError(QStringLiteral("Missing value after --root"));
            return 1;
        }
        rootPath = remainingArgs.at(1);
        remainingArgs = remainingArgs.mid(2);
    }

    if (!isValidRootPath(rootPath)) {
        printError(QString("Invalid root path (must exist and not be owned or writable by the invoking user): %1")
                       .arg(rootPath));
        return 1;
    }

    if (action == "backup-grub" && remainingArgs.isEmpty()) {
        return backupGrub(rootPath);
    }
    if (action == "create-target" && rootPath.isEmpty() && remainingArgs.isEmpty()) {
        QTemporaryDir directory(targetPrefix() + "XXXXXX");
        if (!directory.isValid()) {
            return 1;
        }
        directory.setAutoRemove(false);
        writeAndFlush(stdout, QFile::encodeName(directory.path()) + '\n');
        return 0;
    }
    if (action == "write-live" && rootPath.isEmpty() && remainingArgs.size() == 2) {
        return writeLiveFile(remainingArgs.first(), remainingArgs.last(), readHelperInput());
    }
    if (action == QLatin1String("append-if-missing")) {
        return handleAppendIfMissing(rootPath, remainingArgs);
    }
    if (action == QLatin1String("exec")) {
        return handleExec(rootPath, remainingArgs);
    }
    if (action == QLatin1String("package-installed")) {
        return handlePackageInstalled(rootPath, remainingArgs);
    }
    if (action == QLatin1String("preview-plymouth")) {
        if (!rootPath.isEmpty()) {
            printError(QStringLiteral("preview-plymouth does not accept --root"));
            return 1;
        }
        return handlePreviewPlymouth();
    }
    if (action == QLatin1String("read-file")) {
        return handleReadFile(rootPath, remainingArgs);
    }
    if (action == QLatin1String("write-file")) {
        return handleWriteFile(rootPath, remainingArgs, readHelperInput());
    }

    printError(QString("Unsupported helper action: %1").arg(action));
    return 1;
}
