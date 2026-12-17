#include "yuzu/mod_bank_dialog.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLineEdit>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTableWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <fmt/format.h>

#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "qt_common/qt_common.h"
#include "yuzu/save_backup.h"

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
    const QFileInfoList entries = QDir(dir.absolutePath())
                                      .entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    for (const auto& entry : entries) {
        if (entry.isFile()) {
            ++files;
            bytes += entry.size();
        }
    }
    const QString mtime = FormatTime(QFileInfo(dir.absolutePath()).lastModified().toMSecsSinceEpoch());
    return QObject::tr("%1 files, %2 bytes, modified %3").arg(QString::number(files), QString::number(bytes), mtime);
}

QString JoinParts(const QStringList& parts) {
    QStringList out;
    for (const auto& part : parts) {
        if (!part.trimmed().isEmpty()) {
            out << part.trimmed();
        }
    }
    return out.join(QStringLiteral(" | "));
}

QString BackupSummary(const SaveBackup::Slot& slot) {
    const QFileInfo info(QString::fromStdString(Common::FS::PathToUTF8String(slot.path)));
    QStringList parts;
    parts << QObject::tr("%1 bytes").arg(QString::number(info.size()));
    parts << QObject::tr("created %1").arg(FormatTime(slot.msecs_since_epoch));
    if (!slot.meta.action.isEmpty()) {
        parts << slot.meta.action;
    }
    if (slot.meta.pinned) {
        parts << QObject::tr("pinned");
    }
    if (slot.meta.known_good) {
        parts << QObject::tr("known good");
    }
    if (!slot.meta.note.trimmed().isEmpty()) {
        parts << QObject::tr("note: %1").arg(slot.meta.note.trimmed());
    }
    return JoinParts(parts);
}

SaveBackup::Metadata MakeMeta(u64 program_id, const QString& action, const std::filesystem::path& source) {
    SaveBackup::Metadata meta;
    meta.action = action;
    meta.title_id = QString::fromStdString(fmt::format("{:016X}", program_id));
    meta.source_path = QString::fromStdString(Common::FS::PathToUTF8String(source));
    meta.save_type = QStringLiteral("mods");
    meta.created_ms = QDateTime::currentMSecsSinceEpoch();
    return meta;
}

SaveBackup::Slot SelectedSlot(const QTableWidget* table) {
    SaveBackup::Slot out;
    if (!table) {
        return out;
    }
    const int row = table->currentRow();
    if (row < 0 || row >= table->rowCount()) {
        return out;
    }
    const auto* flag = table->item(row, 4);
    const auto* path_item = table->item(row, 3);
    if (!flag || !path_item || flag->text() != QStringLiteral("1")) {
        return out;
    }
    out.path = std::filesystem::path(Common::FS::ToU8String(path_item->text().toStdString()));
    out.name = QFileInfo(path_item->text()).completeBaseName();
    bool ok = false;
    out.meta = SaveBackup::ReadMetadata(out.path, &ok);
    out.has_metadata = ok;
    out.msecs_since_epoch = QFileInfo(path_item->text()).lastModified().toMSecsSinceEpoch();
    if (out.has_metadata && out.meta.created_ms > 0) {
        out.msecs_since_epoch = out.meta.created_ms;
    }
    return out;
}

}

