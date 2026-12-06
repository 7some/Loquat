# 0043: Audio stop hangs and settings/cache persistence fixes from the fork scan

Date: 2026-12-06
Status: Accepted

## Context

Item-24 batch A12 covers seven fork-scan commits addressing audio renderer shutdown hangs,
atomic settings and play-time persistence with safe stuck-stop exit, pipeline-cache shutdown
serialization, driver shader disk cache sizing, and crash-safe NUP temporary spill files:

1. **Audio renderer stop hang (`05370fb4b6`)**: `AudioRenderer::Wait()` blocked on
   `mailbox.Receive(Direction::Host)` with no stop token, and `AudioRenderer::Stop()` waited
   for a `Message::Shutdown` reply before requesting `main_thread.request_stop()`. When a render
   stalled in `SinkStream::WaitFreeSpace`, stopping hung `SystemManager::Stop()` and
   `AudioRenderer::Stop()` until the audio service stop timeout fired.
2. **Stopped renderer state leaking across restarts (`ba0849b64c`)**: Ending a render via the
   stop token could leave a partially processed command buffer or unconsumed mailbox reply for
   the next `AudioRenderer::Start()`, where a new session could resume or touch stale buffers.
3. **Deterministic render-parked test hook (`dd4b3ffc3c`)**: Audio renderer stop tests raced
   `AudioRenderer::Main` when stopping immediately after `Signal()`.
4. **Atomic settings/play-time persistence and stuck-stop exit (`10695b0822`)**:
   - `IOFile::Close()` returned `void`, hiding deferred `fclose` write failures.
   - `Config::WriteToIni()` already used atomic temp-file writes with `fsync` (ADR 0008), but
     only tried one `.tmp.<pid>.<n>` filename (failing on `EEXIST` collisions from a recycled
     PID), did not preserve POSIX group ownership, and ignored `permissions()` errors.
   - `PlayTimeManager` truncated `playtime.bin` in place on every save and held `database_mutex`
     across file I/O.
   - `MainWindow::TerminateEmulationThread()` called `QThread::terminate()`, which can orphan
     heap or driver locks held by the emulation thread and freeze the whole process.
5. **Queued pipeline serialization dropped at shutdown (`2781492861`)**:
   `PipelineCache::~PipelineCache()` did not wait for `serialization_thread` before destroying
   it, so `ThreadWorker` requested stop and dropped late-session pipelines still queued for the
   disk cache, and could race an in-flight periodic `SerializeVulkanPipelineCache` task.
6. **1 GiB driver shader disk cache cap (`2fb1ba80db`)**: Mesa and NVIDIA default their shader
   disk caches to 1 GiB on Linux desktop, evicting compiled shaders for large games across runs.
7. **NUP spill files surviving crashes (`ccac4aca3a`)**: Large zstd NUP members spilled to
   temporary files under `cache/nup` were deleted only in `NupSpillFile::~NupSpillFile()`,
   leaving multi-gigabyte temporary files on disk after a crash or forced kill.

## Decision

Port all seven rows as seven scoped commits while preserving ADR 0008's `fsync`-backed config
persistence and no-save-on-destroy `PlayTimeManager`, ADR 0041's session/allocator lifetimes,
and ADR 0042's 30 s `EmuThreadStopTimeoutMs` and kernel shutdown ordering:

### 1. Audio renderer stop and restart hygiene (`05370fb4b6`, `ba0849b64c`, `dd4b3ffc3c`)
- `AudioRenderer::Wait(std::stop_token stop_token = {})` forwards `stop_token` to
  `mailbox.Receive(Direction::Host, stop_token)` and returns early when stopped without
  clearing command buffers still owned by an active render.
- `SystemManager::InitializeUnsafe()` passes the manager thread's `stop_token` to
  `audio_renderer.Wait(stop_token)`.
- `AudioRenderer::Stop()` stops `main_thread` solely via `request_stop()` and `join()` (no
  `Message::Shutdown` round-trip), then clears `command_buffers = {}` and resets `mailbox`.
  `AudioRenderer::Main()` receives with `stop_token` and exits immediately when stop is
  requested.
- `SinkStream` exposes a no-op protected virtual hook `WaitingForSpace()`, called under
  `release_mutex` when `WaitFreeSpace` enters its wait loop with `!can_continue()`, so tests
  park deterministically before stopping.
- Covered by `src/tests/audio_core/renderer_stalled_stream.cpp` (`[renderer_stalled_stream]`).

### 2. Atomic config/play-time writes and watchdog-guarded stuck exit (`10695b0822`)
- `Common::FS::IOFile::Close()` returns `bool` (`true` when already closed or `fclose == 0`).
- `Config::WriteToIni()` retains ADR 0008's `fflush` + `fsync`/`_commit`, directory `fsync`,
  symlink resolution, and `0666` default creation permissions, and adds up to 16 retries on
  `EEXIST`, POSIX group preservation via `chown` (falling back to `owner_all` if group cannot
  be kept), and temp-file cleanup + abort if `std::filesystem::permissions` fails.
