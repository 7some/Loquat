// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <map>
#include <optional>
#include <span>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell_upstream.h"
#include "shader_recompiler/frontend/ampere/program_capture.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/translate/translate.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "tests/video_core/shader_test_environment.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;
using Shader::Ampere::ProgramCaptureState;

constexpr Instruction EXIT{{0x0000794d, 0, 0x03800000, 0}};

// Lowered Maxwell words whose top bits (above `shift`) are `opcode`.
template <typename Program>
size_t CountMaxwell(const Program& lowered, u64 opcode, u32 shift) {
    return static_cast<size_t>(std::count_if(lowered.instructions.begin(),
                                             lowered.instructions.end(),
                                             [&](u64 word) { return (word >> shift) == opcode; }));
}

template <typename Program>
u64 FindMaxwell(const Program& lowered, u64 opcode, u32 shift) {
    const auto it = std::find_if(lowered.instructions.begin(), lowered.instructions.end(),
                                 [&](u64 word) { return (word >> shift) == opcode; });
    return it != lowered.instructions.end() ? *it : 0;
}

TEST_CASE("Ampere BRA.CONV always branches and BRA.DIV never does", "[video_core][ampere]") {
    // BRA.CONV UR6 / BRA.DIV ~URZ to the second EXIT: the mode is in the offset's low two bits.
    const std::array<Instruction, 3> convergent{{
        {{0x06007947, 0x10 | 3, 0x0b800000, 0}},
        EXIT,
        EXIT,
    }};
    ProgramCaptureState capture;
    REQUIRE(capture.Observe(convergent[0], 0) == ProgramCaptureState::Result::Continue);
    const auto taken = LowerToMaxwell(convergent);
    REQUIRE(static_cast<bool>(taken));
    REQUIRE(CountMaxwell(taken, 0xe24, 52) == 1);

    const std::array<Instruction, 3> divergent{{
        {{0xff007947, 0x10 | 2, 0x0b800000, 0}},
        EXIT,
        EXIT,
    }};
    const auto dropped = LowerToMaxwell(divergent);
    REQUIRE(static_cast<bool>(dropped));
    REQUIRE(CountMaxwell(dropped, 0xe24, 52) == 0);
}

u32 CaptureEnd(std::span<const Instruction> code) {
    ProgramCaptureState capture;
    for (u32 index = 0; index < code.size(); ++index) {
        if (capture.Observe(code[index], index) == ProgramCaptureState::Result::Complete) {
            return index + 1;
        }
    }
    return 0;
}

TEST_CASE("Capture ends where the lowering does around BRA.DIV and a two-predicate EXIT",
          "[video_core][ampere][capture_end]") {
    const std::array<Instruction, 4> diverged{{
        {{0xff007947, 0x20 | 2, 0x0b800000, 0}},
        EXIT,
        {{0x00007947, 0xfffffff0, 0x0383ffff, 0}},
        {{0x00007947, 0xffffffd0, 0x0383ffff, 0}},
    }};
    REQUIRE(CaptureEnd(diverged) == 2);
    REQUIRE(LowerToMaxwell(std::span{diverged}.first(2)));

    const std::array<Instruction, 4> paired_exit{{
        {{0x00017802, 0x10, 0x00000f00, 0}},
        {{0x0000794d, 0, 0x00000000, 0}},
        {{0x00027802, 0x20, 0x00000f00, 0}},
        EXIT,
    }};
    REQUIRE(CaptureEnd(paired_exit) == 4);
    REQUIRE(LowerToMaxwell(paired_exit));
    REQUIRE_FALSE(LowerToMaxwell(std::span{paired_exit}.first(2)));
}

TEST_CASE("Capture runs past a two-predicate EXIT and a BRA.DIV to itself like the lowering",
          "[video_core][ampere][capture_end]") {
    const std::array<Instruction, 2> leading_exit{{{{0x0000794d, 0, 0, 0}}, EXIT}};
    const auto exit_lowered = LowerToMaxwell(leading_exit);
    REQUIRE(exit_lowered);
    CHECK(CaptureEnd(leading_exit) * sizeof(Instruction) == exit_lowered.source_size);

    for (const Instruction closing : {Instruction{{0x00007947, 0xfffffff0, 0x0383ffff, 0}},
                                      Instruction{{0x00107947, 0xfffffff0, 0x0383ffff, 0}},
                                      Instruction{{0x06007947, 0xfffffff3, 0x0b83ffff, 0}}}) {
        const std::array<Instruction, 3> jump_table{{
            {{0x00007949, 0xfffffff0, 0x0383ffff, 0}},
            {{0x00007947, 0xfffffff2, 0x0383ffff, 0}},
            closing,
        }};
        const auto jump_lowered = LowerToMaxwell(jump_table);
        INFO(jump_lowered.error << " closing word " << closing.words[0]);
        REQUIRE(jump_lowered);
        CHECK(CaptureEnd(jump_table) * sizeof(Instruction) == jump_lowered.source_size);
    }

    ProgramCaptureState fallback;
    REQUIRE(fallback.Observe({{0x00007947, 0xfffffff2, 0x0383ffff, 0}}, 0) ==
            ProgramCaptureState::Result::Continue);
    CHECK(fallback.Observe({{0x00007947, 0x00000004, 0, 0}}, 1) ==
          ProgramCaptureState::Result::InvalidTarget);
    CHECK(fallback.FallbackEnd() == 0);
}

TEST_CASE("Bananza captured BRA.U preserves its predicate and relative target",
          "[video_core][ampere]") {
    // 040074A01BF12000 fragment abb4ff47..., code offset 0x5b0.
    constexpr Instruction Nop{{0x00007918, 0, 0, 0x000fc000}};
    std::array<Instruction, 133> code;
    code.fill(Nop);
    code[91] = Instruction{{0x00008947, 0x00000281, 0x03800000, 0x000fea00}};
    code.back() = EXIT;
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions.size() == code.size());
    CHECK(lowered.instructions[91] == 0xe24000001b08000fULL);

    const auto backward = LowerToMaxwell(std::array{
        Nop, Instruction{{0x00008947, 0xffffffe1, 0x0383ffff, 0x000fea00}}, EXIT});
    REQUIRE(backward);
    CHECK(backward.instructions[1] == 0xe2400fffff08000fULL);

    const auto guarded = LowerToMaxwell(std::array{
        Instruction{{0x00008947, 0x11, 0x04800000, 0x000fea00}}, Nop, EXIT});
    REQUIRE(guarded);
    REQUIRE(guarded.instructions.size() == 4);
    CHECK(guarded.instructions[0] == 0xe24000000100000fULL);
    CHECK(guarded.instructions[1] == 0xe24000000109000fULL);
}

TEST_CASE("Ampere BRA.U rejects unsupported fields and invalid targets", "[video_core][ampere]") {
    const Instruction branch{{0x00008947, 0x1, 0x03800000, 0x000fea00}};
    for (const u32 bit : {82U, 83U, 84U, 85U, 86U, 91U, 92U, 93U, 94U, 95U,
                          96U, 97U, 98U, 99U, 100U, 101U, 102U, 103U, 104U}) {
        auto unsupported = branch;
        unsupported.words[bit / 32] |= 1U << (bit % 32);
        const auto lowered = LowerToMaxwell(std::array{unsupported, EXIT});
        INFO(bit);
        REQUIRE_FALSE(lowered);
        CHECK(lowered.error == "native branch convergence mode");
    }
    for (const u32 offset : {5U, 0x11U, 0xffffffe1U}) {
        auto invalid = branch;
        invalid.words[1] = offset;
        if (offset == 0xffffffe1U) invalid.words[2] |= 0x3ffff;
        REQUIRE_FALSE(LowerToMaxwell(std::array{invalid, EXIT}));
    }
}

TEST_CASE("Ampere TLD.SCR.LZ takes its handle from a uniform register", "[video_core][ampere]") {
    // TLD.SCR.LZ R5, R8, R4, R5, UR4, 0x0, 2D, 0x7 -> Maxwell TLD.B.
    const std::array<Instruction, 2> code{{
        {{0x04087f66, 0x30000405, 0x089e0705, 0x001f4200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    const u64 tld = FindMaxwell(lowered, 0xdd, 56);
    REQUIRE(tld != 0);
    REQUIRE(((tld >> 28) & 7) == 2); // 2D
    REQUIRE(((tld >> 31) & 0xf) == 7);
}

TEST_CASE("Ampere TLD.SCR.LZ.MS takes the sample index from Rb and sets the multisample bit",
          "[video_core][ampere]") {
    const Instruction fetch{{0x02077f66, 0x30000407, 0x0c9e41ff, 0x101f4200}};
    const auto lowered = LowerToMaxwell(std::array{fetch, EXIT});
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    std::array<u32, 256> regs{};
    for (u32 i = 0; i < regs.size(); ++i) regs[i] = 0x1000 + i;
    bool fetched = false;
    for (const u64 word : lowered.instructions) {
        if ((word >> 48) == 0x5c98) {
            regs[word & 255] = regs[(word >> 20) & 255];
        } else if ((word >> 56) == 0xdd) {
            REQUIRE_FALSE(fetched);
            fetched = true;
            CHECK(((word >> 28) & 7) == 2);
            CHECK(((word >> 31) & 15) == 1);
            CHECK(((word >> 49) & 1) == 1);
            CHECK(((word >> 50) & 1) == 1);
            CHECK(((word >> 55) & 1) == 0);
            const u32 coord = (word >> 8) & 255, meta = (word >> 20) & 255;
            CHECK(regs[coord] == 0x1000 + 2);
            CHECK(regs[coord + 1] == 0x1000 + 3);
            CHECK(regs[meta] == 0x1000 + 216 + 4);
            CHECK(regs[meta + 1] == 0x1000 + 7);
            regs[word & 255] = 0xfeed0000;
        }
    }
    REQUIRE(fetched);
    CHECK(regs[7] == 0xfeed0000);

    Instruction plain = fetch;
    plain.words[2] &= ~(1U << 14);
    const auto plain_lowered = LowerToMaxwell(std::array{plain, EXIT});
    REQUIRE(static_cast<bool>(plain_lowered));
    const u64 plain_tld = FindMaxwell(plain_lowered, 0xdd, 56);
    REQUIRE(plain_tld != 0);
    CHECK(((plain_tld >> 50) & 1) == 0);

    Instruction array = fetch;
    array.words[1] |= 1U << 31;
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{array, EXIT})));
    Instruction other_bits = fetch;
    other_bits.words[2] |= 1U << 15;
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{other_bits, EXIT})));
}

