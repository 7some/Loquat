// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "yuzu/emu_thread_stop_timeout.h"

TEST_CASE("Frontend emulation thread stop timeout allows 30 seconds for long teardowns",
          "[yuzu][emu_thread_stop_timeout]") {
    CHECK(EmuThreadStopTimeoutMs == 30'000);
    CHECK(StuckStopSaveGraceMs == 5'000);
    CHECK_FALSE(IsStuckExitDeadlineReached(0, 100));
    CHECK_FALSE(IsStuckExitDeadlineReached(100, 99));
    CHECK(IsStuckExitDeadlineReached(100, 100));
    CHECK(IsStuckExitDeadlineReached(100, 101));
}
