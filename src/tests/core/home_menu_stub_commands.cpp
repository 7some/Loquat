// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/bcat/backend/backend.h"
#include "core/hle/service/bcat/bcat_service.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/ns/application_manager_interface.h"
#include "core/hle/service/server_manager.h"
#include "tests/core/system_test_context.h"

namespace {

struct ServiceCallHarness {
    ScopedSystemTestContext test_context;
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
    std::optional<Kernel::KProcess> process;
    std::optional<Kernel::KThread> client;
    std::optional<std::jthread> server_thread;
    std::optional<Service::ServerManager> server;
    std::shared_ptr<Service::SessionRequestManager> manager;

    ServiceCallHarness() {
        system.Initialize();
        auto& kernel = system.Kernel();
        bootstrap.emplace(kernel);
        CHECK(Kernel::KThread::InitializeDummyThread(system, &*bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&*bootstrap);
        kernel.Initialize();

        process.emplace(kernel);
        Kernel::KAutoObject::Create(&*process);
        client.emplace(kernel);
        Kernel::KAutoObject::Create(&*client);
        CHECK(Kernel::KThread::InitializeDummyThread(system, &*client, &*process).IsSuccess());

        server.emplace(system);
        server_thread.emplace(
            kernel.RunOnHostCoreProcess("home-menu-stub-test", [&] { server->LoopProcess(); }));
        manager = std::make_shared<Service::SessionRequestManager>(kernel, *server);
    }

    ~ServiceCallHarness() {
        auto& kernel = system.Kernel();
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

    u32 Call(Service::ServiceFrameworkBase& service, u32 command) {
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(6);
        std::memcpy(words.data(), &header, sizeof(header));
        words[4] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[6] = command;

        Service::HLERequestContext request{system.Kernel(), process->GetMemory(), nullptr,
                                           &*client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        service.InvokeRequest(request);
        CHECK(request.CommandBuffer()[4] == Common::MakeMagic('S', 'F', 'C', 'O'));
        return request.CommandBuffer()[6];
    }
};

}

TEST_CASE("Home Menu commands without a backend answer with success",
          "[ipc][home_menu_stub_commands]") {
    ServiceCallHarness harness;

    SECTION("IApplicationManagerInterface 935") {
        Service::NS::IApplicationManagerInterface service{harness.system};
        CHECK(harness.Call(service, 935) == ResultSuccess.raw);
    }

    SECTION("IBcatService 20301 RequestSuspendDeliveryTask") {
        Service::BCAT::NullBcatBackend backend{[](u64) { return nullptr; }};
        Service::BCAT::IBcatService service{harness.system, backend, 0x0100000000001000};
        CHECK(harness.Call(service, 20301) == ResultSuccess.raw);
    }
}
