// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <memory>
#include <mutex>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/nx2_gsv.h"

namespace {

using Service::Nx2CheckedDecoderPool;

std::array<u32, 16> Preference(u32 code, u32 width, u32 height) {
    std::array<u32, 16> preference{};
    preference[1] = code;
    preference[2] = (width - 1) | ((height - 1) << 16);
    return preference;
}

}

TEST_CASE("A video's decoder image pool keeps its layout", "[nx2_gsv][nx2_decoder_pool]") {
    const auto preference = Preference(4, 1920, 1080);
    const auto checked = Nx2CheckedDecoderPool(preference.data(), 8);
    REQUIRE(checked);
    CHECK(checked->width == 1920);
    CHECK(checked->height == 1080);
    CHECK(checked->size == 1920 * 1152 + 1920 * 640);
}

TEST_CASE("A decoder image pool past its limits is refused", "[nx2_gsv][nx2_decoder_pool]") {
    constexpr u32 MaxDimension = Service::Nx2MaxDecoderImageDimension;
    using Service::Nx2MaxDecoderImages;
    CHECK_FALSE(Nx2CheckedDecoderPool(Preference(2, 65536, 65536).data(), 1));
    CHECK_FALSE(Nx2CheckedDecoderPool(Preference(2, MaxDimension + 1, 16).data(), 1));
    CHECK_FALSE(Nx2CheckedDecoderPool(Preference(4, 16, MaxDimension + 1).data(), 1));
    CHECK(Nx2CheckedDecoderPool(Preference(4, 1920, 1080).data(), Nx2MaxDecoderImages));
    CHECK_FALSE(Nx2CheckedDecoderPool(Preference(4, 1920, 1080).data(), Nx2MaxDecoderImages + 1));
    CHECK_FALSE(Nx2CheckedDecoderPool(Preference(4, 1920, 1080).data(), 0xFFFFFFFF));
    const auto largest = Preference(2, MaxDimension, MaxDimension);
    CHECK(Nx2CheckedDecoderPool(largest.data(), 8));
    CHECK_FALSE(Nx2CheckedDecoderPool(largest.data(), 9));
}

TEST_CASE("Image ids are taken without wrapping", "[nx2_gsv][nx2_decoder_pool]") {
    Service::Nx2NativeObjects objects;
    CHECK(objects.TakeImageIds(0) == std::nullopt);
    CHECK(objects.TakeImageIds(3) == 1U);
    CHECK(objects.next_image == 4);
    objects.next_image = 0xFFFFFFF0;
    CHECK(objects.TakeImageIds(0x10) == std::nullopt);
    CHECK(objects.next_image == 0xFFFFFFF0);
    CHECK(objects.TakeImageIds(0xF) == 0xFFFFFFF0U);
    CHECK(objects.next_image == 0xFFFFFFFF);
    CHECK(objects.TakeImageIds(1) == std::nullopt);
}

TEST_CASE("Memory ids are taken without wrapping", "[nx2_gsv][nx2_decoder_pool]") {
    Service::Nx2NativeObjects objects;
    CHECK(objects.TakeMemoryId() == 1U);
    CHECK(objects.TakeMemoryId() == 2U);
    objects.next_memory = 0xFFFFFFFE;
    CHECK(objects.TakeMemoryId() == 0xFFFFFFFEU);
    CHECK(objects.TakeMemoryId() == std::nullopt);
    CHECK(objects.next_memory == 0xFFFFFFFF);
}

TEST_CASE("Only an existing image of another kind is refused decoded frames",
          "[nx2_gsv][nx2_decoder_pool]") {
    Service::Nx2NativeObjects objects;
    auto& decoder = objects.images[1];
    decoder.decoder = true;
    decoder.decoder_mutex = std::make_shared<std::mutex>();
    objects.images[2];
    auto& marked = objects.images[3];
    marked.decoder = true;
    CHECK_FALSE(objects.IsOtherImage(1));
    CHECK(objects.IsOtherImage(2));
    CHECK(objects.IsOtherImage(3));
    CHECK_FALSE(objects.IsOtherImage(4));
    CHECK(objects.DecoderMutex(1) == decoder.decoder_mutex);
    CHECK(objects.DecoderMutex(2) == nullptr);
    CHECK(objects.DecoderMutex(3) == nullptr);
    CHECK(objects.DecoderMutex(4) == nullptr);
}

TEST_CASE("A decoder image is written only within its memory", "[nx2_gsv][nx2_decoder_pool]") {
    using Service::Nx2NativeObjects;
    const Nx2NativeObjects::Memory memory{.size = 0x10000};
    CHECK(Nx2NativeObjects::Holds(memory, 0, 0x10000));
    CHECK(Nx2NativeObjects::Holds(memory, 0x8000, 0x8000));
    CHECK_FALSE(Nx2NativeObjects::Holds(memory, 0x8000, 0x8001));
    CHECK_FALSE(Nx2NativeObjects::Holds(memory, 0x10001, 0));
    CHECK_FALSE(Nx2NativeObjects::Holds(memory, 0x8000, ~u64{0}));
    CHECK_FALSE(Nx2NativeObjects::Holds(Nx2NativeObjects::Memory{}, 0, 1));
    const Nx2NativeObjects::Memory bound{.size = 0x10000, .bound_size = 0x4000, .bound = true};
    CHECK(Nx2NativeObjects::Holds(bound, 0, 0x4000));
    CHECK_FALSE(Nx2NativeObjects::Holds(bound, 0, 0x4001));
    const Nx2NativeObjects::Memory wide{.size = 0x4000, .bound_size = 0x10000, .bound = true};
    CHECK_FALSE(Nx2NativeObjects::Holds(wide, 0x2000, 0x2001));
    const Nx2NativeObjects::Memory empty{.size = 0x4000, .bound_size = 0, .bound = true};
    CHECK_FALSE(Nx2NativeObjects::Holds(empty, 0, 1));
    CHECK(Nx2NativeObjects::Limit(bound) == 0x4000);
}
