#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <new>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <fmt/format.h>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/gpu_dirty_memory_manager.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "tests/expect.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"
#include "video_core/host1x/host1x.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/texture_cache/util.h"

#include "tests/video_core/buffer_cache_fixture.h"

namespace {

struct TestStagingMap {
    std::vector<u8> bytes;
    std::span<u8> mapped_span{};
    size_t offset{0};
};

struct TestImage;

struct ContentObserver {
    virtual ~ContentObserver() = default;
    virtual void Uploaded(TestImage& image) = 0;
    virtual void Copied() = 0;
    virtual void Downloaded() {}
};

ContentObserver* content_observer{};
u64 upload_version{};

struct TestImage : VideoCommon::ImageBase {
    explicit TestImage(const VideoCommon::NullImageParams& params) : ImageBase(params) {}
    TestImage(auto& runtime, const VideoCommon::ImageInfo& info, GPUVAddr gpu_addr, VAddr cpu_addr)
        : ImageBase(info, gpu_addr, cpu_addr) {
        flags |= runtime.created_image_flags;
        host_level_offset = runtime.created_level_offset;
        host_format = runtime.created_host_format;
        if (host_level_offset != 0) {
            flags |= VideoCommon::ImageFlagBits::TrimmedLevels;
        }
    }
    template <class Copies>
    void DownloadMemory(TestStagingMap& map, const Copies&) {
        if (content_observer) {
            content_observer->Downloaded();
        }
        const auto destination = map.mapped_span.subspan(map.offset);
        if (content.empty()) {
            std::fill(destination.begin(), destination.end(), u8{0x5A});
            return;
        }
        std::copy_n(content.begin(), std::min(content.size(), destination.size()),
                    destination.begin());
    }
    template <class Copies>
    void UploadMemory(TestStagingMap& map, const Copies& copies) {
        content.assign(map.mapped_span.begin(), map.mapped_span.end());
        for (const VideoCommon::BufferImageCopy& copy : copies) {
            level_version[copy.image_subresource.base_level + host_level_offset] = upload_version;
        }
        uploaded_copies.assign(std::begin(copies), std::end(copies));
        if (content_observer) {
            content_observer->Uploaded(*this);
        }
    }
    bool ScaleUp(bool = false) {
        return false;
    }
    bool ScaleDown(bool = false) {
        if (image_view_ids.empty()) {
            ++scale_downs_without_views;
        }
        return std::exchange(scale_down_pending, false);
    }
    bool BindTiles(std::span<const VideoCommon::LevelRect>, std::vector<VideoCommon::LevelRect>&) {
        ++tile_binds;
        return true;
    }
    u32 SparseTileWidth() const noexcept {
        return 64;
    }
    u32 SparseTileHeight() const noexcept {
        return 64;
    }
    s32 SparseTailLevel() const noexcept {
        return 1;
    }
    std::vector<u8> content;
    std::array<u64, VideoCommon::MAX_MIP_LEVELS> level_version{};
    u32 host_format{};
    std::vector<VideoCommon::BufferImageCopy> uploaded_copies;
    u64 allocation_tick{};
    u32 tile_binds{};
    bool scale_down_pending{};
    u32 scale_downs_without_views{};
};

struct TestRuntime {
    VideoCommon::ImageFlagBits created_image_flags{};
    u32 created_level_offset{};
    u32 created_host_format{};
    bool host_formats_compatible{true};
    bool use_opaque_astc{false};
    size_t copied_regions{};
    bool UseOpaqueAstcFormat() const {
        return use_opaque_astc;
    }
    bool CanCopyHostFormats(const TestImage& dst, const TestImage& src) const {
        return host_formats_compatible && dst.host_format == src.host_format;
    }
    TestStagingMap DownloadStagingBuffer(size_t size, bool deferred = false) {
        constexpr size_t overrun_reserve = size_t{1} << 20;
        TestStagingMap map;
        map.bytes.assign(size + overrun_reserve, u8{0});
        map.mapped_span = std::span<u8>{map.bytes}.first(size);
        return map;
    }
    TestStagingMap UploadStagingBuffer(size_t size, bool = false) {
        upload_steps.push_back("staging");
        return DownloadStagingBuffer(size);
    }
    void FreeDeferredStagingBuffer(TestStagingMap&) {}
    void PrepareImageUpload(const TestImage& image) {
        upload_steps.push_back("prepare");
        if (image.gpu_addr == failing_upload) {
            throw std::bad_alloc{};
        }
    }
    std::vector<std::string_view> upload_steps;
    u32 feedback_barriers{};
    void BarrierFeedbackLoop() {
        ++feedback_barriers;
    }
    std::optional<GPUVAddr> failing_upload;
    void Finish() {}
    void FlushDeferredClear() {}
    void InsertUploadMemoryBarrier() {}
    void TransitionImageLayout(TestImage&) {}
    bool CanUploadMSAA() const {
        return false;
    }
    bool HasBrokenTextureViewFormats() const {
        return false;
    }
    bool HasNativeBgr() const {
        return true;
    }
    struct RecordedCopy {
        GPUVAddr dst_addr;
        GPUVAddr src_addr;
        VideoCommon::ImageCopy copy;
    };
    std::vector<RecordedCopy> recorded_copies;
    template <class Copies>
    void CopyImage(TestImage& dst, TestImage& src, const Copies& guest_copies) {
        for (const auto& copy : guest_copies) {
            recorded_copies.push_back({dst.gpu_addr, src.gpu_addr, copy});
        }
        if (!CanCopyHostFormats(dst, src)) {
            return;
        }
        const auto copies = VideoCommon::HostImageCopies(
            guest_copies, src.info, src.host_level_offset, dst.info, dst.host_level_offset);
        for (const auto& copy : copies) {
            dst.level_version[copy.dst_subresource.base_level + dst.host_level_offset] =
                src.level_version[copy.src_subresource.base_level + src.host_level_offset];
        }
        copied_regions += copies.size();
        constexpr size_t texel = 4;
        const auto row_bytes = [](const TestImage& image) { return image.info.size.width * texel; };
        const auto layer_bytes = [&](const TestImage& image) {
            return row_bytes(image) * image.info.size.height;
        };
        dst.content.resize(dst.unswizzled_size_bytes, u8{0x5A});
        for (const auto& copy : copies) {
            for (s32 layer = 0; layer < copy.src_subresource.num_layers; ++layer) {
                const size_t from = static_cast<size_t>(copy.src_subresource.base_layer + layer);
                const size_t to = static_cast<size_t>(copy.dst_subresource.base_layer + layer);
                for (u32 row = 0; row < copy.extent.height; ++row) {
                    const size_t source = from * layer_bytes(src) +
                                          (copy.src_offset.y + row) * row_bytes(src) +
                                          copy.src_offset.x * texel;
                    const size_t target = to * layer_bytes(dst) +
                                          (copy.dst_offset.y + row) * row_bytes(dst) +
                                          copy.dst_offset.x * texel;
                    const size_t bytes = copy.extent.width * texel;
                    if (source + bytes <= src.content.size() && target + bytes <= dst.content.size()) {
                        std::copy_n(src.content.begin() + source, bytes, dst.content.begin() + target);
                    }
                }
            }
        }
        if (content_observer) {
            content_observer->Copied();
        }
    }
    void AccelerateImageUpload(TestImage&, const TestStagingMap&, auto, u32, u32) {}
    void AccelerateImageUploadLayers(TestImage&, const TestStagingMap& map,
                                     std::span<const VideoCommon::SwizzleParameters>,
                                     std::span<const u32> layers) {
        layer_uploads.emplace_back(map.mapped_span.size(), std::vector<u32>(layers.begin(), layers.end()));
    }
    std::vector<std::pair<size_t, std::vector<u32>>> layer_uploads;
    bool ShouldReinterpret(TestImage&, TestImage&) {
        return false;
    }
    void ReinterpretImage(TestImage&, TestImage&, auto) {}
    void ConvertImage(auto*, auto&, auto&) {}
    template <class Copies>
    void CopyImageMSAA(TestImage& dst, TestImage& src, const Copies& copies) {
        CopyImage(dst, src, copies);
    }
};

struct TestImageView : VideoCommon::ImageViewBase {
    TestImageView(TestRuntime&, const VideoCommon::NullImageViewParams& params)
        : ImageViewBase(params) {}
    TestImageView(TestRuntime&, const VideoCommon::ImageInfo& info,
                  const VideoCommon::ImageViewInfo& view_info, GPUVAddr addr)
        : ImageViewBase(info, view_info, addr) {}
    template <class Images>
    TestImageView(TestRuntime&, const VideoCommon::ImageViewInfo& info, VideoCommon::ImageId id,
                  VideoCommon::ImageBase& image, Images&)
        : ImageViewBase(info, image.info, id, image.gpu_addr) {}
};

struct TestSampler {
    TestSampler(TestRuntime&, const Tegra::Texture::TSCEntry&) {}
};

struct Policy {
    using Runtime = TestRuntime;
    using Image = TestImage;
    using ImageAlloc = VideoCommon::ImageAllocBase;
    using ImageView = TestImageView;
    using Sampler = TestSampler;
    struct Framebuffer {
        Framebuffer(auto&&...) {}
    };
    using AsyncBuffer = TestStagingMap;
    struct BufferType {};
    static constexpr bool ENABLE_VALIDATION = false;
    static constexpr bool FRAMEBUFFER_BLITS = false;
    static constexpr bool HAS_EMULATED_COPIES = false;
    static constexpr bool HAS_DEVICE_MEMORY_INFO = false;
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = false;
    static constexpr bool HAS_MSAA_DOWNLOADS = false;
};

using Cache = VideoCommon::TextureCache<Policy>;

VideoCommon::ImageInfo MakeImageInfo() {
    VideoCommon::ImageInfo info{};
    info.type = VideoCommon::ImageType::e2D;
    info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    info.size = {64, 32, 1};
    info.resources = {1, 1};
    info.num_samples = 1;
    return info;
}

template <u64 AddressSpaceBits = 32>
struct BasicFixture {
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    TestRuntime runtime;
    Tegra::MemoryManager memory{system, device, AddressSpaceBits, 1ULL << 31, 16};
    Tegra::MemoryManager other_memory{system, device, 32, 1ULL << 31, 16};
    Cache cache{runtime, device};
    Tegra::Control::ChannelState channel{1};
    Tegra::Control::ChannelState other_channel{2};

    BasicFixture() {
        memory.BindRasterizer(&rasterizer);
        other_memory.BindRasterizer(&rasterizer);
    }

    void CreateChannels() {
        channel.memory_manager = &memory;
        other_channel.memory_manager = &other_memory;
        channel.Init(system, 0);
        other_channel.Init(system, 0);
        cache.CreateChannel(channel);
        cache.CreateChannel(other_channel);
    }
};

using Fixture = BasicFixture<>;

struct LatchingRasterizer : Null::RasterizerNull {
    using RasterizerNull::RasterizerNull;
    void UnmapMemory(DAddr addr, u64 size) override {
        if (hold_first_unmap.exchange(false, std::memory_order_acq_rel)) {
            first_unmap_entered.store(true, std::memory_order_release);
            while (!release_first_unmap.load(std::memory_order_acquire)) {
            }
        }
        cache->UnmapMemory(addr, size);
        ++unmaps;
    }
    void ModifyGPUMemory(size_t as_id, GPUVAddr addr, u64 size) override {
        cache->UnmapGPUMemory(as_id, addr, size);
    }
    Cache* cache{};
    std::atomic<bool> hold_first_unmap{false};
    std::atomic<bool> first_unmap_entered{false};
    std::atomic<bool> release_first_unmap{false};
    std::atomic<int> unmaps{0};
};

}

namespace VideoCommon {

struct TextureCacheTestAccess {
    static void RecordMapping(Cache& cache, Tegra::MemoryManager& memory, ImageBase& image) {
        cache.gpu_memory = &memory;
        cache.RecordMapping(image);
    }

    static ImageId Register(Cache& cache, const ImageInfo& info, GPUVAddr gpu_addr, DAddr cpu_addr) {
        const ImageId image_id = cache.slot_images.insert(cache.runtime, info, gpu_addr, cpu_addr);
        cache.RecordMapping(cache.slot_images[image_id]);
        cache.RegisterImage(image_id);
        return image_id;
    }

    static void Unregister(Cache& cache, ImageId image_id) {
        cache.UnregisterImage(image_id);
    }

    static ImageId RegisterSparse(Cache& cache, const ImageInfo& info, GPUVAddr gpu_addr,
                                  DAddr cpu_addr) {
        const ImageId image_id = cache.slot_images.insert(cache.runtime, info, gpu_addr, cpu_addr);
        cache.slot_images[image_id].flags |= ImageFlagBits::Sparse;
        cache.RecordMapping(cache.slot_images[image_id]);
        cache.RegisterImage(image_id);
        return image_id;
    }

    static bool IsFullClear(Cache& cache, ImageId image_id, u32 slot) {
        ImageBase& image = cache.slot_images[image_id];
        const ImageViewInfo info{ImageViewType::e2D, image.info.format};
        return cache.IsFullClear(cache.slot_image_views.insert(cache.runtime, info, image_id, image,
                                                               cache.slot_images),
                                 slot);
    }

    static void BindDepthTarget(Cache& cache, ImageId image_id, ImageViewId view) {
        cache.render_targets.depth_buffer_id = view;
        cache.rt_depth_image_id = image_id;
        cache.rt_active_mask = 1u << NUM_RT;
    }

    static void CheckFeedbackLoop(Cache& cache, std::span<const ImageViewInOut> views) {
        cache.CheckFeedbackLoop(views);
    }

    static void InvalidateViews(Cache& cache, ImageId image_id) {
        cache.InvalidateScale(cache.slot_images[image_id]);
    }

    static ImageViewId View(Cache& cache, ImageId image_id, ImageViewType type) {
        return cache.FindOrEmplaceImageView(
            image_id, ImageViewInfo{type, cache.slot_images[image_id].info.format});
    }

    static ImageViewId CreateImageView(Cache& cache, const Tegra::Texture::TICEntry& config,
                                       ImageId image_id) {
        return cache.CreateImageViewForImage(config, image_id);
    }

    static void ClearBound(Cache& cache, const std::array<ImageViewId, NUM_RT>& colors,
                           ImageViewId depth, u32 layers) {
        cache.render_targets.color_buffer_ids = colors;
        cache.render_targets.depth_buffer_id = depth;
        cache.maxwell3d->dirty.flags[Dirty::RenderTargets] = false;
        cache.UpdateRenderTargets(true, layers);
    }

    static void MarkUnwrittenSparse(Cache& cache, ImageId image_id) {
        cache.slot_images[image_id].flags |= ImageFlagBits::UnwrittenSparse;
        ++cache.unwritten_sparse_images;
    }

    static bool HasFlag(Cache& cache, ImageId image_id, ImageFlagBits flag) {
        return True(cache.slot_images[image_id].flags & flag);
    }

    static u64 ModificationTick(Cache& cache, ImageId image_id) {
        return cache.slot_images[image_id].modification_tick;
    }

    static void SetModificationTick(Cache& cache, ImageId image_id, u64 tick) {
        cache.slot_images[image_id].modification_tick = tick;
    }

    static u64 AliasModificationTick(Cache& cache, ImageId image_id) {
        return cache.slot_images[image_id].alias_modification_tick;
    }

    static ImageId Join(Cache& cache, const ImageInfo& info, GPUVAddr gpu_addr, DAddr cpu_addr) {
        return cache.JoinImages(info, gpu_addr, cpu_addr);
    }

    static bool IsAstcOpaque(const Cache& cache, ImageId image_id) {
        return cache.slot_images[image_id].info.astc_opaque;
    }

    static u64 AstcOpaqueCount(const Cache& cache) {
        return cache.astc_opaque_images;
    }

    static u64 AstcAlphaCount(const Cache& cache) {
        return cache.astc_alpha_images;
    }

    static size_t AstcAlphaAddrCap() {
        return Cache::MaxAstcAlphaAddrs;
    }

    static size_t AstcAlphaAddrCount(const Cache& cache) {
        return cache.astc_alpha_addrs.size();
    }

    static u8 CurrentUnswizzleFrame(const Cache& cache) {
        return cache.current_unswizzle_frame;
    }

    static void SeedAstcAlphaAddrs(Cache& cache, size_t count) {
        cache.astc_alpha_addrs.clear();
        cache.astc_alpha_addrs.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            cache.astc_alpha_addrs.insert(0x80000000ULL + i * 0x1000ULL);
        }
    }

    static void SetFlag(Cache& cache, ImageId image_id, ImageFlagBits flag) {
        cache.slot_images[image_id].flags |= flag;
    }

    static void ClearFlag(Cache& cache, ImageId image_id, ImageFlagBits flag) {
        cache.slot_images[image_id].flags &= ~flag;
    }

    static bool WriteBack(Cache& cache, ImageId image_id, const std::vector<u8>& data) {
        const ImageBase& image = cache.slot_images[image_id];
        return cache.WriteBackImage(image, FullDownloadCopies(image.info), data);
    }

    static void MarkLayersWritten(Cache& cache, ImageId image_id, DAddr address, size_t size) {
        cache.MarkLayersWritten(cache.slot_images[image_id], address, size);
    }

    static void MarkRangeWritten(Cache& cache, ImageId image_id, DAddr address, size_t size) {
        cache.MarkRangeWritten(cache.slot_images[image_id], address, size);
    }

    static bool MarkPartialRemap(Cache& cache, ImageId image_id, Tegra::MemoryManager& memory,
                                 GPUVAddr address, size_t size) {
        return cache.MarkPartialRemap(cache.slot_images[image_id], memory, address, size);
    }

    static void MarkPageWritten(Cache& cache, ImageId image_id, u32 page) {
        ImageBase& image = cache.slot_images[image_id];
        cache.device_memory.UpdatePagesCachedCount(
            image.cpu_addr + (u64{page} << Core::DEVICE_PAGEBITS), Core::DEVICE_PAGESIZE, -1);
        image.partial_dirty_pages.assign(1, page);
        image.flags |= ImageFlagBits::CpuModified;
    }

    static void Remove(Cache& cache, ImageId image_id) {
        if (True(cache.slot_images[image_id].flags & ImageFlagBits::Tracked)) {
            cache.UntrackImage(cache.slot_images[image_id], image_id);
        }
        cache.UnregisterImage(image_id);
        cache.DeleteImage(image_id);
    }

    static void Prepare(Cache& cache, ImageId image_id) {
        cache.PrepareImage(image_id, false, false);
    }

    static void Refresh(Cache& cache, ImageId image_id) {
        cache.RefreshContents(cache.slot_images[image_id], image_id);
    }

    static void AdvanceFrames(Cache& cache, u64 frames) {
        cache.frame_tick += frames;
    }

    static void LandAsyncDecode(Cache& cache, ImageId image_id, s32 levels) {
        auto decode = std::make_unique<AsyncDecodeContext>();
        decode->image_id = image_id;
        decode->copies.resize(static_cast<size_t>(levels));
        for (s32 level = 0; level < levels; ++level) {
            decode->copies[level].image_subresource.base_level = level;
        }
        decode->complete = true;
        cache.async_decodes.push_back(std::move(decode));
        cache.TickAsyncDecode();
    }

    static void LandAsyncUnswizzle(Cache& cache, ImageId image_id) {
        cache.unswizzle_queue.push_back(
            {.image_id = image_id, .info = cache.slot_images[image_id].info});
        cache.current_unswizzle_frame = 0;
        cache.swizzle_chunk_size = cache.slot_images[image_id].guest_size_bytes;
        cache.swizzle_slices_per_batch = 1;
        cache.TickAsyncUnswizzle();
    }

    static auto& GetImage(Cache& cache, ImageId image_id) {
        return cache.slot_images[image_id];
    }

    static ImageViewId CreateView(Cache& cache, const Tegra::Texture::TICEntry& tic) {
        return cache.CreateImageView(tic);
    }

    static auto& GetView(Cache& cache, ImageViewId view_id) {
        return cache.slot_image_views[view_id];
    }

    static ImageId FindOrInsert(Cache& cache, const ImageInfo& info, GPUVAddr gpu_addr) {
        return cache.FindOrInsertImage(info, gpu_addr);
    }

    static ImageId Find(Cache& cache, const ImageInfo& info, GPUVAddr gpu_addr) {
        return cache.FindImage(info, gpu_addr, RelaxedOptions{});
    }

    static ImageId FindDma(Cache& cache, const ImageInfo& info, GPUVAddr gpu_addr) {
        return cache.FindDMAImage(info, gpu_addr);
    }

    template <typename F>
    static void ForEachRegistered(Cache& cache, F&& visit) {
        for (auto [image_id, image] : cache.slot_images) {
            if (True(image->flags & ImageFlagBits::Registered)) {
                visit(*image);
            }
        }
    }

    static size_t PagedImages(Cache& cache, size_t address_space_index) {
        size_t count{};
        for (const auto& [page, images] : cache.gpu_page_table_storage[address_space_index * 2]) {
            count += images.size();
        }
        return count;
    }

    static void SetCachedImageTableId(Cache& cache, u32 index, bool compute, ImageViewId id) {
        auto& table =
            compute ? cache.channel_state->compute_image_table : cache.channel_state->graphics_image_table;
        table.ids[index] = id.index;
    }

    static ImageViewId InsertAndEraseView(Cache& cache, ImageId image_id) {
        ImageBase& image = cache.slot_images[image_id];
        const ImageViewInfo info{ImageViewType::e2D, image.info.format};
        const ImageViewId id =
            cache.slot_image_views.insert(cache.runtime, info, image_id, image, cache.slot_images);
        cache.slot_image_views.erase(id);
        return id;
    }
};

}

TEST_CASE("Recorded image mappings skip stale translations and keep later segments",
          "[video_core][texture_cache][sparse_segments]") {
    Fixture fixture;
    constexpr GPUVAddr base = 0x200000;
    constexpr size_t page_size = 0x1000;
    constexpr DAddr invalid = DAddr{1} << Tegra::MaxwellDeviceMemoryManager::AS_BITS;
    constexpr DAddr valid = 0x20000;
    fixture.memory.Map(base, invalid, page_size, Tegra::PTEKind::PITCH, false);
    fixture.memory.Map(base + page_size, valid, page_size, Tegra::PTEKind::PITCH, false);

    VideoCommon::ImageBase image{MakeImageInfo(), base, valid};
    REQUIRE(fixture.memory.GetSubmappedRange(base, image.guest_size_bytes).size() == 1);
    REQUIRE_FALSE(fixture.memory.GpuToCpuAddress(base));

    VideoCommon::TextureCacheTestAccess::RecordMapping(fixture.cache, fixture.memory, image);
    CHECK(image.mapping_runs ==
          std::vector<Tegra::GpuMappingRun>{{base + page_size, valid, page_size}});
}

TEST_CASE("An image is linearly backed only by runs that follow its base on both sides",
          "[video_core][texture_cache]") {
    constexpr GPUVAddr gpu = 0x200000;
    constexpr DAddr device = 0x20000;
    constexpr u64 page = 0x1000;
    VideoCommon::ImageBase image{MakeImageInfo(), gpu, device};
    REQUIRE(image.guest_size_bytes == 2 * page);
    const auto backed_by = [&](std::vector<Tegra::GpuMappingRun> runs) {
        image.mapping_runs = std::move(runs);
        return image.IsLinearlyBacked();
    };
    CHECK(backed_by({{gpu, device, 2 * page}}));
    CHECK(backed_by({{gpu, device, page}, {gpu + page, device + page, page}}));
    CHECK_FALSE(backed_by({{gpu, device, page}, {gpu + page, device + 4 * page, page}}));
    CHECK_FALSE(backed_by({{gpu, device, page}, {gpu + 2 * page, device + page, page}}));
    CHECK_FALSE(backed_by({{gpu, device, page}}));
    CHECK_FALSE(backed_by({}));
}

