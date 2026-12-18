#!/bin/sh
# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

set -eu

build_dir=${1:?Usage: package.sh BUILD_DIR OUTPUT.zip}
output=${2:?Usage: package.sh BUILD_DIR OUTPUT.zip}
source_dir=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT HUP INT TERM

nxpress_zip=${NXPRESS_APP_ZIP:-"$source_dir/.github/tools/nxpress-macos-arm64.app.zip"}
printf '%s  %s\n' \
    'c331df281f1611e0f63344ec46301751b75ba6fbe36f42dfaccca994d3aff26a' \
    "$nxpress_zip" | shasum -a 256 -c -

app="$stage/orchid.app"
ditto "$build_dir/bin/orchid.app" "$app"
rm -f "$app/Contents/MacOS/nx2_switches.txt"
cp "$build_dir/bin/eden-cli" "$app/Contents/MacOS/eden-cli"
cp "$source_dir/dist/macos/orchid.entitlements" "$app/Contents/Resources/"
mkdir -p "$app/Contents/Resources/licenses"
cp -R "$source_dir/dist/licenses/." "$app/Contents/Resources/licenses/"

romconverto_zip=${ROMCONVERTO_APP_ZIP:-}
if [ -z "$romconverto_zip" ]; then
    for candidate in         "$source_dir/.github/tools/rom-converto-gui-macos-arm64.app.zip"         "$source_dir/.github/tools/rom-converto-gui-macos-x64.app.zip"         "$source_dir/.github/tools/rom-converto.app.zip"; do
        if [ -f "$candidate" ]; then
            romconverto_zip="$candidate"
            break
        fi
    done
fi
if [ -n "$romconverto_zip" ]; then
    romconverto_tmp="$stage/romconverto"
    mkdir -p "$romconverto_tmp"
    ditto -x -k "$romconverto_zip" "$romconverto_tmp"
    romconverto_app=""
    if [ -d "$romconverto_tmp/rom-converto.app" ]; then
        romconverto_app="$romconverto_tmp/rom-converto.app"
    else
        romconverto_app=$(find "$romconverto_tmp" -maxdepth 2 -name '*.app' | head -n 1 || true)
    fi
    if [ -n "$romconverto_app" ] && [ -d "$romconverto_app" ]; then
        mkdir -p "$app/Contents/Resources/tools"
        ditto "$romconverto_app" "$app/Contents/Resources/tools/rom-converto.app"
    fi
fi

test -s "$app/Contents/Frameworks/libMoltenVK.dylib"

"${QT_ROOT_DIR:?QT_ROOT_DIR must point to the Qt installation}/bin/macdeployqt" "$app" \
    "-executable=$app/Contents/MacOS/eden-cli" -always-overwrite