TEST_CASE("Ampere I2F converts signed 16-bit sources", "[video_core][ampere]") {
    // I2F.S16 R8, R8
    const std::array<Instruction, 2> code{{
        {{0x00087306, 0x00000008, 0x00101400, 0x000fe200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    const u64 i2f = FindMaxwell(lowered, 0x5cb, 52);
    REQUIRE(((i2f >> 10) & 3) == 1); // 16-bit source
    REQUIRE(((i2f >> 13) & 1) == 1); // signed
}

TEST_CASE("Ampere integer-to-float conversions take immediates", "[video_core][ampere]") {
    // I2F.U32.RP R7, 0x20; I2FP.F32.U32.RZ R4, 0x100; WARPSYNC R7
    const std::array<Instruction, 4> code{{
        {{0x00077906, 0x00000020, 0x00209000, 0x000e2200}},
        {{0x00047845, 0x00000100, 0x0020d000, 0x000fe200}},
        {{0x00007348, 0x00000007, 0x03800000, 0x000fe800}},
        EXIT,
    }};
    REQUIRE(static_cast<bool>(LowerToMaxwell(code)));
}

TEST_CASE("Ampere SUST.P keeps its channel mask", "[video_core][ampere]") {
    // SUST.P.2D.STRONG.SM.R.IGN [R6], R4, 0x0, 0x59
    const std::array<Instruction, 2> code{{
        {{0x06007b9b, 0x60005904, 0x0010a100, 0x000fe200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(((FindMaxwell(lowered, 0xeb2, 52) >> 20) & 0xf) == 1);
}

static Instruction DirectSurface(u32 opcode, u32 dimension, u32 order, u32 channels, u32 dest) {
    const u32 mode = opcode == 0xb97 ? 0x001e0000U : 0x00100000U;
    return {{opcode | 0x7000U | (dest << 16) | (2U << 24),
             (opcode == 0xb97 ? 0U : 12U) | (0x10U << 8) | (2U << 22) | (dimension << 29),
             mode | (channels << 8) | (order << 13), 0}};
}

TEST_CASE("Strongly ordered SULD.P loads and SUST.P stores are fenced",
          "[video_core][ampere][xenoblade]") {
    constexpr u64 Fence = 0xef98000000070100ULL;
    const auto lower = [](u32 opcode, u32 order) {
        return LowerToMaxwell(std::array{DirectSurface(opcode, 1, order, 1, opcode == 0xb97 ? 8 : 0), EXIT});
    };
    const auto check = [&](u32 opcode, u32 order, bool strong, u64 access) {
        const auto lowered = lower(opcode, order);
        INFO(opcode << " order " << order << ": " << lowered.error);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions[strong ? 1 : 0] ==
                (access | (u64{2} << 8) | (u64{1} << 20) | (u64{1} << 33) | (u64{0x10} << 36) |
                 (u64{1} << 51)));
        REQUIRE(std::count(lowered.instructions.begin(), lowered.instructions.end(), Fence) ==
                (strong ? 2 : 0));
        if (strong) REQUIRE(lowered.instructions[2] == Fence);
    };
    for (const u32 order : {0U, 4U, 5U, 7U, 10U}) {
        check(0xb97, order, order >= 5, 0xeb00000000070008ULL);
    }
    for (const u32 order : {1U, 2U, 3U, 6U, 8U, 9U, 15U}) {
        INFO(order);
        REQUIRE_FALSE(lower(0xb97, order));
    }
    for (const u32 order : {0U, 1U, 4U, 5U, 6U, 7U, 10U}) {
        check(0xb9b, order, order == 5 || order == 7 || order == 10, 0xeb2000000007000cULL);
    }
    for (const u32 order : {8U, 9U, 11U, 15U}) {
        INFO(order);
        REQUIRE_FALSE(lower(0xb9b, order));
    }
}

TEST_CASE("A surface load's destination may not reach the register mirror",
          "[video_core][ampere][xenoblade]") {
    for (const u32 dimension : {3U, 4U, 5U}) {
        INFO(dimension);
        REQUIRE_FALSE(LowerToMaxwell(std::array{DirectSurface(0xb97, dimension, 0, 15, 244), EXIT}));
        REQUIRE(LowerToMaxwell(std::array{DirectSurface(0xb97, dimension, 0, 15, 242), EXIT}));
    }
}

Instruction WithRegister(Instruction insn, u32 bit, u32 reg) {
    insn.words[bit / 32] = (insn.words[bit / 32] & ~(255U << (bit % 32))) | (reg << (bit % 32));
    return insn;
}

Instruction MultisampleFetch(u32 dest, u32 mask, u32 second = 255) {
    return {{0x02007f66 | (dest << 16), 0x30000407, 0x0c9e4000 | (mask << 8) | second, 0x101f4200}};
}

Instruction LodQuery(u32 dest, u32 mask, u32 second = 255, u32 ra = 2, u32 rb = 255,
                     u32 opcode = 0xb69, u32 dimension = 1, u32 uniform_handle = 0) {
    return {{opcode | 0x7000 | (dest << 16) | (ra << 24),
             (dimension << 29) | (opcode == 0x36a ? 0x08000000U : 0U) | (uniform_handle << 8) | rb,
             (opcode == 0xf69 ? 0x08000000U : 0U) | (mask << 8) | second, 0}};
}

Instruction RegisterToUniform(u32 uniform) {
    return {{0x000073c2 | (uniform << 16) | (2 << 24), 0, 0x000e0000, 0}};
}

Instruction SizeQuery(u32 opcode, u32 dest, u32 mask, u32 high = 255, u32 ra = 2) {
    return {{opcode | 0x7000 | (dest << 16) | (ra << 24), opcode == 0x370 ? 0x08000000U : 0x1000U, (mask << 8) | high, 0}};
}

struct RegisterBanks {
    std::array<std::array<u32, 256>, 3> banks{};
    std::vector<std::array<u32, 2>> texture_inputs;

    RegisterBanks() {
        for (u32 reg = 0; reg < 256; ++reg) {
            banks[0][reg] = 0x50000 + reg;
            banks[1][reg] = 0x60000 + reg;
        }
    }

    void Run(const std::vector<u64>& words) {
        for (const u64 word : words) {
            const u32 target = static_cast<u32>(word & 255), source = static_cast<u32>(word >> 20) & 255;
            if ((word >> 56) == 0xdd || (word >> 56) == 0xdf) {
                const u32 ra = static_cast<u32>(word >> 8) & 255;
                texture_inputs.push_back({banks[0][ra], banks[0][(ra + 1) & 255]});
                for (u32 channel = 0; channel < 4; ++channel)
                    banks[0][target + channel] = 0xa000 + channel;
            } else if ((word >> 48) == 0x5c98 && ((word >> 44) & 15) == 10) {
                banks[(word >> 8) & 3][target] = banks[(word >> 10) & 3][source];
            } else if ((word >> 48) == 0x5c98) {
                banks[0][target] = banks[0][source];
            }
        }
    }

    u32 Guest(u32 reg) const {
        return reg >= 216 ? banks[1][reg] : banks[0][reg];
    }
};

struct SpanFixture {
    const char* origin;
    std::vector<Instruction> program;
    u32 first, count, boundary;
    bool primary_supports = false;
};

std::vector<SpanFixture> ImplicitSpanFixtures() {
    std::vector<SpanFixture> fixtures;
    const Instruction fetch = MultisampleFetch(7, 1);
    for (const u32 ra : {214U, 215U})
        fixtures.push_back({"R1 #3 multisample Ra+1", {WithRegister(fetch, 24, ra), EXIT}, ra, 2, 216});
    for (const u32 opcode : {0xb97U, 0xb9bU}) {
        for (const auto [dimension, count] : {std::pair{3U, 2U}, std::pair{5U, 3U}}) {
            const auto surface = DirectSurface(opcode, dimension, 10, 1, 8);
            for (const u32 first : {245 - count, 246 - count, 247 - count})
                fixtures.push_back({"R1 #3 surface coordinates", {WithRegister(surface, 24, first), EXIT}, first, count, 246});
            for (const u32 first : {215 - count, 216 - count, 217 - count})
                fixtures.push_back({"R1 #3 surface coordinates", {WithRegister(surface, 24, first), fetch, EXIT}, first, count, 216});
        }
        const auto line = DirectSurface(opcode, 1, 10, 1, 8);
        fixtures.push_back({"R1 #3 surface coordinates", {WithRegister(line, 24, 245), EXIT}, 245, 1, 246});
        fixtures.push_back({"R1 #3 surface coordinates", {WithRegister(line, 24, 215), fetch, EXIT}, 215, 1, 216});
    }
    const auto store = DirectSurface(0xb9b, 3, 10, 15, 0);
    for (const u32 data : {212U, 213U, 214U, 215U})
        fixtures.push_back({"R1 #3 store data", {WithRegister(store, 32, data), fetch, EXIT}, data, 4, 216});
    for (const u32 dest : {214U, 215U}) {
        fixtures.push_back({"R2 #1 first destination", {MultisampleFetch(dest, 3), EXIT}, dest, 2, 216});
        fixtures.push_back({"R2 #1 first destination", {MultisampleFetch(dest, 5), EXIT}, dest, 2, 216});
        fixtures.push_back({"R2 #1 second destination", {MultisampleFetch(7, 15, dest), EXIT}, dest, 2, 216});
    }
    for (const u32 dest : {212U, 213U})
        fixtures.push_back({"R2 #1 first destination", {MultisampleFetch(dest, 15), EXIT}, dest, 4, 216});
    for (const u32 dest : {214U, 215U})
        fixtures.push_back({"R2 #1 first destination", {MultisampleFetch(dest, 15, 3), EXIT}, dest, 2, 216});
    fixtures.push_back({"R2 #1 first destination", {MultisampleFetch(216, 3), EXIT}, 216, 2, 216});
    fixtures.push_back({"R2 #1 second destination", {MultisampleFetch(7, 15, 216), EXIT}, 216, 2, 216});
    for (const std::optional<Instruction> opener : {std::optional{fetch}, std::optional<Instruction>{}}) {
        const u32 boundary = opener ? 216 : 246;
        const auto program = [&](const Instruction& insn) {
            return opener ? std::vector{insn, *opener, EXIT} : std::vector{insn, EXIT};
        };
        for (const u32 first : {boundary - 4, boundary - 3, boundary - 2, boundary - 1, opener ? boundary : 7})
            fixtures.push_back({"R3 TMML first destination", program(LodQuery(first, 15)), first, 4, boundary});
        for (const u32 first : {boundary - 2, boundary - 1}) {
            fixtures.push_back({"R3 TMML first destination", program(LodQuery(first, 3)), first, 2, boundary});
            fixtures.push_back({"R3 TMML second destination", program(LodQuery(20, 15, first)), first, 2, boundary});
            fixtures.push_back({"R3 TMML Ra+1", program(LodQuery(20, 1, 255, first)), first, 2, boundary});
            fixtures.push_back({"R3 TXQ.B Ra+1", program(SizeQuery(0x370, 4, 3, 255, first)), first, 2, boundary});
            fixtures.push_back({"R3 TXQ first destination", program(SizeQuery(0xb6f, first, 3)), first, 2, boundary});
            fixtures.push_back({"R3 TXQ second destination", program(SizeQuery(0xb6f, 4, 15, first)), first, 2, boundary});
        }
        fixtures.push_back({"R3 TMML Rb", program(LodQuery(20, 1, 255, 2, boundary - 1)), boundary - 1, 1, boundary});
        fixtures.push_back({"R3 TXQ Ra", program(SizeQuery(0xb6f, 4, 3, 255, boundary - 1)), boundary - 1, 1, boundary});
    }
    return fixtures;
}

TEST_CASE("Implicit register spans may not cross into the reserved registers",
          "[video_core][ampere][xenoblade]") {
    for (const auto& fixture : ImplicitSpanFixtures()) {
        const bool crosses = fixture.first < fixture.boundary &&
                             fixture.first + fixture.count > fixture.boundary;
        const auto lowered = LowerToMaxwell(fixture.program);
        INFO(fixture.origin << ": R" << fixture.first << " +" << fixture.count << " against R"
                            << fixture.boundary << ": " << lowered.error);
        CHECK(static_cast<bool>(lowered) == !crosses);
    }
}

std::vector<SpanFixture> FallbackSpanFixtures() {
    std::vector<SpanFixture> fixtures;
    for (const auto [opener, boundary] : {std::pair{std::optional{RegisterToUniform(1)}, 216U},
                                          std::pair{std::optional<Instruction>{}, 246U},
                                          std::pair{std::optional{RegisterToUniform(28)}, 214U}}) {
        const auto program = [&](const Instruction& insn) {
            return opener ? std::vector{insn, *opener, EXIT} : std::vector{insn, EXIT};
        };
        const auto add = [&](const char* origin, const Instruction& insn, u32 first, u32 count,
                             bool primary_supports) {
            fixtures.push_back({origin, program(insn), first, count, boundary, primary_supports});
        };
        for (u32 first = boundary - 4; first <= boundary; ++first)
            add("R4 TMML first destination", LodQuery(first, 15), first, 4, true);
        for (const u32 first : {boundary - 2, boundary - 1}) {
            add("R4 TMML first destination", LodQuery(first, 3), first, 2, true);
            add("R4 TMML second destination", LodQuery(20, 15, first), first, 2, true);
            add("R4 TMML Ra+1", LodQuery(20, 1, 255, first), first, 2, true);
            add("R4 TMML.B Ra+1", LodQuery(20, 1, 255, first, 3, 0x36a), first, 2, false);
            add("R4 TMML.B 1D Ra", LodQuery(20, 1, 255, first, 3, 0x36a, 0), first, 1, false);
            add("R4 TMML 3D Ra+1, Rb", LodQuery(20, 1, 255, first, 4, 0xb69, 2), first, 2, false);
            add("R4 TMML cube Ra+1, Rb", LodQuery(20, 1, 255, first, 4, 0xb69, 3), first, 2, false);
            add("R4 TXQ.B Ra+1", SizeQuery(0x370, 4, 3, 255, first), first, 2, true);
            add("R4 TXQ split first destination", SizeQuery(0xb6f, first, 15, 8), first, 2, true);
            add("R4 TXQ second destination", SizeQuery(0xb6f, 4, 15, first), first, 2, true);
        }
        for (const u32 first : {boundary - 3, boundary - 2, boundary - 1}) {
            add("R4 TMML 3D Ra+2", LodQuery(20, 1, 255, first, 255, 0xb69, 2), first, 3, false);
            add("R4 TMML cube Ra+2", LodQuery(20, 1, 255, first, 255, 0xb69, 3), first, 3, false);
            add("R4 TMML.B 3D Ra+2", LodQuery(20, 1, 255, first, 3, 0x36a, 2), first, 3, false);
            add("R4 TMML.B cube Ra+2", LodQuery(20, 1, 255, first, 3, 0x36a, 3), first, 3, false);
        }
        for (const u32 first : {boundary - 1, boundary}) {
            add("R4 TMML 1D Ra", LodQuery(20, 1, 255, first, 255, 0xb69, 0), first, 1, false);
            add("R4 TMML 2D Ra, Rb", LodQuery(20, 1, 255, first, 4, 0xb69, 1), first, 1, true);
            add("R4 TMML Rb", LodQuery(20, 1, 255, 2, first), first, 1, true);
            add("R4 TMML.B handle Rb", LodQuery(20, 1, 255, 2, first, 0x36a), first, 1, false);
            add("R4 TXQ Ra", SizeQuery(0xb6f, 4, 3, 255, first), first, 1, true);
            add("R4 TXQ first destination", SizeQuery(0xb6f, first - 1, 3), first - 1, 2, true);
            add("R4 TXQ single-channel destination", SizeQuery(0xb6f, first, 1), first, 1, true);
        }
    }
    for (const auto [uniform_handle, boundary] : {std::pair{0U, 216U}, std::pair{28U, 214U}}) {
        for (u32 first = boundary - 4; first <= boundary; ++first) {
            fixtures.push_back({"R4 TMML.U first destination",
                                {LodQuery(first, 15, 255, 2, 255, 0xf69, 1, uniform_handle), EXIT},
                                first, 4, boundary});
            fixtures.push_back({"R4 TMML.U Rb",
                                {LodQuery(20, 1, 255, 2, first, 0xf69, 1, uniform_handle), EXIT},
                                first, 1, boundary});
        }
        for (const u32 first : {boundary - 2, boundary - 1}) {
            fixtures.push_back({"R4 TMML.U Ra+1",
                                {LodQuery(20, 1, 255, first, 255, 0xf69, 1, uniform_handle), EXIT},
                                first, 2, boundary});
            fixtures.push_back({"R4 TMML.U 3D Ra+1, Rb",
                                {LodQuery(20, 1, 255, first, 4, 0xf69, 2, uniform_handle), EXIT},
                                first, 2, boundary});
            fixtures.push_back({"R4 TMML.U second destination",
                                {LodQuery(20, 15, first, 2, 255, 0xf69, 1, uniform_handle), EXIT},
                                first, 2, boundary});
        }
        for (const u32 first : {boundary - 3, boundary - 2, boundary - 1}) {
            fixtures.push_back({"R4 TMML.U 3D Ra+2",
                                {LodQuery(20, 1, 255, first, 255, 0xf69, 2, uniform_handle), EXIT},
                                first, 3, boundary});
        }
    }
    return fixtures;
}

TEST_CASE("The fallback lowering rejects every implicit span reaching its reserved registers",
          "[video_core][ampere][xenoblade]") {
    for (const auto& fixture : FallbackSpanFixtures()) {
        const auto lowered = Shader::Ampere::LowerToMaxwellUpstream(fixture.program);
        INFO(fixture.origin << ": R" << fixture.first << " +" << fixture.count << " against R"
                            << fixture.boundary << ": " << lowered.error);
        CHECK(static_cast<bool>(lowered) == (fixture.first + fixture.count <= fixture.boundary));
        if (fixture.first + fixture.count > fixture.boundary) {
            CHECK(lowered.error != "native texture LOD query mode");
            if (fixture.first < fixture.boundary && fixture.program.front().Bits(0, 12) != 0xb6f) {
                CHECK(lowered.error == "native register span reaches reserved registers");
            }
        }
    }
    const Instruction fadd_imm{{0x02017821, 0x3f8000f6, 0, 0}};
    CHECK(static_cast<bool>(Shader::Ampere::LowerToMaxwellUpstream(std::array{fadd_imm, EXIT})));
    for (const u32 opcode : {0xb69U, 0xf69U, 0x36aU}) {
        const u32 rb = opcode == 0x36a ? 3U : 255U;
        const auto rz_source = LodQuery(20, 1, 255, 255, rb, opcode, 1);
        const auto fallback_rz = Shader::Ampere::LowerToMaxwellUpstream(std::array{rz_source, EXIT});
        CHECK_FALSE(static_cast<bool>(fallback_rz));
        CHECK(fallback_rz.error == "native texture LOD query mode");
    }
    const auto native_rz = LowerToMaxwell(std::array{LodQuery(20, 1, 255, 255, 255), EXIT});
    CHECK_FALSE(static_cast<bool>(native_rz));
    CHECK(native_rz.error == "native texture LOD query mode");
    const auto bindless_rz_handle =
        Shader::Ampere::LowerToMaxwellUpstream(std::array{LodQuery(20, 1, 255, 2, 255, 0x36a, 1), EXIT});
    CHECK_FALSE(static_cast<bool>(bindless_rz_handle));
    CHECK(bindless_rz_handle.error == "native texture LOD query mode");
    const auto uniform_urz_handle =
        Shader::Ampere::LowerToMaxwellUpstream(std::array{LodQuery(20, 1, 255, 2, 255, 0xf69, 1, 63), EXIT});
    CHECK_FALSE(static_cast<bool>(uniform_urz_handle));
    CHECK(uniform_urz_handle.error == "native texture LOD query mode");
}

TEST_CASE("TMML dimensions 4 and above are rejected without a fabricated coordinate span",
          "[video_core][ampere][xenoblade]") {
    for (const u32 opcode : {0xb69U, 0xf69U, 0x36aU}) {
        for (const u32 dimension : {4U, 5U, 6U, 7U}) {
            const u32 valid_rb = opcode == 0x36a ? 3U : 255U;
            const auto low = LodQuery(20, 1, 255, 2, valid_rb, opcode, dimension);
            const auto near_scratch = LodQuery(20, 1, 255, 244, valid_rb, opcode, dimension);
            const auto near_bank = LodQuery(20, 1, 255, 214, valid_rb, opcode, dimension);
            const auto high_rb = LodQuery(20, 1, 255, 2, 246, opcode, dimension);
            const auto bank_rb = LodQuery(20, 1, 255, 2, 216, opcode, dimension);
            INFO("opcode " << std::hex << opcode << std::dec << " dim " << dimension);
            CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{low, EXIT})));
            CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{near_scratch, EXIT})));
            CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{near_bank, RegisterToUniform(1), EXIT})));
            CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{high_rb, EXIT})));
            CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{bank_rb, RegisterToUniform(1), EXIT})));
            const auto fallback_low = Shader::Ampere::LowerToMaxwellUpstream(std::array{low, EXIT});
            const auto fallback_near = Shader::Ampere::LowerToMaxwellUpstream(std::array{near_scratch, EXIT});
            const auto fallback_bank =
                Shader::Ampere::LowerToMaxwellUpstream(std::array{near_bank, RegisterToUniform(1), EXIT});
            const auto fallback_high_rb = Shader::Ampere::LowerToMaxwellUpstream(std::array{high_rb, EXIT});
            const auto fallback_bank_rb =
                Shader::Ampere::LowerToMaxwellUpstream(std::array{bank_rb, RegisterToUniform(1), EXIT});
            CHECK_FALSE(static_cast<bool>(fallback_low));
            CHECK_FALSE(static_cast<bool>(fallback_near));
            CHECK_FALSE(static_cast<bool>(fallback_bank));
            CHECK_FALSE(static_cast<bool>(fallback_high_rb));
            CHECK_FALSE(static_cast<bool>(fallback_bank_rb));
            CHECK(fallback_low.error == "native texture LOD query mode");
            if (opcode != 0xf69)
                CHECK(fallback_near.error == "native texture LOD query mode");
            CHECK(fallback_bank.error == "native texture LOD query mode");
        }
    }
}

