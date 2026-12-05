// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/maxwell/decode.h"
#include "shader_recompiler/frontend/maxwell/instruction.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/impl.h"
#include "tests/video_core/shader_test_environment.h"

namespace {
namespace IR = Shader::IR;
using IR::Opcode;

constexpr f32 Inf = std::numeric_limits<f32>::infinity();
constexpr f32 NaN = std::numeric_limits<f32>::quiet_NaN();

class FmzEnvironment final : public Tests::FakeEnvironment {
public:
    u64 ReadInstruction(u32) override { throw std::logic_error("Unexpected instruction read"); }
    u32 ReadCbufValue(u32, u32) override { throw std::logic_error("Unexpected cbuf read"); }
};

f64 HalfValue(u16 bits) {
    const int exponent = (bits >> 10) & 31;
    const f64 fraction = bits & 1023;
    const f64 magnitude = exponent == 31
                              ? (fraction == 0 ? std::numeric_limits<f64>::infinity()
                                               : std::numeric_limits<f64>::quiet_NaN())
                              : std::ldexp(exponent == 0 ? fraction : fraction + 1024,
                                           exponent == 0 ? -24 : exponent - 25);
    return (bits & 0x8000) != 0 ? -magnitude : magnitude;
}

// The test values are exact in binary16, so no rounding is needed.
u16 HalfBits(f64 value) {
    for (u32 bits = 0; bits < 65536; ++bits) {
        const f64 half = HalfValue(static_cast<u16>(bits));
        if (half == value || (std::isnan(value) && std::isnan(half))) {
            return static_cast<u16>(bits);
        }
    }
    throw std::logic_error("Value is not exact in binary16");
}

u32 Halves(f64 low, f64 high) {
    return HalfBits(low) | u32{HalfBits(high)} << 16;
}

f64 Saturate(f64 value) {
    return std::isnan(value) ? 0.0 : std::clamp(value, 0.0, 1.0);
}

// Translates one instruction writing R0 from R2 (a), R3 (b) and R4 (c), and evaluates the IR with
// the GPU's results: FPSaturate turns NaN into 0, as the hardware's .SAT does.
struct FmzProgram {
    Shader::ObjectPool<IR::Inst> pool{1024};
    IR::Block block{pool};
    FmzEnvironment env;
    Shader::Maxwell::TranslatorVisitor visitor{env, block};
    std::unordered_map<const IR::Inst*, u32> values;
    std::array<u32, IR::NUM_REGS> registers{};
    std::array<bool, 7> predicates{};
    struct Guard {
        size_t instruction;
        Shader::Maxwell::Predicate predicate;
    };
    std::unordered_map<const IR::Inst*, Guard> guards;
    size_t translated_instructions = 0;
    mutable std::array<u32, 0x1000> shared{};

    u32 Value(const IR::Value& value) const {
        if (!value.IsImmediate()) {
            return values.at(value.InstRecursive());
        }
        switch (value.Type()) {
        case IR::Type::U1:
            return value.U1();
        case IR::Type::U32:
            return value.U32();
        case IR::Type::F32:
            return std::bit_cast<u32>(value.F32());
        default:
            throw std::logic_error("Unsupported immediate");
        }
    }

