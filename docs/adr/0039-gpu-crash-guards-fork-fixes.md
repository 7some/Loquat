# 0039. GPU crash guards and stability fixes from the fork scan

Status: accepted, 2026-12-06. Fork-scan item 24, batch A8.

## Context

Batch A8 collects sixteen defensive crash-guard fixes across SPIR-V emission, Vulkan command
recording, descriptor updates, query pools, texture-cache lifetimes, shader IR passes, pipeline
cache serialization, screenshot capture and real-VFS file caching, plus one indirect-dispatch row
already covered on `main`.

Upstream Eden lacks these guards: `spirv_emit_context.cpp:31` picks
`U32[1]` for integer-typed depth images; `vulkan_wrapper.h:1361,1482` dispatches null Vulkan
buffers straight to the driver; `bank_base.h:80`, `query_stream.h:125` and
`present/layer.cpp:212` mutate query pools without locks and swap anti-aliasing passes without
waiting for in-flight frames; `shader_environment.cpp:627` catches only `std::ios_base::failure`;
`vk_texture_cache.cpp:2781` and `image_info.cpp:209` omit null image checks and create 3D depth
images; `ssa_rewrite_pass.cpp:378` and `texture_cache.h:1226` recurse indefinitely on opaque phi
cycles and call `.value()` on empty subresources; `texture_cache.h:2368` destroys images without
cancelling queued unswizzles or holding retired images past their delete tick;
`vk_update_descriptor.cpp:31` rotates descriptor payload frames without waiting for the scheduler
worker; `vk_pipeline_cache.cpp:1017,1062` restricts shared-memory clamping to Qualcomm/ARM drivers
without bounds clamping and opens the pipeline cache file before checking `vkGetPipelineCacheData`;
`present/post_process.cpp:630` creates uniform buffers without `VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT`;
`caps_su.cpp:91` leaves `SaveScreenShot` unguarded on a detached thread; and `vfs_real.cpp:168`
erases cached paths without detaching or closing handles.

## Decision

1. **Float `Sampled Type` for depth-compare SPIR-V images (`3048784148`, `spirv_emit_context.cpp`).**
   `ImageType` selects `ctx.F32[1]` whenever `desc.is_depth` is set, overriding `desc.is_integer`
   so `OpImageDref*` always receives a floating-point sampled type as required by SPIR-V.
   Ported from `the-cashman/Lichii` `3048784148` (l33tm4st3r).

2. **Null Vulkan buffer, descriptor and DMA guards (`c371cee623`, `vulkan_wrapper.{h,cpp}`,
   `vk_update_descriptor.h`, `pipeline_helper.h`, `vk_rasterizer.{h,cpp}`).**
   `vk::CommandBuffer` skips null-handle `DrawIndirect`, `DrawIndexedIndirect`,
   `DrawIndirectCount`, `DrawIndexedIndirectCount`, `DispatchIndirect`, `CopyBufferToImage`,
   `CopyBuffer`, `CopyImageToBuffer`, `CopyQueryPoolResults`, `FillBuffer` and
   `BindTransformFeedbackBuffersEXT`, logging the first 16 global occurrences and every 1024th
   thereafter (`count <= 16 || count % 1024 == 0`) via `vk::NoteNullTarget`. `UpdateDescriptorQueue::AddBuffer` normalizes a null buffer
   to `(0, VK_WHOLE_SIZE)`, `SanitizeDescriptorBufferAddress` clears null buffer descriptor
   addresses to `VK_WHOLE_SIZE`, and `AccelerateDMA::ShouldSkipNullDmaBuffer` drops null-buffer
   DMA image copies.
   Ported from `Amnesia1000/Fritchii` `c371cee623` (Frizti).

3. **Query pool locks and anti-aliasing pass frame wait (`4153428041`, `bank_base.h`,
   `query_stream.h`, `present/layer.{h,cpp}`).**
   `BankPool` guards `bank_pool` with `mutable std::mutex pool_guard` (`ReserveBank`, `GetBank`,
   `BankCount`), `SimpleStreamer` guards `slot_queries` with `std::mutex slots_guard` (`GetQuery`,
   `BuildQuery`), and `Layer::SetAntiAliasPass` waits on in-flight `resource_ticks` via
   `WaitBeforeReplacingAntiAlias` before resetting `anti_alias`. Reductions vs. the fork commit:
   `RefreshResources` on `main` already waits on `resource_ticks`, and `TakeBackgroundPipeline` /
   `invalidation_serial` do not exist on `main`.
   Ported from `joebenberry-afk/Eglantine` `4153428041` (joebenberry-afk).

