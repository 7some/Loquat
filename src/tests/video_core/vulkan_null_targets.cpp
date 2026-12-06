// SPDX-FileCopyrightText: Copyright 2026 Orchid Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/dynamic_library.h"
#include "video_core/renderer_vulkan/pipeline_helper.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace {

using namespace Vulkan;

struct FakeDispatchCalls {
    int draw_indirect{};
    int draw_indexed_indirect{};
    int draw_indirect_count{};
    int draw_indexed_indirect_count{};
    int dispatch_indirect{};
    int copy_buffer_to_image{};
    int copy_buffer{};
    int copy_image_to_buffer{};
    int copy_query_pool_results{};
    int fill_buffer{};
    int bind_xfb{};
};

FakeDispatchCalls* g_calls{};

void VKAPI_PTR FakeDrawIndirect(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t) {
    ++g_calls->draw_indirect;
}
void VKAPI_PTR FakeDrawIndexedIndirect(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t,
                                       uint32_t) {
    ++g_calls->draw_indexed_indirect;
}
void VKAPI_PTR FakeDrawIndirectCount(VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer,
                                     VkDeviceSize, uint32_t, uint32_t) {
    ++g_calls->draw_indirect_count;
}
void VKAPI_PTR FakeDrawIndexedIndirectCount(VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer,
                                            VkDeviceSize, uint32_t, uint32_t) {
    ++g_calls->draw_indexed_indirect_count;
}
void VKAPI_PTR FakeDispatchIndirect(VkCommandBuffer, VkBuffer, VkDeviceSize) {
    ++g_calls->dispatch_indirect;
}
void VKAPI_PTR FakeCopyBufferToImage(VkCommandBuffer, VkBuffer, VkImage, VkImageLayout, uint32_t,
                                     const VkBufferImageCopy*) {
    ++g_calls->copy_buffer_to_image;
}
void VKAPI_PTR FakeCopyBuffer(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy*) {
    ++g_calls->copy_buffer;
}
void VKAPI_PTR FakeCopyImageToBuffer(VkCommandBuffer, VkImage, VkImageLayout, VkBuffer, uint32_t,
                                     const VkBufferImageCopy*) {
    ++g_calls->copy_image_to_buffer;
}
void VKAPI_PTR FakeCopyQueryPoolResults(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t, VkBuffer,
                                        VkDeviceSize, VkDeviceSize, VkQueryResultFlags) {
    ++g_calls->copy_query_pool_results;
}
void VKAPI_PTR FakeFillBuffer(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t) {
    ++g_calls->fill_buffer;
}
void VKAPI_PTR FakeBindXfb(VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*,
                           const VkDeviceSize*, const VkDeviceSize*) {
    ++g_calls->bind_xfb;
}

vk::DeviceDispatch MakeFakeDispatch() {
    vk::DeviceDispatch dld{};
    dld.vkCmdDrawIndirect = &FakeDrawIndirect;
    dld.vkCmdDrawIndexedIndirect = &FakeDrawIndexedIndirect;
    dld.vkCmdDrawIndirectCount = &FakeDrawIndirectCount;
    dld.vkCmdDrawIndexedIndirectCount = &FakeDrawIndexedIndirectCount;
    dld.vkCmdDispatchIndirect = &FakeDispatchIndirect;
    dld.vkCmdCopyBufferToImage = &FakeCopyBufferToImage;
    dld.vkCmdCopyBuffer = &FakeCopyBuffer;
    dld.vkCmdCopyImageToBuffer = &FakeCopyImageToBuffer;
    dld.vkCmdCopyQueryPoolResults = &FakeCopyQueryPoolResults;
    dld.vkCmdFillBuffer = &FakeFillBuffer;
    dld.vkCmdBindTransformFeedbackBuffersEXT = &FakeBindXfb;
    return dld;
}

template <typename Handle>
Handle NonNullHandle(std::uintptr_t value) {
    return reinterpret_cast<Handle>(value);
}

struct CpuVulkanDevice {
    std::shared_ptr<Common::DynamicLibrary> library = OpenLibrary();
    vk::InstanceDispatch dld{};
    vk::Instance instance;
    std::optional<Device> device;
    StateTracker state_tracker;
    std::optional<Scheduler> scheduler;

    CpuVulkanDevice() {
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

    ~CpuVulkanDevice() {
        if (scheduler) {
            scheduler->Finish();
        }
    }
};

}