    u32 Evaluate(const IR::Inst& inst) const {
        const auto a = [&](size_t index) { return Value(inst.Arg(index)); };
        const auto f = [&](size_t index) -> f64 { return std::bit_cast<f32>(a(index)); };
        const auto h = [&](size_t index) { return HalfValue(static_cast<u16>(a(index))); };
        const auto f32_bits = [](f64 value) { return std::bit_cast<u32>(static_cast<f32>(value)); };
        switch (inst.GetOpcode()) {
        case Opcode::Identity:
        case Opcode::BitCastF32U32:
        case Opcode::BitCastU32F32:
        case Opcode::UnpackFloat2x16:
        case Opcode::PackFloat2x16:
            return a(0);
        case Opcode::GetRegister:
            return inst.Arg(0).Reg() == IR::Reg::RZ
                       ? 0U
                       : registers.at(static_cast<size_t>(inst.Arg(0).Reg()));
        case Opcode::GetPred:
            return inst.Arg(0).Pred() == IR::Pred::PT ||
                   predicates.at(static_cast<size_t>(inst.Arg(0).Pred()));
        case Opcode::GetZeroFromOp:
            return a(0) == 0;
        case Opcode::GetSignFromOp:
            return static_cast<s32>(a(0)) < 0;
        case Opcode::SelectU1:
        case Opcode::SelectU32:
            return a(0) != 0 ? a(1) : a(2);
        case Opcode::LogicalAnd:
            return a(0) != 0 && a(1) != 0;
        case Opcode::LogicalXor:
            return (a(0) != 0) != (a(1) != 0);
        case Opcode::LogicalNot:
            return a(0) == 0;
        case Opcode::IAdd32:
            return a(0) + a(1);
        case Opcode::ISub32:
            return a(0) - a(1);
        case Opcode::INeg32:
            return 0U - a(0);
        case Opcode::BitwiseAnd32:
            return a(0) & a(1);
        case Opcode::BitwiseOr32:
            return a(0) | a(1);
        case Opcode::BitwiseXor32:
            return a(0) ^ a(1);
        case Opcode::BitwiseNot32:
            return ~a(0);
        case Opcode::ShiftLeftLogical32:
            return a(1) < 32 ? a(0) << a(1) : 0;
        case Opcode::ShiftRightLogical32:
            return a(1) < 32 ? a(0) >> a(1) : 0;
        case Opcode::BitFieldUExtract:
            return a(2) == 0 ? 0 : (a(0) >> a(1)) & (a(2) >= 32 ? ~0U : (1U << a(2)) - 1);
        case Opcode::BitFieldInsert: {
            const u32 mask = (a(3) >= 32 ? ~0U : (1U << a(3)) - 1) << a(2);
            return (a(0) & ~mask) | ((a(1) << a(2)) & mask);
        }
        case Opcode::UMin32:
            return std::min(a(0), a(1));
        case Opcode::UMax32:
            return std::max(a(0), a(1));
        case Opcode::SharedAtomicCompareExchange32: {
            u32& word = shared.at(a(0) / 4);
            const u32 old = word;
            if (old == a(1)) {
                word = a(2);
            }
            return old;
        }
        case Opcode::IEqual:
            return a(0) == a(1);
        case Opcode::INotEqual:
            return a(0) != a(1);
        case Opcode::ULessThan:
            return a(0) < a(1);
        case Opcode::ULessThanEqual:
            return a(0) <= a(1);
        case Opcode::UGreaterThan:
            return a(0) > a(1);
        case Opcode::UGreaterThanEqual:
            return a(0) >= a(1);
        case Opcode::SLessThan:
            return static_cast<s32>(a(0)) < static_cast<s32>(a(1));
        case Opcode::SLessThanEqual:
            return static_cast<s32>(a(0)) <= static_cast<s32>(a(1));
        case Opcode::SGreaterThan:
            return static_cast<s32>(a(0)) > static_cast<s32>(a(1));
        case Opcode::SGreaterThanEqual:
            return static_cast<s32>(a(0)) >= static_cast<s32>(a(1));
        case Opcode::CompositeExtractF16x2:
            return (a(0) >> (a(1) * 16)) & 0xffff;
        case Opcode::CompositeConstructF16x2:
            return (a(0) & 0xffff) | a(1) << 16;
        case Opcode::ConvertF32F16:
            return f32_bits(h(0));
        case Opcode::ConvertF16F32:
            return HalfBits(f(0));
        case Opcode::FPOrdEqual32:
            return f(0) == f(1);
        case Opcode::LogicalOr:
            return a(0) != 0 || a(1) != 0;
        case Opcode::SelectF32:
            return a(0) != 0 ? a(1) : a(2);
        case Opcode::FPMul32:
            return f32_bits(static_cast<f32>(f(0)) * static_cast<f32>(f(1)));
        case Opcode::FPFma32:
            return f32_bits(std::fma(static_cast<f32>(f(0)), static_cast<f32>(f(1)),
                                     static_cast<f32>(f(2))));
        case Opcode::FPSaturate32:
            return f32_bits(Saturate(f(0)));
        case Opcode::FPMul16:
            return HalfBits(h(0) * h(1));
        case Opcode::FPFma16:
            return HalfBits(std::fma(h(0), h(1), h(2)));
        case Opcode::FPSaturate16:
            return HalfBits(Saturate(h(0)));
        default:
            throw std::logic_error(std::string{IR::NameOf(inst.GetOpcode())});
        }
    }

    u32 Run(u32 a, u32 b, u32 c) {
        registers.fill(0xdeadbeefU);
        predicates.fill(false);
        registers[2] = a;
        registers[3] = b;
        registers[4] = c;
        Execute();
        return registers[0];
    }

