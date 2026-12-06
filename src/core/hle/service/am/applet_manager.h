// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>

#include "core/file_sys/vfs/vfs_types.h"
#include "core/hle/service/am/am_types.h"

namespace Loader {
struct ProgramLaunch;
}

namespace Core {
class System;
}

namespace Service {
class Process;
}

namespace Service::AM {

class WindowSystem;

enum class LaunchType {
    FrontendInitiated,
    ApplicationInitiated,
};

struct FrontendAppletParameters {
    ProgramId program_id{};
    AppletId applet_id{};
    AppletType applet_type{};
    LaunchType launch_type{};
    s32 program_index{};
    s32 previous_program_index{-1};
    std::optional<std::size_t> switched_program_index;
    u64 target_program_id{};
    FileSys::VirtualFile launch_file;
    std::shared_ptr<Loader::ProgramLaunch> launch;
    bool launch_prepared{};

    void PrepareLaunch(Core::System& system, FileSys::VirtualFile file);

    void SetApplicationInitiatedProgramSwitch(s32 index) {
        launch.reset();
        launch_prepared = false;
        target_program_id = 0;
        launch_type = LaunchType::ApplicationInitiated;
        program_index = index;
        switched_program_index = std::nullopt;
        if (index >= 0) {
            switched_program_index = static_cast<std::size_t>(index);
        }
    }

    constexpr bool IsGameLaunch() const { return applet_type == AppletType::Application; }
    constexpr bool IsSwitch1HomeMenu() const {
        return applet_id == AppletId::QLaunch && program_id == u64(AppletProgramId::QLaunch);
    }
};

class AppletManager {
public:
    explicit AppletManager(Core::System& system);
    ~AppletManager();

    void CreateAndInsertByFrontendAppletParameters(std::unique_ptr<Process> process,
                                                   const FrontendAppletParameters& params);
    void RequestExit();
    void DropPendingProcess();
    void OperationModeChanged();

public:
    void SetWindowSystem(WindowSystem* window_system);
    [[nodiscard]] WindowSystem* GetWindowSystem() const { return m_window_system; }

private:
    Core::System& m_system;

    std::mutex m_lock;
    std::condition_variable m_cv;

    WindowSystem* m_window_system{};
    bool m_docked{}; // console mode the applets were last told about

    FrontendAppletParameters m_pending_parameters{};
    std::unique_ptr<Process> m_pending_process{};
};

} // namespace Service::AM
