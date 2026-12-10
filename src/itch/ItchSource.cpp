#include "itch/ItchSource.h"

#include <json.hpp>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "core/Json.h"
#include "core/Log.h"
#include "downloads/Links.h"
#include "itch/Butlerd.h"
#include "itch/Itch.h"
#include "itch/ItchInstaller.h"
#include "itch/Updates.h"
#include "itch/Uploads.h"

namespace mira::itch {
using nlohmann::json;

Result<std::vector<library::CatalogEntry>> ItchSource::Catalog(
    const config::Config& config, const store::GameStore& games) const {
  std::vector<library::CatalogEntry> entries;
  if (!games.SourceEnabled("itch")) return entries;

  const Result<std::int64_t> profile_id = CurrentProfileId(config);
  if (!profile_id) return std::unexpected(profile_id.error());

  std::unordered_set<std::int64_t> seen;
  // A page failed to load: the stored rows it would have listed stay.
  bool incomplete = false;
  // `game`: butlerd's Game, which may be empty.
  const auto add_entry = [&](std::int64_t game_id, const json& game, bool owned) {
    if (game_id == 0 || seen.contains(game_id)) return;
    seen.insert(game_id);
    library::CatalogEntry entry;
    entry.source = "itch";
    entry.ref = std::to_string(game_id);
    const std::string title = game.value("title", std::string());
    entry.title = title.empty() ? entry.ref : title;
    entry.owned = owned;
    if (std::string url = game.value("url", std::string()); url.starts_with("https://"))
      entry.url = std::move(url);
    library::MarkTracked(games, entry);
    entries.push_back(std::move(entry));
  };
  // One entry butlerd sent with a null or mistyped field is skipped, not the whole list. `owned`
  // unset: free games are.
  const auto add_item = [&](const json& item, std::optional<bool> owned) {
    try {
      const json game =
          item.contains("game") && item["game"].is_object() ? item["game"] : json::object();
      add_entry(item.value("gameId", game.value("id", std::int64_t{0})), game,
                owned ? *owned : game.value("minPrice", std::int64_t{0}) == 0);
    } catch (const json::exception& e) {
      log::Warn("skipped an itch entry butler sent: {}", e.what());
    }
  };

  // Individually purchased/redeemed titles.
  const Result<std::vector<json>> keys = FetchAllPages(
      config, "Fetch.ProfileOwnedKeys", {{"profileId", *profile_id}, {"fresh", true}});
  if (!keys) return std::unexpected(keys.error());
  // DownloadKey.game is optional per butlerd's own spec -- gameId is the one field that's always
  // there.
  for (const json& key : *keys) add_item(key, true);

  // Bundle ownership is a separate model entirely (confirmed against
  // butlerd's own spec) -- a game bought only as part of a bundle never
  // shows up as a DownloadKey until something "materializes" it (e.g. an
  // install), so the bundles themselves have to be walked too.
  const Result<std::vector<json>> bundle_keys = FetchAllPages(
      config, "Fetch.ProfileOwnedBundles", {{"profileId", *profile_id}, {"fresh", true}});
  if (!bundle_keys) return std::unexpected(bundle_keys.error());

  for (const json& bundle_key : *bundle_keys) {
    const std::int64_t bundle_id = bundle_key.is_object() && bundle_key.contains("bundleId") &&
                                           bundle_key["bundleId"].is_number_integer()
                                       ? bundle_key["bundleId"].get<std::int64_t>()
                                       : 0;
    if (bundle_id == 0) continue;
    const Result<std::vector<json>> bundle_games =
        FetchAllPages(config, "Fetch.BundleGames",
                      {{"profileId", *profile_id}, {"bundleId", bundle_id}, {"fresh", true}});
    if (!bundle_games) {  // one broken bundle shouldn't hide the rest
      incomplete = true;
      continue;
    }
    for (const json& bundle_game : *bundle_games) add_item(bundle_game, true);
  }

  // Your own collections and the ones added by link. A free game (butlerd
  // omits minPrice for those) can be downloaded without a key; a paid one is
  // listed but not owned. Best effort.
  if (const Result<std::vector<ItchCollection>> collections = ListCollections(config);
      !collections) {
    log::Warn("couldn't list itch collections: {}", collections.error().message);
    incomplete = true;
  } else {
    for (const ItchCollection& collection : *collections) {
      const Result<std::vector<json>> collection_games = FetchAllPages(
          config, "Fetch.Collection.Games",
          {{"profileId", *profile_id}, {"collectionId", collection.id}, {"fresh", true}});
      if (!collection_games) {
        incomplete = true;
        continue;
      }
      for (const json& collection_game : *collection_games) add_item(collection_game, std::nullopt);
    }
  }

  // Free games added by their link, which the account doesn't own.
  for (const std::string& added : AccountEntries(config, "itch.games", *profile_id)) {
    std::int64_t id = 0;
    try {
      id = std::stoll(added);
    } catch (...) {
      continue;
    }
    if (const Result<json> fetched = Call(config, "Fetch.Game", {{"gameId", id}, {"fresh", true}});
        fetched && fetched->contains("game") && (*fetched)["game"].is_object()) {
      // Owned while it's free: one added during a sale is paid again once the sale ends.
      add_entry(id, (*fetched)["game"], (*fetched)["game"].value("minPrice", std::int64_t{0}) == 0);
    }
  }

  const std::optional<std::vector<store::MetadataStore::CatalogRow>> stored =
      games.Metadata().ReadCatalog("itch");
  std::unordered_map<std::string, const store::MetadataStore::CatalogRow*> stored_by_ref;
  if (stored)
    for (const auto& row : *stored) stored_by_ref.emplace(row.ref, &row);

  // Where each title not yet installed comes from, when itch.io doesn't host it. A title listed
  // before keeps its answer; butler is only asked about new ones.
  for (library::CatalogEntry& entry : entries) {
    if (entry.installed || !entry.owned) continue;
    // A forwarding host stored before Mira followed them is asked again.
    if (const auto known = stored_by_ref.find(entry.ref);
        known != stored_by_ref.end() && !downloads::IsForwardingHost(known->second->host)) {
      entry.host = known->second->host;
      continue;
    }
    const Result<std::int64_t> game = GameNumber(entry.ref);
    if (!game) continue;
    const Result<InstallPlan> plan = PlanFor(config, *game, /*fresh=*/false);
    if (plan && !plan->hosted && !plan->external.empty())
      entry.host = ExternalSite(config, plan->external.front());
  }

  // The titles a failed page would have listed stay until it loads again.
  if (incomplete && stored) {
    for (const store::MetadataStore::CatalogRow& row : *stored) {
      const Result<std::int64_t> game = GameNumber(row.ref);
      if (!game || seen.contains(*game)) continue;
      library::CatalogEntry entry;
      entry.source = "itch";
      entry.ref = row.ref;
      entry.title = row.title;
      entry.play_seconds = row.play_seconds;
      entry.owned = row.owned;
      entry.url = row.url;
      entry.host = row.host;
      entry.category = row.category;
      entry.version = row.version;
      library::MarkTracked(games, entry);
      entries.push_back(std::move(entry));
    }
  }

  return entries;
}

Result<void> ItchSource::Install(config::Config& config, store::GameStore& games,
                                 api::EventBus& events, downloads::Queue& downloads,
                                 const std::string& ref) {
  return InstallTitle(config, games, events, downloads, ref);
}

Result<void> ItchSource::Update(config::Config& config, store::GameStore& games,
                                api::EventBus& events, downloads::Queue& downloads,
                                const std::string& ref) {
  return InstallTitle(config, games, events, downloads, ref);
}

void ItchSource::CheckUpdates(const config::Config& config, store::GameStore& games,
                              api::EventBus& events) {
  itch::CheckUpdates(config, games, events);
}

}  // namespace mira::itch
