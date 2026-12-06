// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "frontend_common/config.h"
#include "yuzu/configuration/input_profiles.h"

namespace {

class InputProfileConfig final : public Config {
public:
    explicit InputProfileConfig(const std::string& name) : Config(ConfigType::InputProfile) {
        Initialize(name);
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

std::string ReadSourceText(const std::filesystem::path& path) {
    std::ifstream input{path};
    REQUIRE(input.is_open());
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

}

TEST_CASE("Input profiles with non-ASCII UTF-8 names round-trip on disk",
          "[yuzu][input_profile_utf8]") {
    const auto previous_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
    const auto root =
        std::filesystem::temp_directory_path() /
        ("orchid-input-profile-utf8-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directories(root));
    Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, root);
    SCOPE_EXIT {
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, previous_config);
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    };

    const std::string name = "Handger\xC3\xA4t";
    const auto file_name = Common::FS::ToU8String(name + ".ini");
    {
        InputProfileConfig input{name};
        CHECK(input.GetConfigFilePath() ==
              Common::FS::PathToUTF8String(root / "input" / file_name));
    }
    REQUIRE(std::filesystem::exists(root / "input" / file_name));

    std::vector<std::string> listed;
    for (const auto& entry : std::filesystem::directory_iterator{root / "input"}) {
        auto filename = entry.path().filename();
        listed.push_back(Common::FS::PathToUTF8String(filename.replace_extension()));
    }
    REQUIRE(listed.size() == 1);
    CHECK(listed.front() == name);

    {
        InputProfileConfig again{listed.front()};
    }
    CHECK(std::distance(std::filesystem::directory_iterator{root / "input"},
                        std::filesystem::directory_iterator{}) == 1);

    InputProfiles profiles;
    const auto names = profiles.GetInputProfileNames();
    REQUIRE(names.size() == 1);
    CHECK(names.front() == name);
    CHECK(profiles.DeleteProfile(name));
    CHECK_FALSE(std::filesystem::exists(root / "input" / file_name));
}

TEST_CASE("Input profile path builders convert UTF-8 filenames via FS::ToU8String",
          "[yuzu][input_profile_utf8]") {
    const auto src_dir = std::filesystem::path{ORCHID_VIDEO_CORE_DIR}.parent_path();

    const auto config_src = ReadSourceText(src_dir / "frontend_common" / "config.cpp");
    const auto input_case = config_src.find("case ConfigType::InputProfile:");
    REQUIRE(input_case != std::string::npos);
    const auto input_break = config_src.find("break;", input_case);
    REQUIRE(input_break != std::string::npos);
    const auto input_block = config_src.substr(input_case, input_break - input_case);
    CHECK(input_block.find("FS::ToU8String(config_file)") != std::string::npos);

    const auto profiles_src =
        ReadSourceText(src_dir / "yuzu" / "configuration" / "input_profiles.cpp");
    const auto exists_fn = profiles_src.find("ProfileExistsInFilesystem(");
    REQUIRE(exists_fn != std::string::npos);
    const auto exists_end = profiles_src.find('}', exists_fn);
    REQUIRE(exists_end != std::string::npos);
    const auto exists_block = profiles_src.substr(exists_fn, exists_end - exists_fn);
    CHECK(exists_block.find("FS::ToU8String(") != std::string::npos);
}
