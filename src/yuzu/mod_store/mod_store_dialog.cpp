// SPDX-FileCopyrightText: Copyright 2026 Loquat Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/mod_store/mod_store_dialog.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>
#include <variant>

#include <QAbstractItemView>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QEventLoop>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSet>
#include <QSplitter>
#include <QTemporaryFile>
#include <QVBoxLayout>

#include "common/fs/path_util.h"
#include "common/scm_rev.h"
#include "yuzu/mod_store/mod_store_client.h"
#include "yuzu/mod_store/mod_store_install.h"

namespace ModStore {
namespace {

std::optional<qulonglong> BuildOrdinal(const QString& tag) {
    static const QRegularExpression format(QStringLiteral("^build-[1-9][0-9]*$"));
    bool ok = false;
    const auto number = tag.mid(6).toULongLong(&ok);
    if (!ok || !format.match(tag).hasMatch()) {
        return std::nullopt;
    }
    return number;
}

bool KnownBuild(const QString& build) {
    static const QRegularExpression format(QStringLiteral("^[0-9A-Fa-f]{64}$"));
    return format.match(build).hasMatch() &&
           std::ranges::any_of(build, [](QChar digit) { return digit != QLatin1Char('0'); });
}

enum class Compatibility { Match, Unknown, Mismatch };

Compatibility MatchVersion(const QString& selected_title, const GameIdentity& game,
                           const Version& version) {
    if (selected_title != version.title_id ||
        (!game.display_version.isEmpty() && game.display_version != version.game_version) ||
        (KnownBuild(game.build_id) &&
         game.build_id.compare(version.build_id, Qt::CaseInsensitive) != 0)) {
        return Compatibility::Mismatch;
    }
    const auto running = BuildOrdinal(QString::fromLatin1(Common::g_build_release_tag));
    const auto required = BuildOrdinal(version.min_lichii_build); // field name kept for protocol
    if (running && required && *running < *required) {
        return Compatibility::Mismatch;
    }
    return game.installed && !game.display_version.isEmpty() && KnownBuild(game.build_id) &&
                   running && required
               ? Compatibility::Match
               : Compatibility::Unknown;
}

Compatibility MatchGitHubBuild(const GameIdentity& game, const GitHubBuild& build) {
    if (!game.installed || !KnownBuild(game.build_id)) {
        return Compatibility::Unknown;
    }
    if (build.main) {
        return game.build_id.startsWith(build.id, Qt::CaseInsensitive) ? Compatibility::Match
                                                                      : Compatibility::Mismatch;
    }
    return build.id.size() == 64 && game.build_id.compare(build.id, Qt::CaseInsensitive) == 0
               ? Compatibility::Match
               : Compatibility::Unknown;
}

struct Offer {
    std::variant<Version, ExternalFile, GitHubBuild> file;
    QString version;
    Compatibility compatibility;
    bool supported;
    QString label;
    QString tooltip;
};

QString ExternalVersionPrefix(qint64 id) {
    return QStringLiteral("%1-").arg(id);
}

QString ExternalVersion(qint64 id, const QByteArray& sha256) {
    return ExternalVersionPrefix(id) + QString::fromLatin1(sha256.toHex().left(16));
}

QString DisplaySource(Source source) {
    switch (source) {
    case Source::GameBanana:
        return QStringLiteral("GameBanana");
    case Source::GitHub:
        return QStringLiteral("GitHub");
    case Source::Submission:
        return QObject::tr("Loquat catalog");
    case Source::Demo:
        return QObject::tr("Sample");
    }
    return {};
}

class Dialog final : public QDialog {
public:
    explicit Dialog(QWidget* parent, DialogContext context_) : QDialog(parent), context(std::move(context_)) {
        setWindowTitle(tr("Mod Store"));
        resize(1180, 760);
        BuildUi();
        Wire();
        LoadGames();
    }

private:
    void BuildUi() {
        auto* root = new QHBoxLayout(this);

        auto* left = new QWidget(this);
        auto* left_layout = new QVBoxLayout(left);
        left_layout->setContentsMargins(0, 0, 0, 0);

        auto* game_row = new QHBoxLayout();
        game_search = new QLineEdit(left);
        game_search->setPlaceholderText(tr("Search games / title ID..."));
        game_combo = new QComboBox(left);
        game_combo->setMinimumWidth(260);
        game_combo->setInsertPolicy(QComboBox::NoInsert);
        game_row->addWidget(game_search, 1);
        game_row->addWidget(game_combo, 1);
        left_layout->addLayout(game_row);

        auto* filter_row = new QHBoxLayout();
        mod_search = new QLineEdit(left);
        mod_search->setPlaceholderText(tr("Search mods..."));
        type_combo = new QComboBox(left);
        type_combo->addItem(tr("All types"), -1);
        type_combo->addItem(tr("Graphics"), static_cast<int>(ModType::Graphics));
        type_combo->addItem(tr("FPS/Performance"), static_cast<int>(ModType::Fps));
        type_combo->addItem(tr("Cheats"), static_cast<int>(ModType::Cheats));
        type_combo->addItem(tr("Translation"), static_cast<int>(ModType::Translation));
        type_combo->addItem(tr("Gameplay"), static_cast<int>(ModType::Gameplay));
        sort_combo = new QComboBox(left);
        sort_combo->addItem(tr("Recently updated"), static_cast<int>(Sort::Updated));
        sort_combo->addItem(tr("Name"), static_cast<int>(Sort::Name));
        filter_row->addWidget(mod_search, 1);
        filter_row->addWidget(type_combo);
        filter_row->addWidget(sort_combo);
        left_layout->addLayout(filter_row);

        mod_list = new QListWidget(left);
        mod_list->setAlternatingRowColors(true);
        mod_list->setSelectionMode(QAbstractItemView::SingleSelection);
        left_layout->addWidget(mod_list, 1);

        status_label = new QLabel(left);
        status_label->setWordWrap(true);
        left_layout->addWidget(status_label);

        auto* right = new QWidget(this);
        auto* right_layout = new QVBoxLayout(right);
        right_layout->setContentsMargins(0, 0, 0, 0);

        title_label = new QLabel(tr("Select a mod"), right);
        QFont title_font = title_label->font();
        title_font.setPointSize(title_font.pointSize() + 3);
        title_font.setBold(true);
        title_label->setFont(title_font);
        title_label->setWordWrap(true);
        right_layout->addWidget(title_label);

        meta_label = new QLabel(right);
        meta_label->setWordWrap(true);
        meta_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        right_layout->addWidget(meta_label);

        description = new QPlainTextEdit(right);
        description->setReadOnly(true);
        description->setMinimumHeight(180);
        right_layout->addWidget(description, 1);

        auto* form = new QFormLayout();
        version_combo = new QComboBox(right);
        form->addRow(tr("Version / file:"), version_combo);
        right_layout->addLayout(form);

        compat_label = new QLabel(right);
        compat_label->setWordWrap(true);
        right_layout->addWidget(compat_label);

        auto* buttons = new QHBoxLayout();
        install_button = new QPushButton(tr("Install"), right);
        enable_button = new QPushButton(tr("Enable"), right);
        uninstall_button = new QPushButton(tr("Uninstall"), right);
        buttons->addWidget(install_button);
        buttons->addWidget(enable_button);
        buttons->addWidget(uninstall_button);
        buttons->addStretch();
        right_layout->addLayout(buttons);

        progress_label = new QLabel(right);
        progress_label->setWordWrap(true);
        right_layout->addWidget(progress_label);

        auto* close_box = new QDialogButtonBox(QDialogButtonBox::Close, right);
        connect(close_box, &QDialogButtonBox::rejected, this, &QDialog::reject);
        right_layout->addWidget(close_box);

        auto* splitter = new QSplitter(this);
        splitter->addWidget(left);
        splitter->addWidget(right);
        splitter->setStretchFactor(0, 3);
        splitter->setStretchFactor(1, 4);
        root->addWidget(splitter);
    }

