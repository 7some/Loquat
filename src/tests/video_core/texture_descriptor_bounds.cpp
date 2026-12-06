// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include "video_core/textures/texture.h"

namespace {
struct TextureMemory {
    bool native{};
    unsigned reads{};
    GPUVAddr last_address{};

    bool UsesNativeTiling() const {
        return native;
    }
    void ReadBlock(GPUVAddr address, void* output, size_t size) {
        ++reads;
        last_address = address;
        std::memset(output, 0x5a, size);
    }
};
} // namespace

TEST_CASE("Texture descriptor reads respect the inclusive pool limit", "[video_core][texture]") {
    constexpr GPUVAddr base = 0x1000;
    constexpr u32 limit = 5;
    TextureMemory memory;

    // Packed handles keep their independent sampler bits out of the texture index.
    const auto last =
        Tegra::Texture::ReadTextureDescriptor(memory, base, limit, false, (7U << 20) | limit);
    CHECK(memory.reads == 1);
    CHECK(memory.last_address == base + limit * sizeof(last));
    CHECK(last.address_low == 0x5a5a5a5a);

    const auto invalid =
        Tegra::Texture::ReadTextureDescriptor(memory, base, limit, false, (7U << 20) | (limit + 1));
    CHECK(memory.reads == 1);
    CHECK(invalid.address_low == 0);

    // Native byte offsets are decoded before the limit is enforced.
    memory.native = true;
    (void)Tegra::Texture::ReadTextureDescriptor(memory, base, limit, true, limit);
    CHECK(memory.reads == 2);
    CHECK(memory.last_address == base + limit * sizeof(last));
    const auto native_last =
        Tegra::Texture::ReadTextureDescriptor(memory, base, limit, true, limit * 32);
    CHECK(memory.reads == 3);
    CHECK(memory.last_address == base + limit * sizeof(native_last));
    (void)Tegra::Texture::ReadTextureDescriptor(memory, base, limit, false,
                                                (7U << 20) | (limit * 32));
    CHECK(memory.reads == 4);
    CHECK(memory.last_address == base + limit * sizeof(native_last));
    const auto native_invalid =
        Tegra::Texture::ReadTextureDescriptor(memory, base, limit, true, (limit + 1) * 32);
    CHECK(memory.reads == 4);
    CHECK(native_invalid.address_low == 0);

    // The same offset is not decoded on legacy tiling, and a non-aligned native offset is invalid.
    memory.native = false;
    (void)Tegra::Texture::ReadTextureDescriptor(memory, base, limit, true, limit * 32);
    memory.native = true;
    (void)Tegra::Texture::ReadTextureDescriptor(memory, base, limit, true, limit * 32 + 1);
    CHECK(memory.reads == 4);
}

TEST_CASE("Empty and out-of-bounds texture descriptors compile as null 2D textures",
          "[video_core][texture][empty_texture_descriptor]") {
    struct CustomMemory {
        Tegra::Texture::TICEntry stored{};

        bool UsesNativeTiling() const {
            return false;
        }
        void ReadBlock(GPUVAddr, void* output, size_t size) const {
            std::memcpy(output, &stored, size);
        }
    } memory;

    const auto empty_entry = Tegra::Texture::ReadTextureDescriptor(memory, 0x1000, 5, false, 0);
    CHECK(empty_entry.texture_type.Value() == Tegra::Texture::TextureType::Texture2D);
    CHECK(empty_entry.format.Value() == Tegra::Texture::TextureFormat::A8B8G8R8);
    CHECK(empty_entry.r_type.Value() == Tegra::Texture::ComponentType::UNORM);
    CHECK(empty_entry.g_type.Value() == Tegra::Texture::ComponentType::UNORM);
    CHECK(empty_entry.b_type.Value() == Tegra::Texture::ComponentType::UNORM);
    CHECK(empty_entry.a_type.Value() == Tegra::Texture::ComponentType::UNORM);
    CHECK(empty_entry.normalized_coords.Value() == 1);
    CHECK(empty_entry.address_low == 0);

    const auto oob_entry = Tegra::Texture::ReadTextureDescriptor(memory, 0x1000, 5, false, 6);
    CHECK(oob_entry.texture_type.Value() == Tegra::Texture::TextureType::Texture2D);
    CHECK(oob_entry.format.Value() == Tegra::Texture::TextureFormat::A8B8G8R8);
    CHECK(oob_entry.normalized_coords.Value() == 1);

    memory.stored.format.Assign(Tegra::Texture::TextureFormat::A8B8G8R8);
    memory.stored.texture_type.Assign(Tegra::Texture::TextureType::Texture1D);
    const auto real_1d = Tegra::Texture::ReadTextureDescriptor(memory, 0x1000, 5, false, 0);
    CHECK(real_1d.texture_type.Value() == Tegra::Texture::TextureType::Texture1D);
    CHECK(real_1d.format.Value() == Tegra::Texture::TextureFormat::A8B8G8R8);
}
