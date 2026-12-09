# 0042: Kernel shutdown and failed-load fixes from the fork scan

Date: 2026-12-06
Status: Accepted

## Context

Item-24 batch A11 covers sixteen fork-scan commits addressing kernel shutdown ordering,
failed-load cleanup, and Host1x / Vulkan / NVDRV teardown races:

1. **Puller semaphore waiter leak (`3671cf85f2`)**: `Tegra::Engines::Puller` had no destructor, so
   a channel torn down while waiting on a semaphore acquire left a stale entry in the process-wide
   `Nx2SemaphoreWaiters` table across sessions.
2. **Failed process load registration (`8c0553a266`)**: `Service::Process::Initialize` registered
   the `KProcess` in `KernelCore::ObjectListContainer` before `loader.Load`. When loading failed
   before `KProcess::Initialize`, `KAutoObjectWithSlabHeapAndContainer::Destroy` skipped
   `Unregister` because `IsInitialized()` was false, leaving a freed slab slot linked in the
   intrusive rbtree and corrupting subsequent kernel object allocations.
3. **Frontend stop timeout (`73180be294`)**: `MainWindow` terminated `EmuThread` after 10 s
   (`EmuThreadStopTimeoutMs`), interrupting long session teardowns mid-flight.
4. **FenceManager teardown pure-virtual race (`92b5580bea`)**: `VideoCommon::FenceManager` joined
   `fence_thread` in the base destructor after `Vulkan::FenceManager`'s derived destructor had
   already run, allowing the fencing thread to invoke pure virtual `IsFenceSignaled` / `WaitFence`.
5. **Dangling `nvhost_ctrl` host actions on destruction (`391b8e2780`)**: `~nvhost_ctrl` freed
   event `KEvent`s without deregistering pending Host1x syncpoint host actions capturing
   `[this, slot]`.
6. **Cleared `nvhost_ctrl` wait racing a running callback (`0ca3b61ae2`)**:
   `IocCtrlClearEventWait` deregistered host actions only when transitioning out of
   `EventState::Waiting`. When a callback had already moved status to `Signalling`, clear skipped
   deregistration and freed the slot while the callback's final store of `Signalled` was still
   in flight.
7. **`CDmaPusher` thread outliving `Nvdec`/`Vic` (`3c535ba67f`)**: `CDmaPusher::~CDmaPusher` was
   defaulted, so its `std::jthread` ran `ProcessMethod` after `~Nvdec` / `~Vic` destroyed their
   members, and the command-list loop checked `stop_token` only between lists.
8. **Uninterruptible Control-class syncpoint wait (`17f779c3f2`)**: `Host1x::Control::Execute`
   called `SyncpointManager::WaitHost` without a stop token, hanging `CDmaPusher::StopThread()`
   when the syncpoint's producer was already gone at shutdown.
9. **Escalated `nvhost_ctrl` wait during shutdown (`66ef4a84b0`)**: Although batch A3 (ADR 0027)
   bounded escalated waits to `StalledHostWaitBound` (500 ms), a shutdown beginning during an
   escalated wait still waited out the bound, let `UnstallApplication` resume guest execution and
   core timing mid-shutdown, and registered a new host action wait.
10. **Host1x devices running past services and GPU teardown (`3b02946ffd`)**: `Nvdec` and `Vic`
    device threads ran until `host1x_core.reset()`, after `services.reset()`,
    `service_manager.reset()`, and `gpu_core.reset()`.
11. **Guest threads running after `is_powered_on = false` (`97228ebb5b`)**: `ShutdownMainProcess`
    cleared `is_powered_on` (stopping HLE IPC reply writes) before requesting guest thread
    suspension, allowing guest threads completing IPC calls to panic with `2010-0212`.
12. **Pending AM application process surviving shutdown (`53ac6f38db`)**: Stopping during loading
    left `AppletManager::m_pending_process` holding a `Service::Process` across `kernel.Shutdown()`,
    leaking a `KProcess` reference and crashing on subsequent boots or exit.
13. **`CloseServices` holding `server_lock` across server teardown (`503bedf36a`)**:
    `KernelCore::Impl::CloseServices` cleared `server_managers` while holding `server_lock`,
    deadlocking when another guest service on core 3 entered `RunServer` while `CloseServices`
    waited for an active core-3 server to stop. Refused guest-core servers such as `psc` (`time:m`)
    also cannot be destroyed while `glue` still runs on core 3.
14. **Guest cores starting after a close during shader cache load (`0794dd12e0`)**:
    `EmuThread::run()` unconditionally called `CpuManager::OnGpuReady()` even when `stop_token`
    was already requested during `LoadDiskResources`, starting guest services just as shutdown
    began and leaving AM wedged on the next boot.

