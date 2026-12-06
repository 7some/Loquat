// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <optional>
#include <span>

#include "common/common_types.h"

namespace Tegra::Host1x::VicGeometry {

struct BlendInput {
    u32 source_left, source_right, source_top, source_bottom;
    u32 dest_left, dest_right, dest_top, dest_bottom;
    u32 target_left, target_right, target_top, target_bottom;
    u32 out_width, out_height;
    u32 slot_width, slot_rows;
};

struct BlendRects {
    u32 source_left, source_right, source_top, source_bottom;
    u32 rect_left, rect_right;
    u32 matrix_right;
};

[[nodiscard]] std::optional<BlendRects> FitBlend(const BlendInput& in) noexcept;

inline constexpr u32 MaxSurfaceDimension = 4096;

inline constexpr u32 MaxBlockHeight = 5;

void SwizzleSurface(std::span<u8> output, u32 out_stride, std::span<const u8> input, u32 in_stride,
                    u32 height) noexcept;

[[nodiscard]] size_t BlockLinearSize(u32 row_bytes, u32 height, u32 block_height) noexcept;

[[nodiscard]] bool SwizzleBlockLinear(std::span<u8> output, std::span<const u8> input,
                                      u32 row_bytes, u32 height, u32 block_height) noexcept;

}
