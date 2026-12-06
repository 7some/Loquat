// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_auto_object_container.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/os/process.h"
#include "core/loader/loader.h"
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

    ScopedSystemTestContext test_context;
    Core::System system;
    Kernel::KernelCore& kernel{system.Kernel()};
    Kernel::KThread bootstrap{kernel};
};

class ScriptedAppLoader final : public Loader::AppLoader {
public:
    enum class Mode {
        FailBeforeInitialize,
        FailAfterInitialize,
        Succeed,
    };

    explicit ScriptedAppLoader(Mode mode_) : AppLoader{nullptr}, mode{mode_} {}

    Loader::FileType GetFileType() const override {
        return Loader::FileType::NSO;
    }

    LoadResult Load(Kernel::KProcess& process, Core::System& system) override {
        linked_during_load = process.is_linked();
        if (mode == Mode::FailBeforeInitialize) {
            return {Loader::ResultStatus::ErrorMissingTitlekey, std::nullopt};
        }
        const auto init = process.Initialize(
            system.Kernel(), Kernel::Svc::CreateProcessParameter{},
            system.Kernel().GetSystemResourceLimit(), false);
        REQUIRE(init.IsSuccess());
        if (mode == Mode::FailAfterInitialize) {
            return {Loader::ResultStatus::ErrorLoadingNSO, std::nullopt};
        }
        return {Loader::ResultStatus::Success, LoadParameters{44, 0x100000}};
    }

    bool linked_during_load{};

private:
    Mode mode;
};

}

TEST_CASE("Process::Initialize registers the KProcess only after loading succeeds",
          "[core][process_registration]") {
    KernelTestContext context;
    auto& container = context.kernel.ObjectListContainer();
    const size_t baseline = container.SizeForTest();

    {
        ScriptedAppLoader loader{ScriptedAppLoader::Mode::FailBeforeInitialize};
        Service::Process process{context.system};
        Loader::ResultStatus status = Loader::ResultStatus::Success;
        REQUIRE_FALSE(process.Initialize(loader, status));
        CHECK(status == Loader::ResultStatus::ErrorMissingTitlekey);
        CHECK_FALSE(loader.linked_during_load);
        REQUIRE(container.SizeForTest() == baseline);
    }

    {
        ScriptedAppLoader loader{ScriptedAppLoader::Mode::FailAfterInitialize};
        Service::Process process{context.system};
        Loader::ResultStatus status = Loader::ResultStatus::Success;
        REQUIRE_FALSE(process.Initialize(loader, status));
        CHECK(status == Loader::ResultStatus::ErrorLoadingNSO);
        CHECK_FALSE(loader.linked_during_load);
        REQUIRE(container.SizeForTest() == baseline);
    }

    {
        ScriptedAppLoader loader{ScriptedAppLoader::Mode::Succeed};
        Service::Process process{context.system};
        Loader::ResultStatus status = Loader::ResultStatus::ErrorNotInitialized;
        REQUIRE(process.Initialize(loader, status));
        CHECK(status == Loader::ResultStatus::Success);
        CHECK_FALSE(loader.linked_during_load);
        REQUIRE(process.GetHandle() != nullptr);
        CHECK(process.GetHandle()->is_linked());
        CHECK(container.SizeForTest() == baseline + 1);
        process.Finalize();
        CHECK(container.SizeForTest() == baseline);
    }
}

TEST_CASE("Destroying a registered uninitialized kernel object unlinks it from the object list",
          "[core][process_registration]") {
    KernelTestContext context;
    auto& container = context.kernel.ObjectListContainer();
    const size_t baseline = container.SizeForTest();

    auto* const process = Kernel::KProcess::Create(context.kernel);
    REQUIRE(process != nullptr);
    Kernel::KProcess::Register(context.kernel, process);
    REQUIRE(process->is_linked());
    REQUIRE(container.SizeForTest() == baseline + 1);

    process->Close(context.kernel);
    CHECK(container.SizeForTest() == baseline);
}
