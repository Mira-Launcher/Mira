#!/bin/bash
# Runs CI's checks locally before a push: whole-file format, then the gcc sanitizer build and tests
# (house rules included). build/ci is kept between runs so rebuilds are incremental.
set -euo pipefail
cd "$(dirname "$0")/.."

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
cmake --build build/ci -j"${CMAKE_BUILD_PARALLEL_LEVEL:-6}" --target mira_tests mira_gui_tests mira-run

step "Tests"
tools/run-tests.sh build/ci/mira_tests
QT_QPA_PLATFORM=offscreen ./build/ci/frontend/mira_gui_tests
