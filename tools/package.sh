#!/bin/sh
# Builds the packages into dist/: .deb, .rpm (when rpmbuild is installed) and a tarball that needs no root.
# Extra arguments go to cmake. Packages only run on systems with the same or a newer glibc than the build machine.
set -e; umask 022
root=$(cd "$(dirname "$0")/.." && pwd); cd "$root"; b=$root/build-package
[ -f third_party/fltk/CMakeLists.txt ] || tools/setup.sh
cmake -S . -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr -DFEATHER_WAYLAND=ON "$@"
ninja -C "$b"
rm -rf dist; mkdir dist
gen=; command -v dpkg-deb >/dev/null && gen=DEB
command -v rpmbuild >/dev/null && gen=${gen:+$gen;}RPM
[ -z "$gen" ] || (cd "$b" && cpack -G "$gen" -B "$root/dist")
rm -rf dist/_CPack_Packages
v=$("$b/feather-fm" --version | cut -d' ' -f2); name=feather-fm-$v-linux-$(uname -m)
cmake --install "$b" --prefix "$b/$name" --component app --strip >/dev/null
install -m 755 data/install.sh "$b/$name/install.sh"
tar -C "$b" --owner=0 --group=0 -czf "dist/$name.tar.gz" "$name"; rm -rf "${b:?}/$name"
ls -lh dist
