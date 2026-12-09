// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sockets/bsd.h"
#include "core/internal_network/network.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"

namespace {

struct Reply {
    s32 ret;
    u32 bsd_errno;
};

struct BsdIpcHarness {
    ScopedSystemTestContext test_context;
    Network::NetworkInstance network_instance;
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
    std::optional<Kernel::KProcess> process;
    std::optional<Kernel::KThread> client;
    std::optional<std::jthread> server_thread;
    std::optional<Service::ServerManager> server;
    std::shared_ptr<Service::SessionRequestManager> manager;
    std::optional<Service::Sockets::BSD_USA> service;
    u8* backing{};

    static constexpr u64 Base = 0x4000;
    static constexpr u64 InAddress = Base;
    static constexpr u64 OutAddress = Base + 0x100;

    BsdIpcHarness() {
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
            kernel.RunOnHostCoreProcess("bsd-airplane-test", [&] { server->LoopProcess(); }));
        manager = std::make_shared<Service::SessionRequestManager>(kernel, *server);
        service.emplace(system, "bsd:s", false);

        auto& table = process->GetPageTable().GetImpl();
        table.Resize(20, 12);
        system.DeviceMemory().buffer.ClearBackingRegion(0x10000, 0x1000, 0);
        backing = system.DeviceMemory().buffer.BackingBasePointer() + 0x10000;
        table.entries.GetAndFault(Base >> 12)
            .Store(false, Common::PageType::Memory, 1, reinterpret_cast<uintptr_t>(backing) - Base);
        process->GetMemory().SetCurrentPageTable(*process);
    }

    ~BsdIpcHarness() {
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

    Reply Call(u32 command, std::span<const u32> raw, std::span<const u8> in, u32 out_size) {
        u8* const out_bytes = backing + 0x100;
        std::copy(in.begin(), in.end(), backing);
        std::fill_n(out_bytes, 0x100, u8{0xa5});

        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.enable_handle_descriptor.Assign(1);
        header.num_buf_a_descriptors.Assign(1);
        header.num_buf_b_descriptors.Assign(1);
        header.data_size.Assign(5 + static_cast<u32>(raw.size()));
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::HandleDescriptorHeader handles{};
        handles.send_current_pid.Assign(1);
        std::memcpy(words.data() + 2, &handles, sizeof(handles));
        const auto buffer = [&](std::size_t offset, std::size_t size, u64 address) {
            IPC::BufferDescriptorABW descriptor{};
            descriptor.size_bits_0_31 = static_cast<u32>(size);
            descriptor.address_bits_0_31 = static_cast<u32>(address);
            std::memcpy(words.data() + offset, &descriptor, sizeof(descriptor));
        };
        buffer(5, in.size(), InAddress);
        buffer(8, out_size, OutAddress);
        words[12] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[14] = command;
        std::copy(raw.begin(), raw.end(), words.begin() + 16);

        Service::HLERequestContext request{system.Kernel(), process->GetMemory(), nullptr,
                                           &*client};
        request.SetSessionRequestManager(manager);
        if (!request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess()) {
            CHECK(false);
            return {-1, 0};
        }
        service->InvokeRequest(request);
        CHECK(request.CommandBuffer()[4] == Common::MakeMagic('S', 'F', 'C', 'O'));
        CHECK(request.CommandBuffer()[6] == ResultSuccess.raw);
        return Reply{static_cast<s32>(request.CommandBuffer()[8]), request.CommandBuffer()[9]};
    }

    std::array<u8, 16> OutSockAddr() const {
        std::array<u8, 16> out{};
        std::copy_n(backing + 0x100, out.size(), out.begin());
        return out;
    }
};

}

