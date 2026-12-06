// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/syncpoint_manager.h"
#include "core/hle/service/nvdrv/devices/nvhost_nvdec.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "tests/core/system_test_context.h"
#include "video_core/host1x/host1x.h"

namespace {

struct SubmitHeader {
    u32 cmd_buffer_count{};
    u32 relocation_count{};
    u32 syncpoint_count{};
    u32 fence_count{};
};
static_assert(sizeof(SubmitHeader) == 0x10);

struct SubmitSyncptIncr {
    u32 id{};
    u32 increments{};
    u32 unk0{};
    u32 unk1{};
    u32 unk2{};
};
static_assert(sizeof(SubmitSyncptIncr) == 0x14);

struct NvdecSubmitHarness {
    ScopedSystemTestContext environment;
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
    std::optional<Service::Nvidia::Module> module;
    std::optional<Kernel::KProcess> process;
    std::optional<Kernel::KThread> client;
    Service::Nvidia::NvCore::SessionId session{};
    Service::Nvidia::DeviceFD fd{};

    NvdecSubmitHarness() {
        system.Initialize();
        system.InitializeHost1x();
        auto& kernel = system.Kernel();
        bootstrap.emplace(kernel);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&*bootstrap);
        kernel.Initialize();

        module.emplace(system);
        process.emplace(kernel);
        Kernel::KAutoObject::Create(&*process);
        client.emplace(kernel);
        Kernel::KAutoObject::Create(&*client);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*client, &*process).IsSuccess());
        kernel.SetCurrentEmuThread(&*client);

        session = module->GetContainer().OpenSession(&*process);
        fd = module->Open("/dev/nvhost-nvdec", session);
    }

    ~NvdecSubmitHarness() {
        module->Close(fd);
        module.reset();
        auto& kernel = system.Kernel();
        process->UnregisterThread(kernel, &*client);
        process->Close(kernel);
        kernel.SetCurrentEmuThread(&*bootstrap);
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

    Service::Nvidia::NvResult Submit(Service::Nvidia::DeviceFD target_fd,
                                     const SubmitHeader& header,
                                     std::span<const u8> variable,
                                     std::vector<u8>& output) {
        auto device = module->GetDevice<Service::Nvidia::Devices::nvhost_nvdec>(fd);
        REQUIRE(device != nullptr);
        std::vector<u8> input(sizeof(SubmitHeader) + variable.size());
        std::memcpy(input.data(), &header, sizeof(header));
        if (!variable.empty()) {
            std::memcpy(input.data() + sizeof(header), variable.data(), variable.size());
        }
        output.resize(input.size());
        Service::Nvidia::Ioctl command{};
        command.group.Assign(0);
        command.cmd.Assign(0x01);
        return device->Ioctl1(target_fd, command, input, output);
    }
};

}

TEST_CASE("nvdec submit refuses fd past Host1x devices without advancing syncpoints",
          "[nvdec_submit][nvdec_fd_bounds]") {
    NvdecSubmitHarness h;
    auto& core = h.module->GetContainer();
    auto& syncpoints = core.GetSyncpointManager();
    const u32 syncpoint = syncpoints.AllocateSyncpoint(false);
    const u32 before = syncpoints.GetSyncpointFence(syncpoint).value;

    auto device = h.module->GetDevice<Service::Nvidia::Devices::nvhost_nvdec>(h.fd);
    constexpr Service::Nvidia::DeviceFD oob_fd = 1024;
    device->OnOpen(h.session, oob_fd);
    SCOPE_EXIT {
        device->OnClose(oob_fd);
    };

    SubmitHeader header{};
    header.syncpoint_count = 1;
    header.fence_count = 1;
    std::vector<u8> payload(sizeof(SubmitSyncptIncr) + sizeof(u32), 0);
    SubmitSyncptIncr incr{};
    incr.id = syncpoint;
    incr.increments = 2;
    std::memcpy(payload.data(), &incr, sizeof(incr));

    std::vector<u8> out;
    CHECK(h.Submit(oob_fd, header, payload, out) == Service::Nvidia::NvResult::BadParameter);
    CHECK(syncpoints.GetSyncpointFence(syncpoint).value == before);

    CHECK(h.Submit(-1, header, payload, out) == Service::Nvidia::NvResult::BadParameter);
    CHECK(syncpoints.GetSyncpointFence(syncpoint).value == before);
}

