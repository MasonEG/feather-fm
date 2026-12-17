#!/bin/sh
# Usage: build.sh [BUILD_DIR]   (default: build). Produces BUILD_DIR/shots/shots
set -e
here=$(cd "$(dirname "$0")" && pwd); b=$(cd "${1:-$here/../../build}" && pwd); src=$(cd "$here/../.." && pwd)
ninja -C "$b" feather-fs >/dev/null; mkdir -p "$b/shots"
san=; grep -q 'FEATHER_ASAN:BOOL=ON' "$b/CMakeCache.txt" && san=-fsanitize=address,undefined
# Reuse the exact link line of the app, so the same script works for the Wayland build.
link=$(ninja -C "$b" -t commands feather-fs | tail -1 | sed -n 's/.* -o feather-fs //p' | sed 's/ && :.*//')
g++ -std=c++20 -g $san -Wall -I"$src/third_party/fltk" -I"$b/third_party/fltk" $(pkg-config --cflags gio-unix-2.0) -c "$here/shots.cpp" -o "$b/shots/shots.o"
objs=$(ls "$b"/CMakeFiles/feather-fs.dir/src/ui/*.o | grep -v '/main.cpp.o')
cd "$b"; g++ $san -o shots/shots shots/shots.o $objs -Wl,--wrap=_ZN16Fl_Double_Window4showEv -Wl,--wrap=_ZN2tk6placesEv \
  '-Wl,--wrap=_ZN2tk10disk_spaceERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEESt8functionIFvNS_5SpaceEEE' $link
echo "$b/shots/shots"
