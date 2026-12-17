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
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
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

QString ToQStringPath(const std::filesystem::path& path) {
    return QString::fromStdString(Common::FS::PathToUTF8String(path));
}

std::filesystem::path FromQStringPath(const QString& path) {
    return std::filesystem::path(Common::FS::ToU8String(path.toStdString()));
}

}

QString BackupsRoot() {
    return QDir(QString::fromStdString(Common::FS::GetEdenPathString(Common::FS::EdenPath::EdenDir)))
        .filePath(QStringLiteral("backups"));
}

std::filesystem::path SaveBackupsDir(u64 program_id) {
    return std::filesystem::path(Common::FS::ToU8String(
               QDir(BackupsRoot()).filePath(QStringLiteral("saves")).toStdString())) /
           fmt::format("{:016X}", program_id);
}

std::filesystem::path ModBackupsDir(u64 program_id) {
    return std::filesystem::path(Common::FS::ToU8String(
               QDir(BackupsRoot()).filePath(QStringLiteral("mods")).toStdString())) /
           fmt::format("{:016X}", program_id);
}

QString MakeSlotName(const QString& prefix) {
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    return SafeName(prefix.isEmpty() ? stamp : prefix + u'-' + stamp);
}

std::filesystem::path MetadataPath(const std::filesystem::path& zip_path) {
    return FromQStringPath(ToQStringPath(zip_path) + QStringLiteral(".json"));
}

Metadata ReadMetadata(const std::filesystem::path& zip_path, bool* ok_out) {
    if (ok_out) {
        *ok_out = false;
    }
    Metadata meta;
    QFile file(ToQStringPath(MetadataPath(zip_path)));
    if (!file.exists()) {
        return meta;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        return meta;
    }
    const auto doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) {
        return meta;
    }
    const auto obj = doc.object();
    meta.action = obj.value(QStringLiteral("action")).toString();
    meta.note = obj.value(QStringLiteral("note")).toString();
    meta.label = obj.value(QStringLiteral("label")).toString();
    meta.title_id = obj.value(QStringLiteral("title_id")).toString();
    meta.profile_id = obj.value(QStringLiteral("profile_id")).toString();
    meta.save_type = obj.value(QStringLiteral("save_type")).toString();
    meta.source_path = obj.value(QStringLiteral("source_path")).toString();
    meta.pinned = obj.value(QStringLiteral("pinned")).toBool(false);
    meta.known_good = obj.value(QStringLiteral("known_good")).toBool(false);
    meta.created_ms = static_cast<qint64>(obj.value(QStringLiteral("created_ms")).toDouble(0));
    if (ok_out) {
        *ok_out = true;
    }
    return meta;
}

bool WriteMetadata(const std::filesystem::path& zip_path, const Metadata& meta) {
    QJsonObject obj;
    obj.insert(QStringLiteral("version"), 1);
    obj.insert(QStringLiteral("action"), meta.action);
    obj.insert(QStringLiteral("note"), meta.note);
    obj.insert(QStringLiteral("label"), meta.label);
    obj.insert(QStringLiteral("title_id"), meta.title_id);
    obj.insert(QStringLiteral("profile_id"), meta.profile_id);
    obj.insert(QStringLiteral("save_type"), meta.save_type);
    obj.insert(QStringLiteral("source_path"), meta.source_path);
    obj.insert(QStringLiteral("pinned"), meta.pinned);
    obj.insert(QStringLiteral("known_good"), meta.known_good);
    obj.insert(QStringLiteral("created_ms"), static_cast<double>(meta.created_ms));

    QSaveFile file(ToQStringPath(MetadataPath(zip_path)));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    const auto bytes = QJsonDocument(obj).toJson(QJsonDocument::Indented);
    if (file.write(bytes) != bytes.size()) {
        return false;
    }
    return file.commit();
}

bool DeleteSlotFiles(const std::filesystem::path& zip_path) {
    std::error_code ec;
    std::filesystem::remove(zip_path, ec);
    const bool removed_zip = !ec;
    ec.clear();
    std::filesystem::remove(MetadataPath(zip_path), ec);
    return removed_zip;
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
        entry.meta = ReadMetadata(entry.path, &entry.has_metadata);
        if (entry.has_metadata && entry.meta.created_ms > 0) {
            entry.msecs_since_epoch = entry.meta.created_ms;
        }
        result.append(entry);
    }
    std::sort(result.begin(), result.end(), [](const Slot& a, const Slot& b) {
        if (a.meta.pinned != b.meta.pinned) {
            return a.meta.pinned > b.meta.pinned;
        }
        return a.msecs_since_epoch > b.msecs_since_epoch;
    });
    return result;
}

static QString InferActionFromName(const QString& name) {
    const QString lower = name.toLower();
    for (const QString& prefix : {QStringLiteral("pre-restore"), QStringLiteral("pre-import"),
                                  QStringLiteral("pre-migrate"), QStringLiteral("pre-install"),
                                  QStringLiteral("manual"), QStringLiteral("auto")}) {
        if (lower.startsWith(prefix)) {
            return prefix;
        }
    }
    return QStringLiteral("manual");
}

Result BackupDirectory(const std::filesystem::path& source, const std::filesystem::path& destination_zip,
                       const QString& label) {
    Metadata meta;
    meta.action = InferActionFromName(QFileInfo(ToQStringPath(destination_zip)).completeBaseName());
    meta.created_ms = QDateTime::currentMSecsSinceEpoch();
    meta.source_path = ToQStringPath(source);
    return BackupDirectory(source, destination_zip, label, meta);
}

Result BackupDirectory(const std::filesystem::path& source, const std::filesystem::path& destination_zip,
                       const QString& label, const Metadata& meta) {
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
    std::error_code ec;
    std::filesystem::remove(MetadataPath(destination_zip), ec);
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

    Metadata to_write = meta;
    if (to_write.created_ms == 0) {
        to_write.created_ms = QDateTime::currentMSecsSinceEpoch();
    }
    if (to_write.action.isEmpty()) {
        to_write.action = InferActionFromName(QFileInfo(dst).completeBaseName());
    }
    if (to_write.source_path.isEmpty()) {
        to_write.source_path = src;
    }
    if (!WriteMetadata(destination_zip, to_write)) {
        QFile::remove(dst);
        return {false, QObject::tr("Failed to write backup metadata.").arg(label.toLower()), destination_zip};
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
    if (!CopyDirectoryRecursively(std::filesystem::path(Common::FS::ToU8String(extracted.toStdString())),
                                  destination)) {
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
