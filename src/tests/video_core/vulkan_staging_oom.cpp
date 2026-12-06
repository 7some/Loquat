// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdlib>
#include <memory>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/dynamic_library.h"
#include "common/literals.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/vulkan_common/vma.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace {

#ifdef _WIN32
int setenv(const char* name, const char* value, int) {
    return _putenv_s(name, value);
}

int unsetenv(const char* name) {
    return _putenv_s(name, "");
}
#endif

using namespace Vulkan;
using namespace Common::Literals;

constexpr size_t HELD = 40_MiB;
constexpr size_t NEXT = 48_MiB;
constexpr size_t STREAM = 128_MiB;
constexpr size_t REGION = STREAM / StagingBufferPool::NUM_SYNCS;

struct SmallLavapipe {
    std::shared_ptr<Common::DynamicLibrary> library = OpenLibrary();
    vk::InstanceDispatch dld{};
    vk::Instance instance;
    std::optional<Device> device;
    std::optional<MemoryAllocator> allocator;
    StateTracker state_tracker;
    std::optional<Scheduler> scheduler;
    std::optional<StagingBufferPool> pool;

    SmallLavapipe() {
        if (!library->IsOpen() || !CanCreateInstance(*library)) {
            return;
        }
        instance = CreateInstance(*library, dld, VK_API_VERSION_1_1);
        for (const VkPhysicalDevice handle : instance.EnumeratePhysicalDevices()) {
            const vk::PhysicalDevice physical(handle, dld);
            if (physical.GetProperties().deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
                continue;
            }
            setenv("EDEN_NX2_VRAM_LIMIT_MIB", "192", 1);
            device.emplace(*instance, physical, VK_NULL_HANDLE, dld);
            unsetenv("EDEN_NX2_VRAM_LIMIT_MIB");
            allocator.emplace(*device);
            scheduler.emplace(*device, state_tracker);
            pool.emplace(*device, *allocator, *scheduler);
            return;
        }
    }

    ~SmallLavapipe() {
        if (scheduler) {
            scheduler->Finish();
        }
    }

    VkDeviceSize AllocatedBytes() const {
        std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
        vmaGetHeapBudgets(device->GetAllocator(), budgets.data());
        VkDeviceSize bytes = 0;
        for (const VmaBudget& budget : budgets) {
            bytes += budget.statistics.allocationBytes;
        }
        return bytes;
    }
};

}

TEST_CASE("Staging OOM: idle staging buffers are freed for a request that does not fit",
          "[video_core][vulkan][staging_oom]") {
    SmallLavapipe lavapipe;
    if (!lavapipe.pool) {
        SKIP("lavapipe is not available");
    }
    StagingBufferPool& pool = *lavapipe.pool;
    const VkDeviceSize empty = lavapipe.AllocatedBytes();
    const StagingBufferRef held = pool.Request(HELD, MemoryUsage::Upload);
    REQUIRE(held.buffer != pool.StreamBuf());
    lavapipe.scheduler->Finish();

    const StagingBufferRef next = pool.Request(NEXT, MemoryUsage::Upload);
    CHECK(next.buffer != pool.StreamBuf());
    CHECK(next.mapped_span.size() == NEXT);
    CHECK(lavapipe.AllocatedBytes() - empty < HELD + NEXT);
}

TEST_CASE("Staging OOM: a buffer handed out this tick survives and the upload uses the stream",
          "[video_core][vulkan][staging_oom]") {
    SmallLavapipe lavapipe;
    if (!lavapipe.pool) {
        SKIP("lavapipe is not available");
    }
    StagingBufferPool& pool = *lavapipe.pool;
    const StagingBufferRef held = pool.Request(HELD, MemoryUsage::Upload);
    REQUIRE(held.buffer != pool.StreamBuf());
    const VkDeviceSize before = lavapipe.AllocatedBytes();

    const StagingBufferRef next = pool.Request(NEXT, MemoryUsage::Upload);
    CHECK(next.buffer == pool.StreamBuf());
    CHECK(next.mapped_span.size() == NEXT);
    CHECK(lavapipe.AllocatedBytes() == before);

    lavapipe.scheduler->Finish();
    const StagingBufferRef again = pool.Request(HELD, MemoryUsage::Upload);
    CHECK(again.buffer == held.buffer);
}

