> [!IMPORTANT]
> ## Please read first
> - **Android and OpenGL are gone.** The Android app and the OpenGL backend are removed in this release; Loquat is now Vulkan-only on Windows, Linux and macOS. If you used the OpenGL backend, switch to Vulkan before updating.
> - **Kirby Air Riders:** races can still hang the GPU. Please don't play it on Loquat yet.
> - Found a problem? Use **Help > Report an Issue on GitHub** inside Loquat. It fills in your build, system, GPU, driver and recent game log for you.

# Loquat 2.1.0

Save and mod safety tools for the library, plus Windows release-build fixes and the existing Loquat 2.0 feature base.

## Save & mod safety

- **Save backups (per game):** back up save data manually from the game list (`Save Data > Backup Save...`), with timestamped ZIP slots stored under `EdenDir/backups/saves/<TITLEID>/`.
- **Restore save backups:** restore a saved slot or browse for a ZIP (`Save Data > Restore Save Backup...`). Before restore, Loquat automatically creates a `pre-restore` backup of the current save.
- **Save export/import:** export save data to a ZIP or import a ZIP (`Save Data > Export Save...` / `Import Save...`). Import also creates a `pre-import` backup before replacing the current save.
- **Auto save backup before launch:** when starting a game, Loquat creates a best-effort `auto-...` save backup before boot (non-blocking if backup fails).
- **Mod backups / revert:** back up a game's mod folder manually (`Mod Data > Backup Mods...`) and restore/revert to a previous mod backup (`Mod Data > Restore Mod Backup / Revert...`). Restore creates a `pre-restore` mod backup first and replaces the current mod folder with the selected snapshot.
- **Auto mod backup before mod apply/install:** the Mod Store creates a best-effort `pre-install` mod backup before applying/installing a mod or patch.

## Build / CI

- **Windows MSVC release build:** fixed MSVC `C4458` shadowing in `src/yuzu/game/game_list.cpp` and updated the release workflow to install/configure vcpkg libarchive and copy vcpkg DLLs for Windows packaging.
- **Linux AppImage packaging:** fixed AppImage icon packaging (512x512 icon).

## Removed

- **Android app and OpenGL backend.** Loquat is Vulkan-only. Qt translation leftovers, Discord presence, the freezer and dead debug switches are gone too.

## New

- **Home Menu:** Switch 2 games start from the Switch 1 Home Menu in their own session.
- **Firmware:** Switch 2 firmware (NHR0) is recognised, with honest Home Menu and install messages. Installing refuses Switch 2 firmware before it deletes anything.
- **Updates:** dotted update folders (Switch 2 Edition) are recognised and reachable from the game list; the upgrade pack sits on top of the update RomFS.
- **Default GPU:** the discrete GPU with the most VRAM, remembered by name. The shader disk cache can grow to 10 GiB on Mesa and NVIDIA.

## Game list

- **Classic view** has the Eglantine card layout again, with the toolbar and search in the same place.
- **Grid view** shows plain artwork tiles with a single-line name.
- **Artwork:** home-menu icons are read from any package of a `.nup`, including update packages. Games with no icon can be given an image with right-click **Set Cover Image...**; covers live in the covers folder and can be removed again.
- **`tools/fetch-covers.py`** scans a library, downloads official artwork from public title databases, falls back to Nintendo's store pages for Switch 2 titles those databases do not index (never substituting the Switch 1 box art for a Switch 2 Edition), and lists anything it could not find.

## What's better in your games

- **Pokémon Pokopia and Kirby (Switch 2 Edition):** reactive flushing stays on.
- **Mario Kart World, Hyrule Warriors, Xenoblade Chronicles (Switch 2 Edition):** run one frame ahead (per-title present wait).
- **Xenoblade Chronicles 2:** the noise is fixed.
- **Hyrule Warriors:** Gloom decal shader.
- **Kirby:** sRGB decode when upscaling.

## Graphics and shaders

