// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "tests/core/system_test_context.h"
#include "video_core/fence_manager.h"
#include "video_core/gpu.h"
#include "video_core/renderer_null/null_rasterizer.h"

namespace FenceManagerTeardownTest {

struct Cache {
    std::mutex mutex;
    bool HasAsyncFlushWork() const {
        return false;
    }
    bool HasUncommittedFlushes() const {
        return true;
    }
    bool HasUncommittedBufferDownloads() const {
        return false;
    }
    bool ShouldWaitAsyncFlushes() const {
        return false;
    }
    void CommitAsyncFlushes() {}
    void PopAsyncFlushes() {}
    void AccumulateFlushes() {}
    bool WaitAsyncFlushBudget(std::stop_token) {
        return true;
    }
};

struct Fence final : VideoCommon::FenceBase {
    explicit Fence(bool stubbed, u64 tick_) : VideoCommon::FenceBase{stubbed}, tick{tick_} {}
    u64 tick{};
};

struct Traits {
    using FenceType = std::shared_ptr<Fence>;
    using TextureCacheType = Cache;
    using BufferCacheType = Cache;
    using QueryCacheType = Cache;
    static constexpr bool HAS_ASYNC_CHECK = true;
};

struct State {
    std::atomic<bool> destroyed{};
    std::atomic<bool> called_after_destroy{};
    u64 next_tick{};
};

class TestFenceManager final : public VideoCommon::FenceManager<Traits> {
public:
    TestFenceManager(VideoCore::RasterizerInterface& rasterizer_, Tegra::GPU& gpu_, Cache& texture,
                     Cache& buffer, Cache& query, State& state_)
        : VideoCommon::FenceManager<Traits>{rasterizer_, gpu_, texture, buffer, query},
          state{state_} {}

    ~TestFenceManager() override {
        if (on_destroy) {
            on_destroy();
        }
        StopFenceThread();
        state.destroyed.store(true);
    }

    std::function<void()> on_destroy;
    std::function<void()> on_wait;

protected:
    std::shared_ptr<Fence> CreateFence(bool stubbed) override {
        return std::make_shared<Fence>(stubbed, ++state.next_tick);
    }

    void QueueFence(std::shared_ptr<Fence>&) override {}

    bool IsFenceSignaled(std::shared_ptr<Fence>&) const override {
        if (state.destroyed.load()) {
            state.called_after_destroy.store(true);
        }
        return true;
    }

    void WaitFence(std::shared_ptr<Fence>&) override {
        if (on_wait) {
            on_wait();
        }
        if (state.destroyed.load()) {
            state.called_after_destroy.store(true);
        }
    }

private:
    State& state;
};

}

using namespace FenceManagerTeardownTest;

TEST_CASE("Destroying a fence manager stops the fencing thread before derived teardown",
          "[video_core][fence_manager_teardown]") {
    HangWatchdog watchdog{std::chrono::seconds{10}, "fence manager teardown hung for 10 s"};
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    system.InitializeHost1x();
    SCOPE_EXIT {
        system.CoreTiming().Reset();
    };
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    Cache texture, buffer, query;
    State state;

    const auto previous = Settings::values.gpu_fence_behavior.GetValue();
    SCOPE_EXIT {
        Settings::values.gpu_fence_behavior.SetValue(previous);
    };
    Settings::values.gpu_fence_behavior.SetValue(Settings::GpuFenceBehavior::Accurate);

    auto manager =
        std::make_unique<TestFenceManager>(rasterizer, gpu, texture, buffer, query, state);
    bool held{};
    std::promise<void> waiting;
    std::promise<void> destroying;
    auto waited = waiting.get_future();
    auto destroy_begun = destroying.get_future();
    manager->on_wait = [&] {
        if (!held) {
            held = true;
            waiting.set_value();
            destroy_begun.wait_for(std::chrono::seconds{5});
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
    };
    manager->on_destroy = [&] { destroying.set_value(); };

    REQUIRE(manager->SignalFence([] {}));
    REQUIRE(waited.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
    REQUIRE(manager->SignalFence([] {}));

    std::promise<void> destroyed;
    auto done = destroyed.get_future();
    std::jthread teardown{[&manager, &destroyed] {
        manager.reset();
        destroyed.set_value();
    }};
    REQUIRE(done.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
    REQUIRE_FALSE(state.called_after_destroy.load());

    std::ifstream source{std::string(ORCHID_VIDEO_CORE_DIR) + "/renderer_vulkan/vk_fence_manager.cpp"};
    REQUIRE(source.is_open());
    std::ostringstream text;
    text << source.rdbuf();
    CHECK(text.str().find("StopFenceThread();") != std::string::npos);
}
