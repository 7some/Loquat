// SPDX-FileCopyrightText: Copyright 2026 Loquat Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <QString>
#include <QList>

#include "common/common_types.h"

namespace SaveBackup {

struct Result {
    bool ok{};
    QString message;
    std::filesystem::path path;
};

struct Metadata {
    QString action;
    QString note;
    QString label;
    QString title_id;
    QString profile_id;
    QString save_type;
    QString source_path;
    bool pinned = false;
    bool known_good = false;
    qint64 created_ms = 0;
};

struct Slot {
    QString name;
    std::filesystem::path path;
    qint64 msecs_since_epoch{};
    Metadata meta{};
    bool has_metadata = false;
};

[[nodiscard]] QString BackupsRoot();
[[nodiscard]] std::filesystem::path SaveBackupsDir(u64 program_id);
[[nodiscard]] std::filesystem::path ModBackupsDir(u64 program_id);
[[nodiscard]] QString MakeSlotName(const QString& prefix = {});

[[nodiscard]] Result BackupDirectory(const std::filesystem::path& source, const std::filesystem::path& destination_zip,
                                     const QString& label);
[[nodiscard]] Result BackupDirectory(const std::filesystem::path& source, const std::filesystem::path& destination_zip,
                                     const QString& label, const Metadata& meta);
[[nodiscard]] Result RestoreZipToDirectory(const std::filesystem::path& zip_path, const std::filesystem::path& destination,
                                          const QString& label, bool clear_destination = false);
[[nodiscard]] Result ExportDirectory(const std::filesystem::path& source, const std::filesystem::path& destination_zip,
                                     const QString& label);
[[nodiscard]] Result ImportZip(const std::filesystem::path& zip_path, const std::filesystem::path& destination,
                               const QString& label, bool clear_destination = false);

[[nodiscard]] QList<Slot> ListZipSlots(const std::filesystem::path& dir);
[[nodiscard]] bool DirectoryHasContent(const std::filesystem::path& path);
[[nodiscard]] Result CopyDirectory(const std::filesystem::path& source, const std::filesystem::path& destination,
                                   const QString& label, bool clear_destination = false);
[[nodiscard]] std::filesystem::path MetadataPath(const std::filesystem::path& zip_path);
[[nodiscard]] bool WriteMetadata(const std::filesystem::path& zip_path, const Metadata& meta);
[[nodiscard]] Metadata ReadMetadata(const std::filesystem::path& zip_path, bool* ok = nullptr);
[[nodiscard]] bool DeleteSlotFiles(const std::filesystem::path& zip_path);

}
