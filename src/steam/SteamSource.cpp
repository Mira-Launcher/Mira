#include "steam/SteamSource.h"

#include <algorithm>
#include <chrono>
#include <format>

#include "core/Command.h"
#include "runner/Exec.h"
#include "steam/AppCache.h"
#include "steam/QuietInstall.h"
#include "steam/SteamDetector.h"
#include "steam/SteamWebApi.h"

namespace mira::steam {

Result<std::vector<library::CatalogEntry>> SteamSource::Catalog(
    const config::Config& config, const store::GameStore& games) const {
  std::vector<library::CatalogEntry> entries;
  if (!games.SourceEnabled("steam")) return entries;

  std::vector<OwnedGame> owned;
  if (config.GetString("steam.web_api_key").empty()) {
    const auto root = FindSteamRoot(config);
    // An error, not an empty list, so the games listed before stay until Steam is back.
    if (!root)
      return Err("steam_not_found", "Mira couldn't find a Steam installation",
                 "Install Steam, or add a Steam Web API key in Settings.",
                 Fix::Setting("steam.web_api_key"));
    owned = OwnedFromAppCache(*root);
    const auto activity = ReadAppActivity(*root, config.GetString("steam.steamid64"));
    for (OwnedGame& game : owned) {
      if (const auto found = activity.find(game.appid); found != activity.end()) {
        game.play_seconds = found->second.play_seconds;
      }
    }
  } else {
    Result<std::vector<OwnedGame>> listed = ListOwnedGames(config);
    if (!listed) return std::unexpected(listed.error());
    owned = std::move(*listed);
    SortLikeSteam(owned, FindSteamRoot(config));  // the Web API lists them by appid
  }

  for (const OwnedGame& game : owned) {
    library::CatalogEntry entry;
    entry.source = "steam";
    entry.ref = game.appid;
    entry.title = game.name.empty() ? game.appid : game.name;
    entry.play_seconds = game.play_seconds;
    entry.url = library::SteamStorePage(game.appid);
    library::MarkTracked(games, entry);
    entries.push_back(std::move(entry));
  }
  return entries;
}

Result<void> SteamSource::Install(config::Config& config, store::GameStore&, api::EventBus& events,
                                  downloads::Queue&, const std::string& ref) {
  // Steam's download as library.install.progress, its speed smoothed over the last few reads.
  auto last_at = std::chrono::steady_clock::now();
  std::int64_t last_bytes = -1;
  double bps = -1;
  const auto progress = [&](std::int64_t downloaded, std::int64_t total) {
    if (downloaded == last_bytes) return;  // nothing new: no event, and no zero-speed sample
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last_at).count();
    if (last_bytes >= 0 && downloaded >= last_bytes && seconds > 0) {
      const double rate = static_cast<double>(downloaded - last_bytes) / seconds;
      bps = bps < 0 ? rate : 0.7 * bps + 0.3 * rate;
    }
    last_at = now;
    last_bytes = downloaded;
    const bool known = downloaded >= 0 && total > 0;
    events.Publish(
        "library.install.progress",
        {{"source", "steam"},
         {"ref", ref},
         {"progress", known ? std::min(1.0, static_cast<double>(downloaded) / total) : 0.0},
         {"eta", known && bps > 0 && downloaded <= total
                     ? static_cast<std::int64_t>((total - downloaded) / bps)
                     : -1},
         {"bps", bps},
         {"downloaded", downloaded},
         {"total", total}});
  };
  auto done = InstallWithoutDialog(config, ref, TakePickedLibrary(ref), progress);
  if (!done) return std::unexpected(done.error());
  // Steam was closed or its download stalled: Steam finishes it, and Mira stops following.
  if (*done == "handed")
    events.Publish("library.install.handed", {{"source", "steam"}, {"ref", ref}});
  return {};
}

}  // namespace mira::steam
