// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/dynamic_library.h"
#include "common/literals.h"
#include "common/settings.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/texture_cache/astc_decode_scratch.h"
#include "video_core/texture_cache/util.h"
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
using VideoCommon::ImageInfo;

struct TranscodeSettings {
    Settings::AstcDecodeMode decode = Settings::values.accelerate_astc.GetValue();
    Settings::AstcRecompression recompression = Settings::values.astc_recompression.GetValue();
    TranscodeSettings() {
        Settings::values.accelerate_astc.SetValue(Settings::AstcDecodeMode::Gpu);
        Settings::values.astc_recompression.SetValue(Settings::AstcRecompression::Bc3);
        Settings::SetAstcRecompressionOverride(std::nullopt);
    }
    ~TranscodeSettings() {
        Settings::values.accelerate_astc.SetValue(decode);
        Settings::values.astc_recompression.SetValue(recompression);
    }
};

bool HasValidationLayer(const vk::InstanceDispatch& dld) {
    const auto layers = vk::EnumerateInstanceLayerProperties(dld);
    return layers && std::ranges::any_of(*layers, [](const VkLayerProperties& layer) {
               return std::strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation") == 0;
           });
}

VkBool32 CollectValidationError(VkDebugUtilsMessageSeverityFlagBitsEXT,
                                VkDebugUtilsMessageTypeFlagsEXT,
                                const VkDebugUtilsMessengerCallbackDataEXT* data, void* errors) {
    static_cast<std::vector<std::string>*>(errors)->emplace_back(data->pMessage);
    return VK_FALSE;
}

struct LavapipeTextures {
    TranscodeSettings settings;
    std::shared_ptr<Common::DynamicLibrary> library = OpenLibrary();
    vk::InstanceDispatch dld{};
    vk::Instance instance;
    std::vector<std::string> validation_errors;
    vk::DebugUtilsMessenger messenger;
    std::optional<Device> device;
    std::optional<MemoryAllocator> allocator;
    StateTracker state_tracker;
    std::optional<Scheduler> scheduler;
    std::optional<StagingBufferPool> staging;
    std::optional<DescriptorPool> descriptor_pool;
    std::optional<ComputePassDescriptorQueue> compute_queue;
    std::optional<BlitImageHelper> blit;
    std::optional<RenderPassCache> render_passes;
    std::optional<TextureCacheRuntime> runtime;

    explicit LavapipeTextures(bool validation = false, const char* vram_limit_mib = nullptr) {
        if (!library->IsOpen() || !CanCreateInstance(*library)) {
            return;
        }
        if (validation) {
            setenv("VK_KHRONOS_VALIDATION_VALIDATE_SYNC", "true", 1);
        }
        instance = CreateInstance(*library, dld, VK_API_VERSION_1_1,
                                  Core::Frontend::WindowSystemType::Headless, validation);
        unsetenv("VK_KHRONOS_VALIDATION_VALIDATE_SYNC");
        if (validation) {
            if (!HasValidationLayer(dld) || !dld.vkCreateDebugUtilsMessengerEXT) {
                return;
            }
            messenger = instance.CreateDebugUtilsMessenger(VkDebugUtilsMessengerCreateInfoEXT{
                .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
                .pNext = nullptr,
                .flags = 0,
                .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
                .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT,
                .pfnUserCallback = CollectValidationError,
                .pUserData = &validation_errors,
            });
        }
        for (const VkPhysicalDevice handle : instance.EnumeratePhysicalDevices()) {
            const vk::PhysicalDevice physical(handle, dld);
            if (physical.GetProperties().deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
                continue;
            }
            setenv("EDEN_NX2_NO_NATIVE_ASTC", "1", 1);
            if (vram_limit_mib) {
                setenv("EDEN_NX2_VRAM_LIMIT_MIB", vram_limit_mib, 1);
            }
            device.emplace(*instance, physical, VK_NULL_HANDLE, dld);
            unsetenv("EDEN_NX2_NO_NATIVE_ASTC");
            unsetenv("EDEN_NX2_VRAM_LIMIT_MIB");
            allocator.emplace(*device);
            scheduler.emplace(*device, state_tracker);
            staging.emplace(*device, *allocator, *scheduler);
            descriptor_pool.emplace(*device, *scheduler);
            compute_queue.emplace(*device, UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE);
            blit.emplace(*device, *scheduler, state_tracker, *descriptor_pool);
            render_passes.emplace(*device);
            runtime.emplace(*device, *scheduler, *allocator, *staging, *blit, *render_passes,
                            *descriptor_pool, *compute_queue);
            return;
        }
    }

    ~LavapipeTextures() {
        if (scheduler) {
            scheduler->Finish();
        }
    }

    vk::Buffer FillHeapLeaving(VkDeviceSize limit, VkDeviceSize left) const {
        std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
        vmaGetHeapBudgets(device->GetAllocator(), budgets.data());
        return allocator->CreateBuffer(
            VkBufferCreateInfo{
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .size = limit - budgets[0].statistics.blockBytes - left,
                .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
            },
            MemoryUsage::DeviceLocal);
    }