TEST_CASE("Written layers of a large array upload in staging buffers of at most 32 MiB",
          "[video_core][texture_cache]") {
    using namespace Common::Literals;
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    auto info = MakeImageInfo();
    info.size = {2048, 2048, 1};
    info.resources.layers = 5;
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
    const u64 stride = info.layer_stride;
    REQUIRE(stride == 16_MiB);
    constexpr GPUVAddr gpu = 0x10000000;
    constexpr DAddr cpu = 0x1000000;
    f.memory.Map(gpu, cpu, 5 * stride, Tegra::PTEKind::PITCH, false);

    const auto image = Access::Register(f.cache, info, gpu, cpu);
    Access::SetFlag(f.cache, image, ImageFlagBits::AcceleratedUpload);
    Access::ClearFlag(f.cache, image, ImageFlagBits::CpuModified);
    Access::MarkLayersWritten(f.cache, image, cpu, 3 * stride);
    Access::MarkLayersWritten(f.cache, image, cpu + 4 * stride, 0x10);
    Access::Refresh(f.cache, image);

    using Upload = std::pair<size_t, std::vector<u32>>;
    CHECK(f.runtime.layer_uploads ==
          std::vector<Upload>{{32_MiB, {0, 1}}, {32_MiB, {2, 4}}});
}

TEST_CASE("A whole image upload prepares the runtime before taking its staging buffer",
          "[video_core][texture_cache]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    const auto info = MakeImageInfo();
    constexpr GPUVAddr gpu = 0x400000;
    constexpr DAddr cpu = 0x100000;
    f.memory.Map(gpu, cpu, VideoCommon::CalculateGuestSizeInBytes(info), Tegra::PTEKind::PITCH,
                 false);
    const auto image = Access::Register(f.cache, info, gpu, cpu);
    f.runtime.upload_steps.clear();
    Access::Refresh(f.cache, image);
    CHECK(f.runtime.upload_steps == std::vector<std::string_view>{"prepare", "staging"});
}

namespace {

VideoCommon::ImageInfo MakeVolumeInfo() {
    VideoCommon::ImageInfo info{};
    info.type = VideoCommon::ImageType::e3D;
    info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    info.size = {16, 16, 16};
    info.resources = {1, 1};
    info.num_samples = 1;
    info.block = {0, 1, 1};
    return info;
}

Tegra::Engines::Fermi2D::Surface MakeVolumeSurface(GPUVAddr address) {
    using Tegra::Engines::Fermi2D;
    Fermi2D::Surface surface{};
    surface.format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
    surface.linear = Fermi2D::MemoryLayout::BlockLinear;
    surface.depth = 16;
    surface.width = 16;
    surface.height = 16;
    surface.addr_upper = static_cast<u32>(address >> 32);
    surface.addr_lower = static_cast<u32>(address);
    return surface;
}

Tegra::Engines::Fermi2D::Config MakeWholeSliceCopy() {
    Tegra::Engines::Fermi2D::Config copy{};
    copy.dst_x1 = 16;
    copy.dst_y1 = 16;
    copy.src_x1 = 16;
    copy.src_y1 = 16;
    return copy;
}

}

TEST_CASE("A 2D copy between block linear volumes copies the slice the address names",
          "[video_core][texture_cache][volume_blit]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    const auto info = MakeVolumeInfo();
    const auto size = VideoCommon::CalculateGuestSizeInBytes(info);
    constexpr GPUVAddr src_gpu = 0x400000;
    constexpr GPUVAddr dst_gpu = 0x800000;
    f.memory.Map(src_gpu, 0x100000, size, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, 0x300000, size, Tegra::PTEKind::PITCH, false);
    const auto src = Access::Register(f.cache, info, src_gpu, 0x100000);
    const auto dst = Access::Register(f.cache, info, dst_gpu, 0x300000);
    const auto src_offsets = Access::GetImage(f.cache, src).slice_offsets;
    const auto dst_offsets = Access::GetImage(f.cache, dst).slice_offsets;
    REQUIRE(src_offsets.size() == 16);
    REQUIRE(dst_offsets.size() == 16);

    for (const auto [from, to] : {std::pair{0u, 15u}, std::pair{5u, 2u}, std::pair{15u, 0u}}) {
        f.runtime.recorded_copies.clear();
        const auto surface_src = MakeVolumeSurface(src_gpu + src_offsets[from]);
        const auto surface_dst = MakeVolumeSurface(dst_gpu + dst_offsets[to]);
        REQUIRE(f.cache.CopyVolumeSlice(surface_dst, surface_src, MakeWholeSliceCopy()));
        REQUIRE(f.runtime.recorded_copies.size() == 1);
        const auto& recorded = f.runtime.recorded_copies.front();
        CHECK(recorded.src_addr == src_gpu);
        CHECK(recorded.dst_addr == dst_gpu);
        CHECK(recorded.copy.src_offset.z == static_cast<s32>(from));
        CHECK(recorded.copy.dst_offset.z == static_cast<s32>(to));
        CHECK(recorded.copy.extent.width == 16);
        CHECK(recorded.copy.extent.height == 16);
        CHECK(recorded.copy.extent.depth == 1);
    }
}

TEST_CASE("A 2D copy of a volume falls back unless both slices are cached whole",
          "[video_core][texture_cache][volume_blit]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    const auto info = MakeVolumeInfo();
    const auto size = VideoCommon::CalculateGuestSizeInBytes(info);
    constexpr GPUVAddr src_gpu = 0x400000;
    constexpr GPUVAddr dst_gpu = 0x800000;
    f.memory.Map(src_gpu, 0x100000, size, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, 0x300000, size, Tegra::PTEKind::PITCH, false);
    const auto src = Access::Register(f.cache, info, src_gpu, 0x100000);
    const auto src_offsets = Access::GetImage(f.cache, src).slice_offsets;
    const auto surface_src = MakeVolumeSurface(src_gpu + src_offsets[3]);
    const auto surface_dst = MakeVolumeSurface(dst_gpu + src_offsets[4]);

    CHECK_FALSE(f.cache.CopyVolumeSlice(surface_dst, surface_src, MakeWholeSliceCopy()));

    const auto dst = Access::Register(f.cache, info, dst_gpu, 0x300000);
    REQUIRE(Access::GetImage(f.cache, dst).slice_offsets == src_offsets);
    auto partial = MakeWholeSliceCopy();
    partial.src_x0 = 1;
    CHECK_FALSE(f.cache.CopyVolumeSlice(surface_dst, surface_src, partial));
    auto flat_src = surface_src;
    flat_src.depth = 1;
    CHECK_FALSE(f.cache.CopyVolumeSlice(surface_dst, flat_src, MakeWholeSliceCopy()));
    auto other_format = surface_dst;
    other_format.format = Tegra::RenderTargetFormat::A8R8G8B8_UNORM;
    CHECK_FALSE(f.cache.CopyVolumeSlice(other_format, surface_src, MakeWholeSliceCopy()));
    CHECK(f.runtime.recorded_copies.empty());
    CHECK(f.cache.CopyVolumeSlice(surface_dst, surface_src, MakeWholeSliceCopy()));
    CHECK(f.runtime.recorded_copies.size() == 1);
}

TEST_CASE("A 2D copy of a volume leaves rescaled, trimmed and unwritten sparse images to the generic path",
          "[video_core][texture_cache][volume_blit]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    const auto info = MakeVolumeInfo();
    const auto size = VideoCommon::CalculateGuestSizeInBytes(info);
    constexpr GPUVAddr src_gpu = 0x400000;
    constexpr GPUVAddr dst_gpu = 0x800000;
    f.memory.Map(src_gpu, 0x100000, size, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, 0x300000, size, Tegra::PTEKind::PITCH, false);
    const auto src = Access::Register(f.cache, info, src_gpu, 0x100000);
    const auto dst = Access::Register(f.cache, info, dst_gpu, 0x300000);
    const auto offsets = Access::GetImage(f.cache, src).slice_offsets;
    const auto surface_src = MakeVolumeSurface(src_gpu + offsets[1]);
    const auto surface_dst = MakeVolumeSurface(dst_gpu + offsets[2]);
    const auto copy_recorded = [&] {
        f.runtime.recorded_copies.clear();
        return f.cache.CopyVolumeSlice(surface_dst, surface_src, MakeWholeSliceCopy());
    };
    REQUIRE(copy_recorded());

    for (const ImageFlagBits flag : {ImageFlagBits::Rescaled, ImageFlagBits::UnwrittenSparse}) {
        for (const auto image : {src, dst}) {
            Access::SetFlag(f.cache, image, flag);
            CHECK_FALSE(copy_recorded());
            CHECK(f.runtime.recorded_copies.empty());
            Access::ClearFlag(f.cache, image, flag);
        }
    }
    Access::SetFlag(f.cache, dst, ImageFlagBits::UnwrittenSparse);
    Access::SetFlag(f.cache, dst, ImageFlagBits::Remapped);
    CHECK(copy_recorded());
    Access::ClearFlag(f.cache, dst, ImageFlagBits::UnwrittenSparse);
    Access::ClearFlag(f.cache, dst, ImageFlagBits::Remapped);

    for (const auto image : {src, dst}) {
        Access::GetImage(f.cache, image).host_level_offset = 1;
        CHECK_FALSE(copy_recorded());
        CHECK(f.runtime.recorded_copies.empty());
        Access::GetImage(f.cache, image).host_level_offset = 0;
    }
    CHECK(copy_recorded());
}

TEST_CASE("A failed upload waits 60 frames for itself without holding back other images",
          "[video_core][texture_cache]") {
    using namespace Common::Literals;
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    const auto small_info = MakeImageInfo();
    auto large_info = MakeImageInfo();
    large_info.size = {2048, 2048, 1};
    large_info.resources.layers = 5;
    large_info.layer_stride = VideoCommon::CalculateLayerStride(large_info);
    large_info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(large_info);
    constexpr GPUVAddr small_gpu = 0x400000;
    constexpr DAddr small_cpu = 0x100000;
    constexpr GPUVAddr large_gpu = 0x10000000;
    constexpr DAddr large_cpu = 0x1000000;
    f.memory.Map(small_gpu, small_cpu, VideoCommon::CalculateGuestSizeInBytes(small_info),
                 Tegra::PTEKind::PITCH, false);
    f.memory.Map(large_gpu, large_cpu, VideoCommon::CalculateGuestSizeInBytes(large_info),
                 Tegra::PTEKind::PITCH, false);
    const auto small = Access::Register(f.cache, small_info, small_gpu, small_cpu);
    const auto large = Access::Register(f.cache, large_info, large_gpu, large_cpu);
    REQUIRE(Access::GetImage(f.cache, large).guest_size_bytes >= 64_MiB);

    f.runtime.failing_upload = small_gpu;
    Access::Refresh(f.cache, small);
    REQUIRE(Access::HasFlag(f.cache, small, ImageFlagBits::CpuModified));

    f.runtime.upload_steps.clear();
    Access::AdvanceFrames(f.cache, 59);
    Access::Refresh(f.cache, small);
    CHECK(f.runtime.upload_steps.empty());
    Access::Refresh(f.cache, large);
    CHECK_FALSE(Access::HasFlag(f.cache, large, ImageFlagBits::CpuModified));

    f.runtime.failing_upload.reset();
    Access::AdvanceFrames(f.cache, 1);
    Access::Refresh(f.cache, small);
    CHECK_FALSE(Access::HasFlag(f.cache, small, ImageFlagBits::CpuModified));
}

TEST_CASE("CPU writes mark the layers and ranges of the device run they hit",
          "[video_core][texture_cache]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    auto info = MakeImageInfo();
    info.resources.layers = 3;
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
    const u64 stride = info.layer_stride;
    constexpr GPUVAddr gpu = 0x400000;
    constexpr DAddr first = 0x100000, rest = 0x300000;
    f.memory.Map(gpu, first, stride, Tegra::PTEKind::PITCH, false);
    f.memory.Map(gpu + stride, rest, 2 * stride, Tegra::PTEKind::PITCH, false);

    const auto layered = Access::Register(f.cache, info, gpu, first);
    Access::ClearFlag(f.cache, layered, ImageFlagBits::CpuModified);
    Access::MarkLayersWritten(f.cache, layered, rest + stride, 0x10);
    CHECK(Access::GetImage(f.cache, layered).dirty_layers == std::vector<u64>{0b100});

    const auto flat = Access::Register(f.cache, MakeImageInfo(), gpu, first);
    REQUIRE(Access::GetImage(f.cache, flat).info.layer_stride == 0);
    REQUIRE(Access::GetImage(f.cache, flat).guest_size_bytes > 0);
    Access::ClearFlag(f.cache, flat, ImageFlagBits::CpuModified);
    Access::MarkLayersWritten(f.cache, flat, first, 0x10);
    CHECK(Access::HasFlag(f.cache, flat, ImageFlagBits::CpuModified));
    CHECK(Access::GetImage(f.cache, flat).dirty_layers == std::vector<u64>{0});

    const auto ranged = Access::Register(f.cache, info, gpu, first);
    Access::ClearFlag(f.cache, ranged, ImageFlagBits::CpuModified);
    Access::MarkRangeWritten(f.cache, ranged, first + 2 * stride, 0x100);
    CHECK_FALSE(Access::HasFlag(f.cache, ranged, ImageFlagBits::CpuModified));
    Access::MarkRangeWritten(f.cache, ranged, rest + 0x100, 0x200);
    CHECK(Access::HasFlag(f.cache, ranged, ImageFlagBits::CpuModified));
    CHECK(Access::GetImage(f.cache, ranged).dirty_ranges ==
          decltype(Access::GetImage(f.cache, ranged).dirty_ranges){{stride + 0x100, 0x200}});
}

TEST_CASE("A partial remap is tracked only for large linearly backed images",
          "[video_core][texture_cache]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    auto info = MakeImageInfo();
    info.size = {2048, 2304, 1};
    constexpr u64 MiB = 1ULL << 20;
    constexpr GPUVAddr linear_gpu = 0x10000000, split_gpu = 0x20000000;
    constexpr DAddr linear_dev = 0x10000000, split_dev = 0x30000000;
    constexpr u64 size = 18 * MiB;
    f.memory.Map(linear_gpu, linear_dev, size, Tegra::PTEKind::PITCH, false);
    f.memory.Map(split_gpu, split_dev, MiB, Tegra::PTEKind::PITCH, false);
    f.memory.Map(split_gpu + MiB, split_dev + 2 * size, size - MiB, Tegra::PTEKind::PITCH, false);

    const auto linear = Access::Register(f.cache, info, linear_gpu, linear_dev);
    REQUIRE(Access::GetImage(f.cache, linear).guest_size_bytes == size);
    Access::ClearFlag(f.cache, linear, ImageFlagBits::CpuModified);
    CHECK(Access::MarkPartialRemap(f.cache, linear, f.memory, linear_gpu + MiB, MiB));
    CHECK(Access::GetImage(f.cache, linear).partial_remapped ==
          decltype(Access::GetImage(f.cache, linear).partial_remapped){{MiB, 2 * MiB}});

    const auto split = Access::Register(f.cache, info, split_gpu, split_dev);
    Access::ClearFlag(f.cache, split, ImageFlagBits::CpuModified);
    CHECK_FALSE(Access::MarkPartialRemap(f.cache, split, f.memory, split_gpu + MiB, MiB));
}

TEST_CASE("UnregisterImage clears the page table of the address space the image was registered in",
          "[video_core][texture_cache][address_space]") {
    Fixture fixture;
    fixture.CreateChannels();
    constexpr GPUVAddr gpu_addr = 0x200000;
    constexpr DAddr cpu_addr = 0x20000;

    fixture.cache.BindToChannel(2);
    const auto image_id =
        VideoCommon::TextureCacheTestAccess::Register(fixture.cache, MakeImageInfo(), gpu_addr, cpu_addr);
    REQUIRE(VideoCommon::TextureCacheTestAccess::PagedImages(fixture.cache, 1) == 1);

    fixture.cache.BindToChannel(1);
    VideoCommon::TextureCacheTestAccess::Unregister(fixture.cache, image_id);
    CHECK(VideoCommon::TextureCacheTestAccess::PagedImages(fixture.cache, 0) == 0);
    CHECK(VideoCommon::TextureCacheTestAccess::PagedImages(fixture.cache, 1) == 0);
}

TEST_CASE("WriteBackImage writes through the memory manager of the image's own address space",
          "[video_core][texture_cache][address_space]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, extent = 0x20000;
    constexpr DAddr first_device = 0x100000, second_device = 0x110000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager device(system.DeviceMemory());
    const auto asid = device.RegisterProcess(&cpu);
    device.Map(first_device, guest, 0x10000, asid);
    device.Map(second_device, guest + 0x10000, 0x10000, asid);
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    TestRuntime runtime;
    Cache cache{runtime, device};

    const auto first = std::make_shared<Tegra::MemoryManager>(system, device);
    auto second = std::make_shared<Tegra::MemoryManager>(system, device);
    first->BindRasterizer(&rasterizer);
    second->BindRasterizer(&rasterizer);
    constexpr GPUVAddr gpu_addr = 0x400000;
    first->Map(gpu_addr, first_device, 0x10000, Tegra::PTEKind::PITCH, false);
    second->Map(gpu_addr, second_device, 0x10000, Tegra::PTEKind::PITCH, false);
    Tegra::Control::ChannelState first_channel{1};
    Tegra::Control::ChannelState second_channel{2};
    first_channel.memory_manager = first.get();
    second_channel.memory_manager = second.get();
    first_channel.Init(system, 0);
    second_channel.Init(system, 0);
    cache.CreateChannel(first_channel);
    cache.CreateChannel(second_channel);

    cache.BindToChannel(2);
    const auto image_id = VideoCommon::TextureCacheTestAccess::Register(
        cache, MakeImageInfo(), gpu_addr, second_device);
    cache.BindToChannel(1);

    const auto data_of = [](u8 value) { return std::vector<u8>(64 * 32 * 4, value); };
    const auto contains = [&](DAddr address, u8 value) {
        std::vector<u8> bytes(64 * 32 * 4);
        device.ReadBlockUnsafe(address, bytes.data(), bytes.size());
        return std::ranges::find(bytes, value) != bytes.end();
    };
    CHECK(VideoCommon::TextureCacheTestAccess::WriteBack(cache, image_id, data_of(0xAB)));
    CHECK(contains(second_device, 0xAB));
    CHECK_FALSE(contains(first_device, 0xAB));

    SECTION("a direct remap can publish PTEs while the cache callback waits") {
        struct ParkedModify : Null::RasterizerNull {
            using RasterizerNull::RasterizerNull;
            void ModifyGPUMemory(size_t, GPUVAddr, u64) override {
                entered.set_value();
                release.get_future().wait();
            }
            std::promise<void> entered;
            std::promise<void> release;
        } parked{gpu};
        second->BindRasterizer(&parked);
        auto entered = parked.entered.get_future();
        std::jthread writer([&] {
            second->Map(gpu_addr + 0x1000, first_device, 0x1000, Tegra::PTEKind::PITCH, false);
        });
        SCOPE_EXIT { parked.release.set_value(); };
        REQUIRE(entered.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
        const auto sentinel = data_of(0x7E);
        device.WriteBlockUnsafe(first_device, sentinel.data(), sentinel.size());
        CHECK_FALSE(VideoCommon::TextureCacheTestAccess::WriteBack(cache, image_id, data_of(0xDC)));
        std::vector<u8> actual(sentinel.size());
        device.ReadBlockUnsafe(first_device, actual.data(), actual.size());
        CHECK(actual == sentinel);
    }

    SECTION("sparse writeback checks the registered position of each device run") {
        second->Unmap(gpu_addr, 0x10000);
        second->Map(gpu_addr + 0x1000, second_device, 0x1000, Tegra::PTEKind::PITCH, false);
        cache.BindToChannel(2);
        const auto sparse = VideoCommon::TextureCacheTestAccess::RegisterSparse(
            cache, MakeImageInfo(), gpu_addr, second_device);
        REQUIRE(VideoCommon::TextureCacheTestAccess::WriteBack(cache, sparse, data_of(0x7A)));
        CHECK(contains(second_device, 0x7A));
        second->Unmap(gpu_addr + 0x1000, 0x1000);
        second->Map(gpu_addr, second_device, 0x1000, Tegra::PTEKind::PITCH, false);
        CHECK_FALSE(VideoCommon::TextureCacheTestAccess::WriteBack(cache, sparse, data_of(0xEF)));
        CHECK_FALSE(contains(second_device, 0xEF));
    }

    SECTION("an image on two separate device pages writes back both pages") {
        second->Unmap(gpu_addr, 0x10000);
        second->Map(gpu_addr, second_device, 0x1000, Tegra::PTEKind::PITCH, false);
        second->Map(gpu_addr + 0x1000, first_device + 0x4000, 0x1000, Tegra::PTEKind::PITCH,
                    false);
        cache.BindToChannel(2);
        const auto split = VideoCommon::TextureCacheTestAccess::Register(
            cache, MakeImageInfo(), gpu_addr, second_device);
        REQUIRE(VideoCommon::TextureCacheTestAccess::WriteBack(cache, split, data_of(0x5D)));
        CHECK(contains(second_device, 0x5D));
        CHECK(contains(first_device + 0x4000, 0x5D));
    }

    SECTION("another address space can write back the same complete backing") {
        second.reset();
        CHECK_FALSE(VideoCommon::TextureCacheTestAccess::WriteBack(cache, image_id, data_of(0xEF)));
        CHECK_FALSE(contains(second_device, 0xEF));
        CHECK_FALSE(contains(first_device, 0xEF));

        first->Unmap(gpu_addr, 0x10000);
        first->Map(gpu_addr, second_device, 0x10000, Tegra::PTEKind::PITCH, false);
        CHECK(VideoCommon::TextureCacheTestAccess::WriteBack(cache, image_id, data_of(0xCD)));
        CHECK(contains(second_device, 0xCD));
        CHECK_FALSE(contains(first_device, 0xCD));
    }
}

TEST_CASE("TextureCache: an image with trimmed levels uploads each layer's remaining mip chain",
          "[video_core][texture_cache][trimmed_levels]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, extent = 0x80000;
    constexpr DAddr device_addr = 0x100000;
    constexpr GPUVAddr gpu_addr = 0x400000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager device(system.DeviceMemory());
    device.Map(device_addr, guest, extent, device.RegisterProcess(&cpu));
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    TestRuntime runtime;
    Cache cache{runtime, device};
    const auto gmmu = std::make_shared<Tegra::MemoryManager>(system, device);
    gmmu->BindRasterizer(&rasterizer);
    gmmu->Map(gpu_addr, device_addr, extent, Tegra::PTEKind::PITCH, false);
    Tegra::Control::ChannelState channel{1};
    channel.memory_manager = gmmu.get();
    channel.Init(system, 0);
    cache.CreateChannel(channel);
    cache.BindToChannel(1);

    auto info = MakeImageInfo();
    info.format = VideoCore::Surface::PixelFormat::BC1_RGBA_UNORM;
    info.size = {256, 256, 1};
    info.block = {0, 2, 0};
    info.resources = {7, 3};
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    std::vector<u8> guest_bytes(size_t{info.layer_stride} * info.resources.layers);
    REQUIRE(guest_bytes.size() <= extent);
    std::mt19937 rng{170};
    std::ranges::generate(guest_bytes, [&] { return static_cast<u8>(rng()); });
    device.WriteBlockUnsafe(device_addr, guest_bytes.data(), guest_bytes.size());
    std::vector<u8> whole(VideoCommon::CalculateUnswizzledSizeBytes(info));
    const auto whole_copies =
        VideoCommon::UnswizzleImage(*gmmu, gpu_addr, info, guest_bytes, whole);

    const auto image_id = Access::Register(cache, info, gpu_addr, device_addr);
    auto& image = Access::GetImage(cache, image_id);
    const s32 first_level = GENERATE(2, 5);
    const size_t host_levels = static_cast<size_t>(info.resources.levels - first_level);
    image.host_level_offset = static_cast<u32>(first_level);
    image.flags |= VideoCommon::ImageFlagBits::TrimmedLevels | VideoCommon::ImageFlagBits::CpuModified;
    Access::Refresh(cache, image_id);

    const size_t tail_offset = whole_copies[first_level].buffer_offset;
    CHECK(image.content == std::vector<u8>(whole.begin() + tail_offset, whole.end()));
    REQUIRE(image.uploaded_copies.size() == host_levels);
    for (size_t level = 0; level < host_levels; ++level) {
        const auto& copy = image.uploaded_copies[level];
        const auto& guest_copy = whole_copies[level + first_level];
        CHECK(copy.image_subresource.base_level == static_cast<s32>(level));
        CHECK(copy.image_subresource.num_layers == 3);
        CHECK(copy.buffer_offset == guest_copy.buffer_offset - tail_offset);
        CHECK(copy.image_extent.width == guest_copy.image_extent.width);
        CHECK(copy.image_extent.height == guest_copy.image_extent.height);
    }
}

namespace {

class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return nullptr;
    }
    bool IsShown() const override {
        return true;
    }
};