    void Wire() {
        connect(game_search, &QLineEdit::textChanged, this, [this](const QString& text) {
            FilterGames(text);
        });
        connect(game_combo, &QComboBox::currentIndexChanged, this, [this](int) {
            OnGameChanged();
        });
        connect(mod_search, &QLineEdit::returnPressed, this, [this] { ReloadMods(); });
        connect(type_combo, &QComboBox::currentIndexChanged, this, [this](int) { ReloadMods(); });
        connect(sort_combo, &QComboBox::currentIndexChanged, this, [this](int) { ReloadMods(); });
        connect(mod_list, &QListWidget::currentRowChanged, this, [this](int row) { OnModSelected(row); });
        connect(version_combo, &QComboBox::currentIndexChanged, this, [this](int) { UpdateActionState(); });
        connect(install_button, &QPushButton::clicked, this, [this] { InstallSelected(); });
        connect(enable_button, &QPushButton::clicked, this, [this] { ToggleEnabled(); });
        connect(uninstall_button, &QPushButton::clicked, this, [this] { UninstallSelected(); });
    }

    void SetStatus(const QString& text) {
        status_label->setText(text);
    }

    void LoadGames() {
        SetStatus(tr("Loading games..."));
        games.clear();
        game_combo->clear();

        // Add library games first.
        for (const auto& g : context.library_games) {
            games.push_back(Game{.title_id = g.title_id.toUpper(), .name = g.name, .mod_count = 0});
        }

        // Merge games from API.
        Client client(context.base_url, this);
        QEventLoop loop;
        client.GetGames(0, 200, [&](std::variant<Page<Game>, Error> result) {
            if (auto* page = std::get_if<Page<Game>>(&result)) {
                for (const auto& item : page->items) {
                    auto it = std::find_if(games.begin(), games.end(), [&](const Game& g) {
                        return g.title_id.compare(item.title_id, Qt::CaseInsensitive) == 0;
                    });
                    if (it == games.end()) {
                        games.push_back(item);
                    } else {
                        if (it->name.isEmpty()) it->name = item.name;
                        it->mod_count = item.mod_count;
                    }
                }
            } else if (auto* err = std::get_if<Error>(&result)) {
                SetStatus(tr("Catalog games could not be fully loaded: %1").arg(err->message));
            }
            loop.quit();
        });
        loop.exec();

        std::sort(games.begin(), games.end(), [](const Game& a, const Game& b) {
            if (a.name != b.name) return a.name.localeAwareCompare(b.name) < 0;
            return a.title_id < b.title_id;
        });

        FilterGames(QString{});
        SelectInitialGame();
        if (game_combo->count() == 0) {
            SetStatus(tr("No games found. You can still open the store from a game with a known title ID."));
        } else {
            SetStatus(tr("Select a game to browse mods."));
        }
    }

