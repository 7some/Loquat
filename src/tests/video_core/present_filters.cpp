// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/dynamic_library.h"
#include "common/math_util.h"
#include "common/settings.h"
#include "video_core/fsr.h"
#include "video_core/host_shaders/vulkan_fidelityfx_fsr_rcas_fp16_frag_spv.h"
#include "video_core/host_shaders/vulkan_fidelityfx_fsr_rcas_fp32_frag_spv.h"
#include "video_core/host_shaders/vulkan_fidelityfx_fsr_vert_spv.h"
#include "video_core/renderer_vulkan/present/fsr.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace {

using namespace Vulkan;

struct PresentFilterContext {
    std::shared_ptr<Common::DynamicLibrary> library = OpenLibrary();
    vk::InstanceDispatch dld{};
    vk::Instance instance;
    std::optional<Device> device;
    std::optional<MemoryAllocator> allocator;
    StateTracker state_tracker;
    std::optional<Scheduler> scheduler;

    PresentFilterContext() {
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
            allocator.emplace(*device);
            scheduler.emplace(*device, state_tracker);
            return;
        }
    }

    ~PresentFilterContext() {
        if (scheduler) {
            scheduler->Finish();
        }
    }

    bool Ready() const {
        return device.has_value();
    }
};

std::vector<std::array<f32, 4>> ReadRgba32f(MemoryAllocator& allocator, Scheduler& scheduler,
                                            VkImage image, VkExtent2D extent) {
    const size_t pixel_count = static_cast<size_t>(extent.width) * extent.height;
    const VkDeviceSize byte_size = pixel_count * sizeof(std::array<f32, 4>);
    vk::Buffer readback = CreateWrappedBuffer(allocator, byte_size, MemoryUsage::Download);
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([&](vk::CommandBuffer cmdbuf) {
        DownloadColorImage(cmdbuf, image, *readback, {extent.width, extent.height, 1});
    });
    scheduler.Finish();
    readback.Invalidate();
    std::vector<std::array<f32, 4>> pixels(pixel_count);
    std::memcpy(pixels.data(), readback.Mapped().data(), byte_size);
    return pixels;
}

vk::Image CreateRgba32fImage(MemoryAllocator& allocator, VkExtent2D extent) {
    return CreateWrappedImage(allocator, extent, VK_FORMAT_R32G32B32A32_SFLOAT);
}