Two additional A11 rows were already covered on `origin/main` before this batch:
- `ba03ec3781` (`core: shut the kernel down when no loader is found`): `InitializeWithLoader` sets
  `out_load_result = Loader::ResultStatus::ErrorNotInitialized` before checking `out_loader`
  (`src/core/hle/service/am/process_creation.cpp:47-58`), so `System::Impl::Load` already takes
  the `load_result != Success` branch and calls `ShutdownMainProcess()`
  (`src/core/core.cpp:376-384`).
- `a037ac134f` (`video_core: request the fencing thread's stop under its lock`): `FenceManager`
  already acquired `std::scoped_lock lock{guard}` around `fence_thread.request_stop()` in
  `src/video_core/fence_manager.h:213-216` via commit `1d42348a6f`.

## Decision

Port the fourteen remaining rows in fourteen scoped commits, landing independent and Host1x/NVDRV
fixes before the core shutdown-ordering commits, with the following adaptations to Orchid:

### 1. Puller waiter cleanup (`3671cf85f2`)
- Add `Puller::~Puller()` (`src/video_core/engines/puller.{h,cpp}`) calling
  `Nx2SemaphoreWaiters::Get().Remove(this)`.
- Covered by `src/tests/video_core/semaphore_waiters.cpp` (`[nx2_waiters]`).

### 2. Process registration after load (`8c0553a266`)
- Move `KProcess::Register` in `Service::Process::Initialize` (`src/core/hle/service/os/process.cpp`)
  after `loader.Load` succeeds.
- In `KAutoObjectWithSlabHeapAndContainer::Destroy` (`src/core/hle/kernel/slab_helpers.h`),
  unregister from `ObjectListContainer` whenever `this->is_linked()` is true, independent of
  `IsInitialized()`.
- Covered by `src/tests/core/process_registration.cpp` (`[process_registration]`).

### 3. Frontend stop timeout (`73180be294`)
- Extract `EmuThreadStopTimeoutMs = 30'000` into `src/yuzu/emu_thread_stop_timeout.h` and use it
  from `src/yuzu/main_window.cpp`. Omit fork-only wait meter and shutdown step logging.
- Covered by `src/tests/yuzu/emu_thread_stop_timeout.cpp` (`[emu_thread_stop_timeout]`).

### 4. FenceManager derived teardown (`92b5580bea`)
- Extract `FenceManager::StopFenceThread()` in `src/video_core/fence_manager.h` (retaining the
  guard-locked stop request from `1d42348a6f`), call it in `Vulkan::FenceManager::~FenceManager()`
  (`src/video_core/renderer_vulkan/vk_fence_manager.{h,cpp}`), and log an error if the base
  destructor still finds `fence_thread` joinable.
- Covered by `src/tests/video_core/fence_manager_teardown.cpp` (`[fence_manager_teardown]`).

### 5. `nvhost_ctrl` host action deregistration (`391b8e2780`, `0ca3b61ae2`)
- Deregister every non-zero `event.wait_handle` in `~nvhost_ctrl()` before freeing `KEvent`s.
- In `IocCtrlClearEventWait`, deregister any non-zero `event.wait_handle` regardless of the
  previous `EventState`, while keeping `syncpoint_manager.UpdateMin` gated on `Waiting`.
- Replace `SyncpointManager`'s coarse `running_actions` counter with per-action `DueBatch`
  tracking and atomic completion flags (`src/video_core/host1x/syncpoint_manager.{h,cpp}`) so
  deregistering an already-completed action returns immediately without blocking on unrelated
  running actions.
- Covered by `src/tests/core/nvhost_ctrl.cpp` (`[nvhost_ctrl_destroy]`,
  `[nvhost_ctrl_clear_running]`) and `src/tests/video_core/syncpoint_manager.cpp`
  (`[syncpoint_host_cancel]`).

### 6. `CDmaPusher` teardown, Control wait stop, and Host1x device shutdown (`3c535ba67f`, `17f779c3f2`, `3b02946ffd`)
- Add `CDmaPusher::StopThread()`, check `stop_token.stop_requested()` per command word, and call
  `StopThread()` first in `~Nvdec()` and `~Vic()`.
- Add `SyncpointManager::WaitHost(syncpoint_id, expected_value, stop_token)` (preserving
  `IsValidSyncpoint`) and pass `stop_token` through `CDmaPusher::ExecuteCommand` and
  `Host1x::Control`.
- Add `Host1x::StopDevices()`, `ValidFd`, `devices_mutex`, and `devices_stopped`
  (`src/video_core/host1x/host1x.{h,cpp}`), and call `host1x_core->StopDevices()` in
  `ShutdownMainProcess()` right after `kernel.SuspendEmulation(true)` and before `services.reset()`.
