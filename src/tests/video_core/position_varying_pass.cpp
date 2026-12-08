// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "tests/video_core/shader_test_environment.h"

namespace {
namespace IR = Shader::IR;

class StageEnvironment final : public Tests::FakeEnvironment {
public:
    explicit StageEnvironment(Shader::Stage stage_) { stage = stage_; }
};

struct Pair {
    Shader::ObjectPool<IR::Inst> pool;
    IR::Block vertex_block{pool};
    IR::Block fragment_block{pool};
    IR::Program vertex;
    IR::Program fragment;

    Pair(float position_w, bool smooth = true) {
        vertex.stage = Shader::Stage::VertexB;
        vertex.blocks = {&vertex_block};
        vertex.post_order_blocks = {&vertex_block};
        fragment.stage = Shader::Stage::Fragment;
        fragment.blocks = {&fragment_block};
        fragment.post_order_blocks = {&fragment_block};
        IR::IREmitter vs{vertex_block};
        for (const size_t component : {0, 1, 3}) {
            const float value = component == 3 ? position_w : 0.5f;
            vs.SetAttribute(IR::Attribute::Generic0X + component, vs.Imm32(0.5f), vs.Imm32(0));
            vs.SetAttribute(IR::Attribute::PositionX + component, vs.Imm32(value), vs.Imm32(0));
        }
        IR::IREmitter fs{fragment_block};
        fs.SetFragColor(0, 0, fs.GetAttribute(IR::Attribute::Generic0X));
        fs.SetFragColor(0, 1, fs.GetAttribute(IR::Attribute::Generic0W));
        StageEnvironment vertex_env{Shader::Stage::VertexB};
        StageEnvironment fragment_env{Shader::Stage::Fragment};
        Shader::Optimization::CollectShaderInfoPass(vertex_env, vertex);
        Shader::Optimization::CollectShaderInfoPass(fragment_env, fragment);
        fragment.info.interpolation[0] =
            smooth ? Shader::Interpolation::Smooth : Shader::Interpolation::Flat;
    }

    size_t HostViewportReads() {
        return static_cast<size_t>(
            std::ranges::count_if(fragment_block.Instructions(), [](const IR::Inst& inst) {
                return inst.GetOpcode() == IR::Opcode::HostViewport;
            }));
    }
};
}

TEST_CASE("Position varyings equal to the position are rebuilt from the fragment coordinate",
          "[position_varying_pass]") {
    Pair shaders{0.5f};
    Shader::Optimization::PositionVaryingPass(shaders.vertex, shaders.fragment);
    CHECK(shaders.fragment.info.uses_host_viewport);
    CHECK(shaders.HostViewportReads() == 2);
    CHECK(shaders.fragment.info.loads[IR::Attribute::PositionX]);
}

TEST_CASE("A varying that differs from the position is left alone", "[position_varying_pass]") {
    Pair shaders{0.75f};
    Shader::Optimization::PositionVaryingPass(shaders.vertex, shaders.fragment);
    CHECK_FALSE(shaders.fragment.info.uses_host_viewport);
    CHECK(shaders.HostViewportReads() == 0);
}

TEST_CASE("A flat varying is left alone", "[position_varying_pass]") {
    Pair shaders{0.5f, false};
    Shader::Optimization::PositionVaryingPass(shaders.vertex, shaders.fragment);
    CHECK_FALSE(shaders.fragment.info.uses_host_viewport);
    CHECK(shaders.HostViewportReads() == 0);
}
