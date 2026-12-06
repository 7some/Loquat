// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <deque>
#include <random>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/address_space.h"

namespace {
using Allocator = Common::FlatAllocator<u32, 0, 32>;

TEST_CASE("FlatAllocator hands out consecutive ranges", "[common][flat_allocator]") {
    Allocator allocator{0x10, 0x1000};
    CHECK(allocator.Allocate(0x10) == 0x10);
    CHECK(allocator.Allocate(0x20) == 0x20);
    CHECK(allocator.Allocate(0x8) == 0x40);
}

TEST_CASE("FlatAllocator does not overlap a fixed range ahead of its linear end",
          "[common][flat_allocator]") {
    Allocator allocator{0x10, 0x1000};
    REQUIRE(allocator.Allocate(0x10) == 0x10);
    allocator.AllocateFixed(0x28, 0x8); // a guest's fixed reservation inside the next range
    CHECK(allocator.Allocate(0x10) == 0x30);
    CHECK(allocator.Allocate(0x4) == 0x40);
}

TEST_CASE("FlatAllocator does not overlap a fixed range starting at its linear end",
          "[common][flat_allocator]") {
    Allocator allocator{0x10, 0x1000};
    REQUIRE(allocator.Allocate(0x10) == 0x10);
    allocator.AllocateFixed(0x20, 0x8);
    const auto pending = allocator.Reserve(0x4);
    CHECK(pending.address == 0x28);
    allocator.CancelAllocation(pending);
    CHECK(allocator.Allocate(0x4) == 0x28);
    CHECK(allocator.Allocate(0x4) == 0x2C);
}

TEST_CASE("FlatAllocator uses the free tail behind several fixed ranges",
          "[common][flat_allocator]") {
    Allocator allocator{0x10, 0x1000};
    REQUIRE(allocator.Allocate(0x10) == 0x10);
    allocator.AllocateFixed(0x24, 0x4);
    allocator.AllocateFixed(0x30, 0x4);
    CHECK(allocator.Allocate(0x20) == 0x34);
}

TEST_CASE("FlatAllocator skips a free gap too small for the request",
          "[common][flat_allocator]") {
    Allocator allocator{0x10, 0x1000};
    REQUIRE(allocator.Allocate(0x10) == 0x10);
    allocator.AllocateFixed(0x24, 0x8);
    allocator.AllocateFixed(0x34, 0x4);
    CHECK(allocator.Allocate(0x10) == 0x38);
}

TEST_CASE("FlatAllocator does not take a large fixed range", "[common][flat_allocator]") {
    Allocator allocator{0x10, 0x1000};
    REQUIRE(allocator.Allocate(0x10) == 0x10);
    allocator.AllocateFixed(0x28, 0x18);
    CHECK(allocator.Allocate(0x10) == 0x40);
}

TEST_CASE("FlatAllocator takes a free gap between fixed ranges", "[common][flat_allocator]") {
    Allocator allocator{0x10, 0x1000};
    REQUIRE(allocator.Allocate(0x10) == 0x10);
    allocator.AllocateFixed(0x24, 0x4);
    allocator.AllocateFixed(0x40, 0x4);
    CHECK(allocator.Allocate(0x10) == 0x28);
}

TEST_CASE("FlatAllocator reports a full address space", "[common][flat_allocator]") {
    Allocator allocator{0x10, 0x40};
    REQUIRE(allocator.Allocate(0x30) == 0x10);
    CHECK(allocator.Allocate(0x10) == 0);
}

TEST_CASE("FlatAllocator reuses a cancelled reservation between two live allocations",
          "[common][flat_allocator]") {
    Allocator allocator{0x10, 0x50};
    REQUIRE(allocator.Allocate(0x10) == 0x10);
    const auto pending = allocator.Reserve(0x10);
    REQUIRE(pending.address == 0x20);
    REQUIRE(allocator.Allocate(0x10) == 0x30);
    allocator.CancelAllocation(pending);
    REQUIRE(allocator.Allocate(0x10) == 0x40);
    CHECK(allocator.Allocate(0x10) == 0x20);
    CHECK(allocator.Allocate(0x10) == 0);
}

TEST_CASE("FlatAllocator rolls back linear cursor when freeing the newest allocation",
          "[common][flat_allocator][flat_allocator_328]") {
    Allocator allocator{0x10, 0x100};
    REQUIRE(allocator.Allocate(0x10) == 0x10);
    const u32 newest = allocator.Allocate(0x10);
    REQUIRE(newest == 0x20);
    allocator.Free(newest, 0x10);
    CHECK(allocator.Allocate(0x10) == 0x20);
}

TEST_CASE("FlatAllocator updates linear cursor after wrap-around",
          "[common][flat_allocator][flat_allocator_328]") {
    Allocator allocator{0x10, 0x50};
    REQUIRE(allocator.Allocate(0x10) == 0x10);
    REQUIRE(allocator.Allocate(0x10) == 0x20);
    REQUIRE(allocator.Allocate(0x10) == 0x30);
    REQUIRE(allocator.Allocate(0x10) == 0x40);
    allocator.Free(0x20, 0x10);
    allocator.Free(0x30, 0x10);
    REQUIRE(allocator.Allocate(0x10) == 0x20);
    allocator.Free(0x10, 0x10);
    CHECK(allocator.Allocate(0x10) == 0x30);
    CHECK(allocator.Allocate(0x10) == 0x10);
    CHECK(allocator.Allocate(0x10) == 0);
}

TEST_CASE("FlatAllocator buffers freed oldest first give all space back",
          "[common][flat_allocator][flat_allocator_328]") {
    constexpr u32 BigPagesStart = 0x20000;
    constexpr u32 BigPagesEnd = 0xE0000;
    Allocator allocator{BigPagesStart, BigPagesEnd};
    std::vector<bool> used(BigPagesEnd);
    std::deque<std::pair<u32, u32>> live;
    const u32 streamed_pages = (BigPagesEnd - BigPagesStart) * 4;
    for (u32 pages = 0, size = 1; pages < streamed_pages; pages += size, size = size % 3 + 1) {
        const u32 offset = allocator.Allocate(size);
        REQUIRE(offset >= BigPagesStart);
        REQUIRE(offset + size <= BigPagesEnd);
        for (u32 page = offset; page < offset + size; ++page) {
            REQUIRE_FALSE(used[page]);
            used[page] = true;
        }
        live.emplace_back(offset, size);
        if (live.size() > 64) {
            const auto [oldest, oldest_size] = live.front();
            allocator.Free(oldest, oldest_size);
            for (u32 page = oldest; page < oldest + oldest_size; ++page) {
                used[page] = false;
            }
            live.pop_front();
        }
    }
    const u32 large = allocator.Allocate(0x200);
    CHECK(large != 0);
    allocator.Free(large, 0x200);
    for (const auto& [offset, size] : live) {
        allocator.Free(offset, size);
    }
    CHECK(allocator.Allocate(BigPagesEnd - BigPagesStart) == BigPagesStart);
}

TEST_CASE("FlatAllocator skips fixed blocks in front of requests and reports overflow",
          "[common][flat_allocator][flat_allocator_328]") {
    Allocator allocator{0x10, 0x1000};
    REQUIRE(allocator.Allocate(0x8) == 0x10);
    allocator.AllocateFixed(0x28, 0x8);
    CHECK(allocator.Allocate(0x20) == 0x30);
    allocator.AllocateFixed(0x100, 0x8);
    CHECK(allocator.Allocate(0x100) == 0x108);
    CHECK(allocator.Allocate(0x10) == 0x208);
    CHECK(allocator.Allocate(0x1000) == 0);
}

TEST_CASE("FlatAllocator random allocations never overlap and all space comes back",
          "[common][flat_allocator][flat_allocator_328]") {
    constexpr u32 Start = 0x10;
    constexpr u32 End = 0x1000;
    Allocator allocator{Start, End};
    std::vector<bool> used(End);
    std::vector<std::pair<u32, u32>> live;
    std::mt19937 rng{1896};
    for (int step = 0; step < 20000; ++step) {
        if (live.empty() || rng() % 2 == 0) {
            const u32 size = rng() % 32 + 1;
            const u32 offset = allocator.Allocate(size);
            if (offset == 0) {
                continue;
            }
            REQUIRE(offset >= Start);
            REQUIRE(offset + size <= End);
            for (u32 page = offset; page < offset + size; ++page) {
                REQUIRE_FALSE(used[page]);
                used[page] = true;
            }
            live.emplace_back(offset, size);
        } else {
            const size_t index = rng() % live.size();
            const auto [offset, size] = live[index];
            allocator.Free(offset, size);
            for (u32 page = offset; page < offset + size; ++page) {
                used[page] = false;
            }
            live[index] = live.back();
            live.pop_back();
        }
    }
    for (const auto& [offset, size] : live) {
        allocator.Free(offset, size);
    }
    CHECK(allocator.Allocate(End - Start) == Start);
}
} // namespace
