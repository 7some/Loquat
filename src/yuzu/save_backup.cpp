// SPDX-FileCopyrightText: Copyright 2026 Loquat Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/save_backup.h"

#include <algorithm>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QObject>
#include <QTemporaryDir>

#include <fmt/format.h>

#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "qt_common/util/compress.h"

namespace SaveBackup {
namespace {

QString SafeName(QString name) {
    for (QChar& c : name) {
        if (!c.isLetterOrNumber() && c != u'_' && c != u'-' && c != u'.') {
            c = u'_';
        }
    }
    if (name.isEmpty()) {
        name = QStringLiteral("backup");
    }
    return name.left(120);
}

bool IsEmptyDirectory(const std::filesystem::path& path) {
    const QDir dir(QString::fromStdString(Common::FS::PathToUTF8String(path)));
    if (!dir.exists()) {
        return true;
    }
    return dir.entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System).isEmpty();
}

bool RemoveDirectoryContents(const std::filesystem::path& path) {
    QDir dir(QString::fromStdString(Common::FS::PathToUTF8String(path)));
    if (!dir.exists()) {
        return true;
    }
    bool ok = true;
    const auto entries = dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    for (const auto& entry : entries) {
        if (entry.isDir() && !entry.isSymLink()) {
            ok = QDir(entry.absoluteFilePath()).removeRecursively() && ok;
        } else {
            ok = QFile::remove(entry.absoluteFilePath()) && ok;
        }
    }
    return ok;
}

bool CopyDirectoryRecursively(const std::filesystem::path& src, const std::filesystem::path& dst) {
    const QString src_path = QString::fromStdString(Common::FS::PathToUTF8String(src));
    const QString dst_path = QString::fromStdString(Common::FS::PathToUTF8String(dst));
    QDir source_dir(src_path);
    if (!source_dir.exists()) {
        return false;
    }
    if (!QDir().mkpath(dst_path)) {
        return false;
    }
    QDirIterator it(src_path, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const QFileInfo info = it.fileInfo();
        const QString rel = source_dir.relativeFilePath(info.absoluteFilePath());
        const QString target = QDir(dst_path).filePath(rel);
        if (info.isSymLink() || info.isShortcut()) {
            continue;
        }
        if (info.isDir()) {
            if (!QDir().mkpath(target)) {
                return false;
            }
        } else if (info.isFile()) {
            if (!QDir().mkpath(QFileInfo(target).absolutePath())) {
                return false;
            }
            QFile::remove(target);
            if (!QFile::copy(info.absoluteFilePath(), target)) {
                return false;
            }
        }
    }
    return true;
}

}

QString BackupsRoot() {
    return QDir(QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::EdenDir)))
        .filePath(QStringLiteral("backups"));
}

std::filesystem::path SaveBackupsDir(u64 program_id) {
    return std::filesystem::u8path(QDir(BackupsRoot()).filePath(QStringLiteral("saves")).toStdString()) /
           fmt::format("{:016X}", program_id);
}

std::filesystem::path ModBackupsDir(u64 program_id) {
    return std::filesystem::u8path(QDir(BackupsRoot()).filePath(QStringLiteral("mods")).toStdString()) /
           fmt::format("{:016X}", program_id);
}

QString MakeSlotName(const QString& prefix) {
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    return SafeName(prefix.isEmpty() ? stamp : prefix + u'-' + stamp);
}

QList<Slot> ListZipSlots(const std::filesystem::path& dir) {
    QList<Slot> result;
    const QDir qdir(QString::fromStdString(Common::FS::PathToUTF8String(dir)));
    if (!qdir.exists()) {
        return result;
    }
    const auto files = qdir.entryInfoList({QStringLiteral("*.zip")}, QDir::Files, QDir::Time);
    for (const auto& file : files) {
        Slot entry;
        entry.name = file.completeBaseName();
        entry.path = file.filesystemAbsoluteFilePath();
        entry.msecs_since_epoch = file.lastModified().toMSecsSinceEpoch();
        result.append(entry);
    }
    return result;
}