- Covered by `src/tests/video_core/cdma_pusher_teardown.cpp`, `cdma_pusher_wait_stop.cpp`, and
  `host1x_stop_devices.cpp` using a UB-free `Tests::Host1xTestProcess`.

### 7. Escalated wait shutdown coordination (`66ef4a84b0`)
- Add `SyncpointManager::WaitHostFor(..., timeout, stop_token)`, `Core::ResumesAfterStall`,
  `System::StopToken()`, stop checks in `StallApplication()` / `UnstallApplication()`, and a
  `suspend_guard` barrier immediately after `stop_event.request_stop()` in `ShutdownMainProcess()`.
- `WaitHostStalled` preserves batch A3's 500 ms `StalledHostWaitBound` during normal play
  (`EscalatedWaitResult::TimedOut` still registers the event wait) while waking immediately on
  shutdown (`EscalatedWaitResult::Stopped` returns `Timeout` without registering a new wait or
  resuming the guest).
- Covered by `src/tests/core/nvhost_ctrl_escalated_wait.cpp` (`[escalated_wait]`) alongside
  `[host_wait_bound]`.

### 8. Core shutdown ordering (`97228ebb5b`, `53ac6f38db`, `503bedf36a`, `0794dd12e0`)
- Add `KernelCore::RequestSuspendEmulation()` and call it before `is_powered_on = false` in
  `ShutdownMainProcess()` (`97228ebb5b`; its process-registration half is covered by `8c0553a266`).
- Add `AppletManager::DropPendingProcess()` (non-blocking `try_to_lock`, releasing `Process`
  outside `m_lock`) and call it in `ShutdownMainProcess()` after `services.reset()` and before
  `kernel.ShutdownCores()` (`53ac6f38db` / `0794dd12e0`).
- In `KernelCore::Impl::CloseServices()`, move `server_managers` and `refused_servers` out under
  `server_lock` and destroy them outside the lock; reset `services_closed = false` under
  `server_lock` at the end of `KernelCore::Impl::Shutdown()`. Add `ServerManager::SkipLoop()`.
  When `KernelCore::RunServer` refuses a guest-core server (`!IsDummyThread()`), call
  `manager->SkipLoop()` before storing it in `refused_servers` until `KernelCore::Shutdown()`
  (after core 3 stops); refused host-core servers retain caller ownership and run `SkipLoop()` in
  `ServerManager::RunServer` so `Services::~Services()` destroys them before `host1x_core.reset()`
  in accordance with ADR 0022 (`503bedf36a` / `0794dd12e0`).
- In `EmuThread::run()` (`src/qt_common/render/emu_thread.cpp`), skip
  `QtCommon::system->GetCpuManager().OnGpuReady()` when `stop_token.stop_requested()` is already
  set; `ServiceManager::Close()` and `Services` host-thread joining from `0794dd12e0` are already
  provided by ADR 0022.
- Covered by `src/tests/core/shutdown_suspend_order.cpp`, `am_drop_pending_process.cpp`,
  `service_registration.cpp` (`[service_close_lock]`), and `src/tests/qt_common/emu_thread_stop.cpp`.

## Consequences

- Stopping during boot shader cache load no longer wakes guest cores, deadlocks `CloseServices` on
  `server_lock`, leaks `AppletManager::m_pending_process`, or hangs the subsequent boot.
- Stopping during gameplay or video decode cleanly joins `FenceManager`, `CDmaPusher`, and Host1x
  device threads before derived destructors, services, and the GPU tear down, without dangling
  `nvhost_ctrl` callbacks or mid-shutdown guest resumes.
- Batch A3's 500 ms `StalledHostWaitBound`, ADR 0022's host-service thread joining, and batch A10's
  `nx2:gsv` / `HeapMapper` / `FlatAllocator` lifetimes remain intact.

## Follow-up: HostTiming outliving the kernel on early abort (item 137)

None of the A11 rows covers `System::Impl` member order: `core_timing` is declared before
`kernel`, so `~Impl` destroys the kernel first and `~CoreTiming` joins the HostTiming thread only
afterwards. A frontend that returns right after `System::Initialize()` (e.g. `orchid-cli` when the
window or the load fails) destroys the `System` before that thread ran its `on_thread_init`, which
then calls `KernelCore::RegisterHostThread` on the destroyed kernel (use after destruction; a hang
or crash depending on the freed memory). `~Impl()` now calls `core_timing.Reset()` first, which
stops and joins HostTiming while every member is alive; `~CoreTiming`'s own `Reset()` is then a
no-op. Reordering the members was rejected: kernel teardown paths (e.g. `KHardwareTimer::Finalize`)
unschedule CoreTiming events and would then outlive `core_timing`. Covered by `src/tests/core/core_timing.cpp`
(`[early_abort]`) through the test seams `core_timing:before-thread-init` and `kernel:destroying`.
