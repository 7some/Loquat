<!--
# SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-FileCopyrightText: 2018 yuzu Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later
-->
<!-- lang: en-GB -->

<h1 align="center">
  <br>
  <img src="dist/Orchid.png" alt="Loquat" width="200">
  <br>
  <b>Loquat</b>
  <br>
</h1>

<h4 align="center">A very experimental Switch 2 emulator. Loquat started from
<a href="https://github.com/zortos293/Eglantine">Eglantine</a> (and orchid) and has grown into its own project, with fixes aimed at
Mario Tennis Fever first, plus the shader, kernel and graphics work other games need.</h4>

> [!NOTE]
> Loquat is an independent project. Problems with these builds are not caused by the Eglantine, Orchid, Yuzu,
> or Eden developers, so please do not report them there.


<b>LEFTOVER INFO FROM FROM ORCHID:</b>



<p align="center">
  <a href="#project-scope">Project scope</a> |
  <a href="#branches-and-builds">Branches and builds</a> |
  <a href="#what-orchid-adds">What loquat adds</a> |
  <a href="#performance-and-compatibility">Performance</a> |
  <a href="#showcase">Showcase</a> |
  <a href="#download">Download</a> |
  <a href="#build-the-newest-commit-yourself">Build it yourself</a> |
  <a href="#documentation">Documentation</a> |
  <a href="#license">License</a>
</p>

