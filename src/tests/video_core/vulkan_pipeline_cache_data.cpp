// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <latch>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/thread_worker.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"

namespace {

struct TempDir {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("orchid-vk-pcache-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    TempDir() {
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

struct FakeCache {
    std::vector<char> data;
    int grow = 0;
    int reads = 0;

    VkResult Read(size_t* size, void* out) {
        ++reads;
        if (out == nullptr) {
            *size = data.size();
            if (grow > 0) {
                --grow;
                data.push_back(static_cast<char>(data.size()));
            }
            return VK_SUCCESS;
        }
        if (*size < data.size()) {
            *size = 0;
            return VK_INCOMPLETE;
        }
        std::memcpy(out, data.data(), data.size());
        *size = data.size();
        return VK_SUCCESS;
    }
};

auto Reader(FakeCache& cache) {
    return [&cache](size_t* size, void* out) { return cache.Read(size, out); };
}

std::string ReadFileBytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}

TEST_CASE("A driver pipeline cache that grows between its size and its read is asked again",
          "[video_core][vulkan_pipeline_cache_data]") {
    FakeCache cache{.data{1, 2, 3}, .grow = 1};
    const auto data = Vulkan::ReadPipelineCacheData(Reader(cache));
    REQUIRE(data.has_value());
    CHECK(*data == std::vector<char>{1, 2, 3, 3});
    CHECK(cache.reads == 4);
}

TEST_CASE("A driver pipeline cache that never holds still is not read",
          "[video_core][vulkan_pipeline_cache_data]") {
    FakeCache cache{.data{1, 2, 3}, .grow = 100};
    CHECK_FALSE(Vulkan::ReadPipelineCacheData(Reader(cache), 3).has_value());
    CHECK(cache.reads == 6);
}

TEST_CASE("A driver pipeline cache that holds still is read once",
          "[video_core][vulkan_pipeline_cache_data]") {
    FakeCache cache{.data{1, 2, 3}};
    CHECK(Vulkan::ReadPipelineCacheData(Reader(cache)) == std::vector<char>{1, 2, 3});
    CHECK(cache.reads == 2);
    FakeCache empty;
    CHECK(Vulkan::ReadPipelineCacheData(Reader(empty)) == std::vector<char>{});
    CHECK(empty.reads == 1);
}

TEST_CASE("A driver pipeline cache whose read fails is not read",
          "[video_core][vulkan_pipeline_cache_data]") {
    int reads = 0;
    const auto failing = [&](size_t* size, void* out) {
        ++reads;
        *size = 4;
        return out == nullptr ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
    };
    CHECK_FALSE(Vulkan::ReadPipelineCacheData(failing).has_value());
    CHECK(reads == 2);
    const auto failing_size = [](size_t*, void*) { return VK_ERROR_OUT_OF_HOST_MEMORY; };
    CHECK_FALSE(Vulkan::ReadPipelineCacheData(failing_size).has_value());
}

TEST_CASE("A driver pipeline cache that shrinks between size query and read trims to written size",
          "[video_core][vulkan_pipeline_cache_data]") {
    const auto shrinking = [](size_t* size, void* out) {
        if (out == nullptr) {
            *size = 6;
            return VK_SUCCESS;
        }
        const char payload[2] = {7, 8};
        std::memcpy(out, payload, sizeof(payload));
        *size = sizeof(payload);
        return VK_SUCCESS;
    };
    const auto data = Vulkan::ReadPipelineCacheData(shrinking);
    REQUIRE(data.has_value());
    CHECK(*data == std::vector<char>{7, 8});
}

TEST_CASE("SerializeVulkanPipelineCacheData keeps existing file intact on incomplete read",
          "[video_core][vulkan_pipeline_cache_data]") {
    const TempDir temp;
    const auto cache_path = temp.path / "vulkan_pipelines.bin";
    {
        std::ofstream seed(cache_path, std::ios::binary);
        seed << "ORIGINAL_CACHE_BYTES";
    }

    FakeCache unstable{.data{1, 2, 3}, .grow = 100};
    CHECK_FALSE(Vulkan::SerializeVulkanPipelineCacheData(cache_path, Reader(unstable), 7, 3));
    CHECK(ReadFileBytes(cache_path) == "ORIGINAL_CACHE_BYTES");
    CHECK_FALSE(std::filesystem::exists(cache_path.string() + ".tmp"));

    FakeCache stable{.data{'A', 'B', 'C'}, .grow = 1};
    REQUIRE(Vulkan::SerializeVulkanPipelineCacheData(cache_path, Reader(stable), 7, 4));
    const auto written = ReadFileBytes(cache_path);
    REQUIRE(written.size() == 8 + sizeof(u32) + 4);
    CHECK(written.substr(written.size() - 4) == std::string({'A', 'B', 'C', 3}));
    CHECK_FALSE(std::filesystem::exists(cache_path.string() + ".tmp"));
}

TEST_CASE("PipelineCache shutdown drains queued serialization tasks before finalizing",
          "[video_core][vulkan_pipeline_cache_data][pipeline_cache_shutdown_flush]") {
    std::atomic<int> serialized{0};
    int serialized_at_finalize = -1;
    std::latch first_started{1};
    std::latch release_first{1};
    std::jthread releaser;
    {
        Common::ThreadWorker serialization_thread{1, "TestVkPipelineSerialization"};
        serialization_thread.QueueWork([&] {
            first_started.count_down();
            release_first.wait();
            serialized.fetch_add(1, std::memory_order_relaxed);
        });
        serialization_thread.QueueWork([&] {
            serialized.fetch_add(1, std::memory_order_relaxed);
        });
        first_started.wait();
        releaser = std::jthread([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds{25});
            release_first.count_down();
        });
        Vulkan::FlushPipelineSerializationForShutdown(serialization_thread, [&] {
            serialized_at_finalize = serialized.load(std::memory_order_relaxed);
        });
    }
    CHECK(serialized.load() == 2);
    CHECK(serialized_at_finalize == 2);

    Common::ThreadWorker empty_worker{1, "TestVkPipelineSerializationEmpty"};
    Vulkan::FlushPipelineSerializationForShutdown(empty_worker, {});
}
