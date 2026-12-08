#pragma once

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "model/Types.h"

namespace mira::api {
class EventBus;
}
namespace mira::config {
class Config;
}
namespace mira::runner {
class RunnerRegistry;
}
namespace mira::store {
class GameStore;
}

namespace mira::library {

// What importing a store's installed games did.
struct ImportSummary {
  int added = 0;
  int updated = 0;

  // The newly-added games; see ScanSummary::added_games in library/Scanner.h
  // for why a metadata fetch isn't triggered in the importer.
  std::vector<model::Game> added_games;

  // Every game the import listed, by id. When the store gives its whole installed list
  // (`lists_installed`), a game of its left out was uninstalled outside Mira.
  std::set<std::string> listed;
  bool lists_installed = false;
};

// Whether an import found nothing new about `existing`: `game` differs only in updated_at.
bool Unchanged(const std::optional<model::Game>& existing, const model::Game& game);

// Saves an imported game over `existing` and records it as RecordImported does; false once a
// failed save is logged, the game still listed as installed. One unchanged but for updated_at is
// only listed. `what` names it in the log ("epic").
bool SaveImported(ImportSummary& summary, api::EventBus& events, store::GameStore& games,
                  const std::optional<model::Game>& existing, model::Game& game,
                  std::string_view what);

// After a launcher's import (Lutris, Heroic): its games whose folder is gone are marked missing.
// One the launcher dropped while its files stay is left as it is.
void MarkGoneMissing(api::EventBus& events, store::GameStore& games, std::string_view source);

// A store game found at a folder a scan or a manual add already made a game of takes that game
// over: it gets the store's id, keeping its name, tags, play history and settings, so the folder
// isn't listed twice (`from_heroic`: a Heroic game there too). Call before looking the store id up.
// False when the game there can't be taken over yet (it's running): skip the store's game until the
// next import, rather than list the folder twice.
bool AdoptGameAt(const config::Config& config, store::GameStore& games, api::EventBus& events,
                 const std::string& id, const std::string& install_path, bool from_heroic = false);

// Counts a game as added or updated and publishes its event.
void RecordImported(ImportSummary& summary, api::EventBus& events, const model::Game& game,
                    bool existed);

// Provisions a new or failed game's prefix, else marks it Ready.
void ProvisionOnImport(model::Game& game, const std::optional<model::Game>& existing,
                       const config::Config& config, const store::GameStore& games,
                       const runner::RunnerRegistry& provisioner);

// A prefix another launcher named that's gone from disk: Mira makes its own in its place.
void ReplaceLostPrefix(model::Game& game, config::Config& config, const store::GameStore& games);

}  // namespace mira::library
