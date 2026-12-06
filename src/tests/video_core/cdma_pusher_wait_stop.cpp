// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <stop_token>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/host1x_test_process.h"
#include "video_core/cdma_pusher.h"
#include "video_core/host1x/control.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/syncpoint_manager.h"

namespace CdmaPusherWaitStopTest {

class Pusher final : public Tegra::CDmaPusher {
public:
    Pusher(Tegra::Host1x::Host1x& host1x_, std::promise<void>& entered_, std::atomic<int>& calls_)
        : CDmaPusher{host1x_, static_cast<s32>(Tegra::ChClassId::NvDec)}, entered{entered_},
          calls{calls_} {}

    ~Pusher() override {
        StopThread();
    }

protected:
    void ProcessMethod(u32, u32) override {
        if (calls.fetch_add(1) == 0) {
            entered.set_value();
        }
    }

private:
    std::promise<void>& entered;
    std::atomic<int>& calls;
};

constexpr u32 SetClass(Tegra::ChClassId class_id) {
    return (static_cast<u32>(Tegra::ChSubmissionMode::SetClass) << 28) |
           (static_cast<u32>(class_id) << 6);
}

constexpr u32 Immediate(u32 method, u32 value) {
    return (static_cast<u32>(Tegra::ChSubmissionMode::Immediate) << 28) | (method << 16) | value;
}

}

using namespace CdmaPusherWaitStopTest;

TEST_CASE("Destroying a CDmaPusher ends a Control syncpoint wait nothing will increment",
          "[video_core][cdma_pusher][cdma_pusher_wait_stop]") {
    HangWatchdog watchdog{std::chrono::seconds{10}, "CDmaPusher Control wait hung for 10 s"};
    ScopedSystemTestContext context;
    Core::System system;
    SCOPE_EXIT {
        system.CoreTiming().Reset();
    };
    system.Initialize();
    Tests::Host1xTestProcess process{system};
    auto host1x = std::make_unique<Tegra::Host1x::Host1x>(system);

    using Control = Tegra::Host1x::Control;
    const std::array<u32, 8> words{
        SetClass(Tegra::ChClassId::NvDec),
        Immediate(static_cast<u32>(Tegra::ThiMethod::SetMethod0), 0),
        Immediate(static_cast<u32>(Tegra::ThiMethod::SetMethod1), 0),
        SetClass(Tegra::ChClassId::Control),
        Immediate(static_cast<u32>(Control::Method::LoadSyncptPayload32), 1),
        Immediate(static_cast<u32>(Control::Method::WaitSyncpt), 7),
        SetClass(Tegra::ChClassId::NvDec),
        Immediate(static_cast<u32>(Tegra::ThiMethod::SetMethod1), 0),
    };
    std::memcpy(process.Page(), words.data(), sizeof(words));

    std::promise<void> entered;
    std::atomic<int> calls{};
    auto running = entered.get_future();
    auto pusher = std::make_unique<Pusher>(*host1x, entered, calls);
    pusher->PushEntries(Tegra::ChCommandHeaderList{process.Memory(),
                                                   Tests::Host1xTestProcess::PageAddress,
                                                   words.size()});
    REQUIRE(running.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    std::promise<void> destroyed;
    auto done = destroyed.get_future();
    std::jthread teardown{[&pusher, &destroyed] {
        pusher.reset();
        destroyed.set_value();
    }};
    const bool stopped_without_increment =
        done.wait_for(std::chrono::milliseconds{300}) == std::future_status::ready;
    if (!stopped_without_increment) {
        host1x->GetSyncpointManager().IncrementHost(7);
        REQUIRE(done.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
    }
    teardown.join();
    CHECK(stopped_without_increment);
    CHECK(host1x->GetSyncpointManager().GetHostSyncpointValue(7) == 0);
    CHECK(calls.load() == 1);
}

TEST_CASE("A host syncpoint wait with a stop token ends when stopped or reached",
          "[video_core][syncpoint_manager][cdma_pusher_wait_stop]") {
    HangWatchdog watchdog{std::chrono::seconds{10}, "WaitHost stop token test hung for 10 s"};
    Tegra::Host1x::SyncpointManager manager;
    std::stop_source stop;
    std::promise<bool> result;
    auto waited = result.get_future();
    std::jthread waiter{[&] { result.set_value(manager.WaitHost(3, 1, stop.get_token())); }};
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    stop.request_stop();
    REQUIRE(waited.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
    REQUIRE_FALSE(waited.get());
    REQUIRE(manager.WaitHost(3, 0, stop.get_token()));
    REQUIRE(manager.WaitHost(Tegra::Host1x::SyncpointManager::NUM_MAX_SYNCPOINTS, 1,
                             stop.get_token()));

    std::stop_source fresh;
    std::promise<bool> woken;
    auto increment_seen = woken.get_future();
    std::jthread reacher{[&] { woken.set_value(manager.WaitHost(4, 1, fresh.get_token())); }};
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    manager.IncrementHost(4);
    REQUIRE(increment_seen.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
    REQUIRE(increment_seen.get());
}