TEST_CASE("CommandBuffer skips commands handed VK_NULL_HANDLE buffers and forwards valid ones",
          "[video_core][vulkan_null_targets]") {
    FakeDispatchCalls calls{};
    g_calls = &calls;
    const vk::DeviceDispatch dld = MakeFakeDispatch();
    const vk::CommandBuffer cmdbuf(NonNullHandle<VkCommandBuffer>(0x1000), dld);
    const VkBuffer valid_a = NonNullHandle<VkBuffer>(0x2000);
    const VkBuffer valid_b = NonNullHandle<VkBuffer>(0x3000);
    const VkImage valid_image = NonNullHandle<VkImage>(0x4000);
    const VkQueryPool valid_pool = NonNullHandle<VkQueryPool>(0x5000);
    const VkBufferCopy buffer_copy{};
    const VkBufferImageCopy image_copy{};
    const std::array<VkDeviceSize, 2> offsets{0, 0};
    const std::array<VkDeviceSize, 2> sizes{64, 64};

    cmdbuf.DrawIndirect(VK_NULL_HANDLE, 0, 1, 16);
    CHECK(calls.draw_indirect == 0);
    cmdbuf.DrawIndirect(valid_a, 0, 1, 16);
    CHECK(calls.draw_indirect == 1);

    cmdbuf.DrawIndexedIndirect(VK_NULL_HANDLE, 0, 1, 20);
    CHECK(calls.draw_indexed_indirect == 0);
    cmdbuf.DrawIndexedIndirect(valid_a, 0, 1, 20);
    CHECK(calls.draw_indexed_indirect == 1);

    cmdbuf.DrawIndirectCount(VK_NULL_HANDLE, 0, valid_b, 0, 1, 16);
    cmdbuf.DrawIndirectCount(valid_a, 0, VK_NULL_HANDLE, 0, 1, 16);
    CHECK(calls.draw_indirect_count == 0);
    cmdbuf.DrawIndirectCount(valid_a, 0, valid_b, 0, 1, 16);
    CHECK(calls.draw_indirect_count == 1);

    cmdbuf.DrawIndexedIndirectCount(VK_NULL_HANDLE, 0, valid_b, 0, 1, 20);
    cmdbuf.DrawIndexedIndirectCount(valid_a, 0, VK_NULL_HANDLE, 0, 1, 20);
    CHECK(calls.draw_indexed_indirect_count == 0);
    cmdbuf.DrawIndexedIndirectCount(valid_a, 0, valid_b, 0, 1, 20);
    CHECK(calls.draw_indexed_indirect_count == 1);

    cmdbuf.DispatchIndirect(VK_NULL_HANDLE, 0);
    CHECK(calls.dispatch_indirect == 0);
    cmdbuf.DispatchIndirect(valid_a, 0);
    CHECK(calls.dispatch_indirect == 1);

    cmdbuf.CopyBufferToImage(VK_NULL_HANDLE, valid_image, VK_IMAGE_LAYOUT_GENERAL, image_copy);
    CHECK(calls.copy_buffer_to_image == 0);
    cmdbuf.CopyBufferToImage(valid_a, valid_image, VK_IMAGE_LAYOUT_GENERAL, image_copy);
    CHECK(calls.copy_buffer_to_image == 1);

    cmdbuf.CopyBuffer(VK_NULL_HANDLE, valid_b, buffer_copy);
    cmdbuf.CopyBuffer(valid_a, VK_NULL_HANDLE, buffer_copy);
    CHECK(calls.copy_buffer == 0);
    cmdbuf.CopyBuffer(valid_a, valid_b, buffer_copy);
    CHECK(calls.copy_buffer == 1);

    cmdbuf.CopyImageToBuffer(valid_image, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE, image_copy);
    CHECK(calls.copy_image_to_buffer == 0);
    cmdbuf.CopyImageToBuffer(valid_image, VK_IMAGE_LAYOUT_GENERAL, valid_a, image_copy);
    CHECK(calls.copy_image_to_buffer == 1);

    cmdbuf.CopyQueryPoolResults(valid_pool, 0, 1, VK_NULL_HANDLE, 0, 8, 0);
    CHECK(calls.copy_query_pool_results == 0);
    cmdbuf.CopyQueryPoolResults(valid_pool, 0, 1, valid_a, 0, 8, 0);
    CHECK(calls.copy_query_pool_results == 1);

    cmdbuf.FillBuffer(VK_NULL_HANDLE, 0, 16, 0);
    CHECK(calls.fill_buffer == 0);
    cmdbuf.FillBuffer(valid_a, 0, 16, 0);
    CHECK(calls.fill_buffer == 1);

    const std::array<VkBuffer, 2> xfb_with_null{valid_a, VK_NULL_HANDLE};
    const std::array<VkBuffer, 2> xfb_valid{valid_a, valid_b};
    cmdbuf.BindTransformFeedbackBuffersEXT(0, 2, xfb_with_null.data(), offsets.data(),
                                           sizes.data());
    CHECK(calls.bind_xfb == 0);
    cmdbuf.BindTransformFeedbackBuffersEXT(0, 2, xfb_valid.data(), offsets.data(), sizes.data());
    CHECK(calls.bind_xfb == 1);
}

