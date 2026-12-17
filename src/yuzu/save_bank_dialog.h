#pragma once

#include <filesystem>
#include <QDialog>

#include "common/common_types.h"

class QLabel;
class QPushButton;
class QTableWidget;

class SaveBankDialog : public QDialog {
    Q_OBJECT

public:
    explicit SaveBankDialog(QWidget* parent, u64 program_id, std::filesystem::path save_path,
                            std::filesystem::path backup_dir, QString profile_id = {},
                            QString save_type = {});

private:
    void Refresh();
    void AppendRow(const QString& kind, const QString& name, const QString& detail,
                   const QString& path, bool is_backup);
    std::filesystem::path SelectedBackupPath() const;
    void OnBackupNow();
    void OnRestore();
    void OnExport();
    void OnImport();
    void OnDuplicateToProfile();
    void OnOpenSaveFolder();
    void OnOpenBackupsFolder();
    void OnDeleteBackup();
    void OnRenameLabel();
    void OnEditNote();
    void OnTogglePinned();
    void OnToggleKnownGood();

    u64 program_id{};
    std::filesystem::path save_path;
    std::filesystem::path backup_dir;
    QString profile_id;
    QString save_type;

    QLabel* info_label{};
    QTableWidget* table{};
    QPushButton* restore_button{};
    QPushButton* delete_button{};
    QPushButton* rename_button{};
    QPushButton* note_button{};
    QPushButton* pin_button{};
    QPushButton* known_good_button{};
};