4. **Damaged pipeline caches, null views, 3D depth targets and invalid pipeline state
   (`2a798e08d2` + `27f022f1c0`, `shader_environment.cpp`, `texture_cache.h`,
   `vk_texture_cache.cpp`, `vk_rasterizer.cpp`, `image_info.cpp`,
   `vk_graphics_pipeline.{h,cpp}`).**
   Generic Vulkan hunks only (Metal/MoltenVK hunks and `EDEN_NX2_*` A/B switches excluded;
   `buffer_cache.h` stream clamping and `vulkan_memory_allocator.cpp` device-local pool already
   exist on `main`):
   - `LoadPipelines` adds `catch (...)` so non-`std::exception` failures invalidate and discard a
     damaged cache instead of crashing.
   - `TextureCache::GetImageView` checks `slot_image_views.contains(id)` (const and non-const);
     `FillImageViews` skips `!view.id`; `ReplaceColorFeedbackViews` checks `contains(view.id)`;
     `ImageView::IsRescaled` checks `slot_images == nullptr || !image_id`;
     `RasterizerVulkan::DrawTexture` skips null framebuffers.
   - `ImageInfo` converts 3D depth targets (`DefineDepthSize`) into layered 2D images
     (`ImageType::e2D`, `resources.layers = std::max(depth, 1)`).
   - `GraphicsPipeline::MakePipeline` resolves invalid vertex attribute formats through
     `ResolveValidVertexAttributeFormat` and gates blend enable through
     `EffectiveAttachmentBlendEnable`.
   Ported from `QuincyForbes/Lichii` `2a798e08d2` and `27f022f1c0` (Quincy Forbes).