    void FilterGames(const QString& text) {
        const QString needle = text.trimmed();
        game_combo->blockSignals(true);
        game_combo->clear();
        for (const auto& g : games) {
            const QString label = g.name.isEmpty()
                                      ? g.title_id
                                      : QStringLiteral("%1  [%2]").arg(g.name, g.title_id);
            if (needle.isEmpty() || label.contains(needle, Qt::CaseInsensitive) ||
                g.title_id.contains(needle, Qt::CaseInsensitive)) {
                game_combo->addItem(label, g.title_id);
            }
        }
        game_combo->blockSignals(false);
        if (game_combo->count() > 0 && game_combo->currentIndex() < 0) {
            game_combo->setCurrentIndex(0);
        }
        OnGameChanged();
    }

    void SelectInitialGame() {
        if (context.initial_title_id.isEmpty()) return;
        const QString wanted = context.initial_title_id.toUpper();
        for (int i = 0; i < game_combo->count(); ++i) {
            if (game_combo->itemData(i).toString().compare(wanted, Qt::CaseInsensitive) == 0) {
                game_combo->setCurrentIndex(i);
                return;
            }
        }
        // Not in list: add it.
        game_combo->addItem(wanted, wanted);
        game_combo->setCurrentIndex(game_combo->count() - 1);
    }