TEST_CASE("Both lowerings agree on implicit spans below the reserved registers",
          "[video_core][ampere][xenoblade]") {
    const Instruction uniform_move{{0x00007c02, 0, 0x08000f00, 0}};
    const Instruction fadd_imm{{0x02017821, 0x3f8000f6, 0, 0}};
    const auto with_uniform_handle = [](Instruction insn, u32 handle) {
        insn.words[1] = (insn.words[1] & ~(0x3fU << 8)) | (handle << 8);
        return insn;
    };
    const auto lower_with_fallback = [](std::span<const Instruction> program) {
        auto lowered = LowerToMaxwell(program);
        if (!lowered) {
            if (auto upstream = Shader::Ampere::LowerToMaxwellUpstream(program))
                lowered = std::move(upstream);
        }
        return lowered;
    };
    for (const auto& fixture : FallbackSpanFixtures()) {
        const auto fallback = Shader::Ampere::LowerToMaxwellUpstream(fixture.program);
        INFO(fixture.origin << ": R" << fixture.first << " +" << fixture.count << " against R"
                            << fixture.boundary << ": " << fallback.error);
        if (fixture.primary_supports && fixture.boundary != 214 && fixture.first < fixture.boundary) {
            const auto native = LowerToMaxwell(fixture.program);
            INFO("native: " << native.error);
            CHECK(static_cast<bool>(native) == static_cast<bool>(fallback));
            if (!fallback)
                CHECK(native.error == fallback.error);
        } else if (fixture.primary_supports && fixture.boundary == 216 && fixture.first == fixture.boundary) {
            CHECK(static_cast<bool>(LowerToMaxwell(fixture.program)));
            CHECK_FALSE(static_cast<bool>(fallback));
            CHECK(fallback.error == "native program uses lowering scratch registers");
        } else {
            const auto dispatched = lower_with_fallback(fixture.program);
            CHECK(static_cast<bool>(dispatched) == static_cast<bool>(fallback));
            if (fixture.boundary != 214 && fixture.first < fixture.boundary) {
                auto native_program = fixture.program;
                if (fixture.boundary == 216 && native_program.size() == 2)
                    native_program = {fixture.program.front(), RegisterToUniform(1), EXIT};
                const auto native = LowerToMaxwell(native_program);
                const bool crosses = fixture.first + fixture.count > fixture.boundary;
                INFO("native: " << native.error);
                CHECK_FALSE(static_cast<bool>(native));
                CHECK((native.error == "native register span reaches reserved registers") == crosses);
                CHECK((fallback.error == "native register span reaches reserved registers") == crosses);
                if (crosses)
                    CHECK(native.error == fallback.error);
                else
                    CHECK(static_cast<bool>(fallback));
            } else if (fixture.boundary == 246 && fixture.first == fixture.boundary) {
                const auto native = LowerToMaxwell(fixture.program);
                CHECK_FALSE(static_cast<bool>(native));
                CHECK(native.error == "native program uses lowering scratch registers");
                CHECK(fallback.error == "native program uses lowering scratch registers");
            }
        }
        if (fixture.program.size() == 3) {
            const std::array reordered{fixture.program[1], fixture.program[0], fixture.program[2]};
            const auto swapped = Shader::Ampere::LowerToMaxwellUpstream(reordered);
            CHECK(static_cast<bool>(swapped) == static_cast<bool>(fallback));
            const Instruction alt_opener =
                fixture.boundary == 214 ? RegisterToUniform(29) : uniform_move;
            const std::array alt_program{fixture.program[0], alt_opener, EXIT};
            const auto alt = Shader::Ampere::LowerToMaxwellUpstream(alt_program);
            CHECK(static_cast<bool>(alt) == static_cast<bool>(fallback));
        } else if (fixture.boundary == 246) {
            const std::array shifted{fadd_imm, fixture.program[0], EXIT};
            const auto alt = Shader::Ampere::LowerToMaxwellUpstream(shifted);
            CHECK(static_cast<bool>(alt) == static_cast<bool>(fallback));
            CHECK(alt.error == fallback.error);
        } else if (fixture.boundary == 216) {
            const std::array opened{RegisterToUniform(1), fixture.program[0], EXIT};
            const auto alt = Shader::Ampere::LowerToMaxwellUpstream(opened);
            CHECK(static_cast<bool>(alt) == static_cast<bool>(fallback));
            CHECK(alt.error == fallback.error);
        } else {
            const std::array split_opener{RegisterToUniform(28),
                                          with_uniform_handle(fixture.program[0], 0), EXIT};
            const auto via_opener = Shader::Ampere::LowerToMaxwellUpstream(split_opener);
            CHECK(static_cast<bool>(via_opener) == static_cast<bool>(fallback));
            const std::array odd_handle{with_uniform_handle(fixture.program[0], 29), EXIT};
            const auto odd = Shader::Ampere::LowerToMaxwellUpstream(odd_handle);
            CHECK(static_cast<bool>(odd) == static_cast<bool>(fallback));
        }
    }
}