rm -f "$app/Contents/PlugIns/platforminputcontexts/libqtvirtualkeyboardplugin.dylib"
find "$app/Contents" -type f | while IFS= read -r binary; do
    if ! file -b "$binary" | grep -q 'Mach-O'; then
        continue
    fi
    otool -l "$binary" | awk '/cmd LC_RPATH/ {getline; getline; print $2}' |
        while IFS= read -r rpath; do
            case "$rpath" in
                /opt/homebrew/* | /usr/local/*)
                    install_name_tool -delete_rpath "$rpath" "$binary"
                    ;;
            esac
        done
done
for executable in orchid eden-cli; do
    binary="$app/Contents/MacOS/$executable"
    if ! otool -l "$binary" | awk '/cmd LC_RPATH/ {getline; getline; print $2}' |
        grep -qx '@executable_path/../Frameworks'; then
        install_name_tool -add_rpath @executable_path/../Frameworks "$binary"
    fi
done

find "$app/Contents/Frameworks" "$app/Contents/PlugIns" -type f | while IFS= read -r binary; do
    if file -b "$binary" | grep -q 'Mach-O'; then
        codesign --force --sign - "$binary"
    fi
done
codesign --force --sign - --entitlements "$app/Contents/Resources/orchid.entitlements" \
    "$app/Contents/MacOS/eden-cli"
codesign --force --sign - --entitlements "$app/Contents/Resources/orchid.entitlements" "$app"

# Bundle RomConverto inside the app so Tools > RomConverto... never needs an external install.
romconverto_zip=${ROMCONVERTO_APP_ZIP:-}
if [ -z "$romconverto_zip" ]; then
    for candidate in \
        "$source_dir/.github/tools/rom-converto-gui-macos-arm64.app.zip" \
        "$source_dir/.github/tools/rom-converto.app.zip" \
        "$source_dir/.github/tools/rom-converto-gui-macos-x64.app.zip"
    do
        if [ -f "$candidate" ]; then
            romconverto_zip="$candidate"
            break
        fi
    done
fi
if [ -z "$romconverto_zip" ]; then
    echo "Bundled RomConverto app zip was not found" >&2
    exit 1
fi
romconverto_stage="$stage/romconverto"
mkdir -p "$romconverto_stage"
ditto -x -k "$romconverto_zip" "$romconverto_stage"
romconverto_app=$(find "$romconverto_stage" -maxdepth 2 -type d -name '*.app' -print -quit)
test -n "$romconverto_app"
mkdir -p "$app/Contents/Resources/tools"
rm -rf "$app/Contents/Resources/tools/rom-converto.app"
ditto "$romconverto_app" "$app/Contents/Resources/tools/rom-converto.app"
romconverto_exec=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' \
    "$app/Contents/Resources/tools/rom-converto.app/Contents/Info.plist")
chmod +x "$app/Contents/Resources/tools/rom-converto.app/Contents/MacOS/$romconverto_exec"
codesign --force --sign - --deep "$app/Contents/Resources/tools/rom-converto.app"
codesign --verify --deep --strict "$app/Contents/Resources/tools/rom-converto.app"

nxpress_stage="$stage/nxpress"
mkdir -p "$nxpress_stage"
ditto -x -k "$nxpress_zip" "$nxpress_stage"
nxpress_app=$(find "$nxpress_stage" -maxdepth 2 -type d -name 'NXPress.app' -print -quit)
test -n "$nxpress_app"
mkdir -p "$app/Contents/Resources/tools"
rm -rf "$app/Contents/Resources/tools/NXPress.app"
ditto "$nxpress_app" "$app/Contents/Resources/tools/NXPress.app"
nxpress_exec=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' \
    "$app/Contents/Resources/tools/NXPress.app/Contents/Info.plist")
chmod +x "$app/Contents/Resources/tools/NXPress.app/Contents/MacOS/$nxpress_exec"
codesign --force --sign - --deep "$app/Contents/Resources/tools/NXPress.app"
codesign --verify --deep --strict "$app/Contents/Resources/tools/NXPress.app"
codesign --force --sign - --entitlements "$app/Contents/Resources/orchid.entitlements" "$app"

ditto -c -k --sequesterRsrc --keepParent "$app" "$output"
ditto -x -k "$output" "$stage/unpacked"
app="$stage/unpacked/orchid.app"

plutil -lint "$app/Contents/Info.plist"
test "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$app/Contents/Info.plist")" = orchid
test -s "$app/Contents/Resources/orchid.icns"
for notice in ffmpeg/COPYING.LGPLv2.1 ffmpeg/LICENSE.md dav1d/COPYING README.md; do
    cmp "$source_dir/dist/licenses/$notice" "$app/Contents/Resources/licenses/$notice"
done
test -s "$app/Contents/Resources/nx2_switches.txt"
test -s "$app/Contents/PlugIns/platforms/libqcocoa.dylib"
test -d "$app/Contents/Resources/tools/rom-converto.app"
romconverto_exec=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' \
    "$app/Contents/Resources/tools/rom-converto.app/Contents/Info.plist")
test -x "$app/Contents/Resources/tools/rom-converto.app/Contents/MacOS/$romconverto_exec"
test -d "$app/Contents/Resources/tools/NXPress.app"
nxpress_exec=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' \
    "$app/Contents/Resources/tools/NXPress.app/Contents/Info.plist")
test -x "$app/Contents/Resources/tools/NXPress.app/Contents/MacOS/$nxpress_exec"
codesign --verify --deep --strict --verbose=2 "$app"

find "$app" -type f | grep -v '/Resources/tools/rom-converto.app/' |
    grep -v '/Resources/tools/NXPress.app/' |
    while IFS= read -r binary; do
    if ! file -b "$binary" | grep -q 'Mach-O'; then
        continue
    fi
    lipo "$binary" -verify_arch arm64
    otool -l "$binary" | awk '/cmd LC_RPATH/ {getline; getline; print $2}' |
        while IFS= read -r rpath; do
            case "$rpath" in
                /opt/homebrew/* | /usr/local/*)
                    echo "Unbundled search path in $binary: $rpath" >&2
                    exit 1
                    ;;
            esac
        done
    otool -arch arm64 -L "$binary" | tail -n +2 | awk '{print $1}' | while IFS= read -r dependency; do
        case "$dependency" in
            /System/Library/* | /usr/lib/*) ;;
            @rpath/*) test -e "$app/Contents/Frameworks/${dependency#@rpath/}" ;;
            @loader_path/*) test -e "$(dirname "$binary")/${dependency#@loader_path/}" ;;
            @executable_path/*) test -e "$app/Contents/MacOS/${dependency#@executable_path/}" ;;
            *)
                echo "Unbundled dependency in $binary: $dependency" >&2
                exit 1
                ;;
        esac
    done
done

for executable in orchid eden-cli; do
    codesign --display --entitlements :- "$app/Contents/MacOS/$executable" \
        > "$stage/$executable-entitlements.plist"
    test "$(/usr/libexec/PlistBuddy -c 'Print :com.apple.security.cs.allow-jit' \
        "$stage/$executable-entitlements.plist")" = true
done

python3 - "$app" "$stage" <<'PY'
import ctypes
import os
from pathlib import Path
import subprocess
import sys

app = Path(sys.argv[1])
stage = Path(sys.argv[2])
ctypes.CDLL(str(app / "Contents/Frameworks/libMoltenVK.dylib"))
env = os.environ.copy()
for name in ("QT_PLUGIN_PATH", "QT_QPA_PLATFORM_PLUGIN_PATH", "DYLD_LIBRARY_PATH", "DYLD_FRAMEWORK_PATH"):
    env.pop(name, None)

cli = subprocess.run([str(app / "Contents/MacOS/eden-cli")],
                     capture_output=True, text=True, timeout=30, env=env)
output = cli.stdout + cli.stderr
if cli.returncode != 1 or "No ROM specified" not in output:
    raise SystemExit(f"CLI startup check failed ({cli.returncode}):\n{output}")

with (stage / "gui-startup.log").open("w+") as log:
    gui = subprocess.Popen([str(app / "Contents/MacOS/orchid")],
                           stdout=log, stderr=subprocess.STDOUT, env=env)
    try:
        gui.wait(timeout=10)
        log.seek(0)
        raise SystemExit(f"GUI exited during startup ({gui.returncode}):\n{log.read()}")
    except subprocess.TimeoutExpired:
        pass
    finally:
        gui.terminate()
        try:
            gui.wait(timeout=5)
        except subprocess.TimeoutExpired:
            gui.kill()
            gui.wait()

print("Packaged GUI, CLI, and MoltenVK startup checks passed")
PY
