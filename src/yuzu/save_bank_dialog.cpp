#include "yuzu/save_bank_dialog.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTableWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <fmt/format.h>

#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "core/file_sys/savedata_factory.h"
#include "core/file_sys/vfs/vfs.h"
#include "qt_common/qt_common.h"
#include "yuzu/save_backup.h"
#include "yuzu/util/util.h"

namespace {

QString FormatTime(qint64 msecs_since_epoch) {
    const QDateTime dt = QDateTime::fromMSecsSinceEpoch(msecs_since_epoch);
    return dt.isValid() ? dt.toString(QStringLiteral("yyyy-MM-dd hh:mm:ss")) : QObject::tr("unknown");
}

QString DirSummary(const std::filesystem::path& path) {
    const QDir dir(QString::fromStdString(Common::FS::PathToUTF8String(path)));
    if (!dir.exists()) {
        return QObject::tr("Missing");
    }
    qint64 files = 0;
    qint64 bytes = 0;
    const QFileInfoList entries = QDir(dir.absolutePath()).entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    for (const auto& entry : entries) {
        if (entry.isFile()) {
            ++files;
            bytes += entry.size();
        }
    }
    const QString mtime = FormatTime(dir.exists() ? QFileInfo(dir.absolutePath()).lastModified().toMSecsSinceEpoch() : 0);
    return QObject::tr("%1 files, %2 bytes, modified %3").arg(QString::number(files), QString::number(bytes), mtime);
}

QString BackupSummary(const SaveBackup::Slot& slot) {
    const QFileInfo info(QString::fromStdString(Common::FS::PathToUTF8String(slot.path)));
    return QObject::tr("%1 bytes, created %2").arg(QString::number(info.size()), FormatTime(slot.msecs_since_epoch));
}

}

SaveBankDialog::SaveBankDialog(QWidget* parent, u64 program_id_, std::filesystem::path save_path_,
                               std::filesystem::path backup_dir_)
    : QDialog(parent), program_id(program_id_), save_path(std::move(save_path_)),
      backup_dir(std::move(backup_dir_)) {
    setWindowTitle(tr("Save Bank - %1").arg(QString::fromStdString(fmt::format("{:016X}", program_id))));
    resize(980, 520);

    auto* layout = new QVBoxLayout(this);
    info_label = new QLabel(this);
    info_label->setWordWrap(true);
    layout->addWidget(info_label);

    table = new QTableWidget(this);
    table->setColumnCount(5);
    table->setHorizontalHeaderLabels({tr("Kind"), tr("Name"), tr("Details"), tr("Path"), tr("Backup")});
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->horizontalHeader()->setStretchLastSection(true);
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    table->setColumnHidden(4, true);
    layout->addWidget(table);

    auto* actions = new QHBoxLayout();
    auto* backup_now = new QPushButton(tr("Backup Now"), this);
    restore_button = new QPushButton(tr("Restore Selected"), this);
    auto* export_button = new QPushButton(tr("Export Save..."), this);
    auto* import_button = new QPushButton(tr("Import Save..."), this);
    auto* duplicate_button = new QPushButton(tr("Duplicate to Profile..."), this);
    delete_button = new QPushButton(tr("Delete Backup"), this);
    auto* open_save = new QPushButton(tr("Open Save Folder"), this);
    auto* open_backups = new QPushButton(tr("Open Backups Folder"), this);
    auto* close = new QPushButton(tr("Close"), this);

    actions->addWidget(backup_now);
    actions->addWidget(restore_button);
    actions->addWidget(export_button);
    actions->addWidget(import_button);
    actions->addWidget(duplicate_button);
    actions->addWidget(delete_button);
    actions->addStretch();
    actions->addWidget(open_save);
    actions->addWidget(open_backups);
    actions->addWidget(close);
    layout->addLayout(actions);

    connect(backup_now, &QPushButton::clicked, this, &SaveBankDialog::OnBackupNow);
    connect(restore_button, &QPushButton::clicked, this, &SaveBankDialog::OnRestore);
    connect(export_button, &QPushButton::clicked, this, &SaveBankDialog::OnExport);
    connect(import_button, &QPushButton::clicked, this, &SaveBankDialog::OnImport);
    connect(duplicate_button, &QPushButton::clicked, this, &SaveBankDialog::OnDuplicateToProfile);
    connect(delete_button, &QPushButton::clicked, this, &SaveBankDialog::OnDeleteBackup);
    connect(open_save, &QPushButton::clicked, this, &SaveBankDialog::OnOpenSaveFolder);
    connect(open_backups, &QPushButton::clicked, this, &SaveBankDialog::OnOpenBackupsFolder);
    connect(close, &QPushButton::clicked, this, &QDialog::accept);
    connect(table, &QTableWidget::itemSelectionChanged, this, [this] {
        const bool has_backup = !SelectedBackupPath().empty();
        restore_button->setEnabled(has_backup);
        delete_button->setEnabled(has_backup);
    });

    Refresh();
}

