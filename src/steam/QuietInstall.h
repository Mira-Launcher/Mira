#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "config/Config.h"
#include "core/Result.h"

namespace mira::steam {

struct InstallLibrary {
  std::filesystem::path path;
  std::int64_t free_bytes = -1;  // -1: unknown
};

// The Steam libraries a game can be installed to, Steam's own first.
std::vector<InstallLibrary> InstallLibraries(const config::Config& config);

// The library the user picked for `appid`'s next install, kept until that install takes it.
void PickLibrary(const std::string& appid, const std::filesystem::path& library);
std::filesystem::path TakePickedLibrary(const std::string& appid);

// Bytes Steam has downloaded of the game, and of how many (-1 when it doesn't say yet).
using SteamProgress = std::function<void(std::int64_t downloaded, std::int64_t total)>;

// Installs `appid` with the account Steam is signed in as, without Steam's install dialog: writes
// its app manifest into `library` and restarts Steam, which then downloads it. Anything that makes
// that unsure (not owned, already known to Steam, a Steam game running, several libraries and none
// picked, no download starting) opens Steam's own install dialog instead, leaving nothing behind.
// With `progress`, follows Steam's download until the game is installed. Returns "quiet" or
// "dialog".
Result<std::string> InstallWithoutDialog(const config::Config& config, const std::string& appid,
                                         const std::filesystem::path& library = {},
                                         const SteamProgress& progress = {});

// Uninstalls Steam games without Steam's prompt: their files, manifests, prefixes, shader caches
// and Workshop items are removed while Steam is closed, in one restart, and Steam is started again
// as it was (not at all when it wasn't running). Steam's own uninstall prompt opens instead when
// closing it isn't safe now. Returns "quiet", or "prompt" when any went to the prompt.
Result<std::string> UninstallWithoutDialog(const config::Config& config,
                                           const std::vector<std::string>& appids);

// Starts Steam again as it was when mirad stopped while Steam was closed for an install, and takes
// the install's manifest back. Run as mirad starts.
void RecoverSteamRestart(const config::Config& config);

}  // namespace mira::steam