- **Ampere shaders:** ATOMS.CAS, TLD.SCR.LZ.MS, SHF, TMML/TXQ spans, uniform-handle TEX, barriers in uniform control flow, CAS loop bounds.
- **Texture and buffer cache:** large BCn arrays without sparse support, alias copies, chunked uploads, cube arrays, descriptor limits, feedback loops.
- **ASTC:** decoding in batches, scratch retry on out-of-memory, image reuse, BC3 fallback for alpha.
- **Vulkan:** query prefix scan, present recovery from a hanging acquire or a surface change, hardened texel buffers and pipeline cache, FSR RCAS, SMAA and Lanczos fixes.
- **Video (Vic, Nvdec, VP9, H264, nx2_gsv):** bounds checks, no uninitialised scratch data, end of stream per stream, pool limits.

## Stability

- **Shutdown:** clean stop for Host1x, syncpoint waits, the DMA pusher, the fence thread and service threads; emulation stop times out after 30 s. Audio gets a Cubeb watchdog and the renderer stops without leftovers.
- **Guest-controlled values** are bounds-checked in am (Cabinet, Auth, Mii, Swkbd, Profile Select), fatal, nifm, loader, nvdrv, the texture cache and macros.
- **CPU:** the Windows code-space retry, FPToFixed rounding, and emitter exceptions now report the guest PC.

## Loquat itself

- Settings are saved atomically. Save write errors and mod install errors are reported instead of crashing or losing data, and profiles.dat is never replaced when it can't be read.
- Album: PNG screenshots are readable again. Input profiles with non-ASCII names work. NCE is used only where available. Mod folders with a colon are rejected on Windows.
- Windows: junction detection, bcrypt for Boost.Asio, slower input polling in the game list.
- **PGO builds:** use the profile from 0.13.0, not retrained for this version.

## Downloads

The release files are also on GitLab: https://gitlab.com/MythosOfs/Orchid/-/releases

## Thanks

Most fixes in this release come from other forks. Each ported commit names its source; the README lists them all.

- [zortos293/Eglantine](https://github.com/zortos293/Eglantine) and [zortos293/Lichii](https://github.com/zortos293/Lichii): zortos293, jpkto, Marc Stampfli, Frizti
- [Takoroka/Eglantine](https://github.com/Takoroka/Eglantine): Takoroka
- [SoyMoikas/Eglantine](https://github.com/SoyMoikas/Eglantine): SoyMoikas
- [joebenberry-afk/Eglantine](https://github.com/joebenberry-afk/Eglantine): joebenberry-afk
- [dscx/Eglantine](https://github.com/dscx/Eglantine): diamond3500
- [Djihads80/Eglantine](https://github.com/Djihads80/Eglantine): kraibse
- Lichii forks: [myshadowww](https://github.com/myshadowww/Lichii) (RomainROCH, Oscar/Molier), [FrsrG](https://github.com/FrsrG/Lichii), [atmanli](https://github.com/atmanli/Lichii) (GoatTech-42, atmanli), [thatrandomalt](https://github.com/thatrandomalt/Lichii), [danieljesus](https://github.com/danieljesus/Lichii), [MasonAlexandre](https://github.com/MasonAlexandre/Lichii), [conongnang](https://github.com/conongnang/Lichii), [cridus](https://github.com/cridus/Lichii-for-duskbloods-cridus) (kurebeyashi-noah), [BuildCraft-Team/lichii-dusk](https://github.com/BuildCraft-Team/lichii-dusk) (Mr-Tb)
- [Frizti/Fritchii](https://github.com/Frizti/Fritchii) and [Diriande/Fritchii](https://github.com/Diriande/Fritchii)
- [elkarbeenus/LakuenPlay](https://github.com/elkarbeenus/LakuenPlay)
- Pikantine, for the Pokopia reactive-flushing approach
- D-Pyro for the Switch 2 Edition program selection, and everyone who sent logs and tested builds.
