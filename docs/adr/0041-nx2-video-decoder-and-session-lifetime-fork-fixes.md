# 0041: NX2 video decoder and session lifetime fixes from the fork scan

Date: 2026-12-06
Status: Accepted

## Context

Orchid's Switch 2 video decoder (`nx2:gsv` video sessions and `Nx2VideoDecoder`), Host1x codecs and
syncpoint mirroring, frame-generation pacing, and Switch 2 GPU/NVDRV session lifetime had twelve
remaining correctness and resource-leak gaps identified in item-24 batch 10:

1. **Packed RGBA/BGRA output row-pitch validation (`46b4192e23`)**: `Nx2VideoDecoder::DecodeFrame`
   validated `pitch_y` against the NV12 luma width (`AlignUp(width, 2)`) for all output formats,
   allowing a 4-byte-per-pixel RGBA8/BGRA8 surface to accept a luma-only pitch and write past the
   caller's destination stride.
2. **VP9 range encoder carry propagation and frame-gen pacing (`489c9aa45f`)**: `Vp9RangeEncoder`
   propagated carries by calling `PeekByte()`/`EmitByte()` in ways that could lose carries across
   buffered `0xFF` runs; meanwhile `FrameGen` / `PresentManager` lacked `FramePacer` timing and
   `GenerationsWithoutWaiting` swapchain generation tracking.
3. **Host1x guest syncpoint mirror ordering (`3c1a072b42`)**: `SyncpointManager::IncrementGuest`
   incremented `syncpoints_guest` before invoking the guest mirror callback under `guard`, so a
   concurrent reader (such as `nn::movie`) could observe the incremented host value before the
   mirrored guest syncpoint page updated.
4. **Separate per-stream EOS frame (`989886e33f`)**: `INx2VideoSession` dropped or duplicated EOS
   delivery when a stream reached end-of-input, leaving Switch 2 movie players (e.g., Kirby Air
   Riders lesson videos) stalled waiting for the terminal empty EOS frame at the last decoded PTS.
5. **Output-ready wakeup on full input queue (`f4aa8e2944`)**: `Nx2VideoReady` only tracked
   input-queue capacity, so a client blocked waiting while the input queue was full could fail to
   wake when decoded output frames became ready in `m_output_queue` (causing stalls on long AV1
   movies).
6. **Bounded decoder image pools, image IDs and memory extents (`5b7329ac22`, `c18fc74b14`,
   `deeeb244a3`)**: `INx2Gsv` native-memory/image pools and decoder-image writes did not bound
   dimensions, image counts, pool sizes, or memory extents, nor enforce `TipcReplyResult`
   validation when resolving image/memory IDs or foreign images.
7. **In-flight frame write serialization on destroy (`ca82ae5d01`)**: `DestroyNativeMemory` (cmd 112)
   and `DestroyNativeImage` (cmd 912) could tear down native memory or images while an async
   `INx2VideoSession` decode worker was mid-`WriteImage`, racing on the backing buffer and GPU
   leases.
8. **Creator reference release on guest-closed raw sessions (`9f7a3d7f48`)**: `CreateRawSession`
   and `ReturnRawSession` retained the creator's kernel reference to `INx2GpuSession` /
   `INx2VideoSession` / `INx2DisplaySession` after transferring a handle to the guest, leaking
   sessions and sparse backings across stop/start cycles; additionally `INx2GpuSession` did not join
   `m_cold_hint_thread` or hold `shared_from_this()` across `SignalAfterGpu`, and
   `~INx2VideoSession` did not complete handed-out fences on teardown.
9. **NVDRV session `HeapMapper` lifetime across queued GPU releases (`1769f3a272`)**:
   `NvCore::Session::mapper` was a `std::unique_ptr<HeapMapper>` destroyed immediately in
   `Container::CloseSession` along with `smmu.Free(...)`, while queued async GPU-thread work in
   `nvhost_as_gpu::Nx2Release` (and `Nx2PrepareMap` rollback) still held raw `HeapMapper*` pointers.
10. **GPU address space leaks and unpin ordering (`328ffe82d7`)**: `Common::FlatAllocator::Reserve`
    hit `blocks.size() <= 2` assertions after wrapping past `va_limit` and failed to advance
    `current_linear_alloc_end` on wrap-around; `FlatAllocator::Free` did not roll back
    `current_linear_alloc_end` when freeing the newest allocation; `nvhost_as_gpu::MapBufferEx`
    stored unaligned `size` in non-fixed `Mapping` entries so `FreeMappingLocked` leaked trailing
    aligned pages in GMMU/rasterizer; and `FreeMappingLocked` unpinned the `nvmap` handle before
    calling `gmmu->MapSparse`/`gmmu->Unmap`.

