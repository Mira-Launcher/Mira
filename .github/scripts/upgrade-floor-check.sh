#!/usr/bin/env bash
# Fails a PR that deletes a migration (a file in src/migrate/) or code marked "Temporary:" without
# raising MIRA_UPGRADES_FROM in CMakeLists.txt, since releases from before it can't upgrade directly.
set -euo pipefail

base=${1:?usage: upgrade-floor-check.sh <base commit>}  # in CI, the PR merge commit's first parent
floor() { git show "$1:CMakeLists.txt" | sed -n 's/^set(MIRA_UPGRADES_FROM \([0-9.]*\)).*/\1/p'; }
[ "$(floor "$base")" != "$(floor HEAD)" ] && exit 0

dropped=$(git diff --diff-filter=D --name-only "$base"...HEAD -- src/migrate)
marked=$(git diff -U0 "$base"...HEAD -- src | grep -E '^-.*Temporary:' || true)
if [ -n "$dropped$marked" ]; then
  echo "::error::This PR removes upgrade code (${dropped:-a Temporary: note}) but keeps MIRA_UPGRADES_FROM at $(floor HEAD). Raise it in CMakeLists.txt to the release that first shipped the replacement."
  exit 1
fi
