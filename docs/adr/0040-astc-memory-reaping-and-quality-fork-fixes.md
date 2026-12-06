# 0040: ASTC memory reaping, copy synchronization and BCn quality fixes from the fork scan

Date: 2026-12-06
Status: Accepted

## Context

Orchid's GPU ASTC-to-BC1/BC3 transcode path (ADR 0030) reduced VRAM spikes on large ASTC arrays,
but five concrete gaps remained in texture upload synchronization, scratch memory reaping, streamed
opacity classification, BC1/BC3 endpoint accuracy, and decode-scratch reuse across shapes:

1. `CopyBufferToImage` in `src/video_core/renderer_vulkan/vk_texture_cache.cpp` synchronized
   uploaded subresources with `vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER`, yet `write_barrier`'s
   `dstAccessMask` (`WRITE_ACCESS_FLAGS | READ_ACCESS_FLAGS`) omitted
   `VK_ACCESS_TRANSFER_WRITE_BIT` and `VK_ACCESS_TRANSFER_READ_BIT`. A transfer read or clear in
   `VK_IMAGE_LAYOUT_GENERAL` immediately after an upload triggered Khronos sync-validation hazards
   (`READ_AFTER_WRITE` / `WRITE_AFTER_WRITE`).
2. `TextureCacheRuntime::RecycleTranscodes` kept up to 256 MiB of idle decode images, checked only
   the cached `scheduler.IsFree(...)` tick without refreshing the master semaphore after a flush,
   and was not called inside `TranscodeAstcToBcn`. Meanwhile `StagingBufferPool::TickFrame` kept
   idle `MemoryUsage::DeviceLocal` staging buffers (used for BCn encode output) for
   `STAGING_KEEP_FRAMES` (60 frames) behind the shared `STAGING_DELETIONS_PER_FRAME` (32) budget.
3. Streamed ASTC textures scanned in `TextureCache::JoinImages` while guest memory was still
   zeroed or incomplete read as opaque (`astc_opaque = true`, BC1), then later scanned with alpha
   (BC3) and could flip back to BC1 on subsequent recreations.
4. `src/video_core/host_shaders/bc_encoder.comp` always inset colour endpoints by 1/16 of their
   bounding box. That suits smooth gradients but moves the exact endpoints of sharp two-colour
   blocks (text, UI, decals) inward, noticeably blurring sharp UI edges.
5. `TranscodeAstcToBcn` allocated decode scratch images for exact `(width, height, levels, layers)`
   shapes and reused only finished images from `free_transcodes`, creating hundreds of short-lived
   dedicated allocations during zone transitions.

Upstream Eden does not carry the GPU ASTC-to-BCn transcode path (`bc_encoder.comp`,
`TranscodeAstcToBcn`, `UseOpaqueAstcFormat`) and uses round-robin per-level staging cache deletion;
these fixes apply specifically to Orchid's Switch 2 GPU ASTC pipeline.

## Decision

Port all seven item-24 batch-9 rows in five scoped commits (placing size-class and in-flight
decode image reuse in its own final code commit so the smaller fixes stay independent):

### 1. Transfer access masks in `CopyBufferToImage` (`0835396e2e`)

- In `src/video_core/renderer_vulkan/vk_texture_cache.cpp`, add `VK_ACCESS_TRANSFER_WRITE_BIT` to
  `WRITE_ACCESS_FLAGS` and `VK_ACCESS_TRANSFER_READ_BIT` to `READ_ACCESS_FLAGS` inside
  `CopyBufferToImage`, using `WRITE_ACCESS_FLAGS` directly for `read_barrier.srcAccessMask` and
  `WRITE_ACCESS_FLAGS | READ_ACCESS_FLAGS` for `write_barrier.dstAccessMask`.
- Verified under Khronos sync validation on lavapipe (`[copy_barrier]` in
  `src/tests/video_core/vulkan_astc_transcode.cpp`): an ASTC-to-BC3 upload followed by a
  `VK_IMAGE_LAYOUT_GENERAL` `CopyImageToBuffer` and an RGBA8 upload followed by a `GENERAL`
  `ClearColorImage` report zero validation errors.

### 2. Prefix-first ASTC transcode reaper and `DeviceLocal` staging drain (`2600ab3c75`, `ee625ef14d`, `2d8a5fed33`)

- Extract `VideoCommon::ReapFinishedTranscodes` and `VideoCommon::MaxFreeAstcTranscodeBytes`
  (64 MiB) into `src/video_core/texture_cache/transcode_reaper.h`, reusing
  `VideoCommon::AstcDecodeLayerBytes` from `astc_decode_scratch.h`.
- The reaper drains any already-known completed prefix using cached `scheduler.IsFree(...)` before
  calling `scheduler.GetMasterSemaphore().Refresh()` at most once when the front pending entry is
  not yet marked free, moving finished entries into `free_transcodes` up to 64 MiB and dropping any
  excess immediately.
- Wire `TextureCacheRuntime::RecycleTranscodes` to `VideoCommon::ReapFinishedTranscodes` and invoke
  it at the start of `TranscodeAstcToBcn` in addition to `PrepareImageUpload` and `TickFrame`.
