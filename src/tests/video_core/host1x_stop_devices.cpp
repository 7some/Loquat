// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <variant>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/nvdrv/devices/nvhost_ctrl.h"
#include "core/test_seam.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/host1x_test_process.h"
#include "video_core/cdma_pusher.h"
#include "video_core/host1x/control.h"
#include "video_core/host1x/host1x.h"

namespace {

constexpr u32 SetClass(Tegra::ChClassId class_id) {
    return (static_cast<u32>(Tegra::ChSubmissionMode::SetClass) << 28) |
           (static_cast<u32>(class_id) << 6);
}

constexpr u32 Immediate(u32 method, u32 value) {
    return (static_cast<u32>(Tegra::ChSubmissionMode::Immediate) << 28) | (method << 16) | value;
}

}

TEST_CASE("ShutdownMainProcess stops Host1x devices before service manager teardown",
          "[video_core][host1x_stop_devices]") {
    HangWatchdog watchdog{std::chrono::seconds{10}, "ShutdownMainProcess Host1x test hung"};
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    system.InitializeHost1x();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        Core::TestSeam::SetHandler(nullptr);
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    Tests::Host1xTestProcess process{system};
    using Control = Tegra::Host1x::Control;
    const std::array<u32, 5> words{
        SetClass(Tegra::ChClassId::Control),
        Immediate(static_cast<u32>(Control::Method::LoadSyncptPayload32), 1),
        Immediate(static_cast<u32>(Control::Method::WaitSyncpt), 7),
        SetClass(Tegra::ChClassId::NvDec),
        Immediate(static_cast<u32>(Tegra::ThiMethod::IncSyncpt), 9),
    };
    std::memcpy(process.Page(), words.data(), sizeof(words));

    constexpr s32 nvdec_fd = 3;
    system.Host1x().StartDevice(nvdec_fd, Tegra::Host1x::ChannelType::NvDec, 1);
    system.Host1x().PushEntries(nvdec_fd, Tegra::ChCommandHeaderList{
                                              process.Memory(),
                                              Tests::Host1xTestProcess::PageAddress,
                                              words.size()});
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    bool stopped_before_sm_reset = false;
    u32 syncpt9_before_sm_reset = 99;
    Core::TestSeam::SetHandler([&](const std::string& point) {
        if (point != "shutdown:service-manager-reset") {
            return;
        }
        stopped_before_sm_reset =
            std::holds_alternative<std::monostate>(system.Host1x().devices[nvdec_fd]);
        syncpt9_before_sm_reset = system.Host1x().GetSyncpointManager().GetHostSyncpointValue(9);
    });

    system.ShutdownMainProcess();

    CHECK(stopped_before_sm_reset);
    CHECK(syncpt9_before_sm_reset == 0);
}

TEST_CASE("Stopping Host1x devices ends work in flight and refuses late starts",
          "[video_core][host1x_stop_devices]") {
    HangWatchdog watchdog{std::chrono::seconds{10}, "Host1x::StopDevices test hung"};
    ScopedSystemTestContext context;
    Core::System system;
    SCOPE_EXIT {
        system.CoreTiming().Reset();
    };
    system.Initialize();
    Tests::Host1xTestProcess process{system};
    auto host1x = std::make_unique<Tegra::Host1x::Host1x>(system);

    using Control = Tegra::Host1x::Control;
    const std::array<u32, 5> words{
        SetClass(Tegra::ChClassId::Control),
        Immediate(static_cast<u32>(Control::Method::LoadSyncptPayload32), 1),
        Immediate(static_cast<u32>(Control::Method::WaitSyncpt), 7),
        SetClass(Tegra::ChClassId::NvDec),
        Immediate(static_cast<u32>(Tegra::ThiMethod::IncSyncpt), 9),
    };
    std::memcpy(process.Page(), words.data(), sizeof(words));
    const auto list = [&] {
        return Tegra::ChCommandHeaderList{process.Memory(), Tests::Host1xTestProcess::PageAddress,
                                          words.size()};
    };

    constexpr s32 nvdec_fd = 3;
    constexpr s32 vic_fd = 4;
    host1x->StartDevice(nvdec_fd, Tegra::Host1x::ChannelType::NvDec, 1);
    host1x->StartDevice(vic_fd, Tegra::Host1x::ChannelType::VIC, 2);
    host1x->PushEntries(nvdec_fd, list());
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    host1x->StopDevices();
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[nvdec_fd]));
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[vic_fd]));
    CHECK(host1x->GetSyncpointManager().GetHostSyncpointValue(9) == 0);

    host1x->PushEntries(nvdec_fd, list());
    host1x->StopDevice(vic_fd, Tegra::Host1x::ChannelType::VIC);
    host1x->StartDevice(nvdec_fd, Tegra::Host1x::ChannelType::NvDec, 1);
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[nvdec_fd]));
    host1x->StopDevices();
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[nvdec_fd]));
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[vic_fd]));
}

TEST_CASE("An escalated nvdrv wait on a stopped device syncpoint returns at shutdown",
          "[video_core][host1x_stop_devices]") {
    HangWatchdog watchdog{std::chrono::seconds{10}, "Host1x escalated wait test hung"};
    ScopedSystemTestContext context;
    Core::System system;
    SCOPE_EXIT {
        system.CoreTiming().Reset();
    };
    system.Initialize();
    Tests::Host1xTestProcess process{system};
    auto host1x = std::make_unique<Tegra::Host1x::Host1x>(system);

    using Control = Tegra::Host1x::Control;
    const std::array<u32, 5> words{
        SetClass(Tegra::ChClassId::Control),
        Immediate(static_cast<u32>(Control::Method::LoadSyncptPayload32), 1),
        Immediate(static_cast<u32>(Control::Method::WaitSyncpt), 7),
        SetClass(Tegra::ChClassId::NvDec),
        Immediate(static_cast<u32>(Tegra::ThiMethod::IncSyncpt), 9),
    };
    std::memcpy(process.Page(), words.data(), sizeof(words));
    constexpr s32 nvdec_fd = 3;
    host1x->StartDevice(nvdec_fd, Tegra::Host1x::ChannelType::NvDec, 1);
    host1x->PushEntries(nvdec_fd, Tegra::ChCommandHeaderList{
                                      process.Memory(), Tests::Host1xTestProcess::PageAddress,
                                      words.size()});

    std::stop_source stop_event;
    std::mutex suspend_guard;
    std::atomic<bool> stalled{};
    std::promise<Service::Nvidia::Devices::EscalatedWaitResult> result;
    auto returned = result.get_future();
    std::jthread service{[&] {
        result.set_value(Service::Nvidia::Devices::WaitHostStalled(
            host1x->GetSyncpointManager(), 9, 1, std::chrono::seconds{5}, stop_event.get_token(),
            [&] {
                std::unique_lock lock{suspend_guard};
                stalled = true;
                return lock;
            },
            [] {}));
    }};
    while (!stalled) {
        std::this_thread::yield();
    }
    REQUIRE(std::holds_alternative<Tegra::Host1x::Nvdec>(host1x->devices[nvdec_fd]));
    stop_event.request_stop();
    host1x->StopDevices();
    REQUIRE(returned.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
    CHECK(returned.get() == Service::Nvidia::Devices::EscalatedWaitResult::Stopped);
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[nvdec_fd]));
    host1x->GetSyncpointManager().IncrementHost(7);
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    CHECK(host1x->GetSyncpointManager().GetHostSyncpointValue(9) == 0);
}
