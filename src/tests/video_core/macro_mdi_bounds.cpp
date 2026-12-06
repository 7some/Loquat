// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/macro.h"
#include "video_core/memory_manager.h"
#include "video_core/renderer_null/null_rasterizer.h"

namespace {
class CountingRasterizer final : public Null::RasterizerNull {
public:
    using Null::RasterizerNull::RasterizerNull;

    void Draw(bool is_indexed, u32 instance_count) override {
        ++draw_calls;
        last_indexed = is_indexed;
        last_instance_count = instance_count;
    }

    u32 draw_calls{};
    bool last_indexed{};
    u32 last_instance_count{};
};
}

TEST_CASE("MultiDrawIndexedIndirectCount fallback stops at the end of parameters",
          "[video_core][macro_mdi_bounds]") {
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    Tegra::MaxwellDeviceMemoryManager device(system.DeviceMemory());
    Tegra::GPU gpu(system, false, false);
    CountingRasterizer rasterizer(gpu);
    Tegra::MemoryManager memory(system, device, 32, 1ULL << 31, 16);
    memory.BindRasterizer(&rasterizer);
    Tegra::Engines::Maxwell3D maxwell(memory);
    maxwell.BindRasterizer(&rasterizer);

    Tegra::HLE_MultiDrawIndexedIndirectCount macro;

    SECTION("in-range draws execute unchanged") {
        std::vector<u32> params{
            0, 2, 0, 0, 2,
            3, 1, 0, 10, 20,
            6, 2, 3, 30, 40,
        };
        macro.Fallback(system, maxwell, params);
        CHECK(rasterizer.draw_calls == 2);
        CHECK(rasterizer.last_indexed);
        CHECK(rasterizer.last_instance_count == 2);
    }

    SECTION("draws past the end of parameters are skipped without reading past the span") {
        std::vector<u32> backing(32, 0);
        backing[0] = 0;
        backing[1] = 3;
        backing[2] = 0;
        backing[3] = 0;
        backing[4] = 3;
        backing[5] = 3;
        backing[6] = 1;
        backing[10] = 3;
        backing[11] = 2;
        backing[15] = 3;
        backing[16] = 4;

        macro.Fallback(system, maxwell, std::span<const u32>{backing}.first(10));
        CHECK(rasterizer.draw_calls == 1);
        CHECK(rasterizer.last_instance_count == 1);
    }

    SECTION("exact boundary and non-zero padding are checked") {
        std::vector<u32> backing(40, 0);
        backing[0] = 0;
        backing[1] = 2;
        backing[2] = 0;
        backing[3] = 2;
        backing[4] = 2;
        backing[5] = 3;
        backing[6] = 1;
        backing[12] = 3;
        backing[13] = 5;

        macro.Fallback(system, maxwell, std::span<const u32>{backing}.first(9));
        CHECK(rasterizer.draw_calls == 0);

        macro.Fallback(system, maxwell, std::span<const u32>{backing}.first(16));
        CHECK(rasterizer.draw_calls == 1);
        CHECK(rasterizer.last_instance_count == 1);

        rasterizer.draw_calls = 0;
        macro.Fallback(system, maxwell, std::span<const u32>{backing}.first(17));
        CHECK(rasterizer.draw_calls == 2);
        CHECK(rasterizer.last_instance_count == 5);
    }

    SECTION("truncated header or overflowing stride executes zero draws") {
        std::vector<u32> backing(32, 0);
        backing[0] = 0;
        backing[1] = 2;
        backing[2] = 0;
        backing[3] = 0xFFFFFFFCU;
        backing[4] = 2;
        backing[5] = 3;
        backing[6] = 1;

        macro.Fallback(system, maxwell, std::span<const u32>{backing}.first(4));
        CHECK(rasterizer.draw_calls == 0);

        macro.Fallback(system, maxwell, std::span<const u32>{backing}.first(10));
        CHECK(rasterizer.draw_calls == 1);
    }
}
