// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QApplication>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#ifdef ORCHID_PGO_GENERATE
#include <chrono>
#include <thread>
#endif

#include "common/fs/fs_paths.h"
#include "frontend_common/shader_disk_cache.h"
#include "startup_checks.h"
#include "yuzu/spotlight/theme.h"

#if YUZU_ROOM
#include <cstring>
#include "dedicated_room/yuzu_room.h"
#endif
#ifdef __unix__
#include "qt_common/gui_settings.h"
#endif

#ifndef _WIN32
#include <sys/resource.h>
#endif

#if defined(__APPLE__)
#include <climits>
#include <cstdlib>
#include <cstring>
#endif

#include "common/fs/path_util.h"
#include "main_window.h"

#ifdef _WIN32
#include <exception>
#include <windows.h>
#include <QScreen>

// An exception that nothing catches ends a GUI program without any trace: there is no console and
// possibly no log file yet. Show it instead. Stays installed for the whole run.
[[noreturn]] static void ShowFatalError() {
    std::string text = "Loquat has to close because of an unexpected error.";
    if (const std::exception_ptr error = std::current_exception()) {
        try {
            std::rethrow_exception(error);
        } catch (const std::exception& e) {
            text += "\n\n";
            text += e.what();
        } catch (...) {
        }
    }
    // The Vulkan check child runs unattended while the parent waits for it: no dialog there.
    char startup_check[8];
    if (GetEnvironmentVariableA(STARTUP_CHECK_ENV_VAR, startup_check, sizeof(startup_check)) == 0) {
        std::wstring wide(text.size(), L'\0');
        const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                             wide.data(), static_cast<int>(wide.size()));
        wide.resize(size > 0 ? static_cast<size_t>(size) : 0);
        MessageBoxW(nullptr, wide.c_str(), L"Loquat", MB_OK | MB_ICONERROR);
    }
    std::abort();
}

static void OverrideWindowsFont() {
    // Qt5 chooses these fonts on Windows and they have fairly ugly alphanumeric/cyrillic characters
    // Asking to use "MS Shell Dlg 2" gives better other chars while leaving the Chinese Characters.
    const QString startup_font = QApplication::font().family();
    const QStringList ugly_fonts = {QStringLiteral("SimSun"), QStringLiteral("PMingLiU")};
    if (ugly_fonts.contains(startup_font)) {
        QApplication::setFont(QFont(QStringLiteral("MS Shell Dlg 2"), 9, QFont::Normal));
    }
}
#endif

static Qt::HighDpiScaleFactorRoundingPolicy GetHighDpiRoundingPolicy() {
#ifdef _WIN32
    // For Windows, we want to avoid scaling artifacts on fractional scaling ratios.
    // This is done by setting the optimal scaling policy for the primary screen.

    // Create a temporary QApplication.
    int temp_argc = 0;
    char** temp_argv = nullptr;
    QApplication temp{temp_argc, temp_argv};

    // Get the current screen geometry.
    const QScreen* primary_screen = QGuiApplication::primaryScreen();
    if (primary_screen == nullptr) {
        return Qt::HighDpiScaleFactorRoundingPolicy::PassThrough;
    }

    const QRect screen_rect = primary_screen->geometry();
    const qreal real_ratio = primary_screen->devicePixelRatio();
    const qreal real_width = std::trunc(screen_rect.width() * real_ratio);
    const qreal real_height = std::trunc(screen_rect.height() * real_ratio);

    // Recommended minimum width and height for proper window fit.
    // Any screen with a lower resolution than this will still have a scale of 1.
    constexpr qreal minimum_width = 1350.0;
    constexpr qreal minimum_height = 900.0;

    const qreal width_ratio = std::max(1.0, real_width / minimum_width);
    const qreal height_ratio = std::max(1.0, real_height / minimum_height);

    // Get the lower of the 2 ratios and truncate, this is the maximum integer scale.
    const qreal max_ratio = std::trunc(std::min(width_ratio, height_ratio));
    return max_ratio > real_ratio ? Qt::HighDpiScaleFactorRoundingPolicy::Round
                                  : Qt::HighDpiScaleFactorRoundingPolicy::Floor;
#else
    // Other OSes should be better than Windows at fractional scaling.
    return Qt::HighDpiScaleFactorRoundingPolicy::PassThrough;
#endif
}

