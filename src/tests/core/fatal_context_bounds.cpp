// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/fatal/fatal.h"
#include "core/hle/service/fatal/fatal_u.h"
#include "core/hle/service/server_manager.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"

namespace {

struct FatalIpcHarness {
    ScopedSystemTestContext test_context;
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
    std::optional<Kernel::KProcess> process;
    std::optional<Kernel::KThread> client;
    std::optional<std::jthread> server_thread;
    std::optional<Service::ServerManager> server;
    std::shared_ptr<Service::SessionRequestManager> manager;
    std::optional<Service::Fatal::Fatal_U> service;
    u8* backing{};

    static constexpr u64 Base = 0x4000;

    FatalIpcHarness() {
        system.Initialize();
        auto& kernel = system.Kernel();
        bootstrap.emplace(kernel);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&*bootstrap);
        kernel.Initialize();

        process.emplace(kernel);
        Kernel::KAutoObject::Create(&*process);
        client.emplace(kernel);
        Kernel::KAutoObject::Create(&*client);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*client, &*process).IsSuccess());

        server.emplace(system);
        server_thread.emplace(
            kernel.RunOnHostCoreProcess("fatal-bounds-test", [&] { server->LoopProcess(); }));
        manager = std::make_shared<Service::SessionRequestManager>(kernel, *server);
        service.emplace(std::make_shared<Service::Fatal::Module>(), system);

        auto& table = process->GetPageTable().GetImpl();
        table.Resize(20, 12);
        system.DeviceMemory().buffer.ClearBackingRegion(0x10000, 0x1000, 0);
        backing = system.DeviceMemory().buffer.BackingBasePointer() + 0x10000;
        table.entries.GetAndFault(Base >> 12)
            .Store(false, Common::PageType::Memory, 1, reinterpret_cast<uintptr_t>(backing) - Base);
        process->GetMemory().SetCurrentPageTable(*process);
    }

    ~FatalIpcHarness() {
        auto& kernel = system.Kernel();
        service.reset();
        manager.reset();
        server.reset();
        server_thread.reset();
        process->UnregisterThread(kernel, &*client);
        process->Close(kernel);
        kernel.UnregisterKernelObject(&*client);
        client.reset();
        kernel.UnregisterKernelObject(&*process);
        process.reset();
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&*bootstrap);
        bootstrap.reset();
    }

    Result ThrowWithCpuContext(u32 error_code, u32 fatal_type, std::span<const u8> buf) {
        std::fill_n(backing, 0x1000, u8{0});
        if (!buf.empty()) {
            std::copy(buf.begin(), buf.end(), backing);
        }

        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.enable_handle_descriptor.Assign(1);
        header.num_buf_a_descriptors.Assign(1);
        header.data_size.Assign(7);
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::HandleDescriptorHeader handles{};
        handles.send_current_pid.Assign(1);
        std::memcpy(words.data() + 2, &handles, sizeof(handles));

        IPC::BufferDescriptorABW descriptor{};
        descriptor.size_bits_0_31 = static_cast<u32>(buf.size());
        descriptor.address_bits_0_31 = static_cast<u32>(Base);
        std::memcpy(words.data() + 5, &descriptor, sizeof(descriptor));

        words[8] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[10] = 2;
        words[12] = error_code;
        words[13] = fatal_type;

        Service::HLERequestContext request{system.Kernel(), process->GetMemory(), nullptr,
                                           &*client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        service->InvokeRequest(request);
        REQUIRE(request.CommandBuffer()[4] == Common::MakeMagic('S', 'F', 'C', 'O'));
        return Result{request.CommandBuffer()[6]};
    }
};

std::string ReadLatestCrashReport(const std::filesystem::path& log_dir) {
    const auto crash_dir = log_dir / "crash_report";
    if (!std::filesystem::exists(crash_dir)) {
        return {};
    }
    std::filesystem::path latest;
    for (const auto& entry : std::filesystem::directory_iterator(crash_dir)) {
        if (entry.is_regular_file()) {
            latest = entry.path();
        }
    }
    if (latest.empty()) {
        return {};
    }
    std::ifstream in{latest};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

}

TEST_CASE("ThrowFatalWithCpuContext bounds CPU context copy to guest buffer size",
          "[fatal][ipc][fatal_context_bounds]") {
    const auto prev_log = Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir);
    const bool prev_reporting = Settings::values.reporting_services.GetValue();
    const auto temp_log = std::filesystem::temp_directory_path() /
                          ("orchid-fatal-bounds-" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directories(temp_log));
    Common::FS::SetEdenPath(Common::FS::EdenPath::LogDir, temp_log);
    Settings::values.reporting_services.SetValue(true);
    SCOPE_EXIT {
        Settings::values.reporting_services.SetValue(prev_reporting);
        Common::FS::SetEdenPath(Common::FS::EdenPath::LogDir, prev_log);
        std::error_code ec;
        std::filesystem::remove_all(temp_log, ec);
    };

    FatalIpcHarness harness;
    constexpr u32 ErrorReportType = 1;

    SECTION("handles empty buffer cleanly without reading past end") {
        CHECK(harness.ThrowWithCpuContext(0x1234, ErrorReportType, {}).IsSuccess());
        const auto report = ReadLatestCrashReport(temp_log);
        CHECK(!report.empty());
        CHECK(report.find("\"pc\": \"0000000000000000\"") != std::string::npos);
    }

    SECTION("copies available prefix of short buffer and leaves remaining fields zeroed") {
        std::array<u8, 8> short_buf{};
        const u64 x0 = 0x1122334455667788ULL;
        std::memcpy(short_buf.data(), &x0, sizeof(x0));
        CHECK(harness.ThrowWithCpuContext(0x2345, ErrorReportType, short_buf).IsSuccess());
        const auto report = ReadLatestCrashReport(temp_log);
        CHECK(report.find("1122334455667788") != std::string::npos);
        CHECK(report.find("\"pc\": \"0000000000000000\"") != std::string::npos);
    }

    SECTION("preserves full FatalInfo copy for well-formed 0x250 buffer") {
        std::vector<u8> full_buf(0x250, 0);
        const u64 pc_val = 0xDEADBEEFCAFEBABEULL;
        std::memcpy(full_buf.data() + 32 * sizeof(u64), &pc_val, sizeof(pc_val));
        CHECK(harness.ThrowWithCpuContext(0x3456, ErrorReportType, full_buf).IsSuccess());
        const auto report = ReadLatestCrashReport(temp_log);
        CHECK(report.find("DEADBEEFCAFEBABE") != std::string::npos);
    }
}
