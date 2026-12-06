// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/host1x_test_process.h"
#include "video_core/gpu.h"
#include "video_core/host1x/ffmpeg.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/vic.h"
#include "video_core/memory_manager.h"
#include "video_core/pte_kind.h"
#include "video_core/renderer_null/null_rasterizer.h"

namespace {

constexpr DAddr DevBase = 0x10000;
constexpr u64 GpuBase = 0x10000;
constexpr u64 ConfigOffset = 0x0;
constexpr u64 LumaOutOffset = 0x800;
constexpr u64 ChromaOutOffset = 0xC00;
constexpr u64 SlotLumaAddr = 0x20000;
constexpr s32 TestNvdecFd = 3;

std::shared_ptr<FFmpeg::Frame> MakeSolidYuv420Frame(int width, int height, u8 y_val, u8 u_val,
                                                    u8 v_val) {
    auto frame = std::make_shared<FFmpeg::Frame>();
    AVFrame* raw = frame->GetFrame();
    raw->format = AV_PIX_FMT_YUV420P;
    raw->width = width;
    raw->height = height;
    REQUIRE(av_frame_get_buffer(raw, 16) == 0);
    for (int r = 0; r < height; ++r) {
        std::memset(raw->data[0] + r * raw->linesize[0], y_val, static_cast<size_t>(width));
    }
    const int cw = (width + 1) / 2;
    const int ch = (height + 1) / 2;
    for (int r = 0; r < ch; ++r) {
        std::memset(raw->data[1] + r * raw->linesize[1], u_val, static_cast<size_t>(cw));
        std::memset(raw->data[2] + r * raw->linesize[2], v_val, static_cast<size_t>(cw));
    }
    return frame;
}

void RunVic(Tegra::Host1x::Vic& vic, u8* page, const Tegra::Host1x::ConfigStruct& config) {
    std::memcpy(page + ConfigOffset, &config, sizeof(config));
    vic.ProcessMethod(offsetof(Tegra::Host1x::VicRegisters, surfaces) / sizeof(u32),
                      static_cast<u32>(SlotLumaAddr >> 8));
    vic.ProcessMethod(
        static_cast<u32>(Tegra::Host1x::Vic::Method::SetConfigStructOffset) / sizeof(u32),
        static_cast<u32>((GpuBase + ConfigOffset) >> 8));
    vic.ProcessMethod(
        static_cast<u32>(Tegra::Host1x::Vic::Method::SetOutputSurfaceLumaOffset) / sizeof(u32),
        static_cast<u32>((GpuBase + LumaOutOffset) >> 8));
    vic.ProcessMethod(
        static_cast<u32>(Tegra::Host1x::Vic::Method::SetOutputSurfaceChromaOffset) / sizeof(u32),
        static_cast<u32>((GpuBase + ChromaOutOffset) >> 8));
    vic.ProcessMethod(static_cast<u32>(Tegra::Host1x::Vic::Method::Execute) / sizeof(u32), 0);
}

Tegra::Host1x::ConfigStruct MakePitchN420Config(u32 width, u32 height, u32 chroma_w, u32 chroma_h) {
    Tegra::Host1x::ConfigStruct cfg{};
    cfg.output_config.target_rect_left.Assign(0);
    cfg.output_config.target_rect_right.Assign(width - 1);
    cfg.output_config.target_rect_top.Assign(0);
    cfg.output_config.target_rect_bottom.Assign(height - 1);
    cfg.output_surface_config.out_pixel_format.Assign(Tegra::Host1x::VideoPixelFormat::Y8__V8U8_N420);
    cfg.output_surface_config.out_block_kind.Assign(Tegra::Host1x::BlkKind::Pitch);
    cfg.output_surface_config.out_surface_width.Assign(width - 1);
    cfg.output_surface_config.out_surface_height.Assign(height - 1);
    cfg.output_surface_config.out_luma_width.Assign(width - 1);
    cfg.output_surface_config.out_luma_height.Assign(height - 1);
    cfg.output_surface_config.out_chroma_width.Assign(chroma_w - 1);
    cfg.output_surface_config.out_chroma_height.Assign(chroma_h - 1);

    auto& slot = cfg.slot_structs[0];
    slot.config.slot_enable.Assign(1);
    slot.config.frame_format.Assign(Tegra::Host1x::DxvhadFrameFormat::Progressive);
    slot.config.source_rect_left.Assign(0);
    slot.config.source_rect_right.Assign(width - 1);
    slot.config.source_rect_top.Assign(0);
    slot.config.source_rect_bottom.Assign(height - 1);
    slot.config.dest_rect_left.Assign(0);
    slot.config.dest_rect_right.Assign(width - 1);
    slot.config.dest_rect_top.Assign(0);
    slot.config.dest_rect_bottom.Assign(height - 1);
    slot.surface_config.slot_surface_width.Assign(width - 1);
    slot.surface_config.slot_surface_height.Assign(height - 1);
    return cfg;
}

}

