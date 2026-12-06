// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/stb.h"
#include "core/core.h"
#include "core/hle/service/caps/caps_manager.h"
#include "tests/core/system_test_context.h"

namespace {

void WritePngChunk(void* context, void* data, int len) {
    auto* bytes = static_cast<std::vector<u8>*>(context);
    const auto* raw = static_cast<const u8*>(data);
    bytes->insert(bytes->end(), raw, raw + len);
}

#ifdef __GLIBC__
std::size_t LiveAllocatedBytes() {
    const auto info = mallinfo2();
    return info.uordblks + info.hblkhd;
}
#endif

}

TEST_CASE("AlbumManager decodes PNG screenshots without leaking decoded buffers",
          "[core][caps_album_png]") {
    ScopedSystemTestContext context;
    Core::System system;

    const auto previous_screenshots =
        Common::FS::GetEdenPath(Common::FS::EdenPath::ScreenshotsDir);
    const auto screenshots_dir =
        std::filesystem::temp_directory_path() /
        ("orchid-caps-album-png-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directories(screenshots_dir));
    Common::FS::SetEdenPath(Common::FS::EdenPath::ScreenshotsDir, screenshots_dir);
    SCOPE_EXIT {
        Common::FS::SetEdenPath(Common::FS::EdenPath::ScreenshotsDir, previous_screenshots);
        std::error_code ec;
        std::filesystem::remove_all(screenshots_dir, ec);
    };

    constexpr int width = 1280;
    constexpr int height = 720;
    std::vector<u8> source_rgba(static_cast<std::size_t>(width * height * 4));
    for (std::size_t i = 0; i < source_rgba.size(); i += 4) {
        source_rgba[i + 0] = 0x40;
        source_rgba[i + 1] = 0x80;
        source_rgba[i + 2] = 0xC0;
        source_rgba[i + 3] = 0xFF;
    }

    std::vector<u8> png_bytes;
    REQUIRE(stbi_write_png_to_func(WritePngChunk, &png_bytes, width, height, 4,
                                   source_rgba.data(), width * 4) != 0);

    const auto png_path = screenshots_dir / "0100000000001000_2026-12-06_12-00-00-000.png";
    {
        std::ofstream out(png_path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(png_bytes.data()),
                  static_cast<std::streamsize>(png_bytes.size()));
        REQUIRE(out.good());
    }

    Service::Capture::AlbumManager manager{system};
    REQUIRE(manager.IsAlbumMounted(Service::Capture::AlbumStorage::Sd).IsSuccess());

    std::array<Service::Capture::AlbumEntry, 4> entries{};
    u64 count = 0;
    REQUIRE(manager.GetAlbumFileList(entries, count, Service::Capture::AlbumStorage::Sd, 0)
                .IsSuccess());
    REQUIRE(count == 1);

    Service::Capture::LoadAlbumScreenShotImageOutput full_out{};
    std::vector<u8> full_rgba(static_cast<std::size_t>(width * height * 4), 0);
    const Service::Capture::ScreenShotDecodeOption decode_option{};
    REQUIRE(manager.LoadAlbumScreenShotImage(full_out, full_rgba, entries[0].file_id, decode_option)
                .IsSuccess());
    CHECK(full_out.width == width);
    CHECK(full_out.height == height);
    CHECK(full_rgba[0] == 0x40);
    CHECK(full_rgba[1] == 0x80);
    CHECK(full_rgba[2] == 0xC0);
    CHECK(full_rgba[3] == 0xFF);

    Service::Capture::LoadAlbumScreenShotImageOutput thumb_out{};
    std::vector<u8> thumb_rgba(static_cast<std::size_t>(320 * 180 * 4), 0);
    REQUIRE(manager
                .LoadAlbumScreenShotThumbnail(thumb_out, thumb_rgba, entries[0].file_id,
                                              decode_option)
                .IsSuccess());
    CHECK(thumb_out.width == 320);
    CHECK(thumb_out.height == 180);
    CHECK(thumb_rgba[0] == 0x40);
    CHECK(thumb_rgba[1] == 0x80);
    CHECK(thumb_rgba[2] == 0xC0);
    CHECK(thumb_rgba[3] == 0xFF);

#ifdef __GLIBC__
    const std::size_t before = LiveAllocatedBytes();
    for (int i = 0; i < 24; ++i) {
        REQUIRE(manager
                    .LoadAlbumScreenShotThumbnail(thumb_out, thumb_rgba, entries[0].file_id,
                                                  decode_option)
                    .IsSuccess());
    }
    const std::size_t after = LiveAllocatedBytes();
    const std::size_t growth = after > before ? after - before : 0;
    CHECK(growth < 16ULL * 1024 * 1024);
#endif
}