    std::vector<vk::Buffer> FillHeap(VkDeviceSize limit) const {
        std::vector<vk::Buffer> fillers;
        fillers.push_back(FillHeapLeaving(limit, 0));
        for (VkDeviceSize size = 64_MiB; size >= 64_KiB; size /= 2) {
            while (vk::Buffer filler = allocator->TryCreateBuffer(
                       VkBufferCreateInfo{
                           .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                           .pNext = nullptr,
                           .flags = 0,
                           .size = size,
                           .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                           .queueFamilyIndexCount = 0,
                           .pQueueFamilyIndices = nullptr,
                       },
                       MemoryUsage::DeviceLocal)) {
                fillers.push_back(std::move(filler));
            }
        }
        return fillers;
    }
};

ImageInfo AstcArray(u32 width, u32 height, s32 levels, s32 layers, bool native_tiling = false,
                    VideoCore::Surface::PixelFormat format =
                        VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM) {
    ImageInfo info{};
    info.native_tiling = native_tiling;
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {width, height, 1};
    info.resources = {.levels = levels, .layers = layers};
    info.block = {0, 4, 0};
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    info.maybe_unaligned_layer_stride = info.layer_stride;
    return info;
}

void FillVoidExtentBlocks(std::span<u8> bytes, u32 first_layer, u32 layer_stride) {
    for (size_t offset = 0; offset + 16 <= bytes.size(); offset += 16) {
        const u32 layer = first_layer + static_cast<u32>(offset / layer_stride);
        const u32 block = static_cast<u32>((offset % layer_stride) / 16);
        const std::array<u16, 8> words{
            0xFDFC, 0xFFFF, 0xFFFF, 0xFFFF, static_cast<u16>(layer * 4099),
            static_cast<u16>(block * 13), static_cast<u16>(block >> 4), 0xFFFF,
        };
        std::memcpy(bytes.data() + offset, words.data(), sizeof(words));
    }
}

std::vector<VideoCommon::BufferImageCopy> Bc3Copies(const ImageInfo& info, u32 layer) {
    std::vector<VideoCommon::BufferImageCopy> copies;
    u64 offset = 0;
    for (s32 level = 0; level < info.resources.levels; ++level) {
        const u32 width = (std::max)(info.size.width >> level, 1U);
        const u32 height = (std::max)(info.size.height >> level, 1U);
        const u32 blocks_x = Common::DivCeil(width, 4U);
        const u32 blocks_y = Common::DivCeil(height, 4U);
        const u64 size = u64{blocks_x} * blocks_y * 16;
        copies.push_back({
            .buffer_offset = offset,
            .buffer_size = size,
            .buffer_row_length = blocks_x * 4,
            .buffer_image_height = blocks_y * 4,
            .image_subresource{.base_level = level,
                               .base_layer = static_cast<s32>(layer),
                               .num_layers = 1},
            .image_offset{0, 0, 0},
            .image_extent{width, height, 1},
        });
        offset += size;
    }
    return copies;
}

VkBuffer Upload(LavapipeTextures& gpu, Image& image, u32 first_layer) {
    REQUIRE(True(image.flags & VideoCommon::ImageFlagBits::AcceleratedUpload));
    const ImageInfo& info = image.info;
    const u32 skip = image.host_level_offset;
    auto swizzles = VideoCommon::FullUploadSwizzles(info);
    const size_t level_offset = swizzles[skip].buffer_offset;
    swizzles.erase(swizzles.begin(), swizzles.begin() + skip);
    for (auto& swizzle : swizzles) {
        swizzle.buffer_offset -= level_offset;
    }
    const size_t layer_stride = info.layer_stride - level_offset;
    const size_t bytes = skip == 0 ? image.guest_size_bytes : layer_stride * info.resources.layers;
    gpu.runtime->PrepareImageUpload(image);
    auto map = gpu.runtime->UploadStagingBuffer(2 * image.guest_size_bytes);
    std::fill_n(map.mapped_span.begin(), image.guest_size_bytes, u8{0});
    map.offset += image.guest_size_bytes;
    map.mapped_span = map.mapped_span.subspan(image.guest_size_bytes);
    FillVoidExtentBlocks(map.mapped_span.first(bytes), first_layer,
                         static_cast<u32>(layer_stride));
    gpu.runtime->AccelerateImageUpload(image, map, swizzles, 0, 0);
    return map.buffer;
}

std::vector<u8> Download(LavapipeTextures& gpu, Image& image) {
    const ImageInfo& info = image.info;
    const u32 skip = image.host_level_offset;
    ImageInfo host = info;
    host.size.width = (std::max)(info.size.width >> skip, 1U);
    host.size.height = (std::max)(info.size.height >> skip, 1U);
    host.resources.levels -= static_cast<s32>(skip);
    std::vector<u8> layers;
    for (u32 layer = 0; layer < static_cast<u32>(info.resources.layers); ++layer) {
        const auto copies = Bc3Copies(host, layer);
        const size_t bytes = copies.back().buffer_offset + copies.back().buffer_size;
        auto download = gpu.runtime->DownloadStagingBuffer(bytes);
        image.DownloadMemory(download, copies);
        gpu.scheduler->Finish();
        layers.insert(layers.end(), download.mapped_span.begin(),
                      download.mapped_span.begin() + bytes);
    }
    return layers;
}

