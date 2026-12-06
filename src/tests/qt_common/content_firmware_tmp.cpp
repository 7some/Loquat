// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

#include <QString>
#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "qt_common/util/content.h"

#ifndef _WIN32
TEST_CASE("UnzipFirmwareToTmp returns empty instead of throwing when temp dir is unusable",
          "[qt_common][firmware_tmp]") {
    const char* raw_prev = std::getenv("TMPDIR");
    const std::optional<std::string> prev =
        raw_prev != nullptr ? std::optional<std::string>{raw_prev} : std::nullopt;
    const auto missing_tmp =
        std::filesystem::temp_directory_path() /
        ("orchid-missing-tmpdir-" +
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
    REQUIRE_NOTHROW(result = QtCommon::Content::UnzipFirmwareToTmp(QStringLiteral("unused.zip")));
    CHECK(result.isEmpty());
}
#endif