ModBankDialog::ModBankDialog(QWidget* parent, u64 program_id_, std::filesystem::path mod_path_,
                             std::filesystem::path backup_dir_)
    : QDialog(parent), program_id(program_id_), mod_path(std::move(mod_path_)),
      backup_dir(std::move(backup_dir_)) {
    setWindowTitle(tr("Mod Bank - %1").arg(QString::fromStdString(fmt::format("{:016X}", program_id))));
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
    restore_last_pre_install_button = new QPushButton(tr("Restore Last Pre-Install"), this);
    rename_button = new QPushButton(tr("Rename/Label"), this);
    note_button = new QPushButton(tr("Note"), this);
    pin_button = new QPushButton(tr("Pin/Unpin"), this);
    known_good_button = new QPushButton(tr("Known Good"), this);
    delete_button = new QPushButton(tr("Delete Backup"), this);
    auto* open_mods = new QPushButton(tr("Open Mod Folder"), this);
    auto* open_backups = new QPushButton(tr("Open Backups Folder"), this);
    auto* close = new QPushButton(tr("Close"), this);

    actions->addWidget(backup_now);
    actions->addWidget(restore_button);
    actions->addWidget(restore_last_pre_install_button);
    actions->addWidget(rename_button);
    actions->addWidget(note_button);
    actions->addWidget(pin_button);
    actions->addWidget(known_good_button);
    actions->addWidget(delete_button);
    actions->addStretch();
    actions->addWidget(open_mods);
    actions->addWidget(open_backups);
    actions->addWidget(close);
    layout->addLayout(actions);

    connect(backup_now, &QPushButton::clicked, this, &ModBankDialog::OnBackupNow);
    connect(restore_button, &QPushButton::clicked, this, &ModBankDialog::OnRestore);
    connect(restore_last_pre_install_button, &QPushButton::clicked, this, &ModBankDialog::OnRestoreLastPreInstall);
    connect(delete_button, &QPushButton::clicked, this, &ModBankDialog::OnDeleteBackup);
    connect(rename_button, &QPushButton::clicked, this, &ModBankDialog::OnRenameLabel);
    connect(note_button, &QPushButton::clicked, this, &ModBankDialog::OnEditNote);
    connect(pin_button, &QPushButton::clicked, this, &ModBankDialog::OnTogglePinned);
    connect(known_good_button, &QPushButton::clicked, this, &ModBankDialog::OnToggleKnownGood);
    connect(open_mods, &QPushButton::clicked, this, &ModBankDialog::OnOpenModFolder);
    connect(open_backups, &QPushButton::clicked, this, &ModBankDialog::OnOpenBackupsFolder);
    connect(close, &QPushButton::clicked, this, &QDialog::accept);
    connect(table, &QTableWidget::itemSelectionChanged, this, [this] {
        const bool has_backup = !SelectedBackupPath().empty();
        restore_button->setEnabled(has_backup);
        delete_button->setEnabled(has_backup);
        rename_button->setEnabled(has_backup);
        note_button->setEnabled(has_backup);
        pin_button->setEnabled(has_backup);
        known_good_button->setEnabled(has_backup);
    });

    Refresh();
}

void ModBankDialog::Refresh() {
    table->setRowCount(0);
    info_label->setText(tr("Title %1\nCurrent mods: %2\nBackups: %3")
                            .arg(QString::fromStdString(fmt::format("{:016X}", program_id)),
                                 QString::fromStdString(Common::FS::PathToUTF8String(mod_path)),
                                 QString::fromStdString(Common::FS::PathToUTF8String(backup_dir))));

    AppendRow(tr("Current"), tr("Resolved mod folder"), DirSummary(mod_path),
              QString::fromStdString(Common::FS::PathToUTF8String(mod_path)), false);

    const auto backup_slots = SaveBackup::ListZipSlots(backup_dir);
    bool has_pre_install = false;
    for (const auto& slot : backup_slots) {
        const QString name = slot.meta.label.trimmed().isEmpty() ? slot.name : slot.meta.label.trimmed();
        AppendRow(tr("Backup"), name, BackupSummary(slot),
                  QString::fromStdString(Common::FS::PathToUTF8String(slot.path)), true);
        if (slot.meta.action == QStringLiteral("pre-install") || slot.name.startsWith(QStringLiteral("pre-install"))) {
            has_pre_install = true;
        }
    }

    if (table->rowCount() > 0) {
        table->selectRow(0);
    }
    const bool has_backup = !SelectedBackupPath().empty();
    restore_button->setEnabled(has_backup);
    delete_button->setEnabled(has_backup);
    rename_button->setEnabled(has_backup);
    note_button->setEnabled(has_backup);
    pin_button->setEnabled(has_backup);
    known_good_button->setEnabled(has_backup);
    restore_last_pre_install_button->setEnabled(has_pre_install);
}

void ModBankDialog::AppendRow(const QString& kind, const QString& name, const QString& detail,
                              const QString& path, bool is_backup) {
    const int row = table->rowCount();
    table->insertRow(row);
    table->setItem(row, 0, new QTableWidgetItem(kind));
    table->setItem(row, 1, new QTableWidgetItem(name));
    table->setItem(row, 2, new QTableWidgetItem(detail));
    table->setItem(row, 3, new QTableWidgetItem(path));
    table->setItem(row, 4, new QTableWidgetItem(is_backup ? QStringLiteral("1") : QStringLiteral("0")));
}

std::filesystem::path ModBankDialog::SelectedBackupPath() const {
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
    return std::filesystem::path(Common::FS::ToU8String(path_item->text().toStdString()));
}

