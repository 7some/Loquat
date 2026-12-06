// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/device_memory.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/nx2_gsv.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sm/sm.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/host1x/host1x.h"

namespace {

bool WaitUntil(auto&& predicate,
               std::chrono::milliseconds timeout = std::chrono::milliseconds{2000}) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    return true;
}

}

TEST_CASE("NX2 raw sessions release creator refs on guest close while retaining GPU sessions",
          "[nx2_session_lifetime]") {
    ScopedSystemTestContext env;
    Core::System system;
    system.Initialize();
    system.InitializeHost1x();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    auto* process = Kernel::KProcess::Create(kernel);
    Kernel::Svc::CreateProcessParameter params{};
    params.system_resource_num_pages = 0;
    REQUIRE(process->Initialize(kernel, params, kernel.GetSystemResourceLimit(), false).IsSuccess());
    process->GetHandleTable().Finalize(kernel);
    REQUIRE(process->GetHandleTable().Initialize(kernel, 64).IsSuccess());
    Kernel::KProcess::Register(kernel, process);

    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, process).IsSuccess());
    kernel.SetCurrentEmuThread(&client);

    auto& table = process->GetPageTable().GetImpl();
    table.Resize(20, 12);
    system.DeviceMemory().buffer.ClearBackingRegion(0x10000, 0x1000, 0);
    auto* tls_page = system.DeviceMemory().buffer.BackingBasePointer() + 0x10000;
    table.entries.GetAndFault(0).Store(false, Common::PageType::Memory, 1,
                                       reinterpret_cast<uintptr_t>(tls_page));
    process->GetMemory().SetCurrentPageTable(*process);

    auto nvdrv_module = std::make_shared<Service::Nvidia::Module>(system);
    auto nvdrv_service = std::make_shared<Service::Nvidia::NVDRV>(system, nvdrv_module, "nvdrv");
    Kernel::KServerPort* nvdrv_port{};
    REQUIRE(system.InitializeServiceManagerForTest()
                .RegisterService(&nvdrv_port, "nvdrv", 64, [&]() { return nvdrv_service; })
                .IsSuccess());

    std::optional<std::jthread> server_thread;
    auto server = std::make_unique<Service::ServerManager>(system);
    server_thread.emplace(
        kernel.RunOnHostCoreProcess("nx2-lifetime-test", [&] { server->LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, *server);

    SCOPE_EXIT {
        manager.reset();
        server.reset();
        server_thread.reset();
        system.ServiceManager().UnregisterService("nvdrv");
        system.ResetServiceManagerForTest();
        nvdrv_service.reset();
        nvdrv_module.reset();
        process->GetHandleTable().Finalize(kernel);
        process->UnregisterThread(kernel, &client);
        kernel.SetCurrentEmuThread(&bootstrap);
        process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };

    auto return_session = [&](auto session) -> Kernel::Handle {
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        words[0] = 16;
        words[1] = 0;
        Service::HLERequestContext req{kernel, process->GetMemory(), nullptr, &client};
        req.SetSessionRequestManager(manager);
        REQUIRE(req.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        Service::ReturnRawSession(system, req, std::move(session));
        REQUIRE(req.WriteToOutgoingCommandBuffer().IsSuccess());
        REQUIRE(req.CommandBuffer()[4] == ResultSuccess.raw);
        return req.CommandBuffer()[3];
    };

    std::weak_ptr<Service::INx2GpuTimeSession> weak_ephemeral;
    Kernel::Handle ephemeral_handle{};
    {
        auto session = std::make_shared<Service::INx2GpuTimeSession>(system);
        weak_ephemeral = session;
        ephemeral_handle = return_session(std::move(session));
        REQUIRE(ephemeral_handle != 0);
    }
    REQUIRE_FALSE(weak_ephemeral.expired());
    REQUIRE(process->GetHandleTable().Remove(kernel, ephemeral_handle));
    CHECK(WaitUntil([&] { return weak_ephemeral.expired(); }));

    std::weak_ptr<Service::INx2GpuSession> weak_retained;
    Kernel::Handle retained_handle{};
    {
        auto session = std::make_shared<Service::INx2GpuSession>(system);
        weak_retained = session;
        retained_handle = return_session(std::move(session));
        REQUIRE(retained_handle != 0);
    }
    REQUIRE(process->GetHandleTable().Remove(kernel, retained_handle));
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    CHECK_FALSE(weak_retained.expired());

    u32 syncpoint = 0;
    u32 target = 0;
    {
        auto objects = std::make_shared<Service::Nx2NativeObjects>();
        Service::INx2VideoSession vdec{system, objects, "nx2:vdec"};
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        words[0] = 311 + 16;
        words[1] = 1;
        words[2] = 1;
        Service::HLERequestContext req{kernel, process->GetMemory(), nullptr, &client};
        req.SetSessionRequestManager(manager);
        REQUIRE(req.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        vdec.InvokeRequestTipc(req);
        REQUIRE(req.WriteToOutgoingCommandBuffer().IsSuccess());
        REQUIRE(req.CommandBuffer()[2] == ResultSuccess.raw);
        syncpoint = ~req.CommandBuffer()[3];
        target = req.CommandBuffer()[5];
        REQUIRE(system.Host1x().GetSyncpointManager().GetGuestSyncpointValue(syncpoint) < target);
    }
    CHECK(system.Host1x().GetSyncpointManager().GetGuestSyncpointValue(syncpoint) >= target);

    manager.reset();
    server.reset();
    server_thread.reset();
    CHECK(weak_retained.expired());
}

TEST_CASE("NX2 sparse backing clear only removes the matching owner", "[nx2_session_lifetime]") {
    int owner_a{};
    int owner_b{};
    int calls_a = 0;
    int calls_b = 0;
    Tegra::Nx2SetSparseBacking(&owner_a, [&](u64, u64, const u8*) { ++calls_a; });
    Tegra::Nx2AddSparseSpan(0x10000, 0x1000);
    Tegra::Nx2BackSparseWrite(0x10000, 0x1000, nullptr);
    CHECK(calls_a == 1);

    Tegra::Nx2SetSparseBacking(&owner_b, [&](u64, u64, const u8*) { ++calls_b; });
    Tegra::Nx2AddSparseSpan(0x10000, 0x1000);
    Tegra::Nx2ClearSparseBacking(&owner_a);
    Tegra::Nx2BackSparseWrite(0x10000, 0x1000, nullptr);
    CHECK(calls_a == 1);
    CHECK(calls_b == 1);

    Tegra::Nx2ClearSparseBacking(&owner_b);
    Tegra::Nx2AddSparseSpan(0x10000, 0x1000);
    Tegra::Nx2BackSparseWrite(0x10000, 0x1000, nullptr);
    CHECK(calls_b == 1);
}
