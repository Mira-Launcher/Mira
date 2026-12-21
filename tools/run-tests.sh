#!/bin/bash
# Runs mira_tests with each test file in a process of its own, as many at once as there are cores:
# tools/run-tests.sh <mira_tests> [jobs]. Every process has its own files, HOME and sockets.
set -euo pipefail
bin=$(realpath "$1")
jobs=${2:-$(nproc)}
cd "$(dirname "$0")/.."
logs=$(mktemp -d)
trap 'rm -rf "$logs"' EXIT
export bin logs

run_one() {
  local name; name=$(basename "$1")
  if ! timeout 600 "$bin" --source-file="*/$name" >"$logs/$name" 2>&1; then
    printf '\n== %s failed\n' "$name"
    tail -n 200 "$logs/$name"
    return 1
  fi
}
export -f run_one

# Slowest first, so none of them is left running alone at the end.
slowest=$(printf 'tests/%s_test.cpp\n' cloud_saves itch downloads watcher server)
status=0
{ echo "$slowest"; ls tests/*_test.cpp | grep -vxF "$slowest"; } |
  xargs -P "$jobs" -I{} bash -c 'run_one {}' || status=1

# A file the filter missed would pass by running nothing.
want=$("$bin" --count | sed -n 's/.*filters: *//p')
ran=$(cat "$logs"/* | sed -n 's/^\[doctest\] test cases: *\([0-9]*\) .*/\1/p' | awk '{n += $1} END {print n + 0}')
echo "ran $ran of $want test cases"
[ "$ran" = "$want" ] || status=1
exit $status
