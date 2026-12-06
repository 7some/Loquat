// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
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
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/test_seam.h"
#include "qt_common/abstract/frontend.h"
#include "qt_common/qt_common.h"
#include "qt_common/render/emu_thread.h"
#include "tests/core/system_test_context.h"

namespace QtCommon::Frontend {

StandardButton ShowMessage(Icon, const QString&, const QString&, StandardButtons, QObject*) {
    return StandardButton::Ok;
}

}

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

TEST_CASE("EmuThread skips starting guest cores when stopped during shader load",
          "[qt_common][emu_thread_stop]") {
    HangWatchdog watchdog{std::chrono::seconds{15}, "EmuThread stop during shader load hung"};
    ScopedSystemTestContext environment;
    const auto previous_renderer = Settings::values.renderer_backend.GetValue();
    const auto previous_sink = Settings::values.sink_id.GetValue();
    const auto previous_disk_cache = Settings::values.use_disk_shader_cache.GetValue();
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);
    Settings::values.use_disk_shader_cache.SetValue(false);

    auto previous_system = std::move(QtCommon::system);
    QtCommon::system = std::make_unique<Core::System>();
    SCOPE_EXIT {
        Core::TestSeam::SetHandler(nullptr);
        QtCommon::system = std::move(previous_system);
        Settings::values.renderer_backend.SetValue(previous_renderer);
        Settings::values.sink_id.SetValue(previous_sink);
        Settings::values.use_disk_shader_cache.SetValue(previous_disk_cache);
    };

    FileSys::ManualContentProvider manual;
    auto& system = *QtCommon::system;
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

        std::atomic<int> cores_started{0};
        Core::TestSeam::SetHandler([&](const std::string& point) {
            if (point == "cpu_manager:core-started") {
                cores_started.fetch_add(1, std::memory_order_relaxed);
            }
        });

        EmuThread emu_thread;
        emu_thread.ForceStop();
        emu_thread.start();
        REQUIRE(emu_thread.wait(10'000));
        Core::TestSeam::SetHandler(nullptr);

        CHECK(cores_started.load(std::memory_order_relaxed) == 0);
    }
}