struct QueuingRasterizer final : Null::RasterizerNull {
    using RasterizerNull::RasterizerNull;
    bool OnCPUWrite(DAddr addr, u64 size) override {
        writes.emplace_back(addr, size);
        return false;
    }
    std::vector<std::pair<DAddr, u64>> writes;
};

class QueuingRenderer final : public VideoCore::RendererBase {
public:
    QueuingRenderer(Core::Frontend::EmuWindow& window, Tegra::GPU& gpu)
        : RendererBase(window, nullptr), rasterizer{gpu} {}
    void Composite(std::span<const Tegra::FramebufferConfig>) override {}
    std::vector<u8> GetAppletCaptureBuffer() override {
        return {};
    }
    VideoCore::RasterizerInterface* ReadRasterizer() override {
        return &rasterizer;
    }
    std::string GetDeviceVendor() const override {
        return "Null";
    }
    QueuingRasterizer rasterizer;
};

}

TEST_CASE("TextureCache: a CPU store landing after a partial upload read its page reaches the image",
          "[video_core][texture_cache][partial_upload]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    constexpr u64 MiB = 1ULL << 20;
    constexpr u64 size = 18 * MiB;
    constexpr u64 guest = 0x40000000;
    constexpr GPUVAddr gpu_addr = 0x10000000;
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    system.InitializeHost1x();
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(39, Core::Memory::YUZU_PAGEBITS);
    auto& cpu = process.GetMemory();
    cpu.SetCurrentPageTable(process);
    cpu.SetGPUDirtyManagers(system.GetGPUDirtyMemoryManager());
    system.DeviceMemory().buffer.ClearBackingRegion(0x4000000, size, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, size,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + 0x4000000},
                        Common::MemoryPermission::ReadWrite, false);
    auto& device = system.Host1x().MemoryManager();
    const auto asid = device.RegisterProcess(&cpu);
    const DAddr base = device.Allocate(size);
    device.Map(base, guest, size, asid);
    SCOPE_EXIT {
        device.Unmap(base, size);
        device.Free(base, size);
        device.UnregisterProcess(asid);
    };

    HeadlessWindow window;
    auto& gpu = system.EmplaceGPUForTest();
    auto renderer = std::make_unique<QueuingRenderer>(window, gpu);
    auto& rasterizer = renderer->rasterizer;
    gpu.BindRenderer(std::move(renderer));
    const auto gmmu = std::make_shared<Tegra::MemoryManager>(system, device);
    gmmu->BindRasterizer(&rasterizer);
    gmmu->Map(gpu_addr, base, size, Tegra::PTEKind::PITCH, false);
    Tegra::Control::ChannelState channel{1};
    channel.memory_manager = gmmu.get();
    channel.Init(system, 0);

    struct StoreAfterRead : ContentObserver {
        void Uploaded(TestImage& image) override {
            uploaded.push_back(image.content);
            if (store) {
                std::exchange(store, nullptr)();
            }
        }
        void Copied() override {}
        std::function<void()> store;
        std::vector<std::vector<u8>> uploaded;
    } observer;
    content_observer = &observer;
    SCOPE_EXIT {
        content_observer = nullptr;
    };
    const auto holds = [](const std::vector<u8>& bytes, u8 value) {
        return std::ranges::find(bytes, value) != bytes.end();
    };

    TestRuntime runtime;
    Cache cache{runtime, device};
    cache.CreateChannel(channel);
    cache.BindToChannel(1);
    std::function<void(PAddr, size_t)> collected = [&](PAddr addr, size_t bytes) {
        rasterizer.writes.emplace_back(addr, bytes);
    };
    const auto deliver_reports = [&] {
        system.GatherGPUDirtyMemory(collected);
        for (const auto& [addr, bytes] : std::exchange(rasterizer.writes, {})) {
            cache.WriteMemory(addr, bytes);
        }
    };

    auto info = MakeImageInfo();
    info.size = {2048, 2304, 1};
    const auto image_id = Access::Register(cache, info, gpu_addr, base);
    REQUIRE(Access::GetImage(cache, image_id).guest_size_bytes == size);
    Access::Refresh(cache, image_id);
    REQUIRE(Access::HasFlag(cache, image_id, ImageFlagBits::Tracked));
    REQUIRE(table.entries[(guest + MiB) >> Core::Memory::YUZU_PAGEBITS].Type() ==
            Common::PageType::RasterizerCachedMemory);

    cpu.Write32(Common::ProcessAddress{guest + MiB}, 0x11111111);
    deliver_reports();
    REQUIRE_FALSE(Access::GetImage(cache, image_id).partial_dirty_pages.empty());

    using Store = Core::Memory::Memory::TestStore;
    const auto paused_store = GENERATE(as<std::optional<Store>>{}, std::nullopt, Store::Write32,
                                       Store::WriteBlock, Store::WriteExclusive32);
    INFO("paused store kind " << (paused_store ? static_cast<int>(*paused_store) : -1));
    const Common::ProcessAddress straddling{paused_store == Store::WriteBlock ? guest + MiB - 2
                                                                              : guest + MiB + 4};
    if (paused_store) {
        REQUIRE(cpu.StoreForTest(*paused_store, straddling, 0x22223333,
                                 [&] { Access::Refresh(cache, image_id); }));
    } else {
        observer.store = [&] { cpu.Write32(straddling, 0x22222222); };
        Access::Refresh(cache, image_id);
    }
    REQUIRE(observer.uploaded.size() == 2);
    REQUIRE(observer.uploaded.back().size() < size);
    REQUIRE(holds(observer.uploaded.back(), 0x11));
    REQUIRE_FALSE(holds(observer.uploaded.back(), 0x22));

    deliver_reports();
    CHECK(Access::HasFlag(cache, image_id, ImageFlagBits::CpuModified));
    Access::Refresh(cache, image_id);
    REQUIRE(observer.uploaded.size() == 3);
    CHECK(holds(observer.uploaded.back(), 0x22));
}

TEST_CASE("IsFullClear needs the render area to reach the whole image",
          "[video_core][texture_cache][clear]") {
    Fixture fixture;
    fixture.CreateChannels();
    fixture.cache.BindToChannel(1);
    const auto image_id = VideoCommon::TextureCacheTestAccess::Register(
        fixture.cache, MakeImageInfo(), 0x200000, 0x20000);
    auto& regs = fixture.channel.payload->maxwell_3d.regs;
    regs.clear_control.use_scissor.Assign(0);
    regs.surface_clip.width.Assign(64);
    regs.surface_clip.height.Assign(32);
    regs.rt_control.count.Assign(1);
    regs.rt[0].address_low = 0x200000;
    regs.clear_surface.raw = 0;
    regs.clear_surface.R.Assign(1);
    regs.clear_surface.G.Assign(1);
    regs.clear_surface.B.Assign(1);
    regs.clear_surface.A.Assign(1);
    CHECK(VideoCommon::TextureCacheTestAccess::IsFullClear(fixture.cache, image_id, 0));

    regs.surface_clip.width.Assign(32);
    regs.surface_clip.height.Assign(16);
    CHECK_FALSE(VideoCommon::TextureCacheTestAccess::IsFullClear(fixture.cache, image_id, 0));
    regs.surface_clip.width.Assign(32);
    regs.surface_clip.height.Assign(32);
    CHECK_FALSE(VideoCommon::TextureCacheTestAccess::IsFullClear(fixture.cache, image_id, 0));
    regs.surface_clip.width.Assign(64);
    regs.surface_clip.height.Assign(16);
    CHECK_FALSE(VideoCommon::TextureCacheTestAccess::IsFullClear(fixture.cache, image_id, 0));
}

TEST_CASE("TextureCache: sampling the depth target after a draw that didn't gets a barrier",
          "[video_core][texture_cache][feedback_loop]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    const bool previous_barriers = Settings::values.barrier_feedback_loops.GetValue();
    Settings::values.barrier_feedback_loops.SetValue(true);
    SCOPE_EXIT {
        Settings::values.barrier_feedback_loops.SetValue(previous_barriers);
    };
    Fixture fixture;
    fixture.CreateChannels();
    fixture.cache.BindToChannel(1);
    const auto image_id = Access::Register(fixture.cache, MakeImageInfo(), 0x200000, 0x20000);
    const auto target = Access::View(fixture.cache, image_id, VideoCommon::ImageViewType::e2D);
    const auto sampled = Access::View(fixture.cache, image_id, VideoCommon::ImageViewType::e2DArray);
    REQUIRE(target != sampled);
    Access::BindDepthTarget(fixture.cache, image_id, target);
    Access::CheckFeedbackLoop(fixture.cache, {});
    CHECK(fixture.runtime.feedback_barriers == 0);
    const std::array<VideoCommon::ImageViewInOut, 1> views{{{.id = sampled}}};
    Access::CheckFeedbackLoop(fixture.cache, views);
    CHECK(fixture.runtime.feedback_barriers == 1);
    Access::CheckFeedbackLoop(fixture.cache, views);
    CHECK(fixture.runtime.feedback_barriers == 2);
    Access::CheckFeedbackLoop(fixture.cache, {});
    CHECK(fixture.runtime.feedback_barriers == 2);
}

TEST_CASE("TextureCache: a view id reused after its view was freed gets a fresh feedback answer",
          "[video_core][texture_cache][feedback_loop]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    const bool previous_barriers = Settings::values.barrier_feedback_loops.GetValue();
    Settings::values.barrier_feedback_loops.SetValue(true);
    SCOPE_EXIT {
        Settings::values.barrier_feedback_loops.SetValue(previous_barriers);
    };
    Fixture fixture;
    fixture.CreateChannels();
    fixture.cache.BindToChannel(1);
    const auto image_id = Access::Register(fixture.cache, MakeImageInfo(), 0x200000, 0x20000);
    const auto target = Access::View(fixture.cache, image_id, VideoCommon::ImageViewType::e2D);
    const auto other = Access::Register(fixture.cache, MakeImageInfo(), 0x300000, 0x30000);
    const auto old_sample = Access::View(fixture.cache, other, VideoCommon::ImageViewType::e2D);
    Access::BindDepthTarget(fixture.cache, image_id, target);
    std::array<VideoCommon::ImageViewInOut, 1> draw{{{.id = old_sample}}};
    Access::CheckFeedbackLoop(fixture.cache, draw);
    REQUIRE(fixture.runtime.feedback_barriers == 0);
    Access::InvalidateViews(fixture.cache, other);
    const auto alias = Access::View(fixture.cache, image_id, VideoCommon::ImageViewType::e2DArray);
    REQUIRE(alias == old_sample);
    draw[0].id = alias;
    Access::CheckFeedbackLoop(fixture.cache, draw);
    CHECK(fixture.runtime.feedback_barriers == 1);
}

TEST_CASE("TextureCache: a clear drops the guest data only of the targets it writes",
          "[video_core][texture_cache][clear]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageViewType;
    struct UploadRecorder : ContentObserver {
        void Uploaded(TestImage& image) override {
            uploads.insert(image.gpu_addr);
        }
        void Copied() override {}
        std::multiset<GPUVAddr> uploads;
    } recorder;
    content_observer = &recorder;
    SCOPE_EXIT {
        content_observer = nullptr;
    };
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr color0 = 0x200000, color1 = 0x210000, depth = 0x220000, volume = 0x230000;
    f.memory.Map(color0, 0x100000, 0x40000, Tegra::PTEKind::PITCH, false);
    auto& regs = f.channel.payload->maxwell_3d.regs;
    regs.clear_control.use_scissor.Assign(0);
    regs.surface_clip.width.Assign(64);
    regs.surface_clip.height.Assign(32);
    regs.rt_control.count.Assign(2);
    regs.rt_control.target0.Assign(0);
    regs.rt_control.target1.Assign(1);
    regs.rt[0].address_low = static_cast<u32>(color0);
    regs.rt[1].address_low = static_cast<u32>(color1);
    regs.zeta_enable = 1;
    regs.zeta.address_low = static_cast<u32>(depth);
    regs.stencil_front_mask = 0xFF;
    regs.clear_surface.raw = 0;
    regs.clear_surface.R.Assign(1);
    regs.clear_surface.G.Assign(1);
    regs.clear_surface.B.Assign(1);
    regs.clear_surface.A.Assign(1);

    auto depth_info = MakeImageInfo();
    depth_info.format = VideoCore::Surface::PixelFormat::D32_FLOAT;
    const auto register_view = [&](const VideoCommon::ImageInfo& info, GPUVAddr gpu_addr,
                                   ImageViewType type) {
        const auto id = Access::Register(f.cache, info, gpu_addr, 0x100000 + (gpu_addr - color0));
        return Access::View(f.cache, id, type);
    };
    const auto color0_view = register_view(MakeImageInfo(), color0, ImageViewType::e2D);
    const auto color1_view = register_view(MakeImageInfo(), color1, ImageViewType::e2D);
    const auto depth_view = register_view(depth_info, depth, ImageViewType::e2D);
    const auto clear = [&](u32 layers = 1) {
        Access::ClearBound(f.cache, {color0_view, color1_view}, depth_view, layers);
        return recorder.uploads;
    };
    using Uploads = std::multiset<GPUVAddr>;

    SECTION("a clear of target 0 keeps target 1 and the depth target") {
        CHECK(clear() == Uploads{color1, depth});
    }
    SECTION("a clear of target 1 keeps target 0 and the depth target") {
        regs.clear_surface.RT.Assign(1);
        CHECK(clear() == Uploads{color0, depth});
    }
    SECTION("a clear with a masked channel keeps every target") {
        regs.clear_surface.A.Assign(0);
        CHECK(clear() == Uploads{color0, color1, depth});
    }
    SECTION("a depth clear keeps the colour targets") {
        regs.clear_surface.raw = 0;
        regs.clear_surface.Z.Assign(1);
        CHECK(clear() == Uploads{color0, color1});
    }
    SECTION("a depth clear treats any nonzero depth enable as enabled") {
        regs.clear_surface.raw = 0;
        regs.clear_surface.Z.Assign(1);
        regs.zeta_enable = 2;
        CHECK(clear() == Uploads{color0, color1});
    }
    SECTION("a depth clear with the depth target disabled keeps every target") {
        regs.clear_surface.raw = 0;
        regs.clear_surface.Z.Assign(1);
        regs.zeta_enable = 0;
        CHECK(clear() == Uploads{color0, color1, depth});
    }
    SECTION("a clear from layer 1 or of no layer keeps every target") {
        regs.clear_surface.layer.Assign(1);
        CHECK(clear() == Uploads{color0, color1, depth});
        recorder.uploads.clear();
        regs.clear_surface.layer.Assign(0);
        Access::SetFlag(f.cache, f.cache.GetImageView(color0_view).image_id,
                        VideoCommon::ImageFlagBits::CpuModified);
        CHECK(clear(0) == Uploads{color0});
    }
    SECTION("a target bound at two slots is kept when the clear names the second") {
        regs.rt[1].address_low = static_cast<u32>(color0);
        regs.clear_surface.RT.Assign(1);
        regs.zeta_enable = 0;
        Access::ClearBound(f.cache, {color0_view, color0_view}, {}, 1);
        CHECK(recorder.uploads == Uploads{color0});
    }
    SECTION("a clear of target 0 keeps it when a smaller bound target limits the render area") {
        constexpr GPUVAddr small = 0x238000;
        auto small_info = MakeImageInfo();
        small_info.size = {32, 16, 1};
        regs.zeta_enable = 0;
        const auto clear_beside = [&](u32 width, u32 height) {
            small_info.size = {width, height, 1};
            const auto small_view = register_view(small_info, small, ImageViewType::e2D);
            regs.rt[1].address_low = static_cast<u32>(small);
            Access::ClearBound(f.cache, {color0_view, small_view}, {}, 1);
            return recorder.uploads;
        };
        SECTION("a smaller colour target") {
            CHECK(clear_beside(32, 16) == Uploads{color0, small});
        }
        SECTION("a narrower colour target") {
            CHECK(clear_beside(32, 32) == Uploads{color0, small});
        }
        SECTION("a shorter colour target") {
            CHECK(clear_beside(64, 16) == Uploads{color0, small});
        }
        SECTION("a larger colour target does not limit it") {
            CHECK(clear_beside(128, 64) == Uploads{small});
        }
        SECTION("a smaller depth target") {
            small_info.format = VideoCore::Surface::PixelFormat::D32_FLOAT;
            const auto small_view = register_view(small_info, small, ImageViewType::e2D);
            regs.rt_control.count.Assign(1);
            regs.zeta_enable = 1;
            regs.zeta.address_low = static_cast<u32>(small);
            Access::ClearBound(f.cache, {color0_view}, small_view, 1);
            CHECK(recorder.uploads == Uploads{color0, small});
        }
    }
    SECTION("a 3D target is kept") {
        auto info = MakeImageInfo();
        info.type = VideoCommon::ImageType::e3D;
        info.size.depth = 4;
        const auto volume_view = register_view(info, volume, ImageViewType::e3D);
        regs.rt[0].address_low = static_cast<u32>(volume);
        regs.zeta_enable = 0;
        Access::ClearBound(f.cache, {volume_view}, {}, 1);
        CHECK(recorder.uploads == Uploads{volume});
    }
}

#ifndef _WIN32
namespace {
volatile std::sig_atomic_t assert_traps = 0;
void CountAssertTrap(int) {
    ++assert_traps;
}
}
#endif

TEST_CASE("TextureCache: a join drops a GPU-written unwritten sparse image without an assert",
          "[video_core][texture_cache][sparse]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    const bool old_debug_asserts = Settings::values.use_debug_asserts.GetValue();
    SCOPE_EXIT {
        Settings::values.use_debug_asserts.SetValue(old_debug_asserts);
    };
#ifndef _WIN32
    struct sigaction trap_action {}, old_trap_action {};
    trap_action.sa_handler = CountAssertTrap;
    sigemptyset(&trap_action.sa_mask);
    REQUIRE(sigaction(SIGTRAP, &trap_action, &old_trap_action) == 0);
    SCOPE_EXIT {
        sigaction(SIGTRAP, &old_trap_action, nullptr);
    };
    assert_traps = 0;
#endif
    Settings::values.use_debug_asserts.SetValue(true);
    Fixture f;
    LatchingRasterizer remap_notifier{f.gpu};
    remap_notifier.cache = &f.cache;
    f.memory.BindRasterizer(&remap_notifier);
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr gpu_addr = 0x400000;
    constexpr DAddr device_addr = 0x100000;
    f.memory.Map(gpu_addr, device_addr, 0x10000, Tegra::PTEKind::PITCH, false);

    SECTION("an unwritten sparse image the GPU wrote") {
        f.runtime.created_image_flags = ImageFlagBits::UnwrittenSparse;
        const auto unwritten = Access::FindOrInsert(f.cache, MakeImageInfo(), gpu_addr);
        f.runtime.created_image_flags = {};
        REQUIRE(Access::HasFlag(f.cache, unwritten, ImageFlagBits::UnwrittenSparse));
        f.cache.WriteMemory(device_addr, 0x100);
        REQUIRE(Access::HasFlag(f.cache, unwritten, ImageFlagBits::Remapped));
        f.cache.MarkModification(unwritten);
        REQUIRE(Access::HasFlag(f.cache, unwritten, ImageFlagBits::GpuModified));
    }
    SECTION("a remapped image the GPU did not write") {
        const auto remapped = Access::FindOrInsert(f.cache, MakeImageInfo(), gpu_addr);
        f.memory.Map(gpu_addr, device_addr + 0x10000, 0x10000, Tegra::PTEKind::PITCH, false);
        f.memory.Map(gpu_addr, device_addr, 0x10000, Tegra::PTEKind::PITCH, false);
        REQUIRE(Access::HasFlag(f.cache, remapped, ImageFlagBits::Remapped));
        REQUIRE_FALSE(Access::HasFlag(f.cache, remapped, ImageFlagBits::GpuModified));
    }

    auto taller = MakeImageInfo();
    taller.size.height = 64;
    const auto joined = Access::FindOrInsert(f.cache, taller, gpu_addr);
    REQUIRE(joined);
    size_t registered = 0;
    Access::ForEachRegistered(f.cache, [&](auto& image) {
        ++registered;
        CHECK(image.info.size.height == 64);
    });
    CHECK(registered == 1);
#ifndef _WIN32
    CHECK(assert_traps == 0);
#endif
}