    void Execute() {
        values.clear();
        size_t instruction = std::numeric_limits<size_t>::max();
        bool skipped = false;
        for (const IR::Inst& inst : block.Instructions()) {
            if (const auto guard = guards.find(&inst); guard != guards.end()) {
                if (guard->second.instruction != instruction) {
                    instruction = guard->second.instruction;
                    const auto predicate = guard->second.predicate;
                    skipped = (predicate.index == 7 || predicates.at(predicate.index)) ==
                              predicate.negated;
                }
                if (skipped) {
                    continue;
                }
            }
            if (inst.GetOpcode() == Opcode::SetRegister) {
                registers.at(static_cast<size_t>(inst.Arg(0).Reg())) = Value(inst.Arg(1));
            } else if (inst.GetOpcode() == Opcode::SetPred) {
                predicates.at(static_cast<size_t>(inst.Arg(0).Pred())) = Value(inst.Arg(1)) != 0;
            } else if (inst.GetOpcode() != Opcode::Void) {
                values.emplace(&inst, Evaluate(inst));
            }
        }
    }
};

// Register form: R0 = R2 * R3 + R4, FMZ in bits 53-54, SAT in bit 50.
u64 FfmaReg(bool sat) {
    return u64{2} << 8 | u64{3} << 20 | u64{4} << 39 | u64{sat} << 50 | u64{2} << 53;
}

// Register form with H1_H0 swizzles and merge: FMZ in bits 37-38, SAT in bit 32.
u64 Hfma2Reg(bool sat, bool f32_addend = false) {
    return u64{2} << 8 | u64{3} << 20 | u64{sat} << 32 | u64{f32_addend} << 35 | u64{2} << 37 |
           u64{4} << 39;
}

// Register form with H1_H0 swizzles and merge: FMZ in bits 39-40, SAT in bit 32.
u64 Hmul2Reg(bool sat) {
    return u64{2} << 8 | u64{3} << 20 | u64{sat} << 32 | u64{2} << 39;
}

void TranslateLowered(FmzProgram& program, std::span<const u64> lowered) {
    for (const u64 insn : lowered) {
        if ((insn >> 56) == 0xe3) {
            break;
        }
        const size_t translated = program.block.Instructions().size();
        switch (Shader::Maxwell::Decode(insn)) {
#define INST(name, cute, mask)                                                                     \
    case Shader::Maxwell::Opcode::name:                                                            \
        program.visitor.name(insn);                                                                \
        break;
#include "shader_recompiler/frontend/maxwell/maxwell.inc"
#undef INST
        }
        const auto guard = Shader::Maxwell::Instruction{insn}.Pred();
        auto& instructions = program.block.Instructions();
        for (auto it = std::next(instructions.begin(), static_cast<std::ptrdiff_t>(translated));
             it != instructions.end(); ++it) {
            program.guards.emplace(&*it,
                                   FmzProgram::Guard{program.translated_instructions, guard});
        }
        ++program.translated_instructions;
    }
}

f64 Relu(f64 value) {
    return std::isnan(value) || value <= 0.0 ? 0.0 : value;
}

u32 Bits(f32 value) {
    return std::bit_cast<u32>(value);
}
} // Anonymous namespace

TEST_CASE("Maxwell FFMA.FMZ keeps the addend when a factor is zero, with or without SAT",
          "[shader][maxwell][fmz]") {
    struct Case {
        f32 a, b, c;
    };
    const std::array<Case, 7> cases{{
        {0.0f, Inf, 0.75f},
        {Inf, 0.0f, 0.75f},
        {NaN, 0.0f, 1.5f},
        {-0.0f, NaN, -2.0f},
        {2.0f, 3.0f, 0.25f},
        {2.0f, 0.25f, 0.25f},
        {Inf, 2.0f, 1.0f},
    }};
    for (const bool sat : {false, true}) {
        FmzProgram program;
        program.visitor.FFMA_reg(FfmaReg(sat));
        for (const Case& test : cases) {
            const bool zero = test.a == 0.0f || test.b == 0.0f;
            const f64 value = zero ? test.c : std::fma(test.a, test.b, test.c);
            const f32 expected = static_cast<f32>(sat ? Saturate(value) : value);
            INFO("a " << test.a << " b " << test.b << " c " << test.c << " sat " << sat);
            REQUIRE(program.Run(Bits(test.a), Bits(test.b), Bits(test.c)) == Bits(expected));
        }
    }
}

