# Bundled RomConverto binaries

These are the prebuilt RomConverto GUI executables that Loquat packages bundle.
`Tools > RomConverto...` launches the copy inside the Loquat package; it never
looks for a system installation.

| File | Platform | SHA-256 |
| --- | --- | --- |
| `rom-converto-gui-linux-x64.AppImage` | Linux x86_64 | `df1c71d2c8da18097ab16c42a3463b39da5114d43b6a527773de8d35906cc552` |
| `rom-converto-gui-linux-arm64.AppImage` | Linux aarch64 | `24d5f6dde922190d43777da1e3ba89b3daa24c3d59e3c0503fbdf4504d463300` |
| `rom-converto-gui-windows-x64.exe` | Windows x86_64 | `62db1d175f1b69e9cd0846a50e97a3bcba8b38045dad0934c5baebd09e8f9917` |
| `rom-converto-gui-macos-arm64.app.zip` | macOS arm64 | `b95b059bf3d8b2b54e34fae89209e8b32fbe2152fa52daaf5c3d768b98ac897a` |

When replacing a binary, keep the filename and update the hash above. The Linux
file is copied into the AppImage as `usr/bin/rom-converto-gui`, the Windows file
as `rom-converto-gui.exe`, and the macOS app as
`Orchid.app/Contents/Resources/tools/rom-converto.app`.
