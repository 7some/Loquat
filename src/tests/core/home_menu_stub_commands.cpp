// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/device_memory.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/bcat/backend/backend.h"
#include "core/hle/service/bcat/bcat_service.h"
#include "core/hle/service/bcat/delivery_task_suspension_service.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/ns/application_manager_interface.h"
#include "core/hle/service/server_manager.h"
#include "core/memory.h"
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
        REQUIRE(process->GetHandleTable().Initialize(kernel, 64).IsSuccess());
        client.emplace(kernel);
        Kernel::KAutoObject::Create(&*client);
        CHECK(Kernel::KThread::InitializeDummyThread(system, &*client, &*process).IsSuccess());

        auto& table = process->GetPageTable().GetImpl();
        table.Resize(20, 12);
        system.DeviceMemory().buffer.ClearBackingRegion(0x10000, 0x1000, 0);
        auto* tls_page = system.DeviceMemory().buffer.BackingBasePointer() + 0x10000;
        table.entries.GetAndFault(0).Store(false, Common::PageType::Memory, 1,
                                           reinterpret_cast<uintptr_t>(tls_page));
        process->GetMemory().SetCurrentPageTable(*process);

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
        process->GetHandleTable().Finalize(kernel);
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

    bool EventIsSignalled(Service::ServiceFrameworkBase& service, u32 command) {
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
        REQUIRE(request.WriteToOutgoingCommandBuffer().IsSuccess());

        const auto* reply = request.CommandBuffer();
        REQUIRE((reply[1] & 0x80000000U) != 0);
        auto event =
            process->GetHandleTable().GetObject<Kernel::KReadableEvent>(system.Kernel(), reply[3]);
        REQUIRE(event.IsNotNull());
        return event->IsSignaled(system.Kernel());
    }

    u32 DomainObjectsInSuspendReply(Service::ServiceFrameworkBase& service) {
        const std::array<u32_le, 14> request_from_qlaunch{
            0x6,        0xe,       0x0,
            0x0,        0x180001,  0x2,
            0x0,        0x0,       Common::MakeMagic('S', 'F', 'C', 'I'),
            0x0,        20301,     0x0,
            0x1C6EA000, 0x0400D420};
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        std::copy(request_from_qlaunch.begin(), request_from_qlaunch.end(), words.begin());

        auto domain = std::make_shared<Service::SessionRequestManager>(system.Kernel(), *server);
        domain->ConvertToDomain();
        Service::HLERequestContext request{system.Kernel(), process->GetMemory(), nullptr,
                                           &*client};
        request.SetSessionRequestManager(domain);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        service.InvokeRequest(request);

        const auto* reply = request.CommandBuffer();
        const auto* reply_end = reply + IPC::COMMAND_BUFFER_LENGTH;
        const auto* magic = std::find(reply, reply_end, Common::MakeMagic('S', 'F', 'C', 'O'));
        REQUIRE(magic - reply >= 4);
        REQUIRE(magic + 2 < reply_end);
        REQUIRE(magic[2] == ResultSuccess.raw);
        return magic[-4];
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
}

TEST_CASE("RequestSuspendDeliveryTask hands the Home Menu a suspension object on its domain",
          "[ipc][home_menu_stub_commands]") {
    ServiceCallHarness harness;
    Service::BCAT::NullBcatBackend backend{[](u64) { return nullptr; }};
    Service::BCAT::IBcatService service{harness.system, backend, 0x0100000000001000};

    CHECK(harness.DomainObjectsInSuspendReply(service) == 1);

    Service::BCAT::IDeliveryTaskSuspensionService suspension{harness.system};
    CHECK(harness.EventIsSignalled(suspension, 0));
}

TEST_CASE("The suspension object hands its event back when the Home Menu closes it",
          "[ipc][home_menu_stub_commands]") {
    ServiceCallHarness harness;
    auto& limit = *harness.system.Kernel().GetSystemResourceLimit();
    const auto events_before = limit.GetCurrentValue(Kernel::LimitableResource::EventCountMax);
    {
        Service::BCAT::IDeliveryTaskSuspensionService suspension{harness.system};
        CHECK(limit.GetCurrentValue(Kernel::LimitableResource::EventCountMax) == events_before + 1);
    }
    CHECK(limit.GetCurrentValue(Kernel::LimitableResource::EventCountMax) == events_before);
}