std::vector<u8> Transcode(LavapipeTextures& gpu, Image& image, u32 first_layer) {
    Upload(gpu, image, first_layer);
    return Download(gpu, image);
}

std::vector<u8> Transcode(LavapipeTextures& gpu, const ImageInfo& info, u32 first_layer) {
    Image image(*gpu.runtime, info, 0x10000000, 0);
    return Transcode(gpu, image, first_layer);
}

u32 LargestDecodeLayers(const TextureCacheRuntime& runtime) {
    u32 layers = 0;
    for (const auto& transcode : runtime.pending_transcodes) {
        layers = (std::max)(layers, transcode.layers);
    }
    for (const auto& transcode : runtime.free_transcodes) {
        layers = (std::max)(layers, transcode.layers);
    }
    return layers;
}

}

TEST_CASE("ASTC transcode: a large array decodes in batches with the same encoded layers",
          "[video_core][vulkan][astc_batches]") {
    LavapipeTextures gpu;
    if (!gpu.runtime) {
        SKIP("lavapipe is not available");
    }
    constexpr s32 Layers = 14;
    const ImageInfo array = AstcArray(1024, 1024, 2, Layers);
    const u32 decode_levels = VideoCommon::AstcDecodeLevels(1024, 1024, 2);
    const u64 layer_bytes = VideoCommon::AstcDecodeLayerBytes(1024, 1024, decode_levels);
    REQUIRE(layer_bytes * Layers > VideoCommon::MaxAstcDecodeBatchBytes);
    const u32 batch = VideoCommon::AstcDecodeBatchLayers(layer_bytes, Layers);
    REQUIRE(batch == 12);

    const std::vector<u8> batched = Transcode(gpu, array, 0);
    CHECK(LargestDecodeLayers(*gpu.runtime) == batch);

    const size_t encoded_layer = batched.size() / Layers;
    for (const u32 layer : {0U, batch - 1, batch, static_cast<u32>(Layers) - 1}) {
        const std::vector<u8> single = Transcode(gpu, AstcArray(1024, 1024, 2, 1), layer);
        REQUIRE(single.size() == encoded_layer);
        CHECK(std::equal(single.begin(), single.end(),
                         batched.begin() + static_cast<ptrdiff_t>(layer * encoded_layer)));
    }
}

TEST_CASE("ASTC transcode: a trimmed native array decodes its compact layer tails in batches",
          "[video_core][vulkan][astc_batches]") {
    LavapipeTextures gpu;
    if (!gpu.runtime) {
        SKIP("lavapipe is not available");
    }
    constexpr s32 Layers = 9;
    Image image(*gpu.runtime, AstcArray(4096, 2048, 3, Layers, true), 0x10000000, 0);
    REQUIRE(image.host_level_offset == 1);
    const u32 decode_levels = VideoCommon::AstcDecodeLevels(2048, 1024, 2);
    REQUIRE(VideoCommon::AstcDecodeBatchLayers(
                VideoCommon::AstcDecodeLayerBytes(2048, 1024, decode_levels), Layers) == 5);

    const std::vector<u8> batched = Transcode(gpu, image, 0);
    CHECK(LargestDecodeLayers(*gpu.runtime) == 5);

    const size_t encoded_layer = batched.size() / Layers;
    for (const u32 layer : {4U, 5U, 8U}) {
        const std::vector<u8> single =
            Transcode(gpu, AstcArray(4096, 2048, 3, 1, true), layer);
        REQUIRE(single.size() == encoded_layer);
        CHECK(std::equal(single.begin(), single.end(),
                         batched.begin() + static_cast<ptrdiff_t>(layer * encoded_layer)));
    }
}

