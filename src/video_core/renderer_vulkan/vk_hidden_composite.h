// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <optional>

#include "common/common_types.h"

namespace Vulkan {

constexpr std::chrono::seconds HIDDEN_COMPOSITE_LOG_INTERVAL{10};

class HiddenCompositeTracker {
public:
    using Clock = std::chrono::steady_clock;

    enum class LogKind {
        None,
        Started,
        StillHidden,
    };

    struct HiddenLog {
        LogKind kind{LogKind::None};
        u64 delta{};
    };

    HiddenLog NoteHidden(Clock::time_point now) {
        if (++run == 1) {
            logged_at = now;
            logged_at_run = run;
            return {LogKind::Started, 1};
        }
        if (now - logged_at >= HIDDEN_COMPOSITE_LOG_INTERVAL) {
            const u64 delta = run - logged_at_run;
            logged_at = now;
            logged_at_run = run;
            return {LogKind::StillHidden, delta};
        }
        return {};
    }

    std::optional<u64> NoteShown() {
        if (run == 0) {
            return std::nullopt;
        }
        const u64 total = run;
        run = 0;
        logged_at_run = 0;
        return total;
    }

private:
    u64 run{};
    u64 logged_at_run{};
    Clock::time_point logged_at{};
};

template <typename SchedulerLike, typename TickFn>
void FinishHiddenComposite(SchedulerLike& scheduler, TickFn&& tick_frame) {
    scheduler.Flush();
    scheduler.WaitWorker();
    tick_frame();
}

}
