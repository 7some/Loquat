// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <random>
#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "frontend_common/play_time_manager.h"

namespace {

TEST_CASE("A play time manager that changed nothing does not save over newer play times",
          "[frontend_common]") {
    const auto original = Common::FS::GetEdenPath(Common::FS::EdenPath::PlayTimeDir);
    std::error_code make_error;
    std::filesystem::create_directories(original, make_error);
    REQUIRE(std::filesystem::is_directory(original));
    const auto directory = std::filesystem::temp_directory_path() /
                           fmt::format("orchid-play-time-{}", std::random_device{}());
    REQUIRE(std::filesystem::create_directories(directory));
    Common::FS::SetEdenPath(Common::FS::EdenPath::PlayTimeDir, directory);
    SCOPE_EXIT {
        Common::FS::SetEdenPath(Common::FS::EdenPath::PlayTimeDir, original);
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    };

    constexpr u64 program_id = 0x0400486024DEC000;
    {
        PlayTime::PlayTimeManager frontend;
        frontend.SetPlayTime(program_id, 600);
    }
    {
        PlayTime::PlayTimeManager query_service;
        PlayTime::PlayTimeManager frontend;
        frontend.SetPlayTime(program_id, 1200);
    }
    {
        PlayTime::PlayTimeManager reader;
        CHECK(reader.GetPlayTime(program_id) == 1200);
    }
    {
        PlayTime::PlayTimeManager settings_dialog;
        settings_dialog.SetPlayTime(program_id, 1800);
        PlayTime::PlayTimeManager frontend;
        frontend.SetPlayTime(program_id, 2400);
    }
    const PlayTime::PlayTimeManager reader;
    CHECK(reader.GetPlayTime(program_id) == 2400);
}

#ifndef _WIN32
TEST_CASE("PlayTimeManager keeps previous playtime.bin if writing the replacement fails",
          "[frontend_common][play_time]") {
    const auto original = Common::FS::GetEdenPath(Common::FS::EdenPath::PlayTimeDir);
    std::error_code make_error;
    std::filesystem::create_directories(original, make_error);
    REQUIRE(std::filesystem::is_directory(original));
    const auto directory = std::filesystem::temp_directory_path() /
                           fmt::format("orchid-play-time-atomic-{}", std::random_device{}());
    REQUIRE(std::filesystem::create_directories(directory));
    Common::FS::SetEdenPath(Common::FS::EdenPath::PlayTimeDir, directory);
    SCOPE_EXIT {
        Common::FS::SetEdenPath(Common::FS::EdenPath::PlayTimeDir, original);
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    };

    constexpr u64 program_id = 0x0400486024DEC001;
    PlayTime::PlayTimeManager manager;
    manager.SetPlayTime(program_id, 600);

    rlimit previous{};
    REQUIRE(getrlimit(RLIMIT_FSIZE, &previous) == 0);
    const auto previous_handler = std::signal(SIGXFSZ, SIG_IGN);
    rlimit limit = previous;
    limit.rlim_cur = 4;
    REQUIRE(setrlimit(RLIMIT_FSIZE, &limit) == 0);
    manager.SetPlayTime(program_id, 999);
    setrlimit(RLIMIT_FSIZE, &previous);
    std::signal(SIGXFSZ, previous_handler);

    const PlayTime::PlayTimeManager reader;
    CHECK(reader.GetPlayTime(program_id) == 600);
    CHECK_FALSE(std::filesystem::exists(directory / "playtime.bin.tmp"));
}
#endif

}
