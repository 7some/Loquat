// SPDX-FileCopyrightText: Copyright 2026 Orchid Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/opcodes.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {

namespace IR = Shader::IR;

void RunSsa(std::initializer_list<IR::Block*> blocks,
            std::initializer_list<IR::Block*> post_order) {
    IR::Program program;
    program.blocks.assign(blocks.begin(), blocks.end());
    program.post_order_blocks.assign(post_order.begin(), post_order.end());
    Shader::Optimization::SsaRewritePass(program);
}

}

TEST_CASE("SSA opaque phi cycles without concrete types terminate",
          "[video_core][shader][ssa][ssa_opaque_phi]") {
    Shader::ObjectPool<IR::Inst> pool{16};
    IR::Block header{pool}, latch{pool};
    header.AddBranch(&latch);
    latch.AddBranch(&header);

    auto& header_phi = *header.PrependNewInst(header.end(), IR::Opcode::Phi, {},
                                              static_cast<u32>(IR::Type::Opaque));
    auto& latch_phi = *latch.PrependNewInst(latch.end(), IR::Opcode::Phi, {},
                                            static_cast<u32>(IR::Type::Opaque));
    auto& identity =
        *latch.PrependNewInst(latch.end(), IR::Opcode::Identity, {IR::Value{&latch_phi}});
    header_phi.AddPhiOperand(&latch, IR::Value{&identity});
    latch_phi.AddPhiOperand(&header, IR::Value{&header_phi});

    RunSsa({&header, &latch}, {&latch, &header});

    CHECK(header_phi.Type() == IR::Type::Opaque);
    CHECK(latch_phi.Type() == IR::Type::Opaque);
    CHECK(header_phi.Arg(0).Resolve() == IR::Value{&latch_phi});
    CHECK(latch_phi.Arg(0).Resolve() == IR::Value{&header_phi});
}

TEST_CASE("SSA opaque phi cycles can still reach a concrete type",
          "[video_core][shader][ssa][ssa_opaque_phi]") {
    Shader::ObjectPool<IR::Inst> pool{16};
    IR::Block entry{pool}, header{pool}, latch{pool};
    entry.AddBranch(&header);
    header.AddBranch(&latch);
    latch.AddBranch(&header);

    auto& header_phi = *header.PrependNewInst(header.end(), IR::Opcode::Phi, {},
                                              static_cast<u32>(IR::Type::Opaque));
    auto& latch_phi = *latch.PrependNewInst(latch.end(), IR::Opcode::Phi, {},
                                            static_cast<u32>(IR::Type::Opaque));
    auto& identity =
        *latch.PrependNewInst(latch.end(), IR::Opcode::Identity, {IR::Value{&latch_phi}});
    header_phi.AddPhiOperand(&latch, IR::Value{&identity});
    header_phi.AddPhiOperand(&entry, IR::Value{u32{17}});
    latch_phi.AddPhiOperand(&header, IR::Value{&header_phi});

    RunSsa({&entry, &header, &latch}, {&latch, &header, &entry});

    CHECK(header_phi.Type() == IR::Type::U32);
    CHECK(latch_phi.Type() == IR::Type::U32);
    REQUIRE(header_phi.NumArgs() == 2);
    const size_t entry_idx = header_phi.PhiBlock(0) == &entry ? 0 : 1;
    const size_t latch_idx = 1 - entry_idx;
    CHECK(header_phi.PhiBlock(entry_idx) == &entry);
    CHECK(header_phi.Arg(entry_idx).U32() == 17);
    CHECK(header_phi.PhiBlock(latch_idx) == &latch);
    CHECK(header_phi.Arg(latch_idx).Resolve() == IR::Value{&latch_phi});

    IR::Block entry2{pool}, header2{pool}, latch2{pool};
    entry2.AddBranch(&header2);
    header2.AddBranch(&latch2);
    latch2.AddBranch(&header2);

    auto& header_phi2 = *header2.PrependNewInst(header2.end(), IR::Opcode::Phi, {},
                                                static_cast<u32>(IR::Type::Opaque));
    auto& latch_phi2 = *latch2.PrependNewInst(latch2.end(), IR::Opcode::Phi, {},
                                              static_cast<u32>(IR::Type::Opaque));
    header_phi2.AddPhiOperand(&latch2, IR::Value{&latch_phi2});
    header_phi2.AddPhiOperand(&entry2, IR::Value{u32{29}});
    latch_phi2.AddPhiOperand(&header2, IR::Value{&header_phi2});

    RunSsa({&latch2, &header2, &entry2}, {&latch2, &header2, &entry2});

    CHECK(latch_phi2.Type() == IR::Type::U32);
    CHECK(header_phi2.Type() == IR::Type::U32);
}
