# 0044: Guest-controlled bounds and host guard fixes from the fork scan

Date: 2026-12-06
Status: Accepted

## Context

Item-24 batch A13 covers twenty-eight fork-scan commits addressing guest-controlled bounds,
descriptor lookups, Host1x / NVDEC / Vic surface and submission validation, nvnflinger parcel
deserialization, texture cache linear unswizzle and cooldown initialization, AM applet and fatal
struct copies, NIFM temporary profile validation, and two host-startup stability guards:

1. **MultiDrawIndexedIndirectCount fallback bounds (`ede972aab5`)**: `MacroMDI` read
   guest-supplied `max_draw_count`, `indirect_stride`, and `indirect_address` into unbounded
   host loops and arithmetic that could overflow or spin across an unmapped range.
2. **Vulkan Force maximum clocks fallback (`a813290651`)**: `RendererVulkan::RendererVulkan`
   constructed `TurboMode` unconditionally when `turbo_mode` was enabled, so a Vulkan driver
   refusing or failing the compute queue/pipeline initialization aborted boot instead of
   disabling the optional feature.
3. **Windows JIT code-space commit retry (`79db448c45`)**: Dynarmic's `BlockOfCode` on Windows
   aborted immediately on the first transient `VirtualAlloc(MEM_COMMIT)` failure instead of
   retrying with backoff before failing.
4. **Empty texture descriptor fallback (`634f414ede`)**: `ShaderEnvironment::GetTextureType`
   normalized TIC descriptors using raw `header_version` / `texture_type`, leaving an all-zero
   empty TIC descriptor with an unexpected type instead of compiling it as a 2D texture and
   invalidating stale pipeline caches via `CACHE_VERSION`.
5. **Descriptor table register-field limit clamp (`6e1e55ee32`)**: `DescriptorTable::Refresh`
   accepted guest limits larger than the 22-bit Maxwell register field (`MaxLimit = (1U << 22) - 1`).
6. **Image and sampler descriptor lookup bounds (`7c51473abf`, twin `48cf4fd6fb`)**:
   `DescriptorTable::ContainsIndex` and `TextureCache::GetSampler` could index past allocated
   table entries or dereference an unallocated sampler slot ID.
7. **NVDEC submit Host1x fd validation (`c778d4b7fa`)**: `nvhost_nvdec_common::Submit` indexed
   into Host1x devices by `fd` without checking `host1x.ValidFd(fd)` (the `Host1x::ValidFd`
   helper itself landed in A11 `ec22ce9601`).
8. **NVDEC submit input size validation (`6feaf82500`)**: `nvhost_nvdec_common::Submit` computed
   command-buffer allocations from guest counts before validating that the IPC input buffer
   actually held those entries.
9. **NVDEC submit syncpoint ID validation (`e22a5120e5`, twins `6e79d12fde`, `0ab407ae65`)**:
   `nvhost_nvdec_common::Submit` passed guest `syncpt_incrs[i].id` to the syncpoint manager
   without rejecting IDs `>= MaxSyncpoints`.
10. **NVDEC submit fence-threshold output bounds (`075fc9ac07`)**: `nvhost_nvdec_common::Submit`
    wrote returned syncpoint thresholds back into `input` without checking that the guest left
    room for `num_fences` entries.
11. **H264 picture index validation (`e72f3e626a`)**: `Host1x::Codecs::H264::ComposeFrame`
    indexed frame surfaces with an unchecked guest `pic_idx` before selecting a surface.
12. **VP9 bitstream address and size bounds (`0dcaa6dbda`, twins `168debaf57`, `427b21fc6e`)**:
    `Host1x::Codecs::VP9::ComposeFrame` allocated host bitstream buffers from guest-controlled
    sizes and GPU addresses without checking `IsRangeWithinGPUAddressSpace` or bounding sizes.
13. **Vic chroma plane dimensions (`d62c892dad`)**: `Vic::WriteYuvFrame` and chroma conversion
    loops used luma dimensions or stepped past odd/smaller chroma rows; the even-row SSE parity
    guard from `cea28cc42d` ensures odd rows never overrun.
14. **Vic frame row reads and odd-width writes (`72c6484073`)**: `Vic::WriteYuvFrame` and
    `WriteRgbaFrame` read past decoded AVFrame row counts and issued unaligned 16-byte SIMD
    stores past odd-width rows; all 39 `_mm_loadu_si128`/`_mm_storeu_si128` sites and tail loops
    must stay strictly within each plane's bounds.