TEST_CASE("BSD keeps TCP sockets on loopback in airplane mode",
          "[sockets][ipc][bsd_airplane_loopback]") {
    const bool previous_airplane = Settings::values.airplane_mode.GetValue();
    Settings::values.airplane_mode.SetValue(true);
    SCOPE_EXIT {
        Settings::values.airplane_mode.SetValue(previous_airplane);
    };

    BsdIpcHarness harness;

    constexpr u32 Inet = 2;
    constexpr u32 Stream = 1;
    constexpr u32 Dgram = 2;
    constexpr u32 Tcp = 6;
    constexpr u32 Udp = 17;
    constexpr u32 AddrNotAvail = 99;
    constexpr u32 NetUnreach = 101;
    const auto open = [&](u32 type, u32 proto) -> std::optional<u32> {
        const Reply socket = harness.Call(2, std::array{Inet, type, proto}, {}, 0);
        CHECK(socket.ret >= 0);
        if (socket.ret < 0) {
            return std::nullopt;
        }
        return static_cast<u32>(socket.ret);
    };
    const auto close = [&](u32 fd) { harness.Call(26, std::array{fd}, {}, 0); };

    const std::array<u8, 16> wildcard{16, 2};
    const std::array<u8, 16> loopback{16, 2, 0, 0, 127, 0, 0, 1};
    const std::array<u8, 16> outside{16, 2, 0, 80, 192, 0, 2, 1};

    const auto listener = open(Stream, Tcp);
    if (!listener) {
        return;
    }
    SCOPE_EXIT {
        close(*listener);
    };
    const Reply bind_listener = harness.Call(13, std::array{*listener}, wildcard, 0);
    CHECK(bind_listener.ret == 0);
    if (bind_listener.ret != 0) {
        return;
    }
    const Reply sockname_listener = harness.Call(16, std::array{*listener}, {}, 0x80);
    CHECK(sockname_listener.ret == 0);
    if (sockname_listener.ret != 0) {
        return;
    }
    const auto bound = harness.OutSockAddr();
    const bool bound_is_loopback = std::equal(bound.begin() + 4, bound.begin() + 8,
                                              std::array<u8, 4>{127, 0, 0, 1}.begin());
    CHECK(bound_is_loopback);
    CHECK((bound[2] | bound[3]) != 0);
    if (!bound_is_loopback || (bound[2] | bound[3]) == 0) {
        return;
    }
    const Reply listen_reply = harness.Call(18, std::array{*listener, 1u}, {}, 0);
    CHECK(listen_reply.ret == 0);
    if (listen_reply.ret != 0) {
        return;
    }
    CHECK(harness.Call(16, std::array{*listener}, {}, 0x80).ret == 0);
    const auto after_listen = harness.OutSockAddr();
    CHECK(after_listen[2] == bound[2]);
    CHECK(after_listen[3] == bound[3]);

    const auto peer_nonblock = open(Stream, Tcp);
    if (!peer_nonblock) {
        return;
    }
    SCOPE_EXIT {
        close(*peer_nonblock);
    };
    const Reply fcntl_reply =
        harness.Call(20, std::array{*peer_nonblock, 4u, Network::FLAG_O_NONBLOCK}, {}, 0);
    CHECK(fcntl_reply.ret == 0);
    if (fcntl_reply.ret != 0) {
        return;
    }
    const Reply unreachable = harness.Call(14, std::array{*peer_nonblock}, outside, 0);
    CHECK(unreachable.ret == -1);
    CHECK(unreachable.bsd_errno == NetUnreach);

    auto zero_target = bound;
    std::fill(zero_target.begin() + 4, zero_target.begin() + 8, u8{0});
    const Reply unreachable_zero = harness.Call(14, std::array{*peer_nonblock}, zero_target, 0);
    CHECK(unreachable_zero.ret == -1);
    CHECK(unreachable_zero.bsd_errno == NetUnreach);

    auto unspecified_family = bound;
    unspecified_family[1] = 0;
    const Reply unreachable_unspec =
        harness.Call(14, std::array{*peer_nonblock}, unspecified_family, 0);
    CHECK(unreachable_unspec.ret == -1);
    CHECK(unreachable_unspec.bsd_errno == NetUnreach);

    const auto peer = open(Stream, Tcp);
    if (!peer) {
        return;
    }
    SCOPE_EXIT {
        close(*peer);
    };
    const Reply connect_bound = harness.Call(14, std::array{*peer}, bound, 0);
    CHECK(connect_bound.ret == 0);
    if (connect_bound.ret != 0) {
        return;
    }
    const Reply accepted = harness.Call(12, std::array{*listener}, {}, 0x80);
    CHECK(accepted.ret >= 0);
    if (accepted.ret >= 0) {
        close(static_cast<u32>(accepted.ret));
    }

    const auto other = open(Stream, Tcp);
    if (!other) {
        return;
    }
    SCOPE_EXIT {
        close(*other);
    };
    const Reply bind_outside = harness.Call(13, std::array{*other}, outside, 0);
    CHECK(bind_outside.ret == -1);
    CHECK(bind_outside.bsd_errno == AddrNotAvail);

    const Reply listen_other = harness.Call(18, std::array{*other, 1u}, {}, 0);
    CHECK(listen_other.ret == 0);
    if (listen_other.ret == 0) {
        CHECK(harness.Call(16, std::array{*other}, {}, 0x80).ret == 0);
        const auto unbound_listener = harness.OutSockAddr();
        CHECK(std::equal(unbound_listener.begin() + 4, unbound_listener.begin() + 8,
                         std::array<u8, 4>{127, 0, 0, 1}.begin()));
        CHECK((unbound_listener[2] | unbound_listener[3]) != 0);
    }

    const auto explicit_lo = open(Stream, Tcp);
    if (!explicit_lo) {
        return;
    }
    SCOPE_EXIT {
        close(*explicit_lo);
    };
    const Reply bind_explicit = harness.Call(13, std::array{*explicit_lo}, loopback, 0);
    CHECK(bind_explicit.ret == 0);
    if (bind_explicit.ret == 0) {
        CHECK(harness.Call(16, std::array{*explicit_lo}, {}, 0x80).ret == 0);
        const auto explicit_bound = harness.OutSockAddr();
        CHECK(std::equal(explicit_bound.begin() + 4, explicit_bound.begin() + 8,
                         std::array<u8, 4>{127, 0, 0, 1}.begin()));
    }

    const auto dgram = open(Dgram, Udp);
    if (!dgram) {
        return;
    }
    SCOPE_EXIT {
        close(*dgram);
    };
    const Reply bind_dgram = harness.Call(13, std::array{*dgram}, wildcard, 0);
    CHECK(bind_dgram.ret == 0);
    if (bind_dgram.ret == 0) {
        CHECK(harness.Call(16, std::array{*dgram}, {}, 0x80).ret == 0);
        const auto dgram_bound = harness.OutSockAddr();
        CHECK(std::equal(dgram_bound.begin() + 4, dgram_bound.begin() + 8,
                         std::array<u8, 4>{0, 0, 0, 0}.begin()));
    }

    Settings::values.airplane_mode.SetValue(false);
    const auto normal_listener = open(Stream, Tcp);
    if (!normal_listener) {
        return;
    }
    SCOPE_EXIT {
        close(*normal_listener);
    };
    const Reply bind_normal = harness.Call(13, std::array{*normal_listener}, wildcard, 0);
    CHECK(bind_normal.ret == 0);
    if (bind_normal.ret == 0) {
        CHECK(harness.Call(16, std::array{*normal_listener}, {}, 0x80).ret == 0);
        const auto normal_bound = harness.OutSockAddr();
        CHECK(std::equal(normal_bound.begin() + 4, normal_bound.begin() + 8,
                         std::array<u8, 4>{0, 0, 0, 0}.begin()));
    }

    const auto normal_unbound = open(Stream, Tcp);
    if (!normal_unbound) {
        return;
    }
    SCOPE_EXIT {
        close(*normal_unbound);
    };
    const Reply listen_normal = harness.Call(18, std::array{*normal_unbound, 1u}, {}, 0);
    CHECK(listen_normal.ret == 0);
    if (listen_normal.ret == 0) {
        CHECK(harness.Call(16, std::array{*normal_unbound}, {}, 0x80).ret == 0);
        const auto normal_unbound_addr = harness.OutSockAddr();
        CHECK(std::equal(normal_unbound_addr.begin() + 4, normal_unbound_addr.begin() + 8,
                         std::array<u8, 4>{0, 0, 0, 0}.begin()));
    }
}

