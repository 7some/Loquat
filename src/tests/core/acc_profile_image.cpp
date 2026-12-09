// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/stb.h"
#include "core/constants.h"
#include "core/hle/service/acc/acc.h"

namespace {

void AppendJpeg(void* context, void* data, int len) {
    auto* image = static_cast<std::vector<u8>*>(context);
    const auto* bytes = static_cast<const u8*>(data);
    image->insert(image->end(), bytes, bytes + len);
}

std::vector<u8> MakeJpeg(int width, int height) {
    const std::vector<u8> pixels(static_cast<std::size_t>(width) * height * STBI_rgb, 0x40);
    std::vector<u8> jpeg;
    REQUIRE(stbi_write_jpg_to_func(AppendJpeg, &jpeg, width, height, STBI_rgb, pixels.data(), 90));
    return jpeg;
}

std::vector<u8> BackupImage() {
    return {Core::Constants::ACCOUNT_BACKUP_JPEG.begin(),
            Core::Constants::ACCOUNT_BACKUP_JPEG.end()};
}

}

TEST_CASE("Profile images that are no JPEG fall back to the backup image", "[core][acc]") {
    std::vector<u8> image{0x00, 0x01, 0x02, 0x03, 0x04};

    Service::Account::SanitizeJPEGImageSize(image);

    REQUIRE(image == BackupImage());
}

TEST_CASE("Empty profile image buffers fall back to the backup image", "[core][acc]") {
    std::vector<u8> image;

    Service::Account::SanitizeJPEGImageSize(image);

    REQUIRE(image == BackupImage());
}

TEST_CASE("Profile images of the profile size stay unchanged", "[core][acc]") {
    const std::vector<u8> original = MakeJpeg(256, 256);
    std::vector<u8> image = original;

    Service::Account::SanitizeJPEGImageSize(image);

    REQUIRE(image == original);
}
