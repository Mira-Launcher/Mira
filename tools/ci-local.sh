#!/bin/bash
# Runs CI's checks locally before a push: whole-file format, the gcc sanitizer build and tests
# (house rules included), and a benchmark against a base. In sequence, since two heavy builds
# can fill 16 GB.
#
#   tools/ci-local.sh [--base origin/main] [--no-bench]
#
# build/ci is kept between runs so rebuilds are incremental.
set -euo pipefail
cd "$(dirname "$0")/.."

base=origin/main
bench=1
while [ $# -gt 0 ]; do
  case $1 in
    --base) base=$2; shift 2 ;;
    --no-bench) bench=0; shift ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

step() { printf '\n== %s\n' "$*"; }

step "Format (whole files, as CI checks)"
want=$(sed -n 's/^ *CLANG_FORMAT_VERSION: *//p' .github/workflows/ci.yml)
have=$(clang-format --version | grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | head -1)
[ "$want" = "$have" ] || echo "warning: CI pins clang-format $want, this is $have" >&2
git ls-files -z '*.cpp' '*.h' '*.hpp' '*.cc' | xargs -0 clang-format --dry-run -Werror

# CI's compiler: newer gcc keeps a range-for's temporaries alive and hides bugs gcc-14 shows.
cc=$(sed -n 's/^ *CC: *//p' .github/workflows/ci.yml | head -1)
cxx=$(sed -n 's/^ *CXX: *//p' .github/workflows/ci.yml | head -1)
command -v "$cxx" >/dev/null || { echo "$cxx (CI's compiler) is missing; not falling back" >&2; exit 1; }
if [ -f build/ci/CMakeCache.txt ] && ! grep -q "CMAKE_CXX_COMPILER:.*$cxx" build/ci/CMakeCache.txt; then
  rm -rf build/ci  # CMake won't switch compilers in place
fi

step "Sanitizer build with $cxx"
cmake -B build/ci -G Ninja -DCMAKE_BUILD_TYPE=Debug -DMIRA_GLIBC_COMPAT=OFF -DMIRA_ASAN=ON \
  -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" >/dev/null
cmake --build build/ci -j6 --target mira_tests mira_gui_tests mira-run

step "Tests"
./build/ci/mira_tests
QT_QPA_PLATFORM=offscreen ./build/ci/frontend/mira_gui_tests

if [ "$bench" = 1 ]; then
  step "Benchmark against $base"
  env -u DBUS_SESSION_BUS_ADDRESS -u DISPLAY -u WAYLAND_DISPLAY unshare -rn \
    env MIRA_BENCH_NATIVE=1 tools/bench/run.sh "$base" 3 1
  ls -t build/bench/out/*.md | head -1
fi
