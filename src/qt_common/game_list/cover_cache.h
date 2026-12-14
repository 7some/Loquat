// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QObject>
#include <QString>

#include "common/fs/path_util.h"

struct GameListCovers {
    static const std::array<const char*, 6>& Extensions() {
        static const std::array<const char*, 6> extensions{"png",  "jpg", "jpeg",
                                                           "webp", "bmp", "gif"};
        return extensions;
    }

    static QString Directory() {
        return QString::fromStdString(
            Common::FS::PathToUTF8String(Common::FS::GetEdenPath(Common::FS::EdenPath::CoversDir)));
    }

    static QString FileName(u64 program_id) {
        return QStringLiteral("%1").arg(program_id, 16, 16, QLatin1Char('0')).toUpper();
    }

    static QString Find(u64 program_id) {
        const QDir directory{Directory()};
        const auto find_named = [&](u64 id) -> QString {
            const QString base = FileName(id);
            for (const char* extension : Extensions()) {
                const QString path =
                    directory.filePath(QStringLiteral("%1.%2").arg(base, QLatin1String(extension)));
                if (QFileInfo::exists(path)) {
                    return path;
                }
                const QString lowercase = directory.filePath(
                    QStringLiteral("%1.%2").arg(base.toLower(), QLatin1String(extension)));
                if (QFileInfo::exists(lowercase)) {
                    return lowercase;
                }
            }
            return {};
        };
        if (const QString exact = find_named(program_id); !exact.isEmpty()) {
            return exact;
        }
        constexpr u64 base_mask = 0xFFFFFFFFFFFFE000ULL;
        const u64 base = program_id & base_mask;
        return base == program_id ? QString{} : find_named(base);
    }

    static bool HasCover(u64 program_id) {
        return !Find(program_id).isEmpty();
    }

    static QByteArray Read(u64 program_id) {
        const QString path = Find(program_id);
        if (path.isEmpty()) {
            return {};
        }
        QFile file{path};
        if (!file.open(QFile::ReadOnly)) {
            return {};
        }
        return file.readAll();
    }

    static void Remove(u64 program_id) {
        const QDir directory{Directory()};
        const auto remove_named = [&](u64 id) {
            const QString base = FileName(id);
            for (const char* extension : Extensions()) {
                QFile::remove(directory.filePath(
                    QStringLiteral("%1.%2").arg(base, QLatin1String(extension))));
                QFile::remove(directory.filePath(
                    QStringLiteral("%1.%2").arg(base.toLower(), QLatin1String(extension))));
            }
        };
        remove_named(program_id);
        constexpr u64 base_mask = 0xFFFFFFFFFFFFE000ULL;
        const u64 base = program_id & base_mask;
        if (base != program_id) {
            remove_named(base);
        }
    }

    static bool Save(u64 program_id, const QString& source, QString* error = nullptr) {
        QImage image;
        if (!image.load(source)) {
            if (error != nullptr) {
                *error = QObject::tr("The selected file is not a readable image.");
            }
            return false;
        }
        if (!QDir{}.mkpath(Directory())) {
            if (error != nullptr) {
                *error = QObject::tr("Could not create the covers directory.");
            }
            return false;
        }
        Remove(program_id);
        const QString target =
            QDir{Directory()}.filePath(QStringLiteral("%1.png").arg(FileName(program_id)));
        if (!image.save(target, "PNG")) {
            if (error != nullptr) {
                *error = QObject::tr("Could not write the cover image.");
            }
            return false;
        }
        return true;
    }
};
