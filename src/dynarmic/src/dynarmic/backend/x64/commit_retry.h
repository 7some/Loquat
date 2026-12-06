// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

namespace Dynarmic::Backend::X64 {

[[nodiscard]] bool CommitCodeSpaceWithRetry(std::size_t new_size,
                                            const std::function<bool()>& try_commit,
                                            const std::function<std::uint32_t()>& last_error,
                                            const std::function<void(std::uint32_t)>& sleep_ms) noexcept;

}
