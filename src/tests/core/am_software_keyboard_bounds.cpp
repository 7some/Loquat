// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/frontend/applets/software_keyboard.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet.h"
#include "core/hle/service/am/applet_data_broker.h"
#include "core/hle/service/am/frontend/applet_software_keyboard.h"
#include "core/hle/service/am/service/storage.h"
#include "core/hle/service/os/process.h"
#include "tests/core/system_test_context.h"

namespace {

class RecordingSwkbdFrontend final : public Core::Frontend::SoftwareKeyboardApplet {
public:
    void Close() const override {}
    void InitializeKeyboard(bool is_inline,
                            Core::Frontend::KeyboardInitializeParameters params,
                            SubmitNormalCallback normal_cb,
                            SubmitInlineCallback inline_cb) override {
        last_inline = is_inline;
        last_init_params = std::move(params);
        submit_normal = std::move(normal_cb);
        submit_inline = std::move(inline_cb);
    }
    void ShowNormalKeyboard() const override {}
    void ShowTextCheckDialog(Service::AM::Frontend::SwkbdTextCheckResult,
                             std::u16string) const override {}
    void ShowInlineKeyboard(Core::Frontend::InlineAppearParameters) const override {}
    void HideInlineKeyboard() const override {}
    void InlineTextChanged(Core::Frontend::InlineTextParameters) const override {}
    void ExitKeyboard() const override {}

    bool last_inline{};
    Core::Frontend::KeyboardInitializeParameters last_init_params{};
    SubmitNormalCallback submit_normal;
    SubmitInlineCallback submit_inline;
};

struct SwkbdHarness {
    ScopedSystemTestContext env;
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
    std::shared_ptr<Service::AM::Applet> applet;
    RecordingSwkbdFrontend frontend;

    SwkbdHarness() {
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

    ~SwkbdHarness() {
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

    void PushInteractiveIn(std::vector<u8> bytes) {
        applet->caller_applet_broker->GetInteractiveInData().Push(
            system.Kernel(), std::make_shared<Service::AM::IStorage>(system, std::move(bytes)));
    }

    std::vector<u8> PopInteractiveOut() {
        std::shared_ptr<Service::AM::IStorage> storage;
        REQUIRE(applet->caller_applet_broker->GetInteractiveOutData()
                    .Pop(system.Kernel(), &storage)
                    .IsSuccess());
        REQUIRE(storage != nullptr);
        return storage->GetData();
    }
};

std::vector<u8> MakeCommonArgs(u32 library_version) {
    Service::AM::CommonArguments args{};
    args.arguments_version = Service::AM::CommonArgumentVersion::Version3;
    args.size = Service::AM::CommonArgumentSize::Version3;
    args.library_version = library_version;
    std::vector<u8> out(sizeof(args));
    std::memcpy(out.data(), &args, sizeof(args));
    return out;
}

}

TEST_CASE("SoftwareKeyboard bounds guest storage reads for config, initial string, and requests",
          "[am][swkbd_bounds][swkbd_read_bounds]") {
    using namespace Service::AM;
    using namespace Service::AM::Frontend;

    SECTION("clamps initial_string offset and length to work_buffer without huge allocation") {
        SwkbdHarness h;
        h.PushIn(MakeCommonArgs(static_cast<u32>(SwkbdAppletVersion::Version524301)));

        SwkbdConfigCommon cfg{};
        cfg.initial_string_offset = 4;
        cfg.initial_string_length = 0x10000000U;
        std::vector<u8> cfg_bytes(sizeof(SwkbdConfigCommon), 0);
        std::memcpy(cfg_bytes.data(), &cfg, sizeof(cfg));
        h.PushIn(std::move(cfg_bytes));

        std::vector<u8> work_buf(8, 0);
        const std::array<char16_t, 2> chars{u'H', u'i'};
        std::memcpy(work_buf.data() + 4, chars.data(), sizeof(chars));
        h.PushIn(std::move(work_buf));

        SoftwareKeyboard swkbd{h.system, h.applet, LibraryAppletMode::AllForeground, h.frontend};
        swkbd.Initialize();
        CHECK(h.frontend.last_init_params.initial_text == u"Hi");
    }

    SECTION("handles short config, short inline init, short Calc, and short V2 flag requests") {
        SwkbdHarness h;
        h.PushIn(MakeCommonArgs(static_cast<u32>(SwkbdAppletVersion::Version524301)));
        h.PushIn(std::vector<u8>{1, 0});

        SoftwareKeyboard swkbd{h.system, h.applet, LibraryAppletMode::PartialForeground, h.frontend};
        swkbd.Initialize();

        std::vector<u8> short_flag(sizeof(SwkbdRequestCommand), 0);
        const auto cmd_changed = SwkbdRequestCommand::SetChangedStringV2Flag;
        std::memcpy(short_flag.data(), &cmd_changed, sizeof(cmd_changed));
        h.PushInteractiveIn(short_flag);
        swkbd.ExecuteInteractive();

        const auto cmd_cursor = SwkbdRequestCommand::SetMovedCursorV2Flag;
        std::memcpy(short_flag.data(), &cmd_cursor, sizeof(cmd_cursor));
        h.PushInteractiveIn(short_flag);
        swkbd.ExecuteInteractive();

        std::vector<u8> short_calc(sizeof(SwkbdRequestCommand) + 4, 0);
        const auto cmd_calc = SwkbdRequestCommand::Calc;
        std::memcpy(short_calc.data(), &cmd_calc, sizeof(cmd_calc));
        h.PushInteractiveIn(short_calc);
        swkbd.ExecuteInteractive();
    }
}
