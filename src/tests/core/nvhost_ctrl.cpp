// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_scoped_scheduler_lock_and_sleep.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/syncpoint_manager.h"
#include "core/hle/service/nvdrv/devices/nvhost_ctrl.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/test_seam.h"
#include "tests/core/system_test_context.h"
#include "video_core/host1x/host1x.h"

TEST_CASE("nvhost-ctrl bounds the stalled host wait and keeps the event wait",
          "[nvhost_ctrl][host_wait_bound]") {
    using namespace Service::Nvidia;
    ScopedSystemTestContext environment;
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
    Module module{system};
    Kernel::KProcess process{kernel};
    Kernel::KAutoObject::Create(&process);
    SCOPE_EXIT {
        kernel.UnregisterKernelObject(&process);
    };
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, &process).IsSuccess());
    kernel.SetCurrentEmuThread(&client);
    SCOPE_EXIT {
        process.UnregisterThread(kernel, &client);
        process.Close(kernel);
        kernel.SetCurrentEmuThread(&bootstrap);
        kernel.UnregisterKernelObject(&client);
    };
    auto& core = module.GetContainer();
    const auto session = core.OpenSession(&process);
    const auto fd = module.Open("/dev/nvhost-ctrl", session);
    SCOPE_EXIT {
        module.Close(fd);
    };
    auto* const device = module.GetDevice<Devices::nvhost_ctrl>(fd).get();
    REQUIRE(device != nullptr);

    const auto ioctl = [&](u32 cmd, std::span<u32> words) {
        std::span<u8> bytes{reinterpret_cast<u8*>(words.data()), words.size_bytes()};
        Ioctl command{};
        command.cmd.Assign(cmd);
        return module.Ioctl1(fd, command, bytes, bytes);
    };
    constexpr u32 slot = 3;
    const u32 syncpoint = core.GetSyncpointManager().AllocateSyncpoint(false);
    auto& host1x = system.Host1x().GetSyncpointManager();
    const u32 target = host1x.GetHostSyncpointValue(syncpoint) + 1;
    REQUIRE(core.GetSyncpointManager().IncrementSyncpointMaxExt(syncpoint, 1) == target);

    std::array<u32, 1> event{slot};
    REQUIRE(ioctl(0x1f, event) == NvResult::Success);
    for (int clear = 0; clear < 3; ++clear) {
        std::array<u32, 1> cleared{slot};
        REQUIRE(ioctl(0x1c, cleared) == NvResult::Success);
    }

    std::array<u32, 4> wait{syncpoint, target, 100, slot};
    const auto start = std::chrono::steady_clock::now();
    REQUIRE(ioctl(0x1e, wait) == NvResult::Timeout);
    const auto waited = std::chrono::steady_clock::now() - start;
    CHECK(waited >= Devices::nvhost_ctrl::StalledHostWaitBound);
    CHECK(waited < std::chrono::seconds{30});
    CHECK(wait[3] == ((syncpoint << 4) | slot));

    Devices::nvhost_ctrl::SyncpointEventValue query{};
    query.partial_slot.Assign(slot);
    query.syncpoint_id_for_allocation.Assign(static_cast<u16>(syncpoint));
    query.event_allocated.Assign(1);
    auto* const event_object = device->QueryEvent(query.raw);
    REQUIRE(event_object != nullptr);
    auto& readable = event_object->GetReadableEvent();
    const auto signalled = [&] {
        Kernel::KScopedSchedulerLock lock{kernel};
        return readable.IsSignaled(kernel);
    };
    CHECK_FALSE(signalled());
    host1x.IncrementHost(syncpoint);
    CHECK(signalled());
}

TEST_CASE("nvhost-ctrl deregisters pending syncpoint waits when destroyed",
          "[nvhost_ctrl][nvhost_ctrl_destroy]") {
    using namespace Service::Nvidia;
    ScopedSystemTestContext environment;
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
    Module module{system};
    Kernel::KProcess process{kernel};
    Kernel::KAutoObject::Create(&process);
    SCOPE_EXIT {
        kernel.UnregisterKernelObject(&process);
    };
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, &process).IsSuccess());
    kernel.SetCurrentEmuThread(&client);
    SCOPE_EXIT {
        process.UnregisterThread(kernel, &client);
        process.Close(kernel);
        kernel.SetCurrentEmuThread(&bootstrap);
        kernel.UnregisterKernelObject(&client);
    };
    auto& core = module.GetContainer();
    const auto session = core.OpenSession(&process);
    const auto fd = module.Open("/dev/nvhost-ctrl", session);
    const auto ioctl = [&](u32 cmd, std::span<u32> words) {
        std::span<u8> bytes{reinterpret_cast<u8*>(words.data()), words.size_bytes()};
        Ioctl command{};
        command.cmd.Assign(cmd);
        return module.Ioctl1(fd, command, bytes, bytes);
    };

    constexpr u32 slot = 4;
    const u32 syncpoint = core.GetSyncpointManager().AllocateSyncpoint(false);
    auto& host1x = system.Host1x().GetSyncpointManager();
    const u32 target = host1x.GetHostSyncpointValue(syncpoint) + 1;
    REQUIRE(core.GetSyncpointManager().IncrementSyncpointMaxExt(syncpoint, 1) == target);

    std::array<u32, 1> event{slot};
    REQUIRE(ioctl(0x1f, event) == NvResult::Success);

    for (int i = 0; i < 4; ++i) {
        const auto dummy = host1x.RegisterHostAction(syncpoint, target, [] {});
        host1x.DeregisterHostAction(syncpoint, dummy);
    }

    std::array<u32, 4> wait{syncpoint, target, 100, slot};
    REQUIRE(ioctl(0x1e, wait) == NvResult::Timeout);
    REQUIRE(host1x.PendingHostActionCountForTest(syncpoint) == 1);

    module.Close(fd);
    REQUIRE(host1x.PendingHostActionCountForTest(syncpoint) == 0);
    host1x.IncrementHost(syncpoint);
    CHECK(host1x.GetHostSyncpointValue(syncpoint) == target);
}

