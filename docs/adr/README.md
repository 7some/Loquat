# Architecture decision records

Decisions and facts the code cannot show. Code in `src/` carries no comments ([0001](0001-no-code-comments.md)); look up a symbol here instead.

| ADR | Covers |
|---|---|
| [0001](0001-no-code-comments.md) | No code comments, the ratchet, the four verdicts |
| [0002](0002-nx2-graphics-system-server-and-its-sessions.md) | nx2:gsv and its sessions: syncpt, native memory and images, GameChat, camera, nvsrv, stub interfaces |
| [0003](0003-nx2-display-session-vi2-and-frame-presentation.md) | vi2 display session, present pacing, swap interval, vsync events, display queries |
| [0004](0004-nx2-video-decoder-service.md) | Video decoder service and `Nx2VideoDecoder` |
| [0005](0005-nx2-gpu-session-gpu-memory-and-command-synchronisation.md) | GPU session, GPU-only and sparse regions, device ranges, GPU-written pages, semaphores |
| [0006](0006-nx2-audio-services-aud-u-auddmg-u-audsmx-u.md) | aud:u, auddmg:u, audsmx:u sysmix streams |
| [0007](0007-nx2-diagnostics-switches.md) | `EDEN_NX2_*` profiling, tracing and capture switches |
| [0008](0008-host-and-container-fixes-from-the-fork-scan.md) | KIP and NUP parsing, play time and config saves, orphaned profiles, motion, Windows partial unmaps, kernel shutdown order, present and sampler failure paths |
| [0009](0009-built-in-game-patches-in-the-add-ons-tab.md) | Built-in game patches in the Add-Ons tab; Yoshi fixed-resolution patch words |
| [0010](0010-shader-folding-and-ir-operands.md) | Bitfield constant folding, constant-buffer texture handles, immediate phi operands |
| [0011](0011-kernel-thread-termination.md) | Scheduler and process lock ordering during thread termination |
| [0012](0012-cmif-output-buffer-contents.md) | Preserving guest bytes in partially written CMIF output buffers |
| [0013](0013-native-program-capture-geometry-exit-envelope.md) | Native program capture end at the geometry exit handler (issue 111) |
| [0014](0014-vulkan-pipeline-build-ownership.md) | Vulkan pipeline build claims, completion and progress lifetime |
| [0015](0015-texture-cache.md) | Texture cache upload and write-back |
| [0016](0016-guest-memory-spans.md) | Guest address-space span lookup |
| [0017](0017-switch-2-guest-counter-rate.md) | Switch 2 guest counter rate across CPU clock settings |
| [0019](0019-gpu-page-table-writer-serialisation.md) | GPU page-table writer serialisation: `notify_guard`, `pte_guard`, page-table ops |
| [0021](0021-texel-buffer-descriptor-fallback.md) | Texel buffer bindings fall back to a legal descriptor instead of skipping the draw |
| [0022](0022-service-registration-after-shutdown.md) | `Services` owns and joins its host service threads; blocking lookups end on `ServiceManager::Close` |
| [0023](0023-cubeb-recovery-clock-and-watchdog-test-seam.md) | Cubeb recovery clock and the watchdog test seam |
| [0024](0024-reactive-flushing-per-title.md) | Titles that keep reactive flushing on instead of read traps (Yoshi, Kirby, Pokopia) |
| [0025](0025-kirby-air-riders-shader-and-macro-fork-fixes.md) | Iterative storage-buffer walks, uniform TEX register spans, warp ordering of shared stores, back-to-back macro calls |
| [0026](0026-pokopia-and-bananza-rendering-fork-fixes.md) | Pokopia and Bananza rendering fixes from the fork scan (sparse joins, clears, downloads, storage pointers, passthrough outputs) |
| [0027](0027-gpu-and-emulator-hang-fork-fixes.md) | GPU and emulator hang fixes from the fork scan (CAS ceiling, single-return helpers, RADV mesh SGPRs, geometry rebind, split writes around calls, bounded host waits, font fallback) |
| [0028](0028-hyrule-warriors-and-xenoblade-perf-fork-fixes.md) | Hyrule Warriors and Xenoblade performance fixes from the fork scan (present wait per title, evictions without GPU waits, gloom decal lowering, samples query carry) |
| [0029](0029-dependency-diet-gdb-listener-and-windows-symlink-fallback.md) | Dependency diet (item 180): GDB listener close order, loopback test seam, Windows reparse-tag fallback and stack buffer, normalized FFmpeg prefix check |
| [0030](0030-low-vram-staging-and-astc-fork-fixes.md) | Low-VRAM staging and ASTC decode fixes from the fork scan (staging OOM recovery, 32 MiB upload chunks, batched ASTC decode with scratch retry) |
| [0031](0031-switch-2-edition-program-selection.md) | Switch 2 Edition restarts, program indices and loose or packed update data |
| [0032](0032-nx2-loading-notes.md) | Eden on Switch 2 titles: loading notes of the nx2 branch |
| [0033](0033-gpu-thread-split.md) | Front and back GPU thread split (`EDEN_NX2_SPLIT`, on by default) |
| [0034](0034-unmapped-device-read-attribution.md) | Unmapped device-read attribution (`EDEN_NX2_UNMAPPED_READ_TRACE`) |
| [0035](0035-vulkan-only-renderer.md) | Vulkan is the only renderer; legacy `backend` values map to Vulkan or Null |
| [0036](0036-workgroup-barriers-in-divergent-compute-flow.md) | Barriers in divergent compute control flow: uniform reach with predicated work, bail-outs, Mario Kart World replay |
| [0037](0037-xenoblade-fire-emblem-yoshi-wonder-correctness-fork-fixes.md) | Xenoblade, Fire Emblem, Yoshi and Wonder correctness fixes from the fork scan (Ampere lowerings, capture end, cube-array hint, feedback-loop key, large buffer cuts, indirect argument retry) |
| [0038](0038-switch2-edition-upgrade-pack-vulkan-pick-and-bsd-loopback.md) | Switch 2 Edition upgrade pack RomFS layering, Vulkan discrete GPU pick saved by name, and BSD TCP loopback in airplane mode |
| [0039](0039-gpu-crash-guards-fork-fixes.md) | GPU crash guards and stability fixes from the fork scan (depth SPIR-V type, null buffer/view/subresource guards, query pool locks, retired image retention, descriptor payload sync, shared memory bounds, pipeline cache read retry, screenshot guard, VFS handle cache) |
| [0040](0040-astc-memory-reaping-and-quality-fork-fixes.md) | ASTC memory reaping, copy synchronization and BCn quality fixes from the fork scan (transfer access masks in `CopyBufferToImage`, 64 MiB prefix-first transcode reaper, `DeviceLocal` staging drain, sticky BC3 alpha addresses, `bc_encoder` un-inset endpoint candidates, size-class and in-flight decode image reuse) |
| [0041](0041-nx2-video-decoder-and-session-lifetime-fork-fixes.md) | NX2 video decoder and session lifetime fixes from the fork scan (RGBA/BGRA pitch check, VP9 range encoder carries and frame-gen pacing, syncpoint mirror order, per-stream EOS frame, output-ready wakeup, bounded decoder image pools, destroy/write serialization, raw session ref release, shared `HeapMapper` lifetime, `FlatAllocator` and `nvhost_as_gpu` leak/unpin fixes) |
| [0042](0042-kernel-shutdown-and-failed-load-fork-fixes.md) | Kernel shutdown and failed-load fixes from the fork scan (Puller waiter cleanup, post-load process registration, 30 s stop timeout, `FenceManager::StopFenceThread`, `nvhost_ctrl` host action deregistration and shutdown-aware escalated waits, `CDmaPusher` / Control / `Host1x::StopDevices` teardown, pre-power-off suspend request, `AppletManager::DropPendingProcess`, lock-free `CloseServices`, shader-load close skipping `OnGpuReady`) |
| [0043](0043-audio-stop-and-settings-cache-persistence-fork-fixes.md) | Audio stop hangs and settings/cache persistence fixes from the fork scan (stop-aware `AudioRenderer::Wait`/`Stop` and restart cleanup, `SinkStream::WaitingForSpace`, atomic `PlayTimeManager` and `EEXIST`-safe `Config::WriteToIni`, watchdog-guarded `ExitIfEmulationThreadStuck`, `PipelineCache` shutdown serialization drain, 10 GiB Mesa/NVIDIA shader disk cache defaults, unlinked and strictly matched NUP spill cleanup) |
| [0044](0044-guest-controlled-bounds-fork-fixes.md) | Guest-controlled bounds and host guard fixes from the fork scan (`MacroMDI` fallback bounds, Vulkan Force max clocks fallback, Windows Dynarmic commit retry, empty TIC 2D fallback + `CACHE_VERSION` bump, descriptor table limit/lookup bounds, NVDEC submit/H264/VP9 bounds, Vic chroma/row/swizzle/scratch/`FitBlend` bounds, `InputParcel` read bounds, linear unswizzle bound and cooldown init, SWKBD storage/reply bounds, fatal/MiiEdit/Auth/Cabinet struct bounds, NIFM temporary profile buffer check) |
| [0045](0045-jit-and-undefined-behaviour-fork-fixes.md) | JIT and undefined-behaviour fixes from the fork scan (unsigned negative `FPToFixed` rounding, negative round-up overflow check, x64 `A64EmitX64::Emit` exception reporting, x64 `ExclusiveMonitor` `SpinLock` host-MXCSR pre-init, console-sized NSO argument block) |
| [0046](0046-present-lifetime-and-window-filters-fork-fixes.md) | Present lifetime and window filter fixes from the fork scan (FSR RCAS edge clamp, separable Lanczos-3 kernel, SMAA zero-edge output, hidden-window GPU-waited frame ticks, bounded `vkAcquireNextImageKHR` recovery and present wait watchdog) |
| [0047](0047-frontend-crash-and-data-loss-fork-fixes.md) | Frontend crash and data-loss fixes from the fork scan (NCE combobox guard, Album PNG decoding and buffer free, UTF-8 input profile paths, non-throwing data/firmware filesystem helpers, mod install error reporting and non-destructive rename, atomic `profiles.dat` replacement, full-disk FS write/resize/create/rename error propagation) |
| [0049](0049-xenoblade-2-amd-cloud-position-varyings.md) | Xenoblade Chronicles 2 cloud flicker on AMD (`PositionVaryingPass` rebuilds position varyings from the fragment coordinate and the host viewport, title and AMD gated, `reconstruct_position_varyings` in the shader translation key) |
| [0050](0050-nup-codec-3-zstd-chunked.md) | NUP codec 3: members above 64 KiB stored as independent zstd blocks behind a size table, read block by block, validated table, `--nup-chunked` and `--chunk-nup` |
| [0051](0051-totk-ampere-lowering-gaps.md) | Tears of the Kingdom shaders the Ampere lowering rejected (register `SGXT`, `F2F` F32/F64, `DMUL`/`DADD`/`DFMA` forms, `SR_THREAD_KILL`, `TLD` AOFFI, `REDUX`/`RED` MIN.S32, immediate `UIMAD.WIDE.U32` of the cutscene video programs) |
| [0052](0052-vulkan-pipeline-cache-files.md) | Vulkan pipeline cache files: no driver blob on NVIDIA, AMD proprietary and RADV (their disk caches replace it), used-pipeline list written on the serialization thread |
| [0053](0053-nup-icons-and-user-covers.md) | NUP icons from any package, user covers in the covers directory, `Set Cover Image...`, and the one-time `tools/fetch-covers.py` helper |