5. **Missing sampled subresources and cyclic opaque SSA phis (`0867817ce3`, `ae6fff9db8`,
   `bce7acdb27`, `ssa_rewrite_pass.cpp`, `texture_cache_base.h`, `texture_cache.h`).**
   `GetConcreteType` resolves indirect SSA values and tracks visited `IR::Inst*` nodes so cyclic
   opaque phi chains return `IR::Type::Opaque` instead of recursing until stack overflow.
   `TextureCache::CreateImageViewForImage` checks the `std::optional<SubresourceBase>` returned by
   `TryFindBase` before dereferencing, returning `NULL_IMAGE_VIEW_ID` when no subresource matches
   instead of throwing `std::bad_optional_access`.
   Ported from `ThatGuyMcd/Lichii-TGM` `0867817ce3` (ThatGuyMcd) and `zortos293/Eglantine`
   `ae6fff9db8` (Zortos, nowhere02 #2614) and `bce7acdb27` (Zortos, Mason #2608).

6. **Retired image retention through delete tick and unswizzle cancellation (`136b9a60d7`,
   `pending_download.h`, `texture_cache_base.h`, `texture_cache.h`).**
   `DeleteImage` cancels queued unswizzle jobs for the image and records a `RetainedImageKeeper`
   holding `std::shared_ptr<Image>` until `runtime.IsFree(retained_image_keepers.front().tick)`
   (and retains pending async downloads via `RetainPendingImageDownloads`). `TickFrame` pops
   expired entries from `retained_image_keepers`, while `PopAsyncFlushes` releases each download's
   `shared_ptr` and updates `free_guard` counters, preventing use-after-free on retired GPU images.
   Ported from `zortos293/Eglantine` `136b9a60d7` (Zortos, conongnang, Frizti #2485).

7. **Scheduler worker wait before descriptor payload frame reuse (`e7e33fde54`,
   `vk_master_semaphore.{h,cpp}`, `vk_update_descriptor.{h,cpp}`, `vk_rasterizer.cpp`).**
   `MasterSemaphore` updates `queue_submitted_tick` unconditionally with a monotonic CAS after
   `VK_SUCCESS` queue submits (`QueueSubmittedTick()`, with `DiagnosticSubmittedTick()` delegating
   to it). `UpdateDescriptorQueue::TickFrame(Scheduler&)` records the ending tick of the outgoing
   payload frame and calls parameterless `scheduler.WaitWorker()` (draining the worker queue)
   before reusing a slot whose commands have not yet been submitted by the worker thread.
   Ported from `pavelgajdo/Hokkaido` `e7e33fde54` (DahBard, from `Frizti/Fritchii` `eef0fd2f7b`).

8. **Compute shared-memory clamp on any device and IR bounds pass (`e2ede4c6da` + `c67d2febaa`,
   `shared_memory_bounds_pass.cpp`, `passes.h`, `shader_recompiler/CMakeLists.txt`,
   `vk_pipeline_cache.{h,cpp}`).**
   `ClampComputeSharedMemory` runs unconditionally on any Vulkan device whenever
   `max_shared_memory != 0 && program.shared_memory_size > max_shared_memory`, invoking
   `Shader::Optimization::SharedMemoryBoundsPass` (covering all shared load/store/atomic opcodes
   including `SharedAtomicCompareExchange32`) so valid offsets up to
   `shared_memory_size - access_bytes` stay untouched and out-of-bounds accesses redirect to the
   16-byte-aligned sink `(shared_memory_size - 16) & ~15U` before clamping
   `program.shared_memory_size`.
   Ported from `joske/Lichii` `e2ede4c6da` and `c67d2febaa` (Jos Dehaes).

9. **Post-processing uniform buffer usage flag (`c3a4f9fba8`, `present/post_process.{h,cpp}`).**
   `PostProcessChain::BuildEffects` creates per-effect uniform buffers through
   `PostProcessUniformBufferCreateInfo`, specifying `VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT` instead
   of transfer-only usage from `CreateWrappedBuffer`.
   Ported from `zortos293/Eglantine` `c3a4f9fba8` (Zortos #2657).

10. **Complete-read pipeline cache serialization (`4f08998d5c`, `vk_pipeline_cache.{h,cpp}`).**
    `ReadPipelineCacheData` retries up to four times on `VK_INCOMPLETE` and returns `std::nullopt`
    on driver errors or persistent growth; `SerializeVulkanPipelineCacheData` reads the full driver
    cache before opening `.tmp`, leaving any existing cache file intact on failure.
    Ported from `danieljesus/Lichii` `4f08998d5c` (danieljesus).

11. **Detached screenshot save exception guard (`8ff810699d`, `caps_su.{h,cpp}`).**
    `SaveScreenShotSafely` wraps `manager->SaveScreenShot` inside `CaptureAndSaveScreenshot`'s
    detached callback in `try / catch (const std::exception&) / catch (...)`, logging failures
    instead of calling `std::terminate`.
    Ported from `atmanli/Lichii` `8ff810699d` (Luke Evanson, GoatTech-42 #2631).

12. **Real VFS handle detachment, close-before-replace and `DeleteFileWithResult` (`4ba3257f24`,
    `fs.{h,cpp}`, `errors.h`, `vfs.{h,cpp}`, `vfs_real.{h,cpp}`, `filesystem.cpp`).**
    `FileReference` owns `path`, cached `size`, `writable` (preserving issue 113 lazy write-open),
    and `detached`. Replacing, renaming or deleting a cached path closes cached handles on Windows,
    reopens renamed paths on POSIX, detaches stale references, and maps OS errors to concrete FS
    `Result` codes (`ResultTargetLocked`, `ResultPermissionDenied`, `ResultInvalidPath`) via
    `DeleteFileWithResult` while preserving `RealVfsDirectory`'s `IsChildPath` traversal check.
    Ported from `zortos293/Eglantine` `4ba3257f24` (Zortos #2420).

13. **Skipped row (`b777250a2d`, `sanchodecuba11-del/Lichii`).**
    Already covered on `main`: `VideoCommon::ObtainIndirectBuffer`
    (`src/video_core/buffer_cache/indirect_buffer.h:12-39`) rejects misaligned, unmapped and
    zero-size/null indirect buffers, `RasterizerVulkan::DispatchCompute`
    (`src/video_core/renderer_vulkan/vk_rasterizer.cpp:977-982`) skips the dispatch, and
    `c371cee623` also guards `vk::CommandBuffer::DispatchIndirect(VK_NULL_HANDLE)`. Recorded in
    `.github/fork-scan-skip`.

## Verification

- Unit tests (verified red before each port, green after): `[spirv_depth_type]`,
  `[vulkan_null_targets]`, `[query_pool_guards]`, `[damaged_cache_catch]`, `[vulkan_crash_guards]`,
  `[ssa_opaque_phi]`, `[sampled_subresource_guard]`, `[retired_image_lifetime]`,
  `[descriptor_payload_guard]`, `[shared_memory_bounds]`, `[post_process_uniform_usage]`,
  `[vulkan_pipeline_cache_data]`, `[caps_screenshot_guard]`, `[vfs_real]`.
- Full Catch2 suite, CTest, `./tools/check-agent.sh` and mutation gate (`orchid-agent-test`) on
  the new logic.
- Gameplay verification on the RX 9070 XT test host (private display, 1x): damaged shader/pipeline
  cache recovery on Switch 2 titles and Xenoblade Chronicles 2 Switch 2 Edition boot to world
  (BASE vs CAND). The Bananza AMD device-loss check (#124) is GPU-hang-risk and was not run; those
  guards are verified by unit and mutation tests.
