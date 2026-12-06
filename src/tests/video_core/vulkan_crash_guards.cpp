// SPDX-FileCopyrightText: Copyright 2026 Orchid Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <memory>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/dynamic_library.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

struct CpuVulkanContext {
    std::shared_ptr<Common::DynamicLibrary> library = Vulkan::OpenLibrary();
    Vulkan::vk::InstanceDispatch dld{};
    Vulkan::vk::Instance instance;
    std::optional<Vulkan::Device> device;
    std::optional<Vulkan::MemoryAllocator> allocator;
    Vulkan::StateTracker state_tracker;
    std::optional<Vulkan::Scheduler> scheduler;
    std::optional<Vulkan::StagingBufferPool> staging_pool;
    std::optional<Vulkan::RenderPassCache> render_pass_cache;
    std::optional<Vulkan::DescriptorPool> descriptor_pool;
    std::optional<Vulkan::ComputePassDescriptorQueue> compute_queue;
    std::optional<Vulkan::BlitImageHelper> blit_helper;
    std::optional<Vulkan::TextureCacheRuntime> tc_runtime;

    CpuVulkanContext() {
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
            allocator.emplace(*device);
            scheduler.emplace(*device, state_tracker);
            staging_pool.emplace(*device, *allocator, *scheduler);
            render_pass_cache.emplace(*device);
            descriptor_pool.emplace(*device, *scheduler);
            compute_queue.emplace(*device,
                                  Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE);
            blit_helper.emplace(*device, *scheduler, state_tracker, *descriptor_pool);
            tc_runtime.emplace(*device, *scheduler, *allocator, *staging_pool, *blit_helper,
                               *render_pass_cache, *descriptor_pool, *compute_queue);
            return;
        }
    }

    ~CpuVulkanContext() {
        if (scheduler) {
            scheduler->Finish();
        }
    }
};

struct GuardTestImage : VideoCommon::ImageBase {
    explicit GuardTestImage(const VideoCommon::NullImageParams& params) : ImageBase(params) {}
    GuardTestImage(auto&, const VideoCommon::ImageInfo& info, GPUVAddr gpu_addr, VAddr cpu_addr)
        : ImageBase(info, gpu_addr, cpu_addr) {}
    void UploadMemory(auto&, auto&) {}
    void DownloadMemory(auto&, auto&) {}
};

struct GuardTestImageView : VideoCommon::ImageViewBase {
    GuardTestImageView(auto&, const VideoCommon::NullImageViewParams& params)
        : ImageViewBase(params) {}
    GuardTestImageView(auto&, const VideoCommon::ImageInfo& info,
                       const VideoCommon::ImageViewInfo& view_info, GPUVAddr addr)
        : ImageViewBase(info, view_info, addr) {}
    template <class Images>
    GuardTestImageView(auto&, const VideoCommon::ImageViewInfo& info, VideoCommon::ImageId id,
                       VideoCommon::ImageBase& image, Images&)
        : ImageViewBase(info, image.info, id, image.gpu_addr) {}
};

struct GuardTestRuntime {
    struct Map {
        std::span<u8> mapped_span;
        size_t offset{};
    };
    Map DownloadStagingBuffer(size_t, bool = false) { return {}; }
    Map UploadStagingBuffer(size_t, bool = false) { return {}; }
    void FreeDeferredStagingBuffer(Map&) {}
    void Finish() {}
    void FlushDeferredClear() {}
    void InsertUploadMemoryBarrier() {}
    void TransitionImageLayout(GuardTestImage&) {}
    void BarrierFeedbackLoop() {}
    bool CanUploadMSAA() const { return false; }
    bool HasBrokenTextureViewFormats() const { return false; }
    bool HasNativeBgr() const { return true; }
    void CopyImage(GuardTestImage&, GuardTestImage&, auto) {}
    void AccelerateImageUpload(GuardTestImage&, const Map&, auto, u32, u32) {}
    void AccelerateImageUploadLayers(GuardTestImage&, const Map&, auto, auto) {}
    bool ShouldReinterpret(GuardTestImage&, GuardTestImage&) { return false; }
    void ReinterpretImage(GuardTestImage&, GuardTestImage&, auto) {}
    void ConvertImage(auto*, auto&, auto&) {}
    void CopyImageMSAA(GuardTestImage&, GuardTestImage&, auto) {}
};

struct GuardTestSampler {
    GuardTestSampler(GuardTestRuntime&, const Tegra::Texture::TSCEntry&) {}
};

