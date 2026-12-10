#!/usr/bin/env bash
# Keeps the draft release of CMakeLists.txt's version in step with main.
#   claim  (before the build): points the draft at this commit, titles it "(building)" and drops the
#          previous build's packages, so publishing mid-build tags this commit and shows no stale files.
#   upload (after the build): attaches out/'s packages and restores the title.
# Publishing the draft creates the tag; from then on only the build of the tagged commit uploads.
set -euo pipefail

version=$(sed -n 's/^project(.* VERSION \([0-9.]*\)).*/\1/p' CMakeLists.txt)
tag="v$version"
title="Mira $version"
state=$(gh release view "$tag" --json isDraft -q .isDraft 2>/dev/null || echo missing)

if [ "$state" = false ] && [ "$(gh api "repos/$GITHUB_REPOSITORY/commits/$tag" -q .sha)" != "$GITHUB_SHA" ]; then
  echo "$tag is already published"
  exit 0
fi

case ${1:?usage: draft-release.sh claim|upload} in
  claim)
    case $state in
      false) exit 0 ;;  # published on this commit: the upload step fills it
      missing) gh release create "$tag" --draft --target "$GITHUB_SHA" --title "$title (building)" --notes "" ;;
      *)
        gh release edit "$tag" --target "$GITHUB_SHA" --title "$title (building)"
        gh release view "$tag" --json assets -q '.assets[].name' |
          while read -r asset; do gh release delete-asset "$tag" "$asset" --yes; done
        ;;
    esac
    ;;
  upload)
    # The draft may have been published since the claim, so the target only moves on a draft.
    if [ "$state" = false ]; then
      gh release edit "$tag" --title "$title"
    else
      gh release edit "$tag" --target "$GITHUB_SHA" --title "$title"
    fi
    gh release upload "$tag" out/* --clobber

    # The floor (CMakeLists.txt's MIRA_UPGRADES_FROM), hidden in the notes where updates read it.
    floor=$(sed -n 's/^set(MIRA_UPGRADES_FROM \([0-9.]*\)).*/\1/p' CMakeLists.txt)
    notes=$(gh release view "$tag" --json body -q .body | sed '/^<!-- upgrades-from: .* -->$/d')
    gh release edit "$tag" --notes "$(printf '%s\n<!-- upgrades-from: v%s -->' "$notes" "$floor")"

    # An older version's draft that nobody wrote notes for was never going to be released: this one
    # replaces it. A draft with notes is someone's work in progress and stays.
    gh release list --limit 100 --json tagName,isDraft -q '.[] | select(.isDraft) | .tagName' |
      while read -r old; do
        [ "$old" = "$tag" ] && continue
        [ "$(printf '%s\n%s\n' "$old" "$tag" | sort -V | head -n1)" = "$old" ] || continue
        [ -z "$(gh release view "$old" --json body -q .body | sed '/^<!-- upgrades-from: .* -->$/d' | tr -d '[:space:]')" ] || continue
        echo "Removing $old, an older draft with no notes"
        gh release delete "$old" --yes
      done
    ;;
  *) echo "usage: draft-release.sh claim|upload" >&2; exit 2 ;;
esac
