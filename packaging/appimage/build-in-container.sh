#!/bin/sh
# Runs inside the builder image: the source tree is mounted read-only at /src and the
# finished AppImage, .deb and .rpm are copied to /out.
set -eu
BUILD=/tmp/mira-build
# The cache keeps every earlier build's counters; zeroed so `ccache -s` shows this build's hits.
ccache -z >/dev/null
START=$(date +%s)
# CI starts each build dir fresh, so every object passes through ccache and a hit refreshes its
# mtime: this drops only what this build didn't use. A kept local build dir skips that.
evict_unused() {
  [ "${CCACHE_EVICT_UNUSED:-false}" = true ] || return 0
  ccache --evict-older-than "$(($(date +%s) - START + 60))s" >/dev/null
}
cmake -S /src -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=gcc-13 -DCMAKE_CXX_COMPILER=g++-13 \
  -DCMAKE_PREFIX_PATH="$QT_ROOT" -DMIRA_GLIBC_COMPAT=OFF -DMIRA_BUNDLE_CXX_RUNTIME=ON
if [ "${APPIMAGE_ONLY:-false}" = true ]; then
  cmake --build "$BUILD" --target appimage-host
  evict_unused
  ccache -s
  cp "$BUILD"/Mira-x86_64.AppImage /out/
  exit 0
fi
# Packages from earlier versions would otherwise be copied out too.
rm -f "$BUILD"/*.deb "$BUILD"/*.rpm
# Builds the AppImage first, as packages-host depends on it.
cmake --build "$BUILD" --target packages-host
evict_unused
ccache -s
cp "$BUILD"/Mira-x86_64.AppImage "$BUILD"/*.deb "$BUILD"/*.rpm /out/
