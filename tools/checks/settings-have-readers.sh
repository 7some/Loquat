#!/bin/sh
# R5: every Settings::Setting member in settings.h / uisettings.h is named somewhere outside the
# settings, config and translation plumbing (and outside src/android). Allowlist entries need a reason.

cd "$(git rev-parse --show-toplevel)" || exit 1

allow='
slow_speed_limit      # read through Settings::SpeedLimit() in settings.cpp, shown in the speed menu
turbo_speed_limit     # read through Settings::SpeedLimit() in settings.cpp, shown in the speed menu
dma_accuracy          # read through Settings::IsDMALevelDefault/Safe() in settings.cpp (dma_pusher.cpp, gpu_split.cpp)
cabinet_applet_mode   # read as name##_applet_mode in ShouldCreateGuestApplet (library_applet_creator.cpp)
error_applet_mode     # see cabinet_applet_mode
mii_edit_applet_mode  # see cabinet_applet_mode
offline_web_applet_mode # see cabinet_applet_mode
photo_viewer_applet_mode # see cabinet_applet_mode
player_select_applet_mode # see cabinet_applet_mode
swkbd_applet_mode     # see cabinet_applet_mode
web_applet_mode       # see cabinet_applet_mode
grid_icon_size        # read through UISettings::GameIconSize() in uisettings.cpp, used by the grid view
carousel_icon_size    # read through UISettings::GameIconSize() in uisettings.cpp, shown by the size slider
'

tmp=$(mktemp -d) || exit 1
trap '[ ! -d "$tmp" ] || rm -r -- "$tmp"' EXIT

git grep -hoE '(Switchable)?Setting<[^;]*>[[:space:]]+[A-Za-z_0-9]+[[:space:]]*\{' \
    -- src/common/settings.h src/qt_common/config/uisettings.h |
    sed -E 's/.*>[[:space:]]+//; s/[[:space:]]*\{$//' | sort -u >"$tmp/declared"

alternatives=$(paste -sd'|' "$tmp/declared")
git grep -hoP "\\b($alternatives)\\b" -- src \
    ':!src/common/settings.*' ':!src/qt_common/config/uisettings.*' \
    ':!src/qt_common/config/shared_translation.*' ':!src/frontend_common/config.*' \
    ':!src/qt_common/config/qt_config.*' ':!src/android' | sort -u >"$tmp/read"

printf '%s\n' "$allow" | sed -E 's/[[:space:]]*#.*//; /^$/d' | sort -u >"$tmp/allowed"
sort -u "$tmp/read" "$tmp/allowed" >"$tmp/ok"

unread=$(comm -23 "$tmp/declared" "$tmp/ok")
if [ -n "$unread" ]; then
    echo "settings-have-readers: settings without a reader outside settings/config/translation:" >&2
    echo "$unread" | sed 's/^/  /' >&2
    echo "Delete them, or add a name with a reason to the allowlist in tools/checks/settings-have-readers.sh." >&2
    exit 1
fi
