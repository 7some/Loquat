# 0008. Host and container fixes from the 2026-11-21 fork scan

Status: accepted, 2026-11-21.

Facts behind the ports in this batch that the code does not show.

## KIP parsing (`src/core/file_sys/kernel_executable.cpp`)

- Sections 3 to 5 of a KIP (.bss and two unused ones) hold no file data and nothing reads their vectors: the loader takes the .bss size from the header (`GetBSSSize`). Their sizes come from the file, so they stay empty (an 847-byte KIP could allocate 4 GiB). Sections 0 to 2 are still treated as compressed when stored and decompressed sizes differ, although the KIP1 format marks compression per section in bits 0 to 2 of the header flags (not changed).
- `ReadBytes` stops at the end of the file, so a truncated KIP used to load with a stored section shorter than its header says. It now fails with `ErrorBadKIPHeader`.
- BLZ: the footer sizes come from the file. `compressed_size + additional_size` is added in 64 bits because two u32 can wrap (a wrapped sum shrank the section to 12 bytes or to 0, which loaded as a success). BLZ turns at most 17 input bytes (a control byte and eight 2-byte copies of up to 18 bytes) into 144 output bytes, so a valid stream never asks for more than nine times its compressed size plus 144.

## NUP writer

`memcpy` takes no null pointers, not even for zero bytes. An empty `std::span` can hold one, so `PutBytes` skips the copy. Only UBSan shows it.

## NUP directory parents (`NupContainer::ValidateDirTree`)

`BuildDirTree` expands every reference to a directory, so a chain of directories listed by two
parents grows exponentially; the reader rejects such a directory. Only directories reachable from a
package's root, ExeFS or RomFS directory count. Real dumps carry unreachable directory records that
list children of the real tree: the Breath of the Wild NUP (01007EF00011E000, five packages) has
three of them, and its reachable tree has no directory with two parents. `BuildDirTree` never
visits an unreachable record, so it cannot cause the blow-up. The cycle and depth checks still
cover every record.

## Play time (`src/frontend_common/play_time_manager.cpp`)

`pdm:qry`'s `IQueryService` keeps its own `PlayTimeManager`, which reads `playtime.bin` when the services start and never changes it. The frontend's manager records the session and saves it when the game stops. Closing the services ran the destructor of `pdm:qry`'s manager, which used to save unconditionally and wrote the boot-time values over the session just saved. Only a manager that changed the database (`modified`) saves on destruction.

## Config save (`src/frontend_common/config.cpp`)

The INI is written to `<config>.tmp` beside the real file (resolved through symlinks, so a dotfile-managed config stays a link), flushed and fsynced, given the old file's permissions, renamed over the target and the folder is synced. ext4 with `noauto_da_alloc` and XFS may commit the rename before the data, which left an empty file after a power loss. A failed write or sync removes the temporary file and keeps the old config. The test wraps `fflush` and `fsync` at link time (`-Wl,--wrap`, Linux only).

## Orphaned profile scan (`ProfileManager::FindOrphanedProfiles`)

Only 32-hex user ID folders under `nand/user/save/0000000000000000` are profile candidates. A title folder copied in by hand (for example `0400486024DEC000`) is neither reported nor removed. A folder whose scan fails is kept, not treated as empty.

## Motion (`MotionInput`)

The default PID has no integral term. It summed the gravity error once per sample with no time scaling and no cap, so after a fast swing it kept rotating the orientation for seconds and snapped back when the error fell under the reset threshold. The proportional term alone keeps the orientation locked to gravity.

## Windows host memory (`src/common/host_memory.cpp`)

A partial unmap on Windows takes the whole view down and maps the kept pieces back with `MapViewOfFile3`, which maps them read-write. `Protect` had made some of their pages read-only or inaccessible (rasterizer write traps, read traps), and the trackers still counted them as protected. `UnmapOnePlaceholder` reads the protection runs of the kept pieces with `VirtualQuery` before the unmap and gives every run that was not read-write its protection back right after the piece is mapped. The pieces are mapped read-write because a view's mapping protection is the most `VirtualProtect` can give its pages later. Known limit: between a piece's mapping and its restore (a few system calls) its pages do not fault. A failed query or restore stops the emulator (`UNREACHABLE_MSG`) rather than run on without a trap the trackers count on. `Protect` and `Unmap` both hold `placeholder_mutex`, so a protection changed in between cannot be undone. Linux replaces only the freed range and keeps the rest, so it needs none of this. The test runs on Linux too (reads `/proc/self/maps`); on Windows it was run with MinGW and Wine.

## Kernel shutdown (`src/core/core.cpp`)

The general channel's event and service context are created the first time a game pushes to the channel. They are released just before `kernel.Shutdown()`, not in `~Impl` at `exit()`, where `Event::~Event` closed through freed kernel state. Queued channel data stays; the next kernel's event is created on first use and signalled when data is waiting. A failed load or failed system setup releases the application process before `ShutdownMainProcess`, as a normal stop does.

