// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/nvnflinger/graphic_buffer_producer.h"
#include "core/hle/service/nvnflinger/parcel.h"

namespace {

std::vector<u8> MakeParcelBacking(u32 data_offset, u32 token_len, u8 poison) {
    std::vector<u8> backing(256, poison);
    Service::android::ParcelHeader header{};
    header.data_size = 64;
    header.data_offset = data_offset;
    std::memcpy(backing.data(), &header, sizeof(header));
    if (data_offset + 8 <= backing.size()) {
        const u32 unknown = 0;
        std::memcpy(backing.data() + data_offset, &unknown, sizeof(unknown));
        std::memcpy(backing.data() + data_offset + 4, &token_len, sizeof(token_len));
    }
    return backing;
}

}

TEST_CASE("InputParcel zero-fills reads past the end of the parcel",
          "[nvnflinger][parcel_bounds]") {
    SECTION("Read and ReadUnaligned past end return zero instead of trailing memory") {
        auto backing = MakeParcelBacking(16, 0, 0xCC);
        const std::span<const u8> parcel_bytes = std::span<const u8>{backing}.first(24);
        Service::android::InputParcel parcel{parcel_bytes};

        u64 aligned_val = 0x1122334455667788ULL;
        parcel.Read(aligned_val);
        CHECK(aligned_val == 0);

        const auto unaligned_val = parcel.ReadUnaligned<u32>();
        CHECK(unaligned_val == 0);

        Service::android::QueueBufferInput qbi{};
        qbi.timestamp = 999;
        parcel.Read(qbi);
        CHECK(qbi.timestamp == 0);
    }

    SECTION("DeserializeHeader clamps data_offset and handles short buffers") {
        auto backing = MakeParcelBacking(64, 0, 0xAB);
        const std::span<const u8> oob_offset_parcel = std::span<const u8>{backing}.first(24);
        Service::android::InputParcel parcel_oob{oob_offset_parcel};
        CHECK(parcel_oob.Read<u32>() == 0);

        const std::span<const u8> tiny_parcel = std::span<const u8>{backing}.first(8);
        Service::android::InputParcel parcel_tiny{tiny_parcel};
        CHECK(parcel_tiny.Read<u32>() == 0);
    }

    SECTION("ReadInterfaceToken clamps oversized token lengths to remaining bytes") {
        auto backing = MakeParcelBacking(16, 1000, 0x55);
        const std::span<const u8> parcel_bytes = std::span<const u8>{backing}.first(28);
        Service::android::InputParcel parcel{parcel_bytes};
        CHECK(parcel.Read<u32>() == 0);

        auto unaligned = MakeParcelBacking(17, 1000, 0x66);
        Service::android::InputParcel parcel_unaligned{std::span<const u8>{unaligned}.first(22)};
        CHECK(parcel_unaligned.Read<u32>() == 0);
    }

    SECTION("valid parcel reads remain unchanged") {
        auto backing = MakeParcelBacking(16, 0, 0x00);
        const u32 magic = 0xCAFEBABEU;
        std::memcpy(backing.data() + 28, &magic, sizeof(magic));
        const u16 tail = 0x1234U;
        std::memcpy(backing.data() + 32, &tail, sizeof(tail));
        Service::android::InputParcel parcel{std::span<const u8>{backing}.first(36)};
        CHECK(parcel.Read<u32>() == magic);
        CHECK(parcel.ReadUnaligned<u16>() == tail);
    }
}
