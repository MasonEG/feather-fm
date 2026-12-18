#!/bin/sh
# Builds dist/feather-fm-VERSION-x86_64.AppImage from build-package (run tools/package.sh first).
# Downloads linuxdeploy into build-package/tools on first use. GLib comes from the host system, so
# GIO plugins such as gvfs (network places, trash, mounts) match it.
set -e; umask 022
root=$(cd "$(dirname "$0")/.." && pwd); cd "$root"; b=$root/build-package
[ -x "$b/feather-fm" ] || { echo "Run tools/package.sh first." >&2; exit 1; }
arch=$(uname -m); t=$b/tools; ld=$t/linuxdeploy-$arch.AppImage
if [ ! -x "$ld" ]; then
  mkdir -p "$t"
  curl -fsSL -o "$ld" "https://github.com/linuxdeploy/linuxdeploy/releases/download/continuous/linuxdeploy-$arch.AppImage"
  chmod +x "$ld"
fi
v=$("$b/feather-fm" --version | cut -d' ' -f2); app=$b/AppDir
rm -rf "$app"
cmake --install "$b" --prefix "$app/usr" --component app --strip >/dev/null
mkdir -p dist
cd "$b"
APPIMAGE_EXTRACT_AND_RUN=1 LDAI_OUTPUT="$root/dist/feather-fm-$v-$arch.AppImage" "$ld" --appdir "$app" \
  --desktop-file "$app/usr/share/applications/feather-fm.desktop" \
  --icon-file "$app/usr/share/icons/hicolor/scalable/apps/feather-fm.svg" \
  --exclude-library 'libglib-2.0.so*' --exclude-library 'libgio-2.0.so*' \
  --exclude-library 'libgobject-2.0.so*' --exclude-library 'libgmodule-2.0.so*' \
  --output appimage
rm -rf "$app"
ls -lh "$root/dist/feather-fm-$v-$arch.AppImage"