TEST_CASE("TextureCache: a join into a trimmed image keeps a GPU-written source it cannot copy",
          "[video_core][texture_cache][trimmed_copies]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    struct CopyCounter : ContentObserver {
        void Uploaded(TestImage&) override {}
        void Copied() override {
            ++copies;
        }
        int copies{};
    } counter;
    content_observer = &counter;
    SCOPE_EXIT {
        content_observer = nullptr;
    };
    struct Case {
        s32 source_levels;
        u32 level_offset;
        bool host_formats_compatible;
        bool copies;
    };
    const Case c = GENERATE(Case{1, 0, true, true}, Case{1, 1, true, false},
                            Case{2, 1, true, false}, Case{1, 0, false, false});
    INFO("source levels " << c.source_levels << ", joined level offset " << c.level_offset
                          << ", host formats " << c.host_formats_compatible);
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr gpu_addr = 0x400000;
    f.memory.Map(gpu_addr, 0x100000, 0x10000, Tegra::PTEKind::PITCH, false);

    auto source_info = MakeImageInfo();
    source_info.resources.levels = c.source_levels;
    const auto source = Access::FindOrInsert(f.cache, source_info, gpu_addr);
    f.cache.MarkModification(source);
    const u64 source_tick = Access::ModificationTick(f.cache, source);
    REQUIRE(source_tick != 0);

    auto joined_info = MakeImageInfo();
    joined_info.resources.levels = 3;
    f.runtime.created_level_offset = c.level_offset;
    f.runtime.host_formats_compatible = c.host_formats_compatible;
    const auto joined = Access::FindOrInsert(f.cache, joined_info, gpu_addr);
    f.runtime.created_level_offset = 0;
    REQUIRE(joined != source);
    REQUIRE(Access::GetImage(f.cache, joined).host_level_offset == c.level_offset);

    bool source_registered = false;
    Access::ForEachRegistered(f.cache, [&](auto& image) {
        source_registered |= image.info.resources.levels == c.source_levels;
    });
    if (c.copies) {
        CHECK_FALSE(source_registered);
        CHECK(counter.copies == 1);
        CHECK(Access::HasFlag(f.cache, joined, ImageFlagBits::GpuModified));
        CHECK(Access::ModificationTick(f.cache, joined) == source_tick);
        return;
    }
    CHECK(source_registered);
    CHECK(std::ranges::count(Access::GetImage(f.cache, source).overlapping_images, joined) == 1);
    CHECK(std::ranges::count(Access::GetImage(f.cache, joined).overlapping_images, source) == 1);
    CHECK(counter.copies == 0);
    CHECK(Access::HasFlag(f.cache, source, ImageFlagBits::GpuModified));
    CHECK(Access::ModificationTick(f.cache, source) == source_tick);
    CHECK_FALSE(Access::HasFlag(f.cache, joined, ImageFlagBits::GpuModified));
    CHECK(Access::ModificationTick(f.cache, joined) != source_tick);
}

struct AliasModel : ContentObserver {
    using Access = VideoCommon::TextureCacheTestAccess;
    using ImageId = VideoCommon::ImageId;

    struct Spec {
        s32 levels;
        u32 level_offset;
        u32 host_format;
    };

    struct PendingUpload {
        u64 version;
        std::array<bool, 4> levels;
    };

    static constexpr std::array<u32, 3> heights{64, 62, 60};
    static constexpr u64 stride = 0x10000;
    static constexpr u32 serial_bits = 16;

    static u64 Version(u64 age, u64 serial) {
        return age << serial_bits | serial;
    }

    static u64 Age(u64 version) {
        return version >> serial_bits;
    }

    AliasModel(Fixture& f_, u64 slot, std::vector<Spec> specs_)
        : f{f_}, gpu_addr{0x400000 + slot * stride}, specs{std::move(specs_)}, ids(specs.size()),
          alive(specs.size()), pending(specs.size()), capped_before_removal(specs.size()) {
        f.memory.Map(gpu_addr, 0x100000 + slot * stride, stride, Tegra::PTEKind::PITCH, false);
    }

    bool Present(size_t image, s32 level) const {
        return alive[image] && level >= static_cast<s32>(specs[image].level_offset) &&
               level < specs[image].levels;
    }

    TestImage& Image(size_t image) {
        return Access::GetImage(f.cache, ids[image]);
    }

    u64 Tick(size_t image) {
        return Access::ModificationTick(f.cache, ids[image]);
    }

    void Create() {
        Create(created++);
    }

    void SettleCpuWrites() {
        for (size_t image = 0; image < created; ++image) {
            if (pending[image]) {
                Sync(image);
            }
        }
    }

    void Create(size_t image) {
        SettleCpuWrites();
        auto info = MakeImageInfo();
        info.size.height = heights[image];
        info.resources.levels = specs[image].levels;
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
        f.runtime.created_level_offset = specs[image].level_offset;
        f.runtime.created_host_format = specs[image].host_format;
        log +=
            fmt::format("create {} ({} levels, from level {}, host format {}); ", image,
                        specs[image].levels, specs[image].level_offset, specs[image].host_format);
        ids[image] = Access::FindOrInsert(f.cache, info, gpu_addr);
        alive[image] = true;
        capped_before_removal[image].reset();
        f.runtime.created_level_offset = 0;
        f.runtime.created_host_format = 0;
        for (size_t other = 0; other < created; ++other) {
            if (other == image || !alive[other]) {
                continue;
            }
            REQUIRE(ids[other] != ids[image]);
            const auto& aliases = Image(image).aliased_images;
            const bool linked =
                std::ranges::any_of(aliases, [&](const VideoCommon::AliasedImage& alias) {
                    return alias.id == ids[other];
                });
            bool shares_level = false;
            for (s32 level = 0; level < 4; ++level) {
                shares_level |= Present(image, level) && Present(other, level);
            }
            if (linked != shares_level) {
                Fail(fmt::format("image {} {} image {}", image,
                                 linked ? "aliases unshared" : "does not alias shared", other));
            }
        }
        Verify(image, {});
    }

    void Remove(size_t image) {
        SettleCpuWrites();
        log += fmt::format("remove {}; ", image);
        std::vector<bool> reread(specs.size());
        for (size_t other = 0; other < created; ++other) {
            reread[other] =
                other != image && alive[other] && !pending[other] && Tick(other) < Tick(image) &&
                !Access::HasFlag(f.cache, ids[other], VideoCommon::ImageFlagBits::GpuModified);
        }
        for (size_t other = 0; other < created; ++other) {
            capped_before_removal[other] = Tick(other);
        }
        Access::Remove(f.cache, ids[image]);
        alive[image] = false;
        pending[image].reset();
        for (size_t other = 0; other < created; ++other) {
            if (!reread[other]) {
                continue;
            }
            if (!Access::HasFlag(f.cache, ids[other], VideoCommon::ImageFlagBits::CpuModified)) {
                Fail(fmt::format("image {} keeps content older than removed image {}", other,
                                 image));
            }
            PendingUpload upload{Version(Tick(other), ++uploads), {}};
            for (s32 level = 0; level < specs[other].levels; ++level) {
                upload.levels[level] = Present(other, level);
            }
            pending[other] = upload;
        }
        for (s32 level = 0; level < 4; ++level) {
            newest[level] = 0;
            for (size_t other = 0; other < created; ++other) {
                const u64 version = Present(other, level) ? Image(other).level_version[level] : 0;
                if (version % (u64{1} << serial_bits) == 0 && Age(version) > Age(newest[level])) {
                    newest[level] = version;
                }
            }
        }
    }

    void Write(size_t image) {
        Sync(image);
        f.cache.MarkModification(ids[image]);
        log += fmt::format("write {} at {}; ", image, Tick(image));
        for (s32 level = 0; level < specs[image].levels; ++level) {
            if (Present(image, level)) {
                Image(image).level_version[level] = Version(Tick(image), 0);
                newest[level] = Version(Tick(image), 0);
            }
        }
    }

    void CpuWrite(size_t image, std::optional<u32> page) {
        if (pending[image]) {
            return;
        }
        PendingUpload upload{Version(Tick(image), ++uploads), {}};
        if (page && specs[image].level_offset == 0 &&
            Access::HasFlag(f.cache, ids[image], VideoCommon::ImageFlagBits::Tracked)) {
            const auto offsets = VideoCommon::CalculateMipLevelOffsets(Image(image).info);
            const auto sizes = VideoCommon::CalculateMipLevelSizes(Image(image).info);
            const u64 begin = u64{*page} << Core::DEVICE_PAGEBITS;
            for (s32 level = 0; level < specs[image].levels; ++level) {
                upload.levels[level] = offsets[level] < begin + Core::DEVICE_PAGESIZE &&
                                       begin < offsets[level] + sizes[level];
            }
            Access::MarkPageWritten(f.cache, ids[image], *page);
            log += fmt::format("cpu write page {} of {}; ", *page, image);
        } else {
            Access::SetFlag(f.cache, ids[image], VideoCommon::ImageFlagBits::CpuModified);
            log += fmt::format("cpu write {}; ", image);
        }
        if (std::ranges::none_of(upload.levels, std::identity{})) {
            for (s32 level = 0; level < specs[image].levels; ++level) {
                upload.levels[level] = Present(image, level);
            }
        }
        pending[image] = upload;
    }

    void Uploaded(TestImage& image) override {
        if (&image == syncing) {
            uploaded = image.level_version;
        }
    }

    void Copied() override {}

    void Sync(size_t image) {
        log += fmt::format("sync {}; ", image);
        auto before = Image(image).level_version;
        uploaded.reset();
        syncing = &Image(image);
        upload_version = pending[image] ? pending[image]->version : 0;
        content_observer = this;
        Access::Prepare(f.cache, ids[image]);
        content_observer = nullptr;
        upload_version = 0;
        syncing = nullptr;
        if (const auto upload = std::exchange(pending[image], std::nullopt)) {
            if (!uploaded) {
                Fail(fmt::format("image {} was not uploaded", image));
                return;
            }
            for (s32 level = 0; level < specs[image].levels; ++level) {
                if (!Present(image, level)) {
                    continue;
                }
                const u64 expected = upload->levels[level] ? upload->version : before[level];
                if ((*uploaded)[level] != expected) {
                    Fail(fmt::format("the upload left level {} of image {} at {:#x}, not {:#x}",
                                     level, image, (*uploaded)[level], expected));
                }
            }
            before = *uploaded;
        }
        Verify(image, before);
        const size_t regions = f.runtime.copied_regions;
        const auto synced = Image(image).level_version;
        const u64 tick = Tick(image);
        Access::Prepare(f.cache, ids[image]);
        if (f.runtime.copied_regions != regions || Image(image).level_version != synced ||
            Tick(image) != tick) {
            Fail(fmt::format("a repeated sync of image {} copied {} more regions", image,
                             f.runtime.copied_regions - regions));
        }
    }

    void Verify(size_t image, const std::array<u64, VideoCommon::MAX_MIP_LEVELS>& before) {
        const auto& versions = Image(image).level_version;
        if (versions != before &&
            !Access::HasFlag(f.cache, ids[image], VideoCommon::ImageFlagBits::GpuModified)) {
            Fail(fmt::format("image {} took GPU content but is not marked GPU-modified", image));
        }
        for (s32 level = 0; level < specs[image].levels; ++level) {
            if (!Present(image, level) || Age(versions[level]) >= Age(newest[level])) {
                continue;
            }
            bool newer_holder = false;
            for (size_t other = 0; other < created; ++other) {
                if (other == image || !Present(other, level) ||
                    Age(Image(other).level_version[level]) != Age(newest[level])) {
                    continue;
                }
                const bool copyable = specs[other].host_format == specs[image].host_format;
                if (copyable && !pending[other]) {
                    Fail(fmt::format("level {} of image {} lacks version {:#x} that image {} can "
                                     "copy",
                                     level, image, newest[level], other));
                }
                newer_holder |=
                    Tick(other) > Tick(image) || (!copyable && Tick(other) + 1 == Tick(image));
            }
            if (!newer_holder) {
                Fail(fmt::format("level {} of image {} at tick {} lacks version {:#x} but no image "
                                 "holding it is newer",
                                 level, image, Tick(image), newest[level]));
            }
        }
        u64 held = 0;
        u64 oldest_differing = (std::numeric_limits<u64>::max)();
        for (s32 level = 0; level < specs[image].levels; ++level) {
            if (!Present(image, level)) {
                continue;
            }
            held = (std::max)(held, Age(versions[level]));
            for (size_t other = 0; other < created; ++other) {
                if (other != image && Present(other, level) &&
                    Age(Image(other).level_version[level]) != Age(versions[level])) {
                    oldest_differing = (std::min)(oldest_differing, Tick(other));
                }
            }
        }
        if (capped_before_removal[image] != Tick(image) &&
            Tick(image) < (std::min)(held, oldest_differing - 1)) {
            Fail(fmt::format("image {} at tick {} is older than both the version {} it holds "
                             "and every image {} with other content",
                             image, Tick(image), held, oldest_differing));
        }
    }

    void Fail(const std::string& violation) {
        failure += fmt::format("{}{}-> {}", failure.empty() ? "" : " | ", log, violation);
    }

    Fixture& f;
    GPUVAddr gpu_addr;
    std::vector<Spec> specs;
    std::vector<ImageId> ids;
    std::vector<bool> alive;
    std::vector<std::optional<PendingUpload>> pending;
    std::vector<std::optional<u64>> capped_before_removal;
    size_t created{};
    u64 uploads{};
    TestImage* syncing{};
    std::optional<std::array<u64, VideoCommon::MAX_MIP_LEVELS>> uploaded;
    std::array<u64, VideoCommon::MAX_MIP_LEVELS> newest{};
    std::string log;
    std::string failure;
};

TEST_CASE("TextureCache: alias syncs keep every trimmed level current or older than its source",
          "[video_core][texture_cache][trimmed_copies]") {
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    SECTION("levels both images trim (ASTC fixture shape)") {
        AliasModel model{f, 0, {{4, 2, 0}, {4, 2, 0}}};
        model.Create();
        model.Write(0);
        model.Create();
        model.Write(0);
        model.Sync(1);
        INFO(model.failure);
        CHECK(model.failure.empty());
    }
    SECTION("one alias copies and a newer one is vetoed") {
        AliasModel model{f, 0, {{3, 0, 0}, {3, 0, 0}, {3, 0, 1}}};
        model.Create();
        model.Create();
        model.Create();
        model.Write(1);
        model.Write(2);
        model.Sync(0);
        INFO(model.failure);
        CHECK(model.failure.empty());
    }
    SECTION("a join copies one alias while a newer one is vetoed") {
        AliasModel model{f, 0, {{3, 0, 0}, {3, 0, 1}, {3, 0, 0}}};
        model.Create();
        model.Create();
        model.Write(0);
        model.Write(1);
        model.Create();
        model.Sync(2);
        INFO(model.failure);
        CHECK(model.failure.empty());
    }
    SECTION("a vetoed alias written before the join") {
        AliasModel model{f, 0, {{3, 1, 1}, {3, 1, 0}}};
        model.Create();
        model.Write(0);
        model.Create();
        model.Sync(1);
        INFO(model.failure);
        CHECK(model.failure.empty());
    }
    SECTION("an alias lacking a level the target holds") {
        AliasModel model{f, 0, {{3, 0, 0}, {3, 1, 0}}};
        model.Create();
        model.Create();
        model.Write(1);
        model.Sync(0);
        model.Write(0);
        model.Sync(1);
        INFO(model.failure);
        CHECK(model.failure.empty());
    }
    SECTION("a CPU upload overwrites a copied alias while an older one is vetoed") {
        AliasModel model{f, 0, {{3, 0, 0}, {3, 0, 0}, {3, 0, 1}}};
        model.Create();
        model.Create();
        model.Create();
        model.Write(2);
        model.Write(1);
        model.Sync(0);
        model.CpuWrite(0, std::nullopt);
        model.Sync(0);
        INFO(model.failure);
        CHECK(model.failure.empty());
    }
    SECTION("a partial CPU upload overwrites one level of a copied alias") {
        AliasModel model{f, 0, {{3, 0, 0}, {3, 0, 0}, {3, 0, 1}}};
        model.Create();
        model.Create();
        model.Create();
        model.Write(2);
        model.Write(1);
        model.Sync(0);
        model.CpuWrite(0, 0);
        model.Sync(0);
        INFO(model.failure);
        CHECK(model.failure.empty());
    }
    SECTION("an alias replaced after its copy") {
        AliasModel model{f, 0, {{3, 0, 0}, {3, 0, 0}, {3, 0, 1}}};
        model.Create();
        model.Create();
        model.Create();
        model.Write(2);
        model.Write(1);
        model.Sync(0);
        model.Remove(1);
        model.Create(1);
        model.Write(1);
        model.Sync(0);
        INFO(model.failure);
        CHECK(model.failure.empty());
    }
    SECTION("a deferred decode lands over a copied alias") {
        AliasModel model{f, 0, {{3, 0, 0}, {3, 0, 0}, {3, 0, 1}}};
        model.Create();
        model.Create();
        model.Create();
        model.Write(2);
        model.Write(1);
        model.Sync(0);
        upload_version = ~u64{0};
        AliasModel::Access::LandAsyncDecode(f.cache, model.ids[0], 3);
        upload_version = 0;
        REQUIRE(model.Image(0).level_version[0] == ~u64{0});
        const size_t regions = f.runtime.copied_regions;
        AliasModel::Access::Prepare(f.cache, model.ids[0]);
        CHECK(f.runtime.copied_regions > regions);
        CHECK(model.Image(0).level_version[0] == model.Image(1).level_version[0]);
    }
    SECTION("a deferred unswizzle lands over a copied alias") {
        AliasModel model{f, 0, {{3, 0, 0}, {3, 0, 0}, {3, 0, 1}}};
        model.Create();
        model.Create();
        model.Create();
        model.Write(2);
        model.Write(1);
        model.Sync(0);
        const size_t landed = f.runtime.copied_regions;
        AliasModel::Access::LandAsyncUnswizzle(f.cache, model.ids[0]);
        AliasModel::Access::Prepare(f.cache, model.ids[0]);
        CHECK(f.runtime.copied_regions > landed);
    }
    SECTION("random sequences") {
        std::string failure;
        for (u32 seed = 1; seed <= 300 && failure.empty(); ++seed) {
            std::mt19937 rng{seed};
            const auto pick = [&](u32 count) {
                return std::uniform_int_distribution<u32>{0, count - 1}(rng);
            };
            std::vector<AliasModel::Spec> specs;
            const s32 levels = static_cast<s32>(2 + pick(3));
            for (size_t image = 0; image < 3; ++image) {
                specs.push_back({levels, pick(static_cast<u32>(levels)), pick(4) == 0 ? 1U : 0U});
            }
            AliasModel model{f, seed, specs};
            model.Create();
            for (int step = 0; step < 16 && model.failure.empty(); ++step) {
                const u32 op = pick(8);
                const size_t image = pick(static_cast<u32>(model.created));
                if (op == 0 && model.created < specs.size()) {
                    model.Create();
                } else if (!model.alive[image]) {
                    model.Create(image);
                } else if (op < 3) {
                    model.Write(image);
                } else if (op < 5) {
                    model.Sync(image);
                } else if (op == 5) {
                    model.CpuWrite(image, std::nullopt);
                } else if (op == 6) {
                    const u64 pages =
                        Common::DivCeil(model.Image(image).guest_size_bytes, Core::DEVICE_PAGESIZE);
                    model.CpuWrite(image, pick(static_cast<u32>(pages)));
                } else if (std::ranges::count(model.alive, true) > 1) {
                    model.Remove(image);
                }
            }
            if (!model.failure.empty()) {
                failure = fmt::format("seed {}: {}", seed, model.failure);
            }
        }
        INFO(failure);
        CHECK(failure.empty());
    }
}

TEST_CASE("TextureCache: an alias the host skips because guest memory holds its data counts as "
          "synced",
          "[video_core][texture_cache][trimmed_copies]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    const bool unwritten_sparse = GENERATE(false, true);
    CAPTURE(unwritten_sparse);
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr gpu_addr = 0x400000;
    f.memory.Map(gpu_addr, 0x100000, 0x10000, Tegra::PTEKind::PITCH, false);
    auto target_info = MakeImageInfo();
    target_info.size.height = 64;
    target_info.layer_stride = VideoCommon::CalculateLayerStride(target_info);
    auto source_info = MakeImageInfo();
    source_info.size.height = 62;
    source_info.layer_stride = VideoCommon::CalculateLayerStride(source_info);
    source_info.astc_opaque = !unwritten_sparse;
    const auto target = Access::FindOrInsert(f.cache, target_info, gpu_addr);
    if (unwritten_sparse) {
        f.runtime.created_image_flags = VideoCommon::ImageFlagBits::UnwrittenSparse;
    }
    const auto source = Access::FindOrInsert(f.cache, source_info, gpu_addr);
    f.runtime.created_image_flags = {};
    REQUIRE(std::ranges::any_of(Access::GetImage(f.cache, target).aliased_images,
                                [&](const auto& alias) { return alias.id == source; }));
    f.cache.MarkModification(source);
    const size_t copies_before = f.runtime.copied_regions;
    Access::Prepare(f.cache, target);
    CHECK(f.runtime.copied_regions == copies_before);
    CHECK(Access::ModificationTick(f.cache, target) == Access::ModificationTick(f.cache, source));
}

TEST_CASE("TextureCache: descriptors whose layer stride needs more than 32 bits are rejected",
          "[video_core][texture_cache][trimmed_copies]") {
    Fixture f;
    constexpr GPUVAddr address = 0x400000;
    f.memory.Map(address, 0x100000, 0x10000, Tegra::PTEKind::PITCH, false);
    Tegra::Texture::TICEntry tic{};
    tic.format.Assign(Tegra::Texture::TextureFormat::BC6H_U16);
    tic.r_type.Assign(Tegra::Texture::ComponentType::FLOAT);
    tic.g_type.Assign(Tegra::Texture::ComponentType::FLOAT);
    tic.b_type.Assign(Tegra::Texture::ComponentType::FLOAT);
    tic.a_type.Assign(Tegra::Texture::ComponentType::FLOAT);
    tic.address_low = static_cast<u32>(address);
    tic.address_high.Assign(static_cast<u32>(address >> 32));
    SECTION("a block-linear BC6H array") {
        const u32 width = GENERATE(61440U, 30720U);
        const u32 levels = GENERATE(4U, 1U);
        CAPTURE(width, levels);
        tic.header_version.Assign(Tegra::Texture::TICHeaderVersion::BlockLinear);
        tic.texture_type.Assign(Tegra::Texture::TextureType::Texture2DArray);
        tic.width_minus_one.Assign(width - 1);
        tic.height_minus_1.Assign(width - 1);
        tic.depth_minus_1.Assign(1);
        tic.max_mip_level.Assign(levels - 1);
        const VideoCommon::ImageInfo info{tic};
        REQUIRE(info.format == VideoCore::Surface::PixelFormat::BC6H_UFLOAT);
        REQUIRE(info.resources.layers == 2);
        REQUIRE(info.block.height == 0);
        CAPTURE(info.layer_stride);
        CHECK(VideoCommon::IsValidEntry(f.memory, tic) == (width == 30720 || levels == 1));
    }
    SECTION("a block-linear volume with blocks several GOBs wide, tall and deep") {
        const u32 depth = GENERATE(112U, 56U);
        CAPTURE(depth);
        tic.format.Assign(Tegra::Texture::TextureFormat::R32G32B32A32);
        tic.header_version.Assign(Tegra::Texture::TICHeaderVersion::BlockLinear);
        tic.texture_type.Assign(Tegra::Texture::TextureType::Texture3D);
        tic.width_minus_one.Assign(2047);
        tic.height_minus_1.Assign(2047);
        tic.depth_minus_1.Assign(depth - 1);
        tic.block_width.Assign(1);
        tic.block_height.Assign(2);
        tic.block_depth.Assign(2);
        const VideoCommon::ImageInfo info{tic};
        REQUIRE(info.type == VideoCommon::ImageType::e3D);
        REQUIRE(info.size.depth == depth);
        CAPTURE(info.layer_stride);
        CHECK(VideoCommon::IsValidEntry(f.memory, tic) == (depth == 56));
    }
    SECTION("a pitch-linear texture") {
        tic.header_version.Assign(Tegra::Texture::TICHeaderVersion::Pitch);
        tic.texture_type.Assign(Tegra::Texture::TextureType::Texture2D);
        tic.pitch_high.Assign(1);
        tic.width_minus_one.Assign(7);
        tic.height_minus_1.Assign(7);
        CHECK(VideoCommon::IsValidEntry(f.memory, tic));
    }
    SECTION("a buffer texture") {
        tic.header_version.Assign(Tegra::Texture::TICHeaderVersion::OneDBuffer);
        tic.texture_type.Assign(Tegra::Texture::TextureType::Texture1DBuffer);
        tic.buffer_low_width_minus_one.Assign(63);
        CHECK(VideoCommon::IsValidEntry(f.memory, tic));
    }
}

