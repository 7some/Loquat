// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <memory>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/core_timing.h"
#include "core/frontend/applets/cabinet.h"
#include "core/frontend/applets/general.h"
#include "core/frontend/applets/mii_edit.h"
#include "core/hle/kernel/k_port.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet.h"
#include "core/hle/service/am/applet_data_broker.h"
#include "core/hle/service/am/frontend/applet_cabinet.h"
#include "core/hle/service/am/frontend/applet_general.h"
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
        REQUIRE(system.InitializeServiceManagerForTest()
                    .RegisterService(&mii_port, "mii:e", 4,
                                     [this] { return mii_service; })
                    .IsSuccess());
    }

    ~AppletStructHarness() {
        if (mii_port != nullptr) {
            system.ServiceManager().UnregisterService("mii:e");
            mii_port->Close(system.Kernel());
            mii_port = nullptr;
            system.ResetServiceManagerForTest();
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

std::vector<u8> MakeCommonArgsStorage() {
    Service::AM::CommonArguments args{};
    args.arguments_version = Service::AM::CommonArgumentVersion::Version3;
    args.size = Service::AM::CommonArgumentSize::Version3;
    args.library_version = 1;
    std::vector<u8> out(sizeof(args));
    std::memcpy(out.data(), &args, sizeof(args));
    return out;
}

class RecordingParentalControlsFrontend final : public Core::Frontend::ParentalControlsApplet {
public:
    void Close() const override {}
    void VerifyPIN(std::function<void(bool)> finished, bool suspend) override {
        verify_pin_calls++;
        last_suspend = suspend;
        finished(true);
    }
    void VerifyPINForSettings(std::function<void(bool)> finished) override {
        verify_pin_settings_calls++;
        finished(true);
    }
    void RegisterPIN(std::function<void()> finished) override {
        register_pin_calls++;
        finished();
    }
    void ChangePIN(std::function<void()> finished) override {
        change_pin_calls++;
        finished();
    }

    int verify_pin_calls{};
    int verify_pin_settings_calls{};
    int register_pin_calls{};
    int change_pin_calls{};
    bool last_suspend{};
};

class RecordingCabinetFrontend final : public Core::Frontend::CabinetApplet {
public:
    void Close() const override {}
    void ShowCabinetApplet(const Core::Frontend::CabinetCallback& callback,
                           const Core::Frontend::CabinetParameters& parameters,
                           std::shared_ptr<Service::NFC::NfcDevice>) const override {
        show_calls++;
        last_mode = parameters.mode;
        last_uuid_length = parameters.tag_info.uuid_length;
        callback(false, {});
    }

    mutable int show_calls{};
    mutable Service::NFP::CabinetMode last_mode{};
    mutable u8 last_uuid_length{0xFF};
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

TEST_CASE("Auth bounds guest storage copy for Arg struct",
          "[am][am_applet_struct_bounds][auth_bounds]") {
    using namespace Service::AM;
    using namespace Service::AM::Frontend;

    SECTION("handles empty and short storages with remaining fields zeroed") {
        for (const std::vector<u8>& payload : std::vector<std::vector<u8>>{
                 {},
                 {0, 0, 0, 0, 0, 0, 0, 0},
             }) {
            AppletStructHarness h;
            RecordingParentalControlsFrontend frontend;
            h.PushIn(MakeCommonArgsStorage());
            h.PushIn(payload);
            Auth auth{h.system, h.applet, LibraryAppletMode::AllForeground, frontend};
            auth.Initialize();
            auth.Execute();
            CHECK(frontend.verify_pin_calls == 1);
            CHECK(frontend.last_suspend == false);
            CHECK(auth.GetStatus().IsSuccess());
        }
    }

    SECTION("preserves well-formed 12-byte Arg storage") {
        AppletStructHarness h;
        RecordingParentalControlsFrontend frontend;
        h.PushIn(MakeCommonArgsStorage());
        std::vector<u8> full_arg(0xC, 0);
        full_arg[8] = 1;
        full_arg[10] = 1;
        h.PushIn(std::move(full_arg));
        Auth auth{h.system, h.applet, LibraryAppletMode::AllForeground, frontend};
        auth.Initialize();
        auth.Execute();
        CHECK(frontend.verify_pin_settings_calls == 1);
        CHECK(auth.GetStatus().IsSuccess());
    }
}

TEST_CASE("Cabinet bounds guest storage copy for StartParamForAmiiboSettings",
          "[am][am_applet_struct_bounds][cabinet_bounds]") {
    using namespace Service::AM;
    using namespace Service::AM::Frontend;

    SECTION("handles empty and short storages with trailing fields zeroed") {
        AppletStructHarness h;
        RecordingCabinetFrontend frontend;
        h.PushIn(MakeCommonArgsStorage());
        h.PushIn(std::vector<u8>{0, static_cast<u8>(Service::NFP::CabinetMode::StartFormatter)});
        Cabinet cabinet{h.system, h.applet, LibraryAppletMode::AllForeground, frontend};
        cabinet.Initialize();
        cabinet.Execute();
        CHECK(frontend.show_calls == 1);
        CHECK(frontend.last_mode == Service::NFP::CabinetMode::StartFormatter);
        CHECK(frontend.last_uuid_length == 0);
    }

    SECTION("preserves well-formed StartParamForAmiiboSettings storage") {
        AppletStructHarness h;
        RecordingCabinetFrontend frontend;
        h.PushIn(MakeCommonArgsStorage());
        StartParamForAmiiboSettings param{};
        param.applet_mode = Service::NFP::CabinetMode::StartRestorer;
        param.tag_info.uuid_length = 7;
        std::vector<u8> full(sizeof(param), 0);
        std::memcpy(full.data(), &param, sizeof(param));
        h.PushIn(std::move(full));
        Cabinet cabinet{h.system, h.applet, LibraryAppletMode::AllForeground, frontend};
        cabinet.Initialize();
        cabinet.Execute();
        CHECK(frontend.show_calls == 1);
        CHECK(frontend.last_mode == Service::NFP::CabinetMode::StartRestorer);
        CHECK(frontend.last_uuid_length == 7);
    }
}
