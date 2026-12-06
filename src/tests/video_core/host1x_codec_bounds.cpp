// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <bit>
#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/host1x_test_process.h"
#include "video_core/gpu.h"
#include "video_core/host1x/codecs/h264.h"
#include "video_core/host1x/codecs/vp9.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/nvdec_common.h"
#include "video_core/memory_manager.h"
#include "video_core/pte_kind.h"
#include "video_core/renderer_null/null_rasterizer.h"

namespace {

Tegra::Host1x::NvdecCommon::Offset MakeNvdecOffset(u64 address) {
    return std::bit_cast<Tegra::Host1x::NvdecCommon::Offset>(address >> 8);
}

Tegra::Decoders::Offset MakeCodecOffset(u32 address) {
    return std::bit_cast<Tegra::Decoders::Offset>(address >> 8);
}

}

TEST_CASE("H264 validates picture index before indexing surface offsets",
          "[video_core][host1x_codecs][h264_bounds]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    Tests::Host1xTestProcess process{system};
    system.InitializeHost1x();
    Tegra::GPU gpu(system, false, false);
    Null::RasterizerNull rasterizer(gpu);

    auto& host1x = system.Host1x();
    host1x.MemoryManager().BindInterface(&rasterizer);
    host1x.gmmu_manager.BindRasterizer(&rasterizer);
    constexpr DAddr dev_addr = 0x10000;
    constexpr u64 pic_gpu_addr = 0x10000;
    const auto asid = host1x.MemoryManager().RegisterProcess(&process.Memory());
    host1x.MemoryManager().Map(dev_addr, Tests::Host1xTestProcess::PageAddress, 0x1000, asid);
    host1x.gmmu_manager.Map(pic_gpu_addr, dev_addr, 0x1000, Tegra::PTEKind::PITCH, true);

    Tegra::Host1x::NvdecCommon::NvdecRegisters regs{};
    regs.picture_info_offset = MakeNvdecOffset(pic_gpu_addr);
    regs.surface_luma_offsets[16] = MakeNvdecOffset(0x20000);
    regs.surface_chroma_offsets[16] = MakeNvdecOffset(0x30000);

    Tegra::Decoders::H264 h264{host1x, regs, 0};

    Tegra::Decoders::H264DecoderContext ctx{};
    ctx.h264_parameter_set.luma_frame_offset = MakeCodecOffset(0x100);
    ctx.h264_parameter_set.chroma_frame_offset = MakeCodecOffset(0x200);
    ctx.h264_parameter_set.luma_top_offset = MakeCodecOffset(0x300);
    ctx.h264_parameter_set.luma_bot_offset = MakeCodecOffset(0x400);
    ctx.h264_parameter_set.chroma_top_offset = MakeCodecOffset(0x500);
    ctx.h264_parameter_set.chroma_bot_offset = MakeCodecOffset(0x600);

    ctx.h264_parameter_set.curr_pic_idx.Assign(16);
    std::memcpy(process.Page(), &ctx, sizeof(ctx));
    (void)h264.ComposeFrame();
    CHECK(h264.ValidPictureIndex());
    CHECK(h264.GetProgressiveOffsets() == std::tuple<u64, u64>{0x20100, 0x30200});
    CHECK(h264.GetInterlacedOffsets() ==
          std::tuple<u64, u64, u64, u64>{0x20300, 0x20400, 0x30500, 0x30600});

    for (const u64 bad_idx : {17ULL, 127ULL}) {
        ctx.h264_parameter_set.curr_pic_idx.Assign(bad_idx);
        ctx.h264_parameter_set.frame_number.Assign(1);
        std::memcpy(process.Page(), &ctx, sizeof(ctx));
        (void)h264.ComposeFrame();
        CHECK_FALSE(h264.ValidPictureIndex());
        CHECK(h264.GetProgressiveOffsets() == std::tuple<u64, u64>{0, 0});
        CHECK(h264.GetInterlacedOffsets() == std::tuple<u64, u64, u64, u64>{0, 0, 0, 0});
    }
}

TEST_CASE("VP9 rejects guest bitstream ranges outside the GPU address space",
          "[video_core][host1x_codecs][vp9_bounds]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    Tests::Host1xTestProcess process{system};
    system.InitializeHost1x();
    Tegra::GPU gpu(system, false, false);
    Null::RasterizerNull rasterizer(gpu);

    auto& host1x = system.Host1x();
    host1x.MemoryManager().BindInterface(&rasterizer);
    host1x.gmmu_manager.BindRasterizer(&rasterizer);
    constexpr DAddr dev_addr = 0x10000;
    constexpr u64 pic_gpu_addr = 0x10000;
    constexpr u64 prob_gpu_addr = 0x12000;
    constexpr u64 stream_gpu_addr = 0x14000;
    const auto asid = host1x.MemoryManager().RegisterProcess(&process.Memory());
    host1x.MemoryManager().Map(dev_addr, Tests::Host1xTestProcess::PageAddress, 0x1000, asid);
    host1x.gmmu_manager.Map(pic_gpu_addr, dev_addr, 0x1000, Tegra::PTEKind::PITCH, true);
    host1x.gmmu_manager.Map(prob_gpu_addr, dev_addr, 0x1000, Tegra::PTEKind::PITCH, true);
    host1x.gmmu_manager.Map(stream_gpu_addr, dev_addr, 0x1000, Tegra::PTEKind::PITCH, true);

    Tegra::Host1x::NvdecCommon::NvdecRegisters regs{};
    regs.picture_info_offset = MakeNvdecOffset(pic_gpu_addr);
    regs.vp9_prob_tab_buffer_offset = MakeNvdecOffset(prob_gpu_addr);
    regs.frame_bitstream_offset = MakeNvdecOffset((1ULL << 32) - 0x100);

    Tegra::Decoders::PictureInfo pic{};
    pic.bitstream_size = 0x200;
    pic.current_frame_size = {16, 16};
    std::memcpy(process.Page(), &pic, sizeof(pic));

    Tegra::Decoders::VP9 vp9{host1x, regs, 0};
    CHECK(vp9.ComposeFrame().empty());

    regs.frame_bitstream_offset = MakeNvdecOffset(stream_gpu_addr);
    pic.bitstream_size = 16;
    std::memcpy(process.Page(), &pic, sizeof(pic));
    CHECK_FALSE(vp9.ComposeFrame().empty());
}
