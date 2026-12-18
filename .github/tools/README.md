# Bundled tool binaries

These are the prebuilt tools that Loquat packages bundle. The `Tools` menu
launches the copy inside the Loquat package; it never looks for a system
installation.

## RomConverto

| File | Platform | SHA-256 |
| --- | --- | --- |
| `rom-converto-gui-linux-x64.AppImage` | Linux x86_64 | `df1c71d2c8da18097ab16c42a3463b39da5114d43b6a527773de8d35906cc552` |
| `rom-converto-gui-linux-arm64.AppImage` | Linux aarch64 | `24d5f6dde922190d43777da1e3ba89b3daa24c3d59e3c0503fbdf4504d463300` |
| `rom-converto-gui-windows-x64.exe` | Windows x86_64 | `62db1d175f1b69e9cd0846a50e97a3bcba8b38045dad0934c5baebd09e8f9917` |
| `rom-converto-gui-macos-arm64.app.zip` | macOS arm64 | `b95b059bf3d8b2b54e34fae89209e8b32fbe2152fa52daaf5c3d768b98ac897a` |

The Linux file is copied into the AppImage as `usr/bin/rom-converto-gui`, the
Windows file as `rom-converto-gui.exe`, and the macOS app as
`Orchid.app/Contents/Resources/tools/rom-converto.app`.

## NXPress 1.7.40

| File | Platform | SHA-256 |
| --- | --- | --- |
| `nxpress-linux-x64` | Linux x86_64 | `439988188d3709bda973c68413f16135a961d79c19d1e47ac924f0f089ca4be0` |
| `nxpress-linux-arm64` | Linux aarch64 | `e9e0ca94912feaab85c1a7941e803ed6735bef66eba330390c6f90c1fcb73167` |
| `nxpress-windows-x64.exe` | Windows x86_64 | `fdce61cc2b0efcc4d7971818d6b62283f9062cbcda012cbb0140fc39f645dab3` |
| `nxpress-macos-arm64.app.zip` | macOS arm64 | `c331df281f1611e0f63344ec46301751b75ba6fbe36f42dfaccca994d3aff26a` |

The Linux file is copied as `nxpress`, the Windows file as `nxpress.exe`, and
the macOS app as `Orchid.app/Contents/Resources/tools/NXPress.app`. The Linux
NXPress builds use the host's GTK and WebKit libraries.

When replacing a binary, keep the filename and update the hash above and the
matching hash in `.github/workflows/release-binaries.yml` or
`tools/macos/package.sh`.
