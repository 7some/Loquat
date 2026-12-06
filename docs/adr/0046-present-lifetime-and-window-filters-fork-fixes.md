# 0046: Present lifetime and window filter fixes from the fork scan

Date: 2026-12-06
Status: Accepted

## Context

Item-24 batch A15 covers six fork-scan commits addressing Vulkan presentation lifetime when a
window hides or a display disappears, plus three Vulkan window-filter shader bugs:

1. **FSR RCAS border sampling (`aa62f52ce1`)**: `fidelityfx_fsr.frag` loaded RCAS neighbour texels
   with plain `texelFetch`, which ignores the sampler's clamp-to-edge mode. Along all four image
   edges, out-of-bounds taps read zero (or undefined values), suppressing or distorting sharpening at
   the border. In addition, `src/video_core/host_shaders/CMakeLists.txt` did not record
   `fidelityfx_fsr.frag` or the FidelityFX headers as `SPIRV_DEPENDENCIES` of
   `vulkan_fidelityfx_fsr_*` shaders, so incremental builds silently reused stale SPIR-V headers.
2. **Broken Lanczos filter kernel (`f9434ef76e`)**: `present_lanczos.frag` measured kernel distance
   in normalized texture coordinates (making every weight ~1) and divided `sinc(d)` by `sinc(d / a)`
   instead of multiplying them, turning 49 bilinear taps into a box blur across the entire frame
   including UI even at 1:1 scaling.
3. **SMAA stale edges across frames (`dc5f24f3e8`)**: `SMAAColorEdgeDetectionPS` in
   `opengl_smaa.glsl` executed `discard` when a pixel had no edge, assuming an edges attachment
   cleared every frame. Vulkan `SMAA` clears its `Edges` image once in `UploadImages` and loads it
   in `CreateWrappedRenderPass` (`VK_ATTACHMENT_LOAD_OP_LOAD`), so edges from earlier frames
   persisted and caused ghost blending where the current frame had no edge.
4. **Hidden-window per-frame resource leak (`5efbffbe5e`)**: When `!render_window.IsShown()`,
   `RendererVulkan::Composite` returned early without flushing or calling `rasterizer.TickFrame()`.
   While a game stayed minimized or hidden, `UpdateDescriptorQueue` payload slices and delayed
   destruction rings never advanced, causing descriptor payload growth and overflow warnings.
5. **Hidden-window delayed-destruction UAF (`45ed94b195`)**: Calling `Flush` + `WaitWorker` +
   `TickFrame` on hidden frames still lacked the present-fence backpressure normally provided by
   `PresentManager::GetRenderFrame()`. Delayed destruction rings release Vulkan buffers, views, and
   framebuffers purely by tick count, so ticking without waiting on the GPU could free resources
   still referenced by in-flight commands.
6. **Stalled acquire and changed surface recovery (`3b9dd83337`)**: `Swapchain::AcquireNextImage`
   passed an infinite timeout (`UINT64_MAX`) to `vkAcquireNextImageKHR` and ignored `VK_TIMEOUT`,
   `VK_NOT_READY`, and `VK_ERROR_DEVICE_LOST` (falling through with a stale `image_index`), while
   `PresentManager::CopyToSwapchainImpl` retried `AcquireNextImage` in an unbounded `while` loop.
   When a display went away or changed extent under the swapchain, the present thread could wedge
   indefinitely.

Eden reference checked before porting:
- `src/video_core/host_shaders/fidelityfx_fsr.frag:53,68` (plain `texelFetch` in RCAS)
- `src/video_core/host_shaders/present_lanczos.frag:16-46` (49-tap UV-space `sinc(d)/sinc(d/a)`)
- `src/video_core/host_shaders/opengl_smaa.glsl:755-757` (`discard` on zero edges)
- `src/video_core/renderer_vulkan/renderer_vulkan.cpp:221` (early return when `!render_window.IsShown()`)
- `src/video_core/renderer_vulkan/vk_swapchain.cpp:162-182` (infinite `AcquireNextImageKHR` timeout)

## Decision

1. **FSR RCAS edge clamping (`aa62f52ce1`)**: Add `LoadRcas(ivec2 pixel)` in
   `src/video_core/host_shaders/fidelityfx_fsr.frag` clamping coordinates to
   `[ivec2(0), textureSize(InputTexture, 0) - ivec2(1)]` for both FP32 (`FsrRcasLoadF`) and FP16
   (`FsrRcasLoadH`), preserving Orchid's `YUZU_USE_FP16` macro. Register `fidelityfx_fsr.frag` and
   `${FIDELITYFX_FILES}` in `SPIRV_DEPENDENCIES` for `vulkan_fidelityfx_fsr_(easu|rcas)_*.frag`.
