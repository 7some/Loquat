// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include <QString>
#include <QStringList>
#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "qt_common/util/mod.h"
#include "tests/qt_common/frontend_stub.h"

#ifndef _WIN32
TEST_CASE("GetModFolders reports filesystem errors via Critical dialog instead of throwing",
          "[qt_common][mod_install]") {
    namespace fs = std::filesystem;
    QtCommonTestStub::ScopedFrontendStub stub;

    const auto root =
        fs::temp_directory_path() /
        ("orchid-mod-install-err-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto mod_dir = root / "my_mod";
    REQUIRE(fs::create_directories(mod_dir / "romfs"));
    {
        std::ofstream patch{mod_dir / "romfs" / "patch.bin", std::ios::binary};
        patch << "mod";
    }
    SCOPE_EXIT {
        std::error_code ec;
        fs::permissions(root, fs::perms::owner_all, fs::perm_options::add, ec);
        fs::remove_all(root, ec);
    };

    fs::permissions(root, fs::perms::owner_read | fs::perms::owner_exec);
    stub.SetNextTextInput(QStringLiteral("renamed_mod"));

    QStringList result{QStringLiteral("sentinel")};
    REQUIRE_NOTHROW(result = QtCommon::Mod::GetModFolders(
                        QString::fromStdString(mod_dir.string()), QString()));
    CHECK(result.isEmpty());
    REQUIRE(stub.Messages().size() == 1);
    CHECK(stub.Messages().front().icon == QtCommon::Frontend::Icon::Critical);
    CHECK(stub.Messages().front().title == QStringLiteral("Mod Install Failed"));
    CHECK(stub.Messages().front().text.contains(QStringLiteral("Could not read the mod folder.")));
}

TEST_CASE("ExtractMod reports filesystem errors via Critical dialog instead of throwing",
          "[qt_common][mod_install]") {
    QtCommonTestStub::ScopedFrontendStub stub;
    const char* raw_prev = std::getenv("TMPDIR");
    const std::optional<std::string> prev =
        raw_prev != nullptr ? std::optional<std::string>{raw_prev} : std::nullopt;
    const auto missing_tmp =
        std::filesystem::temp_directory_path() /
        ("orchid-mod-extract-missing-tmp-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE_FALSE(std::filesystem::exists(missing_tmp));
    REQUIRE(setenv("TMPDIR", missing_tmp.c_str(), 1) == 0);
    SCOPE_EXIT {
        if (prev.has_value()) {
            setenv("TMPDIR", prev->c_str(), 1);
        } else {
            unsetenv("TMPDIR");
        }
    };

    QString result = QStringLiteral("sentinel");
    REQUIRE_NOTHROW(result = QtCommon::Mod::ExtractMod(QStringLiteral("unused.zip")));
    CHECK(result.isEmpty());
    REQUIRE(stub.Messages().size() == 1);
    CHECK(stub.Messages().front().icon == QtCommon::Frontend::Icon::Critical);
    CHECK(stub.Messages().front().title == QStringLiteral("Mod Extract Failed"));
    CHECK(stub.Messages().front().text.contains(QStringLiteral("Could not unpack the mod archive.")));
}
#endif

TEST_CASE("GetModFolders never deletes an existing folder when naming a mod",
          "[qt_common][mod_install]") {
    namespace fs = std::filesystem;
    QtCommonTestStub::ScopedFrontendStub stub;

    const auto root =
        fs::temp_directory_path() /
        ("orchid-mod-rename-guard-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto mods_parent = root / "mods";
    const auto mod_dir = mods_parent / "my_mod";
    const auto user_folder = mods_parent / "user_folder";
    const auto outside_folder = root / "outside_folder";
    REQUIRE(fs::create_directories(mod_dir / "romfs"));
    REQUIRE(fs::create_directories(user_folder));
    REQUIRE(fs::create_directories(outside_folder));
    {
        std::ofstream patch{mod_dir / "romfs" / "patch.bin", std::ios::binary};
        patch << "mod";
        std::ofstream user_file{user_folder / "keep.txt", std::ios::binary};
        user_file << "user-data";
        std::ofstream outside_file{outside_folder / "keep.txt", std::ios::binary};
        outside_file << "outside-data";
    }
    SCOPE_EXIT {
        std::error_code ec;
        fs::remove_all(root, ec);
    };

    stub.SetNextTextInput(QStringLiteral("user_folder"));
    const auto collided =
        QtCommon::Mod::GetModFolders(QString::fromStdString(mod_dir.string()), QString());
    CHECK(collided.isEmpty());
    CHECK(fs::exists(user_folder / "keep.txt"));
    CHECK(fs::exists(mod_dir / "romfs" / "patch.bin"));
    REQUIRE(stub.Messages().size() == 1);
    CHECK(stub.Messages().front().icon == QtCommon::Frontend::Icon::Critical);
    CHECK(stub.Messages().front().title == QStringLiteral("Mod Install Failed"));
    CHECK(stub.Messages().front().text.contains(QStringLiteral("user_folder")));

    for (const char* unsafe_name : {"../outside_folder", "nested/name", "nested\\name", "..", "."}) {
        stub.ClearMessages();
        stub.SetNextTextInput(QString::fromUtf8(unsafe_name));
        const auto rejected =
            QtCommon::Mod::GetModFolders(QString::fromStdString(mod_dir.string()), QString());
        CHECK(rejected.isEmpty());
        CHECK(fs::exists(outside_folder / "keep.txt"));
        CHECK(fs::exists(mod_dir / "romfs" / "patch.bin"));
        REQUIRE(stub.Messages().size() == 1);
        CHECK(stub.Messages().front().icon == QtCommon::Frontend::Icon::Critical);
    }

    const auto plain_dir = root / "plain_mod";
    REQUIRE(fs::create_directories(plain_dir));
    {
        std::ofstream raw{plain_dir / "file.bin", std::ios::binary};
        raw << "raw";
    }
    stub.ClearMessages();
    stub.SetNextTextInput(QString::fromStdString(outside_folder.string()));
    stub.SetNextChoice(0);
    const auto rejected_manual =
        QtCommon::Mod::GetModFolders(QString::fromStdString(plain_dir.string()), QString());
    CHECK(rejected_manual.isEmpty());
    CHECK(fs::exists(outside_folder / "keep.txt"));
    REQUIRE(stub.Messages().size() == 1);
    CHECK(stub.Messages().front().icon == QtCommon::Frontend::Icon::Critical);

    stub.ClearMessages();
    stub.SetNextTextInput(QStringLiteral("renamed_mod"));
    const auto renamed =
        QtCommon::Mod::GetModFolders(QString::fromStdString(mod_dir.string()), QString());
    REQUIRE(renamed.size() == 1);
    CHECK(renamed.front() == QString::fromStdString((mods_parent / "renamed_mod").string()));
    CHECK(fs::exists(mods_parent / "renamed_mod" / "romfs" / "patch.bin"));
    CHECK(fs::exists(user_folder / "keep.txt"));
    CHECK(stub.Messages().empty());
}