TEST_CASE("A texel fetch writes its channels to the guest registers and never to the mirror",
          "[video_core][ampere][xenoblade]") {
    const auto run = [](const Instruction& fetch) {
        const auto lowered = LowerToMaxwell(std::array{fetch, EXIT});
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        RegisterBanks registers;
        registers.Run(lowered.instructions);
        for (u32 reg = 216; reg < 246; ++reg) {
            INFO("R" << reg);
            CHECK(registers.banks[0][reg] == 0x50000 + reg);
        }
        return registers;
    };
    for (const u32 dest : {7U, 214U, 216U, 220U}) {
        INFO("Rd R" << dest);
        const auto first = run(MultisampleFetch(dest, 3));
        const auto spread = run(MultisampleFetch(dest, 5));
        for (u32 channel = 0; channel < 2; ++channel) {
            CHECK(first.Guest(dest + channel) == 0xa000 + channel);
            CHECK(spread.Guest(dest + channel) == 0xa000 + channel);
        }
        const auto second = run(MultisampleFetch(3, 15, dest));
        for (u32 channel = 0; channel < 4; ++channel)
            CHECK(second.Guest(channel < 2 ? 3 + channel : dest + channel - 2) == 0xa000 + channel);
    }
    CHECK_FALSE(LowerToMaxwell(std::array{MultisampleFetch(7, 15, 215), EXIT}));
    CHECK(LowerToMaxwell(std::array{MultisampleFetch(7, 15, 215), EXIT}).error ==
          LowerToMaxwell(std::array{MultisampleFetch(215, 3), EXIT}).error);
}

TEST_CASE("An array depth comparison reads its reference below the lowering scratch",
          "[video_core][ampere]") {
    const auto sample = [](u32 reference) {
        return Instruction{{0x08057b60, 0xb0812400 | reference, 0x041e41ff, 0x10114400}};
    };
    CHECK(LowerToMaxwell(std::array{sample(244), EXIT}));
    CHECK_FALSE(LowerToMaxwell(std::array{sample(246), EXIT}));
    CHECK(Shader::Ampere::LowerToMaxwellUpstream(std::array{sample(244), EXIT}));
    CHECK_FALSE(Shader::Ampere::LowerToMaxwellUpstream(std::array{sample(246), EXIT}));
}

TEST_CASE("Texture queries read and write the guest registers, never the mirror",
          "[video_core][ampere][xenoblade]") {
    const Instruction opener = MultisampleFetch(7, 1);
    const auto run = [&](const Instruction& query) {
        const auto lowered = LowerToMaxwell(std::array{opener, query, EXIT});
        INFO(lowered.error);
        REQUIRE(static_cast<bool>(lowered));
        RegisterBanks registers;
        registers.Run(lowered.instructions);
        for (u32 reg = 216; reg < 246; ++reg) {
            INFO("R" << reg);
            CHECK(registers.banks[0][reg] == 0x50000 + reg);
        }
        return registers;
    };
    struct Case {
        u32 dest, second, ra, rb;
    };
    for (const auto [dest, second, ra, rb] :
         {Case{40, 255, 20, 255}, Case{212, 255, 214, 255}, Case{216, 255, 216, 255},
          Case{40, 216, 20, 216}, Case{40, 212, 220, 30}}) {
        INFO("TMML Rd R" << dest << " Rd2 R" << second << " Ra R" << ra << " Rb R" << rb);
        const auto registers = run(LodQuery(dest, 15, second, ra, rb));
        const auto initial = RegisterBanks{};
        CHECK(registers.texture_inputs.back() ==
              std::array{initial.Guest(ra), initial.Guest(rb == 255 ? ra + 1 : rb)});
        for (u32 channel = 0; channel < 4; ++channel)
            CHECK(registers.Guest(second == 255 || channel < 2 ? dest + channel : second + channel - 2) ==
                  0xa000 + channel);
    }
    for (const u32 ra : {20U, 214U, 216U}) {
        INFO("TXQ.B Ra R" << ra);
        const auto registers = run(SizeQuery(0x370, 40, 3, 255, ra));
        const auto initial = RegisterBanks{};
        CHECK(registers.texture_inputs.back() == std::array{initial.Guest(ra), initial.Guest(ra + 1)});
    }
    const auto error = LowerToMaxwell(std::array{MultisampleFetch(215, 3), EXIT}).error;
    CHECK(LowerToMaxwell(std::array{opener, LodQuery(215, 3), EXIT}).error == error);
    CHECK(LowerToMaxwell(std::array{opener, LodQuery(20, 15, 215), EXIT}).error == error);
    CHECK(LowerToMaxwell(std::array{opener, SizeQuery(0x370, 4, 3, 255, 215), EXIT}).error == error);
}