static void ParseSwitchFile(const std::filesystem::path& path,
                            std::map<std::string, std::string>& switches) {
    std::ifstream file{path};
    if (!file) {
        return;
    }
    std::string line;
    while (std::getline(file, line)) {
        line.erase(0, line.find_first_not_of(" \t\r\""));
        line.erase(line.find_last_not_of(" \t\r\"") + 1);
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        std::string name = line.substr(0, eq);
        std::string value = line.substr(eq + 1);
        name.erase(name.find_last_not_of(" \t") + 1);
        value.erase(0, value.find_first_not_of(" \t\""));
        if (!name.empty()) {
            switches.insert_or_assign(std::move(name), std::move(value));
        }
    }
}

static void LoadNx2Switches(const char* argv0) {
    std::map<std::string, std::string> switches;
#ifdef __APPLE__
    ParseSwitchFile(Common::FS::GetBundleDirectory() / "Contents/Resources/nx2_switches.txt",
                    switches);
#endif
#ifdef _WIN32
    // argv and getenv hold text in the system code page. A std::filesystem::path made from such a
    // string is wrong, and libstdc++ (the MinGW build) reads it as UTF-8 and throws on any other
    // byte sequence: the program ended here, before the first window or log line, whenever its
    // folder had a non-ASCII character such as an accent. So ask Windows for wide strings.
    (void)argv0;
    ParseSwitchFile(Common::FS::GetExeDirectory() / "nx2_switches.txt", switches);
    // The legacy "eden" file is read first, so the "orchid" one wins where both set a switch.
    for (const char* dir : {EDEN_DIR, ORCHID_DIR}) {
        if (const wchar_t* appdata = _wgetenv(L"APPDATA")) {
            ParseSwitchFile(std::filesystem::path{appdata} / dir / "nx2_switches.txt", switches);
        } else if (const wchar_t* home = _wgetenv(L"HOME")) {
            ParseSwitchFile(std::filesystem::path{home} / ".config" / dir / "nx2_switches.txt",
                            switches);
        }
    }
#else
    std::error_code ec;
    const std::filesystem::path exe = std::filesystem::absolute(argv0, ec);
    if (!ec) {
        ParseSwitchFile(exe.parent_path() / "nx2_switches.txt", switches);
    }
    // The user's own file: the legacy "eden" location is still read, the "orchid" one is read
    // after it and so wins where both set the same switch.
    for (const char* dir : {EDEN_DIR, ORCHID_DIR}) {
        if (const char* appdata = std::getenv("APPDATA")) {
            ParseSwitchFile(std::filesystem::path{appdata} / dir / "nx2_switches.txt", switches);
        } else if (const char* home = std::getenv("HOME")) {
            ParseSwitchFile(std::filesystem::path{home} / ".config" / dir / "nx2_switches.txt",
                            switches);
        }
    }
#endif
    for (const auto& [name, value] : switches) {
        if (std::getenv(name.c_str()) != nullptr) {
            continue;
        }
#ifdef _WIN32
        _putenv_s(name.c_str(), value.c_str());
#else
        setenv(name.c_str(), value.c_str(), 1);
#endif
    }
}

#ifdef ORCHID_PGO_GENERATE
// Training build only (-fprofile-generate -DORCHID_PGO_GENERATE): a stopped game can leave the
// process unable to exit normally, which would lose the profile, so it is saved every 30 s. The
// default profile name merges into the file, so each save adds only the counts since the last one.
extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_reset_counters(void);
static void StartProfileWriter() {
    std::thread([] {
        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds{30});
            if (__llvm_profile_write_file() == 0) {
                __llvm_profile_reset_counters();
            }
        }
    }).detach();
}
#endif