## Decision

Port all twelve item-24 batch-10 rows in ten scoped commits, ordering the three session-lifetime
rows (`9f7a3d7f48`, `1769f3a272`, `328ffe82d7`) as their own final code commits after the smaller
decoder, EOS, pitch, AV1 wakeup, and image-pool fixes:

### 1. Packed RGBA/BGRA output row pitch (`46b4192e23`)

- In `src/video_core/host1x/nx2_video_decoder.cpp`, require `pitch_y >= width * 4` for `Rgba8` and
  `Bgra8` outputs while retaining `u64{(width + 1) / 2} * 2` for NV12.
- Covered by `src/tests/video_core/nx2_video_decoder.cpp` (`[nx2_video][pitch]`).

### 2. VP9 range encoder carries and frame-gen pacing (`489c9aa45f`)

- In `src/video_core/host1x/codecs/vp9.cpp` and `.h`, propagate carries directly through the output
  buffer instead of `PeekByte()`.
- Port `FramePacer` (`src/video_core/renderer_vulkan/frame_pacer.h`),
  `present/frame_gen_pacer.h`, `FrameGen` pacing integration, and `GenerationsWithoutWaiting` in
  `vk_present_manager`, `vk_swapchain`, `vk_scheduler`, and `renderer_vulkan.cpp`.
- Windows `CommitVectorPage` and `TextureCache::UnregisterImage` from `489c9aa45f` were already
  present on `origin/main` and left untouched.
- Covered by `src/tests/video_core/vp9_range_encoder.cpp`, `frame_pacer.cpp`, and
  `frame_gen_generations.cpp`.

### 3. Host1x syncpoint mirror ordering (`3c1a072b42`)

- In `src/video_core/host1x/syncpoint_manager.cpp`, acquire `guard` and invoke `guest_mirror`
  before `syncpoints_guest[id].fetch_add(...)` so the mirrored guest value is published before
  readers see the incremented count.
- Fork-only `nx2_frame_interval.h` / `nso.cpp` changes and unused `WithGuestValuesStable` were
  omitted (`PollSyncpts` on `main` does not mutate guest syncpoint values).
- Covered by `[syncpoint_mirror]` in `src/tests/video_core/syncpoint_manager.cpp` (also covers the
  `nn::movie` abort class without running banned Mario Kart World GPU tests).

### 4. Separate per-stream EOS frame (`989886e33f`)

- In `src/core/hle/service/nx2_gsv.h`, track `m_last_decoded_pts`, `m_input_ended`, and
  `m_end_queued` per `INx2VideoSession` stream, emitting exactly one separate empty EOS output
  frame at `m_last_decoded_pts` when the stream drains.
- Added `ORCHID_TEST_SEAMS` helpers `InitializeServiceManagerForTest()` /
  `ResetServiceManagerForTest()` in `src/core/core.h` and `.cpp`.
- Covered by `[nx2_video_eos]` in `src/tests/core/nx2_video_session.cpp`.

### 5. Output-ready wakeup on full input queue (`f4aa8e2944`)

- Extend `Nx2VideoReady` (`src/core/hle/service/nx2_video_ready.h`) with `output_ready` and
  `SignalOutput()`, wired through `GetOutputInfo`, `Flush`, `HandOut`, and `DecodeLoop` in
  `src/core/hle/service/nx2_gsv.h` so ready outputs wake the client even when the input queue is
  full.
- Covered by `[nx2_video_ready]` in `src/tests/core/nx2_video_session.cpp`.

### 6. Bounded decoder image pools, image IDs and memory extents (`5b7329ac22`, `c18fc74b14`, `deeeb244a3`)

- Add `Nx2CheckedDecoderPool` in `src/core/hle/service/nx2_decoder_image.h` enforcing dimension,
  image-count, and pool-size bounds.
- Add `TipcReplyResult`, `TakeMemoryId`, `TakeImageIds`, `Limit`, `Holds`, `IsOtherImage`,
  `DecoderMutex`, `Memory::bound`, and `Image::decoder_mutex` in `src/core/hle/service/nx2_gsv.h`,
  wired into commands 991, 111, 114, 423, 429, 426, 911, 311, 314, and `WriteImage`.
- Covered by `src/tests/core/nx2_decoder_image_pool.cpp` and `[nx2_decoder_pool_ipc]` in
  `src/tests/core/nx2_video_session.cpp`.

### 7. Serialize native memory and image destruction with frame writes (`ca82ae5d01`)

