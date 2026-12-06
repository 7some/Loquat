// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <stdexcept>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/caps/caps_su.h"

TEST_CASE("SaveScreenShotSafely runs normal save callbacks", "[core][caps_screenshot_guard]") {
    bool called = false;
    CHECK(Service::Capture::SaveScreenShotSafely([&] { called = true; }));
    CHECK(called);
}

TEST_CASE("SaveScreenShotSafely absorbs std::exception and unknown exceptions",
          "[core][caps_screenshot_guard]") {
    bool std_exception_result = true;
    REQUIRE_NOTHROW(std_exception_result = Service::Capture::SaveScreenShotSafely(
                        [] { throw std::runtime_error("disk full"); }));
    CHECK_FALSE(std_exception_result);

    bool unknown_exception_result = true;
    REQUIRE_NOTHROW(unknown_exception_result =
                        Service::Capture::SaveScreenShotSafely([] { throw 42; }));
    CHECK_FALSE(unknown_exception_result);
}
