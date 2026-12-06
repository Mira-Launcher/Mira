#!/bin/sh
# Runs inside the builder image: the source tree is mounted read-only at /src and the
# finished AppImage, .deb and .rpm are copied to /out.
set -eu
BUILD=/tmp/mira-build
# The cache keeps every earlier build's counters; zeroed so `ccache -s` shows this build's hits.
ccache -z >/dev/null
cmake -S /src -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=gcc-13 -DCMAKE_CXX_COMPILER=g++-13 \
  -DCMAKE_PREFIX_PATH="$QT_ROOT" -DMIRA_GLIBC_COMPAT=OFF -DMIRA_BUNDLE_CXX_RUNTIME=ON
if [ "${APPIMAGE_ONLY:-false}" = true ]; then
  cmake --build "$BUILD" --target appimage-host
  ccache -s
  cp "$BUILD"/Mira-x86_64.AppImage /out/
  exit 0
fi
# Packages from earlier versions would otherwise be copied out too.
rm -f "$BUILD"/*.deb "$BUILD"/*.rpm
# Builds the AppImage first, as packages-host depends on it.
cmake --build "$BUILD" --target packages-host
ccache -s
cp "$BUILD"/Mira-x86_64.AppImage "$BUILD"/*.deb "$BUILD"/*.rpm /out/
