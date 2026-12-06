// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/common_types.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPToFixed.h"
#include "dynarmic/common/fp/rounding_mode.h"
#include "dynarmic/interface/A64/a64.h"

namespace {

using Dynarmic::FP::FPCR;
using Dynarmic::FP::FPSR;
using Dynarmic::FP::RoundingMode;

constexpr u32 IOC = 0x01;
constexpr u32 IXC = 0x10;

enum Value : size_t { MinusZero, Denormal, MinusPoint4, MinusHalf, MinusPoint6, MinusOne, Values };

constexpr std::array<u16, Values> Half{0x8000, 0x83FF, 0xB666, 0xB800, 0xB8CD, 0xBC00};
constexpr std::array<u32, Values> Single{0x80000000, 0x80000001, 0xBECCCCCD,
                                         0xBF000000, 0xBF19999A, 0xBF800000};
constexpr std::array<u64, Values> Double{0x8000000000000000, 0x800FFFFFFFFFFFFF,
                                         0xBFD999999999999A, 0xBFE0000000000000,
                                         0xBFE3333333333333, 0xBFF0000000000000};

struct Expected {
    u64 result;
    u32 fpsr;
};

constexpr std::array Modes{RoundingMode::ToNearest_TieEven, RoundingMode::TowardsPlusInfinity,
                           RoundingMode::TowardsMinusInfinity, RoundingMode::TowardsZero,
                           RoundingMode::ToNearest_TieAwayFromZero};
constexpr std::array<const char*, Modes.size()> ModeNames{"RN", "RP", "RM", "RZ", "RA"};

constexpr std::array<std::array<int, Modes.size()>, Values> Rounded{{
    {0, 0, 0, 0, 0},
    {0, 0, -1, 0, 0},
    {0, 0, -1, 0, 0},
    {0, 0, -1, 0, -1},
    {-1, 0, -1, 0, -1},
    {-1, -1, -1, -1, -1},
}};

Expected ExpectedFor(size_t value, size_t mode, bool unsigned_, size_t ibits) {
    const bool exact = value == MinusZero || value == MinusOne;
    const int rounded = Rounded[value][mode];
    if (unsigned_ && rounded < 0) {
        return {0, IOC};
    }
    const u64 mask = ibits == 64 ? ~u64{0} : (u64{1} << ibits) - 1;
    return {static_cast<u64>(static_cast<s64>(rounded)) & mask, exact ? 0 : IXC};
}

template <typename FPT>
void CheckAll(const std::array<FPT, Values>& inputs) {
    const FPCR fpcr;
    for (size_t ibits : {16, 32, 64}) {
        for (bool unsigned_ : {true, false}) {
            for (size_t value = 0; value < Values; ++value) {
                for (size_t mode = 0; mode < Modes.size(); ++mode) {
                    FPSR fpsr;
                    const u64 result = Dynarmic::FP::FPToFixed<FPT>(
                        ibits, inputs[value], 0, unsigned_, fpcr, Modes[mode], fpsr);
                    const Expected expected = ExpectedFor(value, mode, unsigned_, ibits);
                    INFO(fmt::format("input {:#x}, {} bits, {}, {}", inputs[value], ibits,
                                     unsigned_ ? "unsigned" : "signed", ModeNames[mode]));
                    CHECK(result == expected.result);
                    CHECK(fpsr.Value() == expected.fpsr);
                }
            }
        }
    }
}

constexpr u64 CodeBase = 0x1000;
constexpr u32 Svc = 0xD4000001;

class Environment final : public Dynarmic::A64::UserCallbacks {
public:
    Dynarmic::A64::Jit* jit{};
    std::vector<u32> code;

    std::optional<u32> MemoryReadCode(u64 address) override {
        const u64 index = (address - CodeBase) / 4;
        if (address < CodeBase || index >= code.size()) {
            return std::nullopt;
        }
        return code[index];
    }
    u64 MemoryRead(u64, size_t) override {
        FAIL("Unexpected read");
        return 0;
    }
    Dynarmic::A64::Vector MemoryRead128(u64) override {
        FAIL("Unexpected read");
        return {};
    }
    void MemoryWrite(u64, u64, size_t) override {
        FAIL("Unexpected write");
    }
    void MemoryWrite128(u64, Dynarmic::A64::Vector) override {
        FAIL("Unexpected write");
    }
    bool MemoryWriteExclusive64(u64, u64, u64) override {
        FAIL("Unexpected write");
        return false;
    }
    void CallSVC(u32) override {
        jit->HaltExecution();
    }
    void ExceptionRaised(u64, Dynarmic::A64::Exception) override {
        FAIL("Unexpected exception");
    }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override {
        return 1000;
    }
    u64 GetCNTPCT() override {
        return 0;
    }
};

struct Conversion {
    u32 fpsr;
    u64 result;
};

Conversion RunConversion(u32 instruction, u64 input, u32 fpcr) {
    Environment env;
    env.code = {instruction, Svc};
    Dynarmic::A64::UserConfig config;
    config.callbacks = &env;
    config.enable_cycle_counting = false;
    Dynarmic::A64::Jit jit{config};
    env.jit = &jit;
    jit.SetVector(1, {input, 0});
    jit.SetRegister(0, ~u64{0});
    jit.SetFpcr(fpcr);
    jit.SetFpsr(0);
    jit.SetPC(CodeBase);
    jit.Run();
    return {jit.GetFpsr(), jit.GetRegister(0)};
}

constexpr u32 FcvtU(u32 ftype, u32 rmode) {
    return 0x1E210020 | (ftype << 22) | (rmode << 19);
}

constexpr u32 FcvtAU(u32 ftype) {
    return 0x1E250020 | (ftype << 22);
}

}

