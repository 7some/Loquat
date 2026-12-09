// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstddef>
#include <cstring>
#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/file_sys/control_metadata.h"
#include "core/file_sys/vfs/vfs_vector.h"

namespace {

constexpr size_t CompressedBufferSize =
    sizeof(FileSys::RawNACP::language_entries.compressed_data.buffer);

std::vector<u8> MakePayload(size_t size) {
    std::vector<u8> payload(size);
    for (size_t i = 0; i < size; ++i) {
        payload[i] = static_cast<u8>((i * 7 + 3) & 0xFF);
    }
    return payload;
}

std::vector<u8> StoredDeflate(const std::vector<u8>& payload) {
    std::vector<u8> out;
    size_t offset = 0;
    do {
        const size_t chunk = (std::min)(payload.size() - offset, size_t{0xFFFF});
        const bool final = offset + chunk >= payload.size();
        out.push_back(final ? 0x01 : 0x00);
        const auto len = static_cast<u16>(chunk);
        const auto nlen = static_cast<u16>(~len);
        out.push_back(static_cast<u8>(len & 0xFF));
        out.push_back(static_cast<u8>(len >> 8));
        out.push_back(static_cast<u8>(nlen & 0xFF));
        out.push_back(static_cast<u8>(nlen >> 8));
        out.insert(out.end(), payload.begin() + offset, payload.begin() + offset + chunk);
        offset += chunk;
    } while (offset < payload.size());
    return out;
}

std::vector<u8> MakeNacp(const std::vector<u8>& stream, u16 claimed_size) {
    std::vector<u8> image(sizeof(FileSys::RawNACP), 0);
    const size_t buffer_offset =
        offsetof(FileSys::RawNACP, language_entries.compressed_data.buffer);
    std::memcpy(image.data() + buffer_offset, stream.data(), stream.size());

    auto* raw = reinterpret_cast<FileSys::RawNACP*>(image.data());
    raw->titles_data_format = FileSys::TitleDataFormat::Compressed;
    raw->language_entries.compressed_data.buffer_size = claimed_size;
    return image;
}

}

TEST_CASE("NACP never reads the compressed stream past its fixed buffer",
          "[core][nacp][nacp_compressed_bounds]") {
    const auto payload = MakePayload(18 * sizeof(FileSys::LanguageEntry));
    const auto stream = StoredDeflate(payload);
    REQUIRE(stream.size() > CompressedBufferSize);

    const auto image = MakeNacp(stream, 0xFFFF);
    const FileSys::NACP nacp{std::make_shared<FileSys::VectorVfsFile>(image)};

    CHECK(nacp.language_entries.empty());
}

TEST_CASE("NACP copies only whole entries from in-buffer decompressed data",
          "[core][nacp][nacp_compressed_bounds]") {
    const auto payload = MakePayload(sizeof(FileSys::LanguageEntry) - 1);
    const auto stream = StoredDeflate(payload);
    REQUIRE(stream.size() <= CompressedBufferSize);

    const auto image = MakeNacp(stream, static_cast<u16>(stream.size()));
    const FileSys::NACP nacp{std::make_shared<FileSys::VectorVfsFile>(image)};

    CHECK(nacp.language_entries.empty());
}