void ModBankDialog::OnBackupNow() {
    if (QtCommon::system->IsPoweredOn()) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Stop the game before backing up mod data."));
        return;
    }
    const auto slot = SaveBackup::ModBackupsDir(program_id) /
                      std::filesystem::path(Common::FS::ToU8String(
                          QString(SaveBackup::MakeSlotName(QStringLiteral("manual")) + QStringLiteral(".zip")).toStdString()));
    const auto result = SaveBackup::BackupDirectory(mod_path, slot, tr("Mod data"),
                                                    MakeMeta(program_id, QStringLiteral("manual"), mod_path));
    if (!result.ok) {
        QMessageBox::warning(this, tr("Mod Bank"), result.message);
        return;
    }
    Refresh();
    QMessageBox::information(this, tr("Mod Bank"), tr("Backup created:\n%1").arg(QString::fromStdString(Common::FS::PathToUTF8String(result.path))));
}

void ModBankDialog::OnRestore() {
    if (QtCommon::system->IsPoweredOn()) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Stop the game before restoring mod data."));
        return;
    }
    const auto zip_path = SelectedBackupPath();
    if (zip_path.empty()) {
        QMessageBox::information(this, tr("Mod Bank"), tr("Select a backup slot first."));
        return;
    }
    if (QMessageBox::question(this, tr("Restore Mod Backup"),
                              tr("Restore this backup?\n\n%1\n\nCurrent mod files will be backed up automatically before restore.")
                                  .arg(QString::fromStdString(Common::FS::PathToUTF8String(zip_path))))
        != QMessageBox::Yes) {
        return;
    }
    if (SaveBackup::DirectoryHasContent(mod_path)) {
        const auto pre = SaveBackup::ModBackupsDir(program_id) /
                         std::filesystem::path(Common::FS::ToU8String(
                             QString(SaveBackup::MakeSlotName(QStringLiteral("pre-restore")) + QStringLiteral(".zip")).toStdString()));
        const auto backup = SaveBackup::BackupDirectory(mod_path, pre, tr("Mod data"),
                                                        MakeMeta(program_id, QStringLiteral("pre-restore"), mod_path));
        if (!backup.ok) {
            QMessageBox::warning(this, tr("Mod Bank"), tr("Could not back up current mods before restore: %1").arg(backup.message));
            return;
        }
    }
    if (!Common::FS::CreateDirs(mod_path)) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Could not create mod data folder."));
        return;
    }
    const auto result = SaveBackup::RestoreZipToDirectory(zip_path, mod_path, tr("Mod data"), true);
    if (!result.ok) {
        QMessageBox::warning(this, tr("Mod Bank"), result.message);
        return;
    }
    Refresh();
    QMessageBox::information(this, tr("Mod Bank"), result.message);
}

void ModBankDialog::OnRestoreLastPreInstall() {
    if (QtCommon::system->IsPoweredOn()) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Stop the game before restoring mod data."));
        return;
    }
    const auto backup_slots = SaveBackup::ListZipSlots(backup_dir);
    SaveBackup::Slot selected;
    for (const auto& slot : backup_slots) {
        const bool is_pre_install = slot.meta.action == QStringLiteral("pre-install") || slot.name.startsWith(QStringLiteral("pre-install"));
        if (!is_pre_install) {
            continue;
        }
        if (selected.path.empty() || slot.msecs_since_epoch > selected.msecs_since_epoch) {
            selected = slot;
        }
    }
    const auto zip_path = selected.path;
    if (zip_path.empty()) {
        QMessageBox::information(this, tr("Mod Bank"), tr("No pre-install mod backup was found."));
        return;
    }
    if (QMessageBox::question(this, tr("Restore Last Pre-Install Backup"),
                              tr("Restore the most recent pre-install mod backup?\n\n%1\n\nCurrent mod files will be backed up automatically before restore.")
                                  .arg(QString::fromStdString(Common::FS::PathToUTF8String(zip_path))))
        != QMessageBox::Yes) {
        return;
    }
    if (SaveBackup::DirectoryHasContent(mod_path)) {
        const auto pre = SaveBackup::ModBackupsDir(program_id) /
                         std::filesystem::path(Common::FS::ToU8String(
                             QString(SaveBackup::MakeSlotName(QStringLiteral("pre-restore")) + QStringLiteral(".zip")).toStdString()));
        const auto backup = SaveBackup::BackupDirectory(mod_path, pre, tr("Mod data"),
                                                        MakeMeta(program_id, QStringLiteral("pre-restore"), mod_path));
        if (!backup.ok) {
            QMessageBox::warning(this, tr("Mod Bank"), tr("Could not back up current mods before restore: %1").arg(backup.message));
            return;
        }
    }
    if (!Common::FS::CreateDirs(mod_path)) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Could not create mod data folder."));
        return;
    }
    const auto result = SaveBackup::RestoreZipToDirectory(zip_path, mod_path, tr("Mod data"), true);
    if (!result.ok) {
        QMessageBox::warning(this, tr("Mod Bank"), result.message);
        return;
    }
    Refresh();
    QMessageBox::information(this, tr("Mod Bank"), result.message);
}

