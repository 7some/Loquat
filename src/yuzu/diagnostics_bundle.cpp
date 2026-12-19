// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "diagnostics_bundle.h"

#include <algorithm>
#include <filesystem>

#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
#include <QObject>
#include <QPushButton>
#include <QSet>
#include <QStandardPaths>
#include <QStringList>
#include <QTemporaryDir>
#include <QTextStream>
#include <QUrl>

#include <QSysInfo>

#include "common/fs/fs.h"
#include "common/fs/fs_paths.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "frontend_common/firmware_manager.h"
#include "qt_common/qt_common.h"
#include "qt_common/util/compress.h"

namespace DiagnosticsBundle {

namespace {

constexpr qint64 MAX_LOG_BYTES = 25 * 1024 * 1024;

QString ToQString(const std::filesystem::path& path) {
    return QString::fromStdString(Common::FS::PathToUTF8String(path));
}

QString Redact(QString text) {
    const QString home = QDir::homePath();
    if (!home.isEmpty()) {
        text.replace(QDir::toNativeSeparators(home), QStringLiteral("<home>"),
                     Qt::CaseInsensitive);
        text.replace(home, QStringLiteral("<home>"), Qt::CaseInsensitive);
    }
    return text;
}

void WriteFile(const QString& path, const QString& contents) {
    QFile file(path);
    if (file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        file.write(Redact(contents).toUtf8());
    }
}

void CopyRedactedFile(const QString& source, const QString& destination) {
    QFile in(source);
    if (!in.open(QIODevice::ReadOnly)) {
        return;
    }

    QByteArray data;
    if (in.size() > MAX_LOG_BYTES) {
        in.seek(in.size() - MAX_LOG_BYTES);
        data = in.read(MAX_LOG_BYTES);
        data.prepend("[truncated to the last 25 MiB by Loquat]\n");
    } else {
        data = in.readAll();
    }
    in.close();

    QFile out(destination);
    if (out.open(QIODevice::WriteOnly)) {
        out.write(Redact(QString::fromUtf8(data)).toUtf8());
    }
}

std::filesystem::path LatestGameLog(const std::filesystem::path& log_dir) {
    std::filesystem::path latest;
    std::filesystem::file_time_type latest_time = std::filesystem::file_time_type::min();
    std::error_code ec;
    for (std::filesystem::directory_iterator it(log_dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        const auto filename = it->path().filename().string();
        if (!filename.starts_with("orchid_") || filename == LOG_FILE ||
            filename.ends_with(".old.txt") || it->path().extension() != ".txt") {
            continue;
        }
        const auto modified = it->last_write_time(ec);
        if (!ec && modified > latest_time) {
            latest_time = modified;
            latest = it->path();
        }
    }
    return latest;
}

QString FirmwareSummary() {
    const auto pair = FirmwareManager::GetFirmwareVersion(*QtCommon::system);
    const auto firmware_data = pair.first;
    const auto result = pair.second;
    const auto home_menu = FirmwareManager::FindHomeMenu(*QtCommon::system);
    const bool has_firmware = FirmwareManager::CheckFirmwarePresence(*QtCommon::system) ||
                              home_menu == FirmwareManager::HomeMenu::Switch2;

    if (home_menu == FirmwareManager::HomeMenu::Switch2Format) {
        return QObject::tr("Switch 2 firmware detected (Switch 1 firmware missing)");
    }
    if (has_firmware && result.IsSuccess()) {
        const std::string version(firmware_data.display_version.data());
        const std::string title(firmware_data.display_title.data());
        return QStringLiteral("%1 (%2)").arg(QString::fromStdString(version),
                                              QString::fromStdString(title));
    }
    if (has_firmware) {
        return QObject::tr("Installed (version unreadable)");
    }
    return QObject::tr("Not installed");
}

QString SettingValue(const auto& setting) {
    return QString::fromStdString(setting.Canonicalize());
}

void WriteSystemInfo(const QString& path, const QStringList& report_lines) {
    const auto keys_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::KeysDir);
    const bool prod_keys = Common::FS::Exists(keys_dir / "prod.keys");
    const bool title_keys = Common::FS::Exists(keys_dir / "title.keys");

    QStringList missing;
    if (!prod_keys) {
        missing << QStringLiteral("prod.keys");
    }
    if (FirmwareSummary() == QObject::tr("Not installed")) {
        missing << QStringLiteral("firmware");
    }

    QString contents;
    QTextStream out(&contents);
    out << QObject::tr("Loquat diagnostics") << Qt::endl;
    out << QObject::tr("Generated: %1")
               .arg(QDateTime::currentDateTime().toString(Qt::ISODate))
        << Qt::endl;
    out << Qt::endl;

    out << QObject::tr("Build") << Qt::endl;
    out << QStringLiteral("  Version: %1")
               .arg(QString::fromUtf8(Common::g_build_version))
        << Qt::endl;
    out << QStringLiteral("  Name: %1").arg(QString::fromUtf8(Common::g_build_name)) << Qt::endl;
    out << QStringLiteral("  Date: %1").arg(QString::fromUtf8(Common::g_build_date).left(10))
        << Qt::endl;
    out << QStringLiteral("  Compiler: %1").arg(QString::fromUtf8(Common::g_compiler_id))
        << Qt::endl;
    out << QStringLiteral("  SCM revision: %1").arg(QString::fromUtf8(Common::g_scm_rev))
        << Qt::endl;
    out << Qt::endl;

    out << QObject::tr("Host") << Qt::endl;
    out << QStringLiteral("  OS: %1").arg(QSysInfo::prettyProductName()) << Qt::endl;
    out << QStringLiteral("  Kernel: %1").arg(QSysInfo::kernelVersion()) << Qt::endl;
    out << QStringLiteral("  Architecture: %1").arg(QSysInfo::currentCpuArchitecture())
        << Qt::endl;
    out << QStringLiteral("  ABI: %1").arg(QSysInfo::buildAbi()) << Qt::endl;
    out << QStringLiteral("  Qt: %1").arg(QString::fromLatin1(QT_VERSION_STR)) << Qt::endl;
    out << Qt::endl;

    out << QObject::tr("Graphics and audio settings") << Qt::endl;
    out << QStringLiteral("  Renderer backend: %1")
               .arg(SettingValue(Settings::values.renderer_backend))
        << Qt::endl;
    out << QStringLiteral("  GPU device: %1")
               .arg(QString::fromStdString(Settings::values.vulkan_device_name.GetValue()))
        << Qt::endl;
    out << QStringLiteral("  Resolution: %1").arg(SettingValue(Settings::values.resolution_setup))
        << Qt::endl;
    out << QStringLiteral("  VSync: %1").arg(SettingValue(Settings::values.vsync_mode))
        << Qt::endl;
    out << QStringLiteral("  Scaling filter: %1")
               .arg(SettingValue(Settings::values.scaling_filter))
        << Qt::endl;
    out << QStringLiteral("  Audio sink: %1").arg(SettingValue(Settings::values.sink_id))
        << Qt::endl;
    out << Qt::endl;

    out << QObject::tr("System status") << Qt::endl;
    out << QStringLiteral("  prod.keys: %1")
               .arg(prod_keys ? QObject::tr("Found") : QObject::tr("Missing"))
        << Qt::endl;
    out << QStringLiteral("  title.keys: %1")
               .arg(title_keys ? QObject::tr("Found") : QObject::tr("Missing (optional)"))
        << Qt::endl;
    out << QStringLiteral("  Firmware: %1").arg(FirmwareSummary()) << Qt::endl;
    out << QStringLiteral("  Missing components: %1")
               .arg(missing.isEmpty() ? QObject::tr("none") : missing.join(QStringLiteral(", ")))
        << Qt::endl;
    out << Qt::endl;

    out << QObject::tr("Paths (home directory redacted)") << Qt::endl;
    const auto log_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir);
    out << QStringLiteral("  Keys: %1").arg(ToQString(keys_dir)) << Qt::endl;
    out << QStringLiteral("  Config: %1")
               .arg(ToQString(Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir)))
        << Qt::endl;
    out << QStringLiteral("  Logs: %1").arg(ToQString(log_dir)) << Qt::endl;
    out << QStringLiteral("  Cache: %1")
               .arg(ToQString(Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir)))
        << Qt::endl;
    out << Qt::endl;

    if (!report_lines.isEmpty()) {
        out << QObject::tr("GPU / driver info from the current log") << Qt::endl;
        for (const auto& line : report_lines) {
            out << QStringLiteral("  ") << line << Qt::endl;
        }
    }

    WriteFile(path, contents);
}