TEST_CASE("ASTC transcode: a decode image that does not fit is retried smaller, then given up",
          "[video_core][vulkan][astc_batches]") {
    constexpr VkDeviceSize Limit = 512_MiB;
    LavapipeTextures gpu(false, "512");
    if (!gpu.runtime) {
        SKIP("lavapipe is not available");
    }
    TextureCacheRuntime& runtime = *gpu.runtime;
    const ImageInfo array = AstcArray(1024, 1024, 2, 14);
    const std::vector<u8> expected = Transcode(gpu, array, 0);
    REQUIRE(LargestDecodeLayers(runtime) == 12);
    const auto settle = [&] {
        gpu.scheduler->Finish();
        runtime.RecycleTranscodes();
    };
    settle();
    runtime.free_transcodes.clear();
    Image image(runtime, array, 0x10000000, 0);

    SECTION("an idle decode image of another shape is dropped for the full batch") {
        Transcode(gpu, AstcArray(2048, 512, 1, 14), 0);
        settle();
        REQUIRE(runtime.free_transcodes.size() == 1);
        const vk::Buffer filler = gpu.FillHeapLeaving(Limit, 10_MiB);
        CHECK(Transcode(gpu, image, 0) == expected);
        CHECK(LargestDecodeLayers(runtime) == 12);
        CHECK(runtime.free_transcodes.empty());
    }
    SECTION("the batch halves until its decode image fits, and a free smaller one is reused") {
        const vk::Buffer filler = gpu.FillHeapLeaving(Limit, 45_MiB);
        CHECK(Transcode(gpu, image, 0) == expected);
        CHECK(LargestDecodeLayers(runtime) == 6);
        settle();
        REQUIRE(runtime.free_transcodes.size() == 1);
        CHECK(Transcode(gpu, image, 0) == expected);
        CHECK(LargestDecodeLayers(runtime) == 6);
        CHECK(runtime.free_transcodes.empty());
    }
    SECTION("the batch halves to three layers, and that free image is reused without dropping "
            "others") {
        const vk::Buffer filler = gpu.FillHeapLeaving(Limit, 20_MiB);
        CHECK(Transcode(gpu, image, 0) == expected);
        CHECK(LargestDecodeLayers(runtime) == 3);
        settle();
        Transcode(gpu, AstcArray(2048, 64, 1, 1), 0);
        settle();
        REQUIRE(runtime.free_transcodes.size() == 2);
        CHECK(Transcode(gpu, image, 0) == expected);
        CHECK(LargestDecodeLayers(runtime) == 3);
        REQUIRE(runtime.free_transcodes.size() == 1);
        CHECK(runtime.free_transcodes.front().width == 2048);
    }
    SECTION("an upload whose single layer does not fit throws bad_alloc") {
        const vk::Buffer filler = gpu.FillHeapLeaving(Limit, 2_MiB);
        CHECK_THROWS_AS(Transcode(gpu, image, 0), std::bad_alloc);
        CHECK(runtime.pending_transcodes.empty());
    }
}

TEST_CASE("A try-allocation throws unless it succeeds or runs out of device or host memory",
          "[video_core][vulkan][astc_batches]") {
    CHECK_NOTHROW(CheckUnlessOutOfMemory(VK_SUCCESS));
    CHECK_NOTHROW(CheckUnlessOutOfMemory(VK_ERROR_OUT_OF_DEVICE_MEMORY));
    CHECK_NOTHROW(CheckUnlessOutOfMemory(VK_ERROR_OUT_OF_HOST_MEMORY));
    CHECK_THROWS_AS(CheckUnlessOutOfMemory(VK_ERROR_DEVICE_LOST), vk::Exception);
}