void SaveBankDialog::Refresh() {
    table->setRowCount(0);
    info_label->setText(tr("Title %1\nCurrent save: %2\nBackups: %3")
                            .arg(QString::fromStdString(fmt::format("{:016X}", program_id)),
                                 QString::fromStdString(Common::FS::PathToUTF8String(save_path)),
                                 QString::fromStdString(Common::FS::PathToUTF8String(backup_dir))));

    AppendRow(tr("Current"), tr("Resolved save"), DirSummary(save_path),
              QString::fromStdString(Common::FS::PathToUTF8String(save_path)), false);

    const auto backup_slots = SaveBackup::ListZipSlots(backup_dir);
    for (const auto& slot : backup_slots) {
        AppendRow(tr("Backup"), slot.name, BackupSummary(slot),
                  QString::fromStdString(Common::FS::PathToUTF8String(slot.path)), true);
    }

    if (table->rowCount() > 0) {
        table->selectRow(0);
    }
    const bool has_backup = !SelectedBackupPath().empty();
    restore_button->setEnabled(has_backup);
    delete_button->setEnabled(has_backup);
}

void SaveBankDialog::AppendRow(const QString& kind, const QString& name, const QString& detail,
                               const QString& path, bool is_backup) {
    const int row = table->rowCount();
    table->insertRow(row);
    table->setItem(row, 0, new QTableWidgetItem(kind));
    table->setItem(row, 1, new QTableWidgetItem(name));
    table->setItem(row, 2, new QTableWidgetItem(detail));
    table->setItem(row, 3, new QTableWidgetItem(path));
    table->setItem(row, 4, new QTableWidgetItem(is_backup ? QStringLiteral("1") : QStringLiteral("0")));
}

std::filesystem::path SaveBankDialog::SelectedBackupPath() const {
    const auto items = table->selectedItems();
    if (items.isEmpty()) {
        return {};
    }
    const int row = table->currentRow();
    if (row < 0 || row >= table->rowCount()) {
        return {};
    }
    const auto* flag = table->item(row, 4);
    const auto* path_item = table->item(row, 3);
    if (!flag || !path_item || flag->text() != QStringLiteral("1")) {
        return {};
    }
    return std::filesystem::u8path(path_item->text().toStdString());
}

void SaveBankDialog::OnBackupNow() {
    if (QtCommon::system->IsPoweredOn()) {
        QMessageBox::warning(this, tr("Save Bank"), tr("Stop the game before backing up save data."));
        return;
    }
    const auto slot = SaveBackup::SaveBackupsDir(program_id) /
                      std::filesystem::u8path(QString(SaveBackup::MakeSlotName(QStringLiteral("manual")) + QStringLiteral(".zip")).toStdString());
    const auto result = SaveBackup::BackupDirectory(save_path, slot, tr("Save data"));
    if (!result.ok) {
        QMessageBox::warning(this, tr("Save Bank"), result.message);
        return;
    }
    Refresh();
    QMessageBox::information(this, tr("Save Bank"), tr("Backup created:\n%1").arg(QString::fromStdString(Common::FS::PathToUTF8String(result.path))));
}