TEST_CASE("FPToFixed rounds a negative value before it checks the unsigned range",
          "[jit][fp_to_fixed]") {
    SECTION("half") {
        CheckAll(Half);
    }
    SECTION("single") {
        CheckAll(Single);
    }
    SECTION("double") {
        CheckAll(Double);
    }
    SECTION("large negative exponent still raises InvalidOp") {
        const FPCR fpcr;
        for (const auto mode : Modes) {
            FPSR fpsr;
            CHECK(Dynarmic::FP::FPToFixed<u64>(64, 0xC3D0000000000000, 0, true, fpcr, mode,
                                               fpsr) == 0);
            CHECK(fpsr.Value() == IOC);
        }
    }
}

TEST_CASE("FPToFixed scales by the fraction bits before it rounds a negative value",
          "[jit][fp_to_fixed]") {
    constexpr u32 input = 0xBD000000;
    const FPCR fpcr;
    for (size_t mode = 0; mode < Modes.size(); ++mode) {
        INFO(ModeNames[mode]);
        const bool below = Modes[mode] == RoundingMode::TowardsMinusInfinity ||
                           Modes[mode] == RoundingMode::ToNearest_TieAwayFromZero;
        FPSR fpsr;
        CHECK(Dynarmic::FP::FPToFixed<u32>(32, input, 4, true, fpcr, Modes[mode], fpsr) == 0);
        CHECK(fpsr.Value() == (below ? IOC : IXC));
        FPSR whole;
        CHECK(Dynarmic::FP::FPToFixed<u32>(32, input, 0, true, fpcr, Modes[mode], whole) == 0);
        CHECK(whole.Value() == (Modes[mode] == RoundingMode::TowardsMinusInfinity ? IOC : IXC));
    }
}

TEST_CASE("FPToFixed does not take a negative value rounded up for an overflow",
          "[jit][fp_to_fixed]") {
    const FPCR fpcr;
    for (const auto mode : {RoundingMode::TowardsZero, RoundingMode::TowardsPlusInfinity}) {
        FPSR fpsr;
        CHECK(Dynarmic::FP::FPToFixed<u64>(32, 0xC1DFFFFFFFE00000, 0, false, fpcr, mode, fpsr) ==
              0x80000001);
        CHECK(fpsr.Value() == IXC);
        FPSR fpsr16;
        CHECK(Dynarmic::FP::FPToFixed<u32>(16, 0xC6FFFF00, 0, false, fpcr, mode, fpsr16) ==
              0x8001);
        CHECK(fpsr16.Value() == IXC);
    }
    FPSR overflow_neg;
    CHECK(Dynarmic::FP::FPToFixed<u64>(32, 0xC1E0000000200000, 0, false, fpcr,
                                       RoundingMode::TowardsPlusInfinity,
                                       overflow_neg) == 0x80000000);
    CHECK(overflow_neg.Value() == IOC);
    FPSR overflow_pos;
    CHECK(Dynarmic::FP::FPToFixed<u64>(32, 0x41DFFFFFFFE00000, 0, false, fpcr,
                                       RoundingMode::TowardsPlusInfinity,
                                       overflow_pos) == 0x7FFFFFFF);
    CHECK(overflow_pos.Value() == IOC);
}

TEST_CASE("The JIT converts a negative value that rounds to zero to unsigned with Inexact",
          "[jit][fp_to_fixed]") {
    const auto reference = RunConversion(FcvtU(3, 0), 0x83FF, 0x04C00000);
    CHECK(reference.result == 0);
    CHECK(reference.fpsr == IXC);

    constexpr std::array<u32, 5> RModeOf{0, 1, 2, 3, 0};
    for (u32 ftype : {3u, 0u, 1u}) {
        for (size_t value = 0; value < Values; ++value) {
            const u64 input = ftype == 3   ? u64{Half[value]}
                              : ftype == 0 ? u64{Single[value]}
                                           : Double[value];
            for (size_t mode = 0; mode < Modes.size(); ++mode) {
                if (ftype != 3 && mode != 4) {
                    continue;
                }
                const u32 instruction =
                    mode == 4 ? FcvtAU(ftype) : FcvtU(ftype, RModeOf[mode]);
                INFO(fmt::format("ftype {}, input {:#x}, {}", ftype, input, ModeNames[mode]));
                const auto got = RunConversion(instruction, input, 0);
                const Expected expected = ExpectedFor(value, mode, true, 32);
                CHECK(got.result == expected.result);
                CHECK(got.fpsr == expected.fpsr);
            }
        }
    }
}