vk::Image CreateTransferSrcRgba32fImage(MemoryAllocator& allocator, VkExtent2D extent) {
    return allocator.CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R32G32B32A32_SFLOAT,
        .extent = {.width = extent.width, .height = extent.height, .depth = 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
}

void RunRcasPass(const Device& device, MemoryAllocator& allocator, Scheduler& scheduler,
                 std::span<const u32> rcas_spv, VkExtent2D extent,
                 const std::vector<std::array<f32, 4>>& input_pixels,
                 std::vector<std::array<f32, 4>>& out_pixels) {
    vk::Image input_image = CreateRgba32fImage(allocator, extent);
    vk::Image output_image = CreateTransferSrcRgba32fImage(allocator, extent);
    vk::ImageView input_view =
        CreateWrappedImageView(device, input_image, VK_FORMAT_R32G32B32A32_SFLOAT);
    vk::ImageView output_view =
        CreateWrappedImageView(device, output_image, VK_FORMAT_R32G32B32A32_SFLOAT);

    const std::span<const u8> input_bytes(reinterpret_cast<const u8*>(input_pixels.data()),
                                          input_pixels.size() * sizeof(std::array<f32, 4>));
    UploadImage(device, allocator, scheduler, input_image, extent, VK_FORMAT_R32G32B32A32_SFLOAT,
                input_bytes);

    vk::RenderPass renderpass = CreateWrappedRenderPass(device, VK_FORMAT_R32G32B32A32_SFLOAT);
    vk::Framebuffer framebuffer = CreateWrappedFramebuffer(device, renderpass, output_view, extent);
    vk::Sampler sampler = CreateBilinearSampler(device);
    vk::ShaderModule vert = BuildShader(device, VULKAN_FIDELITYFX_FSR_VERT_SPV);
    vk::ShaderModule frag = BuildShader(device, rcas_spv);
    vk::DescriptorPool pool = CreateWrappedDescriptorPool(device, 1, 1);
    vk::DescriptorSetLayout set_layout =
        CreateWrappedDescriptorSetLayout(device, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER});
    std::array<VkDescriptorSetLayout, 1> layouts{*set_layout};
    vk::DescriptorSets sets = CreateWrappedDescriptorSets(pool, layouts);

    std::vector<VkDescriptorImageInfo> infos;
    infos.reserve(1);
    std::vector<VkWriteDescriptorSet> writes{
        CreateWriteDescriptorSet(infos, *sampler, *input_view, sets[0], 0),
    };
    device.GetLogical().UpdateDescriptorSets(writes, {});

    std::array<u32, 16> rcas_con{};
    FSR::FsrRcasCon(rcas_con.data(), 0.0f);
    const VkPushConstantRange range{
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        .offset = 0,
        .size = sizeof(rcas_con),
    };
    vk::PipelineLayout pipeline_layout =
        device.GetLogical().CreatePipelineLayout(VkPipelineLayoutCreateInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .setLayoutCount = 1,
            .pSetLayouts = set_layout.address(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        });
    vk::Pipeline pipeline =
        CreateWrappedPipeline(device, renderpass, pipeline_layout, std::tie(vert, frag));

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([&](vk::CommandBuffer cmdbuf) {
        ClearColorImage(cmdbuf, *output_image);
        TransitionImageLayout(cmdbuf, *input_image, VK_IMAGE_LAYOUT_GENERAL);
        TransitionImageLayout(cmdbuf, *output_image, VK_IMAGE_LAYOUT_GENERAL);
        BeginRenderPass(cmdbuf, *renderpass, *framebuffer, extent);
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *pipeline);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *pipeline_layout, 0, sets[0],
                                  {});
        cmdbuf.PushConstants(*pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, rcas_con);
        cmdbuf.Draw(3, 1, 0, 0);
        cmdbuf.EndRenderPass();
        TransitionImageLayout(cmdbuf, *output_image, VK_IMAGE_LAYOUT_GENERAL);
    });
    scheduler.Finish();

    out_pixels = ReadRgba32f(allocator, scheduler, *output_image, extent);
}

}

TEST_CASE("Vulkan FSR RCAS clamps sharpening taps at all four image edges",
          "[video_core][present_filters][fsr]") {
    PresentFilterContext ctx;
    if (!ctx.Ready()) {
        SKIP("No CPU Vulkan (Lavapipe) physical device available");
    }

    constexpr VkExtent2D extent{16, 16};
    std::vector<std::array<f32, 4>> input(
        static_cast<size_t>(extent.width) * extent.height, {0.5f, 0.5f, 0.5f, 1.0f});
    auto set_px = [&](u32 x, u32 y, f32 v) { input[y * extent.width + x] = {v, v, v, 1.0f}; };
    set_px(1, 8, 0.9f);
    set_px(extent.width - 2, 8, 0.9f);
    set_px(8, 1, 0.9f);
    set_px(8, extent.height - 2, 0.9f);
    set_px(9, 8, 0.9f);

    auto verify_rcas = [&](std::span<const u32> spv) {
        std::vector<std::array<f32, 4>> output;
        RunRcasPass(*ctx.device, *ctx.allocator, *ctx.scheduler, spv, extent, input, output);
        const auto reference = output[8 * extent.width + 8];
        REQUIRE(reference[0] < 0.49f);

        const std::array<std::pair<u32, u32>, 4> edges{{
            {0, 8},
            {extent.width - 1, 8},
            {8, 0},
            {8, extent.height - 1},
        }};
        for (const auto [x, y] : edges) {
            const auto& px = output[y * extent.width + x];
            for (size_t c = 0; c < 3; ++c) {
                INFO("edge=(" << x << "," << y << ") ch=" << c << " val=" << px[c]
                              << " ref=" << reference[c]);
                REQUIRE(std::abs(px[c] - reference[c]) < 1e-3f);
            }
        }
    };

    verify_rcas(VULKAN_FIDELITYFX_FSR_RCAS_FP32_FRAG_SPV);
    if (ctx.device->IsFloat16Supported()) {
        verify_rcas(VULKAN_FIDELITYFX_FSR_RCAS_FP16_FRAG_SPV);
    }
}
