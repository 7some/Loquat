// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "core/file_sys/card_image.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/loader/loader.h"

namespace {

constexpr u64 HfsOffset = 0x200;

std::vector<u8> MakeXciWithoutSecure() {
    std::vector<u8> image(HfsOffset, 0);

    FileSys::GamecardHeader header{};
    header.magic = Common::MakeMagic('H', 'E', 'A', 'D');
    header.hfs_offset = HfsOffset;
    std::memcpy(image.data(), &header, sizeof(header));

    constexpr std::string_view strtab{"normal\0", 7};
    constexpr size_t content_size = 0x10;
    constexpr size_t header_size = 0x10;
    constexpr size_t hfs_entry_size = 0x40;
    constexpr size_t strtab_offset = header_size + hfs_entry_size;
    constexpr size_t content_offset = strtab_offset + strtab.size();

    std::vector<u8> hfs(content_offset + content_size, 0);
    const auto put32 = [&](size_t at, u32 value) {
        for (int i = 0; i < 4; ++i) {
            hfs[at + i] = static_cast<u8>(value >> (8 * i));
        }
    };
    const auto put64 = [&](size_t at, u64 value) {
        for (int i = 0; i < 8; ++i) {
            hfs[at + i] = static_cast<u8>(value >> (8 * i));
        }
    };

    put32(0x00, Common::MakeMagic('H', 'F', 'S', '0'));
    put32(0x04, 1);
    put32(0x08, static_cast<u32>(strtab.size()));
    put32(0x0C, 0);

    const size_t entry = header_size;
    put64(entry + 0x00, 0);
    put64(entry + 0x08, content_size);
    put32(entry + 0x10, 0);

    std::memcpy(hfs.data() + strtab_offset, strtab.data(), strtab.size());
    std::fill(hfs.begin() + content_offset, hfs.end(), 0xAB);

    image.insert(image.end(), hfs.begin(), hfs.end());
    return image;
}

}

TEST_CASE("An XCI without a secure partition is rejected before building the NSP",
          "[core][xci][xci_missing_secure]") {
    const auto image = MakeXciWithoutSecure();
    const FileSys::XCI xci{std::make_shared<FileSys::VectorVfsFile>(image)};

    CHECK(xci.GetStatus() == Loader::ResultStatus::ErrorXCIMissingPartition);
}