    QString SelectedTitleId() const {
        return game_combo->currentData().toString().toUpper();
    }

    void OnGameChanged() {
        selected_mod = {};
        mod_list->clear();
        offers.clear();
        version_combo->clear();
        UpdateDetails();
        if (SelectedTitleId().isEmpty()) {
            SetStatus(tr("Select a game."));
            return;
        }
        ReloadMods();
    }

    void ReloadMods() {
        const QString title_id = SelectedTitleId();
        if (title_id.isEmpty()) return;

        ModFilter filter;
        filter.title_id = title_id;
        filter.query = mod_search->text().trimmed();
        const int type_data = type_combo->currentData().toInt();
        if (type_data >= 0) {
            filter.type = static_cast<ModType>(type_data);
        }
        filter.sort = static_cast<Sort>(sort_combo->currentData().toInt());

        SetStatus(tr("Loading mods..."));
        mods.clear();
        mod_list->clear();
        selected_mod = {};

        Client client(context.base_url, this);
        QEventLoop loop;
        client.GetMods(filter, 0, 100, [&](std::variant<Page<Mod>, Error> result) {
            if (auto* page = std::get_if<Page<Mod>>(&result)) {
                mods = page->items;
                for (const auto& mod : mods) {
                    auto* item = new QListWidgetItem(mod.name, mod_list);
                    const QString src = DisplaySource(mod.source);
                    QString sub = mod.summary;
                    if (!src.isEmpty()) sub = QStringLiteral("[%1] %2").arg(src, sub);
                    item->setToolTip(sub);
                    item->setData(Qt::UserRole, mod.id);
                }
                if (mods.isEmpty()) {
                    SetStatus(tr("No mods found for this game/filter."));
                } else {
                    SetStatus(tr("%1 mod(s) found.").arg(mods.size()));
                    mod_list->setCurrentRow(0);
                }
            } else if (auto* err = std::get_if<Error>(&result)) {
                SetStatus(tr("Failed to load mods: %1").arg(err->message));
            }
            loop.quit();
        });
        loop.exec();
    }

    void OnModSelected(int row) {
        if (row < 0 || row >= mods.size()) {
            selected_mod = {};
            UpdateDetails();
            return;
        }
        selected_mod = mods[row];
        BuildOffers();
        UpdateDetails();
    }