TEST_CASE("TextureCache: array descriptors keep their whole guest range past 4 GiB",
          "[video_core][texture_cache][trimmed_copies]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    constexpr u64 GpuPage = u64{1} << 20;
    constexpr u64 FourGiB = u64{1} << 32;
    BasicFixture<40> f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    const auto bc6h_array = [](GPUVAddr address, u32 width, u32 depth, u32 levels, u32 base_layer) {
        Tegra::Texture::TICEntry tic{};
        tic.format.Assign(Tegra::Texture::TextureFormat::BC6H_U16);
        tic.r_type.Assign(Tegra::Texture::ComponentType::FLOAT);
        tic.g_type.Assign(Tegra::Texture::ComponentType::FLOAT);
        tic.b_type.Assign(Tegra::Texture::ComponentType::FLOAT);
        tic.a_type.Assign(Tegra::Texture::ComponentType::FLOAT);
        tic.address_low = static_cast<u32>(address);
        tic.address_high.Assign(static_cast<u32>(address >> 32));
        tic.header_version.Assign(Tegra::Texture::TICHeaderVersion::BlockLinear);
        tic.texture_type.Assign(Tegra::Texture::TextureType::Texture2DArray);
        tic.width_minus_one.Assign(width - 1);
        tic.height_minus_1.Assign(width - 1);
        tic.depth_minus_1.Assign(depth - 1);
        tic.max_mip_level.Assign(levels - 1);
        tic.layer_base_0_2.Assign(base_layer & 7);
        tic.layer_base_3_7.Assign((base_layer >> 3) & 31);
        tic.layer_base_8_10.Assign(base_layer >> 8);
        return tic;
    };
    const auto insert = [&](const Tegra::Texture::TICEntry& tic) -> auto& {
        const VideoCommon::ImageInfo info{tic};
        REQUIRE(VideoCommon::IsValidEntry(f.memory, tic));
        return Access::GetImage(f.cache, Access::FindOrInsert(f.cache, info, tic.Address()));
    };
    constexpr GPUVAddr address = 0x400000;
    f.memory.Map(address, 0x100000, 0x10000, Tegra::PTEKind::PITCH, false);

    SECTION("two layers whose sum wraps 32 bits to a nonzero size") {
        const auto tic = bc6h_array(address, 61440, 2, 1, 0);
        const VideoCommon::ImageInfo info{tic};
        REQUIRE(info.layer_stride == 0xe1000000U);
        CHECK(VideoCommon::CalculateGuestSizeInBytes(info) == 0x1c2000000ULL);
        CHECK(VideoCommon::CalculateUnswizzledSizeBytes(info) == 0x1c2000000ULL);
        const auto& image = insert(tic);
        CHECK(image.guest_size_bytes == 0x1c2000000ULL);
        CHECK(Access::PagedImages(f.cache, 0) == 0x1c2000000ULL / GpuPage);
    }
    SECTION("64 layers whose sum wraps 32 bits to zero") {
        const auto tic = bc6h_array(address, 8192, 64, 1, 0);
        const VideoCommon::ImageInfo info{tic};
        REQUIRE(info.layer_stride == (64U << 20));
        CHECK(VideoCommon::CalculateGuestSizeInBytes(info) == FourGiB);
        CHECK(VideoCommon::CalculateUnswizzledSizeBytes(info) == FourGiB);
        const auto copies = VideoCommon::FullDownloadCopies(info);
        REQUIRE(copies.size() == 1);
        CHECK(copies[0].buffer_size == FourGiB);
        const auto& image = insert(tic);
        CHECK(image.guest_size_bytes == FourGiB);
        CHECK(image.unswizzled_size_bytes == FourGiB);
        CHECK(Access::PagedImages(f.cache, 0) == FourGiB / GpuPage);
    }
    SECTION("the 8192x8192x68 BC6H array the host trims to its last ten levels") {
        const auto tic = bc6h_array(address, 8192, 68, 12, 0);
        const VideoCommon::ImageInfo info{tic};
        REQUIRE(info.layer_stride == 0x5555a00U);
        constexpr u64 GuestBytes = u64{0x5555a00} * 68;
        CHECK(VideoCommon::CalculateGuestSizeInBytes(info) == GuestBytes);
        f.runtime.created_level_offset = 2;
        const auto& image = insert(tic);
        f.runtime.created_level_offset = 0;
        REQUIRE(True(image.flags & VideoCommon::ImageFlagBits::TrimmedLevels));
        CHECK(image.guest_size_bytes == GuestBytes);
        CHECK(Access::PagedImages(f.cache, 0) == Common::DivCeil(GuestBytes, GpuPage));
        u64 trimmed_blocks = 0;
        for (u32 level = 2; level < 12; ++level) {
            trimmed_blocks += u64{(8192U >> level) / 4} * ((8192U >> level) / 4);
        }
        CHECK(VideoCommon::MapSizeBytes(image) == trimmed_blocks * 16 * 68);
    }
    SECTION("an image that ends past the 40-bit GPU address space") {
        constexpr GPUVAddr AddressSpaceEnd = u64{1} << 40;
        constexpr u64 GuestBytes = 2 * u64{0xe1000000};
        constexpr GPUVAddr last_page = AddressSpaceEnd - GpuPage;
        constexpr GPUVAddr ends_at_limit = AddressSpaceEnd - GuestBytes;
        f.memory.Map(last_page, 0x200000, GpuPage, Tegra::PTEKind::PITCH, false);
        f.memory.Map(ends_at_limit, 0x300000, GpuPage, Tegra::PTEKind::PITCH, false);
        CHECK_FALSE(VideoCommon::IsValidEntry(f.memory, bc6h_array(last_page, 61440, 2, 1, 0)));
        CHECK(VideoCommon::IsValidEntry(f.memory, bc6h_array(ends_at_limit, 61440, 2, 1, 0)));
        CHECK_FALSE(VideoCommon::IsValidEntry(f.memory,
                                              bc6h_array(ends_at_limit + 0x10000, 61440, 2, 1, 0)));
    }
    SECTION("a volume joins the image cached at its second slice") {
        auto slice_info = MakeImageInfo();
        slice_info.size = {256, 256, 1};
        auto volume_info = slice_info;
        volume_info.type = VideoCommon::ImageType::e3D;
        volume_info.size.depth = 4;
        const auto slice_offsets = VideoCommon::CalculateSliceOffsets(volume_info);
        REQUIRE(slice_offsets.size() == 4);
        f.memory.Map(address, 0x100000, GpuPage, Tegra::PTEKind::PITCH, false);
        Access::FindOrInsert(f.cache, slice_info, address + slice_offsets[1]);
        REQUIRE(Access::PagedImages(f.cache, 0) == 1);
        const auto& volume =
            Access::GetImage(f.cache, Access::FindOrInsert(f.cache, volume_info, address));
        CHECK(volume.info.type == VideoCommon::ImageType::e3D);
        CHECK(Access::PagedImages(f.cache, 0) == 1);
    }
    SECTION("a base layer that starts the image below address zero") {
        CHECK_FALSE(VideoCommon::IsValidEntry(f.memory, bc6h_array(address, 8192, 1, 1, 1)));
    }
    SECTION("a base layer whose offset passes 4 GiB") {
        constexpr GPUVAddr view_address = address + 2 * u64{0xe1000000};
        f.memory.Map(view_address, 0x200000, 0x10000, Tegra::PTEKind::PITCH, false);
        const auto tic = bc6h_array(view_address, 61440, 1, 1, 2);
        REQUIRE(VideoCommon::IsValidEntry(f.memory, tic));
        const VideoCommon::ImageViewId view = Access::CreateView(f.cache, tic);
        REQUIRE(view);
        const auto& image_view = Access::GetView(f.cache, view);
        const auto& image = Access::GetImage(f.cache, image_view.image_id);
        CHECK(image.gpu_addr == address);
        CHECK(image.guest_size_bytes == 3 * u64{0xe1000000});
        CHECK(image_view.range.base.layer == 2);
    }
}

TEST_CASE("TextureCache: WriteDmaCopy marks destination images the copy actually covers",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x500000;
    constexpr DAddr src_dev = 0x100000, dst_dev = 0x200000;
    constexpr u64 extent = 0x10000;
    f.memory.Map(src_gpu, src_dev, extent, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, dst_dev, extent, Tegra::PTEKind::PITCH, false);

    const auto make_dest_image = [&] {
        const auto id = Access::Register(f.cache, MakeImageInfo(), dst_gpu, dst_dev);
        Access::ClearFlag(f.cache, id, ImageFlagBits::CpuModified);
        return id;
    };
    const auto written = std::vector<std::pair<DAddr, size_t>>{{dst_dev, 0x8000}};

    SECTION("a plain copy marks the destination image CPU-modified") {
        const auto dest_image = make_dest_image();
        f.cache.WriteDmaCopy(src_gpu, dst_gpu, 0x8000, f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, 0x8000), {});
        CHECK(Access::HasFlag(f.cache, dest_image, ImageFlagBits::CpuModified));
    }
    SECTION("an unmapped destination leaves images alone") {
        const auto dest_image = make_dest_image();
        f.cache.WriteDmaCopy(src_gpu, 0x600000, 0x8000, f.memory.GetSubmappedCopyPieces(src_gpu, 0x600000, 0x8000), {});
        CHECK_FALSE(Access::HasFlag(f.cache, dest_image, ImageFlagBits::CpuModified));
        f.cache.WriteDmaCopy(0x600000, dst_gpu, 0x8000, f.memory.GetSubmappedCopyPieces(0x600000, dst_gpu, 0x8000), {});
        CHECK(Access::HasFlag(f.cache, dest_image, ImageFlagBits::CpuModified));
    }
    SECTION("buffer-cache GPU writes over the destination stay unheld") {
        const auto dest_image = make_dest_image();
        f.cache.WriteDmaCopy(src_gpu, dst_gpu, 0x8000, f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, 0x8000), written);
        CHECK_FALSE(Access::HasFlag(f.cache, dest_image, ImageFlagBits::CpuModified));
    }
    SECTION("GPU-written source bytes mapped into the copy stay unheld") {
        const auto dest_image = make_dest_image();
        const auto src_image = Access::Register(f.cache, MakeImageInfo(), src_gpu, src_dev);
        Access::SetFlag(f.cache, src_image, ImageFlagBits::GpuModified);
        f.cache.WriteDmaCopy(src_gpu, dst_gpu, 0x8000, f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, 0x8000), {});
        CHECK_FALSE(Access::HasFlag(f.cache, dest_image, ImageFlagBits::CpuModified));
    }
    SECTION("GPU contents outside the copy keep the image unmarked") {
        const auto big_image = make_dest_image();
        Access::SetFlag(f.cache, big_image, ImageFlagBits::GpuModified);
        f.cache.WriteDmaCopy(src_gpu, dst_gpu, 0x1000, f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, 0x1000), {});
        CHECK_FALSE(Access::HasFlag(f.cache, big_image, ImageFlagBits::CpuModified));
        f.cache.WriteDmaCopy(src_gpu, dst_gpu, 0x8000, f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, 0x8000), {});
        CHECK(Access::HasFlag(f.cache, big_image, ImageFlagBits::CpuModified));
    }
}

TEST_CASE("TextureCache: WriteDmaCopy uses the pieces the copy resolved, not a later remap",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x500000;
    constexpr DAddr src_dev = 0x100000, dst_dev = 0x200000, remapped_dev = 0x300000;
    constexpr u64 extent = 0x8000;
    f.memory.Map(src_gpu, src_dev, extent, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, dst_dev, extent, Tegra::PTEKind::PITCH, false);

    const auto dest_image = Access::Register(f.cache, MakeImageInfo(), dst_gpu, dst_dev);
    Access::ClearFlag(f.cache, dest_image, ImageFlagBits::CpuModified);
    const auto pieces = f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, extent);
    f.memory.Map(dst_gpu, remapped_dev, extent, Tegra::PTEKind::PITCH, false);
    const auto remap_image = Access::Register(f.cache, MakeImageInfo(), dst_gpu, remapped_dev);
    Access::ClearFlag(f.cache, remap_image, ImageFlagBits::CpuModified);

    f.cache.WriteDmaCopy(src_gpu, dst_gpu, extent, pieces, {});
    CHECK(Access::HasFlag(f.cache, dest_image, ImageFlagBits::CpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, remap_image, ImageFlagBits::CpuModified));
}

TEST_CASE("TextureCache: WriteDmaCopy clips to real mapped segments on both sides",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x600000, straddler_gpu = 0x700000;
    constexpr DAddr src_dev = 0x100000, dst_dev = 0x300000, straddler_dev = 0x35F000;
    constexpr u64 page = 0x1000, extent = 0x5000;
    f.memory.Map(src_gpu, src_dev, page, Tegra::PTEKind::PITCH, false);
    f.memory.Map(src_gpu + page, src_dev + 0x40000, page, Tegra::PTEKind::PITCH, false);
    f.memory.Map(src_gpu + 2 * page, src_dev + 0x60000, 2 * page, Tegra::PTEKind::PITCH,
                 false);
    f.memory.Map(dst_gpu, dst_dev, 2 * page, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu + 2 * page, dst_dev + 0x50000, 2 * page, Tegra::PTEKind::PITCH,
                 false);
    f.memory.Map(dst_gpu + 4 * page, dst_dev + 0x60000, page, Tegra::PTEKind::PITCH,
                 false);
    f.memory.Map(straddler_gpu, straddler_dev, 2 * page, Tegra::PTEKind::PITCH, false);

    const auto src_image = Access::Register(f.cache, MakeImageInfo(), src_gpu, src_dev);
    Access::SetFlag(f.cache, src_image, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, src_image, ImageFlagBits::CpuModified);
    const auto src_second = Access::Register(f.cache, MakeImageInfo(), src_gpu + 2 * page,
                                             src_dev + 0x60000);
    Access::SetFlag(f.cache, src_second, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, src_second, ImageFlagBits::CpuModified);
    const auto dst_written = Access::Register(f.cache, MakeImageInfo(), dst_gpu, dst_dev);
    Access::SetFlag(f.cache, dst_written, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, dst_written, ImageFlagBits::CpuModified);
    const auto dst_plain = Access::Register(f.cache, MakeImageInfo(), dst_gpu + 2 * page,
                                            dst_dev + 0x50000);
    Access::ClearFlag(f.cache, dst_plain, ImageFlagBits::CpuModified);
    const auto dst_straddler = Access::Register(f.cache, MakeImageInfo(), straddler_gpu,
                                              straddler_dev);
    Access::ClearFlag(f.cache, dst_straddler, ImageFlagBits::CpuModified);

    f.cache.WriteDmaCopy(src_gpu, dst_gpu, extent, f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, extent), {});

    CHECK(Access::HasFlag(f.cache, src_image, ImageFlagBits::GpuModified));
    CHECK(Access::HasFlag(f.cache, dst_written, ImageFlagBits::GpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, dst_written, ImageFlagBits::CpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, dst_plain, ImageFlagBits::GpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, dst_plain, ImageFlagBits::CpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, dst_straddler, ImageFlagBits::GpuModified));
    CHECK(Access::HasFlag(f.cache, dst_straddler, ImageFlagBits::CpuModified));
}

TEST_CASE("TextureCache: WriteDmaCopy ignores disjoint pieces when remapping unheld ranges",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x600000, wide_gpu = 0x700000;
    constexpr u64 page = 0x1000, extent = 0x3000;
    f.memory.Map(src_gpu + 2 * page, 0x100000, page, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, 0x300000, page, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu + page, 0x400000, page, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu + 2 * page, 0x460000, page, Tegra::PTEKind::PITCH, false);
    f.memory.Map(wide_gpu, 0x300000, 4 * page, Tegra::PTEKind::PITCH, false);

    const auto src_image = Access::Register(f.cache, MakeImageInfo(), src_gpu + 2 * page,
                                            0x100000);
    Access::SetFlag(f.cache, src_image, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, src_image, ImageFlagBits::CpuModified);
    auto wide_info = MakeImageInfo();
    wide_info.size = {128, 32, 1};
    const auto wide = Access::Register(f.cache, wide_info, wide_gpu, 0x300000);
    Access::ClearFlag(f.cache, wide, ImageFlagBits::CpuModified);

    f.cache.WriteDmaCopy(src_gpu, dst_gpu, extent, f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, extent), {});

    CHECK(Access::HasFlag(f.cache, wide, ImageFlagBits::CpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, wide, ImageFlagBits::GpuModified));
}

TEST_CASE("TextureCache: WriteDmaCopy remaps unheld ranges by piece offset",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x600000;
    constexpr u64 page = 0x1000, extent = 0x4000;
    f.memory.Map(src_gpu, 0x100000, extent, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, 0x300000, extent, Tegra::PTEKind::PITCH, false);

    const auto src_image = Access::Register(f.cache, MakeImageInfo(), src_gpu + page,
                                            0x101000);
    Access::SetFlag(f.cache, src_image, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, src_image, ImageFlagBits::CpuModified);
    const auto dst_image = Access::Register(f.cache, MakeImageInfo(), dst_gpu + page,
                                            0x301000);
    Access::ClearFlag(f.cache, dst_image, ImageFlagBits::CpuModified);
    const auto dst_tail = Access::Register(f.cache, MakeImageInfo(), dst_gpu + 3 * page,
                                           0x303000);
    Access::ClearFlag(f.cache, dst_tail, ImageFlagBits::CpuModified);

    f.cache.WriteDmaCopy(src_gpu, dst_gpu, extent, f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, extent), {});

    CHECK_FALSE(Access::HasFlag(f.cache, dst_image, ImageFlagBits::GpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, dst_image, ImageFlagBits::CpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, dst_tail, ImageFlagBits::GpuModified));
    CHECK(Access::HasFlag(f.cache, dst_tail, ImageFlagBits::CpuModified));
}

TEST_CASE("TextureCache: WriteDmaCopy keeps GPU-current bytes outside a partial copy",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x600000;
    constexpr DAddr src_dev = 0x100000, dst_dev = 0x300000;
    constexpr u64 extent = 0x8000;
    f.memory.Map(src_gpu, src_dev, extent, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, dst_dev, extent, Tegra::PTEKind::PITCH, false);

    const auto dst_image = Access::Register(f.cache, MakeImageInfo(), dst_gpu, dst_dev);
    Access::SetFlag(f.cache, dst_image, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, dst_image, ImageFlagBits::CpuModified);

    SECTION("a partial copy keeps the GPU-current image unmarked") {
        f.cache.WriteDmaCopy(src_gpu, dst_gpu, 0x1000, f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, 0x1000), {});
        CHECK(Access::HasFlag(f.cache, dst_image, ImageFlagBits::GpuModified));
        CHECK_FALSE(Access::HasFlag(f.cache, dst_image, ImageFlagBits::CpuModified));
    }
    SECTION("a fully covering copy marks the image CPU-modified") {
        f.cache.WriteDmaCopy(src_gpu, dst_gpu, extent, f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, extent), {});
        CHECK(Access::HasFlag(f.cache, dst_image, ImageFlagBits::CpuModified));
    }
    SECTION("an unmapped destination rejects without touching images") {
        f.cache.WriteDmaCopy(src_gpu, 0x800000, extent, f.memory.GetSubmappedCopyPieces(src_gpu, 0x800000, extent), {});
        CHECK(Access::HasFlag(f.cache, dst_image, ImageFlagBits::GpuModified));
        CHECK_FALSE(Access::HasFlag(f.cache, dst_image, ImageFlagBits::CpuModified));
    }
}

TEST_CASE("TextureCache: WriteDmaCopy tracks GPU-current sources across aliased GPU views",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr src_gpu_alias = 0x800000, dst_gpu = 0x500000, img_gpu = 0x400000;
    constexpr DAddr src_dev = 0x100000, dst_dev = 0x200000;
    constexpr u64 extent = 0x2000;
    f.memory.Map(img_gpu, src_dev, extent, Tegra::PTEKind::PITCH, false);
    f.memory.Map(src_gpu_alias, src_dev, extent, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, dst_dev, extent, Tegra::PTEKind::PITCH, false);

    const auto src_image = Access::Register(f.cache, MakeImageInfo(), img_gpu, src_dev);
    Access::SetFlag(f.cache, src_image, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, src_image, ImageFlagBits::CpuModified);
    const auto dst_image = Access::Register(f.cache, MakeImageInfo(), dst_gpu, dst_dev);
    Access::ClearFlag(f.cache, dst_image, ImageFlagBits::CpuModified);

    f.cache.WriteDmaCopy(src_gpu_alias, dst_gpu, extent,
                         f.memory.GetSubmappedCopyPieces(src_gpu_alias, dst_gpu, extent), {});

    CHECK_FALSE(Access::HasFlag(f.cache, dst_image, ImageFlagBits::GpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, dst_image, ImageFlagBits::CpuModified));
}

TEST_CASE("TextureCache: WriteDmaCopy checks physical coverage, not the GPU window",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x500000;
    constexpr DAddr src_dev = 0x100000, dst_dev = 0x300000, remapped_dev = 0x400000;
    constexpr u64 page = 0x1000, extent = 0x2000;
    f.memory.Map(src_gpu, src_dev, extent, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, dst_dev, page, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu + page, dst_dev + page, page, Tegra::PTEKind::PITCH, false);

    const auto dst_image = Access::Register(f.cache, MakeImageInfo(), dst_gpu, dst_dev);
    Access::SetFlag(f.cache, dst_image, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, dst_image, ImageFlagBits::CpuModified);

    f.memory.Map(dst_gpu + page, remapped_dev, page, Tegra::PTEKind::PITCH, false);
    f.cache.WriteDmaCopy(src_gpu, dst_gpu, extent,
                         f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, extent), {});

    CHECK(Access::HasFlag(f.cache, dst_image, ImageFlagBits::GpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, dst_image, ImageFlagBits::CpuModified));
}

TEST_CASE("TextureCache: WriteDmaCopy needs every registered sparse view covered",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x600000;
    constexpr DAddr src_dev = 0x100000, dev_a = 0x310000, dev_b = 0x320000, dev_c = 0x400000;
    constexpr u64 page = 0x1000, extent = 0x2000;
    f.memory.Map(src_gpu, src_dev, extent, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, dev_a, page, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu + page, dev_b, page, Tegra::PTEKind::PITCH, false);

    const auto dst_image = Access::RegisterSparse(f.cache, MakeImageInfo(), dst_gpu, dev_a);
    Access::SetFlag(f.cache, dst_image, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, dst_image, ImageFlagBits::CpuModified);

    f.memory.Map(dst_gpu + page, dev_c, page, Tegra::PTEKind::PITCH, false);
    f.cache.WriteDmaCopy(src_gpu, dst_gpu, extent,
                         f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, extent), {});
    CHECK(Access::HasFlag(f.cache, dst_image, ImageFlagBits::GpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, dst_image, ImageFlagBits::CpuModified));

    f.memory.Map(dst_gpu + page, dev_b, page, Tegra::PTEKind::PITCH, false);
    f.cache.WriteDmaCopy(src_gpu, dst_gpu, extent,
                         f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, extent), {});
    CHECK(Access::HasFlag(f.cache, dst_image, ImageFlagBits::CpuModified));
}