void SaveBankDialog::OnRestore() {
    if (QtCommon::system->IsPoweredOn()) {
        QMessageBox::warning(this, tr("Save Bank"), tr("Stop the game before restoring save data."));
        return;
    }
    const auto zip_path = SelectedBackupPath();
    if (zip_path.empty()) {
        QMessageBox::information(this, tr("Save Bank"), tr("Select a backup slot first."));
        return;
    }
    if (QMessageBox::question(this, tr("Restore Save Backup"),
                              tr("Restore this backup?\n\n%1\n\nCurrent save data will be backed up automatically before restore.")
                                  .arg(QString::fromStdString(Common::FS::PathToUTF8String(zip_path))))
        != QMessageBox::Yes) {
        return;
    }
    if (SaveBackup::DirectoryHasContent(save_path)) {
        const auto pre = SaveBackup::SaveBackupsDir(program_id) /
                         std::filesystem::u8path(QString(SaveBackup::MakeSlotName(QStringLiteral("pre-restore")) + QStringLiteral(".zip")).toStdString());
        const auto backup = SaveBackup::BackupDirectory(save_path, pre, tr("Save data"));
        if (!backup.ok) {
            QMessageBox::warning(this, tr("Save Bank"), tr("Could not back up current save before restore: %1").arg(backup.message));
            return;
        }
    }
    Common::FS::CreateDirs(save_path);
    const auto result = SaveBackup::RestoreZipToDirectory(zip_path, save_path, tr("Save data"), true);
    if (!result.ok) {
        QMessageBox::warning(this, tr("Save Bank"), result.message);
        return;
    }
    Refresh();
    QMessageBox::information(this, tr("Save Bank"), result.message);
}

void SaveBankDialog::OnExport() {
    const QString default_name = QStringLiteral("save-%1-%2.zip")
                                     .arg(QString::fromStdString(fmt::format("{:016X}", program_id)),
                                          SaveBackup::MakeSlotName());
    const QString file = QFileDialog::getSaveFileName(this, tr("Export Save"), QDir::home().filePath(default_name), tr("Zip Archives (*.zip)"));
    if (file.isEmpty()) {
        return;
    }
    const auto result = SaveBackup::ExportDirectory(save_path, std::filesystem::u8path(file.toStdString()), tr("Save data"));
    if (!result.ok) {
        QMessageBox::warning(this, tr("Save Bank"), result.message);
        return;
    }
    QMessageBox::information(this, tr("Save Bank"), tr("Save exported to:\n%1").arg(file));
}

void SaveBankDialog::OnImport() {
    if (QtCommon::system->IsPoweredOn()) {
        QMessageBox::warning(this, tr("Save Bank"), tr("Stop the game before importing save data."));
        return;
    }
    const QString file = QFileDialog::getOpenFileName(this, tr("Import Save"), QString(), tr("Zip Archives (*.zip)"));
    if (file.isEmpty()) {
        return;
    }
    if (QMessageBox::question(this, tr("Import Save"),
                              tr("Import this save archive?\n\n%1\n\nCurrent save data will be backed up automatically before import.")
                                  .arg(file))
        != QMessageBox::Yes) {
        return;
    }
    if (SaveBackup::DirectoryHasContent(save_path)) {
        const auto pre = SaveBackup::SaveBackupsDir(program_id) /
                         std::filesystem::u8path(QString(SaveBackup::MakeSlotName(QStringLiteral("pre-import")) + QStringLiteral(".zip")).toStdString());
        const auto backup = SaveBackup::BackupDirectory(save_path, pre, tr("Save data"));
        if (!backup.ok) {
            QMessageBox::warning(this, tr("Save Bank"), tr("Could not back up current save before import: %1").arg(backup.message));
            return;
        }
    }
    Common::FS::CreateDirs(save_path);
    const auto result = SaveBackup::ImportZip(std::filesystem::u8path(file.toStdString()), save_path, tr("Save data"), true);
    if (!result.ok) {
        QMessageBox::warning(this, tr("Save Bank"), result.message);
        return;
    }
    Refresh();
    QMessageBox::information(this, tr("Save Bank"), result.message);
}