15. **Vic block-linear output bounds and per-plane backup (`81b3fa9332`, prereq `d85be79e36`)**:
    `SwizzleSurface` and `Vic::WriteSurface` shared a single scratch backup buffer across planes
    and could write past block-linear surface extents. Extracting geometry calculations into
    `vic_geometry.{h,cpp}` makes surface extents, plane geometry, and luma-before-chroma
    writeback testable directly.
16. **Vic zero-cleared scratch and dimension cap (`bb5e695b96`)**: `Vic` reused uninitialized
    scratch buffers across frames and accepted arbitrary guest dimensions; capping dimensions at
    `MaxSurfaceDimension = 4096` and zero-clearing resized scratch (`ResizeCleared`) prevents
    unbounded allocations and host-memory leaks.
17. **Vic blend rectangle fitting (`cea28cc42d`)**: `FitBlend` normalizes and clips Vic slot
    blend rectangles to the slot surface once before sampling or writing, keeping all source and
    destination coordinates in range across arbitrary guest configurations.
18. **nvnflinger `InputParcel` read bounds (`633bc904e3`, `692ca551ea`)**: `InputParcel::Read`,
    `ReadUnaligned`, `DeserializeHeader`, and `ReadInterfaceToken` read past the end of the
    backing span or underflowed aligned offsets on truncated/malformed parcels.
19. **Texture cache linear unswizzle copy bound (`8b84a70d86`, twins `cbc0654136`, `468b04ff46`,
    port of `c5acae66ca`)**: Linear texture downloads copied `src` bytes without clamping to the
    destination buffer span.
20. **Texture cache async unswizzle cooldown initialization (`91d9de62de`, twins `7c548fb127`,
    `b79501e74d`, `107ca6b0a9`, `c1f123d6ff`)**: `TextureCache::current_unswizzle_frame` had no
    default member initializer, leaving the cooldown counter indeterminate after construction.
21. **SoftwareKeyboard guest storage read bounds (`ea31b077f1`)**: `SoftwareKeyboard` copied
    guest config, inline init, `Calc`, text-check, and V2-flag storages into fixed structs after
    only soft `ASSERT`s and allocated `initial_string` directly from guest length/offset fields.
22. **SoftwareKeyboard inline reply text budget (`58fde5720b`)**: All eleven inline-keyboard
    reply builders copied `current_text` into a fixed `REPLY_UTF16_SIZE` or `REPLY_UTF8_SIZE`
    slot before the trailing argument struct without clamping to the slot budget.
23. **Fatal CPU context copy bound (`71130c03d8`)**: `ThrowFatalWithCpuContext` soft-asserted
    `fatal_info.size() == sizeof(FatalInfo)` and unconditionally copied `sizeof(FatalInfo)` bytes.
24. **MiiEdit struct copy bounds (`19a2cd430c`)**: `MiiEdit::Initialize` soft-asserted storage
    sizes before copying `MiiEditAppletInputCommon` and the trailing V3/V4 versioned struct.
25. **Auth applet struct copy bound (`e4ee7f37a5`)**: `Auth::Initialize` soft-asserted storage
    size before copying its 12-byte `Arg` struct.
26. **Cabinet applet struct copy bound (`b7ac0e5b1b`)**: `Cabinet::Initialize` soft-asserted
    storage size before copying `StartParamForAmiiboSettings`.
27. **NIFM temporary network profile buffer check (`b032d924d4`)**:
    `IGeneralService::CreateTemporaryNetworkProfile` only soft-asserted buffer size before
    reading a 16-byte UUID at offset 8 and returning it to the guest.

## Decision

Port all twenty-eight rows (grouped into twenty-seven scoped commits: `633bc904e3` and
`692ca551ea` land together as one coherent `InputParcel` guard commit, and `cea28cc42d`'s
reviewed Vic fixes land cleanly across the Vic commit series) with these repository adaptations:

- **Shader pipeline cache version bump (`634f414ede`)**: Bumped `CACHE_VERSION` in
  `src/video_core/renderer_vulkan/vk_pipeline_cache.cpp` from `0x4e4f000a` to `0x4e4f000b` so
  previously cached shaders compiled against non-normalized empty texture descriptors are
  rebuilt cleanly.
