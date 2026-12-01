#!/bin/sh
# Adds NEXUS (this extracted folder) to your applications menu, for your user only: writes
# ~/.local/share/applications/nexus.desktop pointing at this folder. Nothing else is changed.
# Run it again after moving the folder; remove-from-menu: delete that one file.
set -e
here=$(cd "$(dirname "$0")" && pwd)
apps="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$apps"
sed -e "s|^Exec=.*|Exec=\"$here/nexus\" %U|" -e "s|^Icon=.*|Icon=$here/nexus.png|" "$here/nexus.desktop" > "$apps/nexus.desktop"
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$apps" >/dev/null 2>&1 || true
echo "NEXUS is in your applications menu ($apps/nexus.desktop)."