void SaveBankDialog::OnDuplicateToProfile() {
    if (QtCommon::system->IsPoweredOn()) {
        QMessageBox::warning(this, tr("Save Bank"), tr("Stop the game before copying save data."));
        return;
    }
    const auto selected_uuid = ::GetProfileID();
    if (!selected_uuid) {
        return;
    }

    const auto save_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);
    auto vfs_save_dir = QtCommon::vfs->OpenDirectory(Common::FS::PathToUTF8String(save_dir), FileSys::OpenMode::Read);
    const auto save_data_path = FileSys::SaveDataFactory::GetFullPath(
        {}, vfs_save_dir, FileSys::SaveDataSpaceId::User, FileSys::SaveDataType::Account,
        program_id, selected_uuid->AsU128(), 0);
    const auto destination = Common::FS::ConcatPathSafe(save_dir, save_data_path);

    if (destination == save_path) {
        QMessageBox::information(this, tr("Save Bank"), tr("The selected profile already uses this save location."));
        return;
    }

    if (QMessageBox::question(this, tr("Duplicate to Profile"),
                              tr("Copy the current save to the selected profile?\n\nFrom:\n%1\n\nTo:\n%2\n\nThe destination save will be backed up automatically before overwrite.")
                                  .arg(QString::fromStdString(Common::FS::PathToUTF8String(save_path)),
                                       QString::fromStdString(Common::FS::PathToUTF8String(destination))))
        != QMessageBox::Yes) {
        return;
    }

    if (SaveBackup::DirectoryHasContent(destination)) {
        const auto pre = SaveBackup::SaveBackupsDir(program_id) /
                         std::filesystem::u8path(QString(SaveBackup::MakeSlotName(QStringLiteral("pre-migrate")) + QStringLiteral(".zip")).toStdString());
        const auto backup = SaveBackup::BackupDirectory(destination, pre, tr("Save data"));
        if (!backup.ok) {
            QMessageBox::warning(this, tr("Save Bank"), tr("Could not back up destination save before copy: %1").arg(backup.message));
            return;
        }
    }

    Common::FS::CreateDirs(destination);
    const auto result = SaveBackup::CopyDirectory(save_path, destination, tr("Save data"), true);
    if (!result.ok) {
        QMessageBox::warning(this, tr("Save Bank"), result.message);
        return;
    }
    QMessageBox::information(this, tr("Save Bank"), tr("Save copied to selected profile.\n\n%1").arg(QString::fromStdString(Common::FS::PathToUTF8String(destination))));
}

void SaveBankDialog::OnOpenSaveFolder() {
    Common::FS::CreateDirs(save_path);
    QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString(Common::FS::PathToUTF8String(save_path))));
}

void SaveBankDialog::OnOpenBackupsFolder() {
    Common::FS::CreateDirs(backup_dir);
    QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString(Common::FS::PathToUTF8String(backup_dir))));
}

void SaveBankDialog::OnDeleteBackup() {
    const auto zip_path = SelectedBackupPath();
    if (zip_path.empty()) {
        return;
    }
    if (QMessageBox::question(this, tr("Delete Backup"), tr("Delete this backup?\n\n%1").arg(QString::fromStdString(Common::FS::PathToUTF8String(zip_path))))
        != QMessageBox::Yes) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(zip_path, ec);
    if (ec) {
        QMessageBox::warning(this, tr("Save Bank"), tr("Could not delete backup: %1").arg(QString::fromStdString(ec.message())));
        return;
    }
    Refresh();
}