int main(int argc, char* argv[]) {
#ifdef _WIN32
    std::set_terminate(ShowFatalError);
#endif
#ifdef ORCHID_PGO_GENERATE
    StartProfileWriter();
#endif
    LoadNx2Switches(argv[0]);
    FrontendCommon::SetUpShaderDiskCaches();

#if YUZU_ROOM
    bool launch_room = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--room") == 0) {
            launch_room = true;
        }
    }

    if (launch_room) {
        LaunchRoom(argc, argv, true);
        return 0;
    }
#endif

    bool has_broken_vulkan = false;
    bool is_child = false;
    if (const auto probe_exit_code = CheckEnvVars(&is_child)) {
        return *probe_exit_code;
    }

    if (StartupChecks(argv[0], &has_broken_vulkan,
                      Settings::values.perform_vulkan_check.GetValue())) {
        return 0;
    }

#ifdef YUZU_CRASH_DUMPS
    Breakpad::InstallCrashHandler();
#endif

    // Init settings params
    QCoreApplication::setOrganizationName(QStringLiteral("eden"));
    QCoreApplication::setApplicationName(QStringLiteral("Orchid"));

    // Increases the maximum open file limit.
    // TODO: This should be common to all frontends.
#ifdef _WIN32
    // MSVCRT limits this to 2048 for some inexplicable (and likely arcane) reason,
    // so we have to account for that as well.
#ifdef __MSVCRT__
    _setmaxstdio(2048);
#else
    _setmaxstdio(8192);
#endif // __MSVCRT__
#elif defined(__unix__) || defined(__APPLE__)
    // Raise the open file limit to at least 8192, or the hard limit.
    // Most sane systems should not hit the hard limit here.
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rl.rlim_cur = std::min<rlim_t>(1048576, rl.rlim_max);
        setrlimit(RLIMIT_NOFILE, &rl);
    }
#endif // _WIN32

#if defined(__APPLE__)
    // Convert the relative path to an absolute path before the chdir
    char resolved[PATH_MAX];
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-u") == 0 || strcmp(argv[i], "-input-profile") == 0) {
            ++i;
        } else if (argv[i][0] != '-' && argv[i][0] != '/' && realpath(argv[i], resolved)) {
            argv[i] = strdup(resolved);
        }
    }

    // If you start a bundle (binary) on OSX without the Terminal, the working directory is "/".
    // But since we require the working directory to be the executable path for the location of
    // the user folder in the Qt Frontend, we need to cd into that working directory
    const auto bin_path = Common::FS::GetBundleDirectory() / "..";
    chdir(Common::FS::PathToUTF8String(bin_path).c_str());
#endif

#ifdef __unix__
    // Set the DISPLAY variable in order to open web browsers
    // TODO (lat9nq): Find a better solution for AppImages to start external applications
    if (QString::fromLocal8Bit(qgetenv("DISPLAY")).isEmpty()) {
        qputenv("DISPLAY", ":0");
    }

    if (GraphicsBackend::GetForceX11() && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "xcb");

    // Fix the Wayland appId. This needs to match the name of the .desktop file without the .desktop
    // suffix.
    QGuiApplication::setDesktopFileName(QStringLiteral("dev.orchid.orchid"));
#endif

    auto rounding_policy = GetHighDpiRoundingPolicy();
    QApplication::setHighDpiScaleFactorRoundingPolicy(rounding_policy);

#ifdef _WIN32
    QApplication::setStyle(QStringLiteral("windowsvista"));
#endif

    QApplication app(argc, argv);
    Spotlight::LoadFonts();

#ifdef _WIN32
    OverrideWindowsFont();
#endif

    // Qt changes the locale and causes issues in float conversion using std::to_string() when
    // generating shaders
    setlocale(LC_ALL, "C");

    MainWindow main_window{has_broken_vulkan};
    // After settings have been loaded by GMainWindow, apply the filter
    main_window.show();

    app.connect(&app, &QGuiApplication::applicationStateChanged, &main_window, &MainWindow::OnAppFocusStateChanged);
    return app.exec();
}