## Vulkan present and samplers

- A refused submit in `PresentManager::DiscardFrame` leaves the frame's `present_done` fence unsignaled and the next use of the frame waits on it for good. The frame gets a fresh signaled fence. `VK_ERROR_DEVICE_LOST` at present or while waiting for a frame's fence calls `Device::ReportLoss`.
- `Sampler::Emplace` catches a refused `vkCreateSampler` (too many objects, out of host or device memory) and borrows the handle of a variant of the same sampler with identical filters, anisotropy, compare, reduction and border behaviour, or the runtime's first sampler if that is compatible. A custom-border variant only borrows from a variant with the same swizzle. Nothing compatible: rethrow. The borrowed handle lives as long as the runtime, because samplers are never erased from the texture cache's slot vector.

## Home Menu application ownership

Home Menu records combine registered application programs with launchable host files. Host paths
stay outside the installed-content API, and firmware IDs from either platform stay out of game
records. Native firmware applet startup uses the applet boot context for frontend prompts and
recents.

The RomFS factory registered for a process also owns its embedded add-on and sibling content.
Loading a guest child applet cannot replace the application's content. The applet exit path
drops the filesystem registration and releases ARP only for the PID that registered it.
The process keeps the selected loader's display version separately from raw NACP. Installed
control metadata takes priority over that snapshot when AM supplies the display version.
Packed NX launches from the Home Menu use the extras published by game-list discovery.
Direct loads still publish packed extras when the frontend has not scanned the source.

A guest-created application holds the window slot while waiting for Start. The event observer
starts watching it only after the first successful Start. A failed first Start retires its
registrations and removes the slot. Repeat Start leaves a running application in place. The exit
path waits for the event observer to release its process holder, switches away from the
exiting AM-created application, and releases display layers, FS, ARP, HID and the process before
sending ApplicationExited
to qlaunch. The old accessor still reports its completion event and result. The frontend-created
application stays owned through AM shutdown, after the cheat timing consumer has stopped. The
kernel retains its frontend application reference for fastmem cleanup. The CPU lifecycle fixture
attaches an observer to its existing applets without waiting for the frontend bootstrap. The ARP PID interface
and application accessor check the registering PID even if a successor has the same title ID.
Raw ARP control still supports the zero-filled reply for loaders without NACP. Owner-specific
account policy distinguishes that placeholder from an actual NACP so installed control can apply.

The creator uses the registered provider slot and title ID for installed content and retains the
loader-backed VFS source for host content. The creator reserves the application slot before loading
and returns busy while another creator or application owns it. RequestExit and Terminate remove a
pending application under the same lock as Start. Pre-start rollback switches the active kernel
application away before releasing the never-started process and its HID registration. An accessor
retains the applet completion event and result after that process is released. The launch timestamp
cache reloads when the profile cache path changes.

A native Home Menu owns the frontend session while its guest application owns a separate process.
The frontend's index-only transition uses its last application path, which can belong to a prior
direct launch. It can also fall back to the qlaunch path. The native Home Menu creator marks its
applications so their in-game restart and same-title program transition requests return an error
before touching the frontend or transferring the user channel. Frontend Restart is disabled during
native qlaunch. The Home Menu can create the title again after exit. Ordinary frontend launches and
legacy Home Menu sessions retain the existing transition behavior.