TEST_CASE("TextureCache: WriteDmaCopy leaves unheld images' authority and tick untouched",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x600000;
    constexpr DAddr src_dev = 0x100000, dst_dev = 0x300000;
    constexpr u64 page = 0x1000, extent = 0x4000;
    f.memory.Map(src_gpu, src_dev, extent, Tegra::PTEKind::PITCH, false);
    f.memory.Map(dst_gpu, dst_dev, extent, Tegra::PTEKind::PITCH, false);

    const auto dirty = Access::Register(f.cache, MakeImageInfo(), dst_gpu + page, dst_dev + page);
    Access::SetFlag(f.cache, dirty, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, dirty, ImageFlagBits::CpuModified);
    const auto clean = Access::Register(f.cache, MakeImageInfo(), dst_gpu + 3 * page,
                                        dst_dev + 3 * page);
    Access::ClearFlag(f.cache, clean, ImageFlagBits::CpuModified);
    const u64 dirty_tick = Access::ModificationTick(f.cache, dirty);
    const u64 dirty_alias_tick = Access::AliasModificationTick(f.cache, dirty);
    const u64 clean_tick = Access::ModificationTick(f.cache, clean);
    const u64 clean_alias_tick = Access::AliasModificationTick(f.cache, clean);

    const std::array<std::pair<DAddr, size_t>, 2> written{
        {{dst_dev + page, page}, {dst_dev + 3 * page, page}}};
    f.cache.WriteDmaCopy(src_gpu, dst_gpu, extent,
                         f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, extent), written);

    CHECK(Access::HasFlag(f.cache, dirty, ImageFlagBits::GpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, dirty, ImageFlagBits::CpuModified));
    CHECK(Access::ModificationTick(f.cache, dirty) == dirty_tick);
    CHECK(Access::AliasModificationTick(f.cache, dirty) == dirty_alias_tick);
    CHECK_FALSE(Access::HasFlag(f.cache, clean, ImageFlagBits::GpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, clean, ImageFlagBits::CpuModified));
    CHECK(Access::ModificationTick(f.cache, clean) == clean_tick);
    CHECK(Access::AliasModificationTick(f.cache, clean) == clean_alias_tick);
}

TEST_CASE("TextureCache: WriteDmaCopy stays fast over many pieces, runs and written ranges",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr u64 page = 0x1000, pages = 1024;
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x1000000;
    constexpr DAddr src_dev = 0x100000, dst_dev = 0x1000000;
    f.memory.Map(src_gpu, src_dev, pages * page, Tegra::PTEKind::PITCH, false);
    std::vector<std::pair<DAddr, size_t>> written;
    for (u64 index = 0; index < pages; ++index) {
        f.memory.Map(dst_gpu + index * page, dst_dev + 2 * index * page, page,
                     Tegra::PTEKind::PITCH, false);
        written.emplace_back(dst_dev + 2 * index * page, page);
    }
    auto info = MakeImageInfo();
    info.type = VideoCommon::ImageType::Linear;
    info.pitch = page;
    info.size = {page / 4, pages, 1};
    const auto image = Access::Register(f.cache, info, dst_gpu, dst_dev);
    Access::SetFlag(f.cache, image, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, image, ImageFlagBits::CpuModified);
    const auto pieces = f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, pages * page);
    REQUIRE(pieces.size() == pages);

    const auto begin = std::chrono::steady_clock::now();
    f.cache.WriteDmaCopy(src_gpu, dst_gpu, pages * page, pieces, written);
    const auto elapsed = std::chrono::steady_clock::now() - begin;

    CHECK(elapsed < std::chrono::milliseconds{250});
    CHECK(Access::HasFlag(f.cache, image, ImageFlagBits::GpuModified));
    CHECK_FALSE(Access::HasFlag(f.cache, image, ImageFlagBits::CpuModified));
}

TEST_CASE("TextureCache: WriteDmaCopy stays fast over a fragmented GPU-modified source",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr u64 page = 0x1000, pages = 8192;
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x10000000;
    constexpr DAddr src_dev = 0x100000, dst_dev = 0x10000000;
    for (u64 index = 0; index < pages; ++index) {
        f.memory.Map(src_gpu + index * page, src_dev + 2 * index * page, page,
                     Tegra::PTEKind::PITCH, false);
        f.memory.Map(dst_gpu + index * page, dst_dev + 2 * index * page, page,
                     Tegra::PTEKind::PITCH, false);
    }
    auto info = MakeImageInfo();
    info.type = VideoCommon::ImageType::Linear;
    info.pitch = page;
    info.size = {page / 4, pages, 1};
    const auto source = Access::Register(f.cache, info, src_gpu, src_dev);
    Access::SetFlag(f.cache, source, ImageFlagBits::GpuModified);
    Access::ClearFlag(f.cache, source, ImageFlagBits::CpuModified);
    const auto pieces = f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, pages * page);
    REQUIRE(pieces.size() == pages);

    const auto begin = std::chrono::steady_clock::now();
    f.cache.WriteDmaCopy(src_gpu, dst_gpu, pages * page, pieces, {});
    const auto elapsed = std::chrono::steady_clock::now() - begin;

    CHECK(elapsed < std::chrono::milliseconds{40});
    CHECK(Access::HasFlag(f.cache, source, ImageFlagBits::GpuModified));
}

TEST_CASE("TextureCache: an image from another address space is found only on the same backing",
          "[video_core][texture_cache]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr u64 page = 0x1000;
    constexpr GPUVAddr gpu = 0x400000;
    constexpr DAddr dev = 0x100000;
    f.memory.Map(gpu, dev, 2 * page, Tegra::PTEKind::PITCH, false);
    f.other_memory.Map(gpu, dev, page, Tegra::PTEKind::PITCH, false);
    f.other_memory.Map(gpu + page, dev + 2 * page, page, Tegra::PTEKind::PITCH, false);
    auto linear = MakeImageInfo();
    linear.type = VideoCommon::ImageType::Linear;
    linear.pitch = page;
    linear.size = {page / 4, 2, 1};
    auto block = MakeImageInfo();
    block.size = {16, 128, 1};
    REQUIRE(VideoCommon::CalculateGuestSizeInBytes(block) == 2 * page);
    for (const auto& info : {linear, block}) {
        f.cache.BindToChannel(1);
        const auto image = Access::Register(f.cache, info, gpu, dev);
        CHECK(Access::Find(f.cache, info, gpu) == image);
        CHECK(Access::FindDma(f.cache, info, gpu) == image);

        f.cache.BindToChannel(2);
        CHECK_FALSE(Access::Find(f.cache, info, gpu));
        CHECK_FALSE(Access::FindDma(f.cache, info, gpu));
        f.other_memory.Map(gpu + page, dev + page, page, Tegra::PTEKind::PITCH, false);
        CHECK(Access::Find(f.cache, info, gpu) == image);
        CHECK(Access::FindDma(f.cache, info, gpu) == image);
        f.other_memory.Map(gpu + page, dev + 2 * page, page, Tegra::PTEKind::PITCH, false);
        Access::Unregister(f.cache, image);
    }
}

TEST_CASE("TextureCache: WriteDmaCopy merges touching pieces and overlapping held ranges",
          "[video_core][texture_cache][dma_copy]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr u64 page = 0x1000, pages = 8;
    constexpr GPUVAddr src_gpu = 0x400000, dst_gpu = 0x1000000;
    constexpr DAddr src_dev = 0x100000, dst_dev = 0x1000000;
    for (u64 index = 0; index < pages; ++index) {
        f.memory.Map(src_gpu + index * page, src_dev + 2 * index * page, page,
                     Tegra::PTEKind::PITCH, false);
    }
    f.memory.Map(dst_gpu, dst_dev, 2 * pages * page, Tegra::PTEKind::PITCH, false);
    const auto pieces = f.memory.GetSubmappedCopyPieces(src_gpu, dst_gpu, pages * page);
    REQUIRE(pieces.size() == pages);

    SECTION("pieces that touch cover a GPU-modified image as one range") {
        auto info = MakeImageInfo();
        info.type = VideoCommon::ImageType::Linear;
        info.pitch = page;
        info.size = {page / 4, pages, 1};
        const auto image = Access::Register(f.cache, info, dst_gpu, dst_dev);
        Access::SetFlag(f.cache, image, ImageFlagBits::GpuModified);
        Access::ClearFlag(f.cache, image, ImageFlagBits::CpuModified);
        f.cache.WriteDmaCopy(src_gpu, dst_gpu, pages * page, pieces, {});
        CHECK(Access::HasFlag(f.cache, image, ImageFlagBits::CpuModified));
    }
    SECTION("a held range inside a wider one still holds the image") {
        const auto image = Access::Register(f.cache, MakeImageInfo(), dst_gpu + 5 * page,
                                            dst_dev + 5 * page);
        Access::ClearFlag(f.cache, image, ImageFlagBits::CpuModified);
        const std::vector<std::pair<DAddr, size_t>> held{{dst_dev, 7 * page},
                                                         {dst_dev + page, page},
                                                         {dst_dev + 2 * page, page},
                                                         {dst_dev + 3 * page, page}};
        f.cache.WriteDmaCopy(src_gpu, dst_gpu, pages * page, pieces, held);
        CHECK_FALSE(Access::HasFlag(f.cache, image, ImageFlagBits::CpuModified));
    }
}

TEST_CASE("TextureCache: a flush spans only the device run it hits",
          "[video_core][texture_cache][flush]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture f;
    f.CreateChannels();
    f.cache.BindToChannel(1);
    constexpr u64 page = 0x1000;
    constexpr GPUVAddr gpu = 0x400000;
    constexpr DAddr first = 0x100000, second = 0x4100000;
    f.memory.Map(gpu, first, page, Tegra::PTEKind::PITCH, false);
    f.memory.Map(gpu + page, second, page, Tegra::PTEKind::PITCH, false);
    const auto image = Access::Register(f.cache, MakeImageInfo(), gpu, first);
    Access::SetFlag(f.cache, image, ImageFlagBits::GpuModified);

    const auto area = f.cache.GetFlushArea(second, page);
    REQUIRE(area);
    CHECK(area->start_address == second);
    CHECK(area->end_address == second + page);
    const auto head = f.cache.GetFlushArea(first + 0x800, 0x100);
    REQUIRE(head);
    CHECK(head->start_address == first);
    CHECK(head->end_address == first + page);
    const auto start = f.cache.GetFlushArea(first, 0x100);
    REQUIRE(start);
    CHECK(start->end_address == first + page);
}

TEST_CASE("TextureCache: a blocked unmap notification cannot reach images of a later mapping",
          "[video_core][texture_cache][address_space]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    Fixture fixture;
    LatchingRasterizer latching{fixture.gpu};
    latching.cache = &fixture.cache;
    fixture.memory.BindRasterizer(&latching);
    fixture.CreateChannels();
    fixture.cache.BindToChannel(1);
    constexpr GPUVAddr va_a = 0x400000, va_b = 0x600000;
    constexpr DAddr dev_a = 0x20000;
    constexpr u64 extent = 0x10000;

    for (const DAddr dev_b : {dev_a, DAddr{0x40000}}) {
        fixture.memory.Map(va_a, dev_a, extent, Tegra::PTEKind::PITCH, false);
        const auto image_a = Access::Register(fixture.cache, MakeImageInfo(), va_a, dev_a);
        Access::SetFlag(fixture.cache, image_a, ImageFlagBits::GpuModified);
        REQUIRE(Access::PagedImages(fixture.cache, 0) == 1);

        latching.first_unmap_entered.store(false, std::memory_order_release);
        latching.release_first_unmap.store(false, std::memory_order_release);
        latching.hold_first_unmap.store(true, std::memory_order_release);
        std::thread unmapper([&] {
            fixture.memory.Unmap(va_a, extent);
        });
        while (!latching.first_unmap_entered.load(std::memory_order_acquire)) {
        }
        CHECK_FALSE(fixture.memory.GpuToCpuAddress(va_a).has_value());
        CHECK(Access::PagedImages(fixture.cache, 0) == 1);

        std::atomic<bool> map_done{false};
        std::thread remapper([&] {
            fixture.memory.Map(va_b, dev_b, extent, Tegra::PTEKind::PITCH, false);
            map_done.store(true, std::memory_order_release);
        });
        for (int spin = 0; spin < 200; ++spin) {
            std::this_thread::yield();
        }
        CHECK_FALSE(map_done.load(std::memory_order_acquire));

        latching.release_first_unmap.store(true, std::memory_order_release);
        unmapper.join();
        remapper.join();
        CHECK(map_done.load(std::memory_order_acquire));
        CHECK(latching.unmaps.load() == 1);
        CHECK(Access::PagedImages(fixture.cache, 0) == 0);

        const auto image_b = Access::Register(fixture.cache, MakeImageInfo(), va_b, dev_b);
        Access::SetFlag(fixture.cache, image_b, ImageFlagBits::GpuModified);
        CHECK(Access::PagedImages(fixture.cache, 0) == 1);
        CHECK(Access::HasFlag(fixture.cache, image_b, ImageFlagBits::GpuModified));
        CHECK(fixture.memory.GpuToCpuAddress(va_b) == dev_b);

        fixture.memory.Unmap(va_b, extent);
        latching.unmaps.store(0);
    }
}

namespace {

struct DeferringRasterizer : Null::RasterizerNull {
    using RasterizerNull::RasterizerNull;
    void UnmapMemory(DAddr addr, u64 size) override {
        Deliver([this, addr, size] { cache->UnmapMemory(addr, size); });
    }
    void ModifyGPUMemory(size_t as_id, GPUVAddr addr, u64 size) override {
        Deliver([this, as_id, addr, size] { cache->UnmapGPUMemory(as_id, addr, size); });
    }
    void Deliver(std::function<void()> callback) {
        if (defer) {
            pending.push_back(std::move(callback));
        } else {
            callback();
        }
    }
    void DeliverPending() {
        auto callbacks = std::move(pending);
        pending.clear();
        for (auto& callback : callbacks) {
            callback();
        }
    }
    Cache* cache{};
    bool defer{};
    std::vector<std::function<void()>> pending;
};

struct TextureCacheModel : ContentObserver {
    static constexpr GPUVAddr gpu_base = 0x400000;
    static constexpr u32 gpu_pages = 8;
    static constexpr u32 block_pages = 4;
    static constexpr u32 linear_page = 4;
    static constexpr u32 linear_pages = 3;
    static constexpr DAddr device_base = 0x100000;
    static constexpr u32 device_pages = 10;
    static constexpr u64 page_size = 0x1000;

    struct Shape {
        u32 first_page{};
        u32 pages_per_layer{1};
        u32 layers{1};
        bool linear{};
        bool sparse{};

        u32 Pages() const {
            return pages_per_layer * layers;
        }
    };

    TextureCacheModel(Core::System& system_, Tegra::MaxwellDeviceMemoryManager& device_,
                      Common::PageTable& table_, u64 guest_base_, u32 seed, bool two_spaces_)
        : system{system_}, device{device_}, table{table_}, guest_base{guest_base_}, rng{seed},
          two_spaces{two_spaces_}, gpu{system, false, false}, rasterizer{gpu},
          cache{runtime, device} {
        memory = std::make_shared<Tegra::MemoryManager>(system, device);
        memory->BindRasterizer(&rasterizer);
        rasterizer.cache = &cache;
        channel.memory_manager = memory.get();
        channel.Init(system, 0);
        cache.CreateChannel(channel);
        cache.BindToChannel(1);
        log = fmt::format("seed {}: ", seed);
        for (u32 page = 0; page < device_pages; ++page) {
            const u8 value = static_cast<u8>(0x10 + page);
            const std::vector<u8> bytes(page_size, value);
            device.WriteBlockUnsafe(DevicePage(page), bytes.data(), bytes.size());
            truth[page] = device_value[page] = value;
            accepted[page] = {value};
        }
        std::iota(parent.begin(), parent.end(), 0U);
        pages_per_layer = 1 + rng() % 2;
        for (u32 page = 0; page < gpu_pages; ++page) {
            const u32 target = *FreeDevicePage(page);
            memory->Map(GpuPage(page), DevicePage(target), page_size, Tegra::PTEKind::PITCH, false);
            current()[page] = target;
            log += fmt::format("g{}->d{} ", page, target);
        }
        if (two_spaces) {
            second_memory = std::make_shared<Tegra::MemoryManager>(system, device);
            second_memory->BindRasterizer(&rasterizer);
            second_channel.memory_manager = second_memory.get();
            second_channel.Init(system, 0);
            cache.CreateChannel(second_channel);
            active = 1;
            log += "s1 ";
            for (u32 page = 0; page < gpu_pages; ++page) {
                const u32 target = *FreeDevicePage(page);
                second_memory->Map(GpuPage(page), DevicePage(target), page_size,
                                   Tegra::PTEKind::PITCH, false);
                current()[page] = target;
                log += fmt::format("g{}->d{} ", page, target);
            }
            active = 0;
            cache.BindToChannel(1);
        }
        log += "; ";
        content_observer = this;
    }

    ~TextureCacheModel() {
        content_observer = nullptr;
    }

    static DAddr DevicePage(u32 page) {
        return device_base + page * page_size;
    }

    static GPUVAddr GpuPage(u32 page) {
        return gpu_base + page * page_size;
    }

    u32 GpuNode(u32 page) const {
        return active * gpu_pages + page;
    }

    static u32 DeviceNode(u32 page) {
        return 2 * gpu_pages + page;
    }

    std::array<std::optional<u32>, gpu_pages>& current() {
        return spaces[active];
    }

    Tegra::MemoryManager& ActiveMemory() {
        return active == 0 ? *memory : *second_memory;
    }

    void SwitchSpace() {
        active ^= 1;
        Log("switch to s{}", active);
        cache.BindToChannel(active + 1);
    }

    static VideoCommon::ImageInfo Info(const Shape& shape) {
        auto info = MakeImageInfo();
        info.size = {16, 64 * shape.pages_per_layer, 1};
        info.resources.layers = static_cast<s32>(shape.layers);
        if (shape.linear) {
            info.type = VideoCommon::ImageType::Linear;
            info.pitch = 64;
        }
        info.is_sparse = shape.sparse;
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
        return info;
    }

    Shape RandomShape() {
        Shape shape;
        shape.linear = rng() % 4 == 0;
        if (shape.linear) {
            shape.first_page = linear_page;
            shape.pages_per_layer = 1 + rng() % linear_pages;
            return shape;
        }
        const u32 slots = block_pages / pages_per_layer;
        shape.pages_per_layer = pages_per_layer;
        shape.layers = 1 + rng() % slots;
        shape.first_page = pages_per_layer * (rng() % (slots - shape.layers + 1));
        shape.sparse = rng() % 3 == 0;
        return shape;
    }

    std::optional<u32> FreeDevicePage(u32 gpu_page) {
        const bool block_page = gpu_page < block_pages;
        const auto& other_space = spaces[active ^ 1];
        std::vector<u32> free;
        for (u32 page = 0; page < device_pages; ++page) {
            const bool same_format_side = !two_spaces || (page < device_pages / 2) == block_page;
            const auto other_gpu_page = std::ranges::find(other_space, std::optional<u32>{page});
            const bool same_offset_in_other_space =
                other_gpu_page == other_space.end() || other_gpu_page - other_space.begin() == gpu_page;
            if (same_format_side && same_offset_in_other_space &&
                std::ranges::find(current(), std::optional<u32>{page}) == current().end()) {
                free.push_back(page);
            }
        }
        if (free.empty()) {
            return std::nullopt;
        }
        return free[rng() % free.size()];
    }

    u32 Find(u32 node) {
        while (parent[node] != node) {
            node = parent[node] = parent[parent[node]];
        }
        return node;
    }

    void Join(u32 lhs, u32 rhs) {
        parent[Find(lhs)] = Find(rhs);
    }

    void Touch(const Shape& shape) {
        for (u32 index = 0; index < shape.Pages(); ++index) {
            const u32 page = shape.first_page + index;
            Join(GpuNode(page), GpuNode(shape.first_page));
            if (current()[page]) {
                Join(DeviceNode(*current()[page]), GpuNode(page));
            }
        }
    }

    bool Pending(u32 page) const {
        return device_value[page] != truth[page];
    }

    void Loosen(u32 node) {
        const u32 root = Find(node);
        for (u32 page = 0; page < device_pages; ++page) {
            if (Find(DeviceNode(page)) == root && Pending(page)) {
                accepted[page].insert(device_value[page]);
            }
        }
    }

    void Uploaded(TestImage&) override {
        InjectRemap();
    }

    void Copied() override {
        InjectRemap();
    }

    void InjectRemap() {
        if (!inject) {
            return;
        }
        inject = false;
        const bool was_deferred = rasterizer.defer;
        rasterizer.defer = true;
        RandomRemap();
        rasterizer.defer = was_deferred;
    }

    void RandomRemap() {
        const u32 page = rng() % gpu_pages;
        const bool unmap_roll = rng() % 4 == 0;
        const std::optional<u32> target = FreeDevicePage(page);
        const bool unmap = unmap_roll || !target;
        Loosen(GpuNode(page));
        if (current()[page]) {
            Loosen(DeviceNode(*current()[page]));
        }
        if (unmap) {
            Log("unmap g{}", page);
            ActiveMemory().Unmap(GpuPage(page), page_size);
            current()[page].reset();
        } else {
            Log("map g{}->d{}", page, *target);
            ActiveMemory().Map(GpuPage(page), DevicePage(*target), page_size, Tegra::PTEKind::PITCH,
                               false);
            current()[page] = target;
        }
    }

    template <typename... Args>
    void Log(fmt::format_string<Args...> format, Args&&... args) {
        log += fmt::format(format, std::forward<Args>(args)...);
        log += rasterizer.defer ? "(deferred); " : "; ";
    }

    std::string Describe(const Shape& shape) const {
        return fmt::format("g{} {}{}x{}{}", shape.first_page, shape.linear ? "linear " : "",
                           shape.layers, shape.pages_per_layer, shape.sparse ? " sparse" : "");
    }

    struct Violation {
        std::string log;
        std::string detail;
    };

    template <typename Describe>
    void Expect(bool holds, Describe&& describe) const {
        if (!holds) {
            throw Violation{log, describe()};
        }
    }

    std::string Accepted(u32 page) const {
        std::string text;
        for (const u8 value : accepted[page]) {
            text += fmt::format("{:#x} ", value);
        }
        return text;
    }

