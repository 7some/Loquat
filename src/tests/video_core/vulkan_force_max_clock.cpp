// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <stdexcept>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/renderer_vulkan.h"

TEST_CASE("Force maximum clocks startup catches device failure and reports outcome",
          "[video_core][vulkan_force_max_clock]") {
    int starts = 0;
    int resets = 0;

    CHECK(Vulkan::InitializeForceMaxClock(
              false, true, [&] { ++starts; }, [&] { ++resets; }) ==
          Vulkan::ForceMaxClockOutcome::Off);
    CHECK(starts == 0);
    CHECK(resets == 0);

    CHECK(Vulkan::InitializeForceMaxClock(
              true, false, [&] { ++starts; }, [&] { ++resets; }) ==
          Vulkan::ForceMaxClockOutcome::Skipped);
    CHECK(starts == 0);
    CHECK(resets == 0);

    CHECK(Vulkan::InitializeForceMaxClock(
              true, true, [&] { ++starts; }, [&] { ++resets; }) ==
          Vulkan::ForceMaxClockOutcome::Running);
    CHECK(starts == 1);
    CHECK(resets == 0);

    CHECK(Vulkan::InitializeForceMaxClock(
              true, true,
              [&] {
                  ++starts;
                  throw std::runtime_error("mock vk device error");
              },
              [&] { ++resets; }) == Vulkan::ForceMaxClockOutcome::Failed);
    CHECK(starts == 2);
    CHECK(resets == 1);
}
