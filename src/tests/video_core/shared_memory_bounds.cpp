// SPDX-FileCopyrightText: Copyright 2026 Orchid Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <deque>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"

namespace {
namespace IR = Shader::IR;

constexpr u32 SharedSize = 32768;
constexpr u32 Sink = SharedSize - 16;

struct OneBlock {
    Shader::ObjectPool<IR::Inst> pool{64};
    std::deque<IR::Block> blocks;
    IR::Program program;
    IR::Block* block;

    OneBlock() : block{&blocks.emplace_back(pool)} {
        program.blocks.push_back(block);
    }

    IR::Inst* Find(IR::Opcode opcode, size_t nth = 0) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == opcode && nth-- == 0) {
                return &inst;
            }
        }
        return nullptr;
    }
};

u32 ImmediateOffset(const IR::Inst* inst) {
    REQUIRE(inst != nullptr);
    REQUIRE(inst->Arg(0).IsImmediate());
    return inst->Arg(0).U32();
}
}

TEST_CASE("SharedMemoryBoundsPass keeps accesses that fit",
          "[video_core][shader][shared_memory_bounds]") {
    OneBlock test;
    IR::IREmitter ir{*test.block};
    (void)ir.LoadShared(8, false, ir.Imm32(32767));
    ir.WriteShared(32, ir.Imm32(32764), ir.Imm32(1));
    ir.WriteShared(128, ir.Imm32(32752),
                   ir.CompositeConstruct(ir.Imm32(1), ir.Imm32(2), ir.Imm32(3), ir.Imm32(4)));

    Shader::Optimization::SharedMemoryBoundsPass(test.program, SharedSize);

    REQUIRE(ImmediateOffset(test.Find(IR::Opcode::LoadSharedU8)) == 32767);
    REQUIRE(ImmediateOffset(test.Find(IR::Opcode::WriteSharedU32)) == 32764);
    REQUIRE(ImmediateOffset(test.Find(IR::Opcode::WriteSharedU128)) == 32752);
}

TEST_CASE("SharedMemoryBoundsPass sends accesses past the end to the sink",
          "[video_core][shader][shared_memory_bounds]") {
    OneBlock test;
    IR::IREmitter ir{*test.block};
    (void)ir.LoadShared(16, false, ir.Imm32(32767));
    ir.WriteShared(32, ir.Imm32(32768), ir.Imm32(1));
    (void)ir.LoadShared(128, false, ir.Imm32(32760));
    (void)ir.SharedAtomicIAdd(ir.Imm32(40000), ir.Imm32(1));
    (void)ir.SharedAtomicCompareExchange(ir.Imm32(32765), ir.Imm32(1), ir.Imm32(2));

    Shader::Optimization::SharedMemoryBoundsPass(test.program, SharedSize);

    REQUIRE(ImmediateOffset(test.Find(IR::Opcode::LoadSharedU16)) == Sink);
    REQUIRE(ImmediateOffset(test.Find(IR::Opcode::WriteSharedU32)) == Sink);
    REQUIRE(ImmediateOffset(test.Find(IR::Opcode::LoadSharedU128)) == Sink);
    REQUIRE(ImmediateOffset(test.Find(IR::Opcode::SharedAtomicIAdd32)) == Sink);
    REQUIRE(ImmediateOffset(test.Find(IR::Opcode::SharedAtomicCompareExchange32)) == Sink);
}

TEST_CASE("SharedMemoryBoundsPass selects a dynamic offset against the access size",
          "[video_core][shader][shared_memory_bounds]") {
    OneBlock test;
    IR::IREmitter ir{*test.block};
    const IR::U32 offset{ir.LocalInvocationIdX()};
    (void)ir.LoadShared(64, false, offset);

    Shader::Optimization::SharedMemoryBoundsPass(test.program, SharedSize);

    IR::Inst* const load{test.Find(IR::Opcode::LoadSharedU64)};
    REQUIRE(load != nullptr);
    IR::Inst* const select{load->Arg(0).InstRecursive()};
    REQUIRE(select->GetOpcode() == IR::Opcode::SelectU32);
    REQUIRE(select->Arg(1).InstRecursive() == offset.InstRecursive());
    REQUIRE(select->Arg(2).U32() == Sink);
    IR::Inst* const compare{select->Arg(0).InstRecursive()};
    REQUIRE(compare->GetOpcode() == IR::Opcode::ULessThanEqual);
    REQUIRE(compare->Arg(0).InstRecursive() == offset.InstRecursive());
    REQUIRE(compare->Arg(1).U32() == SharedSize - 8);
}

TEST_CASE("SharedMemoryBoundsPass leaves other instructions and tiny budgets alone",
          "[video_core][shader][shared_memory_bounds]") {
    OneBlock test;
    IR::IREmitter ir{*test.block};
    (void)ir.IAdd(ir.Imm32(40000), ir.Imm32(1));

    Shader::Optimization::SharedMemoryBoundsPass(test.program, SharedSize);

    IR::Inst* const add{test.Find(IR::Opcode::IAdd32)};
    REQUIRE(add != nullptr);
    REQUIRE(add->Arg(0).U32() == 40000);

    OneBlock tiny;
    IR::IREmitter tiny_ir{*tiny.block};
    tiny_ir.WriteShared(32, tiny_ir.Imm32(20), tiny_ir.Imm32(1));
    Shader::Optimization::SharedMemoryBoundsPass(tiny.program, 15);
    CHECK(ImmediateOffset(tiny.Find(IR::Opcode::WriteSharedU32)) == 20);

    Shader::Optimization::SharedMemoryBoundsPass(tiny.program, 16);
    CHECK(ImmediateOffset(tiny.Find(IR::Opcode::WriteSharedU32)) == 0);
}

TEST_CASE("ClampComputeSharedMemory clamps any program exceeding device max and bounds accesses",
          "[video_core][shader][shared_memory_bounds]") {
    OneBlock test;
    IR::IREmitter ir{*test.block};
    ir.WriteShared(32, ir.Imm32(40000), ir.Imm32(7));
    test.program.shared_memory_size = 49152;

    CHECK_FALSE(Vulkan::ClampComputeSharedMemory(test.program, 0, 0x1234));
    CHECK(test.program.shared_memory_size == 49152);

    CHECK_FALSE(Vulkan::ClampComputeSharedMemory(test.program, 49152, 0x1234));
    CHECK(test.program.shared_memory_size == 49152);
    CHECK(ImmediateOffset(test.Find(IR::Opcode::WriteSharedU32)) == 40000);

    CHECK(Vulkan::ClampComputeSharedMemory(test.program, SharedSize, 0x1234));
    CHECK(test.program.shared_memory_size == SharedSize);
    CHECK(ImmediateOffset(test.Find(IR::Opcode::WriteSharedU32)) == Sink);
}