QStringList ReportLines(const std::filesystem::path& log_path) {
    QStringList lines;
    QFile file(ToQString(log_path));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return lines;
    }
    while (!file.atEnd() && lines.size() < 40) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        if (line.contains(QStringLiteral(":Report: "))) {
            lines << line;
        }
    }
    return lines;
}

QString DefaultFileName() {
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    QString dir = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
    if (dir.isEmpty()) {
        dir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    }
    if (dir.isEmpty()) {
        dir = QDir::homePath();
    }
    return QDir(dir).filePath(QStringLiteral("loquat-diagnostics-%1.zip").arg(stamp));
}

}

bool Create(QWidget* parent) {
    Common::Log::Flush();

    const QString output = QFileDialog::getSaveFileName(
        parent, QObject::tr("Save Diagnostics Bundle"), DefaultFileName(),
        QObject::tr("Zip files (*.zip)"));
    if (output.isEmpty()) {
        return false;
    }

    QTemporaryDir staging(QDir::tempPath() + QStringLiteral("/loquat-diagnostics-XXXXXX"));
    if (!staging.isValid()) {
        QMessageBox::warning(parent, QObject::tr("Diagnostics Bundle"),
                             QObject::tr("Could not create a temporary staging directory."));
        return false;
    }
    const QDir stage(staging.path());
    stage.mkpath(QStringLiteral("logs"));
    stage.mkpath(QStringLiteral("config"));

    const auto log_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir);
    const auto current_log = Common::Log::GetLogFilePath();
    const auto old_log = log_dir / (std::string{LOG_FILE} + ".old.txt");
    const auto game_log = LatestGameLog(log_dir);

    WriteSystemInfo(stage.filePath(QStringLiteral("system-info.txt")), ReportLines(current_log));

    QSet<QString> used;
    const auto add_log = [&](const std::filesystem::path& path, const QString& name) {
        if (path.empty() || !Common::FS::Exists(path)) {
            return;
        }
        const QString source = ToQString(path);
        if (used.contains(source)) {
            return;
        }
        used.insert(source);
        CopyRedactedFile(source, stage.filePath(QStringLiteral("logs/%1").arg(name)));
    };
    add_log(current_log, QStringLiteral("current.log"));
    add_log(old_log, QStringLiteral("previous-session.log"));
    add_log(game_log, QStringLiteral("latest-game-session.log"));

    const auto config_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
    CopyRedactedFile(ToQString(config_dir / "qt-config.ini"),
                     stage.filePath(QStringLiteral("config/qt-config.ini")));
    CopyRedactedFile(ToQString(config_dir / "gui_config.ini"),
                     stage.filePath(QStringLiteral("config/gui_config.ini")));

    WriteFile(stage.filePath(QStringLiteral("README.txt")),
              QObject::tr("Loquat diagnostics bundle\n\n"
                          "system-info.txt - build, host, GPU/audio settings, keys/firmware status\n"
                          "logs/ - current, previous and latest game session logs\n"
                          "config/ - Qt and GUI configuration\n\n"
                          "Home directories are replaced with <home>. Review the files before "
                          "sharing them publicly.\n"));

    if (!QtCommon::Compress::compressDir(output, staging.path())) {
        QMessageBox::warning(parent, QObject::tr("Diagnostics Bundle"),
                             QObject::tr("Failed to write the diagnostics bundle to:\n%1")
                                 .arg(output));
        return false;
    }

    QMessageBox dialog(parent);
    dialog.setWindowTitle(QObject::tr("Diagnostics Bundle"));
    dialog.setText(QObject::tr("Saved diagnostics bundle to:\n%1").arg(output));
    dialog.setDetailedText(QObject::tr("Contains logs, system/GPU info, keys/firmware status and "
                                       "redacted configuration. Review before sharing."));
    dialog.addButton(QMessageBox::Ok);
    QAbstractButton* open_button =
        dialog.addButton(QObject::tr("Open Folder"), QMessageBox::ActionRole);
    dialog.exec();
    if (dialog.clickedButton() == open_button) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(output).absolutePath()));
    }
    return true;
}

}