struct GuardTestPolicy {
    using Runtime = GuardTestRuntime;
    using Image = GuardTestImage;
    using ImageAlloc = VideoCommon::ImageAllocBase;
    using ImageView = GuardTestImageView;
    using Sampler = GuardTestSampler;
    struct Framebuffer {
        Framebuffer(auto&&...) {}
    };
    using AsyncBuffer = GuardTestRuntime::Map;
    struct BufferType {};
    static constexpr bool ENABLE_VALIDATION = false;
    static constexpr bool FRAMEBUFFER_BLITS = false;
    static constexpr bool HAS_EMULATED_COPIES = false;
    static constexpr bool HAS_DEVICE_MEMORY_INFO = false;
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = false;
    static constexpr bool HAS_MSAA_DOWNLOADS = false;
};

using GuardCache = VideoCommon::TextureCache<GuardTestPolicy>;

}

TEST_CASE("Depth targets declared 3D become 2D array images with clamped layer count",
          "[video_core][vulkan_crash_guards][depth_3d_to_2d]") {
    using Regs = Tegra::Engines::Maxwell3D::Regs;
    Regs::Zeta zt{};
    zt.format = Tegra::DepthFormat::Z32_FLOAT;
    zt.tile_mode.is_pitch_linear.Assign(0);
    zt.tile_mode.dim_control.Assign(Regs::TileMode::DimensionControl::DefineDepthSize);

    Regs::ZetaSize zt_size{};
    zt_size.width = 64;
    zt_size.height = 32;
    zt_size.depth.Assign(4);
    zt_size.dim_control.Assign(Regs::ZetaSize::DimensionControl::ArraySizeIsOne);

    const VideoCommon::ImageInfo info{zt, zt_size, Tegra::Texture::MsaaMode::Msaa1x1};
    CHECK(info.type == VideoCommon::ImageType::e2D);
    CHECK(info.resources.layers == 4);
    CHECK(info.size.depth == 1);

    zt_size.depth.Assign(0);
    const VideoCommon::ImageInfo zero_depth{zt, zt_size, Tegra::Texture::MsaaMode::Msaa1x1};
    CHECK(zero_depth.type == VideoCommon::ImageType::e2D);
    CHECK(zero_depth.resources.layers == 1);
}

TEST_CASE("Vulkan null ImageView reports not rescaled without dereferencing null slot_images",
          "[video_core][vulkan_crash_guards]") {
    CpuVulkanContext gpu;
    REQUIRE(gpu.tc_runtime.has_value());
    Vulkan::ImageView null_view(*gpu.tc_runtime, VideoCommon::NullImageViewParams{});
    CHECK_FALSE(null_view.IsRescaled());
}

TEST_CASE("ResolveValidVertexAttributeFormat drops invalid types and unbound streams",
          "[video_core][vulkan_crash_guards]") {
    CpuVulkanContext gpu;
    REQUIRE(gpu.device.has_value());
    const std::array<VkVertexInputBindingDescription, 1> bindings{{
        {.binding = 2, .stride = 16, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX},
    }};

    Vulkan::FixedPipelineState::VertexAttribute attr{};
    attr.enabled.Assign(1);
    attr.buffer.Assign(2);
    attr.type.Assign(
        static_cast<u32>(Tegra::Engines::Maxwell3D::Regs::VertexAttribute::Type::Float));
    attr.size.Assign(
        static_cast<u32>(Tegra::Engines::Maxwell3D::Regs::VertexAttribute::Size::Size_R32_G32));

    VkFormat format = VK_FORMAT_UNDEFINED;
    CHECK(Vulkan::ResolveValidVertexAttributeFormat(*gpu.device, attr, bindings, format));
    CHECK(format == VK_FORMAT_R32G32_SFLOAT);

    attr.buffer.Assign(5);
    CHECK_FALSE(Vulkan::ResolveValidVertexAttributeFormat(*gpu.device, attr, bindings, format));
    CHECK(format == VK_FORMAT_UNDEFINED);

    attr.buffer.Assign(2);
    attr.type.Assign(static_cast<u32>(
        Tegra::Engines::Maxwell3D::Regs::VertexAttribute::Type::UnusedEnumDoNotUseBecauseItWillGoAway));
    CHECK_FALSE(Vulkan::ResolveValidVertexAttributeFormat(*gpu.device, attr, bindings, format));
    CHECK(format == VK_FORMAT_UNDEFINED);
}

