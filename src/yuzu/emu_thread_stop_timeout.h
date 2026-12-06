// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

inline constexpr int EmuThreadStopTimeoutMs = 30'000;
inline constexpr s64 StuckStopSaveGraceMs = 5'000;

inline constexpr bool IsStuckExitDeadlineReached(s64 deadline_ms, s64 now_ms) noexcept {
    return deadline_ms != 0 && now_ms >= deadline_ms;
}