    std::optional<std::pair<VideoCommon::ImageId, Shape>> Use(bool modification) {
        const Shape shape = RandomShape();
        const bool settled = rasterizer.pending.empty();
        inject = !modification && rng() % 3 == 0;
        Log("{} {}{}", modification ? "write" : "sample", Describe(shape), inject ? " inject" : "");
        Touch(shape);
        const auto image_id =
            VideoCommon::TextureCacheTestAccess::FindOrInsert(cache, Info(shape), GpuPage(shape.first_page));
        if (image_id) {
            cache.PrepareImage(image_id, modification, false);
        }
        inject = false;
        CheckWrites();
        if (!image_id) {
            return std::nullopt;
        }
        if (!modification && settled && rasterizer.pending.empty()) {
            CheckSample(image_id, shape);
        }
        return std::make_pair(image_id, shape);
    }

    void CheckSample(VideoCommon::ImageId image_id, const Shape& shape) {
        const TestImage& image = VideoCommon::TextureCacheTestAccess::GetImage(cache, image_id);
        const u64 offset = GpuPage(shape.first_page) - image.gpu_addr;
        for (u32 index = 0; index < shape.Pages(); ++index) {
            const u32 page = shape.first_page + index;
            if (!current()[page]) {
                continue;
            }
            const u32 target = *current()[page];
            const size_t begin = offset + index * page_size;
            const bool present = image.content.size() >= begin + page_size;
            const u8 value = present ? image.content[begin] : u8{0x5A};
            const bool uniform =
                present && std::all_of(image.content.begin() + begin,
                                       image.content.begin() + begin + page_size,
                                       [value](u8 byte) { return byte == value; });
            Expect(uniform && accepted[target].contains(value), [&] {
                return fmt::format("sampled g{} (d{}) holds {}, the model accepts {}", page, target,
                                   uniform ? fmt::format("{:#x}", value) : "mixed bytes",
                                   Accepted(target));
            });
        }
    }

    void GpuWrite() {
        if (!rasterizer.pending.empty()) {
            return;
        }
        const auto used = Use(true);
        if (!used) {
            return;
        }
        const auto& [image_id, shape] = *used;
        const u8 value = next_value++;
        TestImage& image = VideoCommon::TextureCacheTestAccess::GetImage(cache, image_id);
        const u64 offset = GpuPage(shape.first_page) - image.gpu_addr;
        const u64 end = offset + shape.Pages() * page_size;
        if (image.content.size() < end) {
            image.content.resize(std::max<size_t>(end, image.unswizzled_size_bytes), u8{0x5A});
        }
        std::fill(image.content.begin() + offset, image.content.begin() + end, value);
        for (u32 index = 0; index < shape.Pages(); ++index) {
            if (const auto target = current()[shape.first_page + index]) {
                truth[*target] = value;
                accepted[*target] = {value};
            }
        }
        Log("  value {:#x}", value);
    }

    void Flush() {
        const u32 page = rng() % device_pages;
        const bool settled = rasterizer.pending.empty();
        Log("flush d{}", page);
        DAddr begin = DevicePage(page);
        DAddr end = begin + page_size;
        if (const auto area = cache.GetFlushArea(begin, page_size)) {
            begin = std::min<DAddr>(begin, area->start_address);
            end = std::max<DAddr>(end, area->end_address);
        }
        cache.DownloadMemory(begin, end - begin);
        CheckWrites();
        std::array<std::vector<u8>, device_pages> flushed;
        std::array<bool, device_pages> modified{};
        for (u32 index = 0; index < device_pages; ++index) {
            flushed[index] = Bytes(index);
            modified[index] = cache.IsRegionGpuModified(DevicePage(index), page_size);
        }
        cache.DownloadMemory(begin, end - begin);
        for (u32 index = 0; index < device_pages; ++index) {
            Expect(Bytes(index) == flushed[index], [&] {
                return fmt::format("a repeated flush rewrote d{} from {:#x} to {:#x}", index,
                                   flushed[index][0], Bytes(index)[0]);
            });
            Expect(cache.IsRegionGpuModified(DevicePage(index), page_size) == modified[index], [&] {
                return fmt::format("a repeated flush changed whether d{} is GPU-modified", index);
            });
        }
        if (!settled) {
            return;
        }
        Expect(accepted[page].contains(device_value[page]), [&] {
            return fmt::format("flush left d{} at {:#x}, the model accepts {}", page,
                               device_value[page], Accepted(page));
        });
    }

    void Dirty() {
        const u32 page = rng() % device_pages;
        Log("dirty d{}", page);
        if (!rasterizer.pending.empty() || accepted[page].contains(device_value[page])) {
            return;
        }
        Expect(cache.IsRegionGpuModified(DevicePage(page), page_size), [&] {
            return fmt::format("d{} lacks the GPU write {:#x}, but is not reported GPU-modified",
                               page, truth[page]);
        });
    }

    void DeviceUnmap() {
        const u32 page = rng() % device_pages;
        Log("device unmap d{}", page);
        Loosen(DeviceNode(page));
        cache.UnmapMemory(DevicePage(page), page_size);
        Expect(!Tracked(page), [&] { return fmt::format("d{} stays tracked after its unmap", page); });
    }

    std::vector<u8> Bytes(u32 page) const {
        std::vector<u8> bytes(page_size);
        device.ReadBlockUnsafe(DevicePage(page), bytes.data(), bytes.size());
        return bytes;
    }

    bool Tracked(u32 page) const {
        const auto& entry = table.entries.GetOrDefault((guest_base + page * page_size) >> 12);
        return entry.Type() == Common::PageType::RasterizerCachedMemory;
    }

    void CheckWrites() {
        for (u32 page = 0; page < device_pages; ++page) {
            const auto bytes = Bytes(page);
            const u8 value = bytes[0];
            const bool uniform = std::ranges::all_of(bytes, [value](u8 byte) { return byte == value; });
            if (uniform && value == device_value[page]) {
                continue;
            }
            Expect(uniform && accepted[page].contains(value), [&] {
                return fmt::format("d{} changed to {}, the model accepts {}", page,
                                   uniform ? fmt::format("{:#x}", value) : "mixed bytes",
                                   Accepted(page));
            });
            device_value[page] = value;
            if (value == truth[page]) {
                accepted[page] = {value};
            }
        }
    }

    void Step() {
        if (two_spaces && rng() % 8 == 0) {
            SwitchSpace();
        }
        switch (rng() % 12) {
        case 0:
        case 1:
            rasterizer.defer = rng() % 2 == 0;
            RandomRemap();
            rasterizer.defer = false;
            break;
        case 2:
            Log("deliver");
            rasterizer.DeliverPending();
            break;
        case 3:
        case 4:
        case 5:
            Use(false);
            break;
        case 6:
        case 7:
            GpuWrite();
            break;
        case 8:
        case 9:
            Flush();
            break;
        case 10:
            Dirty();
            break;
        default:
            DeviceUnmap();
            break;
        }
        CheckWrites();
    }

    void Release() {
        rasterizer.DeliverPending();
        for (u32 page = 0; page < device_pages; ++page) {
            cache.UnmapMemory(DevicePage(page), page_size);
        }
    }

    void Finish() {
        Log("finish");
        Release();
        for (u32 page = 0; page < device_pages; ++page) {
            Expect(!Tracked(page), [&] {
                return fmt::format("d{} stays tracked after every page was unmapped", page);
            });
        }
    }

    Core::System& system;
    Tegra::MaxwellDeviceMemoryManager& device;
    Common::PageTable& table;
    u64 guest_base;
    std::mt19937 rng;
    bool two_spaces;
    Tegra::GPU gpu;
    DeferringRasterizer rasterizer;
    TestRuntime runtime;
    std::shared_ptr<Tegra::MemoryManager> memory;
    Tegra::Control::ChannelState channel{1};
    std::shared_ptr<Tegra::MemoryManager> second_memory;
    Tegra::Control::ChannelState second_channel{2};
    Cache cache;
    std::array<std::array<std::optional<u32>, gpu_pages>, 2> spaces{};
    u32 active{};
    std::array<u8, device_pages> truth{};
    std::array<u8, device_pages> device_value{};
    std::array<std::set<u8>, device_pages> accepted{};
    std::array<u32, 2 * gpu_pages + device_pages> parent{};
    u32 pages_per_layer{1};
    bool inject{};
    u8 next_value{0x80};
    std::string log;
};

}

TEST_CASE("TextureCache: a flush writes every sharer of a picked image, except behind a refused one",
          "[video_core][texture_cache][flush]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 page = 0x1000, phys = 0x80000, guest = 0x200000, extent = 10 * page;
    constexpr DAddr device_base = 0x100000;
    constexpr GPUVAddr gpu_base = 0x400000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager device(system.DeviceMemory());
    device.Map(device_base, guest, extent, device.RegisterProcess(&cpu));
    for (u64 index = 0; index < 10; ++index) {
        const std::vector<u8> bytes(page, static_cast<u8>(0x10 + index));
        device.WriteBlockUnsafe(device_base + index * page, bytes.data(), bytes.size());
    }
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    TestRuntime runtime;
    Cache cache{runtime, device};
    auto memory = std::make_shared<Tegra::MemoryManager>(system, device);
    memory->BindRasterizer(&rasterizer);
    Tegra::Control::ChannelState channel{1};
    channel.memory_manager = memory.get();
    channel.Init(system, 0);
    cache.CreateChannel(channel);
    cache.BindToChannel(1);

    const auto map = [&](u64 gpu_page, u64 device_page) {
        memory->Map(gpu_base + gpu_page * page, device_base + device_page * page, page,
                    Tegra::PTEKind::PITCH, false);
    };
    const auto image = [&](u64 gpu_page, std::initializer_list<u64> device_pages, u64 tick,
                           u8 value) {
        u64 index = 0;
        for (const u64 device_page : device_pages) {
            map(gpu_page + index++, device_page);
        }
        auto info = MakeImageInfo();
        info.type = VideoCommon::ImageType::Linear;
        info.pitch = page;
        info.size = {page / 4, static_cast<u32>(device_pages.size()), 1};
        const auto id = Access::Register(cache, info, gpu_base + gpu_page * page,
                                         device_base + *device_pages.begin() * page);
        Access::ClearFlag(cache, id, ImageFlagBits::CpuModified);
        Access::SetFlag(cache, id, ImageFlagBits::GpuModified);
        Access::SetModificationTick(cache, id, tick);
        auto& content = Access::GetImage(cache, id).content;
        content.assign(device_pages.size() * page, value);
        return id;
    };
    const auto at = [&](u64 device_page) {
        u8 value{};
        device.ReadBlockUnsafe(device_base + device_page * page, &value, 1);
        return value;
    };
    const auto a = image(0, {0, 5}, 1, 0xA0);
    const auto b = image(2, {1, 4}, 2, 0xB0);
    const auto c = image(4, {4}, 3, 0xC0);
    const auto d = image(5, {5}, 4, 0xD0);
    const auto f = image(7, {2}, 5, 0xF0);
    const auto e = image(6, {2}, 9, 0xE0);
    map(6, 9);

    for (int flush = 0; flush < 2; ++flush) {
        INFO("flush " << flush);
        cache.DownloadMemory(device_base, 3 * page);

        CHECK(at(0) == 0xA0);
        CHECK(at(1) == 0xB0);
        CHECK(at(4) == 0xC0);
        CHECK(at(5) == 0xD0);
        CHECK(at(2) == 0x12);
        CHECK(at(9) == 0x19);
        for (const auto id : {a, b, c, d}) {
            CHECK_FALSE(Access::HasFlag(cache, id, ImageFlagBits::GpuModified));
        }
        CHECK(Access::HasFlag(cache, e, ImageFlagBits::GpuModified));
        CHECK(Access::HasFlag(cache, f, ImageFlagBits::GpuModified));
    }

    struct RemapOnDownload : ContentObserver {
        std::function<void()> remap;
        void Uploaded(TestImage&) override {}
        void Copied() override {}
        void Downloaded() override {
            if (remap) {
                std::exchange(remap, nullptr)();
            }
        }
    } observer;
    content_observer = &observer;
    SCOPE_EXIT { content_observer = nullptr; };
    const auto g = image(8, {3}, 10, 0x30);
    observer.remap = [&] { map(8, 6); };
    cache.DownloadMemory(device_base + 3 * page, page);
    CHECK(at(3) == 0x13);
    CHECK(at(6) == 0x16);
    CHECK(Access::HasFlag(cache, g, ImageFlagBits::GpuModified));
}

TEST_CASE("TextureCache: random remaps keep sampled and flushed bytes equal to a memory model",
          "[video_core][texture_cache][model][expect]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000;
    constexpr u64 extent = TextureCacheModel::device_pages * TextureCacheModel::page_size;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager device(system.DeviceMemory());
    const auto asid = device.RegisterProcess(&cpu);
    device.Map(TextureCacheModel::device_base, guest, extent, asid);

    std::vector<u32> seeds(3000);
    std::iota(seeds.begin(), seeds.end(), 1U);
    seeds.insert(seeds.end(), {3328, 4219, 4600, 4690, 5124, 5387, 6501, 6776, 6784, 7359, 7542,
                               7717, 7984, 8112, 8171});
    std::vector<u32> two_space_seeds(1000);
    std::iota(two_space_seeds.begin(), two_space_seeds.end(), 1U);
    bool full_two_space_run = true;
    if (const char* seed = std::getenv("ORCHID_TEXTURE_MODEL_SEED")) {
        seeds = {static_cast<u32>(std::strtoul(seed, nullptr, 0))};
        two_space_seeds.clear();
        full_two_space_run = false;
    }
    if (const char* seed = std::getenv("ORCHID_TEXTURE_MODEL_TWO_SPACE_SEED")) {
        two_space_seeds = {static_cast<u32>(std::strtoul(seed, nullptr, 0))};
        seeds.clear();
        full_two_space_run = false;
    }
    const std::map<u32, std::string> lossy_alias_seeds{
        {1269, "sampled g4 (d1) holds 0x81, the model accepts 0x11 0x82 "},
        {3328, "sampled g4 (d9) holds 0x81, the model accepts 0x19 0x84 "},
        {4219, "sampled g4 (d5) holds 0x80, the model accepts 0x15 0x81 "},
        {4600, "d2 changed to 0x80, the model accepts 0x12 0x81 "},
        {6501, "sampled g4 (d0) holds 0x82, the model accepts 0x10 0x84 "},
        {6776, "d2 changed to 0x80, the model accepts 0x12 0x83 "},
        {6784, "d2 changed to 0x80, the model accepts 0x12 0x82 "},
        {7359, "sampled g4 (d0) holds 0x81, the model accepts 0x10 0x83 "},
        {7542, "sampled g4 (d2) holds 0x80, the model accepts 0x12 0x81 "},
        {7717, "d7 changed to 0x80, the model accepts 0x17 0x81 "},
        {7984, "d8 changed to 0x80, the model accepts 0x18 0x82 "},
        {8112, "d5 changed to 0x82, the model accepts 0x15 0x83 "},
        {8171, "d4 changed to 0x80, the model accepts 0x14 0x84 "},
    };
    std::string two_space_gaps;
    const auto run = [&](u32 seed, bool two_spaces, const std::map<u32, std::string>& lossy) {
        TextureCacheModel model{system, device, table, guest, seed, two_spaces};
        std::optional<TextureCacheModel::Violation> violation;
        try {
            for (int step = 0; step < 32; ++step) {
                model.Step();
            }
            model.Finish();
        } catch (const TextureCacheModel::Violation& found) {
            violation = found;
            model.Release();
        }
        if (two_spaces && full_two_space_run) {
            if (violation) {
                const auto& detail = violation->detail;
                two_space_gaps += fmt::format("{}: {}\n", seed,
                                              detail.substr(0, detail.find_last_not_of(' ') + 1));
            }
            return;
        }
        const auto known = lossy.find(seed);
        INFO((two_spaces ? "two address spaces" : "one address space"));
        INFO((violation ? violation->log : std::string{}));
        INFO((violation ? violation->detail : std::string{"no violation"}));
        if (known == lossy.end()) {
            REQUIRE_FALSE(violation);
        } else {
            REQUIRE(violation);
            REQUIRE(violation->detail == known->second);
        }
    };
    for (const u32 seed : seeds) {
        run(seed, false, lossy_alias_seeds);
    }
    for (const u32 seed : two_space_seeds) {
        run(seed, true, {});
    }
    if (full_two_space_run) {
        Tests::CheckExpect("texture_cache_two_space_gaps.txt", two_space_gaps);
    }
}

namespace {

struct CopyCounter : ContentObserver {
    void Uploaded(TestImage&) override {
        ++uploads;
    }
    void Copied() override {
        ++copies;
    }
    int uploads{};
    int copies{};
};

template <class TextureCache>
void CommitImageViewsIfSplit(TextureCache& cache, std::span<VideoCommon::ImageViewInOut> views,
                             bool compute) {
    if constexpr (requires { cache.CommitImageViews(views, compute); }) {
        cache.CommitImageViews(views, compute);
    }
}

}

TEST_CASE("Pipelines: a rejected draw or dispatch leaves every write-side state untouched",
          "[video_core][texture_cache][buffer_cache][texel_reject]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    using VideoCommon::ImageFlagBits;
    using VideoCommon::ImageViewInOut;
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, extent = 0x60000, image_span = 0x10000;
    constexpr DAddr device_base = 0x100000, tic_dev = device_base;
    constexpr DAddr storage_dev = device_base + 0x40000, texel_dev = device_base + 0x50000;
    constexpr GPUVAddr tic_gpu = 0x400000, unwritten_gpu = 0x500000, tiled_gpu = 0x510000,
                       target_gpu = 0x520000, texel_gpu = 0x600000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager device(system.DeviceMemory());
    device.Map(device_base, guest, extent, device.RegisterProcess(&cpu));
    Tegra::GPU gpu{system, false, false};
    BindingRasterizer rasterizer{gpu};
    auto memory = std::make_shared<Tegra::MemoryManager>(system, device);
    memory->BindRasterizer(&rasterizer);
    memory->Map(tic_gpu, tic_dev, 0x1000, Tegra::PTEKind::PITCH, false);
    memory->Map(unwritten_gpu, device_base + 0x10000, 3 * image_span, Tegra::PTEKind::PITCH, false);
    memory->Map(texel_gpu, texel_dev, 0x1000, Tegra::PTEKind::PITCH, false);

    const auto make_tic = [](GPUVAddr address) {
        Tegra::Texture::TICEntry tic{};
        tic.format.Assign(Tegra::Texture::TextureFormat::R8);
        tic.r_type.Assign(Tegra::Texture::ComponentType::UNORM);
        tic.g_type.Assign(Tegra::Texture::ComponentType::UNORM);
        tic.b_type.Assign(Tegra::Texture::ComponentType::UNORM);
        tic.a_type.Assign(Tegra::Texture::ComponentType::UNORM);
        tic.header_version.Assign(Tegra::Texture::TICHeaderVersion::BlockLinear);
        tic.texture_type.Assign(Tegra::Texture::TextureType::Texture2D);
        tic.block_height.Assign(1);
        tic.width_minus_one.Assign(63);
        tic.height_minus_1.Assign(15);
        tic.address_low = static_cast<u32>(address);
        tic.address_high.Assign(static_cast<u32>(address >> 32));
        return tic;
    };
    const std::array tics{make_tic(unwritten_gpu), make_tic(tiled_gpu), make_tic(target_gpu)};
    device.WriteBlockUnsafe(tic_dev, tics.data(), sizeof(tics));

    TestRuntime runtime;
    Cache cache{runtime, device};
    Tegra::Control::ChannelState channel{1};
    channel.memory_manager = memory.get();
    channel.Init(system, 0);
    cache.CreateChannel(channel);
    cache.BindToChannel(1);
    auto& maxwell_regs = channel.payload->maxwell_3d.regs;
    maxwell_regs.tex_header.address_high = static_cast<u32>(tic_gpu >> 32);
    maxwell_regs.tex_header.address_low = static_cast<u32>(tic_gpu);
    maxwell_regs.tex_header.limit = 2;
    maxwell_regs.rt_control.count.Assign(1);
    maxwell_regs.rt[0].address_high = static_cast<u32>(target_gpu >> 32);
    maxwell_regs.rt[0].address_low = static_cast<u32>(target_gpu);
    maxwell_regs.rt[0].format = Tegra::RenderTargetFormat::R8_UNORM;
    auto& kepler_regs = channel.payload->kepler_compute.regs;
    kepler_regs.tic.address_high = static_cast<u32>(tic_gpu >> 32);
    kepler_regs.tic.address_low = static_cast<u32>(tic_gpu);
    kepler_regs.tic.limit = 2;

    const auto register_image = [&](GPUVAddr gpu_addr) {
        const auto id = Access::FindOrInsert(cache, VideoCommon::ImageInfo{tics[0]}, gpu_addr);
        Access::ClearFlag(cache, id, ImageFlagBits::CpuModified);
        Access::GetImage(cache, id).scale_rating = 3;
        return id;
    };
    const auto unwritten = register_image(unwritten_gpu);
    Access::MarkUnwrittenSparse(cache, unwritten);
    const auto tiled = register_image(tiled_gpu);
    Access::SetFlag(cache, tiled, ImageFlagBits::SparseTiles);
    Access::GetImage(cache, tiled).dirty_ranges = {{0, 0x100}};
    const auto target = register_image(target_gpu);

    const u64 old_sparse_low = Tegra::g_nx2_sparse_low.load();
    const u64 old_sparse_high = Tegra::g_nx2_sparse_high.load();
    Tegra::g_nx2_sparse_low.store(unwritten_gpu);
    Tegra::g_nx2_sparse_high.store(tiled_gpu + image_span);
    Tegra::Nx2SparseRegionCreated(unwritten_gpu, image_span, 0x1000);
    Tegra::Nx2SparseRegionCreated(tiled_gpu, image_span, 0x1000);
    SCOPE_EXIT {
        Tegra::Nx2SparseRegionDestroyed(unwritten_gpu);
        Tegra::Nx2SparseRegionDestroyed(tiled_gpu);
        Tegra::g_nx2_sparse_low.store(old_sparse_low);
        Tegra::g_nx2_sparse_high.store(old_sparse_high);
    };
    const bool old_ampere = Tegra::g_nx2_ampere.load();
    SCOPE_EXIT {
        Tegra::g_nx2_ampere.store(old_ampere);
    };
    Tegra::g_nx2_ampere.store(true);
    const auto nx2_bit = [](DAddr addr) {
        const u64 page = addr >> Tegra::Nx2WrittenPageBits;
        return std::pair<std::atomic<u64>&, u64>{Tegra::g_nx2_gpu_written_pages[page / 64],
                                                 u64{1} << (page % 64)};
    };
    for (const DAddr addr : {storage_dev, texel_dev}) {
        auto [word, bit] = nx2_bit(addr);
        word.fetch_and(~bit);
    }
    SCOPE_EXIT {
        for (const DAddr addr : {storage_dev, texel_dev}) {
            auto [word, bit] = nx2_bit(addr);
            word.fetch_and(~bit);
        }
    };

    FixtureRuntime buffer_runtime;
    buffer_runtime.current_tick = 7;
    auto buffers = std::make_unique<NativeFixtureCache>(device, buffer_runtime);
    buffers->SetAddressSpace(*memory);
    buffers->EnableChannelState();
    auto buffer_maxwell = std::make_unique<Tegra::Engines::Maxwell3D>(*memory);
    buffer_maxwell->dirty.flags.reset();
    buffers->SetMaxwell3D(buffer_maxwell.get());

    CopyCounter counter;
    content_observer = &counter;
    SCOPE_EXIT {
        content_observer = nullptr;
    };

    const bool compute = GENERATE(true, false);
    CAPTURE(compute);
    auto& buffer_channel = buffers->Channel();
    const VideoCommon::Binding storage{.device_addr = storage_dev, .size = 0x100};
    std::array<ImageViewInOut, 3> views{
        ImageViewInOut{.index = 0, .blacklist = true},
        ImageViewInOut{.index = 1, .blacklist = true},
        ImageViewInOut{.index = 2, .blacklist = false},
    };
    const auto configure = [&] {
        cache.SynchronizeDescriptors(compute);
        cache.FillImageViews(views, compute);
        if (compute) {
            buffers->UnbindComputeStorageBuffers();
            buffers->UnbindComputeTextureBuffers();
            buffer_channel.enabled_compute_storage_buffers = 1;
            buffer_channel.written_compute_storage_buffers = 1;
            buffer_channel.compute_storage_buffers[0] = storage;
            buffers->BindComputeTextureBuffer(
                0, texel_gpu, 0x100, VideoCore::Surface::PixelFormat::R32_UINT, true, true);
            buffers->UpdateComputeBuffers();
        } else {
            buffers->UnbindGraphicsStorageBuffers(0);
            buffers->UnbindGraphicsTextureBuffers(0);
            buffer_channel.enabled_storage_buffers[0] = 1;
            buffer_channel.written_storage_buffers[0] = 1;
            buffer_channel.storage_buffers[0][0] = storage;
            buffers->BindGraphicsTextureBuffer(
                0, 0, texel_gpu, 0x100, VideoCore::Surface::PixelFormat::R32_UINT, true, true);
            buffers->UpdateGraphicsBuffers(false);
        }
        if (!TexelBindingsLegal(*buffers, compute)) {
            return false;
        }
        CommitImageViewsIfSplit(cache, views, compute);
        if (compute) {
            buffers->BindHostComputeBuffers();
        } else {
            buffers->BindHostStageBuffers(0);
        }
        for (const ImageViewInOut& view : views) {
            if (view.blacklist) {
                cache.MarkModification(cache.GetImageView(view.id).image_id);
            }
        }
        return true;
    };
    const auto view_image = [&](size_t index) {
        return cache.GetImageView(views[index].id).image_id;
    };
    const u64 unwritten_tick = Access::ModificationTick(cache, unwritten);
    const u64 tiled_tick = Access::ModificationTick(cache, tiled);
    const u64 target_tick = Access::ModificationTick(cache, target);
    REQUIRE(Tegra::Nx2SparseUnwritten(unwritten_gpu, image_span));
    REQUIRE(Tegra::Nx2SparseUnwritten(tiled_gpu, image_span));

    SECTION("a rejected texel binding prepares no image and marks no buffer") {
        buffer_runtime.reject_texel = true;
        CHECK_FALSE(configure());
        CHECK(Tegra::Nx2SparseUnwritten(unwritten_gpu, image_span));
        CHECK(Tegra::Nx2SparseUnwritten(tiled_gpu, image_span));
        CHECK(view_image(0) == unwritten);
        CHECK(Access::HasFlag(cache, unwritten, ImageFlagBits::UnwrittenSparse));
        CHECK(Access::HasFlag(cache, unwritten, ImageFlagBits::Registered));
        CHECK_FALSE(Access::HasFlag(cache, unwritten, ImageFlagBits::Remapped));
        CHECK_FALSE(Access::HasFlag(cache, unwritten, ImageFlagBits::CpuModified));
        CHECK(view_image(1) == tiled);
        CHECK(Access::HasFlag(cache, tiled, ImageFlagBits::SparseTiles));
        CHECK(Access::GetImage(cache, tiled).tile_binds == 0);
        CHECK(Access::GetImage(cache, tiled).dirty_ranges.size() == 1);
        CHECK(view_image(2) == target);
        CHECK(counter.copies == 0);
        CHECK(counter.uploads == 0);
        CHECK(Access::GetImage(cache, unwritten).scale_rating == 3);
        CHECK(Access::GetImage(cache, tiled).scale_rating == 3);
        CHECK(Access::ModificationTick(cache, unwritten) == unwritten_tick);
        CHECK(Access::ModificationTick(cache, tiled) == tiled_tick);
        CHECK(Access::ModificationTick(cache, target) == target_tick);
        const auto storage_id = compute ? buffer_channel.compute_storage_buffers[0].buffer_id
                                        : buffer_channel.storage_buffers[0][0].buffer_id;
        const auto texel_id = compute ? buffer_channel.compute_texture_buffers[0].buffer_id
                                      : buffer_channel.texture_buffers[0][0].buffer_id;
        CHECK(buffers->BoundBufferById(storage_id).getWriteTick() == 0);
        CHECK(buffers->BoundBufferById(texel_id).getWriteTick() == 0);
        CHECK(buffer_runtime.storage_binds.empty());
        CHECK(buffer_runtime.texel_formats.empty());
        CHECK_FALSE(buffers->HasUncommittedFlushes());
        CHECK_FALSE(buffers->IsRegionGpuModified(storage_dev, 0x100));
        CHECK_FALSE(buffers->IsRegionGpuModified(texel_dev, 0x100));
        for (const DAddr addr : {storage_dev, texel_dev}) {
            auto [word, bit] = nx2_bit(addr);
            CHECK((word.load() & bit) == 0);
        }
    }

    SECTION("an accepted binding prepares the written images after validation") {
        runtime.created_image_flags = ImageFlagBits::SparseTiles;
        REQUIRE(configure());
        CHECK_FALSE(Access::HasFlag(cache, view_image(0), ImageFlagBits::SparseTiles));
        CHECK_FALSE(Tegra::Nx2SparseUnwritten(unwritten_gpu, image_span));
        CHECK_FALSE(Tegra::Nx2SparseUnwritten(tiled_gpu, image_span));
        CHECK(Access::HasFlag(cache, view_image(0), ImageFlagBits::Registered));
        CHECK_FALSE(Access::HasFlag(cache, view_image(0), ImageFlagBits::UnwrittenSparse));
        CHECK(view_image(1) == tiled);
        CHECK_FALSE(Access::HasFlag(cache, tiled, ImageFlagBits::SparseTiles));
        CHECK(Access::GetImage(cache, tiled).tile_binds == 1);
        CHECK(Access::GetImage(cache, tiled).dirty_ranges.empty());
        CHECK(Access::GetImage(cache, tiled).scale_rating == 0);
        CHECK(Access::ModificationTick(cache, tiled) > tiled_tick);
        CHECK(Access::ModificationTick(cache, target) == target_tick);
        CHECK(Access::GetImage(cache, target).scale_rating == 3);
        CHECK((view_image(2) == target) == compute);
        CHECK(counter.copies == (compute ? 0 : 1));
        CHECK(buffer_runtime.storage_binds.size() == 1);
        CHECK(buffers->IsRegionGpuModified(storage_dev, 0x100));
    }
}

