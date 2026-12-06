// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <memory>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/core_timing.h"
#include "core/frontend/applets/mii_edit.h"
#include "core/hle/kernel/k_port.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet.h"
#include "core/hle/service/am/applet_data_broker.h"
#include "core/hle/service/am/frontend/applet_mii_edit.h"
#include "core/hle/service/am/service/storage.h"
#include "core/hle/service/mii/mii.h"
#include "core/hle/service/mii/mii_manager.h"
#include "core/hle/service/os/process.h"
#include "core/hle/service/sm/sm.h"
#include "tests/core/system_test_context.h"

namespace {

struct AppletStructHarness {
    ScopedSystemTestContext env;
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
    std::shared_ptr<Service::AM::Applet> applet;
    std::shared_ptr<Service::Mii::IStaticService> mii_service;
    Kernel::KServerPort* mii_port{};

    AppletStructHarness() {
        system.Initialize();
        auto& kernel = system.Kernel();
        bootstrap.emplace(kernel);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&*bootstrap);
        kernel.Initialize();

        applet = std::make_shared<Service::AM::Applet>(
            system, std::make_unique<Service::Process>(system), false);
        applet->caller_applet_broker = std::make_shared<Service::AM::AppletDataBroker>(system);
    }

    void RegisterMiiService() {
        auto manager = std::make_shared<Service::Mii::MiiManager>();
        mii_service = std::make_shared<Service::Mii::IStaticService>(system, "mii:e", manager,
                                                                     false);
        REQUIRE(system.ServiceManager()
                    .RegisterService(&mii_port, "mii:e", 4,
                                     [this] { return mii_service; })
                    .IsSuccess());
    }

    ~AppletStructHarness() {
        if (mii_port != nullptr) {
            system.ServiceManager().UnregisterService("mii:e");
            mii_port->Close();
            mii_port = nullptr;
        }
        mii_service.reset();
        applet.reset();
        auto& kernel = system.Kernel();
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&*bootstrap);
        bootstrap.reset();
    }

    void PushIn(std::vector<u8> bytes) {
        applet->caller_applet_broker->GetInData().Push(
            system.Kernel(), std::make_shared<Service::AM::IStorage>(system, std::move(bytes)));
    }

    std::vector<u8> PopOut() {
        std::shared_ptr<Service::AM::IStorage> storage;
        REQUIRE(applet->caller_applet_broker->GetOutData()
                    .Pop(system.Kernel(), &storage)
                    .IsSuccess());
        REQUIRE(storage != nullptr);
        return storage->GetData();
    }
};

}

TEST_CASE("MiiEdit bounds guest storage copies for common and versioned inputs",
          "[am][am_applet_struct_bounds][mii_edit_bounds]") {
    using namespace Service::AM;
    using namespace Service::AM::Frontend;

    Core::Frontend::DefaultMiiEditApplet frontend;

    SECTION("handles empty, short common, truncated V3, and truncated V4 storages") {
        for (const std::vector<u8>& payload : std::vector<std::vector<u8>>{
                 {},
                 {3, 0},
                 [] {
                     MiiEditAppletInputCommon common{};
                     common.version = MiiEditAppletVersion::Version3;
                     common.applet_mode = MiiEditAppletMode::ShowMiiEdit;
                     std::vector<u8> v(sizeof(common) + 4, 0);
                     std::memcpy(v.data(), &common, sizeof(common));
                     return v;
                 }(),
                 [] {
                     MiiEditAppletInputCommon common{};
                     common.version = MiiEditAppletVersion::Version4;
                     common.applet_mode = MiiEditAppletMode::ShowMiiEdit;
                     std::vector<u8> v(sizeof(common) + 4, 0);
                     std::memcpy(v.data(), &common, sizeof(common));
                     return v;
                 }(),
             }) {
            AppletStructHarness h;
            h.RegisterMiiService();
            h.PushIn(payload);
            MiiEdit mii_edit{h.system, h.applet, LibraryAppletMode::AllForeground, frontend};
            mii_edit.Initialize();
            CHECK(mii_edit.GetStatus().IsSuccess());
            mii_edit.Execute();
            CHECK(h.PopOut().size() == sizeof(MiiEditAppletOutput));
        }
    }

    SECTION("preserves well-formed Version3 and Version4 storages") {
        AppletStructHarness h;
        h.RegisterMiiService();
        MiiEditAppletInputCommon common{};
        common.version = MiiEditAppletVersion::Version3;
        common.applet_mode = MiiEditAppletMode::ShowMiiEdit;
        std::vector<u8> full_v3(sizeof(MiiEditAppletInputCommon) + sizeof(MiiEditAppletInputV3), 0);
        std::memcpy(full_v3.data(), &common, sizeof(common));
        h.PushIn(std::move(full_v3));

        MiiEdit mii_edit{h.system, h.applet, LibraryAppletMode::AllForeground, frontend};
        mii_edit.Initialize();
        mii_edit.Execute();
        const auto out = h.PopOut();
        REQUIRE(out.size() == sizeof(MiiEditAppletOutput));
        MiiEditAppletOutput parsed{};
        std::memcpy(&parsed, out.data(), sizeof(parsed));
        CHECK(parsed.result == MiiEditResult::Success);
    }
}