- In `src/core/hle/service/nx2_gsv.h`, add `TakeMappingLeases` and enforce lock order in
  `DestroyNativeMemory` (cmd 112) and `DestroyNativeImage` (cmd 912): collect referenced
  `decoder_mutex` locks, acquire them before `m_objects->mutex`, detach the object and its GPU
  leases while holding both, then release all mutexes before dropping the GPU leases.
- Covered by `[nx2_destroy_memory_wait]` in `src/tests/core/nx2_video_session.cpp`.

### 8. Release creator reference on guest-closed raw sessions (`9f7a3d7f48`)

- Parameterize `Tegra::Nx2SetSparseBacking(owner, ...)` and `Tegra::Nx2ClearSparseBacking(owner)` in
  `src/video_core/nx2.h` so an older session's destructor cannot clear a newer session's callback.
- In `src/core/hle/service/nx2_gsv.h`, introduce `Nx2RetainRawSession<T>`, install teardown
  deleters in `CreateRawSession`, and return pretranslated COPY handles from `ReturnRawSession`
  while closing the creator reference so guest close tears down the session immediately.
- Join `m_cold_hint_thread` in `~INx2GpuSession`, hold `shared_from_this()` in `SignalAfterGpu`,
  and call `CompleteHandedFences()` in `~INx2VideoSession`.
- Covered by `src/tests/core/nx2_session_lifetime.cpp` (`[nx2_session_lifetime]`).

### 9. Share NVDRV session `HeapMapper` with queued GPU releases (`1769f3a272`)

- Change `NvCore::Session::mapper` in `src/core/hle/service/nvdrv/core/container.h` to
  `std::shared_ptr<HeapMapper>` with a custom deleter in `Container::OpenSession`
  (`container.cpp`) that deletes `HeapMapper` and calls `smmu.Free(start_region, region_size)` only
  when the last owner releases it. Remove manual `smmu.Free` from `Container::CloseSession`.
- Capture `std::shared_ptr<HeapMapper>` in `nvhost_as_gpu::Nx2Release` and `Nx2PrepareMap`
  rollbacks (`src/core/hle/service/nvdrv/devices/nvhost_as_gpu.cpp`).
- Adaptation: `origin/main`'s `Nx2GpuCommandScope` already batches and submits GPU memory listener
  commands outside all inner locks, superseding `1769f3a272`'s ticketed registry and `DeferScope`.
- Covered by `[nx2_heap_mapper_lifetime]` in `src/tests/core/nvhost_as_gpu.cpp`.

### 10. GPU address space allocator and unmap/unpin fixes (`328ffe82d7`)

- Replace `Common::FlatAllocator::Reserve`'s split linear/gap scan in `src/common/address_space.inc`
  with a single first-fit search (`find_free(current_linear_alloc_end)` then `find_free(virt_start)`),
  preserving `Reserve` / `CancelAllocation` rollback semantics, and roll back
  `current_linear_alloc_end` in `FlatAllocator::Free` when freeing the newest allocation.
- In `src/core/hle/service/nvdrv/devices/nvhost_as_gpu.cpp`, store `aligned_size` in non-fixed
  `MapBufferEx` `Mapping` entries so `FreeMappingLocked` unmaps the full aligned range in GMMU and
  rasterizer, log held buffer stats on `InsufficientMemory` (without adding a fatal assert), and
  move `nvmap.UnpinHandle(mapping.handle)` after `gmmu->MapSparse` / `gmmu->Unmap`.
- Adaptation: `origin/main` already had the `UnmapLocked` erase fix and `UnmapBuffer` delegating to
  `FreeMappingLocked`; `map_buffer_offsets` is kept intact to preserve existing invariants.
- Covered by `[flat_allocator_328]` in `src/tests/common/flat_allocator.cpp` and
  `[nvhost_as_gpu_unaligned]` in `src/tests/core/nvhost_as_gpu.cpp`.

## Consequences

- Packed RGBA8/BGRA8 video decoder surfaces reject undersized pitches instead of overrunning row
  strides; VP9 range encoding propagates carries accurately; frame-gen pacing and swapchain
  generations are tracked cleanly.
- Guest syncpoint mirrors publish before host increment visibility; Switch 2 movie decoders deliver
  one terminal EOS frame per stream and wake clients when decoded outputs arrive on full input
  queues.
- Native memory/image pools are bounded and serialized against in-flight frame writes.
- Raw `nx2:gsv` sessions, NVDRV `HeapMapper` SMMU regions, and GPU `FlatAllocator` / GMMU ranges
  reclaim cleanly across movie stop and stop/start cycles without UAF or address-space leaks.
