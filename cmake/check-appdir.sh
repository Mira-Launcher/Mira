#!/bin/sh
# check-appdir.sh [--repair] <AppDir> <qt lib dir>: fails when a bundled library's build-id no
# longer matches the copy it came from. linuxdeploy-plugin-qt's patchelf can overwrite the start of a
# library while adding its RUNPATH (libleancrypto 1.9), and the loader then fails on it. --repair
# copies the original back instead, for linuxdeploy's own patchelf to tag again when it packs.
set -eu
repair=false
if [ "$1" = --repair ]; then
  repair=true
  shift
fi
appdir=$1
qt_libs=$2
build_id() { readelf -n "$1" 2>/dev/null | sed -n 's/.*Build ID: //p'; }
bad=""
for lib in "$appdir"/usr/lib/*.so*; do
  name=$(basename "$lib")
  for dir in "$qt_libs" /usr/lib /usr/lib64 /usr/lib/x86_64-linux-gnu /lib/x86_64-linux-gnu /usr/local/lib; do
    [ -e "$dir/$name" ] || continue
    want=$(build_id "$dir/$name")
    if [ -n "$want" ] && [ "$want" != "$(build_id "$lib")" ]; then
      if $repair; then
        cp -f "$dir/$name" "$lib"
      else
        bad="$bad $name"
      fi
    fi
    break
  done
done
if [ -n "$bad" ]; then
  echo "patchelf damaged these bundled libraries:$bad" >&2
  echo "Build in the container instead: cmake --build <preset> --target appimage" >&2
  rm -f Mira-x86_64.AppImage
  exit 1
fi