void ModBankDialog::OnOpenModFolder() {
    if (!Common::FS::CreateDirs(mod_path)) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Could not create mod data folder."));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString(Common::FS::PathToUTF8String(mod_path))));
}

void ModBankDialog::OnOpenBackupsFolder() {
    if (!Common::FS::CreateDirs(backup_dir)) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Could not create backups folder."));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString(Common::FS::PathToUTF8String(backup_dir))));
}

void ModBankDialog::OnDeleteBackup() {
    const auto zip_path = SelectedBackupPath();
    if (zip_path.empty()) {
        return;
    }
    if (QMessageBox::question(this, tr("Delete Backup"), tr("Delete this backup?\n\n%1").arg(QString::fromStdString(Common::FS::PathToUTF8String(zip_path))))
        != QMessageBox::Yes) {
        return;
    }
    if (!SaveBackup::DeleteSlotFiles(zip_path)) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Could not delete backup."));
        return;
    }
    Refresh();
}

void ModBankDialog::OnRenameLabel() {
    const auto slot = SelectedSlot(table);
    if (slot.path.empty()) {
        return;
    }
    bool ok = false;
    const QString current = slot.meta.label.isEmpty() ? slot.name : slot.meta.label;
    const QString label = QInputDialog::getText(this, tr("Backup Label"), tr("Label for this backup:"), QLineEdit::Normal, current, &ok);
    if (!ok) {
        return;
    }
    SaveBackup::Metadata meta = slot.meta;
    meta.label = label.trimmed();
    if (meta.title_id.isEmpty()) {
        meta.title_id = QString::fromStdString(fmt::format("{:016X}", program_id));
    }
    if (meta.created_ms == 0) {
        meta.created_ms = slot.msecs_since_epoch;
    }
    if (!SaveBackup::WriteMetadata(slot.path, meta)) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Could not save backup metadata."));
        return;
    }
    Refresh();
}

void ModBankDialog::OnEditNote() {
    const auto slot = SelectedSlot(table);
    if (slot.path.empty()) {
        return;
    }
    bool ok = false;
    const QString note = QInputDialog::getMultiLineText(this, tr("Backup Note"), tr("Note for this backup:"), slot.meta.note, &ok);
    if (!ok) {
        return;
    }
    SaveBackup::Metadata meta = slot.meta;
    meta.note = note.trimmed();
    if (meta.title_id.isEmpty()) {
        meta.title_id = QString::fromStdString(fmt::format("{:016X}", program_id));
    }
    if (meta.created_ms == 0) {
        meta.created_ms = slot.msecs_since_epoch;
    }
    if (!SaveBackup::WriteMetadata(slot.path, meta)) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Could not save backup metadata."));
        return;
    }
    Refresh();
}

void ModBankDialog::OnTogglePinned() {
    const auto slot = SelectedSlot(table);
    if (slot.path.empty()) {
        return;
    }
    SaveBackup::Metadata meta = slot.meta;
    meta.pinned = !meta.pinned;
    if (meta.title_id.isEmpty()) {
        meta.title_id = QString::fromStdString(fmt::format("{:016X}", program_id));
    }
    if (meta.created_ms == 0) {
        meta.created_ms = slot.msecs_since_epoch;
    }
    if (!SaveBackup::WriteMetadata(slot.path, meta)) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Could not save backup metadata."));
        return;
    }
    Refresh();
}

void ModBankDialog::OnToggleKnownGood() {
    const auto slot = SelectedSlot(table);
    if (slot.path.empty()) {
        return;
    }
    SaveBackup::Metadata meta = slot.meta;
    meta.known_good = !meta.known_good;
    if (meta.title_id.isEmpty()) {
        meta.title_id = QString::fromStdString(fmt::format("{:016X}", program_id));
    }
    if (meta.created_ms == 0) {
        meta.created_ms = slot.msecs_since_epoch;
    }
    if (!SaveBackup::WriteMetadata(slot.path, meta)) {
        QMessageBox::warning(this, tr("Mod Bank"), tr("Could not save backup metadata."));
        return;
    }
    Refresh();
}
