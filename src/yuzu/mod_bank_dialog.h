#pragma once

#include <filesystem>
#include <QDialog>

#include "common/common_types.h"

class QLabel;
class QPushButton;
class QTableWidget;

class ModBankDialog : public QDialog {
    Q_OBJECT

public:
    explicit ModBankDialog(QWidget* parent, u64 program_id, std::filesystem::path mod_path,
                           std::filesystem::path backup_dir);

private:
    void Refresh();
    void AppendRow(const QString& kind, const QString& name, const QString& detail,
                   const QString& path, bool is_backup);
    std::filesystem::path SelectedBackupPath() const;
    void OnBackupNow();
    void OnRestore();
    void OnRestoreLastPreInstall();
    void OnOpenModFolder();
    void OnOpenBackupsFolder();
    void OnDeleteBackup();
    void OnRenameLabel();
    void OnEditNote();
    void OnTogglePinned();
    void OnToggleKnownGood();

    u64 program_id{};
    std::filesystem::path mod_path;
    std::filesystem::path backup_dir;

    QLabel* info_label{};
    QTableWidget* table{};
    QPushButton* restore_button{};
    QPushButton* restore_last_pre_install_button{};
    QPushButton* delete_button{};
    QPushButton* rename_button{};
    QPushButton* note_button{};
    QPushButton* pin_button{};
    QPushButton* known_good_button{};
};
