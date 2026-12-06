// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scoped_resource_reservation.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/test_seam.h"
#include "tests/core/system_test_context.h"

TEST_CASE("ShutdownMainProcess requests guest thread suspension before clearing is_powered_on",
          "[core][shutdown_suspend_order]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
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

    auto* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process != nullptr);
    REQUIRE(process->Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                                kernel.GetSystemResourceLimit(), false)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    kernel.AppendNewProcess(process);

    Kernel::KScopedResourceReservation thread_reservation(kernel, process,
                                                          Kernel::LimitableResource::ThreadCountMax);
    REQUIRE(thread_reservation.Succeeded());
    auto* const thread = Kernel::KThread::Create(kernel);
    REQUIRE(thread != nullptr);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, thread, process).IsSuccess());
    thread_reservation.Commit();
    Kernel::KThread::Register(kernel, thread);

    REQUIRE_FALSE(thread->IsSuspendRequested(Kernel::SuspendType::System));

    bool saw_after_power_off = false;
    bool powered_on_at_seam = true;
    bool suspend_requested_at_seam = false;
    Core::TestSeam::SetHandler([&](const std::string& point) {
        if (point == "shutdown:after-power-off") {
            saw_after_power_off = true;
            powered_on_at_seam = system.IsPoweredOn();
            suspend_requested_at_seam = thread->IsSuspendRequested(Kernel::SuspendType::System);
        } else if (point == "shutdown:service-manager-reset") {
            thread->Close(kernel);
            kernel.RemoveProcess(process);
            process->Close(kernel);
        }
    });

    system.ShutdownMainProcess();

    REQUIRE(saw_after_power_off);
    CHECK_FALSE(powered_on_at_seam);
    CHECK(suspend_requested_at_seam);
}

TEST_CASE("KernelCore::SuspendEmulation(false) resumes threads after RequestSuspendEmulation",
          "[core][shutdown_suspend_order]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    auto* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process != nullptr);
    REQUIRE(process->Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                                kernel.GetSystemResourceLimit(), false)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    kernel.AppendNewProcess(process);

    Kernel::KScopedResourceReservation thread_reservation(kernel, process,
                                                          Kernel::LimitableResource::ThreadCountMax);
    REQUIRE(thread_reservation.Succeeded());
    auto* const thread = Kernel::KThread::Create(kernel);
    REQUIRE(thread != nullptr);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, thread, process).IsSuccess());
    thread_reservation.Commit();
    Kernel::KThread::Register(kernel, thread);
    SCOPE_EXIT {
        thread->Close(kernel);
        kernel.RemoveProcess(process);
        process->Close(kernel);
    };

    kernel.RequestSuspendEmulation();
    CHECK(thread->IsSuspendRequested(Kernel::SuspendType::System));
    kernel.SuspendEmulation(false);
    CHECK_FALSE(thread->IsSuspendRequested(Kernel::SuspendType::System));
}