    void BuildOffers() {
        offers.clear();
        version_combo->clear();
        if (!selected_mod) return;
        const QString title_id = SelectedTitleId();
        const GameIdentity identity = context.game_identity ? context.game_identity(title_id) : GameIdentity{};

        if (selected_mod->source == Source::GitHub && selected_mod->github) {
            for (const auto& build : selected_mod->github->builds) {
                if (!build.download) continue;
                Offer offer;
                offer.file = build;
                offer.version = QStringLiteral("github-%1").arg(build.id.left(16));
                offer.compatibility = MatchGitHubBuild(identity, build);
                offer.supported = true;
                offer.label = build.main ? tr("main (%1)").arg(build.id.left(8))
                                         : tr("build %1").arg(build.id.left(16));
                if (offer.compatibility == Compatibility::Mismatch) {
                    offer.tooltip = tr("Build does not match installed game.");
                } else if (offer.compatibility == Compatibility::Unknown) {
                    offer.tooltip = tr("Installed game build could not be verified.");
                }
                offers.push_back(offer);
            }
        } else if (selected_mod->external) {
            for (const auto& file : selected_mod->external->files) {
                Offer offer;
                offer.file = file;
                offer.version = ExternalVersion(file.id, file.sha256);
                // External files don't carry per-version game/build constraints except build_ids.
                if (!file.build_ids.isEmpty() && KnownBuild(identity.build_id)) {
                    const bool match = std::any_of(file.build_ids.begin(), file.build_ids.end(),
                                                   [&](const QString& id) {
                                                       return identity.build_id.compare(id, Qt::CaseInsensitive) == 0;
                                                   });
                    offer.compatibility = match ? Compatibility::Match : Compatibility::Mismatch;
                } else {
                    offer.compatibility = Compatibility::Unknown;
                }
                offer.supported = !file.ambiguous_layout;
                offer.label = file.name.isEmpty() ? tr("File %1").arg(file.id) : file.name;
                if (file.ambiguous_layout) {
                    offer.tooltip = tr("This archive layout is ambiguous and cannot be auto-installed safely.");
                } else if (offer.compatibility == Compatibility::Mismatch) {
                    offer.tooltip = tr("File build ID does not match installed game.");
                }
                offers.push_back(offer);
            }
        } else {
            for (const auto& version : selected_mod->versions) {
                Offer offer;
                offer.file = version;
                offer.version = version.id;
                offer.compatibility = MatchVersion(title_id, identity, version);
                offer.supported = true;
                offer.label = version.game_version.isEmpty()
                                  ? version.id
                                  : QStringLiteral("%1 (game %2)").arg(version.id, version.game_version);
                if (offer.compatibility == Compatibility::Mismatch) {
                    offer.tooltip = tr("Version does not match installed game / build / Loquat version.");
                } else if (offer.compatibility == Compatibility::Unknown) {
                    offer.tooltip = tr("Installed game/build could not be fully verified.");
                }
                offers.push_back(offer);
            }
        }

        // Prefer compatible+supported.
        int best = -1;
        for (int i = 0; i < static_cast<int>(offers.size()); ++i) {
            if (offers[i].supported && offers[i].compatibility == Compatibility::Match) { best = i; break; }
        }
        if (best < 0) {
            for (int i = 0; i < static_cast<int>(offers.size()); ++i) {
                if (offers[i].supported && offers[i].compatibility != Compatibility::Mismatch) { best = i; break; }
            }
        }
        if (best < 0 && !offers.empty()) best = 0;

        for (int i = 0; i < static_cast<int>(offers.size()); ++i) {
            const auto& o = offers[i];
            QString label = o.label;
            if (!o.supported) label += tr(" [unsupported]");
            else if (o.compatibility == Compatibility::Match) label += tr(" [compatible]");
            else if (o.compatibility == Compatibility::Mismatch) label += tr(" [mismatch]");
            version_combo->addItem(label, i);
            if (!o.tooltip.isEmpty()) version_combo->setItemData(i, o.tooltip, Qt::ToolTipRole);
        }
        if (best >= 0) version_combo->setCurrentIndex(best);
    }

    std::optional<InstalledMod> CurrentInstalled() const {
        if (!selected_mod) return std::nullopt;
        const QString title_id = SelectedTitleId();
        const auto installed_mods = ReadInstalledMods(context.mods_root, title_id);
        for (const auto& m : installed_mods) {
            if (m.id == selected_mod->id) return m;
        }
        return std::nullopt;
    }

    void UpdateDetails() {
        if (!selected_mod) {
            title_label->setText(tr("Select a mod"));
            meta_label->clear();
            description->clear();
            compat_label->clear();
            install_button->setEnabled(false);
            enable_button->setEnabled(false);
            uninstall_button->setEnabled(false);
            enable_button->setText(tr("Enable"));
            return;
        }
        const auto& mod = *selected_mod;
        title_label->setText(mod.name);
        QStringList meta;
        if (!mod.author.isEmpty()) meta << tr("Author: %1").arg(mod.author);
        meta << tr("Source: %1").arg(DisplaySource(mod.source));
        if (!mod.title_ids.isEmpty()) meta << tr("Title IDs: %1").arg(mod.title_ids.join(QStringLiteral(", ")));
        if (mod.updated_at.isValid()) meta << tr("Updated: %1").arg(mod.updated_at.toString(Qt::ISODate));
        const auto installed = CurrentInstalled();
        if (installed) {
            meta << tr("Installed version: %1").arg(installed->version);
        } else {
            meta << tr("Not installed");
        }
        meta_label->setText(meta.join(QStringLiteral("  •  ")));
        QString body = mod.summary;
        if (!mod.description.isEmpty() && mod.description != mod.summary) {
            body += QStringLiteral("\n\n") + mod.description;
        }
        if (mod.external && !mod.external->credits.isEmpty()) {
            QStringList credits;
            for (const auto& c : mod.external->credits) {
                if (c.name.isEmpty()) continue;
                credits << (c.role.isEmpty() ? c.name : QStringLiteral("%1 (%2)").arg(c.name, c.role));
            }
            if (!credits.isEmpty()) body += QStringLiteral("\n\nCredits: ") + credits.join(QStringLiteral(", "));
        }
        description->setPlainText(body);
        UpdateActionState();
    }

