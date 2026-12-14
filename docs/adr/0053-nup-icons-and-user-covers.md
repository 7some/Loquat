# 0053. NUP icons from any package and user-supplied covers

Status: accepted, 2026-12-13.

## Context

Many Switch 2 `.nup` dumps carry no `MetaIcon` (0x0003) in the base package. Some carry it only
in an update package, so `AppLoader_NUP` showed no artwork even though the icon was inside the
file. Others carry none anywhere: the dump tool only copies ExeFS/RomFS trees, and the home-menu
icon lives in a control NCA that was never packed. Loquat cannot reconstruct an image that is
absent from the container, and public title databases index only part of the Switch 2 library.

## Decision

- `AppLoader_NUP` takes the icon from the control package, then the executable package, then the
  first package of the same application (platform nibble ignored), then gives up. Localized icons
  follow the same source.
- `covers/<TITLEID>.<ext>` in the Orchid data directory is read before the embedded icon, so a
  cover can replace wrong or missing artwork for any file type. The path is the `CoversDir`
  `EdenPath`, created with the other data directories.
- The game list context menu offers *Set Cover Image...* (decoded and stored as
  `covers/<TITLEID>.png`), *Remove Cover Image* (falls back to the embedded icon kept in
  `EmbeddedIconRole`), and *Open Covers Folder*. A blank-area menu also opens the folder.
- Cover lookup falls back to the base title ID, so a file named after the application also serves
  programs with a nonzero index.
- `tools/fetch-covers.py` fills the directory from `blawar/titledb`, tinfoil.media and the nlib
  API, scans `.nup` package records and loose `main.npdm` files for title IDs, and falls back to
  the square artwork on Nintendo's store pages for Switch 2 titles that those databases do not
  index. It never translates a `0400...` title ID to its `0100...` Switch 1 counterpart: that ID
  carries the previous generation's box art, which is what a Switch 2 Edition must not show. It
  lists anything still unknown. It is a one-time helper, not part of the emulator, so Loquat has
  no network dependency for artwork.
- Missing artwork still renders the rounded placeholder with the controller glyph.

## Consequences

- Icons stored only in an update now appear without a cover file.
- Titles that no public source carries stay placeholders until the user supplies an image; the
  fetch helper says which ones those are.
- Covers are per title ID, so base games, updates and DLC of one application share the image.
