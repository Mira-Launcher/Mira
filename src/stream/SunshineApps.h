#pragma once

#include <filesystem>
#include <json.hpp>
#include <optional>
#include <string>
#include <vector>

#include "config/Config.h"
#include "core/Result.h"
#include "model/Types.h"
#include "store/MetadataStore.h"

// The server side of streaming: this computer's games, offered to Moonlight through the Sunshine
// the user set up. Mira only keeps its own entries in Sunshine's app list. It never installs,
// pairs, restarts or configures Sunshine.
namespace mira::stream {

// Sunshine's app list: <XDG config>/sunshine/apps.json.
std::filesystem::path SunshineAppsFile();

struct ServedGame {
  std::string id;
  std::string name;
  std::filesystem::path cover;  // a PNG, the only format Sunshine sends; empty for none
};

// `document` (an apps.json) with `games` as its only Mira entries, each running
// `<mira> stream-serve <id>`. Everyone else's entries stay as they are, and so does what the user
// added to one of Mira's: an entry that goes with such an addition moves to `dropped` (by game id),
// and is taken from there when its game is back. nullopt when it isn't an app list.
std::optional<nlohmann::ordered_json> WithGames(nlohmann::ordered_json document,
                                                const std::vector<ServedGame>& games,
                                                const std::string& mira,
                                                nlohmann::ordered_json& dropped);

// Whether `game` can be offered: it runs, isn't an app and isn't hidden.
bool IsServed(const model::Game& game);

// Brings Sunshine's app list in line with `games`, or takes Mira's entries out while
// stream.serve_games is off. Does nothing without an app list, and writes only when it changes: a
// Sunshine that is running reads the file again on the next request. `covers` is a folder of
// Mira's own for the PNG covers and the dropped entries.
Result<void> SyncSunshineApps(const config::Config& config, const store::MetadataStore& cache,
                              const std::vector<model::Game>& games,
                              const std::filesystem::path& covers);

}  // namespace mira::stream
