// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <memory>
#include <sstream>
#include <stop_token>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/host1x_test_process.h"
#include "video_core/cdma_pusher.h"
#include "video_core/host1x/host1x.h"

namespace CdmaPusherTeardownTest {

struct Probe {
    std::promise<void> entered;
    std::stop_token stop;
    std::atomic<bool> destroyed{};
    std::atomic<bool> ran_after_destroy{};
    std::atomic<int> calls{};
};

static Probe* active_probe{};

class Pusher final : public Tegra::CDmaPusher {
public:
    explicit Pusher(Tegra::Host1x::Host1x& host1x_)
        : CDmaPusher{host1x_, static_cast<s32>(Tegra::ChClassId::NvDec)} {
        active_probe->stop = thread.get_stop_token();
    }

    ~Pusher() override {
        StopThread();
        active_probe->destroyed.store(true);
    }

protected:
    void ProcessMethod(u32, u32) override {
        if (active_probe->calls.fetch_add(1) == 0) {
            active_probe->entered.set_value();
            const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds{5};
            while (!active_probe->stop.stop_requested()) {
                if (std::chrono::steady_clock::now() >= limit) {
                    std::fputs("The test 5 s bound for the stop expired\n", stderr);
                    std::abort();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
        }
        if (active_probe->destroyed.load()) {
            active_probe->ran_after_destroy.store(true);
        }
    }
};

constexpr u32 Immediate(Tegra::ThiMethod method, u32 value) {
    return (static_cast<u32>(Tegra::ChSubmissionMode::Immediate) << 28) |
           (static_cast<u32>(method) << 16) | value;
}

}

using namespace CdmaPusherTeardownTest;

TEST_CASE("Destroying a CDmaPusher stops its thread and its list before its derived part is gone",
          "[video_core][cdma_pusher]") {
    HangWatchdog watchdog{std::chrono::seconds{10}, "CDmaPusher teardown hung for 10 s"};
    ScopedSystemTestContext context;
    Core::System system;
    SCOPE_EXIT {
        system.CoreTiming().Reset();
    };
    system.Initialize();
    Tests::Host1xTestProcess process{system};
    auto host1x = std::make_unique<Tegra::Host1x::Host1x>(system);

    const std::array<u32, 3> words{
        Immediate(Tegra::ThiMethod::SetMethod0, 0),
        Immediate(Tegra::ThiMethod::SetMethod1, 1),
        Immediate(Tegra::ThiMethod::SetMethod1, 2),
    };
    std::memcpy(process.Page(), words.data(), sizeof(words));

    Probe probe;
    active_probe = &probe;
    SCOPE_EXIT {
        active_probe = nullptr;
    };
    auto entered = probe.entered.get_future();
    auto pusher = std::make_unique<Pusher>(*host1x);
    pusher->PushEntries(Tegra::ChCommandHeaderList{process.Memory(),
                                                   Tests::Host1xTestProcess::PageAddress,
                                                   words.size()});
    REQUIRE(entered.wait_for(std::chrono::seconds{5}) == std::future_status::ready);

    std::promise<void> destroyed;
    auto done = destroyed.get_future();
    std::jthread teardown{[&pusher, &destroyed] {
        pusher.reset();
        destroyed.set_value();
    }};
    REQUIRE(done.wait_for(std::chrono::seconds{5}) == std::future_status::ready);
    REQUIRE(probe.calls.load() == 1);
    REQUIRE_FALSE(probe.ran_after_destroy.load());

    for (const char* path : {"/host1x/nvdec.cpp", "/host1x/vic.cpp"}) {
        std::ifstream source{std::string(ORCHID_VIDEO_CORE_DIR) + path};
        REQUIRE(source.is_open());
        std::ostringstream text;
        text << source.rdbuf();
        CHECK(text.str().find("StopThread();") != std::string::npos);
    }
}
