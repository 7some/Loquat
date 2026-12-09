// SPDX-FileCopyrightText: Copyright 2026 Orchid Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <memory>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/texture_cache/texture_cache.h"

namespace {

struct RetiredAsyncBuffer {
    std::span<u8> mapped_span;
    size_t offset{};
};

struct RetiredTestImage : VideoCommon::ImageBase {
    explicit RetiredTestImage(const VideoCommon::NullImageParams& params) : ImageBase(params) {}
    RetiredTestImage(auto&, const VideoCommon::ImageInfo& info, GPUVAddr gpu_addr, VAddr cpu_addr)
        : ImageBase(info, gpu_addr, cpu_addr) {}
    RetiredTestImage(RetiredTestImage&&) = default;
    RetiredTestImage& operator=(RetiredTestImage&&) = default;

    void DownloadMemory(const RetiredAsyncBuffer& map,
                        std::span<const VideoCommon::BufferImageCopy>) {
        auto dest = map.mapped_span.subspan(map.offset);
        REQUIRE(dest.size() >= gpu_bytes.size());
        std::ranges::copy(gpu_bytes, dest.begin());
    }
    void UploadMemory(const RetiredAsyncBuffer&, std::span<const VideoCommon::BufferImageCopy>) {
        FAIL("Unexpected CPU decode upload");
    }
    bool ScaleUp() {
        return false;
    }
    bool ScaleDown() {
        return false;
    }
    bool HasScaled() const {
        return false;
    }

    std::vector<u8> gpu_bytes;
    std::shared_ptr<int> lifetime;
};

struct RetiredTestRuntime {
    RetiredAsyncBuffer DownloadStagingBuffer(size_t size, bool = false) {
        staging.assign(size, 0);
        ++downloads;
        return {staging, 0};
    }
    void FreeDeferredStagingBuffer(RetiredAsyncBuffer&) {
        staging.clear();
        freed_staging_tick = CurrentTick();
    }
    RetiredAsyncBuffer UploadStagingBuffer(size_t size, bool deferred = false) {
        REQUIRE(deferred);
        staging.assign(size, 0);
        return {staging, 0};
    }
    void AccelerateImageUpload(auto&, const RetiredAsyncBuffer&,
                               std::span<const VideoCommon::SwizzleParameters>, u32, u32) {
        ++unswizzle_uploads;
    }
    void InsertUploadMemoryBarrier() {}
    bool CanReportMemoryUsage() const { return true; }
    u64 GetDeviceMemoryUsage() const { return 0; }
    void TickFrame() {}
    u64 CurrentTick() const { return current_tick; }
    bool IsFree(u64 tick) const { return completed_tick >= tick; }
    void FlushDeferredClear() {}
    void Finish() {}
    void TransitionImageLayout(RetiredTestImage&) {}
    void BarrierFeedbackLoop() {}
    bool CanUploadMSAA() const { return false; }
    bool HasBrokenTextureViewFormats() const { return false; }
    bool HasNativeBgr() const { return true; }
    void CopyImage(RetiredTestImage&, RetiredTestImage&, auto) {}
    void AccelerateImageUploadLayers(RetiredTestImage&, const RetiredAsyncBuffer&, auto, auto) {}
    bool ShouldReinterpret(RetiredTestImage&, RetiredTestImage&) { return false; }
    void ReinterpretImage(RetiredTestImage&, RetiredTestImage&, auto) {}
    void ConvertImage(auto*, auto&, auto&) {}
    void CopyImageMSAA(RetiredTestImage&, RetiredTestImage&, auto) {}

