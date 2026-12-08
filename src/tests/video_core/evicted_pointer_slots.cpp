// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stop_token>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/stage.h"
#include "video_core/evicted_pointer_slots.h"
#include "video_core/shader_environment.h"

namespace {

using VideoCommon::EvictedPointerSlots;

constexpr u64 SlotKey(u32 index, u32 offset) {
    return (u64{index} << 32) | offset;
}

class SlotEnvironment final : public VideoCommon::GenericEnvironment {
public:
    explicit SlotEnvironment(u32 value_) : value{value_} {
        stage = Shader::Stage::VertexB;
        code = {0x123456789abcdef0, 0xfedcba9876543210};
        cached_lowest = 0;
        cached_highest = sizeof(u64);
    }

    u32 ReadCbufValue(u32, u32) override {
        return value;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }

private:
    u32 value;
};


template <typename T>
void Put(std::vector<char>& out, T value) {
    const auto* bytes = reinterpret_cast<const char*>(&value);
    out.insert(out.end(), bytes, bytes + sizeof(T));
}

std::vector<char> ComputeRecordWithPointers(const std::vector<std::pair<u64, u8>>& pointers) {
    std::vector<char> out;
    Put<u32>(out, 1);
    Put<u64>(out, 16);
    Put<u64>(out, 0);
    Put<u64>(out, 0);
    Put<u64>(out, 0);
    Put<u64>(out, pointers.size());
    Put<u64>(out, 0);
    Put<u32>(out, 0);
    Put<u32>(out, 0);
    Put<u32>(out, ~0U);
    Put<u32>(out, 0x10);
    Put<u32>(out, 0x10);
    Put<u32>(out, 0x18);
    Put<u32>(out, 1);
    Put<u32>(out, static_cast<u32>(Shader::Stage::Compute));
    Put<u64>(out, 0x1111);
    Put<u64>(out, 0x2222);
    for (const auto& [key, value] : pointers) {
        Put<u64>(out, key);
        Put<u8>(out, value);
    }
    for (int i = 0; i < 4; ++i) {
        Put<u32>(out, 1);
    }
    return out;
}

}

TEST_CASE("A re-translation keeps the pointer slots of the pipeline it replaces",
          "[video_core][evicted_pointer_slots]") {
    constexpr u64 Slot = SlotKey(0, 0x690);

    SlotEnvironment fresh{0};
    REQUIRE_FALSE(fresh.IsCbufStorageBufferPointer(0, 0x690));
    REQUIRE(fresh.MappedStoragePointerKeys().empty());

    EvictedPointerSlots evicted;
    EvictedPointerSlots::Slots slots;
    slots[1] = {Slot};
    evicted.Remember(0xabc, slots);
    const auto kept = evicted.Take(0xabc);
    REQUIRE(kept.has_value());

    SlotEnvironment null_slot{0};
    null_slot.KeepStoragePointers((*kept)[1]);
    REQUIRE(null_slot.IsCbufStorageBufferPointer(0, 0x690));
    REQUIRE(null_slot.MappedStoragePointerKeys() == std::vector<u64>{Slot});

    SlotEnvironment unmapped_slot{0xdead0000};
    unmapped_slot.KeepStoragePointers((*kept)[1]);
    REQUIRE(unmapped_slot.IsCbufStorageBufferPointer(0, 0x690));
    REQUIRE(unmapped_slot.MappedStoragePointerKeys() == std::vector<u64>{Slot});
}

TEST_CASE("Evicted pointer slots are taken once and bounded",
          "[video_core][evicted_pointer_slots]") {
    EvictedPointerSlots evicted;
    evicted.Remember(1, {});
    REQUIRE(evicted.Size() == 0);
    REQUIRE_FALSE(evicted.Take(1).has_value());

    EvictedPointerSlots::Slots slots;
    slots[5] = {SlotKey(3, 0x10), SlotKey(4, 0x20)};
    evicted.Remember(2, slots);
    REQUIRE(evicted.Size() == 1);
    const auto taken = evicted.Take(2);
    REQUIRE(taken.has_value());
    REQUIRE((*taken)[5] == slots[5]);
    REQUIRE_FALSE(evicted.Take(2).has_value());
    REQUIRE(evicted.Size() == 0);

    for (u64 hash = 0; hash < EvictedPointerSlots::MaxEntries + 100; ++hash) {
        evicted.Remember(hash, slots);
    }
    REQUIRE(evicted.Size() == EvictedPointerSlots::MaxEntries);
    constexpr u64 NewKey = 1'000'000;
    REQUIRE_FALSE(evicted.Take(NewKey).has_value());
    evicted.Remember(NewKey, slots);
    REQUIRE(evicted.Size() == EvictedPointerSlots::MaxEntries);
    REQUIRE(evicted.Take(NewKey).has_value());
}

TEST_CASE("A cached environment reports only the pointer slots that were mapped",
          "[video_core][evicted_pointer_slots]") {
    constexpr u32 Version = 0x7e570002;
    const auto path = std::filesystem::temp_directory_path() /
                      ("evicted-pointer-slots-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        std::ofstream file{path, std::ios::binary};
        file.write("yuzucach", 8);
        file.write(reinterpret_cast<const char*>(&Version), sizeof(Version));
        const auto record =
            ComputeRecordWithPointers({{SlotKey(0, 0x10), 1}, {SlotKey(0, 0x20), 0},
                                       {SlotKey(3, 0x30), 1}});
        file.write(record.data(), static_cast<std::streamsize>(record.size()));
    }

    std::vector<u64> keys;
    VideoCommon::LoadPipelines(
        std::stop_token{}, path, Version,
        [&keys](std::ifstream&, VideoCommon::FileEnvironment env) {
            keys = env.MappedStoragePointerKeys();
        },
        [](std::ifstream&, std::vector<VideoCommon::FileEnvironment>) {});
    std::error_code ec;
    std::filesystem::remove(path, ec);

    std::ranges::sort(keys);
    REQUIRE(keys == std::vector<u64>{SlotKey(0, 0x10), SlotKey(3, 0x30)});
}