    void UpdateActionState() {
        if (!selected_mod) return;
        const int idx = version_combo->currentData().toInt();
        const bool has_offer = idx >= 0 && idx < static_cast<int>(offers.size());
        const auto installed = CurrentInstalled();
        const bool is_installed = installed.has_value();

        install_button->setEnabled(has_offer && offers[idx].supported);
        uninstall_button->setEnabled(is_installed);

        bool enabled = true;
        if (is_installed && context.is_enabled) {
            enabled = context.is_enabled(SelectedTitleId(), selected_mod->id);
        }
        enable_button->setEnabled(is_installed);
        enable_button->setText(enabled ? tr("Disable") : tr("Enable"));

        if (has_offer) {
            const auto& o = offers[idx];
            if (!o.supported) {
                compat_label->setText(tr("Selected file is not auto-installable: %1").arg(o.tooltip));
            } else if (o.compatibility == Compatibility::Match) {
                compat_label->setText(tr("Compatible with the selected/installed game."));
            } else if (o.compatibility == Compatibility::Mismatch) {
                compat_label->setText(tr("Warning: %1").arg(o.tooltip.isEmpty() ? tr("may not match this game/build.") : o.tooltip));
            } else {
                compat_label->setText(tr("Compatibility could not be fully verified. Install only if this matches your game."));
            }
        } else {
            compat_label->setText(tr("No installable file available."));
        }
    }

    void InstallSelected() {
        if (!selected_mod) return;
        const int idx = version_combo->currentData().toInt();
        if (idx < 0 || idx >= static_cast<int>(offers.size())) return;
        const Offer offer = offers[idx];
        if (!offer.supported) return;
        const QString title_id = SelectedTitleId();
        if (title_id.isEmpty()) return;

        install_button->setEnabled(false);
        progress_label->setText(tr("Downloading..."));
        QCoreApplication::processEvents();

        Client client(context.base_url, this);
        QEventLoop loop;
        QString download_error;

        auto handle_download = [&](std::variant<DownloadedFile, Error> result) {
            if (auto* err = std::get_if<Error>(&result)) {
                download_error = err->message;
                loop.quit();
                return;
            }
            auto* download = std::get_if<DownloadedFile>(&result);
            if (!download || !download->file || !download->file->isOpen()) {
                download_error = tr("Downloaded file is missing.");
                loop.quit();
                return;
            }
            const QString path = download->file->fileName();
            download->file->flush();
            download->file->close();

            InstallResult result_install;
            if (std::holds_alternative<Version>(offer.file)) {
                const auto& v = std::get<Version>(offer.file);
                InstallDetails details;
                details.author = selected_mod->author;
                details.source = selected_mod->source;
                details.verified = (selected_mod->source == Source::Submission);
                result_install = InstallMod(context.mods_root, title_id, selected_mod->id, selected_mod->name,
                                            offer.version, path, v.sha256, false, details);
            } else if (std::holds_alternative<ExternalFile>(offer.file)) {
                const auto& f = std::get<ExternalFile>(offer.file);
                InstallDetails details;
                details.author = selected_mod->author;
                details.source = selected_mod->source;
                details.file_date = f.uploaded_at;
                details.verified = false;
                result_install = InstallMod(context.mods_root, title_id, selected_mod->id, selected_mod->name,
                                            offer.version, path, f.sha256, true, details);
            } else if (std::holds_alternative<GitHubBuild>(offer.file)) {
                const auto& b = std::get<GitHubBuild>(offer.file);
                if (!b.download) {
                    download_error = tr("No downloadable GitHub build.");
                    loop.quit();
                    return;
                }
                InstallDetails details;
                details.author = selected_mod->author;
                details.source = Source::GitHub;
                details.verified = false;
                const QString err = InstallGitHubPatch(context.mods_root, title_id, selected_mod->id,
                                                       selected_mod->name, offer.version, path,
                                                       b.download->sha256, b.download->patch, details);
                result_install.error = err;
            }
            download->file->remove();
            if (!result_install.error.isEmpty()) {
                download_error = result_install.error;
            } else {
                if (context.set_enabled) {
                    context.set_enabled(title_id, selected_mod->id, true);
                }
            }
            loop.quit();
        };

        const auto progress = [&](qint64 received, qint64 total) {
            if (total > 0) {
                progress_label->setText(tr("Downloading... %1 / %2 KB")
                                            .arg(received / 1024)
                                            .arg(total / 1024));
            } else {
                progress_label->setText(tr("Downloading... %1 KB").arg(received / 1024));
            }
            QCoreApplication::processEvents();
        };

        if (std::holds_alternative<Version>(offer.file)) {
            client.Download(std::get<Version>(offer.file), handle_download, progress);
        } else if (std::holds_alternative<ExternalFile>(offer.file)) {
            client.Download(std::get<ExternalFile>(offer.file), handle_download, progress);
        } else {
            const auto& b = std::get<GitHubBuild>(offer.file);
            if (b.download) {
                client.Download(*b.download, handle_download, progress);
            } else {
                download_error = tr("No downloadable GitHub build.");
                loop.quit();
            }
        }

        loop.exec();

        if (!download_error.isEmpty()) {
            QMessageBox::warning(this, tr("Mod Store"), tr("Install failed: %1").arg(download_error));
            progress_label->setText(tr("Install failed."));
        } else {
            progress_label->setText(tr("Installed."));
        }
        UpdateDetails();
    }

