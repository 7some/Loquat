// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <csignal>
#include <cstdio>
#include <optional>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "common/logging.h"
#include "dynarmic/interface/A64/a64.h"

namespace {

constexpr u64 BlockBase = 0x12340000;
constexpr u32 AddX0One = 0x91000400;
constexpr u32 SvcZero = 0xD4000001;

class StraightLineEnv final : public Dynarmic::A64::UserCallbacks {
public:
    Dynarmic::A64::Jit* jit{};
    u64 instruction_count{};

    std::optional<u32> MemoryReadCode(u64 address) override {
        if (address < BlockBase || ((address - BlockBase) & 3) != 0) {
            return std::nullopt;
        }
        const u64 index = (address - BlockBase) / 4;
        if (index < instruction_count) {
            return AddX0One;
        }
        if (index == instruction_count) {
            return SvcZero;
        }
        return std::nullopt;
    }
    u64 MemoryRead(u64, size_t) override {
        return 0;
    }
    Dynarmic::A64::Vector MemoryRead128(u64) override {
        return {};
    }
    void MemoryWrite(u64, u64, size_t) override {}
    void MemoryWrite128(u64, Dynarmic::A64::Vector) override {}
    void CallSVC(u32) override {
        jit->HaltExecution();
    }
    void ExceptionRaised(u64, Dynarmic::A64::Exception) override {
        jit->HaltExecution();
    }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override {
        return 1'000'000;
    }
    u64 GetCNTPCT() override {
        return 0;
    }
};

}

TEST_CASE("A64EmitX64::Emit executes a normal block cleanly", "[jit][emit_exception]") {
    StraightLineEnv env;
    env.instruction_count = 4;
    Dynarmic::A64::UserConfig config{};
    config.callbacks = &env;
    config.enable_cycle_counting = false;
    config.code_cache_size = 4 * 1024 * 1024;
    Dynarmic::A64::Jit jit{config};
    env.jit = &jit;
    jit.SetRegister(0, 0);
    jit.SetPC(BlockBase);
    jit.Run();
    REQUIRE(jit.GetRegister(0) == 4);
}

TEST_CASE("A64EmitX64::Emit code buffer overrun child", "[.][emit_exception_child]") {
    std::signal(SIGABRT, SIG_DFL);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Common::Log::Initialize();
    Common::Log::SetColorConsoleBackendEnabled(true);
    Common::Log::SetGlobalFilter(Common::Log::Filter{Common::Log::Level::Critical});
    Common::Log::Start();

    StraightLineEnv env;
    env.instruction_count = 300'000;
    Dynarmic::A64::UserConfig config{};
    config.callbacks = &env;
    config.enable_cycle_counting = false;
    config.optimizations = Dynarmic::no_optimizations;
    config.code_cache_size = 4 * 1024 * 1024;
    Dynarmic::A64::Jit jit{config};
    const char marker[] = "PRELUDE_DONE\n";
    (void)write(STDERR_FILENO, marker, sizeof(marker) - 1);
    env.jit = &jit;
    jit.SetPC(BlockBase);
    jit.Run();
}

TEST_CASE("A64EmitX64::Emit reports guest PC and Xbyak error on code buffer overrun",
          "[jit][emit_exception]") {
    int pipe_fds[2]{-1, -1};
    REQUIRE(pipe(pipe_fds) == 0);

    const pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        close(pipe_fds[0]);
        dup2(pipe_fds[1], STDERR_FILENO);
        dup2(pipe_fds[1], STDOUT_FILENO);
        close(pipe_fds[1]);
        execl("/proc/self/exe", "tests", "[emit_exception_child]", nullptr);
        _exit(127);
    }

    close(pipe_fds[1]);
    std::string output;
    char buf[512];
    for (;;) {
        const ssize_t n = read(pipe_fds[0], buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        output.append(buf, static_cast<size_t>(n));
    }
    close(pipe_fds[0]);

    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    INFO(output);
    REQUIRE(WIFSIGNALED(status));
    REQUIRE(WTERMSIG(status) == SIGABRT);
    REQUIRE(output.find("PRELUDE_DONE") != std::string::npos);
    CHECK(output.find("dynarmic: emitting the A64 block at 0x12340000") != std::string::npos);
    CHECK(output.find("Xbyak error") != std::string::npos);
    CHECK(output.find("code is too big") != std::string::npos);
}