2. **Separable Lanczos-3 (`f9434ef76e`)**: Replace the kernel in
   `src/video_core/host_shaders/present_lanczos.frag` with a separable 6x6 Lanczos-3 kernel
   (`abs(x) < 3.0 ? sinc(x) * sinc(x / 3.0) : 0.0`) evaluated at source texel centres with negative
   ringing clamped via `max(c_sum / w_sum, 0.0f)`. At 1:1 scaling this returns the source texel
   unchanged.
3. **SMAA zero-edge output (`dc5f24f3e8`)**: Return `float2(0.0, 0.0)` instead of `discard` in
   `SMAAColorEdgeDetectionPS` (`src/video_core/host_shaders/opengl_smaa.glsl`) so every frame
   overwrites the entire loaded `Edges` attachment in Vulkan `SMAA`. Also register
   `opengl_smaa.glsl` in `SPIRV_DEPENDENCIES` for `smaa_*` shaders so edits reliably regenerate all
   SMAA SPIR-V headers.
4. **Hidden-window frame end and GPU backpressure (`5efbffbe5e`, `45ed94b195`)**: Add
   `src/video_core/renderer_vulkan/vk_hidden_composite.h` with `HiddenCompositeTracker` (owned as a
   member of `RendererVulkan` rather than a file-scope global so title restarts never inherit stale
   hidden-frame counts) and `FinishHiddenComposite`, which calls `scheduler.Wait(scheduler.Flush())`
   before `rasterizer.TickFrame()`. Waiting on the flushed timeline tick guarantees both worker
   submission and GPU completion before delayed destruction rings advance, without touching the
   present path or stalling shutdown.
5. **Present path recovery and wait watchdog (`3b9dd83337`)**:
   - Add `src/video_core/renderer_vulkan/vk_present_recovery.h` containing `ACQUIRE_TIMEOUT_NS`
     (1 s), `ClassifyAcquire`, `SurfaceExtentChanged`, `AcquireSwapchainImage`, `PresentRecovery`,
     and `WaitWatch` (`WAIT_STALL_THRESHOLD = 1000 ms`).
   - Add `Scheduler::KnownGpuTick()` in `src/video_core/renderer_vulkan/vk_scheduler.h`.
   - Update `Swapchain::AcquireNextImage` to wait at most `ACQUIRE_TIMEOUT_NS`, classify results
     into `Present` / `Recreate` / `Throw`, report device loss via `device.ReportLoss()` on
     `VK_ERROR_DEVICE_LOST`, and preserve Orchid's `HitchTrace` scopes and active-game-FPS pacing.
   - Update `PresentManager::CopyToSwapchain` and `CopyToSwapchainImpl` to check
     `swapchain.SurfaceExtentChanged()`, bound acquire-recreate retries to `MAX_PRESENT_ATTEMPTS`
     via `AcquireSwapchainImage` (discarding the frame via `DiscardFrame` when exhausted so
     `present_done` is still signalled and `render_ready` is consumed), report recovery transitions,
     and preserve Orchid's `surface_recreation_pending` and `HitchTrace` instrumentation.
   - Run a `std::jthread watchdog` on `Swapchain` (declared last so it requests stop and joins
     first during `~Swapchain`, while `scheduler` is still alive and after `PresentManager` has
     joined `present_thread`, and breaking out immediately when `token.stop_requested()` wakes
     `watchdog_cv.wait_for`).

## Consequences

- FSR RCAS no longer distorts or suppresses sharpening along the four frame borders; Lanczos-3 is
  sharp and identity-preserving at 1:1; SMAA no longer leaves ghost edges from prior frames.
- Minimizing or hiding the window keeps per-frame descriptor queues and delayed-destruction rings
  bounded and GPU-synchronized, and resumes presenting cleanly on restore.
- A vanished display or resized surface no longer wedges `vkAcquireNextImageKHR` indefinitely;
  stalled waits over 1 s are logged once at stall and once on completion without changing teardown
  ordering (ADR 0042) or session lifetimes (ADR 0041).
- All six fixes are verified by deterministic Catch2 tests (`present_filters.cpp` running real
  compiled SPIR-V shaders on Lavapipe, `hidden_composite.cpp` running real Lavapipe `Scheduler` and
  `UpdateDescriptorQueue`, and `present_recovery.cpp`) and before/after gameplay verification.
