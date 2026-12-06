// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/os/process.h"
#include "core/test_seam.h"
#include "tests/core/system_test_context.h"

namespace {

class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return true;
    }
};

}

TEST_CASE("ShutdownMainProcess drops a pending AM application process before kernel shutdown",
          "[core][am_pending_process]") {
    HangWatchdog watchdog{std::chrono::seconds{10}, "am pending process shutdown hung for 10 s"};
    ScopedSystemTestContext environment;
    const auto previous_renderer = Settings::values.renderer_backend.GetValue();
    const auto previous_sink = Settings::values.sink_id.GetValue();
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);
    SCOPE_EXIT {
        Core::TestSeam::SetHandler(nullptr);
        Settings::values.renderer_backend.SetValue(previous_renderer);
        Settings::values.sink_id.SetValue(previous_sink);
    };

    FileSys::ManualContentProvider manual;
    Core::System system;
    system.Initialize();
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    system.SetFilesystem(std::make_shared<FileSys::RealVfsFilesystem>());
    system.GetFileSystemController().CreateFactories(*system.GetFilesystem());
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);

    HeadlessWindow window;

    for (int boot = 0; boot < 2; ++boot) {
        Service::AM::FrontendAppletParameters params{
            .applet_id = Service::AM::AppletId::Application};
        const auto result = system.Load(
            window, std::string(ORCHID_NX_FIXTURE_DIR) + "/home_menu_native_extras.nx", params);
        REQUIRE(result == Core::SystemResultStatus::Success);
        REQUIRE(system.ApplicationProcess() != nullptr);
        REQUIRE(system.ApplicationProcess()->GetReferenceCount() >= 2);

        u32 refs_at_sm_reset = 0;
        Core::TestSeam::SetHandler([&](const std::string& point) {
            if (point != "shutdown:service-manager-reset") {
                return;
            }
            if (auto* const app = system.ApplicationProcess()) {
                refs_at_sm_reset = app->GetReferenceCount();
                if (refs_at_sm_reset > 1) {
                    system.GetAppletManager().CreateAndInsertByFrontendAppletParameters(nullptr,
                                                                                        params);
                }
            }
        });

        system.ShutdownMainProcess();
        Core::TestSeam::SetHandler(nullptr);

        CHECK(refs_at_sm_reset == 1);
    }
}
