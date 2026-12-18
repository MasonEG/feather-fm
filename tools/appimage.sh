#!/bin/sh
# Builds dist/feather-fm-VERSION-x86_64.AppImage from build-package (run tools/package.sh first).
# Downloads linuxdeploy into build-package/tools on first use. GLib, D-Bus, systemd and their libraries come from
# the host system: GIO plugins such as gvfs must match its GLib, and newer host libraries need newer versions of
# libraries they share with ours than the Ubuntu 22.04 copies we would bundle. libbz2 stays bundled: Fedora names it
# libbz2.so.1, not libbz2.so.1.0.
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
  --exclude-library 'libsystemd.so*' --exclude-library 'libdbus-1.so*' --exclude-library 'libmount.so*' \
  --exclude-library 'libblkid.so*' --exclude-library 'libselinux.so*' --exclude-library 'libpcre2-8.so*' \
  --exclude-library 'libffi.so*' --exclude-library 'libz.so*' --exclude-library 'liblzma.so*' \
  --exclude-library 'libzstd.so*' --exclude-library 'liblz4.so*' \
  --exclude-library 'libgcrypt.so*' --exclude-library 'libgpg-error.so*' --exclude-library 'libcap.so*' \
  --output appimage
rm -rf "$app"
ls -lh "$root/dist/feather-fm-$v-$arch.AppImage"