- Extract `StagingBufferPool::ReleaseIdleCache(StagingBuffersCache&)` in
  `src/video_core/renderer_vulkan/vk_staging_buffer_pool.h` and `.cpp`, shared by
  `ReleaseIdleBuffers` and `TickFrame`. `TickFrame` retains the 60-frame / 32-deletion policy for
  host-visible `upload_cache` and `download_cache` while draining all non-deferred, GPU-finished
  `device_local_cache` entries immediately across all size classes.
- Covered by unit tests in `src/tests/video_core/transcode_reaper.cpp` (`[transcode_reaper]`),
  `[transcode_reaper_vk]` in `vulkan_astc_transcode.cpp`, and `[device_local_drain]` in
  `vulkan_staging_oom.cpp`.

### 3. Sticky BC3 tracking for ASTC addresses with alpha (`8e6e2280a2`, twin `2b37484503`)

- Add `::Common::unordered_set<GPUVAddr> astc_alpha_addrs` (bounded by
  `MaxAstcAlphaAddrs = 65536`, cleared on overflow) to `VideoCommon::TextureCache` in
  `src/video_core/texture_cache/texture_cache_base.h`.
- In `TextureCache::JoinImages` (`src/video_core/texture_cache/texture_cache.h`), if `gpu_addr` is
  already in `astc_alpha_addrs`, set `new_info.astc_opaque = false` without rescanning; otherwise
  scan with `AstcDataLooksOpaque` and record `gpu_addr` in `astc_alpha_addrs` whenever alpha is
  detected.
- Covered by `[astc_alpha_addrs]` in `src/tests/video_core/texture_cache_lifetime.cpp`.

### 4. Un-inset endpoint candidates in `bc_encoder.comp` (`2989d5a938`)

- Replace the push-constant `bc3` word in `src/video_core/host_shaders/bc_encoder.comp` and
  `BcEncoderPushConstants` in `src/video_core/renderer_vulkan/vk_compute_pass.cpp` with `flags`
  (`BC_ENCODER_FLAG_BC3 = 1`, `BC_ENCODER_FLAG_ENDPOINT_CANDIDATES = 2`).
- Factor block quantization into `EncodePair(texels, e0, e1, punch_through, error)` and evaluate
  both the 1/16-inset endpoints and the un-inset bounding-box corners, keeping whichever yields
  lower summed squared RGB error.
- Covered on lavapipe by `[bc_encoder_quality]` in `src/tests/video_core/vulkan_astc_transcode.cpp`
  (two-colour high-contrast and cutout blocks drop to zero squared error in both BC3 and BC1 while
  smooth ramps do not regress).

### 5. Size-class and in-flight ASTC decode image reuse (`2fecf9b944`)

- Add `VideoCommon::AstcDecodeSizeClass` (powers of two up to 512 with minimum 4, then multiples of
  512) and `VideoCommon::AstcDecodeLevels` (full mip chain for the rounded size class) to
  `src/video_core/texture_cache/astc_decode_scratch.h`.
- Add `level_extent` (`uvec2` at push-constant offset 32, checked with `static_assert`) to
  `src/video_core/host_shaders/astc_decoder.comp` and `AstcPushConstants` /
  `ASTCDecoderPass::AssembleInto` in `src/video_core/renderer_vulkan/vk_compute_pass.cpp`. When
  `level_extent.x != 0`, `astc_decoder.comp` clamps `image_extent.xy = min(image_extent.xy,
  ivec2(level_extent))` before checking `coord >= image_extent`, preventing rounded-up invocations
  from reading past the input buffer or storing outside the decoded level.
- Update `PrepareImageUpload` and `TranscodeAstcToBcn` in
  `src/video_core/renderer_vulkan/vk_texture_cache.cpp` to size-class decode scratch images and
  reuse the smallest fitting image (`width`, `height`, `levels`, `layers`) from `free_transcodes`
  first and then in-flight from `pending_transcodes`. Preserve ADR 0030's 64 MiB batch cap
  (`MaxAstcDecodeBatchBytes`), OOM halving, and `std::bad_alloc` handling, clamp
  `batch = std::min(pending.layers, layers)`, and pass `.initialized = reused || base != 0` so
  in-flight reuse inserts the `PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER -> COMPUTE_SHADER_BIT`
  barrier after the prior encoder reads.
- Covered on lavapipe with Khronos sync validation by `[astc_reuse]` and updated `[astc_batches]`
  tests in `src/tests/video_core/vulkan_astc_transcode.cpp`.

## Consequences

- Idle ASTC decode scratch is capped at 64 MiB (down from 256 MiB), completed decodes are reaped
  mid-frame with at most one master-semaphore refresh, and idle `DeviceLocal` encode output buffers
  are released on the next frame instead of lingering for 60 frames.
- Zone transitions with varied texture dimensions reuse a small set of size-classed decode images
  in flight without allocating per exact shape or violating Vulkan synchronization rules.
- Streamed ASTC textures that ever show alpha stay on BC3 for the session, avoiding BC1/BC3 format
  flipping, and two-colour text/UI blocks encoded via `bc_encoder.comp` retain sharp endpoints.
