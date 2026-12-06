// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <unordered_map>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#define SPV_ENABLE_UTILITY_CODE
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/profile.h"
#include "tests/video_core/shader_test_environment.h"

namespace {
using namespace Shader;

// Every texture reads as an integer format, as an out-of-range TIC entry did in Ocarina of Time.
class IntegerTextureEnvironment final : public Tests::FakeEnvironment {
public:
    u32 ReadCbufValue(u32 index, u32 offset) override {
        REQUIRE(index == 2);
        REQUIRE(offset == 0x520);
        return 0x1234;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::R16G16_UINT;
    }
    bool IsTexturePixelFormatInteger(u32) override { return true; }
    u32 TextureBoundBuffer() const override { return 2; }
};
} // Anonymous namespace

// OpImageSampleDref* needs a float sampled type: an integer one is invalid SPIR-V, and RADV's
// spirv_to_nir failed on it and crashed the pipeline build.
TEST_CASE("Depth-compare texture descriptors stay float on an integer texture format",
          "[video_core][texture]") {
    IntegerTextureEnvironment env;
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    IR::IREmitter ir{block};
    const IR::Value coords{ir.CompositeConstruct(ir.Imm32(0.5f), ir.Imm32(0.5f))};
    IR::TextureInstInfo info{};
    info.type.Assign(TextureType::Color2D);
    info.is_depth.Assign(1);
    (void)ir.ImageSampleDrefImplicitLod(ir.Imm32(0x520U), coords, ir.Imm32(0.5f), {}, {}, {},
                                        info);
    info.is_depth.Assign(0);
    (void)ir.ImageSampleImplicitLod(ir.Imm32(0x520U), coords, {}, {}, {}, info);

    HostTranslateInfo host_info;
    host_info.ApplyDescriptorLimitPolicy();
    Optimization::TexturePass(env, program, host_info);
    const auto& descriptors = program.info.texture_descriptors;
    REQUIRE(descriptors.size() == 2);
    for (const auto& descriptor : descriptors) {
        REQUIRE(descriptor.is_integer == !descriptor.is_depth);
    }
}

TEST_CASE("SPIR-V depth-compare image types use float sampled type even when integer is set",
          "[video_core][texture][spirv_depth_type]") {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = Stage::Fragment;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.info.texture_descriptors.push_back(TextureDescriptor{
        .type = TextureType::Color2D,
        .is_depth = true,
        .is_multisample = false,
        .is_integer = true,
        .has_secondary = false,
        .cbuf_index = 2,
        .cbuf_offset = 0x100,
        .shift_left = 0,
        .secondary_cbuf_index = 0,
        .secondary_cbuf_offset = 0,
        .secondary_shift_left = 0,
        .count = 1,
        .size_shift = 0,
    });
    program.info.texture_descriptors.push_back(TextureDescriptor{
        .type = TextureType::Color2D,
        .is_depth = false,
        .is_multisample = false,
        .is_integer = true,
        .has_secondary = false,
        .cbuf_index = 2,
        .cbuf_offset = 0x104,
        .shift_left = 0,
        .secondary_cbuf_index = 0,
        .secondary_cbuf_offset = 0,
        .secondary_shift_left = 0,
        .count = 1,
        .size_shift = 0,
    });
    program.info.texture_descriptors.push_back(TextureDescriptor{
        .type = TextureType::Color2D,
        .is_depth = false,
        .is_multisample = false,
        .is_integer = false,
        .has_secondary = false,
        .cbuf_index = 2,
        .cbuf_offset = 0x108,
        .shift_left = 0,
        .secondary_cbuf_index = 0,
        .secondary_cbuf_offset = 0,
        .secondary_shift_left = 0,
        .count = 1,
        .size_shift = 0,
    });

    const Profile profile{};
    const RuntimeInfo runtime_info{};
    Backend::Bindings bindings{};
    const std::vector<u32> code = Backend::SPIRV::EmitSPIRV(profile, runtime_info, program, bindings);

    std::unordered_map<u32, spv::Op> scalar_type_op;
    size_t depth_images = 0;
    size_t non_depth_int_images = 0;
    size_t non_depth_float_images = 0;
    for (size_t offset = 5; offset < code.size();) {
        const u32 count = code[offset] >> 16;
        REQUIRE(count != 0);
        const auto op = static_cast<spv::Op>(code[offset] & 0xffffU);
        if (op == spv::Op::OpTypeFloat || op == spv::Op::OpTypeInt) {
            scalar_type_op[code[offset + 1]] = op;
        } else if (op == spv::Op::OpTypeImage) {
            REQUIRE(count >= 9);
            const u32 sampled_type = code[offset + 2];
            const u32 depth = code[offset + 4];
            REQUIRE(scalar_type_op.contains(sampled_type));
            if (depth == 1) {
                ++depth_images;
                CHECK(scalar_type_op.at(sampled_type) == spv::Op::OpTypeFloat);
            } else if (scalar_type_op.at(sampled_type) == spv::Op::OpTypeInt) {
                ++non_depth_int_images;
            } else {
                ++non_depth_float_images;
            }
        }
        offset += count;
    }
    CHECK(depth_images == 1);
    CHECK(non_depth_int_images == 1);
    CHECK(non_depth_float_images == 1);
}