    std::vector<u8> staging;
    u64 current_tick{1};
    u64 completed_tick{};
    u64 freed_staging_tick{};
    u32 downloads{};
    u32 unswizzle_uploads{};
};

struct RetiredTestImageView : VideoCommon::ImageViewBase {
    RetiredTestImageView(RetiredTestRuntime&, const VideoCommon::NullImageViewParams& params)
        : ImageViewBase(params) {}
    RetiredTestImageView(RetiredTestRuntime&, const VideoCommon::ImageInfo& info,
                         const VideoCommon::ImageViewInfo& view_info, GPUVAddr addr)
        : ImageViewBase(info, view_info, addr) {}
    template <class Images>
    RetiredTestImageView(RetiredTestRuntime&, const VideoCommon::ImageViewInfo& info,
                         VideoCommon::ImageId id, VideoCommon::ImageBase& image, Images&)
        : ImageViewBase(info, image.info, id, image.gpu_addr) {}
};

struct RetiredTestSampler {
    RetiredTestSampler(RetiredTestRuntime&, const Tegra::Texture::TSCEntry&) {}
};

struct RetiredPolicy {
    using Runtime = RetiredTestRuntime;
    using Image = RetiredTestImage;
    using ImageAlloc = VideoCommon::ImageAllocBase;
    using ImageView = RetiredTestImageView;
    using Sampler = RetiredTestSampler;
    struct Framebuffer {
        Framebuffer(auto&&...) {}
    };
    using AsyncBuffer = RetiredAsyncBuffer;
    struct BufferType {};
    static constexpr bool ENABLE_VALIDATION = false;
    static constexpr bool FRAMEBUFFER_BLITS = false;
    static constexpr bool HAS_EMULATED_COPIES = false;
    static constexpr bool HAS_DEVICE_MEMORY_INFO = false;
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = true;
    static constexpr bool HAS_MSAA_DOWNLOADS = false;
};

using RetiredCache = VideoCommon::TextureCache<RetiredPolicy>;

VideoCommon::ImageInfo MakeSimple2DInfo() {
    VideoCommon::ImageInfo info{};
    info.type = VideoCommon::ImageType::e2D;
    info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    info.size = {16, 16, 1};
    info.resources = {1, 1};
    info.num_samples = 1;
    return info;
}

}

namespace VideoCommon {

struct TextureCacheTestAccess {
    static ImageId Insert(RetiredCache& cache, const ImageInfo& info, GPUVAddr gpu_addr,
                          DAddr cpu_addr) {
        const ImageId id = cache.slot_images.insert(cache.runtime, info, gpu_addr, cpu_addr);
        cache.RecordMapping(cache.slot_images[id]);
        cache.RegisterImage(id);
        return id;
    }
    static void Delete(RetiredCache& cache, ImageId id) {
        const auto alloc = cache.slot_image_allocs.insert();
        cache.image_allocs_table.emplace(cache.slot_images[id].gpu_addr, alloc);
        cache.slot_image_allocs[alloc].images.push_back(id);
        cache.UnregisterImage(id);
        cache.DeleteImage(id);
    }
    static RetiredTestImage& GetImage(RetiredCache& cache, ImageId id) {
        return cache.slot_images[id];
    }
    static void QueueDownload(RetiredCache& cache, ImageId id) {
        cache.uncommitted_downloads.push_back({.is_swizzle = true, .object_id = id});
    }
    static void QueueUnswizzle(RetiredCache& cache, ImageId id) {
        cache.QueueAsyncUnswizzle(cache.slot_images[id], id);
    }
    static void ProcessOneUnswizzleSlice(RetiredCache& cache) {
        cache.swizzle_chunk_size = 512;
        cache.swizzle_slices_per_batch = 1;
        cache.TickAsyncUnswizzle();
    }
    static std::vector<ImageId> QueuedUnswizzles(const RetiredCache& cache) {
        std::vector<ImageId> ids;
        for (const auto& task : cache.unswizzle_queue) {
            ids.push_back(task.image_id);
        }
        return ids;
    }
};

}

namespace {

struct RetiredFixture {
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    RetiredTestRuntime runtime;
    Tegra::MemoryManager memory{system, device, 32, 1ULL << 31, 16};
    RetiredCache cache{runtime, device};
    Tegra::Control::ChannelState channel{1};

    RetiredFixture() {
        memory.BindRasterizer(&rasterizer);
        channel.memory_manager = &memory;
        channel.Init(system, 0);
        cache.CreateChannel(channel);
        cache.BindToChannel(1);
    }
};

}

