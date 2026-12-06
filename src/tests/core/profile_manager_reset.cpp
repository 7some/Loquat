// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/launch_params.h"
#include "tests/core/system_test_context.h"

namespace {

using Common::FS::EdenPath;
using Service::Account::ProfileManager;

TEST_CASE("A profile reset on an empty NAND makes and opens the default user", "[core][acc]") {
    ScopedSystemTestContext fixture;
    Settings::values.current_user = 0;
    ProfileManager manager;
    std::error_code error;
    std::filesystem::remove_all(Common::FS::GetEdenPath(EdenPath::NANDDir) / "system", error);

    manager.ResetUserSaveFile();
    CHECK(manager.GetUserCount() == 1);
    CHECK(manager.GetOpenUserCount() == 1);
}

TEST_CASE("A profile reset opens the current user", "[core][acc]") {
    ScopedSystemTestContext fixture;
    Settings::values.current_user = 0;
    ProfileManager manager;
    REQUIRE(manager.CreateNewUser(Common::UUID::MakeRandom(), "Second").IsSuccess());
    manager.WriteUserSaveFile();
    REQUIRE(manager.GetUserCount() == 2);

    Settings::values.current_user = 1;
    manager.ResetUserSaveFile();
    REQUIRE(manager.GetOpenUserCount() == 1);
    const auto second = manager.GetUser(1);
    REQUIRE(second.has_value());
    CHECK(manager.GetOpenUsers()[0] == *second);
}

TEST_CASE("LaunchParams treats -u as an index only when all digits and replaces earlier -u",
          "[core][acc]") {
    ScopedSystemTestContext fixture;
    Settings::values.current_user = 0;
    Core::System system;
    auto& manager = system.GetProfileManager();
    REQUIRE(manager.CreateNewUser(Common::UUID::MakeRandom(), "2Alice").IsSuccess());
    REQUIRE(manager.CreateNewUser(Common::UUID::MakeRandom(), "Bob").IsSuccess());

    {
        char arg0[] = "orchid";
        char flag[] = "-u";
        char name[] = "2Alice";
        std::array<char*, 4> argv{arg0, flag, name, nullptr};
        const auto params = Core::ParseLaunchParams(system, 3, argv.data(), nullptr);
        CHECK(params.selected_user == 1);
        CHECK(Settings::values.current_user.GetValue() == 0);
    }

    {
        char arg0[] = "orchid";
        char flag1[] = "-u";
        char name[] = "2Alice";
        char flag2[] = "-u";
        char missing[] = "2NoSuchUser";
        std::array<char*, 6> argv{arg0, flag1, name, flag2, missing, nullptr};
        const auto params = Core::ParseLaunchParams(system, 5, argv.data(), nullptr);
        CHECK_FALSE(params.selected_user.has_value());
        CHECK(Settings::values.current_user.GetValue() == 0);
        Core::ApplyLaunchParams(params);
        CHECK(Settings::values.current_user.GetValue() == 0);
    }

    {
        char arg0[] = "orchid";
        char flag1[] = "-u";
        char name[] = "2Alice";
        char flag2[] = "-u";
        char out_of_range[] = "4294967297";
        std::array<char*, 6> argv{arg0, flag1, name, flag2, out_of_range, nullptr};
        const auto params = Core::ParseLaunchParams(system, 5, argv.data(), nullptr);
        CHECK_FALSE(params.selected_user.has_value());
        CHECK(Settings::values.current_user.GetValue() == 0);
    }

    {
        char arg0[] = "orchid";
        char flag1[] = "-u";
        char name[] = "2Alice";
        char flag2[] = "-u";
        char index[] = "2";
        std::array<char*, 6> argv{arg0, flag1, name, flag2, index, nullptr};
        const auto params = Core::ParseLaunchParams(system, 5, argv.data(), nullptr);
        CHECK(params.selected_user == 2);
        CHECK(Settings::values.current_user.GetValue() == 0);
        Core::ApplyLaunchParams(params);
        CHECK(Settings::values.current_user.GetValue() == 2);
    }
}

TEST_CASE("Home Menu startup accepts the CLI flag and existing shortcut", "[home-menu]") {
    ScopedSystemTestContext fixture;
    Core::System system;
    char app[] = "orchid";
    char flag[] = "--home-menu";
    char shortcut[] = "-qlaunch";
    char fullscreen[] = "-f";
    std::array<char*, 2> plain{app, nullptr};
    CHECK_FALSE(Core::ParseLaunchParams(system, 1, plain.data(), nullptr).launch_qlaunch);

    std::array<char*, 3> cli{app, flag, nullptr};
    const auto direct = Core::ParseLaunchParams(system, 2, cli.data(), nullptr);
    CHECK(direct.launch_qlaunch);
    CHECK(direct.filepath.empty());

    std::array<char*, 4> old{app, fullscreen, shortcut, nullptr};
    const auto legacy = Core::ParseLaunchParams(system, 3, old.data(), nullptr);
    CHECK(legacy.launch_qlaunch);
    CHECK(legacy.fullscreen);
    CHECK(legacy.filepath.empty());

    char user_flag[] = "-u";
    char user[] = "0";
    std::array<char*, 4> subsequent{app, user_flag, user, nullptr};
    const auto next = Core::ParseLaunchParams(system, 3, subsequent.data(), nullptr);
    CHECK(next.selected_user == 0);
    CHECK_FALSE(next.launch_qlaunch);
}

std::filesystem::path ProfilesDatPath() {
    return Common::FS::GetEdenPath(EdenPath::NANDDir) /
           "system/save/8000000000000010/su/avators/profiles.dat";
}

std::string ReadBinaryFile(const std::filesystem::path& path) {
    std::ifstream input{path, std::ios::binary};
    return std::string{std::istreambuf_iterator<char>{input}, {}};
}

TEST_CASE("profiles.dat is replaced atomically and preserved when writing fails",
          "[core][acc][profile_save]") {
    ScopedSystemTestContext fixture;
    Settings::values.current_user = 0;
    ProfileManager manager;
    manager.ResetUserSaveFile();
    REQUIRE(manager.CreateNewUser(Common::UUID::MakeRandom(), "Second").IsSuccess());
    manager.WriteUserSaveFile();

    const auto path = ProfilesDatPath();
    const auto temp_path = std::filesystem::path{path.string() + ".tmp"};
    REQUIRE(std::filesystem::exists(path));
    CHECK_FALSE(std::filesystem::exists(temp_path));
    const auto saved_two_users = ReadBinaryFile(path);

    REQUIRE(std::filesystem::create_directories(temp_path / "blocker"));
    REQUIRE(manager.CreateNewUser(Common::UUID::MakeRandom(), "Third").IsSuccess());
    manager.WriteUserSaveFile();
    CHECK(std::filesystem::exists(path));
    CHECK(ReadBinaryFile(path) == saved_two_users);

    std::error_code ec;
    std::filesystem::remove_all(temp_path, ec);
    manager.WriteUserSaveFile();
    CHECK_FALSE(std::filesystem::exists(temp_path));

    manager.ResetUserSaveFile();
    CHECK(manager.UserSaveFileRead());
    CHECK(manager.GetUserCount() == 3);
}

TEST_CASE("Unreadable or empty profiles.dat is backed up as profiles.dat.unreadable",
          "[core][acc][profile_save]") {
    ScopedSystemTestContext fixture;
    Settings::values.current_user = 0;
    ProfileManager manager;
    const auto path = ProfilesDatPath();
    const auto unreadable = std::filesystem::path{path.string() + ".unreadable"};
    std::filesystem::create_directories(path.parent_path());

    {
        std::ofstream short_file{path, std::ios::binary | std::ios::trunc};
        short_file << "short";
    }
    manager.ResetUserSaveFile();
    CHECK_FALSE(manager.UserSaveFileRead());
    REQUIRE(manager.GetUserCount() == 1);
    const auto generated_uuid = manager.GetUser(0);
    REQUIRE(generated_uuid.has_value());
    REQUIRE(std::filesystem::exists(unreadable));
    CHECK(std::filesystem::file_size(unreadable) == 5);

    manager.ResetUserSaveFile();
    CHECK(manager.UserSaveFileRead());
    CHECK(manager.GetUserCount() == 1);
    CHECK(manager.GetUser(0) == generated_uuid);

    std::error_code ec;
    std::filesystem::remove(unreadable, ec);
    {
        const std::vector<char> empty_users(0x650, '\0');
        std::ofstream zero_file{path, std::ios::binary | std::ios::trunc};
        zero_file.write(empty_users.data(), static_cast<std::streamsize>(empty_users.size()));
    }
    manager.ResetUserSaveFile();
    REQUIRE(manager.GetUserCount() == 1);
    REQUIRE(std::filesystem::exists(unreadable));
    CHECK(std::filesystem::file_size(unreadable) == 0x650);
}

TEST_CASE("A profiles.dat that cannot be opened is never overwritten or treated as orphaned",
          "[core][acc][profile_save]") {
    ScopedSystemTestContext fixture;
    Settings::values.current_user = 0;
    ProfileManager manager;
    const auto path = ProfilesDatPath();
    const auto temp_path = std::filesystem::path{path.string() + ".tmp"};
    std::error_code error;
    std::filesystem::remove(path, error);

    REQUIRE(std::filesystem::create_directories(path / "held"));
    const auto saves = Common::FS::GetEdenPath(EdenPath::NANDDir) /
                       "user/save/0000000000000000/11111111111111111111111111111111";
    REQUIRE(std::filesystem::create_directories(saves / "01007EF00011E000"));
    {
        std::ofstream game_save{saves / "01007EF00011E000/game_data.sav", std::ios::binary};
        game_save << "save";
    }

    manager.ResetUserSaveFile();
    CHECK(manager.GetOpenUserCount() == 1);
    REQUIRE(manager.CreateNewUser(Common::UUID::MakeRandom(), "Second").IsSuccess());
    manager.WriteUserSaveFile();
    CHECK(std::filesystem::exists(path / "held"));
    CHECK_FALSE(std::filesystem::exists(temp_path));
    CHECK(manager.FindOrphanedProfiles().empty());
    CHECK(std::filesystem::exists(saves / "01007EF00011E000/game_data.sav"));

#ifndef _WIN32
    std::filesystem::remove_all(path, error);
    {
        std::ofstream real_file{path, std::ios::binary | std::ios::trunc};
        real_file << "original-profile-bytes";
    }
    std::filesystem::permissions(path, std::filesystem::perms::none);
    SCOPE_EXIT {
        std::error_code restore_ec;
        std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::add, restore_ec);
    };

    manager.ResetUserSaveFile();
    CHECK(manager.GetOpenUserCount() == 1);
    REQUIRE(manager.CreateNewUser(Common::UUID::MakeRandom(), "Third").IsSuccess());
    manager.WriteUserSaveFile();
    CHECK(manager.FindOrphanedProfiles().empty());

    std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::add);
    CHECK(ReadBinaryFile(path) == "original-profile-bytes");
#endif
}

}
