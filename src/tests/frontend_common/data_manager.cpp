// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "frontend_common/data_manager.h"

TEST_CASE("DataDirSize skips vanished files and missing directories without throwing",
          "[frontend_common][data_manager]") {
    namespace fs = std::filesystem;
    using FrontendCommon::DataManager::DataDir;
    using FrontendCommon::DataManager::DataDirSize;

    const auto previous_shader_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir);
    const auto root =
        fs::temp_directory_path() /
        ("orchid-data-manager-size-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(fs::create_directories(root));
    SCOPE_EXIT {
        Common::FS::SetEdenPath(Common::FS::EdenPath::ShaderDir, previous_shader_dir);
        std::error_code ec;
        fs::permissions(root / "locked", fs::perms::owner_all, fs::perm_options::add, ec);
        fs::remove_all(root, ec);
    };

    const auto missing = root / "missing";
    REQUIRE(fs::create_directories(missing));
    Common::FS::SetEdenPath(Common::FS::EdenPath::ShaderDir, missing);
    REQUIRE(Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir) == missing);
    REQUIRE(fs::remove(missing));
    CHECK(DataDirSize(DataDir::Shaders) == 0);

    const auto live = root / "live";
    REQUIRE(fs::create_directories(live / "nested"));
    {
        std::ofstream first{live / "a.bin", std::ios::binary};
        first << "12345";
    }
    fs::create_symlink(live / "vanished-target.bin", live / "b_vanished.bin");
    {
        std::ofstream second{live / "nested" / "c.bin", std::ios::binary};
        second << "abcdefghijkl";
    }

    Common::FS::SetEdenPath(Common::FS::EdenPath::ShaderDir, live);
    REQUIRE(Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir) == live);
    u64 measured = 0;
    REQUIRE_NOTHROW(measured = DataDirSize(DataDir::Shaders));
    CHECK(measured == 17);

    const auto locked = root / "locked";
    REQUIRE(fs::create_directories(locked));
    Common::FS::SetEdenPath(Common::FS::EdenPath::ShaderDir, locked);
    REQUIRE(Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir) == locked);
    fs::permissions(locked, fs::perms::none);
    u64 locked_size = 1;
    REQUIRE_NOTHROW(locked_size = DataDirSize(DataDir::Shaders));
    CHECK(locked_size == 0);
}

TEST_CASE("GetDataDirString tolerates failed directory creation without throwing",
          "[frontend_common][data_manager]") {
    namespace fs = std::filesystem;
    using FrontendCommon::DataManager::DataDir;
    using FrontendCommon::DataManager::GetDataDirString;

    const auto previous_nand = Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir);
    const auto root =
        fs::temp_directory_path() /
        ("orchid-data-manager-dir-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(fs::create_directories(root));
    SCOPE_EXIT {
        Common::FS::SetEdenPath(Common::FS::EdenPath::NANDDir, previous_nand);
        std::error_code ec;
        fs::remove_all(root, ec);
    };

    {
        std::ofstream blocker{root / "user", std::ios::binary};
        blocker << "block";
    }
    Common::FS::SetEdenPath(Common::FS::EdenPath::NANDDir, root);
    REQUIRE(Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) == root);

    std::string returned;
    REQUIRE_NOTHROW(returned = GetDataDirString(DataDir::UserNand));
    CHECK(returned == (root / "user" / "Contents" / "registered").string());
}