TEST_CASE("nvdec submit validates variable input size before allocating or running",
          "[nvdec_submit][nvdec_input_size]") {
    NvdecSubmitHarness h;
    auto& syncpoints = h.module->GetContainer().GetSyncpointManager();
    const u32 syncpoint = syncpoints.AllocateSyncpoint(false);
    const u32 before = syncpoints.GetSyncpointFence(syncpoint).value;

    SubmitHeader header{};
    header.syncpoint_count = 1;
    header.fence_count = 1;
    std::vector<u8> short_payload(sizeof(SubmitSyncptIncr) + sizeof(u32) - 1, 0);
    SubmitSyncptIncr incr{};
    incr.id = syncpoint;
    incr.increments = 3;
    std::memcpy(short_payload.data(), &incr, sizeof(incr));

    std::vector<u8> out;
    CHECK(h.Submit(h.fd, header, short_payload, out) == Service::Nvidia::NvResult::BadParameter);
    CHECK(syncpoints.GetSyncpointFence(syncpoint).value == before);

    SubmitHeader huge_header{};
    huge_header.cmd_buffer_count = 0x40000000U;
    CHECK(h.Submit(h.fd, huge_header, {}, out) == Service::Nvidia::NvResult::BadParameter);

    std::vector<u8> exact_payload(sizeof(SubmitSyncptIncr) + sizeof(u32), 0);
    std::memcpy(exact_payload.data(), &incr, sizeof(incr));
    CHECK(h.Submit(h.fd, header, exact_payload, out) == Service::Nvidia::NvResult::Success);
    CHECK(syncpoints.GetSyncpointFence(syncpoint).value == before + 3);
}

TEST_CASE("nvdec submit refuses out-of-range syncpoint id before raising any syncpoint",
          "[nvdec_submit][nvdec_syncpoint_id]") {
    NvdecSubmitHarness h;
    auto& syncpoints = h.module->GetContainer().GetSyncpointManager();
    const u32 valid_sp = syncpoints.AllocateSyncpoint(false);
    const u32 before = syncpoints.GetSyncpointFence(valid_sp).value;

    SubmitHeader header{};
    header.syncpoint_count = 2;
    header.fence_count = 2;
    std::vector<u8> payload(2 * sizeof(SubmitSyncptIncr) + 2 * sizeof(u32), 0);
    SubmitSyncptIncr first{};
    first.id = valid_sp;
    first.increments = 4;
    SubmitSyncptIncr bad{};
    bad.id = Service::Nvidia::MaxSyncPoints;
    bad.increments = 1;
    std::memcpy(payload.data(), &first, sizeof(first));
    std::memcpy(payload.data() + sizeof(first), &bad, sizeof(bad));

    std::vector<u8> out;
    Service::Nvidia::NvResult result = Service::Nvidia::NvResult::Success;
    REQUIRE_NOTHROW(result = h.Submit(h.fd, header, payload, out));
    CHECK(result == Service::Nvidia::NvResult::BadParameter);
    CHECK(syncpoints.GetSyncpointFence(valid_sp).value == before);
}

TEST_CASE("nvdec submit writes fence thresholds only within fence_count",
          "[nvdec_submit][nvdec_fence_bounds]") {
    NvdecSubmitHarness h;
    auto& syncpoints = h.module->GetContainer().GetSyncpointManager();
    const u32 sp_a = syncpoints.AllocateSyncpoint(false);
    const u32 sp_b = syncpoints.AllocateSyncpoint(false);
    const u32 before_a = syncpoints.GetSyncpointFence(sp_a).value;
    const u32 before_b = syncpoints.GetSyncpointFence(sp_b).value;

    SubmitHeader header{};
    header.syncpoint_count = 2;
    header.fence_count = 1;
    std::vector<u8> payload(2 * sizeof(SubmitSyncptIncr) + sizeof(u32), 0);
    SubmitSyncptIncr incr_a{};
    incr_a.id = sp_a;
    incr_a.increments = 2;
    SubmitSyncptIncr incr_b{};
    incr_b.id = sp_b;
    incr_b.increments = 5;
    std::memcpy(payload.data(), &incr_a, sizeof(incr_a));
    std::memcpy(payload.data() + sizeof(incr_a), &incr_b, sizeof(incr_b));

    std::vector<u8> out;
    CHECK(h.Submit(h.fd, header, payload, out) == Service::Nvidia::NvResult::Success);
    CHECK(syncpoints.GetSyncpointFence(sp_a).value == before_a + 2);
    CHECK(syncpoints.GetSyncpointFence(sp_b).value == before_b + 5);
    u32 written_threshold = 0;
    std::memcpy(&written_threshold, out.data() + sizeof(SubmitHeader) + 2 * sizeof(SubmitSyncptIncr),
                sizeof(written_threshold));
    CHECK(written_threshold == before_a + 2);

    SubmitHeader zero_fences{};
    zero_fences.syncpoint_count = 1;
    zero_fences.fence_count = 0;
    std::vector<u8> no_fence_payload(sizeof(SubmitSyncptIncr), 0);
    std::memcpy(no_fence_payload.data(), &incr_a, sizeof(incr_a));
    CHECK(h.Submit(h.fd, zero_fences, no_fence_payload, out) == Service::Nvidia::NvResult::Success);
    CHECK(syncpoints.GetSyncpointFence(sp_a).value == before_a + 4);
}
