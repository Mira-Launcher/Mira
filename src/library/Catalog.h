#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "api/EventBus.h"
#include "config/Config.h"
#include "core/Lane.h"
#include "core/Result.h"
#include "store/GameStore.h"

// What you *own* on a storefront, as opposed to what Mira actually tracks.
//
// These are two different things and conflating them was a mistake worth
// spelling out: a tracked game (model::Game, in mira.db) is something Mira
// manages -- installed, provisioned, launchable, with session history. A
// catalog entry is an entitlement: a title the account owns, most of which
// aren't on disk at all. Persisting entitlements as tracked games bloated a
// file the README promises stays hand-editable (120 Epic rows carrying a
// meaningless data_dir/runner_ref/play_seconds each), so they stay out of
// mira.db: cache.db keeps each store's last answer (CatalogCache), and a
// title becomes a real model::Game only once it's installed.
namespace mira::library {

class ILibrarySource;

struct CatalogEntry {
  std::string source;  // "epic" | "steam"
  std::string ref;     // the source's own stable id: Legendary's app_name, Steam's appid
  std::string title;
  bool installed = false;         // already tracked by Mira (GET /v1/games has it)
  std::string game_id;            // the tracked game's id, if installed
  std::int64_t play_seconds = 0;  // as the source reports it; 0 if it doesn't
  bool owned = true;  // false: listed (e.g. from an itch collection) but not installable
  std::string url;    // its page on the store; empty when the store gives none
  // The site its download comes from when its store doesn't host it ("Pixeldrain"); empty when the
  // store does, or for an installed one.
  std::string host;
  std::string category;  // the store's group for it, if it has groups
  std::string version;   // the version the store has now, for a store that offers updates
  bool update = false;   // installed, and the store has a newer version than its .mira-version
};

// The version a store wrote to `install_path`/.mira-version when it installed there; empty if none.
std::string InstalledVersion(const std::string& install_path);

// Steam's store page for an appid.
std::string SteamStorePage(const std::string& appid);
// A game's page on the store it's from: Steam's from its appid, any other from its stored
// listing. Empty when there's none.
std::string StorePage(store::GameStore& games, const model::Game& game);

// GET /v1/library's listing, from each source's list stored in cache.db with `installed` marked
// now. A source with no stored list is asked now and its answer stored; every other one is
// re-checked on `lane` (once at a time per source) between library.catalog_checking and
// library.catalog_checked {source, changed}: always when one source is asked for, and when
// listing every source only for a list over 12 hours old. `fresh` asks every source now instead.
// After each check that reached the source, its installed games are checked for updates on `lane`
// (ILibrarySource::CheckUpdates).
class CatalogCache {
 public:
  Result<std::vector<CatalogEntry>> List(const config::Config& config, store::GameStore& games,
                                         api::EventBus& events, Lane& lane,
                                         const std::string& source, bool fresh);
  // A sign-out: a check still fetching that account's list won't store it.
  void SignedOut(const std::string& source);

 private:
  // Asks `source` and stores its answer; null when it couldn't be asked.
  std::optional<bool> Check(const config::Config& config, store::GameStore& games,
                            ILibrarySource& source);

  std::mutex mutex_;
  std::set<std::string> checking_;                    // guarded by mutex_
  std::map<std::string, std::uint64_t> generations_;  // guarded by mutex_, bumped by SignedOut
  std::map<std::string, std::int64_t> failed_at_;     // guarded by mutex_, when a check failed
};

// Marks `entry` as already-tracked if Mira has a game for it. Every
// ILibrarySource::Catalog implementation derives a tracked game's id the
// same way ("<source>-<ref>"), so this is a direct lookup rather than a
// scan -- shared here so each source's Catalog() doesn't reimplement it.
void MarkTracked(const store::GameStore& games, CatalogEntry& entry);

}  // namespace mira::library