TEST_CASE("Staging OOM: a download that cannot fit still throws",
          "[video_core][vulkan][staging_oom]") {
    SmallLavapipe lavapipe;
    if (!lavapipe.pool) {
        SKIP("lavapipe is not available");
    }
    StagingBufferPool& pool = *lavapipe.pool;
    const StagingBufferRef held = pool.Request(HELD, MemoryUsage::Upload);
    REQUIRE(held.buffer != pool.StreamBuf());
    CHECK_THROWS_AS(pool.Request(NEXT, MemoryUsage::Download), vk::Exception);
}

TEST_CASE("Staging OOM: a stream region handed out before the recovery stays busy after it",
          "[video_core][vulkan][staging_oom]") {
    SmallLavapipe lavapipe;
    if (!lavapipe.pool) {
        SKIP("lavapipe is not available");
    }
    StagingBufferPool& pool = *lavapipe.pool;
    const StagingBufferRef first = pool.Request(REGION, MemoryUsage::Upload);
    REQUIRE(first.buffer == pool.StreamBuf());
    REQUIRE(first.offset == 0);
    REQUIRE(pool.Request(4_KiB, MemoryUsage::Upload).buffer == pool.StreamBuf());
    REQUIRE(pool.Request(HELD, MemoryUsage::Upload).buffer != pool.StreamBuf());
    const StagingBufferRef recovered = pool.Request(NEXT, MemoryUsage::Upload);
    REQUIRE(recovered.buffer == pool.StreamBuf());

    StagingBufferRef last = recovered;
    while (last.offset + last.mapped_span.size() + REGION < STREAM) {
        last = pool.Request(REGION, MemoryUsage::Upload);
        REQUIRE(last.buffer == pool.StreamBuf());
    }
    const size_t tail = STREAM - 4_KiB - (last.offset + last.mapped_span.size());
    CHECK(pool.Request(tail, MemoryUsage::Upload).buffer == pool.StreamBuf());
    const StagingBufferRef wrapped = pool.Request(4_KiB, MemoryUsage::Upload);
    CHECK(wrapped.buffer != pool.StreamBuf());
}

TEST_CASE("Staging OOM: the stream fallback does not overwrite regions handed out this tick",
          "[video_core][vulkan][staging_oom]") {
    SmallLavapipe lavapipe;
    if (!lavapipe.pool) {
        SKIP("lavapipe is not available");
    }
    StagingBufferPool& pool = *lavapipe.pool;
    for (size_t offset = 0; offset + REGION < STREAM; offset += REGION) {
        REQUIRE(pool.Request(REGION, MemoryUsage::Upload).buffer == pool.StreamBuf());
    }
    REQUIRE(pool.Request(REGION, MemoryUsage::Upload).buffer != pool.StreamBuf());
    REQUIRE(pool.Request(HELD, MemoryUsage::Upload).buffer != pool.StreamBuf());
    CHECK_THROWS_AS(pool.Request(NEXT, MemoryUsage::Upload), vk::Exception);
}

TEST_CASE("Staging OOM: the stream fallback checks region 0 after a wrap found it busy",
          "[video_core][vulkan][staging_oom]") {
    SmallLavapipe lavapipe;
    if (!lavapipe.pool) {
        SKIP("lavapipe is not available");
    }
    StagingBufferPool& pool = *lavapipe.pool;
    for (size_t offset = 0; offset + REGION < STREAM; offset += REGION) {
        REQUIRE(pool.Request(REGION, MemoryUsage::Upload).buffer == pool.StreamBuf());
    }
    REQUIRE(pool.Request(REGION, MemoryUsage::Upload).buffer != pool.StreamBuf());
    size_t held = 0;
    for (; held < 64; ++held) {
        try {
            pool.Request(REGION / 2, MemoryUsage::Upload, true);
        } catch (const vk::Exception&) {
            break;
        }
    }
    REQUIRE(held < 64);
    CHECK_THROWS_AS(pool.Request(REGION / 2, MemoryUsage::Upload), vk::Exception);
}

