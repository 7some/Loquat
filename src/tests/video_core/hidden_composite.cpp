// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <memory>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/dynamic_library.h"
#include "video_core/renderer_vulkan/vk_hidden_composite.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace {

using namespace std::chrono_literals;
using namespace Vulkan;

struct HiddenCompositeVulkanContext {
    std::shared_ptr<Common::DynamicLibrary> library = OpenLibrary();
    vk::InstanceDispatch dld{};
    vk::Instance instance;
    std::optional<Device> device;
    StateTracker state_tracker;
    std::optional<Scheduler> scheduler;

    HiddenCompositeVulkanContext() {
        if (!library->IsOpen() || !CanCreateInstance(*library)) {
            return;
        }
        instance = CreateInstance(*library, dld, VK_API_VERSION_1_1);
        for (const VkPhysicalDevice handle : instance.EnumeratePhysicalDevices()) {
            const vk::PhysicalDevice physical(handle, dld);
            if (physical.GetProperties().deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
                continue;
            }
            device.emplace(*instance, physical, VK_NULL_HANDLE, dld);
            scheduler.emplace(*device, state_tracker);
            return;
        }
    }

    ~HiddenCompositeVulkanContext() {
        if (scheduler) {
            scheduler->Finish();
        }
    }

    bool Ready() const {
        return device.has_value();
    }
};

}

TEST_CASE("HiddenCompositeTracker reports start, periodic deltas, and resume total once",
          "[video_core][present_lifetime][hidden_composite]") {
    HiddenCompositeTracker tracker;
    const auto t0 = HiddenCompositeTracker::Clock::now();

    REQUIRE_FALSE(tracker.NoteShown().has_value());

    const auto first = tracker.NoteHidden(t0);
    REQUIRE(first.kind == HiddenCompositeTracker::LogKind::Started);
    REQUIRE(first.delta == 1);

    const auto second = tracker.NoteHidden(t0 + 9s);
    REQUIRE(second.kind == HiddenCompositeTracker::LogKind::None);
    REQUIRE(second.delta == 0);

    const auto third = tracker.NoteHidden(t0 + 10s);
    REQUIRE(third.kind == HiddenCompositeTracker::LogKind::StillHidden);
    REQUIRE(third.delta == 2);

    const auto fourth = tracker.NoteHidden(t0 + 15s);
    REQUIRE(fourth.kind == HiddenCompositeTracker::LogKind::None);

    const auto fifth = tracker.NoteHidden(t0 + 20s);
    REQUIRE(fifth.kind == HiddenCompositeTracker::LogKind::StillHidden);
    REQUIRE(fifth.delta == 2);

    const auto shown = tracker.NoteShown();
    REQUIRE(shown.has_value());
    REQUIRE(*shown == 5);
    REQUIRE_FALSE(tracker.NoteShown().has_value());

    const auto restarted = tracker.NoteHidden(t0 + 25s);
    REQUIRE(restarted.kind == HiddenCompositeTracker::LogKind::Started);
    REQUIRE(restarted.delta == 1);
    const auto shown_again = tracker.NoteShown();
    REQUIRE(shown_again.has_value());
    REQUIRE(*shown_again == 1);
}

TEST_CASE("Hidden composite flushes and ticks descriptor payload slices without overflow",
          "[video_core][present_lifetime][hidden_composite]") {
    HiddenCompositeVulkanContext ctx;
    if (!ctx.Ready()) {
        SKIP("No CPU Vulkan (Lavapipe) physical device available");
    }

    constexpr size_t frame_payload = 0x800;
    constexpr size_t entries_per_frame = 0x400;
    UpdateDescriptorQueue queue(*ctx.device, frame_payload);

    const u64 initial_tick = ctx.scheduler->CurrentTick();
    const DescriptorUpdateEntry* frame0_base = nullptr;
    const DescriptorUpdateEntry* frame8_base = nullptr;

    for (u32 frame = 0; frame < 9; ++frame) {
        queue.Acquire(*ctx.scheduler, entries_per_frame);
        if (frame == 0) {
            frame0_base = queue.UpdateData();
        } else if (frame == 8) {
            frame8_base = queue.UpdateData();
        }
        for (size_t i = 0; i < entries_per_frame; ++i) {
            queue.AddBuffer(VK_NULL_HANDLE, 0, 0);
        }
        FinishHiddenComposite(*ctx.scheduler, [&] { queue.TickFrame(*ctx.scheduler); });
    }

    REQUIRE(ctx.scheduler->CurrentTick() == initial_tick + 9);
    REQUIRE(frame0_base != nullptr);
    REQUIRE(frame8_base == frame0_base);
}

TEST_CASE("Hidden composite waits for the flushed GPU tick before ticking delayed rings",
          "[video_core][present_lifetime][hidden_composite]") {
    HiddenCompositeVulkanContext ctx;
    if (!ctx.Ready()) {
        SKIP("No CPU Vulkan (Lavapipe) physical device available");
    }

    u64 flushed_tick = 0;
    bool gpu_completed_before_tick = false;
    FinishHiddenComposite(*ctx.scheduler, [&] {
        flushed_tick = ctx.scheduler->CurrentTick() - 1;
        gpu_completed_before_tick = ctx.scheduler->IsFree(flushed_tick);
    });

    REQUIRE(flushed_tick >= 1);
    REQUIRE(gpu_completed_before_tick);
}
