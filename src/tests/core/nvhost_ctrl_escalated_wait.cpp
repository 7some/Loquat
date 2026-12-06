// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/syncpoint_manager.h"
#include "core/hle/service/nvdrv/devices/nvhost_ctrl.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/test_seam.h"
#include "tests/core/system_test_context.h"
#include "video_core/host1x/host1x.h"

TEST_CASE("Shutdown ends an escalated nvhost-ctrl wait promptly without registering a new wait",
          "[core][nvdrv][escalated_wait]") {
    using namespace Service::Nvidia;
    HangWatchdog watchdog{std::chrono::seconds{10}, "escalated wait shutdown test hung for 10 s"};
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
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    auto module = std::make_unique<Module>(system);
    Kernel::KProcess process{kernel};
    Kernel::KAutoObject::Create(&process);
    SCOPE_EXIT {
        kernel.UnregisterKernelObject(&process);
    };
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, &process).IsSuccess());
    kernel.SetCurrentEmuThread(&client);
    bool client_cleaned = false;
    SCOPE_EXIT {
        if (!client_cleaned) {
            module.reset();
            process.UnregisterThread(kernel, &client);
            process.Close(kernel);
            kernel.SetCurrentEmuThread(&bootstrap);
        }
        kernel.UnregisterKernelObject(&client);
    };

    auto& core = module->GetContainer();
    const auto session = core.OpenSession(&process);
    const auto fd = module->Open("/dev/nvhost-ctrl", session);
    const auto ioctl = [&](u32 cmd, std::span<u32> words) {
        std::span<u8> bytes{reinterpret_cast<u8*>(words.data()), words.size_bytes()};
        Ioctl command{};
        command.cmd.Assign(cmd);
        return module->Ioctl1(fd, command, bytes, bytes);
    };

    constexpr u32 slot = 6;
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

    std::atomic<bool> waiter_started{false};
    std::promise<NvResult> wait_result;
    auto wait_future = wait_result.get_future();
    std::jthread waiter{[&] {
        kernel.SetCurrentEmuThread(&client);
        std::array<u32, 4> wait{syncpoint, target, 100, slot};
        waiter_started.store(true, std::memory_order_release);
        wait_result.set_value(ioctl(0x1e, wait));
        kernel.SetCurrentEmuThread(nullptr);
    }};

    while (!waiter_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    size_t pending_after_stop = 99;
    std::chrono::milliseconds stop_elapsed{9999};
    const auto shutdown_start = std::chrono::steady_clock::now();

    Core::TestSeam::SetHandler([&](const std::string& point) {
        if (point != "shutdown:service-manager-reset") {
            return;
        }
        waiter.join();
        stop_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - shutdown_start);
        pending_after_stop = host1x.PendingHostActionCountForTest(syncpoint);
        module->Close(fd);
        module.reset();
        process.UnregisterThread(kernel, &client);
        process.Close(kernel);
        kernel.SetCurrentEmuThread(&bootstrap);
        client_cleaned = true;
    });

    system.ShutdownMainProcess();

    REQUIRE(wait_future.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
    CHECK(wait_future.get() == NvResult::Timeout);
    CHECK(pending_after_stop == 0);
    CHECK(stop_elapsed < std::chrono::milliseconds{250});
}

namespace {

struct TrackedLock {
    std::mutex mutex;
    std::atomic<bool> held{};
    void lock() {
        mutex.lock();
        held = true;
    }
    void unlock() {
        held = false;
        mutex.unlock();
    }
};

struct ModelSystem {
    TrackedLock suspend_guard;
    std::atomic<bool> paused{};
    std::atomic<bool> suspended{};
    std::atomic<int> stalls{};
    std::atomic<int> unstalls{};
    std::atomic<bool> unstalled_with_lock_held{};
    std::atomic<bool> timing_paused{};
    std::atomic<int> resumed_after_stop{};
    std::atomic<int> paused_after_shutdown{};
    std::atomic<bool> shutdown_done{};
    std::stop_source stop_event;
    std::function<void()> before_stall;

    std::unique_lock<TrackedLock> Stall() {
        if (before_stall) {
            before_stall();
        }
        std::unique_lock lock{suspend_guard};
        if (stop_event.stop_requested()) {
            return lock;
        }
        if (shutdown_done) {
            ++paused_after_shutdown;
        }
        suspended = true;
        timing_paused = true;
        ++stalls;
        return lock;
    }
    void Unstall() {
        unstalled_with_lock_held = suspend_guard.held.load();
        ++unstalls;
        if (Core::ResumesAfterStall(paused, stop_event.stop_requested())) {
            if (stop_event.stop_requested()) {
                ++resumed_after_stop;
            }
            suspended = false;
            timing_paused = false;
        }
    }
    void Shutdown() {
        stop_event.request_stop();
        {
            std::scoped_lock lock{suspend_guard};
        }
        timing_paused = false;
        suspended = true;
        shutdown_done = true;
    }
    Service::Nvidia::Devices::EscalatedWaitResult Wait(
        Tegra::Host1x::SyncpointManager& manager, u32 id, u32 value,
        std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
        return Service::Nvidia::Devices::WaitHostStalled(
            manager, id, value, timeout, stop_event.get_token(), [this] { return Stall(); },
            [this] { Unstall(); });
    }
};

}

