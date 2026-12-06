// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_server_port.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sm/sm.h"
#include "core/test_seam.h"
#include "tests/core/system_test_context.h"

namespace {

class KernelTestContext {
public:
    KernelTestContext() {
        system.Initialize();
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&bootstrap);
        kernel.Initialize();
    }

    ~KernelTestContext() {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    }

    HangWatchdog watchdog{std::chrono::seconds{5}, "a service registration test hung for 5 s"};
    ScopedSystemTestContext test_context;
    Core::System system;
    Kernel::KernelCore& kernel{system.Kernel()};
    Kernel::KThread bootstrap{kernel};
};

}

TEST_CASE("Services: a server manager refused after CloseServices is destroyed without waiting",
          "[service][service_registration]") {
    KernelTestContext context;

    bool unwound = false;
    try {
        Service::ServerManager never_run{context.system};
        throw Service::SM::ServiceManagerClosed{};
    } catch (const Service::SM::ServiceManagerClosed&) {
        unwound = true;
    }
    CHECK(unwound);

    context.kernel.CloseServices();
    auto refused = std::make_unique<Service::ServerManager>(context.system);
    Service::ServerManager::RunServer(std::move(refused));
    CHECK(refused != nullptr);
    refused.reset();
}

TEST_CASE("Services: a blocking GetService on a host thread wakes on registration and on Close",
          "[service][service_registration]") {
    KernelTestContext context;
    Service::SM::ServiceManager service_manager{context.kernel};

    int factory_calls = 0;
    bool found = false;
    {
        std::jthread waiter = context.kernel.RunOnHostCoreProcess("registration-test", [&] {
            service_manager.GetService<Service::SessionRequestHandler>("late", true);
            found = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        Kernel::KServerPort* server_port{};
        REQUIRE(service_manager
                    .RegisterService(&server_port, "late", 1,
                                     [&]() -> Service::SessionRequestHandlerPtr {
                                         ++factory_calls;
                                         return nullptr;
                                     })
                    .IsSuccess());
        server_port->Close(context.kernel);
    }
    CHECK(found);
    CHECK(factory_calls == 1);

    bool closed = false;
    {
        std::jthread waiter = context.kernel.RunOnHostCoreProcess("registration-test", [&] {
            try {
                service_manager.GetService<Service::SessionRequestHandler>("missing", true);
            } catch (const Service::SM::ServiceManagerClosed&) {
                closed = true;
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        service_manager.Close();
    }
    CHECK(closed);
}

namespace {

enum class LoopStart { BeforeDestruction, DuringDestruction };
enum class Destruction { ScopeEnd, ExceptionUnwind };

bool LoopReturnedBeforeDestructorFinished(KernelTestContext& context, LoopStart start,
                                          Destruction destruction) {
    std::mutex mutex;
    std::condition_variable changed;
    bool destroying = false;
    bool destroyed = false;
    Core::TestSeam::SetHandler([&](const std::string& point) {
        std::unique_lock lock{mutex};
        if (point == "server-manager:destroying") {
            destroying = true;
            changed.notify_all();
        } else if (point == "server-loop:return") {
            changed.wait_for(lock, std::chrono::milliseconds(500), [&] { return destroyed; });
        }
    });

    std::atomic_bool loop_returned = false;
    std::optional<std::jthread> loop_thread;
    try {
        Service::ServerManager server{context.system};
        loop_thread.emplace(context.kernel.RunOnHostCoreProcess("registration-loop", [&] {
            if (start == LoopStart::DuringDestruction) {
                std::unique_lock lock{mutex};
                changed.wait_for(lock, std::chrono::seconds(2), [&] { return destroying; });
                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            server.LoopProcess();
            loop_returned = true;
        }));
        if (start == LoopStart::BeforeDestruction) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (destruction == Destruction::ExceptionUnwind) {
            throw Service::SM::ServiceManagerClosed{};
        }
    } catch (const Service::SM::ServiceManagerClosed&) {
    }
    const bool returned = loop_returned;
    {
        std::scoped_lock lock{mutex};
        destroyed = true;
    }
    changed.notify_all();
    loop_thread.reset();
    Core::TestSeam::SetHandler(nullptr);
    return returned;
}

}

TEST_CASE("Services: destroying a server manager waits for a loop running on another thread",
          "[service][service_registration]") {
    KernelTestContext context;
    CHECK(LoopReturnedBeforeDestructorFinished(context, LoopStart::BeforeDestruction,
                                               Destruction::ScopeEnd));
}

TEST_CASE("Services: destroying a server manager waits for a loop that starts during destruction",
          "[service][service_registration]") {
    KernelTestContext context;
    CHECK(LoopReturnedBeforeDestructorFinished(context, LoopStart::DuringDestruction,
                                               Destruction::ScopeEnd));
}

TEST_CASE("Services: an exception unwind waits for a server manager loop that already runs",
          "[service][service_registration]") {
    KernelTestContext context;
    CHECK(LoopReturnedBeforeDestructorFinished(context, LoopStart::BeforeDestruction,
                                               Destruction::ExceptionUnwind));
}

TEST_CASE("Services: CloseServices does not hold server_lock while waiting for servers to stop",
          "[service][service_registration][service_close_lock]") {
    KernelTestContext context;

    std::mutex mutex;
    std::condition_variable changed;
    bool in_destructor = false;
    bool in_loop_return = false;
    bool release_loop = false;

    Core::TestSeam::SetHandler([&](const std::string& point) {
        std::unique_lock lock{mutex};
        if (point == "server-manager:destroying") {
            in_destructor = true;
            changed.notify_all();
        } else if (point == "server-loop:return") {
            in_loop_return = true;
            changed.notify_all();
            changed.wait_for(lock, std::chrono::seconds{2}, [&] { return release_loop; });
        }
    });
    SCOPE_EXIT {
        Core::TestSeam::SetHandler(nullptr);
    };

    auto server1 = std::make_unique<Service::ServerManager>(context.system);
    std::jthread server1_thread =
        context.kernel.RunOnHostCoreProcess("close-lock-s1", [&] {
            Service::ServerManager::RunServer(std::move(server1));
        });
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    std::jthread closer{[&] { context.kernel.CloseServices(); }};
    {
        std::unique_lock lock{mutex};
        REQUIRE(changed.wait_for(lock, std::chrono::seconds{2},
                                 [&] { return in_destructor && in_loop_return; }));
    }

    std::atomic<bool> server2_returned{false};
    std::jthread server2_thread =
        context.kernel.RunOnHostCoreProcess("close-lock-s2", [&] {
            auto server2 = std::make_unique<Service::ServerManager>(context.system);
            server2->StartAdditionalHostThreads("close-lock-extra", 1);
            Service::ServerManager::RunServer(std::move(server2));
            server2_returned.store(true, std::memory_order_release);
            {
                std::scoped_lock lock{mutex};
                release_loop = true;
            }
            changed.notify_all();
        });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{300};
    while (!server2_returned.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    const bool returned_without_deadlock = server2_returned.load(std::memory_order_acquire);
    {
        std::scoped_lock lock{mutex};
        release_loop = true;
    }
    changed.notify_all();

    server2_thread.join();
    closer.join();
    server1_thread.join();

    CHECK(returned_without_deadlock);
}
