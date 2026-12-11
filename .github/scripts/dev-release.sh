#!/usr/bin/env bash
# Keeps the "dev" prerelease on main's latest commit, for Mira's "Update to every commit" setting:
# its packages are this build's, and its notes name the commit, which Mira compares with its own.
# Edited in place rather than made again, so watchers aren't told of a release for every push.
set -euo pipefail
# A PR build reused on main has its own commit built in, which Mira compares with the notes'.
built=${BUILT_SHA:-$GITHUB_SHA}

if ! gh release view dev >/dev/null 2>&1; then
  gh release create dev --prerelease --latest=false --target "$GITHUB_SHA" --title "Mira dev build" \
    --notes "Not a release."
fi
# Notes without a commit while packages change: Mira offers nothing until they're all this build's,
# even if the upload fails or the run is cancelled.
gh release edit dev --notes "Being updated."
git push --force origin "$GITHUB_SHA:refs/tags/dev"
gh release upload dev out/* --clobber
# --clobber only replaces files of the same name, and the packages' names carry the version, so
# the previous version's stay until removed. After the upload, so the release is never empty.
gh release view dev --json assets -q '.assets[].name' |
  while read -r asset; do
    [ -e "out/$asset" ] || gh release delete-asset dev "$asset" --yes
  done
# Last, so Mira only offers the build once its packages are in place.
gh release edit dev --prerelease --latest=false --title "Mira dev build (${built:0:7})" \
  --notes "Built from every change to main, untested. Not a release: Mira offers it only with \"Update to every commit\" on. Commit: $built"
