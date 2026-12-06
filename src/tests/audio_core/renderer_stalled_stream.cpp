// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/adsp/apps/audio_renderer/audio_renderer.h"
#include "audio_core/renderer/command/command_list_header.h"
#include "audio_core/sink/sink.h"
#include "audio_core/sink/sink_stream.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace std::chrono_literals;
using AudioCore::ADSP::AudioRenderer::AudioRenderer;
using Clock = std::chrono::steady_clock;

constexpr auto Deadline = 500ms;

class StalledStream final : public AudioCore::Sink::SinkStream {
public:
    StalledStream(Core::System& emu_system, AudioCore::Sink::StreamType stream_type)
        : SinkStream{emu_system, stream_type} {
        device_channels = 2;
    }

    void Start(bool = false) override {
        paused = false;
    }

    void Stop() override {
        SignalPause();
    }

    std::atomic<u32> parked{};

private:
    void WaitingForSpace() override {
        ++parked;
    }
};

class StalledSink final : public AudioCore::Sink::Sink {
public:
    AudioCore::Sink::SinkStream* AcquireSinkStream(Core::System& system, u32 channels,
                                                   const std::string&,
                                                   AudioCore::Sink::StreamType type) override {
        auto& stream = streams.emplace_back(std::make_unique<StalledStream>(system, type));
        stream->SetSystemChannels(channels);
        return stream.get();
    }
    void CloseStream(AudioCore::Sink::SinkStream*) override {}
    void CloseStreams() override {}
    f32 GetDeviceVolume() const override {
        return 1.0f;
    }
    void SetDeviceVolume(f32) override {}
    void SetSystemVolume(f32) override {}

    std::vector<std::unique_ptr<StalledStream>> streams;
};

struct RendererFixture {
    ScopedSystemTestContext env;
    Core::System system;
    std::unique_ptr<Kernel::KProcess> process;

    RendererFixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
    }

    ~RendererFixture() {
        if (process) {
            system.Kernel().UnregisterKernelObject(process.get());
            process.reset();
        }
        system.CoreTiming().Reset();
    }
};

template <typename Predicate>
bool WaitFor(Predicate predicate, std::chrono::milliseconds deadline = Deadline) {
    const auto until = Clock::now() + deadline;
    while (!predicate()) {
        if (Clock::now() >= until) {
            return false;
        }
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

struct alignas(16) CommandList {
    explicit CommandList(u32 count) {
        header.command_count = count;
    }
    AudioCore::Renderer::CommandListHeader header{};
    std::array<u8, 0x40> commands{};
};

StalledStream& ParkRender(RendererFixture& fixture, StalledSink& sink, AudioRenderer& renderer,
                          CommandList& list) {
    REQUIRE(!sink.streams.empty());
    auto& stream = *sink.streams[0];
    stream.Start();
    AudioCore::Sink::SinkBuffer block{240, 0, 0, false};
    std::array<s16, 480> samples{};
    for (int i = 0; i < 8; ++i) {
        stream.AppendBuffer(block, samples);
    }
    const u32 parked = stream.parked;
    renderer.SetCommandBuffer(0, reinterpret_cast<AudioCore::CpuAddr>(&list), sizeof(list),
                              2'000'000, 0, fixture.process.get(), false);
    renderer.Signal();
    REQUIRE(WaitFor([&] { return stream.parked > parked; }));
    return stream;
}

bool StopsPromptly(AudioRenderer& renderer, StalledStream& stream) {
    std::atomic<bool> stopped{};
    std::jthread stopper([&] {
        renderer.Stop();
        stopped = true;
    });
    const bool prompt = WaitFor([&] { return stopped.load(); });
    if (!prompt) {
        stream.Stop();
    }
    return prompt;
}

}

TEST_CASE("Stopping the audio renderer releases a render waiting on a stalled stream",
          "[audio_core][renderer_stalled_stream]") {
    HangWatchdog watchdog{std::chrono::seconds{10}, "AudioRenderer::Stop hung for 10 s"};
    RendererFixture fixture;
    StalledSink sink;
    AudioRenderer renderer{fixture.system, sink};
    renderer.Start();
    CommandList list{0};
    auto& stream = ParkRender(fixture, sink, renderer, list);
    CHECK(StopsPromptly(renderer, stream));
}

TEST_CASE("A wait for a render on a stalled stream ends when it is stopped",
          "[audio_core][renderer_stalled_stream]") {
    HangWatchdog watchdog{std::chrono::seconds{10}, "AudioRenderer::Wait hung for 10 s"};
    RendererFixture fixture;
    StalledSink sink;
    AudioRenderer renderer{fixture.system, sink};
    renderer.Start();
    CommandList list{0};
    auto& stream = ParkRender(fixture, sink, renderer, list);

    std::atomic<bool> returned{};
    std::jthread waiter([&](std::stop_token stop_token) {
        renderer.Wait(stop_token);
        returned = true;
    });
    CHECK_FALSE(returned);
    waiter.request_stop();
    const bool prompt = WaitFor([&] { return returned.load(); });
    if (!prompt) {
        stream.Stop();
    }
    waiter.join();
    CHECK(prompt);
    CHECK(StopsPromptly(renderer, stream));
}

TEST_CASE("Nothing of a render the stop ended reaches the next start",
          "[audio_core][renderer_stalled_stream]") {
    HangWatchdog watchdog{std::chrono::seconds{10}, "AudioRenderer restart hung for 10 s"};
    RendererFixture fixture;
    StalledSink sink;
    AudioRenderer renderer{fixture.system, sink};
    renderer.Start();
    CommandList old_list{1};
    auto& stream = ParkRender(fixture, sink, renderer, old_list);
    REQUIRE(StopsPromptly(renderer, stream));
    CHECK(renderer.GetRemainCommandCount(0) == 0);

    renderer.Start();
    CommandList new_list{1};
    renderer.SetCommandBuffer(1, reinterpret_cast<AudioCore::CpuAddr>(&new_list), sizeof(new_list),
                              2'000'000, 0, fixture.process.get(), false);
    renderer.Signal();
    std::atomic<bool> rendered{};
    std::jthread waiter([&](std::stop_token stop_token) {
        renderer.Wait(stop_token);
        rendered = true;
    });
    const bool responded = WaitFor([&] { return rendered.load(); });
    waiter.request_stop();
    waiter.join();
    CHECK(responded);
    CHECK(renderer.GetRemainCommandCount(0) == 0);
    CHECK(renderer.GetRemainCommandCount(1) == 1);

    renderer.ClearRemainCommandCount(1);
    renderer.Signal();
    renderer.Wait(std::stop_token{});
    CHECK(renderer.GetRemainCommandCount(1) == 0);
    renderer.Stop();
}

TEST_CASE("Paused stream does not park in WaitingForSpace",
          "[audio_core][renderer_stalled_stream]") {
    Core::System system;
    StalledStream stream{system, AudioCore::Sink::StreamType::Render};
    stream.SetRingSize(4);
    AudioCore::Sink::SinkBuffer block{240, 0, 0, false};
    std::array<s16, 480> samples{};
    for (int i = 0; i < 8; ++i) {
        stream.AppendBuffer(block, samples);
    }
    stream.WaitFreeSpace(std::stop_token{});
    CHECK(stream.parked.load() == 0);
}
