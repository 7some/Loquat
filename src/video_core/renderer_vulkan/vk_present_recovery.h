// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <mutex>
#include <optional>

#include <vulkan/vulkan_core.h>

#include "common/common_types.h"

namespace Vulkan {

constexpr u64 ACQUIRE_TIMEOUT_NS = 1'000'000'000;

enum class AcquireAction {
    Present,
    Recreate,
    Throw,
};

constexpr AcquireAction ClassifyAcquire(VkResult result) {
    switch (result) {
    case VK_SUCCESS:
    case VK_SUBOPTIMAL_KHR:
        return AcquireAction::Present;
    case VK_TIMEOUT:
    case VK_NOT_READY:
    case VK_ERROR_OUT_OF_DATE_KHR:
    case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT:
        return AcquireAction::Recreate;
    default:
        return AcquireAction::Throw;
    }
}

constexpr bool SurfaceExtentChanged(VkExtent2D surface_extent, VkExtent2D swapchain_extent) {
    constexpr u32 undefined = 0xFFFFFFFFu;
    if (surface_extent.width == undefined || surface_extent.height == undefined) {
        return false;
    }
    return surface_extent.width != swapchain_extent.width ||
           surface_extent.height != swapchain_extent.height;
}

enum class AcquireLoopResult {
    Acquired,
    Exhausted,
    RecreateFailed,
};

template <typename AcquireFn, typename RecreateFn>
AcquireLoopResult AcquireSwapchainImage(u32 max_attempts, AcquireFn&& acquire,
                                        RecreateFn&& recreate) {
    u32 acquire_attempts = 0;
    while (acquire()) {
        if (++acquire_attempts >= max_attempts) {
            return AcquireLoopResult::Exhausted;
        }
        if (!recreate()) {
            return AcquireLoopResult::RecreateFailed;
        }
    }
    return AcquireLoopResult::Acquired;
}

class PresentRecovery {
public:
    using Clock = std::chrono::steady_clock;

    struct Recovered {
        VkResult first_result;
        u32 failures;
        std::chrono::milliseconds duration;
    };

    bool Fail(VkResult result, Clock::time_point now) {
        ++failures;
        if (active) {
            return false;
        }
        active = true;
        first_result = result;
        began = now;
        return true;
    }

    std::optional<Recovered> Succeed(Clock::time_point now) {
        if (!active) {
            return std::nullopt;
        }
        const Recovered recovered{
            .first_result = first_result,
            .failures = failures,
            .duration = std::chrono::duration_cast<std::chrono::milliseconds>(now - began),
        };
        active = false;
        failures = 0;
        return recovered;
    }

private:
    bool active{};
    VkResult first_result{VK_SUCCESS};
    u32 failures{};
    Clock::time_point began{};
};

constexpr std::chrono::milliseconds WAIT_STALL_THRESHOLD{1000};

class WaitWatch {
public:
    using Clock = std::chrono::steady_clock;

    struct Wait {
        const char* what;
        u64 index;
        u64 tick;
        std::chrono::milliseconds elapsed;
    };

    void Begin(const char* what, u64 index, u64 tick, Clock::time_point now) {
        std::scoped_lock lock{mutex};
        active = true;
        reported = false;
        current = {what, index, tick, {}};
        began = now;
    }

    std::optional<Wait> Poll(Clock::time_point now, std::chrono::milliseconds threshold) {
        std::scoped_lock lock{mutex};
        if (!active || reported || now - began < threshold) {
            return std::nullopt;
        }
        reported = true;
        return Snapshot(now);
    }

    std::optional<Wait> End(Clock::time_point now) {
        std::scoped_lock lock{mutex};
        const bool was_reported = active && reported;
        active = false;
        reported = false;
        if (!was_reported) {
            return std::nullopt;
        }
        return Snapshot(now);
    }

private:
    Wait Snapshot(Clock::time_point now) const {
        Wait wait = current;
        wait.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - began);
        return wait;
    }

    std::mutex mutex;
    bool active{};
    bool reported{};
    Wait current{};
    Clock::time_point began{};
};

}
