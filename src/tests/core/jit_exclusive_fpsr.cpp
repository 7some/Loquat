// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"

namespace {

class FlatMemoryEnv final : public Dynarmic::A64::UserCallbacks {
public:
    std::array<u32, 0x1000> mem{};
    Dynarmic::A64::Jit* jit = nullptr;

    template <typename T>
    T Rd(u64 a) const {
        T v{};
        std::memcpy(&v, reinterpret_cast<const u8*>(mem.data()) + a, sizeof(v));
        return v;
    }

    template <typename T>
    void Wr(u64 a, T v) {
        std::memcpy(reinterpret_cast<u8*>(mem.data()) + a, &v, sizeof(v));
    }

    std::optional<u32> MemoryReadCode(u64 a) override {
        return Rd<u32>(a);
    }

    u64 MemoryRead(u64 a, size_t s) override {
        if (s == 8) {
            return Rd<u64>(a);
        }
        if (s == 4) {
            return Rd<u32>(a);
        }
        if (s == 2) {
            return Rd<u16>(a);
        }
        return Rd<u8>(a);
    }

    Dynarmic::A64::Vector MemoryRead128(u64 a) override {
        return Rd<Dynarmic::A64::Vector>(a);
    }

    void MemoryWrite(u64 a, u64 v, size_t s) override {
        if (s == 8) {
            Wr<u64>(a, v);
        } else if (s == 4) {
            Wr<u32>(a, static_cast<u32>(v));
        } else if (s == 2) {
            Wr<u16>(a, static_cast<u16>(v));
        } else {
            Wr<u8>(a, static_cast<u8>(v));
        }
    }

    void MemoryWrite128(u64 a, Dynarmic::A64::Vector v) override {
        Wr(a, v);
    }

    bool MemoryWriteExclusive32(u64 a, u32 v, u32) override {
        Wr(a, v);
        return true;
    }

    void CallSVC(u32) override {
        jit->HaltExecution();
    }

    void ExceptionRaised(u64, Dynarmic::A64::Exception) override {
        FAIL("Unexpected exception");
    }

    void AddTicks(u64) override {}

    u64 GetTicksRemaining() override {
        return 1ULL << 40;
    }

    u64 GetCNTPCT() override {
        return 0;
    }
};

}

TEST_CASE("A64: exclusive accesses leave FPSR alone", "[jit][exclusive_fpsr]") {
    FlatMemoryEnv env;
    constexpr std::array<u32, 8> prog{
        0xD2820014u,
        0xD2800153u,
        0x885FFE81u,
        0x11000421u,
        0x8802FE81u,
        0xF1000673u,
        0x54FFFF81u,
        0xD4000001u,
    };
    std::copy(prog.begin(), prog.end(), env.mem.begin());

    Dynarmic::ExclusiveMonitor monitor{1};
    Dynarmic::A64::UserConfig config{};
    config.callbacks = &env;
    config.enable_cycle_counting = false;
    config.global_monitor = &monitor;
    Dynarmic::A64::Jit jit{config};
    env.jit = &jit;
    jit.SetPC(0);
    jit.SetFpsr(0);
    jit.Run();
    REQUIRE(env.Rd<u32>(0x1000) == 10);
    REQUIRE(jit.GetFpsr() == 0);
}
