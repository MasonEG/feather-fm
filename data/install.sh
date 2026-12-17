#!/bin/sh
# Installs feather-fm for the current user without root. Usage: install.sh [--uninstall] [PREFIX]   (default PREFIX: ~/.local)
set -e
remove=; [ "$1" = --uninstall ] && { remove=1; shift; }
prefix=${1:-$HOME/.local}; here=$(cd "$(dirname "$0")" && pwd)
case $prefix in /*) ;; *) prefix=$PWD/$prefix ;; esac
app=$prefix/share/applications/feather-fm.desktop
icon=$prefix/share/icons/hicolor/scalable/apps/feather-fm.svg
doc=$prefix/share/doc/feather-fm
if [ "$remove" ]; then
  rm -f "$prefix/bin/feather-fm" "$app" "$icon"; rm -rf "$doc"
  echo "Removed. Your settings in ~/.config/feather-fm were kept."
  exit 0
fi
mkdir -p "$prefix/bin" "${app%/*}" "${icon%/*}" "$doc"
install -m 755 "$here/bin/feather-fm" "$prefix/bin/feather-fm"
quoted=$(printf '%s' "$prefix/bin/feather-fm" | sed 's/[&|\\]/\\&/g')
sed "s|^Exec=feather-fm|Exec=\"$quoted\"|" "$here/share/applications/feather-fm.desktop" > "$app"
cp "$here/share/icons/hicolor/scalable/apps/feather-fm.svg" "$icon"
cp "$here"/share/doc/feather-fm/* "$doc/"
command -v update-desktop-database >/dev/null && update-desktop-database "${app%/*}" 2>/dev/null || true
echo "Installed $prefix/bin/feather-fm"
case ":$PATH:" in *":$prefix/bin:"*) ;; *) echo "Note: $prefix/bin is not in your PATH." ;; esac