The Switch 1 Home Menu cannot host a Switch 2 application in its own session: the session's
platform settings are Switch 1. When it creates a `0400` title or a loader-backed host file, the
creator hands the path to the frontend, which ends the qlaunch session and boots the title in a
new one marked as started from the Home Menu. Only a creator whose caller is the Switch 1 qlaunch
(`0100000000001000`) hands off, and the frontend registers the handler only when it booted that
qlaunch; every other session keeps the old rejection. Every producer that can act on the running
session binds to the session it came from through `SessionCounter::Bind` and acts only while that
session is current and no shutdown has begun: the guest requests (exit, program switch, Home Menu
launch, Home return, application change; queued to the Qt thread by `QueueForSession`) and every
confirmation whose answer boots, stops or replaces (the Home prompt's Close software, Restart, Stop,
the drop-to-boot stop question and the "Switch 2 Home Menu missing" question). Those confirmations
go through `SessionCounter::RunIfConfirmed`, which takes the binding before the modal loop, because
a queued program switch can replace the session inside that loop. A continuation scheduled between
sessions, the return to qlaunch that waits for the game list scan (`ConnectOnceForSession` on the
next `PopulatingCompleted`), binds to that idle period: `BootGame` claims a new session number
(`SessionCounter::Claim`) once it owns the window, before loading, so any boot, even one that fails
or a direct boot whose session later ends and rescans, cancels the waiting return instead of
letting a later scan open qlaunch. Opening a file or folder from the menu or the game list is a new
boot request of the user, not a continuation of a session, so it replaces whatever runs. Ending a
session also dismisses an open Home prompt, so it cannot block the next session's prompt. A frontend transition (Restart, program
switch, Home Menu launch, exit) owns the outgoing teardown: once its shutdown starts, an exit the
outgoing guest queued before or during that shutdown is dropped, so it can neither stop the
replacement nor boot qlaunch over it. The session counter keeps the return destination across that
transition and clears it when a session ends without one. The core holds the session's callbacks
under one mutex. `System::StartFrontendSession` publishes them together before the emulation
thread starts, so a guest that exits at once still reaches the new session's handlers.
`ShutdownMainProcess` and the frontend's session end retract them, so input between sessions
(the AM button poller is live from core load and Joy-Con and SDL deliver Home on their own threads)
finds no handler and goes to the guest as before. Readers copy the callback under the lock and call
the copy outside it: a reader that is mid-call when the next session publishes keeps its closure
alive, and the exit callback's `ForceStop` cannot deadlock against a publication. Without a
registered frontend handler (headless, tests), creation fails as before. In that marked session a
Home short press without a guest Home Menu asks whether to close the software; closing or a guest
exit boots qlaunch again. The exit of the marked application triggers the return even when an
overlay applet keeps running, because the overlay never ends on its own. Frontend Restart and a
guest program switch keep the mark for the new session; if that boot fails, qlaunch starts
instead. Direct boots register no return handler and keep the old Home button and exit behavior.
Switch 2 icons exceed the icon area of the Switch 1 control reply (102,400 bytes on 23.0.1
qlaunch); ControlData2/3 re-encode such an icon to 256x256 JPEG (the profile-size request, flag 1,
always 174x174), lowering the quality from 90 in steps to 25 until it fits the actual reply
buffer. An icon that still does not fit, or does not decode while too large, is left out rather
than cut, because a cut JPEG has no end marker and the reported size would exceed the reply.

Switch 2 firmware carries only `0400` system titles: SystemVersion `0400000000000809`, MiiEdit
`0400000000001009`, qlaunch `0400000000001000` (23.0.1 dump: 150 titles, none `0100`). The firmware
version takes the first SystemVersion whose version file has the right advertised size and reads
back in full into one fixed-size buffer, Switch 2 before Switch 1. A RomFS file view advertises the
size from its metadata: a damaged size must not reach an allocation, and the backing can return
less than advertised. When neither is valid, the first archive found still decides (so a broken
version file stays an error) and the built-in version is used only when neither title yields an
extractable RomFS. v0.13.0 read only the Switch 1 record, so a Switch 2-only NAND showed the built-in 23.0.0 and no status-bar version
(reproduced with a plaintext fixture; a v0.13.0 user log from 2026-11-29 shows the built-in
23.0.0 after a firmware install whose contents the log does not show).

`CheckFirmwarePresence` keeps meaning "Switch 1 applets installed" (legacy MiiEdit): the desktop
applet entries, Android's Home Menu button and applet list, which launch only `0100` IDs, and the
MK8 Deluxe firmware warning depend on it. The desktop Home Menu uses `FindHomeMenu`, which counts
a qlaunch only when its NCA reads with the installed keys: Switch 2 first, then Switch 1. With
neither it tells an empty NAND apart from NCA files that do not index or read. That state covers
missing or mismatched keys (without keys the firmware CNMTs do not index at all) and an interrupted
install (the installer deletes the old registered files before copying), so the warning names both.
Switch 2 firmware NCAs carry the plaintext magic `NHR0` at 0x200 (all 299 files of the 23.0.1
dump: `NHR0`, u32 1, then zeros to 0x20F; the rest is encrypted with an unpublished scheme). No
public parser exists, so keys cannot make them readable. `NCA` reports `ErrorSwitch2NcaFormat`
for that magic with or without the header key, and a NAND holding such a file is its own Home Menu
state: the warning and the firmware install say the format is not supported yet and point to
Switch 1 firmware with its keys instead of asking for Switch 2 keys. The firmware install checks
its source files for that magic before it deletes the registered firmware, so an NHR0 ZIP no longer
replaces a working Switch 1 install with unreadable files. The NCA logs the format at debug level
only (a registered-cache scan opens every one of the 299 files); `FindHomeMenu` logs one warning
with the count.
The NCA check is archive-level: a qlaunch whose PartitionFS fails to parse still counts. The Home Menu
entry stays enabled so it can explain this. The Switch 1 Home Menu cannot start Switch 2 games
(`application_creator.cpp`), so Orchid asks first. The question is a nested event loop in which a
watched game folder can recreate the content providers, so the launch runs again after the answer
and looks the NAND up then; a list repopulation defers it with the answer kept.
