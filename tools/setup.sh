#!/bin/sh
# Gets the FLTK version we build against and applies our patches. Safe to run again.
set -e
root=$(cd "$(dirname "$0")/.." && pwd); fltk="$root/third_party/fltk"
[ -d "$fltk/.git" ] || git clone --quiet --depth 1 --branch release-1.4.5 https://github.com/fltk/fltk.git "$fltk"
cd "$fltk"
for p in "$root"/patches/fltk-*.patch; do
  if git apply --reverse --check "$p" 2>/dev/null; then echo "already applied: ${p##*/}"
  else git apply "$p"; echo "applied: ${p##*/}"; fi
done
