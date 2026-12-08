# 0038. Switch 2 Edition upgrade packs, Vulkan device pick and BSD airplane loopback

Status: accepted, 2026-12-06. Fork-scan item 24, batch A7.

## Context

Three remaining correctness gaps from fork-scan item 24 batch A7 were not yet on `main`:

1. **NUP Switch 2 Edition upgrade packs (`347666841a`).** A Switch 2 Edition program such as
   Super Mario Bros. Wonder reads its upgrade pack as part of its own RomFS rather than opening
   add-on storage (`CountAddOnContent` / `ListAddOnContent` / `OpenDataStorageByDataId`). When
   base, update and add-on are kept as separate packages in a NUP container, the upgrade pack
   under the Switch 1 application ID was mounted only as add-on content, not layered into the
   program RomFS.
2. **Vulkan default device pick (`574ab9475a`).** Default `vulkan_device = 0` could land on an
   integrated GPU on iGPU+dGPU machines when the Vulkan loader listed the iGPU first, and a saved
   numeric index drifted when device enumeration order changed.
3. **BSD TCP loopback in airplane mode (`948b6d4e4f` + `ecfa1674fe`).** Airplane mode rejected
   every connection-based socket in `BSD_USA::SocketImpl` with `Errno::NOTCONN`. A console in
   flight mode keeps its loopback interface, and Star Fox builds its event loop's wake-up pair
   from loopback TCP sockets.

The remaining rows of batch A7 (`f4125502cd`, `415c6ddcce` and its prerequisite `56881674fe`,
and `c7faafe551`) were already covered on `main` (`bc5bf0fd9d`, `d13c42d074` / ADR 0014,
`b76addff00`, `646b5e7d1f`, `01f68150b3` / ADR 0030) and are recorded in `.github/fork-scan-skip`.

## Decision

- **NUP upgrade pack layering (`nup_container.{h,cpp}`, `loader/nup.cpp`).**
  `NupContainer::FindUpgradePack(u64 program_id)` maps a Switch 2 program's base ID to its
  Switch 1 counterpart via `GetSwitch1ApplicationID`, scans `PackageKind::Addon` packages under
  that Switch 1 base ID, picks the highest `version` whose RomFS directory tree contains
  `AoCUpgradeVersion.txt` or a filename containing `.Nin_Ounce`, and ignores plain add-ons and
  add-ons under the program's own Switch 2 ID. `HasUpgradePackMarker` walks the parsed
  `dirs`/`children`/`files` arrays directly (depth already bounded by `ValidateDirTree`) so
  checking large non-upgrade DLC packages allocates no VFS objects. `AppLoader_NUP::ReadRomFS`
  layers the selected upgrade pack on top of the merged RomFS whenever `!base_romfs_only`.
  `MergedLegacyRomFS()` is untouched so program-0 Switch 1 lookups still see the legacy tree.
  Ported from Schnurzel700/Lichii `347666841a` (Janek).

- **Vulkan graphics card selection (`settings.h`, `shared_translation.cpp`, `vulkan_device.{h,cpp}`,
  `renderer_vulkan.cpp`, `qt_common/util/vk.{h,cpp}`, `configure_graphics.cpp`).**
  `Settings::values.vulkan_device_name` (hidden in `ConfigureGraphics` via an empty translation
  label) is stored alongside `vulkan_device`. `Vulkan::SummarizePhysicalDevices` collects each
  device's `deviceName`, `deviceType` and largest `VK_MEMORY_HEAP_DEVICE_LOCAL_BIT` heap.
  `Vulkan::PickPhysicalDevice` honours a saved name at its saved index first (distinguishing two
  identical cards), then anywhere in the list if device order changed; without a saved name, a
  non-zero saved index stays if it still refers to a real GPU (`discrete`, `integrated` or
  `virtual`), preserving `1a8cc01e2d`'s protection against unnamed legacy indices landing on a
  software renderer (`CPU`/`OTHER`). Otherwise (default index 0, out-of-range index, missing saved
  card or unnamed software-renderer index) it picks by type rank (`discrete > integrated >
  virtual > other`) and then largest device-local memory. Both `CreateDevice` and
  `ConfigureGraphics` (via `VkDeviceInfo::PickedIndex`) share `PickPhysicalDevice`.
  Ported from Amnesia1000/Fritchii `574ab9475a` (Frizti).

- **BSD TCP loopback in airplane mode (`sockets.h`, `bsd.cpp`).**
  `BSD_USA::SocketImpl` allows connection-based sockets when `airplane_mode` is enabled and opens
  them as host sockets (bypassing `ProxySocket` even in a room, since room TCP is stubbed).
  While `LoopbackOnly(is_connection_based)` holds:
  - `BindImpl` allows IPv4 loopback (`127.0.0.0/8`), rewrites wildcard `0.0.0.0` to `127.0.0.1`,
    and rejects non-loopback addresses with `Errno::ADDRNOTAVAIL` (99).
  - `ConnectImpl` rejects non-loopback targets (including `0.0.0.0` and unspecified address
    family) with `Errno::NETUNREACH` (101).
  - `ListenImpl` binds an unbound socket (`GetSockName` failing or returning port 0) to
    `127.0.0.1:0` before calling `Listen`, preventing the host from binding the listener to the
    wildcard address.
  Reductions vs. the fork commits: `main` only implements IPv4 (`Network::Domain::INET`, no
  `INET6`) and has neither `LocalRedirect` nor `Nextendo::RouteGamesync`, so IPv6 loopback and
  post-redirect target checks have no counterpart in `main`.
  Ported from zortos293/Eglantine `948b6d4e4f` (Zortos) and OSTADJ2F/Lichii `ecfa1674fe`
  (zortos293).