- `PlayTimeManager` retains `~PlayTimeManager() = default` (ADR 0008), adds `save_mutex` to
  serialize updates and writes, snapshots `database` under `database_mutex` so `GetPlayTime()`
  never blocks on file I/O, and writes atomically to `playtime.bin.tmp` with `Commit()`,
  `Close()`, and `rename()`.
- `MainWindow` replaces `TerminateEmulationThread()` with `ExitIfEmulationThreadStuck()` plus
  a detached watchdog started on `OnEmulationStopTimeExpired()` (retaining A11's 30 s
  `EmuThreadStopTimeoutMs` and adding `StuckStopSaveGraceMs = 5'000` and
  `IsStuckExitDeadlineReached` in `src/yuzu/emu_thread_stop_timeout.h`). If the emulation
  thread is still running after the timeout, the watchdog arms a 5 s grace deadline, saves
  play time, UI state, hotkeys, and config atomically, stops logging, and terminates the
  process cleanly via `std::_Exit` / `TerminateProcess`.
- Covered by `src/tests/frontend_common/config_persistence.cpp`,
  `src/tests/frontend_common/play_time.cpp`, and `src/tests/yuzu/emu_thread_stop_timeout.cpp`.

### 3. Pipeline cache shutdown flush (`2781492861`)
- Extract `Vulkan::FlushPipelineSerializationForShutdown(Common::ThreadWorker&, const std::function<void()>&)`
  called by `PipelineCache::~PipelineCache()`. It calls `serialization_thread.WaitForRequests()`
  before running `SaveUsedPipelines()` and `SerializeVulkanPipelineCache(...)`, draining every
  queued pipeline record and any in-flight periodic Vulkan cache flush before shutdown writes.
- Covered by `src/tests/video_core/vulkan_pipeline_cache_data.cpp`
  (`[pipeline_cache_shutdown_flush]`).

### 4. Driver shader disk cache sizing (`2fb1ba80db`)
- Add `FrontendCommon::SetUpShaderDiskCaches()` (`src/frontend_common/shader_disk_cache.{h,cpp}`)
  configuring non-overwriting Unix desktop defaults: `__GL_SHADER_DISK_CACHE_PATH` under
  `<XDG_CACHE_HOME|HOME/.cache>/orchid/nvidia`, `__GL_SHADER_DISK_CACHE_SIZE=10737418240`, and
  `MESA_SHADER_CACHE_MAX_SIZE=10G`.
- Call it at startup in both `src/yuzu/main.cpp` (after `LoadNx2Switches`, before
  `StartupChecks`) and `src/yuzu_cmd/yuzu.cpp` (`SDL_AppInit`), and log active NVIDIA/Mesa
  shader disk cache environment values in `PipelineCache::PipelineCache`.
- Covered by `src/tests/frontend_common/shader_disk_cache.cpp` (`[shader_disk_cache]`).

### 5. Crash-safe NUP spill files (`ccac4aca3a`)
- `NupContainer` names spill files `<pid>-<16-lower-hex>-<cache_index>.tmp`, opens them
  `ReadWrite`, and on POSIX immediately unlinks the path before streaming decompressed bytes so
  the OS reclaims the inode on any crash or `SIGKILL`.
- On first construction using the default spill directory (`cache/nup`), `RemoveSpillsOfEndedRuns`
  sweeps only regular non-symlink files strictly matching Orchid's spill naming patterns:
  `<nonzero-pid>-<16-lower-hex>-<digits>.tmp` whose owner PID has exited (with bounds checks so
  `kill()` never receives `<= 0`), or legacy `<16-lower-hex>-<digits>.tmp` older than 1 hour.
  Unrelated `.tmp` files, other files, and symlinks are never deleted.
- Covered by `src/tests/core/nup_writer.cpp` (`[nup]`, `[nup_spill_cleanup]`).

## Consequences

- Stopping a game while audio plays or while an audio backend stalls no longer hangs
  `SystemManager::Stop()` or `AudioRenderer::Stop()`, and restarted renderers begin with clean
  command buffers and mailboxes.
- Settings and play-time writes remain atomic across kills, `EEXIST` collisions, and stuck
  teardown exits without risking orphaned locks from `QThread::terminate()`.
- Late-session pipelines flush to the disk cache on shutdown and Mesa/NVIDIA desktop drivers
  keep up to 10 GiB of compiled shaders across sessions.
- Killed or crashed runs leave zero NUP temporary spill files on Linux and strictly clean up
  only Orchid's own spill files on subsequent runs.