TEST_CASE("nvhost-ctrl ClearEventWait waits for a running callback before freeing the slot",
          "[nvhost_ctrl][nvhost_ctrl_clear_running]") {
    using namespace Service::Nvidia;
    HangWatchdog watchdog{std::chrono::seconds{10}, "nvhost_ctrl clear test hung for 10 s"};
    ScopedSystemTestContext environment;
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
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    Module module{system};
    Kernel::KProcess process{kernel};
    Kernel::KAutoObject::Create(&process);
    SCOPE_EXIT {
        kernel.UnregisterKernelObject(&process);
    };
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, &process).IsSuccess());
    kernel.SetCurrentEmuThread(&client);
    SCOPE_EXIT {
        process.UnregisterThread(kernel, &client);
        process.Close(kernel);
        kernel.SetCurrentEmuThread(&bootstrap);
        kernel.UnregisterKernelObject(&client);
    };
    auto& core = module.GetContainer();
    const auto session = core.OpenSession(&process);
    const auto fd = module.Open("/dev/nvhost-ctrl", session);
    SCOPE_EXIT {
        module.Close(fd);
    };
    auto* const device = module.GetDevice<Devices::nvhost_ctrl>(fd).get();
    REQUIRE(device != nullptr);

    const auto ioctl = [&](u32 cmd, std::span<u32> words) {
        std::span<u8> bytes{reinterpret_cast<u8*>(words.data()), words.size_bytes()};
        Ioctl command{};
        command.cmd.Assign(cmd);
        return module.Ioctl1(fd, command, bytes, bytes);
    };

    constexpr u32 slot = 5;
    const u32 syncpoint = core.GetSyncpointManager().AllocateSyncpoint(false);
    auto& host1x = system.Host1x().GetSyncpointManager();
    const u32 target1 = host1x.GetHostSyncpointValue(syncpoint) + 1;
    const u32 target2 = target1 + 1;
    REQUIRE(core.GetSyncpointManager().IncrementSyncpointMaxExt(syncpoint, 2) == target2);

    std::array<u32, 1> event{slot};
    REQUIRE(ioctl(0x1f, event) == NvResult::Success);

    for (int i = 0; i < 4; ++i) {
        const auto dummy = host1x.RegisterHostAction(syncpoint, target1, [] {});
        host1x.DeregisterHostAction(syncpoint, dummy);
    }

    std::array<u32, 4> wait1{syncpoint, target1, 100, slot};
    REQUIRE(ioctl(0x1e, wait1) == NvResult::Timeout);

    std::mutex seam_mutex;
    std::condition_variable seam_cv;
    bool callback_paused = false;
    bool release_callback = false;
    bool hold_once = true;
    Core::TestSeam::SetHandler([&](const std::string& point) {
        if (point != "nvhost_ctrl:before-signal-store") {
            return;
        }
        std::unique_lock lk{seam_mutex};
        if (!hold_once) {
            return;
        }
        hold_once = false;
        callback_paused = true;
        seam_cv.notify_all();
        seam_cv.wait(lk, [&] { return release_callback; });
    });

    std::jthread incrementer{[&] { host1x.IncrementHost(syncpoint); }};
    {
        std::unique_lock lk{seam_mutex};
        REQUIRE(seam_cv.wait_for(lk, std::chrono::seconds{5}, [&] { return callback_paused; }));
    }

    std::promise<NvResult> clear_promise;
    auto clear_future = clear_promise.get_future();
    std::jthread clearer{[&] {
        std::array<u32, 1> cleared{slot};
        clear_promise.set_value(ioctl(0x1c, cleared));
    }};

    const bool clear_returned_while_callback_paused =
        clear_future.wait_for(std::chrono::milliseconds{50}) == std::future_status::ready;

    {
        std::scoped_lock lk{seam_mutex};
        release_callback = true;
    }
    seam_cv.notify_all();
    incrementer.join();
    REQUIRE(clear_future.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
    REQUIRE(clear_future.get() == NvResult::Success);
    clearer.join();
    Core::TestSeam::SetHandler(nullptr);

    CHECK_FALSE(clear_returned_while_callback_paused);

    std::array<u32, 4> wait2{syncpoint, target2, 100, slot};
    REQUIRE(ioctl(0x1e, wait2) == NvResult::Timeout);

    Devices::nvhost_ctrl::SyncpointEventValue query{};
    query.partial_slot.Assign(slot);
    query.syncpoint_id_for_allocation.Assign(static_cast<u16>(syncpoint));
    query.event_allocated.Assign(1);
    auto* const event_object = device->QueryEvent(query.raw);
    REQUIRE(event_object != nullptr);
    auto& readable = event_object->GetReadableEvent();
    const auto signalled = [&] {
        Kernel::KScopedSchedulerLock lock{kernel};
        return readable.IsSignaled(kernel);
    };
    CHECK_FALSE(signalled());
    host1x.IncrementHost(syncpoint);
    CHECK(signalled());
}