TEST_CASE("Vic writes chroma only within the chroma plane dimensions",
          "[video_core][vic_execute][vic_chroma_bounds]") {
    ScopedSystemTestContext env;
    const auto prev_nvdec = Settings::values.nvdec_emulation.GetValue();
    Settings::values.nvdec_emulation.SetValue(Settings::NvdecEmulation::Cpu);
    SCOPE_EXIT {
        Settings::values.nvdec_emulation.SetValue(prev_nvdec);
    };
    Core::System system;
    system.Initialize();
    Tests::Host1xTestProcess process{system};
    system.InitializeHost1x();
    Tegra::GPU gpu(system, false, false);
    Null::RasterizerNull rasterizer(gpu);
    auto& host1x = system.Host1x();
    host1x.MemoryManager().BindInterface(&rasterizer);
    host1x.gmmu_manager.BindRasterizer(&rasterizer);
    const auto asid = host1x.MemoryManager().RegisterProcess(&process.Memory());
    host1x.MemoryManager().Map(DevBase, Tests::Host1xTestProcess::PageAddress, 0x1000, asid);
    host1x.gmmu_manager.Map(GpuBase, DevBase, 0x1000, Tegra::PTEKind::PITCH, true);

    host1x.frame_queue.Open(TestNvdecFd);
    host1x.frame_queue.PushPresentOrder(TestNvdecFd, SlotLumaAddr,
                                        MakeSolidYuv420Frame(16, 4, 0x80, 0x60, 0xA0));
    std::memset(process.Page() + ChromaOutOffset, 0xCC, 64);

    Tegra::Host1x::Vic vic{host1x, 1, 0};
    auto cfg = MakePitchN420Config(16, 4, 4, 2);
    RunVic(vic, process.Page(), cfg);

    const u8* chroma = process.Page() + ChromaOutOffset;
    CHECK(chroma[0] == 0x60);
    CHECK(chroma[1] == 0xA0);
    CHECK(chroma[6] == 0x60);
    CHECK(chroma[7] == 0xA0);
    for (size_t x = 8; x < 16; ++x) {
        CHECK(chroma[x] == 0x00);
    }
}

TEST_CASE("Vic does not write past odd luma widths",
          "[video_core][vic_execute][vic_odd_width]") {
    ScopedSystemTestContext env;
    const auto prev_nvdec = Settings::values.nvdec_emulation.GetValue();
    Settings::values.nvdec_emulation.SetValue(Settings::NvdecEmulation::Cpu);
    SCOPE_EXIT {
        Settings::values.nvdec_emulation.SetValue(prev_nvdec);
    };
    Core::System system;
    system.Initialize();
    Tests::Host1xTestProcess process{system};
    system.InitializeHost1x();
    Tegra::GPU gpu(system, false, false);
    Null::RasterizerNull rasterizer(gpu);
    auto& host1x = system.Host1x();
    host1x.MemoryManager().BindInterface(&rasterizer);
    host1x.gmmu_manager.BindRasterizer(&rasterizer);
    const auto asid = host1x.MemoryManager().RegisterProcess(&process.Memory());
    host1x.MemoryManager().Map(DevBase, Tests::Host1xTestProcess::PageAddress, 0x1000, asid);
    host1x.gmmu_manager.Map(GpuBase, DevBase, 0x1000, Tegra::PTEKind::PITCH, true);

    host1x.frame_queue.Open(TestNvdecFd);
    host1x.frame_queue.PushPresentOrder(TestNvdecFd, SlotLumaAddr,
                                        MakeSolidYuv420Frame(15, 2, 0x90, 0x50, 0x70));
    std::memset(process.Page() + LumaOutOffset, 0xCC, 64);

    Tegra::Host1x::Vic vic{host1x, 1, 0};
    auto cfg = MakePitchN420Config(15, 2, 8, 1);
    RunVic(vic, process.Page(), cfg);

    const u8* luma = process.Page() + LumaOutOffset;
    CHECK(luma[0] == 0x90);
    CHECK(luma[14] == 0x90);
    CHECK(luma[15] == 0x00);
}

TEST_CASE("Vic caps oversized surface dimensions and skips writing guest memory",
          "[video_core][vic_execute][vic_surface_cap]") {
    ScopedSystemTestContext env;
    const auto prev_nvdec = Settings::values.nvdec_emulation.GetValue();
    Settings::values.nvdec_emulation.SetValue(Settings::NvdecEmulation::Off);
    SCOPE_EXIT {
        Settings::values.nvdec_emulation.SetValue(prev_nvdec);
    };
    Core::System system;
    system.Initialize();
    Tests::Host1xTestProcess process{system};
    system.InitializeHost1x();
    Tegra::GPU gpu(system, false, false);
    Null::RasterizerNull rasterizer(gpu);
    auto& host1x = system.Host1x();
    host1x.MemoryManager().BindInterface(&rasterizer);
    host1x.gmmu_manager.BindRasterizer(&rasterizer);
    const auto asid = host1x.MemoryManager().RegisterProcess(&process.Memory());
    host1x.MemoryManager().Map(DevBase, Tests::Host1xTestProcess::PageAddress, 0x1000, asid);
    host1x.gmmu_manager.Map(GpuBase, DevBase, 0x1000, Tegra::PTEKind::PITCH, true);

    std::memset(process.Page() + LumaOutOffset, 0xCC, 64);

    Tegra::Host1x::Vic vic{host1x, 1, 0};
    Tegra::Host1x::ConfigStruct cfg{};
    cfg.output_surface_config.out_pixel_format.Assign(Tegra::Host1x::VideoPixelFormat::Y8__V8U8_N420);
    cfg.output_surface_config.out_block_kind.Assign(Tegra::Host1x::BlkKind::Pitch);
    cfg.output_surface_config.out_surface_width.Assign(4096);
    cfg.output_surface_config.out_surface_height.Assign(0);
    cfg.output_surface_config.out_luma_width.Assign(15);
    cfg.output_surface_config.out_luma_height.Assign(1);
    cfg.output_surface_config.out_chroma_width.Assign(7);
    cfg.output_surface_config.out_chroma_height.Assign(0);

    RunVic(vic, process.Page(), cfg);
    CHECK(process.Page()[LumaOutOffset] == 0xCC);
}
