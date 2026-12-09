// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <latch>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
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

TEST_CASE("Drivers with their own pipeline disk cache get no Orchid driver pipeline cache file",
          "[video_core][vulkan_pipeline_cache_data][driver_caches_pipelines]") {
    CHECK(Vulkan::DriverCachesPipelines(VK_DRIVER_ID_MESA_RADV));
    CHECK(Vulkan::DriverCachesPipelines(VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    CHECK(Vulkan::DriverCachesPipelines(VK_DRIVER_ID_AMD_PROPRIETARY));
    CHECK_FALSE(Vulkan::DriverCachesPipelines(VK_DRIVER_ID_AMD_OPEN_SOURCE));
    CHECK_FALSE(Vulkan::DriverCachesPipelines(VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS));
    CHECK_FALSE(Vulkan::DriverCachesPipelines(VK_DRIVER_ID_MOLTENVK));
    CHECK_FALSE(Vulkan::DriverCachesPipelines(VK_DRIVER_ID_QUALCOMM_PROPRIETARY));
}

namespace {

using UsedPairs = std::vector<std::pair<u64, u8>>;

UsedPairs ReadUsedPipelinesFile(const std::filesystem::path& path) {
    const std::string bytes = ReadFileBytes(path);
    REQUIRE(bytes.size() >= 8);
    CHECK(bytes.substr(0, 4) == "EUP1");
    u32 count{};
    std::memcpy(&count, bytes.data() + 4, sizeof(count));
    REQUIRE(bytes.size() == 8 + size_t{count} * 9);
    UsedPairs pairs(count);
    for (u32 i = 0; i < count; ++i) {
        std::memcpy(&pairs[i].first, bytes.data() + 8 + i * 9, sizeof(u64));
        pairs[i].second = static_cast<u8>(bytes[8 + i * 9 + 8]);
    }
    std::sort(pairs.begin(), pairs.end());
    return pairs;
}

}

TEST_CASE("The used pipeline list keeps this session's pipelines at age 0 and ages the old ones",
          "[video_core][vulkan_pipeline_cache_data][used_pipelines]") {
    const TempDir temp;
    const auto path = temp.path / "vulkan_used.bin";
    const std::unordered_map<u64, u8> previous{{2, 0}, {5, 0}, {6, 1}, {7, 1}, {9, 5}};
    const std::vector<u64> session{3, 1, 2, 3};

    Vulkan::WriteUsedPipelines(path, session, previous, 2);
    CHECK(ReadUsedPipelinesFile(path) == UsedPairs{{1, 0}, {2, 0}, {3, 0}, {5, 1}});

    Vulkan::WriteUsedPipelines(path, session, previous, 8);
    CHECK(ReadUsedPipelinesFile(path) ==
          UsedPairs{{1, 0}, {2, 0}, {3, 0}, {5, 1}, {6, 2}, {7, 2}, {9, 6}});

    const std::vector<u64> reordered{2, 3, 1};
    Vulkan::WriteUsedPipelines(path, reordered, previous, 2);
    CHECK(ReadUsedPipelinesFile(path) == UsedPairs{{1, 0}, {2, 0}, {3, 0}, {5, 1}});

    Vulkan::WriteUsedPipelines(path, {}, {}, 2);
    CHECK(ReadUsedPipelinesFile(path).empty());
}

TEST_CASE("A used pipeline list queued on the serialization thread is written before shutdown",
          "[video_core][vulkan_pipeline_cache_data][used_pipelines][pipeline_cache_shutdown_flush]") {
    const TempDir temp;
    const auto path = temp.path / "vulkan_used.bin";
    UsedPairs at_finalize;
    {
        Common::ThreadWorker serialization_thread{1, "TestVkUsedPipelines"};
        std::latch release{1};
        serialization_thread.QueueWork([&] { release.wait(); });
        std::vector<u64> session{11, 12};
        serialization_thread.QueueWork([&path, session = std::move(session)] {
            Vulkan::WriteUsedPipelines(path, session, {{13, 0}}, 2);
        });
        CHECK_FALSE(std::filesystem::exists(path));
        release.count_down();
        Vulkan::FlushPipelineSerializationForShutdown(
            serialization_thread, [&] { at_finalize = ReadUsedPipelinesFile(path); });
    }
    CHECK(at_finalize == UsedPairs{{11, 0}, {12, 0}, {13, 1}});
}
