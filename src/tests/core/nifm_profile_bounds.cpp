// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/nifm/nifm.h"
#include "core/hle/service/server_manager.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"

namespace {

constexpr Result ResultNifmInvalidInput{ErrorModule::NIFM, 112};

struct NifmProfileReply {
    Result result;
    u128 uuid;
};

struct NifmIpcHarness {
    ScopedSystemTestContext test_context;
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
    std::optional<Kernel::KProcess> process;
    std::optional<Kernel::KThread> client;
    std::optional<std::jthread> server_thread;
    std::optional<Service::ServerManager> server;
    std::shared_ptr<Service::SessionRequestManager> manager;
    std::shared_ptr<Service::NIFM::IGeneralService> service;
    u8* backing{};

    static constexpr u64 Base = 0x4000;

    NifmIpcHarness() {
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
            kernel.RunOnHostCoreProcess("nifm-bounds-test", [&] { server->LoopProcess(); }));
        manager = std::make_shared<Service::SessionRequestManager>(kernel, *server);
        service = std::make_shared<Service::NIFM::IGeneralService>(system);
        manager->SetSessionHandler(service);
        manager->ConvertToDomain();

        auto& table = process->GetPageTable().GetImpl();
        table.Resize(20, 12);
        system.DeviceMemory().buffer.ClearBackingRegion(0x10000, 0x1000, 0);
        backing = system.DeviceMemory().buffer.BackingBasePointer() + 0x10000;
        table.entries.GetAndFault(Base >> 12)
            .Store(false, Common::PageType::Memory, 1, reinterpret_cast<uintptr_t>(backing) - Base);
        process->GetMemory().SetCurrentPageTable(*process);
    }

    ~NifmIpcHarness() {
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

    NifmProfileReply CreateTemporaryNetworkProfile(bool attach_buffer, std::span<const u8> buf) {
        std::fill_n(backing, 0x1000, u8{0xCC});
        if (!buf.empty()) {
            std::copy(buf.begin(), buf.end(), backing);
        }

        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.num_buf_a_descriptors.Assign(attach_buffer ? 1U : 0U);
        header.data_size.Assign(12);
        std::memcpy(words.data(), &header, sizeof(header));

        std::size_t domain_offset = 4;
        if (attach_buffer) {
            IPC::BufferDescriptorABW descriptor{};
            descriptor.size_bits_0_31 = static_cast<u32>(buf.size());
            descriptor.address_bits_0_31 = static_cast<u32>(Base);
            std::memcpy(words.data() + 2, &descriptor, sizeof(descriptor));
            domain_offset = 8;
        }

        IPC::DomainMessageHeader domain_header{};
        domain_header.command.Assign(IPC::DomainMessageHeader::CommandType::SendMessage);
        domain_header.size.Assign(16);
        domain_header.object_id = 1;
        std::memcpy(words.data() + domain_offset, &domain_header, sizeof(domain_header));

        const std::size_t sfci_offset = domain_offset + 4;
        words[sfci_offset] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[sfci_offset + 2] = 14;

        Service::HLERequestContext request{system.Kernel(), process->GetMemory(), nullptr,
                                           &*client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        service->InvokeRequest(request);

        const auto* cmd = request.CommandBuffer();
        REQUIRE(cmd[8] == Common::MakeMagic('S', 'F', 'C', 'O'));
        NifmProfileReply out{};
        out.result = Result{cmd[10]};
        std::memcpy(&out.uuid, cmd + 12, sizeof(out.uuid));
        return out;
    }
};

}

TEST_CASE("CreateTemporaryNetworkProfile validates guest profile buffer before reading uuid",
          "[nifm][ipc][nifm_profile_bounds]") {
    NifmIpcHarness harness;

    SECTION("rejects missing buffer and undersized buffers with ResultInvalidInput") {
        CHECK(harness.CreateTemporaryNetworkProfile(false, {}).result == ResultNifmInvalidInput);
        CHECK(harness.CreateTemporaryNetworkProfile(true, {}).result == ResultNifmInvalidInput);
        std::vector<u8> short_23(23, 0x42);
        CHECK(harness.CreateTemporaryNetworkProfile(true, short_23).result ==
              ResultNifmInvalidInput);
    }

    SECTION("accepts 24-byte minimum and full 0x17c profile buffers and returns exact uuid") {
        const u128 expected{0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL};

        std::vector<u8> min_24(24, 0);
        std::memcpy(min_24.data() + 8, &expected, sizeof(expected));
        const auto min_reply = harness.CreateTemporaryNetworkProfile(true, min_24);
        CHECK(min_reply.result == ResultSuccess);
        CHECK(min_reply.uuid == expected);

        std::vector<u8> full_profile(0x17c, 0);
        std::memcpy(full_profile.data() + 8, &expected, sizeof(expected));
        const auto full_reply = harness.CreateTemporaryNetworkProfile(true, full_profile);
        CHECK(full_reply.result == ResultSuccess);
        CHECK(full_reply.uuid == expected);
    }
}
