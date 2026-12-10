#pragma once

#include <filesystem>
#include <functional>
#include <json.hpp>
#include <string>
#include <vector>

#include "config/Config.h"
#include "core/Result.h"
#include "system/Packages.h"

// Newer releases of Mira and of what it downloaded: emulators, store tools, umu and runner builds.
namespace mira::updates {

struct Update {
  std::string kind;  // "mira", "emulator", "tool" or "runner"
  std::string id;    // the emulator's id, the store's ("gog"), "umu", or the runner's reference
  std::string name;  // "DuckStation"
  std::string installed = {};  // the tag or version there now
  std::string latest = {};
  std::string newest = {};   // Mira's newest release, when `latest` is a step on the way to it
  std::string url = {};      // Mira's release page
  std::string install = {};  // Mira's: see ClassifyInstall
  std::string release = {};  // a runner's new release, as its download is named
  std::string error = {};    // set when its check failed: then nothing else is known
};

// The release this mirad was built as, and the commit (empty outside a git checkout).
std::string BuiltVersion();
std::string BuiltCommit();

// Asks each source at once; one that can't be reached is left out. `refresh` skips what's cached.
std::vector<Update> FindUpdates(config::Config& config, bool refresh = false);

// One of Mira's releases, and the oldest version it upgrades from directly (empty: any).
struct Release {
  std::string tag;
  std::string upgrades_from = {};
};

// The release Mira at `installed` updates to: the newest that upgrades from it directly, so a copy
// far behind takes as few steps as the releases allow. Empty when none is newer.
std::string NextStep(const std::string& installed, const std::vector<Release>& releases);

// How this copy of Mira updates: "appimage", "deb" or "rpm" by itself, "manual" for a package it
// can't (Arch, rpm-ostree), "none" for a build of the user's own. `succeeds` runs a command.
std::string ClassifyInstall(const std::string& appimage, const std::filesystem::path& exe,
                            system::Family family,
                            const std::function<bool(const std::vector<std::string>&)>& succeeds);

// Downloads and verifies Mira's next release (NextStep), or with `every_commit` the build of main's
// latest commit. An AppImage is swapped in place, for the next start to run; `{"install":
// [argv...]}` is the command that installs a package as root, empty for an AppImage.
Result<nlohmann::json> DownloadMira(
    bool every_commit,
    const std::function<void(int percent, const std::string& message)>& on_progress);

// Removes a package left by DownloadMira, once it's installed or given up on.
void RemoveDownloadedMira();

}  // namespace mira::updates