TEST_CASE("Maxwell HFMA2.FMZ translates half operands and keeps the addend",
          "[shader][maxwell][fmz]") {
    // Each case is two lanes: {a, b, c}.
    struct Case {
        std::array<f64, 3> low, high;
    };
    const std::array<Case, 3> cases{{
        {{0.0, Inf, 0.75}, {2.0, 0.25, 0.25}},
        {{NaN, 0.0, 0.5}, {0.0, 0.0, 2.0}},
        {{-0.5, Inf, 1.0}, {0.0, NaN, -1.5}},
    }};
    for (const bool sat : {false, true}) {
        FmzProgram program;
        program.visitor.HFMA2_reg(Hfma2Reg(sat));
        for (const Case& test : cases) {
            const auto lane = [&](const std::array<f64, 3>& op) {
                const bool zero = op[0] == 0.0 || op[1] == 0.0;
                const f64 value = zero ? op[2] : std::fma(op[0], op[1], op[2]);
                return sat ? Saturate(value) : value;
            };
            INFO("sat " << sat << " low c " << test.low[2] << " high c " << test.high[2]);
            const u32 result = program.Run(Halves(test.low[0], test.high[0]),
                                           Halves(test.low[1], test.high[1]),
                                           Halves(test.low[2], test.high[2]));
            REQUIRE(result == Halves(lane(test.low), lane(test.high)));
        }
    }
}

TEST_CASE("Maxwell HFMA2.FMZ with an F32 addend keeps the addend", "[shader][maxwell][fmz]") {
    for (const bool sat : {false, true}) {
        FmzProgram program;
        program.visitor.HFMA2_reg(Hfma2Reg(sat, true));
        const u32 result = program.Run(Halves(0.0, 1.0), Halves(Inf, 0.5), Bits(0.75f));
        REQUIRE(result == (sat ? Halves(0.75, 1.0) : Halves(0.75, 1.25)));
    }
}

TEST_CASE("Maxwell HMUL2.FMZ translates half operands and gives zero for a zero factor",
          "[shader][maxwell][fmz]") {
    for (const bool sat : {false, true}) {
        FmzProgram program;
        program.visitor.HMUL2_reg(Hmul2Reg(sat));
        REQUIRE(program.Run(Halves(0.0, 1.5), Halves(Inf, 2.0), 0) ==
                (sat ? Halves(0.0, 1.0) : Halves(0.0, 3.0)));
        REQUIRE(program.Run(Halves(NaN, -0.5), Halves(0.0, 0.5), 0) ==
                Halves(0.0, sat ? 0.0 : -0.25));
    }
}

TEST_CASE("Ampere HFMA2.RELU lowers to a maximum against zero that turns NaN into zero",
          "[shader][ampere][relu]") {
    constexpr std::array<Shader::Ampere::Instruction, 2> code{{
        {{0x02007231, 0x00000003, 0x00008004, 0x000fe200}},
        {{0x0000794d, 0, 0x03800000, 0}},
    }};
    const auto lowered = Shader::Ampere::LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(lowered);
    const u32 nan_bits = 0x7e00;
    const u32 negative_nan_bits = 0xfe00;
    struct Case {
        std::array<f64, 3> low, high;
    };
    const std::array<Case, 4> cases{{
        {{1.0, Inf, 0.0}, {-1.0, Inf, 0.0}},
        {{2.0, 0.5, -0.25}, {0.5, -4.0, 1.5}},
        {{1.0, 1.0, 1.0}, {-2.0, 1.0, 0.5}},
        {{0.5, 0.5, 0.0}, {1.0, 0.0, 0.0}},
    }};
    FmzProgram program;
    TranslateLowered(program, lowered.instructions);
    for (const Case& test : cases) {
        const auto lane = [](const std::array<f64, 3>& op) {
            return Relu(std::fma(op[0], op[1], op[2]));
        };
        const u32 result = program.Run(Halves(test.low[0], test.high[0]),
                                       Halves(test.low[1], test.high[1]),
                                       Halves(test.low[2], test.high[2]));
        INFO("low " << test.low[0] << " high " << test.high[0]);
        REQUIRE(result == Halves(lane(test.low), lane(test.high)));
    }
    for (const u32 nan : {nan_bits, negative_nan_bits}) {
        REQUIRE(program.Run(Halves(1.0, 1.0), nan | u32{HalfBits(2.0)} << 16, Halves(0.0, 0.0)) ==
                Halves(0.0, 2.0));
        REQUIRE(program.Run(Halves(1.0, 1.0), HalfBits(3.0) | nan << 16, Halves(0.0, 0.0)) ==
                Halves(3.0, 0.0));
    }
}

