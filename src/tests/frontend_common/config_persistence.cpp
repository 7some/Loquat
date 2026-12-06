// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/fsa/fs_i_file.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/acc/profile_manager.h"
#include "frontend_common/config.h"
#include "frontend_common/play_time_manager.h"

namespace {

enum class ConfigFailure { None, BufferedWrite, FileSync };
ConfigFailure config_failure{};
std::string last_config_flush_target;

class TestConfig final : public Config {
public:
    explicit TestConfig(const std::filesystem::path& path) {
        config_loc = path.string();
        SetUpIni();
    }

    void SetValue(const char* value) {
        REQUIRE(config->SetValue("Test", "Value", value) >= 0);
        WriteToIni();
    }

private:
    void ReloadAllValues() override {}
    void SaveAllValues() override {}
    void ReadHidbusValues() override {}
    void ReadDebugControlValues() override {}
    void ReadPathValues() override {}
    void ReadShortcutValues() override {}
    void ReadUIValues() override {}
    void ReadUIGamelistValues() override {}
    void ReadUILayoutValues() override {}
    void ReadMultiplayerValues() override {}
    void SaveHidbusValues() override {}
    void SaveDebugControlValues() override {}
    void SavePathValues() override {}
    void SaveShortcutValues() override {}
    void SaveUIValues() override {}
    void SaveUIGamelistValues() override {}
    void SaveUILayoutValues() override {}
    void SaveMultiplayerValues() override {}
    std::vector<Settings::BasicSetting*>& FindRelevantList(Settings::Category) override {
        return settings;
    }

    std::vector<Settings::BasicSetting*> settings;
};

}

extern "C" int __real_fflush(FILE* stream);
extern "C" int __real_fsync(int fd);
extern "C" int __wrap_fflush(FILE* stream);
extern "C" int __wrap_fsync(int fd);

namespace {

bool IsConfigTestFile(int fd) {
    std::error_code error;
    const auto target =
        std::filesystem::read_symlink("/proc/self/fd/" + std::to_string(fd), error);
    if (!error && target.string().find("orchid-config-") != std::string::npos) {
        last_config_flush_target = target.string();
        return true;
    }
    return false;
}

}

extern "C" int __wrap_fflush(FILE* stream) {
    if (stream != nullptr) {
        const bool is_test = IsConfigTestFile(fileno(stream));
        if (config_failure == ConfigFailure::BufferedWrite && is_test) {
            errno = EIO;
            return EOF;
        }
    }
    return __real_fflush(stream);
}