TEST_CASE("An ordinary image stays backed when it fits and goes sparse only out of device memory",
          "[video_core][vulkan][astc_batches][sparse_fallback]") {
    constexpr VkDeviceSize Limit = 512_MiB;
    LavapipeTextures gpu(false, "512");
    if (!gpu.runtime) {
        SKIP("lavapipe is not available");
    }
    const VkImageCreateInfo ci{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {2048, 2048, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    const vk::Image fits = gpu.allocator->CreateImage(ci);
    REQUIRE(static_cast<bool>(fits));
    CHECK_FALSE(fits.IsUnbacked());

    const std::vector<vk::Buffer> fillers = gpu.FillHeap(Limit);
    CHECK_FALSE(static_cast<bool>(gpu.allocator->TryCreateImage(ci, false)));
    if (gpu.device->CanUseUnbackedSparseImages() &&
        gpu.device->IsSparseResidencyImageSupported(VK_IMAGE_TYPE_2D)) {
        const vk::Image sparse = gpu.allocator->CreateImage(ci);
        REQUIRE(static_cast<bool>(sparse));
        CHECK(sparse.IsUnbacked());
        return;
    }
    try {
        static_cast<void>(gpu.allocator->CreateImage(ci));
        FAIL("an image that does not fit was created without a sparse fallback");
    } catch (const vk::Exception& e) {
        CHECK(e.GetResult() == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    }
}

TEST_CASE("ASTC transcode: an output buffer that needs the OOM wait still gets every batch",
          "[video_core][vulkan][astc_batches]") {
    constexpr VkDeviceSize Limit = 512_MiB;
    LavapipeTextures gpu(true, "512");
    if (!gpu.runtime) {
        SKIP("lavapipe or the Vulkan validation layer is not available");
    }
    StagingBufferPool& staging = *gpu.staging;
    const auto recovers = [&](const ImageInfo& array, bool streamed) {
        const u32 layers = static_cast<u32>(array.resources.layers);
        REQUIRE(VideoCommon::AstcDecodeBatchLayers(
                    VideoCommon::AstcDecodeLayerBytes(array.size.width, array.size.height,
                                                      static_cast<u32>(array.resources.levels)),
                    layers) < layers);
        const std::vector<u8> expected = Transcode(gpu, array, 0);
        Image image(*gpu.runtime, array, 0x10000000, 0);
        staging.Request(expected.size(), MemoryUsage::DeviceLocal);
        staging.Request(expected.size() / layers, MemoryUsage::Download);
        gpu.scheduler->Flush();
        std::vector<vk::Buffer> fillers = gpu.FillHeap(Limit);
        gpu.validation_errors.clear();
        const u64 tick = gpu.scheduler->CurrentTick();
        CHECK((Upload(gpu, image, 0) == staging.StreamBuf()) == streamed);
        CHECK(gpu.scheduler->CurrentTick() == tick + 1);
        fillers.clear();
        CHECK(Download(gpu, image) == expected);
        CHECK(gpu.validation_errors == std::vector<std::string>{});
    };
    SECTION("pooled input") {
        recovers(AstcArray(1024, 1024, 2, 14), false);
    }
    SECTION("stream input") {
        recovers(AstcArray(1200, 1200, 1, 12, false,
                           VideoCore::Surface::PixelFormat::ASTC_2D_12X12_UNORM),
                 true);
    }
}

TEST_CASE("ASTC transcode: an output buffer that does not fit even after the wait throws bad_alloc",
          "[video_core][vulkan][astc_batches]") {
    constexpr VkDeviceSize Limit = 512_MiB;
    LavapipeTextures gpu(false, "512");
    if (!gpu.runtime) {
        SKIP("lavapipe is not available");
    }
    const ImageInfo array = AstcArray(1024, 1024, 2, 14);
    const size_t output = Transcode(gpu, array, 0).size();
    Image image(*gpu.runtime, array, 0x10000000, 0);
    gpu.staging->Request(output, MemoryUsage::DeviceLocal);
    gpu.staging->Request(output / static_cast<size_t>(array.resources.layers),
                         MemoryUsage::Download);
    const std::vector<vk::Buffer> fillers = gpu.FillHeap(Limit);
    CHECK_THROWS_AS(Upload(gpu, image, 0), std::bad_alloc);
    CHECK(gpu.runtime->pending_transcodes.size() == 1);
    gpu.scheduler->Finish();
}

TEST_CASE("ASTC transcode: batched decoding passes Vulkan validation",
          "[video_core][vulkan][astc_batches]") {
    LavapipeTextures gpu(true);
    if (!gpu.runtime) {
        SKIP("lavapipe or the Vulkan validation layer is not available");
    }
    const ImageInfo array = AstcArray(1024, 1024, 2, 14);
    REQUIRE(VideoCommon::AstcDecodeBatchLayers(VideoCommon::AstcDecodeLayerBytes(1024, 1024, 2),
                                               14) == 12);
    gpu.validation_errors.clear();
    Transcode(gpu, array, 0);
    gpu.scheduler->Finish();
    CHECK(gpu.validation_errors == std::vector<std::string>{});
}

TEST_CASE("ASTC transcode: a free decode image is reused when a later texture fits",
          "[video_core][vulkan][astc_batches]") {
    LavapipeTextures gpu;
    if (!gpu.runtime) {
        SKIP("lavapipe is not available");
    }
    const auto decode_image = [&gpu](const ImageInfo& info) {
        Transcode(gpu, info, 0);
        return *gpu.runtime->pending_transcodes.back().image;
    };
    const VkImage first = decode_image(AstcArray(64, 64, 2, 1));
    SECTION("same shape") {
        CHECK(decode_image(AstcArray(64, 64, 2, 1)) == first);
    }
    SECTION("smaller width fits") {
        CHECK(decode_image(AstcArray(32, 64, 2, 1)) == first);
    }
    SECTION("smaller height fits") {
        CHECK(decode_image(AstcArray(64, 32, 2, 1)) == first);
    }
    SECTION("fewer levels fit") {
        CHECK(decode_image(AstcArray(64, 64, 1, 1)) == first);
    }
    SECTION("larger width needs a new image") {
        CHECK(decode_image(AstcArray(128, 64, 2, 1)) != first);
    }
    SECTION("larger height needs a new image") {
        CHECK(decode_image(AstcArray(64, 128, 2, 1)) != first);
    }
    SECTION("more layers need a new image") {
        CHECK(decode_image(AstcArray(64, 64, 2, 2)) != first);
    }
}

TEST_CASE("ASTC transcode: an upload waits for decode scratch above the pending budget",
          "[video_core][vulkan][astc_batches]") {
    LavapipeTextures gpu;
    if (!gpu.runtime) {
        SKIP("lavapipe is not available");
    }
    TextureCacheRuntime& runtime = *gpu.runtime;
    const ImageInfo info = AstcArray(1024, 1024, 2, 1);
    Image image(runtime, info, 0x10000000, 0);
    const u64 tick = gpu.scheduler->CurrentTick();
    const auto pend = [&](u32 layers) {
        runtime.pending_transcodes.push_back({.tick = tick,
                                              .image = {},
                                              .views = {},
                                              .width = 4096,
                                              .height = 4096,
                                              .levels = 1,
                                              .layers = layers,
                                              .unused_frames = 0});
    };

    SECTION("below the budget nothing waits") {
        pend(7);
        runtime.PrepareImageUpload(image);
        CHECK(runtime.pending_transcodes.size() == 1);
        CHECK_FALSE(gpu.scheduler->IsFree(tick));
    }
    SECTION("a full budget waits for the oldest decode image") {
        pend(8);
        runtime.PrepareImageUpload(image);
        CHECK(runtime.pending_transcodes.empty());
        CHECK(gpu.scheduler->IsFree(tick));
    }
}

TEST_CASE("ASTC decode scratch counts the host mip chain", "[video_core][astc_batches]") {
    CHECK(VideoCommon::AstcDecodeLayerBytes(7, 5, 3) == (35 + 6 + 1) * 4);
    CHECK(VideoCommon::AstcDecodeLayerBytes(1, 8, 4) == (8 + 4 + 2 + 1) * 4);
    CHECK(VideoCommon::AstcDecodeLayerBytes(16384, 16384, 1) == u64{1} << 30);
}

TEST_CASE("ASTC decode batches fit the budget unless one layer does not",
          "[video_core][astc_batches]") {
    using namespace VideoCommon;
    const u64 layer_bytes = AstcDecodeLayerBytes(1365, 1365, 11);
    const u32 batch = AstcDecodeBatchLayers(layer_bytes, 90);
    CHECK(batch == 6);
    CHECK(layer_bytes * batch <= MaxAstcDecodeBatchBytes);
    CHECK(layer_bytes * (batch + 1) > MaxAstcDecodeBatchBytes);
    CHECK(AstcDecodeBatchLayers(layer_bytes, 3) == 3);
    CHECK(AstcDecodeBatchLayers(16, 90) == 90);
    CHECK(AstcDecodeBatchLayers(16, 0) == 0);
    CHECK(AstcDecodeBatchLayers(MaxAstcDecodeBatchBytes + 1, 4) == 1);
    CHECK(AstcDecodeBatchLayers(1, 0xFFFFFFFF) == MaxAstcDecodeBatchBytes);
}

TEST_CASE("ASTC decode waits only past the pending budget", "[video_core][astc_batches]") {
    using namespace VideoCommon;
    CHECK_FALSE(AstcDecodeNeedsWait(MaxPendingAstcDecodeBytes - MaxAstcDecodeBatchBytes,
                                    MaxAstcDecodeBatchBytes));
    CHECK(AstcDecodeNeedsWait(MaxPendingAstcDecodeBytes - MaxAstcDecodeBatchBytes + 1,
                              MaxAstcDecodeBatchBytes));
    const u64 oversized = MaxPendingAstcDecodeBytes + 1;
    CHECK_FALSE(AstcDecodeNeedsWait(0, oversized));
    CHECK(AstcDecodeNeedsWait(1, oversized));
}

TEST_CASE("CopyBufferToImage publishes uploaded mips to following transfer reads and writes",
          "[video_core][vulkan][astc_batches][copy_barrier]") {
    LavapipeTextures gpu(true);
    if (!gpu.runtime) {
        SKIP("lavapipe or the Vulkan validation layer is not available");
    }
    const ImageInfo astc_info = AstcArray(64, 64, 1, 1);
    Image astc_image(*gpu.runtime, astc_info, 0x10000000, 0);
    ImageInfo rgba_info{};
    rgba_info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    rgba_info.type = VideoCommon::ImageType::e2D;
    rgba_info.size = {16, 16, 1};
    rgba_info.resources = {.levels = 1, .layers = 1};
    Image rgba_image(*gpu.runtime, rgba_info, 0x20000000, 0);

    gpu.validation_errors.clear();
    Upload(gpu, astc_image, 0);
    const auto read_buffer = gpu.runtime->DownloadStagingBuffer(64 * 64);
    const VkImage astc_handle = astc_image.Handle();
    gpu.scheduler->RequestOutsideRenderPassOperationContext();
    gpu.scheduler->Record([astc_handle, dst = read_buffer.buffer,
                           offset = read_buffer.offset](vk::CommandBuffer cmdbuf) {
        const VkBufferImageCopy region{
            .bufferOffset = offset,
            .bufferRowLength = 64,
            .bufferImageHeight = 64,
            .imageSubresource{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {64, 64, 1},
        };
        cmdbuf.CopyImageToBuffer(astc_handle, VK_IMAGE_LAYOUT_GENERAL, dst, region);
    });

    const auto rgba_upload = gpu.runtime->UploadStagingBuffer(16 * 16 * 4);
    std::fill(rgba_upload.mapped_span.begin(), rgba_upload.mapped_span.end(), u8{0x7F});
    const std::array<VideoCommon::BufferImageCopy, 1> rgba_copies{{
        {
            .buffer_offset = 0,
            .buffer_size = 16 * 16 * 4,
            .buffer_row_length = 16,
            .buffer_image_height = 16,
            .image_subresource{
                .base_level = 0,
                .base_layer = 0,
                .num_layers = 1,
            },
            .image_offset = {0, 0, 0},
            .image_extent = {16, 16, 1},
        },
    }};
    rgba_image.UploadMemory(rgba_upload, rgba_copies);
    const VkImage rgba_handle = rgba_image.Handle();
    gpu.scheduler->RequestOutsideRenderPassOperationContext();
    gpu.scheduler->Record([rgba_handle](vk::CommandBuffer cmdbuf) {
        const VkImageSubresourceRange range{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        cmdbuf.ClearColorImage(rgba_handle, VK_IMAGE_LAYOUT_GENERAL, VkClearColorValue{}, range);
    });

    gpu.scheduler->Finish();
    CHECK(gpu.validation_errors == std::vector<std::string>{});
}

TEST_CASE("ASTC transcode reaper caps idle scratch at 64 MiB",
          "[video_core][vulkan][astc_batches][transcode_reaper_vk]") {
    LavapipeTextures gpu;
    if (!gpu.runtime) {
        SKIP("lavapipe is not available");
    }
    TextureCacheRuntime& runtime = *gpu.runtime;
    runtime.pending_transcodes.push_back({.tick = 0,
                                          .image = {},
                                          .views = {},
                                          .width = 2048,
                                          .height = 2048,
                                          .levels = 1,
                                          .layers = 3,
                                          .unused_frames = 5});
    runtime.pending_transcodes.push_back({.tick = 0,
                                          .image = {},
                                          .views = {},
                                          .width = 2048,
                                          .height = 2048,
                                          .levels = 1,
                                          .layers = 2,
                                          .unused_frames = 5});
    runtime.RecycleTranscodes();
    CHECK(runtime.pending_transcodes.empty());
    REQUIRE(runtime.free_transcodes.size() == 1);
    CHECK(runtime.free_transcodes.front().layers == 3);
    CHECK(runtime.free_transcodes.front().unused_frames == 0);
}

TEST_CASE("BC encoder keeps un-inset endpoints for sharp two-colour blocks",
          "[video_core][vulkan][bc_encoder_quality]") {
    LavapipeTextures gpu(true);
    if (!gpu.runtime) {
        SKIP("lavapipe or the Vulkan validation layer is not available");
    }
    constexpr u32 width = 16;
    constexpr u32 height = 4;
    std::vector<u8> pixels(width * height * 4, 0);
    const auto set_px = [&](u32 x, u32 y, u8 r, u8 g, u8 b, u8 a) {
        const size_t i = (size_t{y} * width + x) * 4;
        pixels[i + 0] = r;
        pixels[i + 1] = g;
        pixels[i + 2] = b;
        pixels[i + 3] = a;
    };
    for (u32 y = 0; y < 4; ++y) {
        for (u32 x = 0; x < 4; ++x) {
            const bool hi = ((x + y) & 1U) != 0;
            set_px(x, y, hi ? 255 : 0, hi ? 255 : 0, hi ? 255 : 0, 255);
            set_px(4 + x, y, hi ? 255 : 0, hi ? 0 : 255, hi ? 255 : 0, 255);
            const u8 ramp = static_cast<u8>((y * 4 + x) * 17);
            set_px(8 + x, y, ramp, static_cast<u8>(ramp / 2), static_cast<u8>(255 - ramp), 255);
            if (y < 2) {
                set_px(12 + x, y, 0, 0, 0, 0);
            } else {
                set_px(12 + x, y, hi ? 255 : 0, hi ? 255 : 0, hi ? 255 : 0, 255);
            }
        }
    }

    const vk::Image src_image = gpu.allocator->CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
    const vk::ImageView src_view = gpu.device->GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = *src_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .components = {},
        .subresourceRange{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    });

    const auto upload = gpu.runtime->UploadStagingBuffer(pixels.size());
    std::memcpy(upload.mapped_span.data(), pixels.data(), pixels.size());
    gpu.scheduler->RequestOutsideRenderPassOperationContext();
    gpu.scheduler->Record([img = *src_image, buf = upload.buffer,
                           off = upload.offset](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier to_dst{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_NONE,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = img,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                               to_dst);
        const VkBufferImageCopy copy{
            .bufferOffset = off,
            .bufferRowLength = width,
            .bufferImageHeight = height,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, 1},
        };
        cmdbuf.CopyBufferToImage(buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, copy);
        const VkImageMemoryBarrier to_gen{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = img,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, to_gen);
    });

    const auto unpack565 = [](u16 v) -> std::array<u32, 3> {
        const u32 r = (v >> 11) & 31U;
        const u32 g = (v >> 5) & 63U;
        const u32 b = v & 31U;
        return {(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)};
    };

    const auto block_sse = [&](const u8* block_ptr, u32 block_x, bool punch_through_allowed) {
        u16 q0 = 0;
        u16 q1 = 0;
        u32 indices = 0;
        std::memcpy(&q0, block_ptr, 2);
        std::memcpy(&q1, block_ptr + 2, 2);
        std::memcpy(&indices, block_ptr + 4, 4);
        std::array<std::array<u32, 3>, 4> pal{};
        pal[0] = unpack565(q0);
        pal[1] = unpack565(q1);
        const bool three_color = punch_through_allowed && q0 <= q1;
        for (size_t c = 0; c < 3; ++c) {
            if (three_color) {
                pal[2][c] = (pal[0][c] + pal[1][c]) / 2;
                pal[3][c] = 0;
            } else {
                pal[2][c] = (2 * pal[0][c] + pal[1][c] + 1) / 3;
                pal[3][c] = (pal[0][c] + 2 * pal[1][c] + 1) / 3;
            }
        }
        u64 sse = 0;
        for (u32 y = 0; y < 4; ++y) {
            for (u32 x = 0; x < 4; ++x) {
                const size_t pi = (size_t{y} * width + block_x * 4 + x) * 4;
                const u32 idx = (indices >> (2 * (y * 4 + x))) & 3U;
                if (three_color && pixels[pi + 3] < 128) {
                    CHECK(idx == 3U);
                    continue;
                }
                for (size_t c = 0; c < 3; ++c) {
                    const s32 diff =
                        static_cast<s32>(pixels[pi + c]) - static_cast<s32>(pal[idx][c]);
                    sse += static_cast<u64>(diff * diff);
                }
            }
        }
        return sse;
    };

    gpu.validation_errors.clear();
    for (const bool bc3 : {true, false}) {
        const size_t block_bytes = bc3 ? 16 : 8;
        const size_t total = 4 * block_bytes;
        const auto out = gpu.runtime->DownloadStagingBuffer(total);
        gpu.runtime->bc_encoder_pass->Encode(*src_view, width, height, 1, bc3, out.buffer,
                                             out.offset, total, 0);
        gpu.scheduler->Finish();
        const size_t color_off = bc3 ? 8 : 0;
        CHECK(block_sse(out.mapped_span.data() + 0 * block_bytes + color_off, 0, !bc3) == 0);
        CHECK(block_sse(out.mapped_span.data() + 1 * block_bytes + color_off, 1, !bc3) == 0);
        CHECK(block_sse(out.mapped_span.data() + 2 * block_bytes + color_off, 2, !bc3) <= 14744);
        CHECK(block_sse(out.mapped_span.data() + 3 * block_bytes + color_off, 3, !bc3) == 0);
    }
    CHECK(gpu.validation_errors == std::vector<std::string>{});
}

TEST_CASE("ASTC decode size classes round up to powers of two through 512, then 512 steps",
          "[video_core][astc_reuse]") {
    using namespace VideoCommon;
    CHECK(AstcDecodeSizeClass(1) == 4);
    CHECK(AstcDecodeSizeClass(4) == 4);
    CHECK(AstcDecodeSizeClass(5) == 8);
    CHECK(AstcDecodeSizeClass(20) == 32);
    CHECK(AstcDecodeSizeClass(512) == 512);
    CHECK(AstcDecodeSizeClass(513) == 1024);
    CHECK(AstcDecodeSizeClass(1024) == 1024);
    CHECK(AstcDecodeSizeClass(1365) == 1536);
    CHECK(AstcDecodeLevels(64, 32, 2) == 7);
    CHECK(AstcDecodeLevels(4, 4, 1) == 3);
    CHECK(AstcDecodeLevels(1024, 1024, 11) == 11);
    CHECK(AstcDecodeLevels(4, 4, 5) == 5);
}

TEST_CASE("ASTC transcode reuses fitting decode images across shapes and in flight",
          "[video_core][vulkan][astc_reuse]") {
    LavapipeTextures gpu(true);
    if (!gpu.runtime) {
        SKIP("lavapipe or the Vulkan validation layer is not available");
    }
    TextureCacheRuntime& runtime = *gpu.runtime;

    for (const bool native_tiling : {true, false}) {
        const ImageInfo large_info = AstcArray(64, 64, 2, 3, native_tiling);
        const ImageInfo small_info = AstcArray(20, 12, 2, 1, native_tiling);
        const std::vector<u8> expected_large = Transcode(gpu, large_info, 1);
        runtime.free_transcodes.clear();
        const std::vector<u8> expected_small = Transcode(gpu, small_info, 2);
        gpu.scheduler->Finish();
        runtime.RecycleTranscodes();
        runtime.free_transcodes.clear();
        gpu.validation_errors.clear();

        Image large_img(runtime, large_info, 0x10000000, 0);
        Image small_img(runtime, small_info, 0x20000000, 0);
        Upload(gpu, large_img, 1);
        REQUIRE(runtime.pending_transcodes.size() == 1);
        const VkImage in_flight_decode = *runtime.pending_transcodes.back().image;

        Upload(gpu, small_img, 2);
        CHECK(runtime.pending_transcodes.size() == 1);
        CHECK(*runtime.pending_transcodes.back().image == in_flight_decode);

        CHECK(Download(gpu, large_img) == expected_large);
        CHECK(Download(gpu, small_img) == expected_small);
        CHECK(gpu.validation_errors == std::vector<std::string>{});
    }

    gpu.scheduler->Finish();
    runtime.RecycleTranscodes();
    runtime.free_transcodes.clear();
    Transcode(gpu, AstcArray(128, 128, 1, 1, true), 0);
    gpu.scheduler->Finish();
    runtime.RecycleTranscodes();
    REQUIRE(runtime.free_transcodes.size() == 1);
    const VkImage big_free = *runtime.free_transcodes.back().image;
    runtime.free_transcodes.clear();
    Transcode(gpu, AstcArray(64, 64, 1, 1, true), 0);
    gpu.scheduler->Finish();
    runtime.RecycleTranscodes();
    REQUIRE(runtime.free_transcodes.size() == 1);
    const VkImage small_free = *runtime.free_transcodes.back().image;
    Transcode(gpu, AstcArray(128, 128, 1, 1, true), 0);
    gpu.scheduler->Finish();
    runtime.RecycleTranscodes();
    REQUIRE(runtime.free_transcodes.size() == 2);
    CHECK(big_free != small_free);

    Transcode(gpu, AstcArray(48, 48, 1, 1, true), 0);
    CHECK(*runtime.pending_transcodes.back().image == small_free);
    CHECK(runtime.free_transcodes.size() == 1);
}