TEST_CASE("An escalated wait returns Reached when the value arrives and resumes the guest",
          "[core][nvdrv][escalated_wait]") {
    Tegra::Host1x::SyncpointManager manager;
    ModelSystem system;
    std::jthread incrementer{[&] {
        while (system.stalls == 0) {
            std::this_thread::yield();
        }
        manager.IncrementHost(3);
        manager.IncrementHost(3);
    }};
    REQUIRE(system.Wait(manager, 3, 2) == Service::Nvidia::Devices::EscalatedWaitResult::Reached);
    REQUIRE(system.stalls == 1);
    REQUIRE(system.unstalls == 1);
    REQUIRE(system.unstalled_with_lock_held);
    REQUIRE_FALSE(system.suspended);
}

TEST_CASE("An escalated wait returns TimedOut when the bound expires without shutdown",
          "[core][nvdrv][escalated_wait]") {
    Tegra::Host1x::SyncpointManager manager;
    ModelSystem system;
    REQUIRE(system.Wait(manager, 8, 1000, std::chrono::milliseconds{30}) ==
            Service::Nvidia::Devices::EscalatedWaitResult::TimedOut);
    REQUIRE(system.stalls == 1);
    REQUIRE(system.unstalls == 1);
    REQUIRE(system.unstalled_with_lock_held);
    REQUIRE_FALSE(system.suspended);
}

TEST_CASE("An escalated wait for a value never reached ends at shutdown, guest left suspended",
          "[core][nvdrv][escalated_wait]") {
    Tegra::Host1x::SyncpointManager manager;
    ModelSystem system;
    std::jthread shutdown{[&] {
        while (system.stalls == 0) {
            std::this_thread::yield();
        }
        system.Shutdown();
    }};
    REQUIRE(system.Wait(manager, 5, 1000) ==
            Service::Nvidia::Devices::EscalatedWaitResult::Stopped);
    shutdown.join();
    REQUIRE(system.unstalls == 1);
    REQUIRE(system.unstalled_with_lock_held);
    REQUIRE(system.suspended);
    REQUIRE(system.resumed_after_stop == 0);
    REQUIRE(manager.GetHostSyncpointValue(5) == 0);
}

TEST_CASE("An escalated wait during a shutdown already under way neither stalls nor resumes",
          "[core][nvdrv][escalated_wait]") {
    Tegra::Host1x::SyncpointManager manager;
    ModelSystem system;
    system.Shutdown();
    REQUIRE(system.Wait(manager, 5, 1000) ==
            Service::Nvidia::Devices::EscalatedWaitResult::Stopped);
    REQUIRE(system.stalls == 0);
    REQUIRE(system.unstalls == 0);
    REQUIRE(system.suspended);
    REQUIRE(system.resumed_after_stop == 0);
}

TEST_CASE("Shutdown returns only after a stall under way has un-stalled",
          "[core][nvdrv][escalated_wait]") {
    Tegra::Host1x::SyncpointManager manager;
    ModelSystem system;
    std::jthread waiter{[&] { (void)system.Wait(manager, 6, 1000); }};
    while (system.stalls == 0) {
        std::this_thread::yield();
    }
    system.Shutdown();
    CHECK(system.unstalls == 1);
    CHECK(system.suspended);
    CHECK(system.resumed_after_stop == 0);
}

TEST_CASE("A stall that starts after the stop neither suspends nor pauses",
          "[core][nvdrv][escalated_wait]") {
    Tegra::Host1x::SyncpointManager manager;
    ModelSystem system;
    system.before_stall = [&] { system.Shutdown(); };
    REQUIRE(system.Wait(manager, 7, 1000) ==
            Service::Nvidia::Devices::EscalatedWaitResult::Stopped);
    CHECK(system.stalls == 0);
    CHECK(system.paused_after_shutdown == 0);
    CHECK_FALSE(system.timing_paused);
    CHECK(system.resumed_after_stop == 0);
    CHECK(system.suspended);
}

TEST_CASE("The guest is resumed after a stall only when not paused and not stopping",
          "[core][nvdrv][escalated_wait]") {
    STATIC_REQUIRE(Core::ResumesAfterStall(false, false));
    STATIC_REQUIRE_FALSE(Core::ResumesAfterStall(true, false));
    STATIC_REQUIRE_FALSE(Core::ResumesAfterStall(false, true));
    STATIC_REQUIRE_FALSE(Core::ResumesAfterStall(true, true));
}