Orchid opens NXFormat (`.nx`) game archives directly from the file picker or a game directory.
The reader comes from [nxformat](https://github.com/fab918/nxformat), with the loader adapted
from [Lichii](https://github.com/sheepbun/Lichii/tree/2f0c8df47af2a4de0477839ed54c80b260377ea8).

## Project scope

Loquat's support and development focus is on demonstrably improving these games:

- Mario Tennis Fever
- Hyrule Warriors: Age of Imprisonment
- Pokémon Pokopia
- Star Fox
- Super Mario Bros. Wonder
- Yoshi and the Mysterious Book
- Donkey Kong Bananza
- Kirby Air Riders
- Kirby and the Forgotten Land
- Xenoblade Chronicles: Definitive Edition, 2 and X: Definitive Edition (Switch 1 and Switch 2
  Editions)
- The Legend of Zelda: Breath of the Wild and Tears of the Kingdom, Nintendo Switch 2 Editions
- Orbitals

These are the project's target games; inclusion here does not mean a game is already fully
playable or free of issues. See [Performance and compatibility](#performance-and-compatibility)
for the currently reported results and their test conditions.

## Community discussions

Use [Ideas](https://github.com/MythosOfs/Orchid/discussions/categories/ideas) for feature suggestions,
[Game requests](https://github.com/MythosOfs/Orchid/discussions/categories/game-requests) for game
support requests, and [Q&A](https://github.com/MythosOfs/Orchid/discussions/categories/q-a) for help.
Upvote an existing discussion to show support and save comments for new information.

The maintainer (@MythosOfs) decides which proposals go on the roadmap or become tracked issues.
Switch 2 exclusives get priority. Report reproducible bugs in [Issues](https://github.com/MythosOfs/Orchid/issues).

## Branches and builds

| Branch | Channel | Release name |
|---|---|---|
| `main` | stable | `v0.<minor>.<patch>`, regular release |

`.github/version` sets the minor version and, optionally, a pinned patch (`0.0.3`); without a
pinned patch, CI counts the patch up. In 0.5 all branches were merged into `main` (formerly
`mario-tennis-fever`), including the experimental `mario-tennis-fever-perf`.

Commits land often, but they do not start a build. Release builds are started by hand
(Actions > release-binaries > Run workflow), so the newest release can be several commits behind
its branch. To run the newest commit, [build it yourself](#build-the-newest-commit-yourself).

## What Orchid adds

Compared with the Eglantine it started from:

- **Mario Tennis Fever:** startup crash fixed, the NVIDIA crash at match start fixed, and per-game
  defaults (low GPU accuracy, balanced fences).
- **Shaders:** many more Ampere instructions lowered (IMAD.WIDE, IADD3 carries, LEA.HI, F2I.U64,
  I2F from 64-bit pairs, bindless TEX modes and others), mainly from the Fire Emblem: Fortune's
  Weave bring-up.
- **System:** Switch 2 built-in fonts served from their own shared memory; kernel thread start and
  finalize races fixed.
- **Graphics:** query reports flushed before MME DMA reads, layered cross-format texture copies,
  separate surface and texture descriptor buffers, geometry shaders and framebuffers kept within
  device limits.
- **Experimental branch only:** a performance pass (buffer cache, puller, memory trap and kernel
  locking changes). Faster on some systems, less tested.
- **Updates:** release builds check this repository for updates and only offer builds of their
  own channel.

## Home Menu startup

Run `orchid --home-menu` or choose **Tools > Launch Applet > Home Menu** in the Qt frontend.
Switch 2 Home Menu firmware is required to launch Switch 2 titles from the applet. Add
your Switch 2 game folder to Orchid's game list so the applet can find its titles. To relaunch a
game started from the Switch 2 Home Menu, exit it and select it again from Home Menu. In-game
restart and program switching are currently unavailable for these launches.

## Performance and compatibility

> [!NOTE]
> Measured by hand on Version 0.9.5 on one PC: AMD Ryzen 7 5800X3D, AMD Radeon RX 9070 XT,
> 32 GB RAM, CachyOS (Linux 7.x, Mesa RADV from git), 1x resolution scaling. Other hardware
> will differ.

| Game | FPS | Notes |
|---|---|---|
| Hyrule Warriors: Age of Imprisonment | 60 | drops to 20-40 in Combat |
| Donkey Kong Bananza | 30-40, 15-25 in heavy areas | 30FPS Mod recommended (Built in) |
| Mario Tennis Fever | 60 | runs flawlessly |
| Yoshi and the Mysterious Book | 60 | First Level tested; optional fixed-resolution patch, 1080p/1440p/4K (Built in) |
| Super Mario Bros. Wonder | 160 | custom FPS targets (only set what you can hit) |
| Star Fox | 60 |  |
| Pokémon Pokopia | 60 | |
| Orbitals | 30 | Background Texture flickering |
| Kirby and the Forgotten Land – Nintendo Switch 2 Edition + Star-Crossed World | 60 | Playable; reported 100 % completion on v0.12.0 (Windows, Vulkan, NVIDIA) |
| Kirby Air Riders |DO NOT PLAY MOST LIKELY CRASHES YOUR PC 30 SECONDS IN A RACE|

### Known issues

- Native compute storage and DLSS dispatch tracing are validated on CPU tests and diagnostics only so far. A full DLSS dispatch sequence was not demonstrated in the tested real-game scenes: Fortune's Weave showed only output evidence and Star Fox never produced the expected program keys in the tested run. Real DLSS behavior in games is not yet confirmed.

## Showcase

Community-reported playthrough highlights on current releases.

![Kirby and the Forgotten Land – Nintendo Switch 2 Edition + Star-Crossed World final boss title card on Orchid v0.12.0 at 60 FPS](docs/screenshots/kirby-forgotten-land-boss-statusbar.webp)

<table>
  <tr>
    <td width="49%"><img src="docs/screenshots/kirby-forgotten-land-victory.webp" alt="Kirby and the Forgotten Land Ultimate Cup Z EX victory screen in Orchid v0.12.0"></td>
    <td width="51%"><img src="docs/screenshots/kirby-forgotten-land-completion.webp" alt="Kirby and the Forgotten Land Star-Crossed World completion screen"></td>
  </tr>
</table>

*Kirby and the Forgotten Land – Nintendo Switch 2 Edition + Star-Crossed World, played to 100 % completion on Orchid v0.12.0 (Windows, Vulkan, NVIDIA). Screenshots by [@GameplaysconElPepe](https://github.com/GameplaysconElPepe).*

## Download

Releases are on the [releases page](https://github.com/MythosOfs/Orchid/releases). Each one has:

| File | For |
|---|---|
| `orchid-<version>-linux-x86_64-pgo.AppImage` | Linux, profile-guided build (preferred) |
| `orchid-<version>-linux-x86_64.AppImage` | Linux |
| `orchid-<version>-windows-x86_64-pgo.zip` | Windows, profile-guided MinGW build (preferred) |
| `orchid-<version>-windows-x86_64.zip` | Windows |
| `orchid-<version>-macos-arm64.zip` | macOS 15+ on Apple Silicon, experimental |

Linux: `chmod +x` the AppImage and run it; it needs glibc 2.39 or newer. Windows: extract the zip
and run `orchid.exe`.

## Build the newest commit yourself

For repeated local Linux testing, use the [faster development build](docs/Build.md#faster-local-linux-test-builds)
with `./tools/build-local.sh` after installing the dependencies and `ccache`.

Linux. Install the dependencies once:

```sh
# Arch / CachyOS
sudo pacman -Syu --needed base-devel boost catch2 cmake enet ffmpeg fmt git glslang libzip lz4 \
  ninja nlohmann-json openssl opus qt6-base qt6-multimedia qt6-wayland sdl3 zlib zstd \
  zip unzip vulkan-headers vulkan-utility-libraries libusb spirv-tools spirv-headers
```

Ubuntu 26.04, Debian 13 and other distributions: see [docs/Deps.md](docs/Deps.md).

Clone `main`, configure and build:

```sh
git clone https://github.com/MythosOfs/Orchid.git
cd Orchid
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DYUZU_TESTS=OFF \
  -DVulkanHeaders_FORCE_BUNDLED=ON -DVulkanUtilityLibraries_FORCE_BUNDLED=ON
cmake --build build
./build/bin/orchid
```

Later, to move to the newest commit (only changed files get rebuilt):

```sh
git pull
cmake --build build
```

The first configure downloads further dependencies into `.cache/cpm`; the two Vulkan flags use the
bundled headers, as the release builds do, so a newer system Vulkan package cannot break the build. A self-built binary has no
update checker; `git pull` is the update. Windows (MSVC) and macOS builds are described in the
[build guide](docs/Build.md).

## Documentation

- [User handbook](docs/user/README.md)
- [Build guide](docs/Build.md) and [dependencies](docs/Deps.md)
- [Fire Emblem: Fortune's Weave bring-up notes](docs/FE_FORTUNES_WEAVE.md)
- [Switch 2 loading notes](docs/adr/0032-nx2-loading-notes.md)
- [Development tools](tools)
- [Fork scan: taking fixes from Eglantine forks](docs/ForkScan.md)

## Credits

- [zortos293/Lichii](https://github.com/zortos293/Lichii) (Zortos, with capy-ai): release compute IR and SPIR-V backing storage before synchronous driver compilation, adapted from [fd4ce24c9b9390e660be345b467521e7fb08dfd3](https://github.com/zortos293/Lichii/commit/fd4ce24c9b9390e660be345b467521e7fb08dfd3).
- [Walnutoast830](https://github.com/Walnutoast830): the fixed-resolution patches for Yoshi and the Mysterious Book (1080p, 1440p or 4K without the game's own upscaling, with no anti-aliasing, FXAA or DLAA, HUD size kept), built in as the game's add-on "Fixed resolution (built-in, by Walnutoast830)" ([issue 144](https://github.com/MythosOfs/Orchid/issues/144)).

Orchid takes fixes from Eglantine and its forks; after every release
[tools/fork-scan.sh](docs/ForkScan.md) lists what they fixed since. Each ported commit names its
source and author in its message.

- [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Zortos), the project Orchid
  started from: paged scalar guest memory access, SPSCQueue value lifetime, timed Event waits on
  Windows, GPU teardown order, buffer cache and query fixes, native Ampere nanosecond timestamps,
  the separate pipeline cache file names, an empty content provider for a fresh System, the NPDM
  platform reset on reload, update control metadata in NUPs, and keeping a Switch 2 Edition base
  program over a legacy update.
  Reiixan: balance shader build progress when a queued Vulkan compute pipeline build is dropped.
  Radu Ursache: no mesh pipelines without `VK_EXT_mesh_shader`.
  Kaj (co-authored with Claude Opus 5.5): skip guest uploads for new render targets fully
  overwritten by a clear, adapted with framebuffer render-area, transformed-scissor,
  linear-attachment and zero-layer guards from
  [27226d2568c99c70cf78aa37adaf98b60457b2e5](https://github.com/zortos293/Eglantine/commit/27226d2568c99c70cf78aa37adaf98b60457b2e5).
  Paulo Tumabing: 32-bit global `ATOM.CAS`, adapted to Orchid's storage lowering and atomic routing.
  Daniel Jesús Martín Flores: fix unsigned bitfield folding at the edges of a 32-bit word.
- [kurebeyashi-noah/Lichii](https://github.com/kurebeyashi-noah/Lichii) (Kurebayashi): bind both words
  of 64-bit texture-handle reads and preserve immediate phi operands in SPIR-V.
- [tomvita/Lichii](https://github.com/tomvita/Lichii) (tomvita): a cancelled game list rescan keeps
  the registered updates, so Restart boots the updated version.
- [MorpheusCode117/Lichii](https://github.com/MorpheusCode117/Lichii) (eyeshield117, [1cc42a3f9](https://github.com/MorpheusCode117/Lichii/commit/1cc42a3f95ac30be864264cd9521aeebf49ca8d6)):
  register shadowing of an Ampere `LEA` reads its third register only for `LEA.HI`.
  Xenoblade Chronicles 2 cloud flicker on AMD: `PositionVaryingPass`, adapted from Eden PR 4575 in
  the same commit and re-fitted to Orchid's shader translation key (ADR 0049).
- [Djihads80/Eglantine](https://github.com/Djihads80/Eglantine) and its contributors: merged
  regularly. Idle staging buffers freed (Takoroka), the RangeSet empty-query guard (néo Luigi),
  test fixes (kraibse).
- Fork scan of 2026-11-21, audio and texture upload fixes (Cubeb and SDL streams reopen after
  losing the host device, ASTC opacity scan without a copy, inline uploads in native tiling); each
  commit names its source:
  [tomvita/Lichii](https://github.com/tomvita/Lichii) (tomvita),
  [atmanli/Lichii](https://github.com/atmanli/Lichii) (Luke Evanson),
  [gamehhh7/Lichii](https://github.com/gamehhh7/Lichii) (SmileyTatsu) and
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (zortos293).
- Fork scan of 2026-11-21, native compute storage binding safeguards and the opt-in DLSS
  dispatch trace; each commit names its source:
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Zortos, bindless handle words
  read from the host-aligned storage base [e0a04ce8bb](https://github.com/zortos293/Eglantine/commit/e0a04ce8bbeb33408679d8bc3e3e7b44c5b34c14),
  tracker rules and pass fingerprints b9d6b4a71e and 2c1314aa04),
  [gamehhh7/Lichii](https://github.com/gamehhh7/Lichii) (SmileyTatsu,
  [1dda300da0](https://github.com/gamehhh7/Lichii/commit/1dda300da0), derived from rdenno's
  8820bb79aa relanded upstream), Duck912 (skipped-dispatch launch bound 85001681e0).
- Fork scan of 2026-11-21, texture lifetime and guest memory fixes (unregistering and writing back
  images through their own GPU address space, scratch allocation recovery, sparse segments that
  no longer translate, clear coverage, targets padded to whole GOBs, guest memory span checks,
  race-free Dynarmic code-page invalidation); each commit names its source:
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Zortos, zortos293, RomainROCH,
  Kaj, DuskDarf1).
- Fork scan of 2026-11-11, 68 fixes for correctness, stability and AMD hosts (audio ADPCM decode,
  guest memory and address space bookkeeping, shutdown hangs, syncpoint waits behind Yoshi's movie
  player abort, Vulkan barriers and samplers, shader NaN and atomics handling, texture cache
  ordering, buffer cache lookups in Donkey Kong Bananza); each commit names its source:
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Zortos, zorudikku, cerroverb,
  jpkto, Jay, monsterlag, vouion, Luke Evanson, 15 fixes);
  [cerroverb/Lichii](https://github.com/cerroverb/Lichii) (cerroverb);
  [Djihads80/Eglantine](https://github.com/Djihads80/Eglantine) (kraibse, Felipe Lima, Kaj, 3
  fixes); [tlombardo1-sudo/Lichii](https://github.com/tlombardo1-sudo/Lichii) (Claude, 2 fixes);
  [K-code-AI/Greenhat-Lichii](https://github.com/K-code-AI/Greenhat-Lichii) (Dr. Sergio);
  [JoaoVSF99/Lichii](https://github.com/JoaoVSF99/Lichii) (JoaoVSF99);
  [JuliusBairaktaris/Lichii](https://github.com/JuliusBairaktaris/Lichii) (Julius Bairaktaris);
  [mariohbd/Lichii](https://github.com/mariohbd/Lichii) (janvitos, Mario, 2 fixes);
  [rdenno/Eglantine](https://github.com/rdenno/Eglantine) (AManWithAPlan, kraibse, Rhys Denno,
  rdenno, 4 fixes); [VilmaH/Lichii](https://github.com/VilmaH/Lichii) (viltsu);
  [dylanflandpro/Lichii](https://github.com/dylanflandpro/Lichii) (dylanflandpro);
  [sebjager/Eglantine](https://github.com/sebjager/Eglantine) (snowstormxd, Sssnowyyy, 2 fixes);
  [anthonyloukinas/Lichii](https://github.com/anthonyloukinas/Lichii) (Anthony Loukinas);
  [marcochiusso-lgtm/Lichii](https://github.com/marcochiusso-lgtm/Lichii) (marcusbooker77,
  RomainROCH, 2 fixes);
  [elkarbeenus/Lichii_improvments_ram](https://github.com/elkarbeenus/Lichii_improvments_ram)
  (zortos293, Claude, 2 fixes); [arnaudcouturier/Lichii](https://github.com/arnaudcouturier/Lichii)
  (Arnaud Couturier); [ThatGuyMcd/Lichii-TGM](https://github.com/ThatGuyMcd/Lichii-TGM) (Krim,
  Julius Bairaktaris, 2 fixes); [javocsoft/Lichii](https://github.com/javocsoft/Lichii) (JavocSoft);
  [Marssvoodoo/Lichii](https://github.com/Marssvoodoo/Lichii) (marcusbooker77);
  [phalcoon/Lichii](https://github.com/phalcoon/Lichii) (zortos293);
  [AmateurWizrd/lichii-graft](https://github.com/AmateurWizrd/lichii-graft) (AmateurWizrd, Julius
  Bairaktaris, 3 fixes); [vouion/Lichii](https://github.com/vouion/Lichii) (Gavin Schiller);
  [dylandeheer/Stitch](https://github.com/dylandeheer/Stitch) (Dylan de Heer);
  [bunbeans2-arch/Lichii](https://github.com/bunbeans2-arch/Lichii) (sharkiix);
  [adamuremek/Lichii](https://github.com/adamuremek/Lichii) (Copilot App);
  [WareSven/Lichii](https://github.com/WareSven/Lichii) (Codex);
  [blackxzin/Lichii](https://github.com/blackxzin/Lichii) (blackxzin);
  [Mvii7/Dozerr](https://github.com/Mvii7/Dozerr) (Claude, 2 fixes);
  [vv4k4l/Eglantine](https://github.com/vv4k4l/Eglantine) (justr4mzi, notsapinho, thatirishguyyy, 3
  fixes); [Melon1155/Lichii](https://github.com/Melon1155/Lichii) (jpkto);
  [drizzt/Lichii](https://github.com/drizzt/Lichii) (Matt Artist);
  [mja00/Lichii](https://github.com/mja00/Lichii) (Matt Artist);
  [auz466/Lichiistein](https://github.com/auz466/Lichiistein) (CloudP4bbs, Frizti, 2 fixes);
  [GoatTech-42/Lichii](https://github.com/GoatTech-42/Lichii) (Luke Evanson);
  [sexyboomer888-gif/Lichii](https://github.com/sexyboomer888-gif/Lichii) (sexyboomer888-gif);
  [Uaeriop/Lichii](https://github.com/Uaeriop/Lichii) (bboerge);
  [sheepbun/lichii-bunx2](https://github.com/sheepbun/lichii-bunx2) (sheepbun).
- [ZnOw01/Primrose](https://github.com/ZnOw01/Primrose) (ZnOw01): shader cache invalidation
  lifetime fix, adapted to renderer-thread retirement.
- [exploitizm/Eglantine](https://github.com/exploitizm/Eglantine) (exploitizm): signed IADD32
  negative-overflow boundary fix for GLSL and SPIR-V, adapted from
  [c2f9811073bfe617524d4413742a4d4406fd287a](https://github.com/exploitizm/Eglantine/commit/c2f9811073bfe617524d4413742a4d4406fd287a).
- [Selevet Eglantine](https://github.com/sylvieistaken/selevet-eglantine) (sylvieistaken): the
  windowed GPU mapping table diff, hot loop shortcuts, F2I, local spill and texture query lowering,
  device memory rebuild on layout changes, decoder end of stream, Windows commit retries, and the
  GPU wait knobs (`EDEN_NX2_GPU_WAIT_SPIN_US`, `EDEN_NX2_BACK_SPIN`, `EDEN_NX2_ACQUIRE_QUEUED`,
  `EDEN_NX2_SWAP_STABLE`, `EDEN_NX2_AVX512`).
- [PokeDinner](https://git.eden-emu.dev/Franseven/PokeDinner-a-Eglantine-Fork) (Franseven,
  [mirror](https://github.com/Apollo422/PokeDinner)), partly from Eden-NS2: any cache hint on
  native LDG, SUST with a partial channel mask, `EDEN_AUTO_BUTTONS`.
- Forks of those: Dee1, Greencus and exploitizm (audio manager lifetime, macro binds past the
  start table), LucyferDev (A64 saturating shift and multiply-accumulate instructions), FZout (page
  table block ids, game list titles), sagaopc (NUP directory cycles), Quixomatic (eden-cli, Switch 2
  module names), YLTai (SDL motion after reconnect), Aidan Kinzett and oledz-i (NUP detection,
  geometry stream 0), NicholasBly and ominixisboss (dynarmic), kipavy (storage CAS loop),
  adamhahnHU and arisqz (sparse layered images), Pavel Barabanov and andrewleeog (F2I bits, host1x
  syncpoint actions), MFS-code (Switch 2 GOB order), CarlosKeese and Dennys Kaluzny Pereira
  (lowering), failaip12 (memory manager bounds).
- After 0.6.3: godpow and its contributors nowhere02, xDarkWindx, Duck912, ZnOw01 and CloudP4bbs
  (buffer, texture and staging cache guards, descriptor growth, GPU split wake-up recovery, NPad
  update filter), failaip12 via cira0100 (data races, UBSan fixes, audio and SDL locking),
  monteger8 for adamd (Donkey Kong Bananza buffer cache skips, indirect draw reset by hash), Aidan
  Kinzett (NV12 video decoder), Jonas via jojo-chaechae (x64 call reach, Switch 2 channel setup),
  SavageCore (mod root guards), cblock85, christianball123, Khobzpro, larryliu985, Doughston
  (n-popescu) and Xnos666.
- After 0.7.0: Zortos (native BRA.U, register-handle image access, uniform shifts, global memory
  helpers, the H.264 decoder reset, Aftermath dumps, Switch 2 mixer stream audio), zirulo via Zortos
  (the Ocarina of Time boot fix), Paulo Rossatto (loose base dumps, GPU-only regions, 2D blit
  formats), Raikaru (ssl:s contexts and socket timeouts), Mcm190 (H.264 packet framing), Yuri Olive
  (decoder end of stream), rdenno (fence download ranges), kraibse (tessellation pipelines), a55uka
  (contentless NUP sections), Andreas Heider (ANV barriers), Aidan Kinzett (button glyphs), Jonas
  (H0_NH1 halves), exploitizm (IMAD, I2F and FSET lowering, memory manager reference counts),
  christianball123 (device index fallback), kdegonia-star (global atomic add) and Takoroka (ISETP.EX
  and UIMAD.WIDE lowering).
- rdenno: the Mario Tennis Fever fixes in 0.5.1.
- [Drizz1le/Lichii](https://github.com/Drizz1le/Lichii) (Inc0rporate, with Claude Opus 5.5):
  count nested shader returns before reordering demotes for AMD drivers.
- [DrSergioRFilho/Lichii](https://github.com/DrSergioRFilho/Lichii) (Dr. Sergio, with Claude
  Fable 5.1): apply LayeredFS mods to NUP titles without reapplying their merged update, from
  [fe29f5c45ef8f8ab826f148827a1b3962c32d7d7](https://github.com/DrSergioRFilho/Lichii/commit/fe29f5c45ef8f8ab826f148827a1b3962c32d7d7).
- [chuppatricky/Lichii](https://github.com/chuppatricky/Lichii) (chuppatricky, with Claude Opus 5.5):
  shadow Ampere RED and SURED data registers, adapted from
  [fc5d6dc31b49ae614d06c05302f4ee2abdf8ce4c](https://github.com/chuppatricky/Lichii/commit/fc5d6dc31b49ae614d06c05302f4ee2abdf8ce4c).
- [SoyMoikas/Eglantine](https://github.com/SoyMoikas/Eglantine) (SoyMoikas): uniform-base
  native Ampere local stores and loads, adapted to Orchid's existing vector lowering and register
  shadowing from
  [3c30f286d9631581ea3611c0f30eae46e7f60694](https://github.com/SoyMoikas/Eglantine/commit/3c30f286d9631581ea3611c0f30eae46e7f60694)
  and
  [8c06623a4651e5f31d7297932f6b9887dfea9006](https://github.com/SoyMoikas/Eglantine/commit/8c06623a4651e5f31d7297932f6b9887dfea9006).
- [Hydro74000/Edlws](https://github.com/Hydro74000/Edlws) (Hydro74000): make `UniqueFunction`
  own copies of lvalue callables while moving rvalues, from
  [dd8039f6afc92803938d641a484312931acae9ca](https://github.com/Hydro74000/Edlws/commit/dd8039f6afc92803938d641a484312931acae9ca).
- [DrSergioRFilho/Lichii](https://github.com/DrSergioRFilho/Lichii) (Dr. Sergio,
  with Claude Fable 5.1): check nested config array bounds against the innermost array, from
  [08d3388f0f5496be67dd5f83dfdcddd0fcd59358](https://github.com/DrSergioRFilho/Lichii/commit/08d3388f0f5496be67dd5f83dfdcddd0fcd59358).
- [Shenopi/Lichii](https://github.com/Shenopi/Lichii) (999sian): preserve active custom settings
  while reloading global configuration, adapted from the config-only changes in
  [88ffd1f312f9a38fd45575dc8e1c7d66ef9b4f6e](https://github.com/Shenopi/Lichii/commit/88ffd1f312f9a38fd45575dc8e1c7d66ef9b4f6e).
- [trianglebraindev/Lichii](https://github.com/trianglebraindev/Lichii) (trianglebraindev,
  with Claude Opus 5.5): two-source `F2IP.U8.F32` byte packing, adapted to Orchid's register
  shadowing from
  [ac82c78b5ca4cfbcb11e3043f05a3354f444f027](https://github.com/trianglebraindev/Lichii/commit/ac82c78b5ca4cfbcb11e3043f05a3354f444f027).

- [leadaenima/Lichii](https://github.com/leadaenima/Lichii) (Cursor Agent, co-authored with
  leadaenima): AMDVLK dynamic subgroup shuffle workaround, adapted from
  [957913cf14ca1e3776a4984151b63434af543217](https://github.com/leadaenima/Lichii/commit/957913cf14ca1e3776a4984151b63434af543217)
  and [201450e90a87b494a8d1dc34d32558033a715438](https://github.com/leadaenima/Lichii/commit/201450e90a87b494a8d1dc34d32558033a715438).
  Graphics use the 32-lane broadcast fallback only when subgroup size 32 can be enforced for
  that stage. Compute and unsupported graphics stages retain Shuffle; Qualcomm keeps its
  existing full-subgroup fallback. Pipeline hash diagnostics are omitted.
- Host and container fixes of the 2026-11-21 fork scan:
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Daniel Jesús Martín Flores: KIP
  section, BLZ and NUP parsing, orphaned profile scan, play time and config saves; goof787lord:
  range map lookups; Luke Evanson: unmapped-write log throttle; Zortos: Joy-Con assignment,
  sampler fallback, borderless fullscreen, controller Cancel),
  [Lancito01/Lichii](https://github.com/Lancito01/Lichii) (Andy: motion feedback without integral
  term), [dzervas/Lichii](https://github.com/dzervas/Lichii) (Dimitris Zervas: Windows partial
  unmap protections) and [luizIK/Kizuna](https://github.com/luizIK/Kizuna) (Frizti: kernel
  shutdown order, present device loss). Origins behind these: the sampler fallback comes from
  [Frizti/Fritchii](https://github.com/Frizti/Fritchii) `ba590516ef`, the kernel shutdown order
  from [zortos293/Lichii](https://github.com/zortos293/Lichii) #1932 (`a3b4397afd`, Zortos, with
  ZeroOneTV's variant), the present device-loss handling from HeyListen `619a8d58c` (Yanis
  Manseur).
- Network, loader, audio, profile and game-list fixes of the fork-scan batch 1:
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Zortos: would-block socket
  logging, non-IPv4 socket domain logging, per-scan game-list patch cache, Switch 2 Edition add-on
  matching; cerroverb: zero-product IMAD negated constant-buffer addend; Daniel Jesús Martín Flores:
  duplicated XTS key handling, profile reset current user and numeric `-u` parsing; Dimitris Zervas:
  real-time Null sink pacing; atk3001: audio controller boot volume),
  [astraea-emu/nx2](https://github.com/astraea-emu/nx2) (astraea-emu: absent NPDM null check and
  header tests), [inxomnyaa/Lichii](https://github.com/inxomnyaa/Lichii) (inxomnyaa: avoid folder
  rescan on Show Game Name toggle) and [atmanli/Lichii](https://github.com/atmanli/Lichii) (Luke
  Evanson: AM fallback language when control data is missing).
- Shader, mesh and rasterizer fixes of the fork-scan batch 2:
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (pete842 with Pierre Kohler:
  negated register IMAD addend in Orbitals compute shaders; zortos293: reject compute constant
  buffers past slot 7, output stage buffer readback `ISBERD.ATTR.32.O`, ignore leftover vertex
  input on native mesh pipeline keys, scale slope depth bias on rescaled targets),
  [SokolskyNikita/Lichii](https://github.com/SokolskyNikita/Lichii) (Nikita Sokolsky: native mesh
  prologue NaN guard for unwritten vertices) and
  [kurebeyashi-noah/Lichii](https://github.com/kurebeyashi-noah/Lichii) (Kurebayashi: native local
  stack mapping and per-width `SignedZeroInfNanPreserve` selection).
- DMA and GPU memory fixes of the fork-scan batch 4 (dirty-memory collection per page, page table
  bounds, DMA clears across mapped device runs, buffer deletion across channels, retained
  indirect dispatch arguments, DMA copies that keep images and guest memory coherent, page-table
  entry writes ordered against unmaps):
  [rikomusicx-lgtm/Ocarina2](https://github.com/rikomusicx-lgtm/Ocarina2) (rikomusicx-lgtm:
  `19e0ca02a` after Lichii #1586, `98085800e`),
  [RomainROCH/Lichii](https://github.com/RomainROCH/Lichii) (RomainROCH: `60ffba3c7`),
  [FrsrG/Lichii](https://github.com/FrsrG/Lichii) (FrsrG: `e09466633`),
  [ThatGuyMcd/Lichii-TGM](https://github.com/ThatGuyMcd/Lichii-TGM) (ThatGuyMcd: `a75fda8a9`) and
  [javocsoft/Kaichii](https://github.com/javocsoft/Kaichii) (zortos293 with godpow and
  AManWithAPlan: `0b06b1998`) for Lichii #1459,
  [myshadowww/Lichii](https://github.com/myshadowww/Lichii) (Zortos: `4978d7639`),
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (zortos293: `c84935f1e`,
  `36bfb77158`, `47d2368099`, `5565d0b10`),
  [Takoroka/Eglantine](https://github.com/Takoroka/Eglantine) (Takoroka: `be573e405`, ported in
  `5ad594b051`) and [Amnesia1000/Fritchii](https://github.com/Amnesia1000/Fritchii) (Frizti: the
  writer side of `460425c13b`). The guest index guards in nvhost_ctrl, nifm and the host1x pushers
  follow the description of joebenberry-afk/Eglantine `5a374c3a8` (repository deleted).
- GPU submission, resource binding, container and query fixes of the fork-scan batch 5 (sorted
  RangeSet ranges, inline buffers for small GPFIFO submits, NCA sections opened on first use,
  clamped texel buffer views, render target components the fragment shader doesn't write,
  bounded occlusion query reads after a dropped submission):
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Marc Stampfli: `47a1f19d5`;
  Zortos with Frizti: `46c3ee501`; Zortos: `dd0fbdd75`, `5dbd2a787`, `27c37087b`; jpkto:
  `79c151694`).
- Kirby Air Riders shader and macro fixes of the fork-scan item 24 (iterative storage-buffer
  walks, complete uniform TEX register spans under shadowing, uniform guards at the geometry exit,
  the upscale stand-in's single-precision sRGB decode, warp ordering of shared stores,
  back-to-back macro calls in one method run):
  [Takoroka/Eglantine](https://github.com/Takoroka/Eglantine) (Takoroka: `c4f9f21e3e`,
  `d2e3a9f5a7`), [FrsrG/Lichii](https://github.com/FrsrG/Lichii) (FrsrG: `8f739adeeb`,
  `d00b8e5a74`),
  [cridus/Lichii-for-duskbloods-cridus](https://github.com/cridus/Lichii-for-duskbloods-cridus)
  (kurebeyashi-noah: `c03600de70`), [atmanli/Lichii](https://github.com/atmanli/Lichii)
  (atmanli: `5fcc5329d0`) and [SoyMoikas/Eglantine](https://github.com/SoyMoikas/Eglantine)
  (SoyMoikas: `b291757872`).
- Pokopia and Donkey Kong Bananza rendering fixes of the fork-scan item 24 (unwritten sparse
  overlaps, clears that keep other bound targets, written pointer-array slots, host-visible
  buffer downloads, CPU stores racing page tracking):
  [dscx/Eglantine](https://github.com/dscx/Eglantine) (diamond3500: `7b0d9d20a3`),
  [danieljesus/Lichii](https://github.com/danieljesus/Lichii) (danieljesus: `f29e0ce7d7`),
  [myshadowww/Lichii](https://github.com/myshadowww/Lichii) (RomainROCH: `fe508021dc`),
  [Takoroka/Eglantine](https://github.com/Takoroka/Eglantine) (Takoroka: `ff6a6ac471`, idea from
  zortos293's Lichii `aa3173300`) and
  [BuildCraft-Team/lichii-dusk](https://github.com/BuildCraft-Team/lichii-dusk) (Mr-Tb:
  `073ee46ee3`, a port of zortos293/Lichii PR #1829).
- Investigation of the shader CAS livelock: [elkarbeenus/LakuenPlay](https://github.com/elkarbeenus/LakuenPlay)
  (Claude: `670a844fa0`). Its 1024-attempt ceiling is not ported, because it drops legal writes
  (2048 peer increments; an ABA `0x1200`/`0x5600` schedule). Orchid's CAS loops that expect the
  returned word are its own replacement; the original Ocarina/RADV livelock is not verified fixed.
- GPU and emulator hang fixes of the fork-scan item 24 (one return per global memory helper, RADV
  mesh user SGPRs, geometry rebind after a submit, split register writes around a call, bounded
  syncpoint and audio waits, shared font fallback):
  [thatrandomalt/Lichii](https://github.com/thatrandomalt/Lichii) (zortos293: `16e476ac21`),
  [myshadowww/Lichii](https://github.com/myshadowww/Lichii) (Oscar/Molier: `8303e71d5f`),
  [BuildCraft-Team/lichii-dusk](https://github.com/BuildCraft-Team/lichii-dusk) (Mr-Tb:
  `6d3a9600d4`), [Djihads80/Eglantine](https://github.com/Djihads80/Eglantine) (kraibse:
  `292bbb9fd8`, `9cd4f3df21`), [joebenberry-afk/Eglantine](https://github.com/joebenberry-afk/Eglantine)
  (joebenberry-afk: `25ad7ab110`) and [zortos293/Eglantine](https://github.com/zortos293/Eglantine)
  (Zortos: `fced4c09e3`, `afb1c3af45`, `830e1e8fcc`).
- Hyrule Warriors and Xenoblade performance fixes of the fork-scan item 24 (presents that wait for
  the previous frame per title, texture evictions without GPU waits below the critical threshold,
  the gloom decal shader's lowering, samples queries that keep their count past a bank):
  [Takoroka/Eglantine](https://github.com/Takoroka/Eglantine) (Takoroka: `0ad89df7dd`),
  [MasonAlexandre/Lichii](https://github.com/MasonAlexandre/Lichii) (Mason: `01060f7163`),
  [Alleexxi/Eglantine](https://github.com/Alleexxi/Eglantine) (Mcm190: `7fbe911614`),
  [conongnang/Lichii](https://github.com/conongnang/Lichii) (CheezerWheezer: `d7b86404f2`, from
  CheezerWheezer/Lichii `132cc46c9e`), [kelvenlaw/Eglantine](https://github.com/kelvenlaw/Eglantine)
  (Rhys Denno: `fca82eb4d6`, ported by Zortos in zortos293/Eglantine `168924ad52`) and
  [EISA-IO/Lichii](https://github.com/EISA-IO/Lichii) (EISA-IO: `1f10218dbb`).
- Low-VRAM and integrated-GPU fixes of the fork-scan item 24 (staging buffers that recover from
  OOM, written layers and ASTC array decodes in bounded batches):
  [intellq/Lichii](https://github.com/intellq/Lichii) (Zortos: `61c51d3094`, `a4d4b07622`,
  `ac87f0adab`), [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (marcochiusso-lgtm:
  `068cf489f3`), [marArcz/Lichii](https://github.com/marArcz/Lichii) (marArcz: `9876e4c2f2`) and
  [myshadowww/Lichii](https://github.com/myshadowww/Lichii) (zortos293: `fbac202848`). The staging
  free-and-retry step of `61c51d3094` comes from [Frizti/Fritchii](https://github.com/Frizti/Fritchii)
  `464fbb45bb`.
- Bounded argument copies in the profile select applet:
  [atmanli/Lichii](https://github.com/atmanli/Lichii) (Luke Evanson, GoatTech-42: `c3572f09a`).
- Xenoblade Chronicles 2, Fire Emblem: Fortune's Weave, Yoshi and the Mysterious Book and Wonder
  correctness fixes of the fork-scan item 24 (Ampere lowerings, capture end, cube-array hint,
  feedback-loop key, large buffer cuts, indirect argument retry):
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Zortos: `b268902f42`,
  `455c2b85ad`, `895da3e238`; zortos293: `f71c5ddb73`, from Mason's Lichii work, `6628d0cc52`),
  [Djihads80/Eglantine](https://github.com/Djihads80/Eglantine) (Rhys Denno: `93b4f9a351`),
  [joebenberry-afk/Eglantine](https://github.com/joebenberry-afk/Eglantine) (joebenberry-afk:
  `0daff6322d`, `247a8eaa73`),
  [cridus/Lichii-for-duskbloods-cridus](https://github.com/cridus/Lichii-for-duskbloods-cridus)
  (Kurebayashi: `4d6b865f2a`), [logicdelos/Eglantine](https://github.com/logicdelos/Eglantine)
  (logicdelos: `67cf19a1c2`), [QuincyForbes/Lichii](https://github.com/QuincyForbes/Lichii)
  (Quincy Forbes: `5e77fe37f6`) and [myshadowww/Lichii](https://github.com/myshadowww/Lichii)
  (JohnsGoated: `3bf4580248`, from zortos293/Lichii#1534; myshadowww: `5140c8f25d`).
- Switch 2 Edition boot inputs and misc correctness fixes of the fork-scan item 24 (NUP Switch 2
  Edition upgrade pack RomFS layering, Vulkan discrete GPU pick saved by name, BSD TCP loopback
  sockets and unbound listeners in airplane mode):
  [Schnurzel700/Lichii](https://github.com/Schnurzel700/Lichii) (Janek: `347666841a`),
  [Amnesia1000/Fritchii](https://github.com/Amnesia1000/Fritchii) (Frizti: `574ab9475a`),
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Zortos: `948b6d4e4f`) and
  [OSTADJ2F/Lichii](https://github.com/OSTADJ2F/Lichii) (zortos293: `ecfa1674fe`).
- GPU crash guards and stability fixes of the fork-scan item 24 (float depth SPIR-V type, null
  Vulkan buffer/descriptor/DMA guards, query pool locks and anti-aliasing pass wait, damaged
  pipeline cache catch, null view/subresource and cyclic opaque phi guards, 3D depth target and
  pipeline state guards, retired image retention, descriptor payload worker wait, compute shared
  memory clamp and bounds pass, post-processing uniform buffer usage, complete-read pipeline cache
  saves, screenshot exception guard, real VFS handle detachment and result codes):
  [the-cashman/Lichii](https://github.com/the-cashman/Lichii) (l33tm4st3r: `3048784148`),
  [Amnesia1000/Fritchii](https://github.com/Amnesia1000/Fritchii) (Frizti: `c371cee623`),
  [joebenberry-afk/Eglantine](https://github.com/joebenberry-afk/Eglantine) (joebenberry-afk:
  `4153428041`), [QuincyForbes/Lichii](https://github.com/QuincyForbes/Lichii) (Quincy Forbes:
  `2a798e08d2`, `27f022f1c0`), [ThatGuyMcd/Lichii-TGM](https://github.com/ThatGuyMcd/Lichii-TGM)
  (ThatGuyMcd: `0867817ce3`), [zortos293/Eglantine](https://github.com/zortos293/Eglantine)
  (Zortos: `ae6fff9db8` from nowhere02 #2614, `bce7acdb27` from Mason #2608, `136b9a60d7` with
  conongnang and Frizti #2485, `c3a4f9fba8` #2657, `4ba3257f24` #2420),
  [pavelgajdo/Hokkaido](https://github.com/pavelgajdo/Hokkaido) (DahBard: `e7e33fde54`, from
  Frizti/Fritchii `eef0fd2f7b`), [joske/Lichii](https://github.com/joske/Lichii) (Jos Dehaes:
  `e2ede4c6da`, `c67d2febaa`), [danieljesus/Lichii](https://github.com/danieljesus/Lichii)
  (danieljesus: `4f08998d5c`) and [atmanli/Lichii](https://github.com/atmanli/Lichii) (Luke Evanson,
  GoatTech-42: `8ff810699d`).
- ASTC memory reaping, copy synchronization and BCn quality fixes of the fork-scan item 24
  (transfer access masks in `CopyBufferToImage`, 64 MiB prefix-first transcode reaper and
  `DeviceLocal` staging drain, sticky BC3 alpha addresses, un-inset `bc_encoder` endpoints,
  size-class and in-flight decode image reuse):
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (zortos293, capy-ai[bot]:
  `0835396e2e`), [atmanli/Lichii](https://github.com/atmanli/Lichii) (moonzzeyy: `2600ab3c75`,
  `ee625ef14d`, `2d8a5fed33`), [liubowwen/Lichii](https://github.com/liubowwen/Lichii) (lbw:
  `8e6e2280a2`, twin `2b37484503`),
  [Takoroka/Eglantine](https://github.com/Takoroka/Eglantine) (Takoroka: `2989d5a938`) and
  [Reiixan/Lichii](https://github.com/Reiixan/Lichii) (Hugo: `2fecf9b944`).
- NX2 video decoder and session lifetime fixes of the fork-scan item 24 (RGBA/BGRA output row-pitch
  check, VP9 range encoder carries and frame-gen pacing, Host1x syncpoint mirror order, per-stream
  EOS frame, output-ready wakeup on full input queue, bounded decoder image pools and memory
  extents, in-flight frame write serialization on destroy, guest-closed raw session ref release,
  shared NVDRV `HeapMapper` SMMU lifetime, `FlatAllocator` wrap-around/cursor rollback and
  `nvhost_as_gpu` aligned unmap/unpin ordering):
  [swizardlv/Eglantine](https://github.com/swizardlv/Eglantine) (swizard: `46b4192e23`),
  [javocsoft/Kaichii](https://github.com/javocsoft/Kaichii) (JavocSoft: `489c9aa45f`),
  [Djihads80/Eglantine](https://github.com/Djihads80/Eglantine) (Rhys Denno: `3c1a072b42`),
  [Takoroka/Eglantine](https://github.com/Takoroka/Eglantine) (Takoroka: `989886e33f`),
  [Dranlion/Lichii](https://github.com/Dranlion/Lichii) (pavelgajdo: `f4aa8e2944`),
  [atmanli/Lichii](https://github.com/atmanli/Lichii) (danieljesus: `5b7329ac22`, `c18fc74b14`,
  `deeeb244a3`, `ca82ae5d01`),
  [joebenberry-afk/Eglantine](https://github.com/joebenberry-afk/Eglantine) (joebenberry-afk:
  `9f7a3d7f48`),
  [Amnesia1000/Fritchii](https://github.com/Amnesia1000/Fritchii) (Frizti: `1769f3a272`, port of
  zortos293/Lichii #1218 by Nanoc6 and PantACRO4life) and
  [Hengle/Lichii](https://github.com/Hengle/Lichii) (zortos293, capy-ai[bot]: `328ffe82d7`).
- Kernel shutdown and failed-load fixes of the fork-scan item 24 (Puller semaphore waiter cleanup,
  post-load process registration and linked-only unregister, 30 s emulation stop timeout,
  `FenceManager::StopFenceThread` before derived teardown, `nvhost_ctrl` destructor and
  clear-while-signalling deregistration, shutdown-aware escalated syncpoint waits, `CDmaPusher`
  teardown and stop-aware Control waits, `Host1x::StopDevices` before service/GPU teardown,
  pre-power-off guest suspend request, `AppletManager::DropPendingProcess`, lock-free
  `CloseServices` with refused guest-server retention, and skipping `OnGpuReady` on shader-load
  close):
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (zortos293, capy-ai[bot]:
  `3671cf85f2`; Daniel Jesús Martín Flores: `92b5580bea`, twins `7a86dfd430`, `64c8de5785`,
  `e2966f5f33`),
  [elkarbeenus/LakuenPlay](https://github.com/elkarbeenus/LakuenPlay) (port of
  dscx/Eglantine `eb579d263b` by Dan Chamberlain, capy-ai[bot]: `8c0553a266`),
  [Riddsc/satronho-nx](https://github.com/Riddsc/satronho-nx) (Riddsc: `73180be294`),
  [atmanli/Lichii](https://github.com/atmanli/Lichii) (danieljesus: `391b8e2780`, `0ca3b61ae2`,
  `66ef4a84b0`),
  [danieljesus/Lichii](https://github.com/danieljesus/Lichii) (danieljesus: `3c535ba67f`,
  `17f779c3f2`, `3b02946ffd`),
  [joebenberry-afk/Eglantine](https://github.com/joebenberry-afk/Eglantine) (port of
  zortos293/Lichii #1450 by zortos293: `97228ebb5b`),
  [Hydro74000/Edlws](https://github.com/Hydro74000/Edlws) (Hydro74000: `53ac6f38db`),
  [javocsoft/Kaichii](https://github.com/javocsoft/Kaichii) (JavocSoft: `503bedf36a`) and
  [Diriande/Fritchii](https://github.com/Diriande/Fritchii) (Diriande: `0794dd12e0`).
- Audio stop hangs and settings/cache persistence fixes of the fork-scan item 24 (stop-aware
  `AudioRenderer::Wait`/`Stop` and restart cleanup, `SinkStream::WaitingForSpace` test hook,
  `IOFile::Close` status, `EEXIST`-safe atomic config writes, serialized atomic play-time saves,
  watchdog-guarded stuck-stop exit, `PipelineCache` shutdown serialization drain, 10 GiB
  Mesa/NVIDIA shader disk cache defaults, and crash-safe NUP spill unlinking and cleanup):
  [danieljesus/Lichii](https://github.com/danieljesus/Lichii) (danieljesus: `05370fb4b6`,
  `ba0849b64c`, `dd4b3ffc3c`),
  [myshadowww/Lichii](https://github.com/myshadowww/Lichii) (Zortos: `10695b0822`, port of
  zortos293/Eglantine `269be4bda0` by Pablo, capy-ai[bot]),
  [Hydro74000/Edlws](https://github.com/Hydro74000/Edlws) (Hydro74000: `2781492861`),
  [liomaroliveira/Lichii](https://github.com/liomaroliveira/Lichii) (liomaroliveira:
  `2fb1ba80db`) and
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Zortos: `ccac4aca3a`, port of
  Eglantine-Community/Eglantine `66194ad24c` by kraibse, capy-ai[bot]; twins
  pavelgajdo/Hokkaido `080256ef1e`, kelvenlaw/Eglantine `66194ad24c`).
- Guest-controlled bounds and host guard fixes of the fork-scan item 24 (`MacroMDI` fallback
  bounds, Vulkan Force maximum clocks fallback, Windows Dynarmic JIT commit retry, empty texture
  descriptor 2D normalization with `CACHE_VERSION` bump, descriptor table register-field limit
  and image/sampler lookup bounds, NVDEC submit Host1x fd / input size / syncpoint ID / fence
  threshold bounds, H264 picture index and VP9 bitstream range bounds, Vic chroma / row /
  block-linear swizzle / zero-cleared scratch / `FitBlend` bounds, `InputParcel` read bounds,
  linear unswizzle destination bound and async unswizzle cooldown initialization, software
  keyboard storage read and inline reply text-budget bounds, fatal / MiiEdit / Auth / Cabinet
  struct copy bounds, and NIFM `CreateTemporaryNetworkProfile` buffer validation):
  [fab918/Eglantine](https://github.com/fab918/Eglantine) (Tobim6: `ede972aab5`),
  [Amnesia1000/Fritchii](https://github.com/Amnesia1000/Fritchii) (Frizti: `a813290651`,
  `79db448c45` porting CheezerWheezer/CheezyEmu `ed3246c6f2` by Kaj),
  [myshadowww/Lichii](https://github.com/myshadowww/Lichii) (JohnsGoated: `634f414ede`),
  [dscx/Eglantine](https://github.com/dscx/Eglantine) (Dan Chamberlain: `6e1e55ee32`),
  [Riddsc/satronho-nx](https://github.com/Riddsc/satronho-nx) (Riddsc: `7c51473abf`, twin
  daniel-lynch/Lichii `48cf4fd6fb` by Zortos),
  [danieljesus/Lichii](https://github.com/danieljesus/Lichii) (danieljesus: `c778d4b7fa`,
  `075fc9ac07`, `e72f3e626a`, `d62c892dad`, `72c6484073`, `81b3fa9332` with `d85be79e36`,
  `bb5e695b96`, twin `6e79d12fde`),
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Daniel Jesús Martín Flores:
  `e22a5120e5` #2643 with twin pavelgajdo/Hokkaido `0ab407ae65`, `cea28cc42d` #2633; Zortos:
  `8b84a70d86` #2414 porting azeselh/Dalia `c5acae66ca` with twins pavelgajdo/Hokkaido
  `cbc0654136` and daniel-lynch/Lichii `468b04ff46`, `91d9de62de` #2488 with twins
  puddleglum56/Lichii `7c548fb127`, BuildCraft-Team/lichii-dusk `b79501e74d`, pavelgajdo/Hokkaido
  `107ca6b0a9` and daniel-lynch/Lichii `c1f123d6ff`) and
  [atmanli/Lichii](https://github.com/atmanli/Lichii) (Luke Evanson, GoatTech-42: `6feaf82500`,
  `0dcaa6dbda` with twins `168debaf57` and `427b21fc6e`, `633bc904e3`, `692ca551ea`,
  `ea31b077f1`, `58fde5720b`, `71130c03d8`, `19a2cd430c`, `e4ee7f37a5`, `b7ac0e5b1b`,
  `b032d924d4`).
- JIT and undefined-behaviour fixes of the fork-scan item 24 (unsigned negative `FPToFixed`
  rounding and negative round-up overflow checks, x64 `A64EmitX64::Emit` exception reporting,
  x64 `ExclusiveMonitor` `SpinLock` host-MXCSR pre-initialization, and console-sized NSO
  argument blocks):
  [danieljesus/Lichii](https://github.com/danieljesus/Lichii) (danieljesus: `6387fc331d`,
  `553622b664`, `81c7b958a2`) and
  [JuliusBairaktaris/Lichii](https://github.com/JuliusBairaktaris/Lichii) (Julius Bairaktaris:
  `86ca531f85`, `043a83d7d2`).
- Present lifetime and window filter fixes of the fork-scan item 24 (FSR RCAS border tap clamp and
  shader rebuild dependencies, separable Lanczos-3 present filter, SMAA zero-edge output without
  discard, hidden-window frame ticks with GPU backpressure, and bounded `vkAcquireNextImageKHR`
  timeout, surface-extent recreation, device-loss reporting and present wait watchdog):
  [HypeLP/Lichii9070XT-Tests](https://github.com/HypeLP/Lichii9070XT-Tests) (HypeLP: `aa62f52ce1`),
  [JalenJaceX2/duckbuds](https://github.com/JalenJaceX2/duckbuds) (JalenJaceX2: `f9434ef76e`),
  [atmanli/Lichii](https://github.com/atmanli/Lichii) (atmanli: `dc5f24f3e8`),
  [joebenberry-afk/Eglantine](https://github.com/joebenberry-afk/Eglantine) (`5efbffbe5e`,
  `45ed94b195`, twins `dba7a76da7`, `3f2ba99b9d` by logicdelos) and
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Zortos, capy-ai[bot]:
  `3b9dd83337`, twin `eb1a88c658` in OSTADJ2F/Lichii).
- Frontend crash and data-loss fixes of the fork-scan item 24 (atomic `profiles.dat` replacement
  and unreadable-file protection, full-disk FS write/resize/create/rename error reporting,
  non-destructive mod folder naming and mod-install exception reporting, non-throwing data-dialog
  and firmware temp helpers, Album PNG screenshot decoding and leak fix, UTF-8 input profile paths,
  and `HAS_NCE`-guarded CPU backend listing):
  [DuskDarf1/Lichii](https://github.com/DuskDarf1/Lichii) (DuskDarf1: `351642968f`, twin
  `ead06de10d`; `dda0a75eef`),
  [atmanli/Lichii](https://github.com/atmanli/Lichii) (Luke Evanson, GoatTech-42: `54a8242c76`,
  `aadaf443e0`, `c5a32db425`, `025bb00a4b`),
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (Zortos, capy-ai[bot]: `63cde5321e`
  #2498, `be90b497d6` #2662) and
  [Sssnowyyy/Eglantine](https://github.com/Sssnowyyy/Eglantine) (Sssnowyyy: `0413ca25fe`).
- Texture cache, Vulkan, JIT and build fixes and performance changes of the fork-scan item 24,
  phase 1 (2D-engine copies between block-linear 3D surfaces slice by slice, an evicted graphics pipeline's storage buffer
  pointers kept for its next translation, the ZBIC decoder kept out of clang PGO training and use,
  a compute dispatch's barrier recorded in the dispatch's own command, and one cache line per
  processor in the exclusive monitor):
  [liomaroliveira/Lichii](https://github.com/liomaroliveira/Lichii) (cerroverb: `e911b4b29`;
  Liomar Oliveira: `c49d3546c`),
  [elkarbeenus/Lichii_improvments_ram](https://github.com/elkarbeenus/Lichii_improvments_ram)
  (Zortos, capy-ai[bot]: `c3db0ff33`) and
  [zortos293/Eglantine](https://github.com/zortos293/Eglantine) (jpkto: `7fcfb6412`; zortos293,
  capy-ai[bot]: `05ca85f28`).

## License

GPLv3 or any later version, see [LICENSE.txt](LICENSE.txt). Started from
[Eglantine](https://github.com/zortos293/Eglantine), which builds on
[Eden](https://git.eden-emu.dev/eden-emu/eden), yuzu and Sudachi.