## Verification

- `[nup-upgrade-pack]` (`src/tests/core/nup_writer.cpp`): layers `AoCUpgradeVersion.txt` and
  `.Nin_Ounce` Switch 1 upgrade packs over base+update, selects newest version over older packs
  and plain add-ons, and excludes own-ID, unmarked, Switch-1-program and unrelated add-ons.
- `[vulkan_device_pick]` (`src/tests/video_core/vulkan_device_pick.cpp`): verifies type/VRAM
  ranking (iGPU+dGPU picks dGPU), saved-name tracking across reorders, missing-card fallback,
  unnamed legacy index retention on real GPUs, software-renderer guard, and
  `SummarizePhysicalDevices` via stubbed `vk::InstanceDispatch`.
- `[bsd_airplane_loopback]` (`src/tests/core/bsd_airplane_loopback_ipc.cpp`): drives `BSD_USA`
  through CMIF `InvokeRequest` to verify TCP loopback bind/listen/connect/accept, wildcard-to-
  loopback rewrite, unbound listener loopback bind, non-loopback `ADDRNOTAVAIL` / `NETUNREACH`
  rejection, UDP pass-through and non-airplane pass-through.
- Gameplay verification on the RX 9070 XT test host (private display, 1x): Super Mario Bros.
  Wonder Switch 2 Edition and Star Fox Switch 2 (BASE vs CAND).

## Follow-ups reviewed and declined

Three low-priority items noted in the batch A7 review were evaluated and intentionally not
implemented:

1. **DLC toggle gating `NupContainer::FindUpgradePack`:** declined. A Switch 2 Edition upgrade pack
   is part of the Switch 2 program's own RomFS (matching Lichii `347666841a`), not optional add-on
   storage. Orchid exposes a single coarse `"DLC"` toggle per title (`IsAddonDisabled(..., "DLC")`);
   coupling `FindUpgradePack` to it would break a Switch 2 Edition whenever regular DLC is disabled,
   while switching off the Switch 2 Edition via the edition/update toggle already boots the Switch 1
   program (`GetSwitch1ApplicationID(own_base) == own_base`, so `FindUpgradePack` returns
   `std::nullopt`). Adding a separate UI/settings toggle is not warranted.
2. **Disambiguating two identically named GPUs after a Vulkan device reorder:** declined.
   `PickPhysicalDevice` already checks `saved_index` with matching `saved_name` first
   (`vulkan_device.cpp`), which distinguishes identical cards whenever device order has not changed
   (covered by `[vulkan_device_pick]`). Disambiguating identical cards across a reorder would
   require persisting a Vulkan `deviceUUID` or PCI bus address across `settings.h`,
   `shared_translation.cpp`, `qt_common/util/vk.{h,cpp}`, `configure_graphics.cpp`, and
   `vulkan_device.{h,cpp}` — disproportionate for a rare multi-identical-GPU reorder case, and
   `deviceUUID` is not guaranteed stable across Mesa driver upgrades.
3. **Distinct log reason when a software renderer is at index 0:** declined. With an empty
   `saved_name`, `saved_index == 0` is the unset default rather than an explicit user choice, so
   automatic selection (`"automatic (discrete card with the most video memory first)"`) is the
   actual reason (also pinned by `[vulkan_device_pick]`). `CreateDevice` in `renderer_vulkan.cpp`
   logs `saved index 0` and the complete device list on the same line, so a software renderer at
   index 0 is already visible without adding a special-case branch (which would also have to guard
   against software-only systems where `best == 0`).

## Amendment 2026-12-08: upgrade pack in the Add-ons tab and under the DLC toggle (Orca item 288)

The upgrade pack is also an add-on package, so `AppLoader_NUP::ReadEmbeddedPatches` listed it as
a switchable `DLC (embedded)` row (TotK `0400F2C0115B6001` with `0100F2C0115B7001`, which has no
classic DLC). Switching that row off removed the pack from the boot content and made
`aoc:u` `CountAddOnContent` / `ListAddOnContent` report nothing, while `ReadRomFS` still layered
it. The toggle disabled half of the pack. The BotW Switch 2 Edition also reads its upgrade pack
`01007EF00011F003` as add-on content, and item 266 found that pack mandatory, so it cannot be
switched off on its own either.

Decision: the pack that `FindUpgradePack` selects belongs to the Switch 2 Edition, like its
RomFS layering above.

- `ReadEmbeddedPatches` reports it as an informational `PatchType::Edition` row
  `Switch 2 Upgrade Pack` (Qt shows `Switch 2 Upgrade Pack (embedded)` with its version and no
  checkbox) and leaves it out of the `DLC` rows. Add-ons without the marker (BotW `F001`/`F002`)
  stay `DLC (embedded)`.
- `RegisterProcessRomFS` always registers the pack as boot content and flags it
  (`BootContent::upgrade_pack`). The `DLC` toggle removes only unflagged add-ons.
- With `DLC` switched off, `aoc:u` lists only the flagged upgrade packs of the calling process
  (`FileSystemController::ListProcessUpgradePacks`) instead of nothing. Installed and other
  loaders' DLC stay hidden as before, since nothing else sets the flag.

Verification: three `[nup-upgrade-pack]` cases in `src/tests/core/nup_writer.cpp` (pack only,
plain DLC only, both) check rows, the program RomFS and `aoc:u` count and list with `DLC` on and
off. Against the previous code, the pack-only and the combined case fail and the plain DLC case
passes.
