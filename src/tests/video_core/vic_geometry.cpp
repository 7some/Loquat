// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/host1x/vic_geometry.h"
#include "video_core/textures/decoders.h"

namespace {

size_t BlockLinearOffset(u32 x, u32 y, u32 row_bytes, u32 block_height) {
    const size_t gobs_a_row = (size_t{row_bytes} + 63) / 64;
    const size_t gobs_a_block = size_t{1} << block_height;
    const size_t block = y / (8 * gobs_a_block);
    const size_t gob_in_block = (y / 8) % gobs_a_block;
    const size_t gob = (block * gobs_a_row + x / 64) * gobs_a_block + gob_in_block;
    const size_t in_gob = ((x % 64) / 32) * 256 + ((y % 8) / 2) * 64 + ((x % 32) / 16) * 32 +
                          (y % 2) * 16 + x % 16;
    return gob * 512 + in_gob;
}

void CheckSwizzle(u32 row_bytes, u32 rows, u32 block_height) {
    using Tegra::Host1x::VicGeometry::BlockLinearSize;
    using Tegra::Host1x::VicGeometry::SwizzleBlockLinear;
    constexpr u8 Guard = 0xA5;
    constexpr size_t GuardBytes = 4096;
    const size_t size = BlockLinearSize(row_bytes, rows, block_height);
    REQUIRE(size == Tegra::Texture::CalculateSize(true, 1, row_bytes, rows, 1, block_height, 0));
    std::vector<u8> input(size_t{row_bytes} * rows);
    for (size_t i = 0; i < input.size(); ++i) {
        u64 h = (i + 1) * 0x9E3779B97F4A7C15ULL;
        h ^= h >> 29;
        h *= 0xBF58476D1CE4E5B9ULL;
        input[i] = static_cast<u8>(h >> 56);
    }
    std::vector<u8> output(size + GuardBytes, Guard);
    REQUIRE(SwizzleBlockLinear(std::span(output).first(size), input, row_bytes, rows,
                               block_height));
    INFO("block height " << block_height << ", row bytes " << row_bytes << ", rows " << rows);
    size_t outside = 0;
    size_t wrong = 0;
    for (u32 y = 0; y < rows; ++y) {
        for (u32 x = 0; x < row_bytes; ++x) {
            const size_t at = BlockLinearOffset(x, y, row_bytes, block_height);
            if (at >= size) {
                ++outside;
            } else if (output[at] != input[size_t{y} * row_bytes + x]) {
                ++wrong;
            }
        }
    }
    REQUIRE(outside == 0);
    REQUIRE(wrong == 0);
    REQUIRE(std::all_of(output.begin() + size, output.end(),
                        [](u8 byte) { return byte == Guard; }));
}

}

TEST_CASE("Vic's block-linear swizzle puts every byte where the GOB layout says",
          "[video_core][vic_geometry]") {
    using Tegra::Host1x::VicGeometry::MaxBlockHeight;
    for (u32 block_height = 0; block_height <= MaxBlockHeight; ++block_height) {
        for (u32 row_bytes = 16; row_bytes <= 512; row_bytes += 16) {
            for (u32 rows = 1; rows <= 48; ++rows) {
                CheckSwizzle(row_bytes, rows, block_height);
            }
        }
    }
}

TEST_CASE("Vic's block-linear swizzle handles the planes its writers pass",
          "[video_core][vic_geometry]") {
    const auto stride = [](u32 bytes) { return (bytes + 15) & ~15U; };
    for (const auto& [width, height] :
         {std::pair{1280U, 720U}, {854U, 480U}, {641U, 361U}, {100U, 37U}}) {
        for (u32 block_height = 0; block_height <= 4; ++block_height) {
            CheckSwizzle(stride(width), height, block_height);
            CheckSwizzle(stride((width + 1) / 2 * 2), (height + 1) / 2, block_height);
            CheckSwizzle(stride(width * 4), height, block_height);
        }
    }
}

TEST_CASE("Vic's block-linear swizzle refuses a block height or spans it cannot use",
          "[video_core][vic_geometry]") {
    using Tegra::Host1x::VicGeometry::BlockLinearSize;
    using Tegra::Host1x::VicGeometry::MaxBlockHeight;
    using Tegra::Host1x::VicGeometry::SwizzleBlockLinear;
    std::vector<u8> input(64 * 16, 1);
    std::vector<u8> output(BlockLinearSize(64, 16, MaxBlockHeight), 0);
    CHECK_FALSE(SwizzleBlockLinear(output, input, 64, 16, MaxBlockHeight + 1));
    CHECK_FALSE(SwizzleBlockLinear(std::span(output).first(output.size() - 1), input, 64, 16,
                                   MaxBlockHeight));
    CHECK_FALSE(SwizzleBlockLinear(output, std::span(input).first(input.size() - 1), 64, 16,
                                   MaxBlockHeight));
    CHECK(std::all_of(output.begin(), output.end(), [](u8 byte) { return byte == 0; }));
}