    void ToggleEnabled() {
        if (!selected_mod || !context.set_enabled) return;
        const QString title_id = SelectedTitleId();
        const auto installed = CurrentInstalled();
        if (!installed) return;
        const bool enabled = context.is_enabled ? context.is_enabled(title_id, selected_mod->id) : true;
        if (!context.set_enabled(title_id, selected_mod->id, !enabled)) {
            QMessageBox::warning(this, tr("Mod Store"), tr("Could not change mod state."));
        }
        UpdateDetails();
    }

    void UninstallSelected() {
        if (!selected_mod) return;
        const QString title_id = SelectedTitleId();
        const auto answer = QMessageBox::question(this, tr("Mod Store"),
                                                  tr("Uninstall '%1'?").arg(selected_mod->name));
        if (answer != QMessageBox::Yes) return;
        const QString err = UninstallMod(context.mods_root, title_id, selected_mod->id);
        if (!err.isEmpty()) {
            QMessageBox::warning(this, tr("Mod Store"), tr("Uninstall failed: %1").arg(err));
        } else {
            progress_label->setText(tr("Uninstalled."));
        }
        UpdateDetails();
    }

    DialogContext context;
    QList<Game> games;
    QList<Mod> mods;
    std::optional<Mod> selected_mod;
    QList<Offer> offers;

    QLineEdit* game_search{};
    QComboBox* game_combo{};
    QLineEdit* mod_search{};
    QComboBox* type_combo{};
    QComboBox* sort_combo{};
    QListWidget* mod_list{};
    QLabel* status_label{};
    QLabel* title_label{};
    QLabel* meta_label{};
    QPlainTextEdit* description{};
    QComboBox* version_combo{};
    QLabel* compat_label{};
    QPushButton* install_button{};
    QPushButton* enable_button{};
    QPushButton* uninstall_button{};
    QLabel* progress_label{};
};

} // namespace

bool ShowDialog(QWidget* parent, DialogContext context) {
    Dialog dialog(parent, std::move(context));
    dialog.exec();
    return true;
}

} // namespace ModStore