TEST_CASE("Staging OOM: the stream fallback checks the busy regions ahead of the iterator",
          "[video_core][vulkan][staging_oom]") {
    SmallLavapipe lavapipe;
    if (!lavapipe.pool) {
        SKIP("lavapipe is not available");
    }
    StagingBufferPool& pool = *lavapipe.pool;
    REQUIRE(pool.Request(REGION, MemoryUsage::Upload).offset == 0);
    StagingBufferRef last = pool.Request(REGION, MemoryUsage::Upload);
    REQUIRE(last.buffer == pool.StreamBuf());
    lavapipe.scheduler->Finish();
    while (last.offset + last.mapped_span.size() + REGION < STREAM) {
        last = pool.Request(REGION, MemoryUsage::Upload);
        REQUIRE(last.buffer == pool.StreamBuf());
    }
    const size_t tail = STREAM - 4_KiB - (last.offset + last.mapped_span.size());
    REQUIRE(pool.Request(tail, MemoryUsage::Upload).buffer == pool.StreamBuf());
    const StagingBufferRef wrapped = pool.Request(4_KiB, MemoryUsage::Upload);
    REQUIRE(wrapped.buffer == pool.StreamBuf());
    REQUIRE(wrapped.offset == 0);
    REQUIRE(pool.Request(HELD, MemoryUsage::Upload).buffer != pool.StreamBuf());
    CHECK_THROWS_AS(pool.Request(5 * REGION, MemoryUsage::Upload), vk::Exception);
}

TEST_CASE("Staging pool drains idle DeviceLocal buffers on TickFrame without waiting 60 frames",
          "[video_core][vulkan][staging_oom][device_local_drain]") {
    SmallLavapipe lavapipe;
    if (!lavapipe.pool) {
        SKIP("lavapipe is not available");
    }
    StagingBufferPool& pool = *lavapipe.pool;
    const VkDeviceSize empty = lavapipe.AllocatedBytes();

    const StagingBufferRef small_dev = pool.Request(2_MiB, MemoryUsage::DeviceLocal);
    const StagingBufferRef large_dev = pool.Request(16_MiB, MemoryUsage::DeviceLocal);
    REQUIRE(small_dev.buffer != VK_NULL_HANDLE);
    REQUIRE(large_dev.buffer != VK_NULL_HANDLE);
    REQUIRE(lavapipe.AllocatedBytes() >= empty + 18_MiB);

    pool.TickFrame();
    CHECK(lavapipe.AllocatedBytes() >= empty + 18_MiB);

    lavapipe.scheduler->Finish();
    pool.TickFrame();
    CHECK(lavapipe.AllocatedBytes() == empty);

    StagingBufferRef deferred_dev = pool.Request(2_MiB, MemoryUsage::DeviceLocal, true);
    lavapipe.scheduler->Finish();
    pool.TickFrame();
    CHECK(lavapipe.AllocatedBytes() > empty);
    pool.FreeCompletedDeferred(deferred_dev);
    pool.TickFrame();
    CHECK(lavapipe.AllocatedBytes() == empty);

    const StagingBufferRef upload_buf = pool.Request(16_MiB, MemoryUsage::Upload);
    REQUIRE(upload_buf.buffer != pool.StreamBuf());
    lavapipe.scheduler->Finish();
    const VkDeviceSize with_upload = lavapipe.AllocatedBytes();
    REQUIRE(with_upload > empty);
    pool.TickFrame();
    CHECK(lavapipe.AllocatedBytes() == with_upload);
}