Result BackupDirectory(const std::filesystem::path& source, const std::filesystem::path& destination_zip,
                       const QString& label) {
    const QString src = QString::fromStdString(Common::FS::PathToUTF8String(source));
    const QString dst = QString::fromStdString(Common::FS::PathToUTF8String(destination_zip));
    if (!QDir(src).exists()) {
        return {false, QObject::tr("%1 folder does not exist.").arg(label), source};
    }
    if (IsEmptyDirectory(source)) {
        return {false, QObject::tr("%1 folder is empty.").arg(label), source};
    }
    QDir().mkpath(QFileInfo(dst).absolutePath());
    QFile::remove(dst);
    bool ok = false;
    const bool compressed = QtCommon::Compress::compressDir(dst, src, QtCommon::Compress::Options{}, [&](std::size_t, std::size_t) {
        ok = true;
        return true;
    });
    ok = compressed || ok;
    if (!ok || !QFileInfo::exists(dst)) {
        QFile::remove(dst);
        return {false, QObject::tr("Failed to create %1 backup.").arg(label.toLower()), destination_zip};
    }
    return {true, QObject::tr("%1 backup created.").arg(label), destination_zip};
}

Result ExportDirectory(const std::filesystem::path& source, const std::filesystem::path& destination_zip,
                       const QString& label) {
    auto result = BackupDirectory(source, destination_zip, label);
    if (result.ok) {
        result.message = QObject::tr("%1 exported.").arg(label);
    }
    return result;
}

Result RestoreZipToDirectory(const std::filesystem::path& zip_path, const std::filesystem::path& destination,
                             const QString& label, bool clear_destination) {
    const QString zip = QString::fromStdString(Common::FS::PathToUTF8String(zip_path));
    const QString dst = QString::fromStdString(Common::FS::PathToUTF8String(destination));
    if (!QFileInfo::exists(zip)) {
        return {false, QObject::tr("Backup file does not exist."), zip_path};
    }

    QTemporaryDir temp;
    if (!temp.isValid()) {
        return {false, QObject::tr("Could not create a temporary folder."), destination};
    }
    const QString extracted = QDir(temp.path()).filePath(QStringLiteral("data"));
    QDir().mkpath(extracted);
    const auto files = QtCommon::Compress::extractDir(zip, extracted);
    QDir probe(extracted);
    const bool has_contents = !probe.entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System).isEmpty();
    if (files.isEmpty() && !has_contents) {
        return {false, QObject::tr("Failed to extract %1 backup.").arg(label.toLower()), zip_path};
    }

    QDir().mkpath(dst);
    if (clear_destination && !RemoveDirectoryContents(destination)) {
        return {false, QObject::tr("Failed to clear existing %1 data.").arg(label.toLower()), destination};
    }
    if (!CopyDirectoryRecursively(std::filesystem::u8path(extracted.toStdString()), destination)) {
        return {false, QObject::tr("Failed to restore %1 backup.").arg(label.toLower()), destination};
    }
    return {true, QObject::tr("%1 restored.").arg(label), destination};
}

Result ImportZip(const std::filesystem::path& zip_path, const std::filesystem::path& destination,
                 const QString& label, bool clear_destination) {
    auto result = RestoreZipToDirectory(zip_path, destination, label, clear_destination);
    if (result.ok) {
        result.message = QObject::tr("%1 imported.").arg(label);
    }
    return result;
}

bool DirectoryHasContent(const std::filesystem::path& path) {
    return QDir(QString::fromStdString(Common::FS::PathToUTF8String(path))).exists() && !IsEmptyDirectory(path);
}

Result CopyDirectory(const std::filesystem::path& source, const std::filesystem::path& destination,
                     const QString& label, bool clear_destination) {
    if (!QDir(QString::fromStdString(Common::FS::PathToUTF8String(source))).exists()) {
        return {false, QObject::tr("%1 folder does not exist.").arg(label), source};
    }
    if (IsEmptyDirectory(source)) {
        return {false, QObject::tr("%1 folder is empty.").arg(label), source};
    }
    QDir().mkpath(QString::fromStdString(Common::FS::PathToUTF8String(destination)));
    if (clear_destination && !RemoveDirectoryContents(destination)) {
        return {false, QObject::tr("Failed to clear existing %1 data.").arg(label.toLower()), destination};
    }
    if (!CopyDirectoryRecursively(source, destination)) {
        return {false, QObject::tr("Failed to copy %1 data.").arg(label.toLower()), destination};
    }
    return {true, QObject::tr("%1 copied.").arg(label), destination};
}

}