TEST_CASE("UpdateDescriptorQueue normalizes null VkDescriptorBufferInfo to offset 0 and whole size",
          "[video_core][vulkan_null_targets]") {
    CpuVulkanDevice gpu;
    REQUIRE(gpu.device.has_value());
    REQUIRE(gpu.scheduler.has_value());
    UpdateDescriptorQueue queue(*gpu.device, 1024, false);
    queue.Acquire(*gpu.scheduler, 4, false);
    const VkBuffer valid = NonNullHandle<VkBuffer>(0x2000);
    queue.AddBuffer(VK_NULL_HANDLE, 0x100, 0x400);
    queue.AddBuffer(valid, 0x200, 0x800);
    const DescriptorUpdateEntry* entries = queue.UpdateData();
    REQUIRE(entries != nullptr);
    CHECK(entries[0].buffer.buffer == VK_NULL_HANDLE);
    CHECK(entries[0].buffer.offset == 0);
    CHECK(entries[0].buffer.range == VK_WHOLE_SIZE);
    CHECK(entries[1].buffer.buffer == valid);
    CHECK(entries[1].buffer.offset == 0x200);
    CHECK(entries[1].buffer.range == 0x800);
}

TEST_CASE("SanitizeDescriptorBufferAddress rewrites page-0 buffer descriptors to null form",
          "[video_core][vulkan_null_targets]") {
    for (const VkDescriptorType type :
         {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER}) {
        VkDescriptorAddressInfoEXT zero_with_range{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
            .pNext = nullptr,
            .address = 0,
            .range = 0x100,
            .format = VK_FORMAT_UNDEFINED,
        };
        SanitizeDescriptorBufferAddress(type, zero_with_range);
        CHECK(zero_with_range.address == 0);
        CHECK(zero_with_range.range == VK_WHOLE_SIZE);

        VkDescriptorAddressInfoEXT page_zero_offset{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
            .pNext = nullptr,
            .address = 0xfff,
            .range = VK_WHOLE_SIZE,
            .format = VK_FORMAT_UNDEFINED,
        };
        SanitizeDescriptorBufferAddress(type, page_zero_offset);
        CHECK(page_zero_offset.address == 0);
        CHECK(page_zero_offset.range == VK_WHOLE_SIZE);

        VkDescriptorAddressInfoEXT valid_addr{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
            .pNext = nullptr,
            .address = 0x1000,
            .range = 0x200,
            .format = VK_FORMAT_UNDEFINED,
        };
        SanitizeDescriptorBufferAddress(type, valid_addr);
        CHECK(valid_addr.address == 0x1000);
        CHECK(valid_addr.range == 0x200);
    }

    VkDescriptorAddressInfoEXT image_desc{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
        .pNext = nullptr,
        .address = 0x80,
        .range = 0x40,
        .format = VK_FORMAT_UNDEFINED,
    };
    SanitizeDescriptorBufferAddress(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, image_desc);
    CHECK(image_desc.address == 0x80);
    CHECK(image_desc.range == 0x40);
}

TEST_CASE("AccelerateDMA skips null buffer handles and accepts valid ones",
          "[video_core][vulkan_null_targets]") {
    const VkBuffer valid = NonNullHandle<VkBuffer>(0x2000);
    CHECK(AccelerateDMA::ShouldSkipNullDmaBuffer(VK_NULL_HANDLE, true, 0x10000, 4096));
    CHECK(AccelerateDMA::ShouldSkipNullDmaBuffer(VK_NULL_HANDLE, false, 0x20000, 4096));
    CHECK_FALSE(AccelerateDMA::ShouldSkipNullDmaBuffer(valid, true, 0x10000, 4096));
    CHECK_FALSE(AccelerateDMA::ShouldSkipNullDmaBuffer(valid, false, 0x20000, 4096));
}