TEST_CASE("Ampere Yoshi binary surface stores preserve integer bits",
          "[video_core][ampere][yoshi_sust_binary]") {
    std::array<Instruction, 2> code{{
        {{0x0a007b9d, 0x6000991a, 0x0010a900, 0x0001e200}}, EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions.size() == 4);
    const u64 shift = lowered.instructions[0];
    REQUIRE(shift >> 52 == 0x382);
    REQUIRE(((shift >> 8) & 255) == 10);
    REQUIRE(((shift >> 20) & 0x7ffff) == 2);
    REQUIRE(((shift >> 48) & 1) == 1); // signed byte coordinate
    REQUIRE((shift & 255) == 250);
    const u64 copy_y = lowered.instructions[1];
    REQUIRE(copy_y >> 52 == 0x5c9);
    REQUIRE(((copy_y >> 20) & 255) == 11);
    REQUIRE((copy_y & 255) == 251);
    const u64 word = lowered.instructions[2];
    REQUIRE((word & 255) == 26); // one packed 32-bit word, not float channels
    REQUIRE(((word >> 8) & 255) == 250);
    REQUIRE(((word >> 20) & 7) == 4); // B32
    REQUIRE(((word >> 33) & 7) == 3); // 2D
    REQUIRE(((word >> 36) & 0x1fff) == 0x99);
    REQUIRE(((word >> 51) & 1) == 1); // bound descriptor
    REQUIRE(((word >> 52) & 1) == 1); // typed integer view
    REQUIRE(lowered.required_surface_buffer == 0);
    // The captured producer shifts pixel X left by two. A binary store then reaches
    // adjacent R32 image texels, rather than every fourth texel with holes in between.
    for (const s32 pixel_x : {-16, -1, 0, 1, 2, 31, 32, 639, 1279}) {
        std::array<u32, 256> regs{};
        regs[10] = static_cast<u32>(pixel_x * 4);
        regs[11] = 17;
        regs[26] = 0x3c003800; // packed half pair must remain bitwise unchanged
        regs[shift & 255] = static_cast<u32>(static_cast<s32>(regs[(shift >> 8) & 255]) >>
                                           ((shift >> 20) & 0x1f));
        regs[copy_y & 255] = regs[(copy_y >> 20) & 255];
        const u32 coord = static_cast<u32>((word >> 8) & 255);
        REQUIRE(static_cast<s32>(regs[coord]) == pixel_x);
        REQUIRE(regs[coord + 1] == 17);
        REQUIRE(regs[word & 255] == 0x3c003800);
        REQUIRE(regs[10] == static_cast<u32>(pixel_x * 4));
        REQUIRE(regs[11] == 17);
    }
    for (const u32 bit : {9U, 13U, 17U, 21U}) {
        auto invalid = code;
        invalid[0].words[2] ^= 1U << bit;
        REQUIRE_FALSE(LowerToMaxwell(invalid));
    }
}

TEST_CASE("Ampere SHFL with a register lane keeps its mode", "[video_core][ampere]") {
    // SHFL.DOWN PT, R7, R0, R5, 0x1f
    const std::array<Instruction, 2> code{{
        {{0x00077589, 0x08001f05, 0x000e0000, 0x000fe200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(((FindMaxwell(lowered, 0xef1, 52) >> 30) & 3) == 2);
}

TEST_CASE("Ampere calls find a return address set ahead of them", "[video_core][ampere]") {
    // MOV R9, 0x30; MOV R4, 0x5; CALL.REL.NOINC; EXIT; RET.REL.NODEC R9
    std::array<Instruction, 5> code{{
        {{0x00097802, 0x30, 0x00000f00, 0}},
        {{0x00047802, 0x5, 0x00000f00, 0}},
        {{0x00007944, 0x10, 0x03c00000, 0}},
        EXIT,
        {{0x09007950, 0xffffffb0, 0x03c3ffff, 0}},
    }};
    REQUIRE(static_cast<bool>(LowerToMaxwell(code)));

    // The link register is written again between its MOV and the call.
    code[1] = {{0x00097802, 0x5, 0x00000f00, 0}};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(!static_cast<bool>(lowered));
    REQUIRE(lowered.error == "native call linkage mode");
}

TEST_CASE("Ampere programs go on past an EXIT that a branch jumps over", "[video_core][ampere]") {
    // A call, then a branch over an EXIT to more of the program, with another call there.
    const std::array<Instruction, 8> code{{
        {{0x00047802, 0x20, 0x00000f00, 0}},
        {{0x00007944, 0x50, 0x03c00000, 0}},
        {{0x00007947, 0x10, 0x03800000, 0}},
        EXIT,
        {{0x00047802, 0x60, 0x00000f00, 0}},
        {{0x00007944, 0x10, 0x03c00000, 0}},
        EXIT,
        {{0x04007950, 0xffffff80, 0x03c3ffff, 0}},
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(lowered.source_size == sizeof(code));
}
} // namespace

TEST_CASE("Ocarina LDG into a uniform mirror register lowers through a shadow bank",
          "[video_core][ampere]") {
    using Shader::Ampere::NativeRegisterCopy;
    // LDG.E.64 R228, desc[UR4] (Ocarina's vertex shaders): R228 is UR12's mirror, so the pair
    // lives in IR bank 1 and the load writes a borrowed quartet below R180 (R176).
    const Instruction load{{0xffe47981, 0x00002004, 0x0c1e8b00, 0x000f6800}};
    const auto lowered = LowerToMaxwell(std::array{load, EXIT});
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const auto& words = lowered.instructions;
    const auto has = [&](u64 word) { return std::find(words.begin(), words.end(), word) != words.end(); };
    for (u32 i = 0; i < 4; ++i) {
        CHECK(has(NativeRegisterCopy(2, 176 + i, 0, 176 + i)));
        CHECK(has(NativeRegisterCopy(0, 176 + i, 1, 228 + i)));
        CHECK(has(NativeRegisterCopy(1, 228 + i, 0, 176 + i)));
        CHECK(has(NativeRegisterCopy(0, 176 + i, 2, 176 + i)));
    }
    const u64 ldg = FindMaxwell(lowered, 0xeed, 52);
    REQUIRE(ldg != 0);
    CHECK((ldg & 0xff) == 176);
    CHECK(((ldg >> 8) & 0xff) == 220); // UR4

    // Without the uniform bank R246 and up are scratch and not quartet aligned: still rejected.
    const Instruction scratch_mov{{0x00fa7802, 0x1234, 0x00000f00, 0}};
    const auto scratch = LowerToMaxwell(std::array{scratch_mov, EXIT});
    REQUIRE_FALSE(static_cast<bool>(scratch));
    CHECK(scratch.error == "native program uses lowering scratch registers");
    // An instruction whose register operands are not known to the shadowing stays rejected.
    const Instruction texture{{0x01e87b60, 0x30800a04, 0x001e03ff, 0x100f4200}};
    const auto unknown = LowerToMaxwell(std::array{load, texture, EXIT});
    REQUIRE_FALSE(static_cast<bool>(unknown));
    CHECK(unknown.error == "native register shadowing mode");
}

TEST_CASE("Hyrule Warriors TLD.LZ on a uniform mirror register lowers through a shadow bank",
          "[video_core][ampere]") {
    using Shader::Ampere::NativeRegisterCopy;
    // TLD.LZ R232, R232, 1D (Hyrule Warriors compute): R232 is UR16's mirror; the fetch reads and
    // writes a borrowed quartet below R180 (R176).
    const Instruction load{{0xffe47981, 0x00002004, 0x0c1e8b00, 0x000f6800}};
    const Instruction texture{{0xe8e87b66, 0x10000cff, 0x009e01ff, 0x000f4200}};
    const auto lowered = LowerToMaxwell(std::array{load, texture, EXIT});
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const auto& words = lowered.instructions;
    const auto count = [&](u64 word) { return std::count(words.begin(), words.end(), word); };
    for (u32 i = 0; i < 4; ++i) {
        CHECK(count(NativeRegisterCopy(0, 176 + i, 1, 232 + i)) == 1);
        CHECK(count(NativeRegisterCopy(1, 232 + i, 0, 176 + i)) == 1);
    }
    // The texel fetch (Maxwell TLDS) writes and reads the borrowed register.
    const u64 fetch = FindMaxwell(lowered, 0xda, 56);
    REQUIRE(fetch != 0);
    CHECK((fetch & 0xff) == 176);
    CHECK(((fetch >> 8) & 0xff) == 176);
}

namespace {
class LoweredEnvironment final : public Tests::FakeEnvironment {
public:
    explicit LoweredEnvironment(std::span<const u64> instructions_) : instructions{instructions_} {}

    u64 ReadInstruction(u32 address) override {
        return Tests::LoweredInstruction(instructions, address).value_or(0);
    }
    bool HasNativeInstructions() const override { return true; }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::R32_UINT;
    }
    bool IsTexturePixelFormatInteger(u32) override { return true; }
    std::array<u32, 3> WorkgroupSize() const override { return {64, 1, 1}; }

private:
    std::span<const u64> instructions;
};
TEST_CASE("Ampere captured Yoshi constant LEA negates the base without emitting subtraction carry",
          "[video_core][ampere]") {
    const std::array<Instruction, 2> code{{
        {{0x05057a11, 0x8000ac00, 0x078e18ff, 0x000fe200}}, EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    const u64 scaled = FindMaxwell(lowered, 0x5c18 >> 1, 49);
    REQUIRE(scaled != 0);
    REQUIRE(((scaled >> 48) & 1) == 1);
    REQUIRE(((scaled >> 39) & 31) == 3);
    REQUIRE((scaled & 255) == 5);
    REQUIRE(((scaled >> 8) & 255) == 5);
    auto positive = code;
    positive[0].words[1] &= 0x7fffffffU;
    const auto added = LowerToMaxwell(positive);
    REQUIRE(static_cast<bool>(added));
    REQUIRE(((FindMaxwell(added, 0x5c18 >> 1, 49) >> 48) & 1) == 0);
    auto carry = code;
    carry[0].words[2] = 0x078018ff;
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(carry)));
    auto unverified = code;
    unverified[0].words[1] |= 1U << 30;
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(unverified)));
}
} // namespace

TEST_CASE("Shadowed registers keep their values across instructions that borrow their quartet",
          "[video_core][ampere]") {
    // R228 (UR12's mirror) and R249 (scratch) are guest registers here; each instruction that
    // touches one borrows R176-R179, which the guest also uses.
    const std::array<Instruction, 7> code{{
        {{0xffec7981, 0x00002004, 0x0c1e8b00, 0x000f2200}}, // LDG.E.64 R236, desc[UR4]
        {{0x00b07802, 0x5678, 0x00000f00, 0}},              // MOV R176, 0x5678
        {{0x00e47802, 0x1234, 0x00000f00, 0}},              // MOV R228, 0x1234
        {{0x1bf97221, 0x00000028, 0x00010000, 0x000fe200}}, // FADD R249, R27, R40
        {{0x02007386, 0x000000e4, 0x0010a900, 0}},          // STG.E [R2.64], R228
        {{0x02007386, 0x000000b0, 0x0010a900, 0}},          // STG.E [R2.64], R176
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));

    LoweredEnvironment env{lowered.instructions};
    Shader::ObjectPool<Shader::IR::Inst> pool;
    Shader::IR::Block block{pool};
    Shader::IR::Program program;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    const u32 last = static_cast<u32>(lowered.instructions.size() - 1);
    Shader::Maxwell::Translate(env, &block, 0x50, Tests::LoweredAddress(last));
    Shader::Optimization::SsaRewritePass(program);
    Shader::Optimization::ConstantPropagationPass(env, program);
    std::vector<u32> stored;
    for (const Shader::IR::Inst& inst : block) {
        if (inst.GetOpcode() != Shader::IR::Opcode::WriteGlobal32) continue;
        REQUIRE(inst.Arg(1).IsImmediate());
        stored.push_back(inst.Arg(1).U32());
    }
    CHECK(stored == std::vector<u32>{0x1234, 0x5678});
}

TEST_CASE("Yoshi predicated LDG zero fills without reading an inactive address",
          "[video_core][ampere][yoshi_ldg]") {
    for (u32 size : {0U, 4U, 5U, 6U})
        for (u32 destination : {28U, 44U})
            for (u32 execution : {1U, 7U, 9U})
                for (u32 memory_predicate : {1U, 9U, 15U}) {
                    Instruction native{{0x2c1c7381, 0x800, 0x001e8100, 0x000ea200}};
                    native.words[0] = (native.words[0] & ~0x00fff000U) |
                        (destination << 16) | (execution << 12);
                    native.words[2] = (native.words[2] & ~0xe0fU) | (size << 9) |
                        (7U - (memory_predicate & 7)) | ((memory_predicate & 8U) ? 8U : 0U);
                    const auto lowered = LowerToMaxwell(std::array{native, EXIT});
                    INFO(lowered.error);
                    REQUIRE(lowered);
                    const u32 components = size < 4 ? 1U : 1U << (size - 4);
                    for (bool p1 : {false, true}) {
                        std::array<u32, 256> registers{};
                        registers[44] = 0x12340000;
                        registers[45] = 0x42;
                        const auto before = registers;
                        bool read_memory = false;
                        for (u64 word : lowered.instructions) {
                            const u32 predicate = static_cast<u32>((word >> 16) & 15);
                            const bool condition = ((predicate & 7) == 7 || p1) != bool(predicate & 8);
                            if ((word >> 48) == 0xe240) {
                                if (condition) break; // Whole-instruction execution guard.
                                continue;
                            }
                            if (!condition) continue;
                            if ((word >> 48) == 0xe300) break;
                            const u32 target = static_cast<u32>(word & 255);
                            if ((word >> 56) == 1) {
                                registers[target] = static_cast<u32>(word >> 20);
                            } else if ((word >> 48) == 0x5c98) {
                                registers[target] = registers[(word >> 20) & 255];
                            } else {
                                REQUIRE((word & 0xfff0000000000000ULL) == 0xeed0000000000000ULL);
                                REQUIRE(((word >> 8) & 255) == 44);
                                CHECK(registers[44] == before[44]);
                                CHECK(registers[45] == before[45]);
                                read_memory = true;
                                for (u32 i = 0; i < components; ++i)
                                    registers[target + i] = 0xabcdef00U + i;
                            }
                        }
                        const bool active = ((execution & 7) == 7 || p1) != bool(execution & 8);
                        const bool load = ((memory_predicate & 7) == 7 || p1) != bool(memory_predicate & 8);
                        CHECK(read_memory == (active && load));
                        for (u32 i = 0; i < components; ++i)
                            CHECK(registers[destination + i] == (active
                                ? (load ? 0xabcdef00U + i : 0U) : before[destination + i]));
                    }
                }
}

TEST_CASE("Yoshi immediate signed integer converts to half precision",
          "[video_core][ampere][yoshi_i2f]") {
    for (u32 format : {1U, 2U})
        for (u32 rounding = 0; rounding < 4; ++rounding) {
            Instruction native{{0x00197906, 0xffffffffU, 0x00200c00, 0x000fe200}};
            native.words[2] = 0x00200400U | (format << 11) | (rounding << 14);
            const auto lowered = LowerToMaxwell(std::array{native, EXIT});
            REQUIRE(lowered);
            const u64 conversion = FindMaxwell(lowered, 0x5cb, 52);
            CHECK(((conversion >> 8) & 3) == format);
            CHECK(((conversion >> 10) & 3) == 2); // 32-bit integer source
            CHECK(((conversion >> 13) & 1) == 1); // signed
            CHECK(((conversion >> 39) & 3) == rounding);
            CHECK(((conversion >> 20) & 255) == 250); // the immediate's scratch register
        }
    for (u32 format : {0U, 3U}) {
        const Instruction invalid{{0x00197906, 0xffffffffU,
                                   0x00200400U | (format << 11), 0x000fe200}};
        CHECK_FALSE(LowerToMaxwell(std::array{invalid, EXIT}));
    }
}
TEST_CASE("Ampere three-input IADD3 preserves negative immediates", "[video_core][ampere]") {
    // GrassCullGrid's R4 + (-1) + R7 selects the grid level. Bit 63 is the literal's sign bit.
    for (const u32 literal : {0xffffffffU, 0xfffffffeU, 0x80000000U, 0x7fffffffU, 17U}) {
        const std::array<Instruction, 2> code{{
            {{0x04047810, literal, 0x07ffe007, 0x000fc400}},
            EXIT,
        }};
        const auto lowered = LowerToMaxwell(code);
        REQUIRE(static_cast<bool>(lowered));
        const u64 add = FindMaxwell(lowered, 0x5c1, 52);
        REQUIRE(add != 0);
        CHECK(((add >> 48) & 1) == 0);
        CHECK(((add >> 49) & 1) == 0);
        const u64 move = FindMaxwell(lowered, 0x010, 52);
        CHECK(static_cast<u32>(move >> 20) == literal);
    }
}

TEST_CASE("Ampere three-input IADD3 retains register source negation", "[video_core][ampere]") {
    const std::array<Instruction, 2> code{{
        {{0x04047210, 0x80000005, 0x07ffe907, 0x000fc400}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    REQUIRE(static_cast<bool>(lowered));
    std::vector<u64> adds;
    for (const u64 word : lowered.instructions) {
        if ((word >> 52) == 0x5c1) adds.push_back(word);
    }
    REQUIRE(adds.size() == 2);
    CHECK(((adds[0] >> 48) & 1) == 1);
    CHECK(((adds[0] >> 49) & 1) == 1);
    CHECK(((adds[1] >> 48) & 1) == 1);
}

TEST_CASE("Ampere convergence-state markers lower to nothing", "[video_core][ampere]") {
    const std::array<Instruction, 4> code{{
        {{0x1a0f7f55, 0x00000000, 0x00000000, 0x000fe200}},
        {{0x1a0f7f56, 0x00000000, 0x00100000, 0x000fe400}},
        {{0x1a0f7f56, 0x00000000, 0x00000000, 0x000fe400}},
        EXIT,
    }};
    const std::array<Instruction, 1> exit_only{{EXIT}};
    const auto lowered = LowerToMaxwell(code);
    const auto reference = LowerToMaxwell(exit_only);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    REQUIRE(static_cast<bool>(reference));
    CHECK(lowered.instructions == reference.instructions);
}

TEST_CASE("Ampere FSWZADD.NDV keeps its swizzle and its NDV bit", "[video_core][ampere]") {
    const std::array<Instruction, 2> code{{
        {{0x0c0c7822, 0x000000cc, 0x00002049, 0x001fc600}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const u64 swizzled = FindMaxwell(lowered, 0x50f8, 48);
    REQUIRE(swizzled != 0);
    CHECK(((swizzled >> 20) & 0xff) == 0x49);
    CHECK(((swizzled >> 28) & 0xff) == 0xcc);
    CHECK(((swizzled >> 38) & 1) == 1);

    auto without_ndv = code;
    without_ndv[0].words[2] &= ~0x2000U;
    const auto lowered_without_ndv = LowerToMaxwell(without_ndv);
    INFO(lowered_without_ndv.error);
    REQUIRE(static_cast<bool>(lowered_without_ndv));
    CHECK(FindMaxwell(lowered_without_ndv, 0x50f8, 48) == (swizzled & ~(u64{1} << 38)));

    auto zero_b = code;
    zero_b[0].words[2] = 0x000020ff;
    const auto lowered_zero_b = LowerToMaxwell(zero_b);
    INFO(lowered_zero_b.error);
    REQUIRE(static_cast<bool>(lowered_zero_b));
    CHECK(((FindMaxwell(lowered_zero_b, 0x50f8, 48) >> 20) & 0xff) == 0xff);
    auto other_modifier = code;
    other_modifier[0].words[2] |= 0x4000;
    CHECK(LowerToMaxwell(other_modifier).error == "native swizzled add mode");
}

TEST_CASE("Ampere convergence-state markers write no register", "[video_core][ampere]") {
    for (const u32 marker : {0xf55U, 0xf56U}) {
        INFO(marker);
        const std::array<Instruction, 5> callee{{
            {{0x00007802, 0x20, 0x00000f00, 0}},
            {{0x00007944, 0x10, 0x03c00000, 0}},
            {{0x0000794d, 0, 0x03800000, 0}},
            {{0x00007000U | marker, 0, 0, 0}},
            {{0x00007950, 0xffffffb0, 0x03c3ffff, 0}},
        }};
        const auto lowered_callee = LowerToMaxwell(callee);
        INFO(lowered_callee.error);
        CHECK(static_cast<bool>(lowered_callee));

        const std::array<Instruction, 5> gather{{
            {{0x00087802, 0x01ff0002, 0x00000f00, 0x000fe400}},
            {{0x00097802, 0x01000001, 0x00000f00, 0x000fe400}},
            {{0x00087000U | marker, 0, 0, 0}},
            {{0x040a7b63, 0x33800408, 0x041e2f08, 0x100fc200}},
            EXIT,
        }};
        const auto lowered_gather = LowerToMaxwell(gather);
        INFO(lowered_gather.error);
        CHECK(static_cast<bool>(lowered_gather));
    }
}

TEST_CASE("Ampere TEX.NDV becomes Maxwell TEX.NDV", "[video_core][ampere]") {
    const std::array<Instruction, 2> code{{
        {{0x4a0c7b60, 0x5080120c, 0x001e21ff, 0x00014200}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const u64 tex = FindMaxwell(lowered, 0x30, 58);
    REQUIRE(tex != 0);
    CHECK(((tex >> 28) & 7) == 4);
    CHECK(((tex >> 35) & 1) == 1);
}

TEST_CASE("Ampere MOV with a one-lane quad mask writes only that lane", "[video_core][ampere]") {
    const std::array<Instruction, 2> code{{
        {{0x00102202, 0x0000000c, 0x00000200, 0x000fc800}},
        EXIT,
    }};
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    CHECK(CountMaxwell(lowered, 0xf0c8, 48) == 1);
    const u64 lane = FindMaxwell(lowered, 0x010, 52);
    CHECK(static_cast<u32>(lane >> 20) == 1);
    const u64 compare = FindMaxwell(lowered, 0x5b6, 52);
    REQUIRE(compare != 0);
    CHECK(((compare >> 3) & 7) == 6);
    CHECK(((compare >> 39) & 15) == 2);
    CHECK(((compare >> 49) & 7) == 2);
    const u64 move = FindMaxwell(lowered, 0x5c98, 48);
    REQUIRE(move != 0);
    CHECK(((move >> 16) & 15) == 6);
    CHECK((move & 0xff) == 16);
    CHECK(((move >> 20) & 0xff) == 12);

    const std::array<Instruction, 2> two_lanes{{
        {{0x00107202, 0x0000000c, 0x00000300, 0x000fc800}},
        EXIT,
    }};
    REQUIRE(!static_cast<bool>(LowerToMaxwell(two_lanes)));
}

namespace {
using Shader::IR::Opcode;
using Lanes = std::array<u64, 4>;

constexpr Instruction Mov(u32 reg, u32 value) {
    return Instruction{{0x00007802U | (reg << 16), value, 0x00000f00, 0}};
}
constexpr Instruction Store(u32 reg) {
    return Instruction{{0x02007386, reg, 0x0010a900, 0}};
}
u32 Low(double value) {
    return static_cast<u32>(std::bit_cast<u64>(value));
}
u32 High(double value) {
    return static_cast<u32>(std::bit_cast<u64>(value) >> 32);
}

class EvaluatedEnvironment final : public Tests::FakeEnvironment {
public:
    EvaluatedEnvironment(std::span<const u64> instructions_, std::map<u32, u32> cbuf_)
        : instructions{instructions_}, cbuf{std::move(cbuf_)} {}

    u64 ReadInstruction(u32 address) override {
        return Tests::LoweredInstruction(instructions, address).value_or(0);
    }
    u32 ReadCbufValue(u32 bank, u32 offset) override {
        const auto it = cbuf.find((bank << 16) | offset);
        return it != cbuf.end() ? it->second : 0;
    }
    bool HasNativeInstructions() const override { return true; }
    std::array<u32, 3> WorkgroupSize() const override { return {64, 1, 1}; }

private:
    std::span<const u64> instructions;
    std::map<u32, u32> cbuf;
};

class IrEvaluator {
public:
    IrEvaluator(Shader::Environment& env_, u32 active_, bool helper_)
        : env{env_}, active{active_}, helper{helper_} {}

    Lanes Eval(const Shader::IR::Value& value, u32 lane) {
        if (value.IsImmediate()) return {Immediate(value)};
        const Shader::IR::Inst* inst = value.InstRecursive();
        const auto key = std::make_pair(inst, lane);
        if (const auto it = cache.find(key); it != cache.end()) return it->second;
        const Lanes result = Compute(*inst, lane);
        cache.emplace(key, result);
        return result;
    }

private:
    static u64 Immediate(const Shader::IR::Value& value) {
        switch (value.Type()) {
        case Shader::IR::Type::U1: return value.U1();
        case Shader::IR::Type::U32: return value.U32();
        case Shader::IR::Type::F32: return std::bit_cast<u32>(value.F32());
        case Shader::IR::Type::U64: return value.U64();
        case Shader::IR::Type::F64: return std::bit_cast<u64>(value.F64());
        default: FAIL("unsupported immediate type"); return 0;
        }
    }

    Lanes Compute(const Shader::IR::Inst& inst, u32 lane) {
        const auto u = [&](size_t i) { return static_cast<u32>(Eval(inst.Arg(i), lane)[0]); };
        const auto s = [&](size_t i) { return static_cast<s32>(u(i)); };
        const auto f = [&](size_t i) { return std::bit_cast<f32>(u(i)); };
        const auto d = [&](size_t i) { return std::bit_cast<f64>(Eval(inst.Arg(i), lane)[0]); };
        const auto single = [](f32 value) -> Lanes { return {std::bit_cast<u32>(value)}; };
        const auto dual = [](f64 value) -> Lanes { return {std::bit_cast<u64>(value)}; };
        const auto extract = [](u32 base, u32 offset, u32 count) {
            const u32 shifted = base >> offset;
            return count >= 32 ? shifted : shifted & ((1U << count) - 1);
        };
        switch (inst.GetOpcode()) {
        case Opcode::Identity: case Opcode::BitCastU32F32: case Opcode::BitCastF32U32:
        case Opcode::BitCastU64F64: case Opcode::BitCastF64U64:
            return Eval(inst.Arg(0), lane);
        case Opcode::CompositeConstructU32x2: case Opcode::CompositeConstructU32x3:
        case Opcode::CompositeConstructU32x4: case Opcode::CompositeConstructF32x2:
        case Opcode::CompositeConstructF32x3: case Opcode::CompositeConstructF32x4: {
            Lanes result{};
            for (size_t i = 0; i < inst.NumArgs(); ++i) result[i] = u(i);
            return result;
        }
        case Opcode::CompositeExtractU32x2: case Opcode::CompositeExtractU32x3:
        case Opcode::CompositeExtractU32x4: case Opcode::CompositeExtractF32x2:
        case Opcode::CompositeExtractF32x3: case Opcode::CompositeExtractF32x4:
            return {Eval(inst.Arg(0), lane)[inst.Arg(1).U32()]};
        case Opcode::SelectU1: case Opcode::SelectU32: case Opcode::SelectF32:
        case Opcode::SelectF64:
            return Eval(inst.Arg(u(0) ? 1 : 2), lane);
        case Opcode::LogicalOr: return {u(0) || u(1)};
        case Opcode::LogicalAnd: return {u(0) && u(1)};
        case Opcode::LogicalXor: return {(u(0) != 0) != (u(1) != 0)};
        case Opcode::LogicalNot: return {!u(0)};
        case Opcode::IEqual: return {u(0) == u(1)};
        case Opcode::INotEqual: return {u(0) != u(1)};
        case Opcode::ULessThan: return {u(0) < u(1)};
        case Opcode::SLessThan: return {s(0) < s(1)};
        case Opcode::ULessThanEqual: return {u(0) <= u(1)};
        case Opcode::SLessThanEqual: return {s(0) <= s(1)};
        case Opcode::UGreaterThan: return {u(0) > u(1)};
        case Opcode::SGreaterThan: return {s(0) > s(1)};
        case Opcode::UGreaterThanEqual: return {u(0) >= u(1)};
        case Opcode::SGreaterThanEqual: return {s(0) >= s(1)};
        case Opcode::IAdd32: return {u32(u(0) + u(1))};
        case Opcode::GetCarryFromOp: {
            const Shader::IR::Inst& add = *inst.Arg(0).InstRecursive();
            REQUIRE(add.GetOpcode() == Opcode::IAdd32);
            return {(Eval(add.Arg(0), lane)[0] + Eval(add.Arg(1), lane)[0]) >> 32};
        }
        case Opcode::ISub32: return {u32(u(0) - u(1))};
        case Opcode::INeg32: return {u32(0U - u(0))};
        case Opcode::IMul32: return {u32(u(0) * u(1))};
        case Opcode::IAbs32: return {u32(s(0) < 0 ? 0U - u(0) : u(0))};
        case Opcode::ShiftLeftLogical32: return {u(1) >= 32 ? 0U : u(0) << u(1)};
        case Opcode::ShiftRightLogical32: return {u(1) >= 32 ? 0U : u(0) >> u(1)};
        case Opcode::ShiftRightArithmetic32: return {u32(s(0) >> std::min(u(1), 31U))};
        case Opcode::BitwiseAnd32: return {u(0) & u(1)};
        case Opcode::BitwiseOr32: return {u(0) | u(1)};
        case Opcode::BitwiseXor32: return {u(0) ^ u(1)};
        case Opcode::BitwiseNot32: return {u32(~u(0))};
        case Opcode::UMin32: return {std::min(u(0), u(1))};
        case Opcode::FindUMsb32: return {u(0) == 0 ? ~0U : 31U - static_cast<u32>(std::countl_zero(u(0)))};
        case Opcode::UMax32: return {std::max(u(0), u(1))};
        case Opcode::SMin32: return {u32(std::min(s(0), s(1)))};
        case Opcode::SMax32: return {u32(std::max(s(0), s(1)))};
        case Opcode::BitFieldUExtract:
            return {u(2) == 0 ? 0U : extract(u(0), u(1), u(2))};
        case Opcode::BitFieldSExtract: {
            if (u(2) == 0) return {0U};
            const u32 shift = 32 - std::min(u(2), 32U);
            return {u32(static_cast<s32>(extract(u(0), u(1), u(2)) << shift) >> shift)};
        }
        case Opcode::BitFieldInsert: {
            const u32 mask = (u(3) >= 32 ? ~0U : (1U << u(3)) - 1) << u(2);
            return {(u(0) & ~mask) | ((u(1) << u(2)) & mask)};
        }
        case Opcode::ConvertF64F32: return dual(static_cast<f64>(f(0)));
        case Opcode::ConvertF32F64: return single(static_cast<f32>(d(0)));
        case Opcode::FPAbs32: return single(std::fabs(f(0)));
        case Opcode::FPNeg32: return single(-f(0));
        case Opcode::FPAbs64: return dual(std::fabs(d(0)));
        case Opcode::FPNeg64: return dual(-d(0));
        case Opcode::FPAdd64: return dual(d(0) + d(1));
        case Opcode::FPMul64: return dual(d(0) * d(1));
        case Opcode::FPFma64: return dual(std::fma(d(0), d(1), d(2)));
        case Opcode::PackDouble2x32: {
            const Lanes halves = Eval(inst.Arg(0), lane);
            return {(halves[0] & 0xffffffff) | (halves[1] << 32)};
        }
        case Opcode::UnpackDouble2x32: {
            const u64 value = Eval(inst.Arg(0), lane)[0];
            return {value & 0xffffffff, value >> 32};
        }
        case Opcode::GetCbufU32: case Opcode::GetCbufF32: return {env.ReadCbufValue(u(0), u(1))};
        case Opcode::LaneId: return {lane};
        case Opcode::IsHelperInvocation: return {helper};
        case Opcode::SubgroupBallot: {
            u32 ballot = 0;
            for (u32 other = 0; other < 32; ++other)
                if (((active >> other) & 1) && Eval(inst.Arg(0), other)[0]) ballot |= 1U << other;
            return {ballot};
        }
        case Opcode::VoteAny: {
            bool any = false;
            for (u32 other = 0; other < 32; ++other)
                any = any || (((active >> other) & 1) && Eval(inst.Arg(0), other)[0]);
            return {any};
        }
        case Opcode::ShuffleIndex: return Eval(inst.Arg(0), u(1) & 31);
        case Opcode::ImageFetch: case Opcode::BoundImageFetch: return {};
        default:
            FAIL("no evaluation for " << Shader::IR::NameOf(inst.GetOpcode()));
            return {};
        }
    }

    Shader::Environment& env;
    u32 active;
    bool helper;
    std::map<std::pair<const Shader::IR::Inst*, u32>, Lanes> cache;
};

struct Evaluation {
    std::vector<u32> stores;
    std::vector<Lanes> fetches;
    std::vector<std::pair<Opcode, u32>> atomics;
};

Evaluation Evaluate(std::span<const Instruction> code, std::map<u32, u32> cbuf = {},
                    u32 active = ~0U, bool helper = false) {
    const auto lowered = LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    EvaluatedEnvironment env{lowered.instructions, std::move(cbuf)};
    Shader::ObjectPool<Shader::IR::Inst> pool;
    Shader::IR::Block block{pool};
    Shader::IR::Program program;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    const u32 last = static_cast<u32>(lowered.instructions.size() - 1);
    Shader::Maxwell::Translate(env, &block, 0x50, Tests::LoweredAddress(last));
    Shader::Optimization::SsaRewritePass(program);
    Shader::Optimization::ConstantPropagationPass(env, program);
    IrEvaluator evaluator{env, active, helper};
    Evaluation result;
    for (const Shader::IR::Inst& inst : block) {
        const auto value = [&](size_t i) { return static_cast<u32>(evaluator.Eval(inst.Arg(i), 0)[0]); };
        switch (inst.GetOpcode()) {
        case Opcode::WriteGlobal32:
            result.stores.push_back(value(1));
            break;
        case Opcode::ImageFetch: case Opcode::BoundImageFetch: {
            const Lanes coords = evaluator.Eval(inst.Arg(1), 0);
            const Lanes offsets = evaluator.Eval(inst.Arg(2), 0);
            result.fetches.push_back({coords[0], coords[1], offsets[0], offsets[1]});
            break;
        }
        case Opcode::GlobalAtomicSMin32: case Opcode::GlobalAtomicUMin32:
            result.atomics.emplace_back(inst.GetOpcode(), value(1));
            break;
        default:
            break;
        }
    }
    return result;
}

std::vector<Instruction> Program(std::initializer_list<Instruction> body) {
    std::vector<Instruction> code{body};
    code.push_back(EXIT);
    return code;
}
}

TEST_CASE("TotK SGXT extends the low Rb bits of Ra", "[video_core][ampere][totk]") {
    const auto expected = [](u32 value, u32 count, bool sign) {
        const u32 bits = std::min(count, 32U);
        if (bits == 0 || bits == 32) return bits == 0 ? 0U : value;
        const u32 mask = (1U << bits) - 1;
        const bool negative = sign && ((value >> (bits - 1)) & 1);
        return negative ? value | ~mask : value & mask;
    };
    for (const bool sign : {false, true})
        for (const u32 count : {0U, 1U, 7U, 16U, 31U, 32U, 33U, 255U, 0x10000U})
            for (const u32 value : {0x8000c3a5U, 0x7fff4c5aU}) {
                INFO("sign " << sign << " count " << count << " value " << value);
                const Instruction sgxt{{0x1510721a, 0x10, sign ? 0x200U : 0U, 0x000fe400}};
                const auto code = Program({Mov(0x15, value), Mov(0x10, count), sgxt, Store(0x10)});
                CHECK(Evaluate(code).stores == std::vector<u32>{expected(value, count, sign)});
            }
    for (const Instruction unsupported : {Instruction{{0x1510721a, 0x110, 0, 0x000fe400}},
                                          Instruction{{0x1510721a, 0x10, 0x400, 0x000fe400}},
                                          Instruction{{0x15ff721a, 0x10, 0, 0x000fe400}}}) {
        const auto code = Program({unsupported});
        CHECK_FALSE(static_cast<bool>(LowerToMaxwell(code)));
    }
}

TEST_CASE("TotK F2F converts between single and double precision", "[video_core][ampere][totk]") {
    const auto widen = [](f32 value, u32 modifiers) {
        const auto stores = Evaluate(Program({Mov(2, std::bit_cast<u32>(value)),
                                              {{0x002c7310, 2 | modifiers, 0x00201800, 0}},
                                              Store(0x2c), Store(0x2d)}))
                                .stores;
        REQUIRE(stores.size() == 2);
        return std::bit_cast<f64>(stores[0] | (u64{stores[1]} << 32));
    };
    CHECK(widen(-2.5f, 0) == -2.5);
    CHECK(widen(-2.5f, 0x40000000) == 2.5);
    CHECK(widen(3.0f, 0x80000000) == -3.0);
    const auto narrow = [](f64 value, u32 modifiers) {
        const auto stores =
            Evaluate(Program({Mov(8, Low(value)), Mov(9, High(value)),
                              {{0x00127310, 8 | modifiers, 0x00301000, 0}}, Store(0x12)}))
                .stores;
        REQUIRE(stores.size() == 1);
        return std::bit_cast<f32>(stores[0]);
    };
    CHECK(narrow(-6.75, 0) == -6.75f);
    CHECK(narrow(-6.75, 0x40000000) == 6.75f);
    CHECK(narrow(0.125, 0x80000000) == -0.125f);
    for (const Instruction unsupported : {Instruction{{0x002d7310, 2, 0x00201800, 0}},
                                          Instruction{{0x00127310, 9, 0x00301000, 0}},
                                          Instruction{{0x00127310, 0xfe, 0x00301000, 0}},
                                          Instruction{{0x01127310, 8, 0x00301000, 0}},
                                          Instruction{{0x00127310, 0x108, 0x00301000, 0}},
                                          Instruction{{0x002c7310, 2, 0x00202800, 0}}}) {
        const auto code = Program({unsupported});
        CHECK_FALSE(static_cast<bool>(LowerToMaxwell(code)));
    }
}

TEST_CASE("TotK DMUL, DADD and DFMA keep their operand slots", "[video_core][ampere][totk]") {
    struct Case {
        Instruction instruction;
        std::vector<std::pair<u32, f64>> registers;
        std::vector<std::pair<u32, f64>> constants;
        u32 dest;
        f64 expected;
    };
    const std::vector<Case> cases{
        {{{0x2c2c7a28, 0x00400000, 0, 0}}, {{44, 1.5}}, {{0, 2.25}}, 44, 3.375},
        {{{0x24207228, 0x20, 0, 0}}, {{36, -0.5}, {32, 6.0}}, {}, 32, -3.0},
        {{{0x221a722b, 0x1a, 0x0c, 0}}, {{34, 1.5}, {26, 4.0}, {12, 0.25}}, {}, 26, 6.25},
        {{{0x2a267a2b, 0x00400200, 0x2c, 0}}, {{42, 3.0}, {44, -1.0}}, {{8, 0.5}}, 38, 0.5},
        {{{0x2a2e762b, 0x00400200, 0x2e, 0}}, {{42, 3.0}, {46, 2.0}}, {{8, 0.5}}, 46, 6.5},
        {{{0x2c2e7229, 0, 0x2e, 0}}, {{44, 1.25}, {46, 2.5}}, {}, 46, 3.75},
        {{{0x26347629, 0x00400600, 0, 0}}, {{38, 0.75}}, {{24, 8.0}}, 52, 8.75},
    };
    for (const Case& test : cases) {
        INFO("instruction " << std::hex << test.instruction.words[0]);
        std::vector<Instruction> code;
        for (const auto& [reg, value] : test.registers) {
            code.push_back(Mov(reg, Low(value)));
            code.push_back(Mov(reg + 1, High(value)));
        }
        code.insert(code.end(), {test.instruction, Store(test.dest), Store(test.dest + 1), EXIT});
        std::map<u32, u32> cbuf;
        for (const auto& [offset, value] : test.constants) {
            cbuf[(1U << 16) | offset] = Low(value);
            cbuf[(1U << 16) | (offset + 4)] = High(value);
        }
        const auto stores = Evaluate(code, cbuf).stores;
        REQUIRE(stores.size() == 2);
        CHECK(std::bit_cast<f64>(stores[0] | (u64{stores[1]} << 32)) == test.expected);
    }
    for (const Instruction unsupported : {Instruction{{0x2c2d7a28, 0x00400000, 0, 0}},
                                          Instruction{{0x2c2b7228, 0x20, 0, 0}},
                                          Instruction{{0x24207228, 0x21, 0, 0}},
                                          Instruction{{0x24207228, 0x80000020, 0, 0}},
                                          Instruction{{0x2a267a2b, 0x00400100, 0x2c, 0}},
                                          Instruction{{0x2a267a2b, 0x00400200, 0x2d, 0}},
                                          Instruction{{0x2c2e7229, 0x10, 0x2e, 0}},
                                          Instruction{{0x2c2e7229, 0, 0x12e, 0}},
                                          Instruction{{0x221a722b, 0x1a, 0x0d, 0}}}) {
        INFO("instruction " << std::hex << unsupported.words[0] << ' ' << unsupported.words[1]);
        const auto code = Program({unsupported});
        CHECK_FALSE(static_cast<bool>(LowerToMaxwell(code)));
    }
}

TEST_CASE("TotK TLD.LZ with AOFFI fetches at the packed texel offsets",
          "[video_core][ampere][totk]") {
    const Instruction fetch{{0x04047b66, 0x30000c02, 0x049e18ff, 0x000f4200}};
    const auto result = Evaluate(Program({Mov(4, 11), Mov(5, 22), Mov(2, 0x5d), fetch, Store(4)}));
    REQUIRE(result.fetches.size() == 1);
    CHECK(result.fetches[0] == Lanes{11, 22, 0xfffffffd, 5});
    Instruction odd = fetch;
    odd.words[0] = 0x05047b66;
    const auto code = Program({odd});
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(code)));
}

TEST_CASE("TotK S2R SR_THREAD_KILL reads all ones in helper invocations only",
          "[video_core][ampere][totk]") {
    const auto code = Program({{{0x00107919, 0, 0x00001300, 0x000e2200}}, Store(0x10)});
    CHECK(Evaluate(code, {}, ~0U, false).stores == std::vector<u32>{0});
    CHECK(Evaluate(code, {}, ~0U, true).stores == std::vector<u32>{0xffffffff});
}

TEST_CASE("TotK REDUX.MIN.S32 takes the signed minimum over the active lanes",
          "[video_core][ampere][totk]") {
    const auto reduce = [](u32 mode, u32 active) {
        const auto code = Program({{{0x00007919, 0, 0, 0x000f6800}},
                                   {{0x00007810, 0xfffffff0, 0x07ffe0ff, 0x000fc400}},
                                   {{0x000573c4, 0, mode, 0x001e2400}},
                                   {{0x00107c02, 5, 0x08000f00, 0}},
                                   Store(0x10)});
        const auto stores = Evaluate(code, {}, active).stores;
        REQUIRE(stores.size() == 1);
        return stores[0];
    };
    const auto minimum = [](u32 active, bool sign) {
        u32 result = ~0U;
        s32 signed_result = 0x7fffffff;
        for (u32 lane = 0; lane < 32; ++lane) {
            if (!((active >> lane) & 1)) continue;
            result = std::min(result, lane - 16);
            signed_result = std::min(signed_result, static_cast<s32>(lane) - 16);
        }
        return sign ? static_cast<u32>(signed_result) : result;
    };
    for (const u32 active : {~0U, 0xfff00000U, (1U << 3) | (1U << 30), 1U << 17}) {
        INFO("active " << std::hex << active);
        CHECK(reduce(0x10200, active) == minimum(active, true));
        CHECK(reduce(0x10000, active) == minimum(active, false));
    }
}

TEST_CASE("TotK RED.MIN.S32 on a uniform address stays a signed atomic",
          "[video_core][ampere][totk]") {
    for (const bool sign : {true, false}) {
        const Instruction reduction{{0xff00798e, 1, sign ? 0x0c90e304U : 0x0c90e104U, 0x000fe200}};
        const auto atomics = Evaluate(Program({Mov(1, 0xfffffff9), reduction})).atomics;
        REQUIRE(atomics.size() == 1);
        CHECK(atomics[0].first == (sign ? Opcode::GlobalAtomicSMin32 : Opcode::GlobalAtomicUMin32));
        CHECK(atomics[0].second == 0xfffffff9);
    }
}

TEST_CASE("TotK UIMAD.WIDE.U32 with an immediate multiplies into a uniform pair",
          "[video_core][ampere][totk]") {
    const auto wide = [](u32 dest, u32 a, u32 immediate, u32 c) {
        return Instruction{{0x000078a5 | (dest << 16) | (a << 24), immediate, 0x0f8e0000 | c, 0x000fe400}};
    };
    const auto product = [&](u32 dest, u32 a, u32 a_value, u32 factor, u32 c, u64 addend, bool uniform_factor) {
        Instruction multiply = wide(dest, a, factor, c);
        if (uniform_factor) multiply = {{(multiply.words[0] & ~0xfffU) | 0x2a5, 12, multiply.words[2], 0x000fe400}};
        const auto code = Program({Mov(2, a_value), RegisterToUniform(a), Mov(2, static_cast<u32>(addend)),
                                   RegisterToUniform(10), Mov(2, static_cast<u32>(addend >> 32)),
                                   RegisterToUniform(11), Mov(2, factor), RegisterToUniform(12), multiply,
                                   {{0x00107c02, dest, 0x08000f00, 0}},
                                   {{0x00117c02, dest + 1, 0x08000f00, 0}}, Store(0x10), Store(0x11)});
        const auto stores = Evaluate(code).stores;
        REQUIRE(stores.size() == 2);
        return stores[0] | (u64{stores[1]} << 32);
    };
    for (const u32 immediate : {0x88888889U, 0xffffffffU, 0x0001ffffU, 15U})
        for (const u32 a_value : {0U, 1U, 15U, 0x7fffffffU, 0xffffffffU, 0x12345678U})
            for (const u64 addend : {u64{0}, u64{0xfedcba9876543210}, ~u64{0}})
                for (const bool uniform_factor : {false, true}) {
                    INFO(std::hex << "a " << a_value << " factor " << immediate << " addend " << addend
                                  << " uniform factor " << uniform_factor);
                    const u64 expected = u64{a_value} * immediate;
                    CHECK(product(6, 4, a_value, immediate, 63, addend, uniform_factor) == expected);
                    CHECK(product(6, 9, a_value, immediate, 63, addend, uniform_factor) == expected);
                    CHECK(product(8, 4, a_value, immediate, 10, addend, uniform_factor) == expected + addend);
                }
    const auto guest_register = Evaluate(Program({Mov(220, 0x1234), wide(4, 63, 0x88888889, 63), Store(220)}));
    CHECK(guest_register.stores == std::vector<u32>{0x1234});
    for (const Instruction unsupported : {Instruction{{0x060408a5, 0x88888889, 0x0f8e003f, 0x000fe400}},
                                          Instruction{{0x060578a5, 0x88888889, 0x0f8e003f, 0x000fe400}},
                                          Instruction{{0x400478a5, 0x88888889, 0x0f8e003f, 0x000fe400}},
                                          Instruction{{0x060478a5, 0x88888889, 0x0f8e0009, 0x000fe400}},
                                          Instruction{{0x060478a5, 0x88888889, 0x0f8e013f, 0x000fe400}}}) {
        INFO(std::hex << unsupported.words[0] << " " << unsupported.words[2]);
        const auto code = Program({unsupported});
        CHECK_FALSE(static_cast<bool>(LowerToMaxwell(code)));
    }
}