TEST_CASE("EffectiveAttachmentBlendEnable disables blending on integer targets and non-zero dual-source targets",
          "[video_core][vulkan_crash_guards]") {
    using Blend = Tegra::Engines::Maxwell3D::Regs::Blend;
    Vulkan::FixedPipelineState::BlendingAttachment blend{};
    blend.enable.Assign(0);
    blend.factor_source_rgb.Assign(
        Vulkan::FixedPipelineState::PackBlendFactor(Blend::Factor::SourceAlpha_GL));
    blend.factor_dest_rgb.Assign(
        Vulkan::FixedPipelineState::PackBlendFactor(Blend::Factor::OneMinusSourceAlpha_GL));
    blend.factor_source_a.Assign(
        Vulkan::FixedPipelineState::PackBlendFactor(Blend::Factor::One_GL));
    blend.factor_dest_a.Assign(
        Vulkan::FixedPipelineState::PackBlendFactor(Blend::Factor::Zero_GL));

    CHECK_FALSE(Vulkan::EffectiveAttachmentBlendEnable(0, blend,
                                                       Tegra::RenderTargetFormat::A8B8G8R8_UNORM));

    blend.enable.Assign(1);
    CHECK(Vulkan::EffectiveAttachmentBlendEnable(0, blend,
                                                 Tegra::RenderTargetFormat::A8B8G8R8_UNORM));
    CHECK(Vulkan::EffectiveAttachmentBlendEnable(1, blend,
                                                 Tegra::RenderTargetFormat::A8B8G8R8_UNORM));
    CHECK_FALSE(Vulkan::EffectiveAttachmentBlendEnable(0, blend,
                                                       Tegra::RenderTargetFormat::R32_UINT));
    CHECK_FALSE(Vulkan::EffectiveAttachmentBlendEnable(0, blend,
                                                       Tegra::RenderTargetFormat::R16G16_SINT));

    Vulkan::FixedPipelineState::BlendingAttachment src1_rgb = blend;
    src1_rgb.factor_source_rgb.Assign(
        Vulkan::FixedPipelineState::PackBlendFactor(Blend::Factor::Source1Color_GL));
    CHECK(Vulkan::EffectiveAttachmentBlendEnable(0, src1_rgb,
                                                 Tegra::RenderTargetFormat::A8B8G8R8_UNORM));
    CHECK_FALSE(Vulkan::EffectiveAttachmentBlendEnable(1, src1_rgb,
                                                       Tegra::RenderTargetFormat::A8B8G8R8_UNORM));

    Vulkan::FixedPipelineState::BlendingAttachment src1_dst_rgb = blend;
    src1_dst_rgb.factor_dest_rgb.Assign(
        Vulkan::FixedPipelineState::PackBlendFactor(Blend::Factor::OneMinusSource1Color_GL));
    CHECK_FALSE(Vulkan::EffectiveAttachmentBlendEnable(1, src1_dst_rgb,
                                                       Tegra::RenderTargetFormat::A8B8G8R8_UNORM));

    Vulkan::FixedPipelineState::BlendingAttachment src1_alpha = blend;
    src1_alpha.factor_source_a.Assign(
        Vulkan::FixedPipelineState::PackBlendFactor(Blend::Factor::Source1Alpha_GL));
    CHECK_FALSE(Vulkan::EffectiveAttachmentBlendEnable(2, src1_alpha,
                                                       Tegra::RenderTargetFormat::A8B8G8R8_UNORM));

    Vulkan::FixedPipelineState::BlendingAttachment src1_dst_alpha = blend;
    src1_dst_alpha.factor_dest_a.Assign(
        Vulkan::FixedPipelineState::PackBlendFactor(Blend::Factor::OneMinusSource1Alpha_GL));
    CHECK_FALSE(Vulkan::EffectiveAttachmentBlendEnable(3, src1_dst_alpha,
                                                       Tegra::RenderTargetFormat::A8B8G8R8_UNORM));
}

TEST_CASE("TextureCache::GetImageView falls back to the null view for invalid ids",
          "[video_core][vulkan_crash_guards]") {
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    GuardTestRuntime runtime;
    GuardCache cache{runtime, device};
    const GuardCache& const_cache = cache;

    const auto& null_view = const_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID);
    CHECK(&cache.GetImageView(VideoCommon::ImageViewId{}) == &null_view);
    CHECK(&const_cache.GetImageView(VideoCommon::ImageViewId{}) == &null_view);
    CHECK(&cache.GetImageView(VideoCommon::ImageViewId{9999}) == &null_view);
    CHECK(&const_cache.GetImageView(VideoCommon::ImageViewId{9999}) == &null_view);
}
