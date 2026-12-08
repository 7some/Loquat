// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <sys/mman.h>

#include "common/common_types.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"

namespace {

constexpr u32 AddressSpaceBits = 20;
constexpr size_t ArenaSize = size_t{1} << AddressSpaceBits;
constexpr size_t PageSize = 0x10000;
constexpr u64 Writable = PageSize;
constexpr u64 CodeBase = 8 * PageSize;

constexpr u32 Svc = 0xD4000001;
constexpr u32 AddX1X1One = 0x91000421;
constexpr u32 SubsX2X2One = 0xF1000442;
constexpr u32 BranchNotEqualBack2 = 0x54FFFFC1;

constexpr u32 Ldaxr(u32 size, u32 rn, u32 rt) {
    return 0x085FFC00 | (size << 30) | (rn << 5) | rt;
}
constexpr u32 Stlxr(u32 size, u32 rs, u32 rn, u32 rt) {
    return 0x0800FC00 | (size << 30) | (rs << 16) | (rn << 5) | rt;
}
constexpr u32 Ldaddal(u32 size, u32 rs, u32 rn, u32 rt) {
    return 0x38E00000 | (size << 30) | (rs << 16) | (rn << 5) | rt;
}

class Arena {
public:
    Arena() {
#ifdef _WIN32
        base = static_cast<u8*>(
            VirtualAlloc(nullptr, ArenaSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        REQUIRE(base != nullptr);
#else
        void* const mapping = mmap(nullptr, ArenaSize, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        REQUIRE(mapping != MAP_FAILED);
        base = static_cast<u8*>(mapping);
#endif
    }
    ~Arena() {
#ifdef _WIN32
        VirtualFree(base, 0, MEM_RELEASE);
#else
        munmap(base, ArenaSize);
#endif
    }
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    u8* base{};
};

class Environment final : public Dynarmic::A64::UserCallbacks {
public:
    Dynarmic::A64::Jit* jit{};
    u8* memory{};
    std::vector<u32> code;
    u64 callbacks{};

    std::optional<u32> MemoryReadCode(u64 address) override {
        const u64 index = (address - CodeBase) / 4;
        if (address < CodeBase || index >= code.size()) {
            return std::nullopt;
        }
        return code[index];
    }
    u64 MemoryRead(u64 address, size_t size) override {
        ++callbacks;
        u64 value{};
        std::memcpy(&value, memory + address, size);
        return value;
    }
    Dynarmic::A64::Vector MemoryRead128(u64) override {
        FAIL("Unexpected 128-bit read");
        return {};
    }
    void MemoryWrite(u64 address, u64 value, size_t size) override {
        ++callbacks;
        std::memcpy(memory + address, &value, size);
    }
    void MemoryWrite128(u64, Dynarmic::A64::Vector) override {
        FAIL("Unexpected 128-bit write");
    }
    bool MemoryWriteExclusive64(u64 address, u64 value, u64 expected) override {
        ++callbacks;
        return reinterpret_cast<std::atomic<u64>*>(memory + address)
            ->compare_exchange_strong(expected, value);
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

Dynarmic::A64::UserConfig Config(Environment& env, Dynarmic::ExclusiveMonitor& monitor,
                                 size_t processor) {
    Dynarmic::A64::UserConfig config;
    config.callbacks = &env;
    config.enable_cycle_counting = false;
    config.fastmem_pointer = reinterpret_cast<std::uintptr_t>(env.memory);
    config.fastmem_address_space_bits = AddressSpaceBits;
    config.silently_mirror_fastmem = false;
    config.fastmem_exclusive_access = true;
    config.global_monitor = &monitor;
    config.processor_id = static_cast<u8>(processor);
    config.unsafe_optimizations = true;
    config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
    return config;
}

void Store(Arena& arena, u64 address, u64 value) {
    std::memcpy(arena.base + address, &value, sizeof(value));
}
u64 Load(const Arena& arena, u64 address) {
    u64 value{};
    std::memcpy(&value, arena.base + address, sizeof(value));
    return value;
}

void Run(Environment& env, Dynarmic::A64::Jit& jit) {
    env.jit = &jit;
    jit.SetPC(CodeBase);
    jit.Run();
}


}

TEST_CASE("Each processor keeps its own reservation", "[jit_exclusive_reservations]") {
    Arena arena;
    Store(arena, Writable, 7);

    Environment env;
    env.memory = arena.base;
    env.code = {Ldaxr(3, 0, 1), AddX1X1One, Stlxr(3, 2, 0, 1), Svc};
    Dynarmic::ExclusiveMonitor monitor{4};
    Dynarmic::A64::Jit jit{Config(env, monitor, 3)};
    jit.SetRegister(0, Writable);
    jit.SetRegister(2, ~0ULL);
    Run(env, jit);
    REQUIRE(jit.GetRegister(2) == 0);
    REQUIRE(Load(arena, Writable) == 8);

    Environment loader;
    loader.memory = arena.base;
    loader.code = {Ldaxr(3, 0, 1), Svc};
    Dynarmic::A64::Jit loading_jit{Config(loader, monitor, 3)};
    loading_jit.SetRegister(0, Writable);
    Run(loader, loading_jit);
    u64 seen{};
    const auto take = [&](size_t processor) {
        return monitor.DoExclusiveOperation<u64>(processor, Writable, [&](u64 expected) {
            seen = expected;
            return true;
        });
    };
    REQUIRE_FALSE(take(0));
    REQUIRE(take(3));
    REQUIRE(seen == 8);

    const auto mark = [&](size_t processor, u64 address) {
        return monitor.ReadAndMark<u64>(processor, address, [&] { return Load(arena, address); });
    };
    const auto store = [&](size_t processor, u64 address) {
        u64 saved{};
        const bool stored =
            monitor.DoExclusiveOperation<u64>(processor, address, [&](u64 expected) {
                saved = expected;
                return true;
            });
        return stored ? saved : ~0ULL;
    };
    Store(arena, Writable + 8, 21);
    REQUIRE(mark(0, Writable) == 8);
    REQUIRE(mark(1, Writable) == 8);
    REQUIRE(mark(2, Writable + 8) == 21);
    REQUIRE(store(1, Writable) == 8);
    REQUIRE(store(0, Writable) == ~0ULL);
    REQUIRE(store(2, Writable + 8) == 21);
    REQUIRE(store(2, Writable + 8) == ~0ULL);

    Store(arena, Writable, 31);
    REQUIRE(mark(0, Writable) == 31);
    REQUIRE(mark(3, Writable + 8) == 21);
    monitor.ClearProcessor(0);
    REQUIRE(store(0, Writable) == ~0ULL);
    REQUIRE(store(3, Writable + 8) == 21);
    REQUIRE(mark(1, Writable) == 31);
    REQUIRE(mark(2, Writable + 8) == 21);
    monitor.Clear();
    REQUIRE(store(1, Writable) == ~0ULL);
    REQUIRE(store(2, Writable + 8) == ~0ULL);
}

TEST_CASE("Exclusive reservation microbenchmark", "[.jit_exclusive_reservation_benchmark]") {
    constexpr u64 Iterations = 20'000'000;
    struct Loop {
        const char* name;
        u32 instruction;
    };
    constexpr std::array loops{Loop{"LDADDAL", Ldaddal(3, 3, 0, 4)}};
    struct Case {
        size_t threads;
        bool shared;
    };
    constexpr std::array cases{Case{1, true}, Case{2, true}, Case{4, true}, Case{2, false},
                               Case{4, false}};
    for (const Loop& loop : loops) {
        for (const Case& test : cases) {
            const size_t threads = test.threads;
            const bool shared = test.shared;
            Arena arena;
            Dynarmic::ExclusiveMonitor monitor{threads};
            std::atomic<bool> start{};
            std::vector<double> nanoseconds(threads);
            std::vector<std::thread> workers;
            for (size_t thread = 0; thread < threads; ++thread) {
                workers.emplace_back([&, thread] {
                    Environment env;
                    env.memory = arena.base;
                    env.code = {loop.instruction, SubsX2X2One, BranchNotEqualBack2, Svc};
                    Dynarmic::A64::Jit jit{Config(env, monitor, thread)};
                    jit.SetRegister(0, shared ? Writable : Writable + thread * 0x1000);
                    jit.SetRegister(2, Iterations);
                    jit.SetRegister(3, 1);
                    while (!start.load(std::memory_order_acquire)) {
                        std::this_thread::yield();
                    }
                    const auto begin = std::chrono::steady_clock::now();
                    Run(env, jit);
                    const std::chrono::duration<double, std::nano> elapsed =
                        std::chrono::steady_clock::now() - begin;
                    nanoseconds[thread] = elapsed.count() / static_cast<double>(Iterations);
                });
            }
            start.store(true, std::memory_order_release);
            double total{};
            for (size_t thread = 0; thread < threads; ++thread) {
                workers[thread].join();
                total += nanoseconds[thread];
            }
            std::printf("%-8s %zu thread(s) on %s: %.2f ns per iteration\n", loop.name, threads,
                        shared ? "one word" : "a word each", total / static_cast<double>(threads));
        }
    }
}