TEST_CASE("Async image downloads and the delete tick both hold the image alive",
          "[video_core][texture_cache][retired_image_lifetime]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    RetiredFixture f;
    auto& cache = f.cache;
    const auto id = Access::Insert(cache, MakeSimple2DInfo(), 0x100000, 0x10000);
    auto& image = Access::GetImage(cache, id);
    image.lifetime = std::make_shared<int>();
    const std::weak_ptr<int> lifetime = image.lifetime;
    image.gpu_bytes.assign(image.unswizzled_size_bytes, u8{0xA5});
    Access::QueueDownload(cache, id);

    SECTION("An older download can finish before later GPU work") {
        cache.CommitAsyncFlushes();
        f.runtime.current_tick = 2;
        Access::Delete(cache, id);
        REQUIRE(Access::Insert(cache, MakeSimple2DInfo(), 0x102000, 0x12000) == id);

        f.runtime.completed_tick = 1;
        cache.PopAsyncFlushes();
        cache.TickFrame();
        CHECK_FALSE(lifetime.expired());

        f.runtime.completed_tick = 2;
        cache.TickFrame();
        CHECK(lifetime.expired());
    }
    SECTION("A newer download can still be uncommitted when the delete tick completes") {
        Access::Delete(cache, id);
        REQUIRE(Access::Insert(cache, MakeSimple2DInfo(), 0x102000, 0x12000) == id);

        f.runtime.completed_tick = 1;
        f.runtime.current_tick = 2;
        cache.TickFrame();
        REQUIRE_FALSE(lifetime.expired());
        cache.CommitAsyncFlushes();
        f.runtime.completed_tick = 2;
        cache.PopAsyncFlushes();
        CHECK(lifetime.expired());
    }
}

TEST_CASE("Deleting an image cancels only its queued unswizzle",
          "[video_core][texture_cache][retired_image_lifetime]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    RetiredFixture f;
    auto& cache = f.cache;
    auto info = MakeSimple2DInfo();
    info.type = VideoCommon::ImageType::e3D;
    info.format = VideoCore::Surface::PixelFormat::BC1_RGBA_UNORM;
    info.size = {32, 32, 8};
    const auto id = Access::Insert(cache, info, 0x100000, 0x10000);
    const auto other = Access::Insert(cache, info, 0x104000, 0x14000);
    Access::QueueUnswizzle(cache, id);
    Access::QueueUnswizzle(cache, other);

    bool initialized = false;
    SECTION("Before processing starts") {}
    SECTION("With deferred staging already in use") {
        f.runtime.current_tick = 4;
        Access::ProcessOneUnswizzleSlice(cache);
        REQUIRE(f.runtime.unswizzle_uploads == 1);
        initialized = true;
    }
    f.runtime.current_tick = 5;
    Access::Delete(cache, id);

    REQUIRE(Access::Insert(cache, MakeSimple2DInfo(), 0x108000, 0x18000) == id);
    CHECK(Access::QueuedUnswizzles(cache) == std::vector{other});
    CHECK(f.runtime.freed_staging_tick == (initialized ? 5u : 0u));
}

TEST_CASE("A GPU write to a forced-flushed image queues one preemptive download",
          "[video_core][texture_cache][preemptive_download]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    RetiredFixture f;
    auto& cache = f.cache;
    const auto id = Access::Insert(cache, MakeSimple2DInfo(), 0x100000, 0x10000);
    auto& image = Access::GetImage(cache, id);
    image.flags &= ~VideoCommon::ImageFlagBits::CpuModified;
    image.gpu_bytes.assign(image.unswizzled_size_bytes, u8{0x5A});
    image.info.forced_flushed = true;
    u32 expected = 1;

    SECTION("A blit or copy destination") {
        cache.PrepareImage(id, true, false);
        cache.PrepareImage(id, true, false);
    }
    SECTION("A storage image write") {
        cache.MarkModification(id);
        cache.MarkModification(id);
    }
    SECTION("A read does not download") {
        cache.PrepareImage(id, false, false);
        expected = 0;
    }
    SECTION("An image the guest never read back") {
        image.info.forced_flushed = false;
        cache.PrepareImage(id, true, false);
        cache.MarkModification(id);
        expected = 0;
    }
    SECTION("An image without guest backing") {
        image.flags |= VideoCommon::ImageFlagBits::Unbacked;
        cache.MarkModification(id);
        expected = 0;
    }
    SECTION("An image with trimmed levels") {
        image.flags |= VideoCommon::ImageFlagBits::TrimmedLevels;
        cache.PrepareImage(id, true, false);
        expected = 0;
    }

    CHECK(cache.HasUncommittedFlushes() == (expected != 0));
    cache.CommitAsyncFlushes();
    CHECK(f.runtime.downloads == expected);
}
