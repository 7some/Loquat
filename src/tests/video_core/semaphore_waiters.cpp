// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "video_core/engines/puller.h"
#include "video_core/nx2.h"

using Tegra::Nx2SemaphoreWaiters;

TEST_CASE("A puller torn down while waiting removes its semaphore waiter slot",
          "[video_core][nx2_waiters]") {
    auto& waiters = Nx2SemaphoreWaiters::Get();
    uintptr_t owner_addr = 0;
    {
        auto puller = std::make_unique<Tegra::Engines::Puller>();
        owner_addr = reinterpret_cast<uintptr_t>(puller.get());
        const auto* key = reinterpret_cast<const void*>(owner_addr);
        waiters.Add(key, 0x1000, 5, Nx2SemaphoreWaiters::AcquireGequal);
        waiters.OnWrite(0x1000, 5);
        REQUIRE(waiters.Latched(key));
    }
    const auto* key = reinterpret_cast<const void*>(owner_addr);
    waiters.OnWrite(0x1000, 6);
    const bool still_latched = waiters.Latched(key);
    waiters.Remove(key);
    CHECK_FALSE(still_latched);
}
