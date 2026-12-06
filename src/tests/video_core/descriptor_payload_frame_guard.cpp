// SPDX-FileCopyrightText: Copyright 2026 Orchid Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/dynamic_library.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"

namespace {

struct CpuSchedulerFixture {
    std::shared_ptr<Common::DynamicLibrary> library = Vulkan::OpenLibrary();
    Vulkan::vk::InstanceDispatch dld{};
    Vulkan::vk::Instance instance;
    std::optional<Vulkan::Device> device;
    Vulkan::StateTracker state_tracker;
    std::optional<Vulkan::Scheduler> scheduler;

    CpuSchedulerFixture() {
        if (!library->IsOpen() || !Vulkan::CanCreateInstance(*library)) {
            return;
        }
        instance = Vulkan::CreateInstance(*library, dld, VK_API_VERSION_1_1);
        for (const VkPhysicalDevice handle : instance.EnumeratePhysicalDevices()) {
            const Vulkan::vk::PhysicalDevice physical(handle, dld);
            if (physical.GetProperties().deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
                continue;
            }
            device.emplace(*instance, physical, VK_NULL_HANDLE, dld);
            scheduler.emplace(*device, state_tracker);
            return;
        }
    }

    ~CpuSchedulerFixture() {
        if (scheduler) {
            scheduler->Finish();
        }
    }
};

}

TEST_CASE("MasterSemaphore tracks submitted queue ticks unconditionally",
          "[video_core][descriptor_payload_guard]") {
    CpuSchedulerFixture gpu;
    REQUIRE(gpu.scheduler.has_value());
    const u64 before = gpu.scheduler->GetMasterSemaphore().QueueSubmittedTick();
    gpu.scheduler->Record([](Vulkan::vk::CommandBuffer) {});
    gpu.scheduler->Finish();
    const u64 after = gpu.scheduler->GetMasterSemaphore().QueueSubmittedTick();
    CHECK(after > before);
    CHECK(gpu.scheduler->GetMasterSemaphore().DiagnosticSubmittedTick() == after);
}

TEST_CASE("UpdateDescriptorQueue waits only when reusing a frame whose tick is not submitted",
          "[video_core][descriptor_payload_guard]") {
    CpuSchedulerFixture gpu;
    REQUIRE(gpu.device.has_value());
    REQUIRE(gpu.scheduler.has_value());
    Vulkan::UpdateDescriptorQueue queue(*gpu.device, 64, false);

    for (u64 i = 1; i <= 7; ++i) {
        CHECK_FALSE(queue.AdvanceFrame(i * 10, 0));
    }
    CHECK(queue.AdvanceFrame(80, 9));
    CHECK_FALSE(queue.AdvanceFrame(90, 20));
    CHECK(queue.AdvanceFrame(100, 29));
    CHECK_FALSE(queue.AdvanceFrame(110, 40));

    Vulkan::UpdateDescriptorQueue low_ticks(*gpu.device, 64, false);
    for (u64 tick = 5; tick <= 11; ++tick) {
        CHECK_FALSE(low_ticks.AdvanceFrame(tick, 0));
    }
    CHECK(low_ticks.AdvanceFrame(12, 4));
    CHECK_FALSE(low_ticks.AdvanceFrame(13, 6));

    for (int i = 0; i < 10; ++i) {
        queue.TickFrame(*gpu.scheduler);
    }
}
