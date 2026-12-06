// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <span>

#include "common/common_types.h"

namespace Tegra::Host1x::VicGeometry {

inline constexpr u32 MaxSurfaceDimension = 4096;

inline constexpr u32 MaxBlockHeight = 5;

void SwizzleSurface(std::span<u8> output, u32 out_stride, std::span<const u8> input, u32 in_stride,
                    u32 height) noexcept;

[[nodiscard]] size_t BlockLinearSize(u32 row_bytes, u32 height, u32 block_height) noexcept;

[[nodiscard]] bool SwizzleBlockLinear(std::span<u8> output, std::span<const u8> input,
                                      u32 row_bytes, u32 height, u32 block_height) noexcept;

}