- **`DescriptorTable` and `TextureCache` alignment (`6e1e55ee32`, `7c51473abf`)**: Kept
  `origin/main`'s `ids` vector naming and `std::bit_ceil` sizing for `< 0x80000`, clamping
  `limit` to `MaxLimit = (1U << 22) - 1`, checking `ContainsIndex` against `ids.size()`, and
  checking `slot_samplers.contains(id)` in `GetSampler`.
- **`Host1x::ValidFd` reuse (`c778d4b7fa`)**: Reused `Host1x::ValidFd` already landed in batch
  A11 (`ec22ce9601`) and added the `nvhost_nvdec_common::Submit` check without duplicating
  Host1x code.
- **Vic geometry extraction & reviewed fixes (`d62c892dad`, `72c6484073`, `81b3fa9332`,
  `bb5e695b96`, `cea28cc42d`)**: Extracted `vic_geometry.{h,cpp}` (prerequisite `d85be79e36`),
  kept all 39 unaligned SSE loads/stores, incorporated the even-row SSE chroma parity and
  luma-before-chroma writeback refinements from `cea28cc42d`, and added `FitBlend`.
- **A13 review follow-up (`5bec9e1c0a`)**: Fixed the two genuine defects (`InputParcel::ReadInterfaceToken`
  unspecified evaluation order and clamped `length + 1` off-by-one in `parcel.h`, and
  `SoftwareKeyboard` multi-byte UTF-8 `text_length` clamping in `applet_software_keyboard.cpp`
  via `FitUtf8Reply`). Changing `stride_alignment` from `1` to `0` in
  `VicGeometry::SwizzleBlockLinear` (`src/video_core/host1x/vic_geometry.cpp`) is a
  behavior-neutral cleanup (no-op) documenting byte-granularity of `row_bytes`, **not** a bugfix,
  and the accompanying odd-`row_bytes` test in `src/tests/video_core/vic_geometry.cpp` is
  edge-case coverage rather than a regression test: the suspected OOB read on odd `row_bytes` is
  unreachable because `Tegra::Texture::SwizzleImpl` (`src/video_core/textures/decoders.cpp`)
  indexes the linear `input` span strictly by `pitch = width * BYTES_PER_PIXEL` (`row_bytes`,
  checked by `input.size() < size_t{row_bytes} * height`), never by `stride`; `stride` enters only
  through `gobs_in_x = Common::DivCeilLog2(stride, 6)`, and `DivCeilLog2(AlignUpLog2(row_bytes, 1), 6)`
  equals `DivCeilLog2(row_bytes, 6)` for every `row_bytes < 0xFFFFFFC0u` (Vic caps surface
  dimensions at `MaxSurfaceDimension = 4096`).
- **Switch 2 `DecodeNativeSwkbdConfig` preserved (`ea31b077f1`)**: Preserved `origin/main`'s
  `DecodeNativeSwkbdConfig` handling for Switch 2 `Version1310736`/`Version1441810` while
  bounding all guest storage `memcpy`s (guarded with `len > 0`) and clamping
  `initial_string_offset`/`initial_string_length` to `work_buffer.size()`.
- **No branch-prediction hints (`633bc904e3`, `692ca551ea`)**: Omitted `[[unlikely]]` from
  `parcel.h` to comply with repository code policy, and clamped `AlignUp` to remaining bytes so
  unaligned short parcels cannot underflow.
- **Zero-length `memcpy` guards**: Every bounded struct copy checks `len > 0` before calling
  `std::memcpy` so empty spans (`data() == nullptr`) never trigger undefined behavior.
- **Preservation of A10/A11 invariants**: No changes touch A10 `HeapMapper`/`FlatAllocator`/
  session-lifetime paths or A11 shutdown ordering (`Host1x::StopDevices`, `CDmaPusher`,
  `CloseServices`, `FenceManager::StopFenceThread`).

## Consequences

- Every out-of-range guest count, offset, descriptor index, syncpoint ID, Host1x fd, H264
  picture index, VP9 bitstream range, Vic rectangle/dimension, parcel read, unswizzle copy,
  software keyboard storage/reply, fatal/applet struct, or NIFM profile buffer is safely
  rejected or clamped without out-of-bounds reads, writes, or host crashes.
- All in-range guest inputs preserve identical behavior.
- Existing Vulkan shader pipeline caches are invalidated once by the `CACHE_VERSION` bump
  (`0x4e4f000a` -> `0x4e4f000b`) and automatically regenerated on next boot.
- Deterministic, UB-free unit tests cover every ported guard through its real execution or IPC
  route, and mutation testing covers the new NVDEC, Vic, and bounds-validation logic.