TEST_CASE("BSD poll skips negative descriptors and reports closed ones",
          "[sockets][ipc][bsd_poll]") {
    constexpr u32 Inet = 2;
    constexpr u32 Dgram = 2;
    constexpr u32 Udp = 17;
    constexpr u32 Poll = 6;
    constexpr u32 Close = 26;
    constexpr u32 Nval = 1 << 5;

    BsdIpcHarness harness;

    const auto open = [&]() -> std::optional<u32> {
        const Reply socket = harness.Call(2, std::array{Inet, Dgram, Udp}, {}, 0);
        CHECK(socket.ret >= 0);
        if (socket.ret < 0) {
            return std::nullopt;
        }
        return static_cast<u32>(socket.ret);
    };
    const auto close = [&](u32 fd) { harness.Call(Close, std::array{fd}, {}, 0); };
    const auto poll = [&](const std::vector<Service::Sockets::PollFD>& fds) {
        const std::span<const u8> in{reinterpret_cast<const u8*>(fds.data()),
                                      fds.size() * sizeof(Service::Sockets::PollFD)};
        const Reply reply =
            harness.Call(Poll, std::array{static_cast<u32>(fds.size()), 0u}, in,
                         static_cast<u32>(fds.size() * sizeof(Service::Sockets::PollFD)));
        std::vector<Service::Sockets::PollFD> out(fds.size());
        std::memcpy(out.data(), harness.backing + 0x100,
                    out.size() * sizeof(Service::Sockets::PollFD));
        return std::pair{reply, out};
    };

    const auto socket = open();
    if (!socket) {
        return;
    }
    SCOPE_EXIT {
        close(*socket);
    };

    const auto [mixed_reply, mixed] =
        poll({{.fd = -1, .events = Service::Sockets::PollEvents::In, .revents = {}},
              {.fd = static_cast<s32>(*socket),
               .events = Service::Sockets::PollEvents::In,
               .revents = {}}});
    CHECK(mixed_reply.bsd_errno == 0);
    CHECK(mixed_reply.ret >= 0);
    CHECK(mixed.size() == 2);
    CHECK(static_cast<u32>(mixed[0].revents) == 0);
    CHECK(static_cast<u32>(mixed[1].revents) == 0);

    close(*socket);

    const auto [closed_reply, closed] =
        poll({{.fd = static_cast<s32>(*socket),
               .events = Service::Sockets::PollEvents::In,
               .revents = {}}});
    CHECK(closed_reply.bsd_errno == 0);
    CHECK(closed_reply.ret >= 1);
    CHECK(closed.size() == 1);
    CHECK(static_cast<u32>(closed[0].revents) == Nval);
}