extern "C" int __wrap_fsync(int fd) {
    if (config_failure == ConfigFailure::FileSync && IsConfigTestFile(fd)) {
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

TEST_CASE("Config preserves the old INI if writing or syncing the replacement fails",
          "[config_persistence]") {
    const auto root = std::filesystem::temp_directory_path() /
                      ("orchid-config-persistence-" + std::to_string(
                          std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directory(root));
    SCOPE_EXIT {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    };
    const auto path = root / "persistence.ini";
    TestConfig config{path};
    const auto stored = [&] {
        std::ifstream input(path, std::ios::binary);
        return std::string{std::istreambuf_iterator<char>{input}, {}};
    };
    config.SetValue("before");
    const auto previous = stored();
    REQUIRE(previous.find("before") != std::string::npos);

    for (const auto failure : {ConfigFailure::BufferedWrite, ConfigFailure::FileSync}) {
        config_failure = failure;
        config.SetValue("after");
        config_failure = ConfigFailure::None;
        CHECK(stored() == previous);
        CHECK(std::distance(std::filesystem::directory_iterator(root),
                            std::filesystem::directory_iterator{}) == 1);
    }
    config.SetValue("after");
    CHECK(stored().find("after") != std::string::npos);

    REQUIRE(std::filesystem::remove(path));
    config.SetValue("recreated");
    CHECK(stored().find("recreated") != std::string::npos);
    const auto reference = root / "reference.ini";
    { std::ofstream reference_file{reference}; }
    CHECK(std::filesystem::status(path).permissions() ==
          std::filesystem::status(reference).permissions());
}

TEST_CASE("Config leaves a read-only INI as it is", "[config_persistence]") {
    const auto root = std::filesystem::temp_directory_path() /
                      ("orchid-config-read-only-" + std::to_string(
                          std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directory(root));
    const auto path = root / "read-only.ini";
    SCOPE_EXIT {
        std::error_code error;
        std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::add, error);
        std::filesystem::remove_all(root, error);
    };
    TestConfig config{path};
    const auto stored = [&] {
        std::ifstream input(path, std::ios::binary);
        return std::string{std::istreambuf_iterator<char>{input}, {}};
    };
    config.SetValue("kept");
    const auto previous = stored();
    std::filesystem::permissions(path,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::group_read |
                                     std::filesystem::perms::others_read);

    config.SetValue("changed");

    CHECK(stored() == previous);
    CHECK(std::distance(std::filesystem::directory_iterator(root),
                        std::filesystem::directory_iterator{}) == 1);
}

TEST_CASE("Config skips leftover temporary files and writes through symlinks",
          "[config_persistence]") {
    const auto root = std::filesystem::temp_directory_path() /
                      ("orchid-config-collision-" + std::to_string(
                          std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directory(root));
    SCOPE_EXIT {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    };
    const auto target = root / "target.ini";
    const auto link = root / "qt-config.ini";
    {
        std::ofstream seed(target, std::ios::binary);
        seed << "[Test]\nValue=before\n";
    }
    std::filesystem::create_symlink("target.ini", link);
    TestConfig config{link};
    last_config_flush_target.clear();
    config.SetValue("probe");
    const auto dot = last_config_flush_target.rfind('.');
    REQUIRE(dot != std::string::npos);
    const u32 last_serial = static_cast<u32>(std::stoul(last_config_flush_target.substr(dot + 1)));

    const auto pid = getpid();
    const auto blocker_path = [&](u32 serial) {
        return target.string() + ".tmp." + std::to_string(pid) + "." + std::to_string(serial);
    };
    for (u32 i = 1; i <= 15; ++i) {
        std::ofstream blocker(blocker_path(last_serial + i));
        blocker << "leftover";
    }

    config.SetValue("after");

    CHECK(std::filesystem::is_symlink(link));
    auto read_target = [&] {
        std::ifstream input(target, std::ios::binary);
        return std::string{std::istreambuf_iterator<char>{input}, {}};
    };
    CHECK(read_target().find("after") != std::string::npos);
    CHECK(std::filesystem::exists(blocker_path(last_serial + 1)));

    const u32 next_serial = last_serial + 17;
    for (u32 i = 0; i < 16; ++i) {
        std::ofstream blocker(blocker_path(next_serial + i));
        blocker << "exhaust";
    }
    config.SetValue("overflow");
    CHECK(read_target().find("after") != std::string::npos);
    CHECK(read_target().find("overflow") == std::string::npos);
}

TEST_CASE("PlayTimeManager keeps previous playtime.bin if flushing or syncing fails",
          "[config_persistence][play_time]") {
    const auto original = Common::FS::GetEdenPath(Common::FS::EdenPath::PlayTimeDir);
    std::error_code make_error;
    std::filesystem::create_directories(original, make_error);
    REQUIRE(std::filesystem::is_directory(original));
    const auto root = std::filesystem::temp_directory_path() /
                      ("orchid-config-playtime-" + std::to_string(
                          std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directory(root));
    Common::FS::SetEdenPath(Common::FS::EdenPath::PlayTimeDir, root);
    SCOPE_EXIT {
        config_failure = ConfigFailure::None;
        Common::FS::SetEdenPath(Common::FS::EdenPath::PlayTimeDir, original);
        std::error_code error;
        std::filesystem::remove_all(root, error);
    };

    constexpr u64 program_id = 0x0400486024DEC002;
    PlayTime::PlayTimeManager manager;
    manager.SetPlayTime(program_id, 600);

    for (const auto failure : {ConfigFailure::BufferedWrite, ConfigFailure::FileSync}) {
        config_failure = failure;
        manager.SetPlayTime(program_id, 999);
        config_failure = ConfigFailure::None;
        const PlayTime::PlayTimeManager reader;
        CHECK(reader.GetPlayTime(program_id) == 600);
        CHECK_FALSE(std::filesystem::exists(root / "playtime.bin.tmp"));
    }

    manager.SetPlayTime(program_id, 1200);
    const PlayTime::PlayTimeManager reader;
    CHECK(reader.GetPlayTime(program_id) == 1200);
    CHECK_FALSE(std::filesystem::exists(root / "playtime.bin.tmp"));
}

TEST_CASE("ProfileManager preserves old profiles.dat if flushing or syncing temp file fails",
          "[config_persistence][profile_save]") {
    const auto previous_nand = Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir);
    const auto previous_user = Settings::values.current_user.GetValue();
    const auto root = std::filesystem::temp_directory_path() /
                      ("orchid-config-profile-save-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directory(root));
    Common::FS::SetEdenPath(Common::FS::EdenPath::NANDDir, root);
    Settings::values.current_user = 0;
    SCOPE_EXIT {
        config_failure = ConfigFailure::None;
        Common::FS::SetEdenPath(Common::FS::EdenPath::NANDDir, previous_nand);
        Settings::values.current_user = previous_user;
        std::error_code error;
        std::filesystem::remove_all(root, error);
    };

    Service::Account::ProfileManager manager;
    REQUIRE(manager.CreateNewUser(Common::UUID::MakeRandom(), "Second").IsSuccess());
    manager.WriteUserSaveFile();
    const auto save_path = root / "system/save/8000000000000010/su/avators/profiles.dat";
    const auto temp_path = std::filesystem::path{save_path.string() + ".tmp"};
    const auto stored = [&] {
        std::ifstream input{save_path, std::ios::binary};
        return std::string{std::istreambuf_iterator<char>{input}, {}};
    };
    const auto previous = stored();
    REQUIRE(previous.size() == 0x650);

    REQUIRE(manager.CreateNewUser(Common::UUID::MakeRandom(), "Third").IsSuccess());
    for (const auto failure : {ConfigFailure::BufferedWrite, ConfigFailure::FileSync}) {
        config_failure = failure;
        manager.WriteUserSaveFile();
        config_failure = ConfigFailure::None;
        CHECK(stored() == previous);
        CHECK_FALSE(std::filesystem::exists(temp_path));
    }

    manager.WriteUserSaveFile();
    CHECK(stored() != previous);
    CHECK_FALSE(std::filesystem::exists(temp_path));
    manager.ResetUserSaveFile();
    CHECK(manager.UserSaveFileRead());
    CHECK(manager.GetUserCount() == 3);
}

TEST_CASE("RealVfsFile reports flush failure on small writes instead of succeeding",
          "[config_persistence][filesystem_full_disk]") {
    const auto root = std::filesystem::temp_directory_path() /
                      ("orchid-config-vfs-flush-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directory(root));
    SCOPE_EXIT {
        config_failure = ConfigFailure::None;
        std::error_code error;
        std::filesystem::remove_all(root, error);
    };

    FileSys::RealVfsFilesystem vfs;
    const auto dir = vfs.OpenDirectory(root.string(), FileSys::OpenMode::ReadWrite);
    REQUIRE(dir != nullptr);
    const auto backend = dir->CreateFile("save.bin");
    REQUIRE(backend != nullptr);
    FileSys::Fsa::IFile file{backend};
    const std::vector<u8> payload(64, 0x3c);

    config_failure = ConfigFailure::BufferedWrite;
    CHECK(file.Write(0, payload.data(), payload.size(), FileSys::WriteOption::None) ==
          FileSys::ResultNotEnoughFreeSpace);
    config_failure = ConfigFailure::None;

    CHECK(file.Write(0, payload.data(), payload.size(), FileSys::WriteOption::None) ==
          ResultSuccess);
    CHECK(backend->GetSize() == payload.size());
}
