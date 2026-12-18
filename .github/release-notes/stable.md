## Loquat 3.7.0

- Added `Tools > RomConverto...`, which opens the bundled RomConverto GUI in a separate window.
- RomConverto is now bundled in every release package: Linux x86_64 and aarch64, Windows x86_64, and macOS arm64. It is launched from inside the Loquat package, with no separate install or system-wide lookup.
- Fixed launching RomConverto from the Linux AppImage by clearing the outer AppImage's environment variables before starting the nested one.
- Fixed Linux aarch64 AppImage packaging: the bundled RomConverto no longer mixes architectures in the AppDir, and `appimagetool` now receives the architecture value it recognizes.
- The macOS package includes and code-signs the bundled RomConverto app.
- Build: replaced the obsolete `egrep` in the pre-commit hook with `grep -E`.
