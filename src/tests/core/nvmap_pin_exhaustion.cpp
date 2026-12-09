// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/nvmap.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "tests/core/system_test_context.h"
#include "video_core/host1x/host1x.h"
#include "video_core/memory_manager.h"

namespace {

namespace NvCore = Service::Nvidia::NvCore;
using Service::Nvidia::NvResult;

constexpr DAddr DeviceVaMaximum{(1ULL << 36) - 1};

struct NvMapHarness {
    ScopedSystemTestContext environment;
    Core::System system;
    std::unique_ptr<Kernel::KThread> bootstrap;
    std::unique_ptr<Kernel::KProcess> process;
    std::unique_ptr<Kernel::KThread> client;
    std::unique_ptr<Service::Nvidia::Module> module;
    NvCore::SessionId session_id{};

    NvMapHarness() {
        system.Initialize();
        system.InitializeHost1x();
        auto& kernel = system.Kernel();
        bootstrap = std::make_unique<Kernel::KThread>(kernel);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, bootstrap.get(), nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(bootstrap.get());
        process = std::make_unique<Kernel::KProcess>(kernel);
        Kernel::KAutoObject::Create(process.get());
        client = std::make_unique<Kernel::KThread>(kernel);
        Kernel::KAutoObject::Create(client.get());
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, client.get(), process.get()).IsSuccess());
        kernel.SetCurrentEmuThread(client.get());
        module = std::make_unique<Service::Nvidia::Module>(system);
        session_id = module->GetContainer().OpenSession(process.get());
    }

    ~NvMapHarness() {
        module.reset();
        auto& kernel = system.Kernel();
        process->UnregisterThread(kernel, client.get());
        process->Close(kernel);
        kernel.SetCurrentEmuThread(bootstrap.get());
        kernel.UnregisterKernelObject(client.get());
        client.reset();
        kernel.UnregisterKernelObject(process.get());
        process.reset();
        system.CoreTiming().ClearPendingEvents();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(bootstrap.get());
        bootstrap.reset();
    }

    NvCore::NvMap& NvMapFile() {
        return module->GetContainer().GetNvMapFile();
    }

    std::shared_ptr<NvCore::NvMap::Handle> MakeHandle(u64 size) {
        std::shared_ptr<NvCore::NvMap::Handle> handle;
        REQUIRE(NvMapFile().CreateHandle(size, handle) == NvResult::Success);
        handle->session_id = session_id;
        return handle;
    }

    void ExhaustSmmu() {
        auto& smmu = system.Host1x().MemoryManager();
        smmu.AllocateFixed(0x1000, DeviceVaMaximum - 0x1000);
        REQUIRE(smmu.Allocate(0x10000) == 0);
    }
};

}

TEST_CASE("PinHandle fails cleanly when the SMMU is exhausted", "[core][nvmap][pin_exhaustion]") {
    HangWatchdog watchdog{std::chrono::seconds{30}, "PinHandle did not return on exhaustion"};

    SECTION("empty unmap queue returns zero instead of reading the front") {
        NvMapHarness h;
        h.ExhaustSmmu();

        auto handle = h.MakeHandle(0x4000);
        REQUIRE(handle->pins == 0);

        CHECK(h.NvMapFile().PinHandle(handle->id, false) == 0);
        CHECK(handle->pins == 0);
        CHECK(!handle->unmap_queue_entry.has_value());
    }

    SECTION("an unmapped queued handle is dropped so the retry makes progress") {
        NvMapHarness h;
        h.ExhaustSmmu();

        auto queued = h.MakeHandle(0x4000);
        queued->pins = 1;
        queued->d_address = 0;
        h.NvMapFile().UnpinHandle(queued->id);
        REQUIRE(queued->pins == 0);
        REQUIRE(queued->unmap_queue_entry.has_value());

        auto target = h.MakeHandle(0x4000);
        REQUIRE(target->pins == 0);

        CHECK(h.NvMapFile().PinHandle(target->id, false) == 0);
        CHECK(!queued->unmap_queue_entry.has_value());
        CHECK(target->pins == 0);
    }
}
