// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <QDesktopServices>
#include <QIcon>
#include <QPushButton>
#include <QUrl>
#include <fmt/ranges.h>
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/scm_rev.h"
#include "frontend_common/firmware_manager.h"
#include "qt_common/qt_common.h"
#include "qt_common/util/content.h"
#include "ui_aboutdialog.h"
#include "yuzu/about_dialog.h"

AboutDialog::AboutDialog(QWidget* parent)
    : QDialog(parent), ui{std::make_unique<Ui::AboutDialog>()} {
    static const std::string build_id = std::string{Common::g_build_id};
    static const std::string yuzu_build =
        fmt::format("{} | {} | {}", std::string{Common::g_build_name},
                    std::string{Common::g_build_version}, std::string{Common::g_compiler_id});

    const auto override_build =
        fmt::format(fmt::runtime(std::string(Common::g_title_bar_format_idle)), build_id);
    const auto yuzu_build_version = override_build.empty() ? yuzu_build : override_build;

    ui->setupUi(this);
    // Try and request the icon from Qt theme (Linux?)
    const QIcon yuzu_logo = QIcon::fromTheme(QStringLiteral("org.yuzu_emu.yuzu"));
    if (!yuzu_logo.isNull()) {
        ui->labelLogo->setPixmap(yuzu_logo.pixmap(200));
    }
    ui->labelBuildInfo->setText(
        ui->labelBuildInfo->text().arg(QString::fromStdString(yuzu_build_version),
                                       QString::fromUtf8(Common::g_build_date).left(10)));

    connect(ui->buttonInstallKeys, &QPushButton::clicked, this, [this] {
        QtCommon::Content::InstallKeys();
        RefreshStatus();
    });
    connect(ui->buttonInstallFirmware, &QPushButton::clicked, this, [this] {
        QtCommon::Content::InstallFirmware();
        RefreshStatus();
    });
    connect(ui->buttonOpenKeysFolder, &QPushButton::clicked, this, [] {
        const auto keys_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::KeysDir);
        void(Common::FS::CreateDir(keys_dir));
        QDesktopServices::openUrl(
            QUrl::fromLocalFile(QString::fromStdString(Common::FS::PathToUTF8String(keys_dir))));
    });

    RefreshStatus();
}

AboutDialog::~AboutDialog() = default;

void AboutDialog::RefreshStatus() {
    const auto keys_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::KeysDir);
    const bool prod_keys = Common::FS::Exists(keys_dir / "prod.keys");
    const bool title_keys = Common::FS::Exists(keys_dir / "title.keys");

    ui->labelProdKeysStatus->setText(prod_keys ? tr("Found") : tr("Missing"));
    ui->labelTitleKeysStatus->setText(
        title_keys ? tr("Found") : tr("Missing (optional)"));

    QStringList missing;
    if (!prod_keys) {
        missing << tr("prod.keys");
    }

    const auto pair = FirmwareManager::GetFirmwareVersion(*QtCommon::system);
    const auto firmware_data = pair.first;
    const auto result = pair.second;
    const auto home_menu = FirmwareManager::FindHomeMenu(*QtCommon::system);
    const bool has_firmware = FirmwareManager::CheckFirmwarePresence(*QtCommon::system) ||
                              home_menu == FirmwareManager::HomeMenu::Switch2;

    QString firmware_text;
    if (home_menu == FirmwareManager::HomeMenu::Switch2Format) {
        firmware_text = tr("Switch 2 firmware detected (not supported)");
        missing << tr("Switch 1 firmware");
    } else if (has_firmware && result.IsSuccess()) {
        const std::string display_version(firmware_data.display_version.data());
        const std::string display_title(firmware_data.display_title.data());
        firmware_text = tr("%1 (%2)")
                            .arg(QString::fromStdString(display_version),
                                 QString::fromStdString(display_title));
    } else if (has_firmware) {
        firmware_text = tr("Installed (version unreadable)");
        missing << tr("readable firmware version");
    } else {
        firmware_text = tr("Not installed");
        missing << tr("firmware");
    }

    if (missing.isEmpty()) {
        firmware_text += tr(" - no missing components");
    } else {
        firmware_text += tr(" - missing: %1").arg(missing.join(QStringLiteral(", ")));
    }

    ui->labelFirmwareStatus->setText(firmware_text);
}
