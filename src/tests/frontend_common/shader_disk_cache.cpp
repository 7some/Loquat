// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

#include "common/fs/fs_paths.h"
#include "common/scope_exit.h"
#include "frontend_common/shader_disk_cache.h"

namespace {

#if defined(__unix__) && !defined(__APPLE__)
struct ScopedEnvVar {
    explicit ScopedEnvVar(const char* name_) : name(name_) {
        if (const char* current = std::getenv(name.c_str())) {
            original = current;
        }
    }

    ~ScopedEnvVar() {
        if (original) {
            setenv(name.c_str(), original->c_str(), 1);
        } else {
            unsetenv(name.c_str());
        }
    }

    std::string name;
    std::optional<std::string> original;
};
#endif

}

TEST_CASE("FrontendCommon: SetUpShaderDiskCaches configures defaults and preserves overrides",
          "[frontend_common][shader_disk_cache]") {
#if defined(__unix__) && !defined(__APPLE__)
    ScopedEnvVar keep_xdg("XDG_CACHE_HOME");
    ScopedEnvVar keep_home("HOME");
    ScopedEnvVar keep_nv_path("__GL_SHADER_DISK_CACHE_PATH");
    ScopedEnvVar keep_nv_size("__GL_SHADER_DISK_CACHE_SIZE");
    ScopedEnvVar keep_mesa_size("MESA_SHADER_CACHE_MAX_SIZE");

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto temp_root =
        std::filesystem::temp_directory_path() / ("orchid-disk-cache-test-" + std::to_string(stamp));
    const auto temp_cache = temp_root / "xdg";
    const auto temp_home = temp_root / "home";
    SCOPE_EXIT {
        std::error_code ec;
        std::filesystem::remove_all(temp_root, ec);
    };

    setenv("XDG_CACHE_HOME", temp_cache.c_str(), 1);
    setenv("HOME", temp_home.c_str(), 1);
    unsetenv("__GL_SHADER_DISK_CACHE_PATH");
    unsetenv("__GL_SHADER_DISK_CACHE_SIZE");
    unsetenv("MESA_SHADER_CACHE_MAX_SIZE");

    FrontendCommon::SetUpShaderDiskCaches();

    const char* nv_path = std::getenv("__GL_SHADER_DISK_CACHE_PATH");
    const char* nv_size = std::getenv("__GL_SHADER_DISK_CACHE_SIZE");
    const char* mesa_size = std::getenv("MESA_SHADER_CACHE_MAX_SIZE");
    REQUIRE(nv_path != nullptr);
    const auto expected_xdg_dir = temp_cache / ORCHID_DIR / "nvidia";
    CHECK(std::string(nv_path) == expected_xdg_dir.string());
    CHECK(std::filesystem::is_directory(expected_xdg_dir));
    REQUIRE(nv_size != nullptr);
    CHECK(std::string(nv_size) == "10737418240");
    REQUIRE(mesa_size != nullptr);
    CHECK(std::string(mesa_size) == "10G");

    setenv("MESA_SHADER_CACHE_MAX_SIZE", "4G", 1);
    setenv("__GL_SHADER_DISK_CACHE_SIZE", "2147483648", 1);
    setenv("__GL_SHADER_DISK_CACHE_PATH", "/custom/nv/cache", 1);
    FrontendCommon::SetUpShaderDiskCaches();
    CHECK(std::string(std::getenv("MESA_SHADER_CACHE_MAX_SIZE")) == "4G");
    CHECK(std::string(std::getenv("__GL_SHADER_DISK_CACHE_SIZE")) == "2147483648");
    CHECK(std::string(std::getenv("__GL_SHADER_DISK_CACHE_PATH")) == "/custom/nv/cache");

    setenv("XDG_CACHE_HOME", "a2345/relative", 1);
    unsetenv("__GL_SHADER_DISK_CACHE_PATH");
    FrontendCommon::SetUpShaderDiskCaches();
    const char* home_nv_path = std::getenv("__GL_SHADER_DISK_CACHE_PATH");
    REQUIRE(home_nv_path != nullptr);
    const auto expected_home_dir = temp_home / ".cache" / ORCHID_DIR / "nvidia";
    CHECK(std::string(home_nv_path) == expected_home_dir.string());
    CHECK(std::filesystem::is_directory(expected_home_dir));

    unsetenv("XDG_CACHE_HOME");
    setenv("HOME", "relative/home", 1);
    unsetenv("__GL_SHADER_DISK_CACHE_PATH");
    FrontendCommon::SetUpShaderDiskCaches();
    CHECK(std::getenv("__GL_SHADER_DISK_CACHE_PATH") == nullptr);
#else
    FrontendCommon::SetUpShaderDiskCaches();
    SUCCEED();
#endif
}