TEST_CASE("Ampere ATOMS.CAS and ATOMS.CAST.SPIN swap shared words through the Maxwell route",
          "[shader][ampere][atoms_cas]") {
    using Shader::Ampere::Instruction;
    const auto lower = [](Instruction instruction) {
        const auto lowered = Shader::Ampere::LowerToMaxwell(
            std::array{instruction, Instruction{{0x0000794d, 0, 0x03800000, 0}}});
        INFO(lowered.error);
        REQUIRE(lowered);
        return lowered;
    };
    for (const u32 dest : {1U, 205U}) {
        const auto spin =
            lower(Instruction{{0xff00738dU | dest << 16, 0x00000400, 0x01800001, 0x000e6400}});
        for (const bool equal : {false, true}) {
            FmzProgram program;
            TranslateLowered(program, spin.instructions);
            program.registers.fill(0xdeadbeefU);
            program.registers[0] = 0x11;
            program.registers[1] = 0x22;
            program.shared[1] = equal ? 0x11 : 0x33;
            program.Execute();
            CHECK(program.registers[dest] == (equal ? 1U : 0U));
            CHECK(program.shared[1] == (equal ? 0x22U : 0x33U));
        }
    }

    const auto cas = lower(Instruction{{0x3707738d, 0x00000036, 0x00000037, 0}});
    for (const bool equal : {false, true}) {
        FmzProgram program;
        TranslateLowered(program, cas.instructions);
        program.registers.fill(0xdeadbeefU);
        program.registers[54] = 0x5;
        program.registers[55] = 8;
        program.shared[2] = equal ? 0x5 : 0x6;
        program.Execute();
        CHECK(program.registers[7] == (equal ? 0x5U : 0x6U));
        CHECK(program.shared[2] == (equal ? 8U : 0x6U));
    }

    const auto scaled = lower(Instruction{{0x0407738d, 0x00300006, 0x01804007, 0}});
    FmzProgram program;
    TranslateLowered(program, scaled.instructions);
    program.registers.fill(0xdeadbeefU);
    program.registers[4] = 3;
    program.registers[6] = 0x9;
    program.registers[7] = 0xa;
    program.shared[(0x3000 + 12) / 4] = 0x9;
    program.Execute();
    CHECK(program.registers[7] == 1);
    CHECK(program.shared[(0x3000 + 12) / 4] == 0xa);

    for (const bool equal : {false, true}) {
        FmzProgram native;
        TranslateLowered(native, std::array{u64{0xee40000000000000ULL} | 7 | (u64{255} << 8) |
                                            (u64{7} << 16) | (u64{254} << 20) | (u64{2} << 30)});
        native.registers.fill(0xdeadbeefU);
        native.registers[254] = 0x5;
        native.shared[2] = equal ? 0x5 : 0x6;
        native.Execute();
        CHECK(native.registers[7] == (equal ? 0x5U : 0x6U));
        CHECK(native.shared[2] == (equal ? 0U : 0x6U));
    }

    CHECK_FALSE(Shader::Ampere::LowerToMaxwell(std::array{
        Instruction{{0x0d06738d, 0x00000008, 0x0180040a, 0}},
        Instruction{{0x0000794d, 0, 0x03800000, 0}}}));
}

TEST_CASE("Maxwell guard is sampled once when an instruction writes its own predicate",
          "[shader][maxwell][fmz]") {
    for (const u32 guard : {7U, 2U}) {
        FmzProgram program;
        const u64 compare = 0x5b60000000000000ULL | 3 | (u64{2} << 3) | (u64{4} << 8) |
                            (u64{guard} << 16) | (u64{5} << 20) | (u64{7} << 39) | (u64{1} << 49);
        TranslateLowered(program, std::array{compare});
        program.predicates[2] = true;
        program.predicates[3] = false;
        program.registers[4] = program.registers[5] = 9;
        program.Execute();
        INFO("guard " << guard);
        CHECK_FALSE(program.predicates[2]);
        CHECK(program.predicates[3]);
    }
    FmzProgram program;
    const u64 skipped = 0x5b60000000000000ULL | 3 | (u64{2} << 3) | (u64{4} << 8) | (u64{2} << 16) |
                        (u64{5} << 20) | (u64{7} << 39) | (u64{1} << 49);
    TranslateLowered(program, std::array{skipped});
    program.predicates[2] = false;
    program.predicates[3] = false;
    program.registers[4] = program.registers[5] = 9;
    program.Execute();
    CHECK_FALSE(program.predicates[2]);
    CHECK_FALSE(program.predicates[3]);
}
