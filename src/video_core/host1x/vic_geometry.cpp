// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>

#include "video_core/host1x/vic_geometry.h"
#include "video_core/textures/decoders.h"

namespace Tegra::Host1x::VicGeometry {

void SwizzleSurface(std::span<u8> output, u32 out_stride, std::span<const u8> input, u32 in_stride,
                    u32 height) noexcept {
    u32 const x_mask = 0xFFFFFFD2u, y_mask = 0x2Cu;
    u32 offs_x = 0, offs_y = 0;
    for (size_t y = 0; y < height; y += 2) {
        auto dst_line = output.data() + offs_y * 16;
        auto const src_line = input.data() + u32(y) * (in_stride / 16) * 16;

        auto offs_line = offs_x;
        for (u32 x = 0; x < in_stride; x += 16) {
            std::memcpy(&dst_line[offs_line * 16], &src_line[x], 16);
            std::memcpy(&dst_line[offs_line * 16 + 16], &src_line[x + in_stride], 16);
            offs_line = (offs_line - x_mask) & x_mask;
        }
        offs_y = (offs_y - y_mask) & y_mask;
        offs_x += offs_y ? 0 : out_stride;
    }
}

size_t BlockLinearSize(u32 row_bytes, u32 height, u32 block_height) noexcept {
    const u64 aligned_row = (u64{row_bytes} + 63) & ~u64{63};
    const u64 block_rows = u64{8} << (std::min)(block_height, MaxBlockHeight);
    const u64 aligned_height = (u64{height} + block_rows - 1) / block_rows * block_rows;
    return static_cast<size_t>(aligned_row * aligned_height);
}

bool SwizzleBlockLinear(std::span<u8> output, std::span<const u8> input, u32 row_bytes, u32 height,
                        u32 block_height) noexcept {
    if (block_height > MaxBlockHeight || input.size() < size_t{row_bytes} * height ||
        output.size() < BlockLinearSize(row_bytes, height, block_height)) {
        return false;
    }
    if (block_height == 1 && row_bytes % 64 == 0 && height % 2 == 0) {
        SwizzleSurface(output, row_bytes, input, row_bytes, height);
    } else {
        Texture::SwizzleTexture(output, input, 1, row_bytes, height, 1, block_height, 0, 1);
    }
    return true;
}

}
