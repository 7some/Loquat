// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/surface.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/util.h"

TEST_CASE("Linear UnswizzleImage clamps copy size to destination span",
          "[video_core][texture_cache][linear_unswizzle_bounds]") {
    VideoCommon::ImageInfo info{};
    info.type = VideoCommon::ImageType::Linear;
    info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    info.size = {16, 4, 1};
    info.pitch = 64;
    const size_t guest_size = VideoCommon::CalculateGuestSizeInBytes(info);
    REQUIRE(guest_size == 256);

    SECTION("smaller destination clamps read and buffer_size without writing past guard") {
        std::vector<u8> out_backing(256, 0xA5);
        size_t read_bytes = 0;
        const auto copies = VideoCommon::UnswizzleImage(
            [&](GPUVAddr, std::span<u8> dst) {
                read_bytes = dst.size();
                std::fill(dst.begin(), dst.end(), u8{0x5A});
            },
            0x1000, info, {}, std::span<u8>{out_backing}.first(96), false);
        REQUIRE(copies.size() == 1);
        CHECK(read_bytes == 96);
        CHECK(copies[0].buffer_size == 96);
        CHECK(std::all_of(out_backing.begin(), out_backing.begin() + 96,
                          [](u8 b) { return b == 0x5A; }));
        CHECK(std::all_of(out_backing.begin() + 96, out_backing.end(),
                          [](u8 b) { return b == 0xA5; }));
    }

    SECTION("larger destination copies exact guest_size_bytes") {
        std::vector<u8> out_backing(512, 0xA5);
        size_t read_bytes = 0;
        const auto copies = VideoCommon::UnswizzleImage(
            [&](GPUVAddr, std::span<u8> dst) {
                read_bytes = dst.size();
                std::fill(dst.begin(), dst.end(), u8{0x3C});
            },
            0x1000, info, {}, out_backing, false);
        REQUIRE(copies.size() == 1);
        CHECK(read_bytes == guest_size);
        CHECK(copies[0].buffer_size == guest_size);
        CHECK(std::all_of(out_backing.begin(), out_backing.begin() + guest_size,
                          [](u8 b) { return b == 0x3C; }));
        CHECK(std::all_of(out_backing.begin() + guest_size, out_backing.end(),
                          [](u8 b) { return b == 0xA5; }));
    }
}