TEST_CASE("Texture cache: committing views after a scale-down looks the views up again",
          "[texture_cache]") {
    using VideoCommon::ImageViewInOut;
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, extent = 0x20000;
    constexpr DAddr device_base = 0x100000, tic_dev = device_base;
    constexpr GPUVAddr tic_gpu = 0x400000, image_gpu = 0x500000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager device(system.DeviceMemory());
    device.Map(device_base, guest, extent, device.RegisterProcess(&cpu));
    Tegra::GPU gpu{system, false, false};
    BindingRasterizer rasterizer{gpu};
    auto memory = std::make_shared<Tegra::MemoryManager>(system, device);
    memory->BindRasterizer(&rasterizer);
    memory->Map(tic_gpu, tic_dev, 0x1000, Tegra::PTEKind::PITCH, false);
    memory->Map(image_gpu, device_base + 0x10000, 0x10000, Tegra::PTEKind::PITCH, false);
    Tegra::Texture::TICEntry tic{};
    tic.format.Assign(Tegra::Texture::TextureFormat::R8);
    tic.r_type.Assign(Tegra::Texture::ComponentType::UNORM);
    tic.g_type.Assign(Tegra::Texture::ComponentType::UNORM);
    tic.b_type.Assign(Tegra::Texture::ComponentType::UNORM);
    tic.a_type.Assign(Tegra::Texture::ComponentType::UNORM);
    tic.header_version.Assign(Tegra::Texture::TICHeaderVersion::BlockLinear);
    tic.texture_type.Assign(Tegra::Texture::TextureType::Texture2D);
    tic.block_height.Assign(1);
    tic.width_minus_one.Assign(63);
    tic.height_minus_1.Assign(15);
    tic.address_low = static_cast<u32>(image_gpu);
    tic.address_high.Assign(static_cast<u32>(image_gpu >> 32));
    device.WriteBlockUnsafe(tic_dev, &tic, sizeof(tic));
    TestRuntime runtime;
    Cache cache{runtime, device};
    Tegra::Control::ChannelState channel{1};
    channel.memory_manager = memory.get();
    channel.Init(system, 0);
    cache.CreateChannel(channel);
    cache.BindToChannel(1);
    const bool compute = GENERATE(true, false);
    CAPTURE(compute);
    auto& regs = channel.payload->maxwell_3d.regs;
    regs.tex_header.address_high = static_cast<u32>(tic_gpu >> 32);
    regs.tex_header.address_low = static_cast<u32>(tic_gpu);
    regs.tex_header.limit = 0;
    auto& kepler = channel.payload->kepler_compute.regs;
    kepler.tic.address_high = static_cast<u32>(tic_gpu >> 32);
    kepler.tic.address_low = static_cast<u32>(tic_gpu);
    kepler.tic.limit = 0;
    std::array<ImageViewInOut, 2> views{
        ImageViewInOut{.index = 0, .blacklist = true},
        ImageViewInOut{.index = 0, .blacklist = true},
    };
    cache.SynchronizeDescriptors(compute);
    cache.FillImageViews(views, compute);
    REQUIRE(views[0].id == views[1].id);
    const auto image_id = cache.GetImageView(views[0].id).image_id;
    REQUIRE(image_id != VideoCommon::NULL_IMAGE_ID);
    auto& image = VideoCommon::TextureCacheTestAccess::GetImage(cache, image_id);
    image.scale_down_pending = true;
    image.scale_downs_without_views = 0;
    CommitImageViewsIfSplit(cache, views, compute);
    CHECK_FALSE(image.scale_down_pending);
    CHECK(image.scale_downs_without_views == 0);
    CHECK(cache.GetImageView(views[0].id).image_id == image_id);
    CHECK(cache.GetImageView(views[1].id).image_id == image_id);
}

TEST_CASE("Sampled descriptors without a matching image subresource bind the null view",
          "[video_core][sampled_subresource_guard]") {
    using namespace Tegra::Texture;
    using namespace VideoCommon;
    using Access = TextureCacheTestAccess;
    Fixture fixture;
    fixture.CreateChannels();
    fixture.cache.BindToChannel(1);
    auto& cache = fixture.cache;
    constexpr GPUVAddr gpu_addr = 0x200000;
    constexpr DAddr cpu_addr = 0x20000;

    TICEntry config{};
    config.address_low = static_cast<u32>(gpu_addr);
    config.header_version.Assign(TICHeaderVersion::BlockLinear);
    config.texture_type.Assign(TextureType::Texture2DArray);
    config.format.Assign(TextureFormat::A8B8G8R8);
    config.r_type.Assign(ComponentType::UNORM);
    config.g_type.Assign(ComponentType::UNORM);
    config.b_type.Assign(ComponentType::UNORM);
    config.a_type.Assign(ComponentType::UNORM);
    config.width_minus_one.Assign(31);
    config.height_minus_1.Assign(7);
    config.depth_minus_1.Assign(1);

    const ImageInfo info{config};
    const auto id = Access::Register(cache, info, gpu_addr, cpu_addr);
    const auto& image = Access::GetImage(cache, id);
    REQUIRE(info.layer_stride > 64);
    config.address_low += 64;
    REQUIRE_FALSE(image.TryFindBase(config.Address()).has_value());
    CHECK(Access::CreateImageView(cache, config, id) == NULL_IMAGE_VIEW_ID);
    CHECK(image.image_view_ids.empty());
    CHECK_FALSE(True(image.flags & ImageFlagBits::Strong));

    config.address_low = static_cast<u32>(gpu_addr + info.layer_stride);
    config.depth_minus_1.Assign(0);
    const auto valid = Access::CreateImageView(cache, config, id);
    REQUIRE(valid != NULL_IMAGE_VIEW_ID);
    const auto& view = cache.GetImageView(valid);
    CHECK(view.image_id == id);
    CHECK(view.range.base.level == 0);
    CHECK(view.range.base.layer == 1);
    CHECK(view.range.extent.layers == 1);
    CHECK(True(view.flags & ImageViewFlagBits::Strong));
    CHECK(True(image.flags & ImageFlagBits::Strong));
    CHECK(Access::CreateImageView(cache, config, id) == valid);
    CHECK(image.image_view_ids.size() == 1);
}

TEST_CASE("FillImageViews normalizes invalid cached view ids to the null view",
          "[video_core][vulkan_crash_guards][texture_cache_view_guards]") {
    using namespace Tegra::Texture;
    using namespace VideoCommon;
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, extent = 0x20000;
    constexpr DAddr device_base = 0x100000, tic_dev = device_base;
    constexpr GPUVAddr tic_gpu = 0x400000, image_gpu = 0x500000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager device(system.DeviceMemory());
    device.Map(device_base, guest, extent, device.RegisterProcess(&cpu));
    Tegra::GPU gpu{system, false, false};
    BindingRasterizer rasterizer{gpu};
    auto memory = std::make_shared<Tegra::MemoryManager>(system, device);
    memory->BindRasterizer(&rasterizer);
    memory->Map(tic_gpu, tic_dev, 0x1000, Tegra::PTEKind::PITCH, false);
    memory->Map(image_gpu, device_base + 0x10000, 0x10000, Tegra::PTEKind::PITCH, false);

    TICEntry tic{};
    tic.format.Assign(TextureFormat::R8);
    tic.r_type.Assign(ComponentType::UNORM);
    tic.g_type.Assign(ComponentType::UNORM);
    tic.b_type.Assign(ComponentType::UNORM);
    tic.a_type.Assign(ComponentType::UNORM);
    tic.header_version.Assign(TICHeaderVersion::BlockLinear);
    tic.texture_type.Assign(TextureType::Texture2D);
    tic.block_height.Assign(1);
    tic.width_minus_one.Assign(63);
    tic.height_minus_1.Assign(15);
    tic.address_low = static_cast<u32>(image_gpu);
    tic.address_high.Assign(static_cast<u32>(image_gpu >> 32));
    device.WriteBlockUnsafe(tic_dev, &tic, sizeof(tic));

    TestRuntime runtime;
    Cache cache{runtime, device};
    Tegra::Control::ChannelState channel{1};
    channel.memory_manager = memory.get();
    channel.Init(system, 0);
    cache.CreateChannel(channel);
    cache.BindToChannel(1);

    const bool compute = GENERATE(false, true);
    CAPTURE(compute);
    auto& regs = channel.payload->maxwell_3d.regs;
    regs.tex_header.address_high = static_cast<u32>(tic_gpu >> 32);
    regs.tex_header.address_low = static_cast<u32>(tic_gpu);
    regs.tex_header.limit = 0;
    auto& kepler = channel.payload->kepler_compute.regs;
    kepler.tic.address_high = static_cast<u32>(tic_gpu >> 32);
    kepler.tic.address_low = static_cast<u32>(tic_gpu);
    kepler.tic.limit = 0;

    std::array<ImageViewInOut, 1> views{ImageViewInOut{.index = 0, .blacklist = false}};
    cache.SynchronizeDescriptors(compute);
    cache.FillImageViews(views, compute);
    REQUIRE(views[0].id != NULL_IMAGE_VIEW_ID);

    TextureCacheTestAccess::SetCachedImageTableId(cache, 0, compute, ImageViewId{});
    cache.FillImageViews(views, compute);
    CHECK(views[0].id == NULL_IMAGE_VIEW_ID);
}

TEST_CASE("ReplaceColorFeedbackViews normalizes missing and freed view ids to the null view",
          "[video_core][vulkan_crash_guards][texture_cache_view_guards]") {
    using namespace Tegra::Texture;
    using namespace VideoCommon;
    using Access = TextureCacheTestAccess;
    Fixture fixture;
    fixture.CreateChannels();
    fixture.cache.BindToChannel(1);
    auto& cache = fixture.cache;

    constexpr GPUVAddr gpu_addr = 0x200000;
    constexpr DAddr cpu_addr = 0x20000;
    TICEntry config{};
    config.address_low = static_cast<u32>(gpu_addr);
    config.header_version.Assign(TICHeaderVersion::BlockLinear);
    config.texture_type.Assign(TextureType::Texture2D);
    config.format.Assign(TextureFormat::A8B8G8R8);
    config.r_type.Assign(ComponentType::UNORM);
    config.g_type.Assign(ComponentType::UNORM);
    config.b_type.Assign(ComponentType::UNORM);
    config.a_type.Assign(ComponentType::UNORM);
    config.width_minus_one.Assign(15);
    config.height_minus_1.Assign(15);

    const ImageId image_id = Access::Register(cache, ImageInfo{config}, gpu_addr, cpu_addr);
    const ImageViewId freed_id = Access::InsertAndEraseView(cache, image_id);
    REQUIRE(freed_id != NULL_IMAGE_VIEW_ID);

    auto& regs = fixture.channel.payload->maxwell_3d.regs;
    regs.rt_control.count.Assign(1);
    regs.rt[0].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
    regs.rt[0].address_high = static_cast<u32>(gpu_addr >> 32);
    regs.rt[0].address_low = static_cast<u32>(gpu_addr);

    std::array<ImageViewInOut, 2> views{
        ImageViewInOut{.index = 0, .blacklist = false, .id = freed_id},
        ImageViewInOut{.index = 1, .blacklist = false, .id = ImageViewId{9999}},
    };
    cache.CommitImageViews(views, false);
    CHECK(views[0].id == NULL_IMAGE_VIEW_ID);
    CHECK(views[1].id == NULL_IMAGE_VIEW_ID);
}

TEST_CASE("ASTC addresses that ever scanned with alpha stay BC3 on later recreations",
          "[video_core][astc_alpha_addrs]") {
    using namespace VideoCommon;
    using Access = TextureCacheTestAccess;
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, extent = 0x20000;
    constexpr DAddr device_base = 0x100000;
    constexpr GPUVAddr addr_a = 0x400000;
    constexpr DAddr cpu_a = device_base;
    constexpr GPUVAddr addr_b = 0x410000;
    constexpr DAddr cpu_b = device_base + 0x10000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager device(system.DeviceMemory());
    device.Map(device_base, guest, extent, device.RegisterProcess(&cpu));
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    auto memory = std::make_shared<Tegra::MemoryManager>(system, device);
    memory->BindRasterizer(&rasterizer);
    memory->Map(addr_a, cpu_a, 0x10000, Tegra::PTEKind::PITCH, false);
    memory->Map(addr_b, cpu_b, 0x10000, Tegra::PTEKind::PITCH, false);

    TestRuntime runtime;
    runtime.use_opaque_astc = true;
    Cache cache{runtime, device};
    Tegra::Control::ChannelState channel{1};
    channel.memory_manager = memory.get();
    channel.Init(system, 0);
    cache.CreateChannel(channel);
    cache.BindToChannel(1);

    ImageInfo astc_info{};
    astc_info.type = ImageType::e2D;
    astc_info.format = VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM;
    astc_info.size = {4, 4, 1};
    astc_info.resources = {.levels = 1, .layers = 1};
    astc_info.block = {0, 0, 0};
    astc_info.layer_stride = CalculateLayerStride(astc_info);
    astc_info.maybe_unaligned_layer_stride = astc_info.layer_stride;
    const size_t guest_bytes = CalculateGuestSizeInBytes(astc_info);
    REQUIRE(guest_bytes >= 16);

    std::vector<u8> opaque_bytes(guest_bytes, 0);
    opaque_bytes[0] = 0xfc;
    opaque_bytes[1] = 0x0d;
    opaque_bytes[14] = 0xff;
    opaque_bytes[15] = 0xff;

    std::vector<u8> alpha_bytes = opaque_bytes;
    alpha_bytes[14] = 0x00;
    alpha_bytes[15] = 0x00;

    memory->WriteBlockUnsafe(addr_a, opaque_bytes.data(), opaque_bytes.size());
    memory->WriteBlockUnsafe(addr_b, opaque_bytes.data(), opaque_bytes.size());

    const ImageId first_a = Access::Join(cache, astc_info, addr_a, cpu_a);
    CHECK(Access::IsAstcOpaque(cache, first_a));
    CHECK(Access::AstcOpaqueCount(cache) == 1);
    CHECK(Access::AstcAlphaCount(cache) == 0);

    memory->WriteBlockUnsafe(addr_a, alpha_bytes.data(), alpha_bytes.size());
    const ImageId second_a = Access::Join(cache, astc_info, addr_a, cpu_a);
    CHECK_FALSE(Access::IsAstcOpaque(cache, second_a));
    CHECK(Access::AstcAlphaCount(cache) == 1);

    std::vector<u8> zero_bytes(guest_bytes, 0);
    memory->WriteBlockUnsafe(addr_a, zero_bytes.data(), zero_bytes.size());
    const ImageId third_a = Access::Join(cache, astc_info, addr_a, cpu_a);
    CHECK_FALSE(Access::IsAstcOpaque(cache, third_a));
    CHECK(Access::AstcAlphaCount(cache) == 2);

    const ImageId first_b = Access::Join(cache, astc_info, addr_b, cpu_b);
    CHECK(Access::IsAstcOpaque(cache, first_b));
    CHECK(Access::AstcOpaqueCount(cache) == 2);

    memory->WriteBlockUnsafe(addr_b, alpha_bytes.data(), alpha_bytes.size());
    const ImageId second_b = Access::Join(cache, astc_info, addr_b, cpu_b);
    CHECK_FALSE(Access::IsAstcOpaque(cache, second_b));
    CHECK(Access::AstcAlphaAddrCount(cache) == 2);

    Access::SeedAstcAlphaAddrs(cache, Access::AstcAlphaAddrCap());
    REQUIRE(Access::AstcAlphaAddrCount(cache) == Access::AstcAlphaAddrCap());
    const ImageId third_b = Access::Join(cache, astc_info, addr_b, cpu_b);
    CHECK_FALSE(Access::IsAstcOpaque(cache, third_b));
    CHECK(Access::AstcAlphaAddrCount(cache) == 1);
}

TEST_CASE("TextureCache initializes async unswizzle cooldown and guards invalid sampler IDs",
          "[video_core][texture_cache][unswizzle_cooldown]") {
    using Access = VideoCommon::TextureCacheTestAccess;
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    Tegra::MaxwellDeviceMemoryManager device(system.DeviceMemory());
    TestRuntime runtime;
    alignas(Cache) std::array<u8, sizeof(Cache)> storage;
    storage.fill(0xAA);
    auto* cache = new (storage.data()) Cache{runtime, device};
    SCOPE_EXIT {
        cache->~Cache();
    };
    CHECK(Access::CurrentUnswizzleFrame(*cache) == 0);

    const auto& null_sampler = cache->GetSampler(VideoCommon::NULL_SAMPLER_ID);
    const auto& invalid_sampler = cache->GetSampler(VideoCommon::SamplerId{0x1234});
    CHECK(&invalid_sampler == &null_sampler);
}
