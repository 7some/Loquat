// SPDX-FileCopyrightText: Copyright 2026 Orchid Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <deque>
#include <latch>
#include <mutex>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/nvdrv/nvdata.h"
#include "video_core/query_cache/bank_base.h"
#include "video_core/query_cache/query_stream.h"
#include "video_core/renderer_vulkan/present/layer.h"

namespace {

struct GuardedBank : VideoCommon::BankBase {
    explicit GuardedBank(size_t id_) : BankBase{4}, id{id_} {}
    size_t id{};
};

struct SlowQuery : VideoCommon::QueryBase {
    std::atomic<bool>* reader_started{};
    std::atomic<bool>* reader_finished{};
    std::atomic<bool>* raced{};

    explicit SlowQuery(int) : QueryBase{} {}

    SlowQuery(std::latch& in_ctor, std::atomic<bool>& started, std::atomic<bool>& finished,
              std::atomic<bool>& race)
        : QueryBase{}, reader_started{&started}, reader_finished{&finished}, raced{&race} {
        in_ctor.count_down();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{200};
        while (!reader_started->load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{30});
        if (reader_finished->load(std::memory_order_acquire)) {
            raced->store(true, std::memory_order_release);
        }
    }
};

class TestStreamer final : public VideoCommon::SimpleStreamer<SlowQuery> {
public:
    TestStreamer() : SimpleStreamer{0} {}

    size_t AddInitial() {
        return BuildQuery(0);
    }

    size_t AddSlow(std::latch& in_ctor, std::atomic<bool>& started, std::atomic<bool>& finished,
                   std::atomic<bool>& race) {
        return BuildQuery(in_ctor, started, finished, race);
    }

    SlowQuery* Fetch(size_t id) {
        return GetQuery(id);
    }

    size_t WriteCounter(VAddr, bool, u32, std::optional<u32>) override {
        return 0;
    }
};

}

TEST_CASE("BankPool::GetBank waits while ReserveBank grows the bank deque",
          "[video_core][query_pool_guards]") {
    VideoCommon::BankPool<GuardedBank> pool;
    const size_t first = pool.ReserveBank([](std::deque<GuardedBank>& banks, size_t idx) {
        banks.emplace_back(idx);
    });
    REQUIRE(first == 0);

    std::latch in_builder{1};
    std::atomic<bool> reader_started{false};
    std::atomic<bool> reader_finished{false};
    std::atomic<bool> raced{false};

    std::thread reader([&] {
        in_builder.wait();
        reader_started.store(true, std::memory_order_release);
        GuardedBank& bank = pool.GetBank(0);
        CHECK(bank.id == 0);
        reader_finished.store(true, std::memory_order_release);
    });

    const size_t second = pool.ReserveBank([&](std::deque<GuardedBank>& banks, size_t idx) {
        in_builder.count_down();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{200};
        while (!reader_started.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{30});
        if (reader_finished.load(std::memory_order_acquire)) {
            raced.store(true, std::memory_order_release);
        }
        banks.emplace_back(idx);
    });
    reader.join();

    CHECK(second == 1);
    CHECK(pool.BankCount() == 2);
    CHECK_FALSE(raced.load(std::memory_order_acquire));
}

TEST_CASE("SimpleStreamer::GetQuery waits while BuildQuery grows slot_queries",
          "[video_core][query_pool_guards]") {
    TestStreamer streamer;
    REQUIRE(streamer.AddInitial() == 0);

    std::latch in_ctor{1};
    std::atomic<bool> reader_started{false};
    std::atomic<bool> reader_finished{false};
    std::atomic<bool> raced{false};

    std::thread reader([&] {
        in_ctor.wait();
        reader_started.store(true, std::memory_order_release);
        SlowQuery* q = streamer.Fetch(0);
        CHECK(q != nullptr);
        reader_finished.store(true, std::memory_order_release);
    });

    const size_t second = streamer.AddSlow(in_ctor, reader_started, reader_finished, raced);
    reader.join();

    CHECK(second == 1);
    CHECK(streamer.Fetch(1) != nullptr);
    CHECK(streamer.Fetch(99) == nullptr);
    CHECK_FALSE(raced.load(std::memory_order_acquire));
}

TEST_CASE("WaitBeforeReplacingAntiAlias waits for active pass ticks only",
          "[video_core][query_pool_guards]") {
    const std::vector<u64> ticks{11, 22, 33};
    std::vector<u64> waited;

    Vulkan::WaitBeforeReplacingAntiAlias(false, ticks, [&](u64 tick) { waited.push_back(tick); });
    CHECK(waited.empty());

    Vulkan::WaitBeforeReplacingAntiAlias(true, ticks, [&](u64 tick) { waited.push_back(tick); });
    CHECK(waited == ticks);
}
