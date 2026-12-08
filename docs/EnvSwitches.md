# Environment switches

Every `EDEN_*` and `ORCHID_*` environment variable that code in `src/` reads. The Windows build
also reads them from `nx2_switches.txt` next to the executable (`dist/`). The details live
next to the `getenv` call. `tools/checks/env-switches-registered.sh` fails when `src/` reads a
name that is missing here. Add a row when you add a switch, and remove the row when you
delete the switch.

Kinds: `toggle` turns a behaviour on or off (workarounds, A/B comparisons). `tune` sets a
number. `debug` writes logs, traces or dumps. `harness` drives unattended runs. `test` is read
only by `src/tests`.

Default means the behaviour when the variable is unset.

| Name | Default | Kind | Doc |
|---|---|---|---|
| `EDEN_AUTO_BUTTONS` | unset | harness | Hold buttons and stick directions at fixed times after launch (format: `hid_core/frontend/auto_buttons.h`). |
| `EDEN_FRAME_STEP_FPS` | off (set = on) | toggle | Turn on the frame-step fps patch for test profiles made before the `frame_step_fps` setting existed. |
| `EDEN_FRAME_TELEMETRY_DIR` | unset | harness | Directory for FrameTelemetry per-frame records (harness fps and hitch data). |
| `EDEN_HANDLE_TRACE_DIR` | unset | debug | Directory for the texture handle trace (`video_core/texture_handle_trace.h`). |
| `EDEN_IMAGE_TEST_OUTPUT` | unset | test | Write the SPIR-V of the storage-image tests to this directory. |
| `EDEN_NATIVE_SHADER_OVERRIDE_DIR` | unset | debug | Load hand-fixed native shader programs from this directory and wait for a missing one (`program_override.h`). |
| `EDEN_NATIVE_SHADER_OVERRIDE_NO_WAIT` | off (set = on) | debug | Do not wait for missing override files. |
| `EDEN_NS2_FULL_TEXTURES` | off (set = on) | toggle | Keep Switch 2 textures larger than 2048 at full size instead of starting at a smaller mip. |
| `EDEN_NX2_ACQUIRE_PEEK` | on (0 = off) | toggle | Let the split front check grow-only semaphore acquires itself, so it does not drain the back first. |
| `EDEN_NX2_ACQUIRE_QUEUED` | off (1 = on) | toggle | Skip the drain for acquires that a release still queued for the back meets. |
| `EDEN_NX2_ASTC_ARRAY_MIB` | 512 (256 under 7 GiB) | tune | Most MiB a trimmed ASTC array keeps on the host. |
| `EDEN_NX2_ASTC_BC1` | on (0 = off) | toggle | Re-compress suitable ASTC images to BC1; 0 keeps every one in BC3. |
| `EDEN_NX2_ASTC_FLUSH` | submit (0 = wait) | toggle | After a GPU ASTC decode submit (1) or wait for it (0). |
| `EDEN_NX2_ASYNC_TRANSLATION` | on (0 = off) | toggle | Translate native shaders on worker threads. |
| `EDEN_NX2_AUTO_STUB` | off (set = on) | toggle | Auto-stub unimplemented service commands like the `use_auto_stub` setting. |
| `EDEN_NX2_AVX512` | on (0 = off) | toggle | Let the dynarmic JIT use AVX-512. |
| `EDEN_NX2_BACK_SPIN` | 8192 | tune | Pause instructions the split back spins before it sleeps. |
| `EDEN_NX2_BUFFER_DOWNLOADS` | policy | toggle | Force asynchronous buffer downloads on (1) or off (0). |
| `EDEN_NX2_CMD_DRAIN` | off (1 = on) | toggle | Let the split front check GPU-written command pages before it waits for the back. |
| `EDEN_NX2_CNTFRQ` | host | tune | Override the guest counter frequency in Hz (A/B tests). |
| `EDEN_NX2_CNTPCT_PAUSE` | on (0 = off) | toggle | Pause the host core when the guest spins on the counter. |
| `EDEN_NX2_CORE_READBACK_CACHE` | on (other than 1 = off) | toggle | Cache core-side GPU readbacks (`core/memory/core_readback_cache.h`). |
| `EDEN_NX2_CRASH_DUMP` | unset | debug | Windows: on a crash, print the faulting stack and write a minidump to this directory. |
| `EDEN_NX2_CROP_HEIGHT` | 0 | tune | Force the presented crop height. |
| `EDEN_NX2_CROP_WIDTH` | 0 | tune | Force the presented crop width. |
| `EDEN_NX2_DESCRIPTOR_FRAME_BYTES` | device | tune | Bytes of descriptor buffer per frame. |
| `EDEN_NX2_DLSS_REPLACEMENT` | FSR 3.1 | toggle | `standin` uses the simple stand-in instead of FSR 3.1 for the DLSS pass. |
| `EDEN_NX2_DRAW_TUNING` | on (0 = off) | toggle | Switch 2 draw path tuning in the buffer cache. |
| `EDEN_NX2_DUMP` | unset | debug | `<present>:<addr>:<size>[,...]`: at that present, save GPU ranges as `nx2-dump-<addr>.bin`. |
| `EDEN_NX2_EMPTY_SYSTEM_DATA` | on (0 = off) | toggle | Serve an empty archive for missing Switch 2 system data; 0 fails the request. |
| `EDEN_NX2_FENCE_BATCH` | 64 (0 = 1) | tune | Fences signalled per batch; 0 signals one at a time. |
| `EDEN_NX2_FLUSH_COALESCE` | on (0 = off) | toggle | Coalesce page runs before a memory flush. |
| `EDEN_NX2_FLUSH_DRAWS` | 128 | tune | Native draws recorded before a submit to keep the host GPU busy. |
| `EDEN_NX2_FRAME_CAPTURE` | unset | debug | Save every 120th presented frame as TGA in this directory. |
| `EDEN_NX2_FRAMES_AHEAD` | per title | tune | Frames the guest may present ahead of the host GPU. |
| `EDEN_NX2_GPFIFO_DUMP` | unset | debug | Capture GPFIFO submissions to this path (GpfifoCapture). |
| `EDEN_NX2_GPU_PROFILE` | off (set = on) | debug | Log GPU thread zone times every 10 s (`nx2_profile.h`). |
| `EDEN_NX2_GPU_WAIT_SPIN_US` | 0 | tune | Microseconds to spin before sleeping in a GPU wait. |
| `EDEN_NX2_GSV_HOST_THREAD` | on (0 = off) | toggle | Run the nx2:gsv sessions on a host thread of their own. |
| `EDEN_NX2_HANG_TRACE` | unset | debug | Write a per-dispatch hang trace to this file (rotates at 200000 lines). |
| `EDEN_NX2_HANG_TRACE_SYNC` | off (set = on) | debug | Wait after every traced dispatch to name the hanging one. |
| `EDEN_NX2_HIDE_WINDOW` | off (set = on) | harness | Hidden, unfocusable SDL window for test runs. |
| `EDEN_NX2_HITCH_TRACE` | off (1 = on) | debug | Hitch trace of presents, shader and pipeline compiles. |
| `EDEN_NX2_IMAGE_TRACE` | off (set = on) | debug | Log GPU memory registrations and mappings. |
| `EDEN_NX2_INDIRECT_MACRO` | on (0 = off) | toggle | Let the split front turn draw macros into indirect draws. |
| `EDEN_NX2_INLINE_DEFER` | on (0 = off) | toggle | Defer cache invalidation for inline uploads. |
| `EDEN_NX2_IPC_MIN_US` | 50 | tune | Microseconds an HLE reply holds the client back (Mario Tennis Fever); 0 = off. |
| `EDEN_NX2_IPC_SUMMARY` | off (set = on) | debug | Log request counts per service command every 5 s. |
| `EDEN_NX2_IPC_TRACE` | off (set = on) | debug | Log every dispatched service command and its result. |
| `EDEN_NX2_KEEP_ASTC` | off (1 = on) | toggle | Keep uncompressed ASTC on cards under 12 GiB instead of BC3. |
| `EDEN_NX2_KEY_SCRIPT` | unset | harness | Replay key presses at given frames or seconds (`@<file>` reads a file). |
| `EDEN_NX2_MACRO_COPY` | off (set = on) | toggle | Always copy macro parameters (comparisons). |
| `EDEN_NX2_METHOD_TRACE` | off (set = on) | debug | Log every engine method call. |
| `EDEN_NX2_MME_JIT` | on (0 = off) | toggle | Compile compute-class macros. |
| `EDEN_NX2_MME_MEMO` | on (0 = off) | toggle | Replay the writes of repeated macro calls. |
| `EDEN_NX2_MME_MEMO_STATS` | off (set = on) | debug | Log the macro memo counters every 2^24 calls. |
| `EDEN_NX2_MME_RECORD` | unset | debug | Record 200000 macro calls and the code to this file for offline interpreter checks. |
| `EDEN_NX2_MME_RECORD_SKIP` | 0 | debug | Calls to skip before `EDEN_NX2_MME_RECORD` starts. |
| `EDEN_NX2_MME_RT_DUMP` | unset | debug | Dump the method writes of JIT-compiled macros to this directory (`macro_turing_jit.h`). |
| `EDEN_NX2_NO_MESH` | off (set = on) | toggle | Skip task/mesh draws (A/B comparisons). |
| `EDEN_NX2_NO_MESH_FILE` | unset | toggle | Skip task/mesh draws while this file exists. |
| `EDEN_NX2_NO_NATIVE_ASTC` | off (set = on) | toggle | Report no native ASTC support so the transcode path runs (lavapipe tests). |
| `EDEN_NX2_NO_PUSH_DESCRIPTORS` | off (set = on) | toggle | Lavapipe only: drop push descriptors. |
| `EDEN_NX2_NO_XC2_CLOUDS` | on (1 = off) | toggle | Turn off the Xenoblade 2 AMD cloud fix (position varyings rebuilt from the fragment coordinate, ADR 0049); A/B comparisons. |
| `EDEN_NX2_PARK_SPLIT_METHODS` | off (set = on) | toggle | Park methods split across command list entries. |
| `EDEN_NX2_PB_CHECK` | off (set = on) | debug | Check that command lists do not change after submit; keep the parsed entries for dumps. |
| `EDEN_NX2_PBFLUSH` | on (0 = off) | toggle | Flush macro parameters read from GPU-written command memory. |
| `EDEN_NX2_PB_SNAPSHOT` | on (0 = off) | toggle | Execute command lists from a snapshot taken at submit. |
| `EDEN_NX2_PRELOAD_ALL_PIPELINES` | off (1 = on) | toggle | Preload every cached pipeline, not only recently used ones. |
| `EDEN_NX2_PRESENT_STATS` | 600 | tune | Presents averaged per present-statistics line. |
| `EDEN_NX2_PRIVATE_DEVICE_RANGES` | off (set = on) | toggle | One device range per address space (A/B aid). |
| `EDEN_NX2_PULLER_TRACE` | off (set = on) | debug | Log every puller method. |
| `EDEN_NX2_QUERY_TRACE` | off (set = on) | debug | Log every query report. |
| `EDEN_NX2_READBACK_DIAGNOSTICS` | off (set = on) | debug | Readback timing diagnostics (`core/memory/readback_diagnostics.h`). |
| `EDEN_NX2_READ_TRAPS` | on (0 = off) | toggle | Protect only GPU-written pages until their first CPU read. |
| `EDEN_NX2_REJECT_RECHECK` | on (0 = off) | toggle | Recheck rejected native shaders when their memory changes. |
| `EDEN_NX2_RESETFIX` | on (0 = off) | toggle | Run Donkey Kong Bananza's indirect-record reset on the CPU. |
| `EDEN_NX2_RESNAPSHOT` | on (0 = off) | toggle | Copy command lists again when they are still being written at submit. |
| `EDEN_NX2_SAMPLE` | unset | debug | Windows sampling profiler: thread names to sample (`yuzu_cmd/nx2_sampler.cpp`, ADR 0007). |
| `EDEN_NX2_SAMPLE_OUT` | `nx2_samples.txt` | debug | Output file of the sampling profiler. |
| `EDEN_NX2_SAMPLE_SECONDS` | 30 | debug | Seconds the sampling profiler runs. |
| `EDEN_NX2_SAMPLE_START` | 60 | debug | Seconds after launch the sampling profiler starts. |
| `EDEN_NX2_SHADER_DUMP` | unset | debug | Dump native shader programs to this directory. |
| `EDEN_NX2_SHADER_DUMP_MAPPED` | off (set = on) | debug | Also dump the mapped memory of programs that fail to lower. |
| `EDEN_NX2_SHADER_REUSE` | on (0 = off) | toggle | Let pipelines reuse fitting shaders of earlier ones. |
| `EDEN_NX2_SKIP_SAME` | on (0 = off) | toggle | Drop 3D state writes that keep the register's value. |
| `EDEN_NX2_SPARSE_ALIASED` | device | toggle | Sparse tiles share one zeroed block: 1 wherever supported, 0 never. |
| `EDEN_NX2_SPARSE_LAZY` | on (0 = off) | toggle | Back sparse regions on demand. |
| `EDEN_NX2_SPARSE_MAP_GPU_ONLY` | off (set = on) | toggle | Map memory into GPU-only regions anyway. |
| `EDEN_NX2_SPARSE_REMAP` | on (0 = off) | toggle | Report the sparse remap capability that Bananza's terrain streaming needs. |
| `EDEN_NX2_SPARSE_UNBACKED` | driver | toggle | Force unbacked sparse images on (1) or off (0). |
| `EDEN_NX2_SPLIT` | 2 | toggle | GPU thread split mode; values other than 1 and 2 turn it off. |
| `EDEN_NX2_SPLIT_CHECK` | off (set = on) | debug | Check that split front and back own their state. |
| `EDEN_NX2_SPLIT_SKIP` | on (0 = off) | toggle | The split front drops state writes that keep the register's value. |
| `EDEN_NX2_SPLIT_VERIFY` | off (set = on) | debug | Compare front and back registers, log and resynchronise differences. |
| `EDEN_NX2_STALL_DIAGNOSTICS` | off (1 = on) | debug | Host stall diagnostics (`docs/host-stall-diagnostics.md`). |
| `EDEN_NX2_SVC_TRACE` | off | debug | Log SVCs with arguments and results; `<first>:<last>` limits it to those presents. |
| `EDEN_NX2_SWAP_INTERVAL` | 0 | tune | Force the swap interval. |
| `EDEN_NX2_SWAP_STABLE` | 0 | tune | Presents an interval above 1 must hold before it is honoured. |
| `EDEN_NX2_TC_CRITICAL_MIB` | device | tune | Texture cache critical memory threshold in MiB. |
| `EDEN_NX2_TC_EXPECTED_MIB` | device | tune | Texture cache expected memory threshold in MiB. |
| `EDEN_NX2_TC_LOG` | off (set = on) | debug | Log texture cache memory against thresholds every 600 frames. |
| `EDEN_NX2_TC_MIN_AGE` | 0 | tune | Never evict images used within this many frames (thrash tests). |
| `EDEN_NX2_TC_OLD_AGE` | 1800 | tune | Frames after which an unused image counts as old. |
| `EDEN_NX2_TEMPORAL_CLIP` | 1.5 | tune | Temporal upscale history clip width. |
| `EDEN_NX2_TEMPORAL_CLIP_MOTION` | 1.0 | tune | Temporal upscale clip scale with motion. |
| `EDEN_NX2_TEMPORAL_KERNEL` | 3.0 | tune | Temporal upscale kernel scale. |
| `EDEN_NX2_TEMPORAL_KERNEL_MOTION` | 1.0 | tune | Temporal upscale kernel scale with motion. |
| `EDEN_NX2_TEMPORAL_SHARPEN` | slider | tune | `<stops>` or `off`: override the FSR sharpening slider for the temporal upscale. |
| `EDEN_NX2_TEMPORAL_UPSCALE` | on (0 = off) | toggle | Temporal upscale for the DLSS pass. |
| `EDEN_NX2_TEMPORAL_WEIGHT` | 0.1 | tune | Temporal upscale weight of the current frame. |
| `EDEN_NX2_TENSOR` | unset | toggle | HMMA lowering: `fast` or `software` (needs cooperative matrix), `stub`. |
| `EDEN_NX2_TEXTURE_DOWNLOAD_BATCH` | off (1 = on) | toggle | Batch texture downloads. |
| `EDEN_NX2_TRACE_COMPUTE_KEY` | unset | debug | Trace the bindings of the compute pipeline with this key (`compute_binding_diagnostic.h`). |
| `EDEN_NX2_TRACE_DLSS_CHAIN` | off (set = on) | debug | Trace the DLSS dispatch chain (`dlss_dispatch_trace.h`, ADR 0018). |
| `EDEN_NX2_TRANSCODE_THREADS` | 4 | tune | Texture transcode worker threads. |
| `EDEN_NX2_UBOREUSE` | on (0 = off) | toggle | Reuse small uniform buffers in the stream buffer. |
| `EDEN_NX2_UNDEF_ZERO` | on (0 = off) | toggle | Registers read before any write are zero instead of OpUndef. |
| `EDEN_NX2_UNMAPPED_READ_TRACE` | off (1 = on) | debug | Attribute unmapped device reads (ADR 0034). |
| `EDEN_NX2_UNSAFE_PREEMPTIVE_READS` | off (1 = on) | toggle | Allow preemptive GPU readbacks without the safety checks. |
| `EDEN_NX2_VDEC_DUMP` | unset | debug | Save every 120th decoded video frame in this directory. |
| `EDEN_NX2_VDEC_EOS_KEEP_PENDING` | off (set = on) | toggle | Keep pending video decoder frames at end of stream. |
| `EDEN_NX2_VDEC_TRACE` | off (set = on) | debug | Log video decoder TIPC commands. |
| `EDEN_NX2_VRAM_LIMIT_MIB` | device | tune | Treat every device-local heap as this many MiB (small card tests). |
| `EDEN_NX2_VRR` | off (set = on) | toggle | Report VRR display modes for test profiles made before the setting existed. |
| `EDEN_NX2_VSYNC_HZ` | 60 | tune | Emulated vblank rate. |
| `EDEN_NX2_WFI` | on (0 = off) | toggle | 0 drops wait-for-idle (A/B test). |
| `EDEN_PUNCH_HOLE` | on (0 = off) | toggle | Free host memory of unmapped granules with a hole punch instead of a memset. |
| `EDEN_RECOMMENDED_SETTINGS` | unset | harness | Force the recommended settings preset quality. |
| `EDEN_TENSOR_TEST_OUTPUT` | unset | test | Write the SPIR-V of the cooperative matrix tests to this directory. |
| `EDEN_TEST_UNMAPPED_LOG_DIR` | unset | test | Log directory for the unmapped-trace integration test. |
| `EDEN_TIMED_FPS` | setting | tune | Override the `timed_fps` setting (old test profiles). |
| `EDEN_VI2_MAX_RESOLUTION_MODE` | 4 docked, 2 handheld | tune | Force vi2's maximum resolution mode. |
| `EDEN_WONDER_DYNAMIC_FPS` | off (1 = on) | toggle | Dynamic fps patch for Super Mario Bros. Wonder (`docs/wonder-dynamic-fps.md`). |
| `EDEN_WONDER_SPEED_AUDIT` | off (1 = on) | debug | Log Wonder's game speed per present (`docs/wonder-dynamic-fps.md`). |
| `EDEN_WONDER_SPEED_CSV` | off (set = on) | debug | Also write the Wonder speed audit as CSV. |
| `ORCHID_ADDON_MATRIX` | unset | test | Write the add-on matrix of `nup_writer` tests to this file. |
| `ORCHID_ADDON_TEST_IO` | unset | test | I/O directory for the add-on storage round-trip test. |
| `ORCHID_BARRIER_REPLAY_CACHE` | unset | test | Pipeline cache file that the hidden `[.barrier_replay]` test replays through the barrier analysis (ADR 0036). |
| `ORCHID_BARRIER_REPLAY_OUT` | unset | test | Output directory for that replay's `report.tsv`. |
| `ORCHID_EXPECT_UPDATE` | off (1 = on) | test | Rewrite expect-test references (`docs/ExpectTests.md`). |
| `ORCHID_EXPERIMENTAL_STATIC_VERTEX_REPACK` | off | toggle | Select the experimental static vertex repack. |
| `ORCHID_HANG_WATCHDOG_GDB` | off (set = on) | test | Dump all threads with gdb when a system test hangs. |
| `ORCHID_LAUNCH_ROWS` | unset | test | Write the launch rows of `nup_writer` tests to this file. |
| `ORCHID_MISSING_INDEX_CASES` | unset | test | Manifest of missing-index cases for `nup_writer` tests. |
| `ORCHID_NVHOST_MODEL_SEED` | unset | test | Run the nvhost model test with this one seed. |
| `ORCHID_SWITCH_ROUND_TRIPS` | unset | test | Manifest of archives for the `nup_writer` round-trip test. |
| `ORCHID_SWITCH_TABLE` | unset | test | Write the switch table of `nup_writer` tests to this file. |
| `ORCHID_TEST_VERTEX_REPACK` | on (0 = off) | toggle | Vertex repack. |
| `ORCHID_TEXTURE_MODEL_SEED` | unset | test | Run the texture cache model test with this one seed. |
| `ORCHID_TEXTURE_MODEL_TWO_SPACE_SEED` | unset | test | Run the two-space texture cache model test with this one seed. |
| `ORCHID_YOSHI_MAIN_NSO` | unset | test | Path to Yoshi's main NSO for the patch dump test. |
