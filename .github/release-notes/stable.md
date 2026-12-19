## Loquat 4.1.0

- Added `Tools > Diagnostics Bundle...`, which exports a zip containing system/GPU info, keys/firmware status, current and recent logs, and redacted configuration.

## Loquat 4.0.0

- Added `All / Switch 1 / Switch 2` tabs above the game list to filter games by console.
- Added a System Status panel in `Help > About` showing firmware, `prod.keys`, and `title.keys` status, missing components, and shortcuts to install keys/firmware or open the keys folder.
- Added the Discord invite link to `Help > About`.
- Added `Tools > RomConverto...`, which opens the bundled RomConverto GUI in a separate window.
- Added `Tools > NXPress...`, which opens the bundled NXPress 1.7.40 app in a separate window.
- Both tools are bundled in every release package: Linux x86_64 and aarch64, Windows x86_64, and macOS arm64. They are launched from inside the Loquat package, with no separate install or system-wide lookup.
- Fixed launching bundled tools from the Linux AppImage by clearing the outer AppImage's environment variables before starting them.
- Fixed Linux aarch64 AppImage packaging: bundled tools no longer mix architectures in the AppDir, and `appimagetool` now receives the architecture value it recognizes.
- The macOS package includes and code-signs both bundled apps.
- Packaged tool binaries are SHA-256 checked during release packaging.
- Build: replaced the obsolete `egrep` in the pre-commit hook with `grep -E`.
