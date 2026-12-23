#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "config/Config.h"
#include "core/Command.h"
#include "core/Result.h"
#include "model/Types.h"
#include "store/GameStore.h"

// The client side of streaming: the games of the server named by stream.server, listed and started
// through the Moonlight the user set up and paired. How a stream looks is Moonlight's to set.
namespace mira::stream {

// The `source` of a game that's only on the server; its source_ref is the server's name for it.
inline constexpr std::string_view kSource = "stream";
inline constexpr std::string_view kSetupGuide =
    "https://github.com/moonlight-stream/moonlight-docs/wiki/Setup-Guide";

inline bool OnlyOnServer(const model::Game& game) {
  return game.source == kSource;
}

// What Moonlight says of itself in its settings file, read without starting it.
struct Setup {
  bool installed = false;
  std::vector<std::string> computers;  // paired with it, by name
};
Setup ReadSetup();
// The paired computers in Moonlight's settings file.
std::vector<std::string> PairedComputers(std::string_view settings);

// The app names in what `moonlight list --csv` printed, without the ones Sunshine starts with
// ("Desktop" and such); nullopt when it printed no list.
std::optional<std::vector<std::string>> ParseAppList(std::string_view output);

// What two copies of a game have in common: its name without case, accents, spaces, punctuation or
// marks such as (TM).
std::string TitleKey(std::string_view name);

// Asks the server for its games. Takes a second or so, up to 20 when it's off.
Result<std::vector<std::string>> ListServer(const config::Config& config);

// Plays `app` from the server until the player closes the stream, which quits it there. A lost
// connection leaves it running.
Result<Command> StreamCommand(const config::Config& config, const std::string& app);

// Quits whatever Moonlight has running on the server, as a game a lost connection left there.
Result<void> QuitOnServer(const config::Config& config);

// The server's games as last listed, matched to the library's.
class ServerGames {
 public:
  // The server's name for `game`, or nullopt when the server doesn't have it.
  std::optional<std::string> AppFor(const config::Config& config, const model::Game& game) const;

  // The last list taken; nullopt before the first.
  std::optional<std::vector<std::string>> Listed() const;

  // Whether the server answered when last asked. True until it's asked.
  bool Reachable() const { return reachable_; }
  // Returns whether that changed.
  bool SetReachable(bool reachable) { return reachable_.exchange(reachable) != reachable; }

  struct Changes {
    std::vector<model::Game> added;
    std::vector<std::string> removed;
    std::vector<model::Game> updated;  // took over a server-only copy's tags and playtime
    std::vector<std::string> matched;  // ids of games here the server gained, renamed or lost
  };
  // Takes a new list: each app no game here matches becomes a game of its own (kSource), and one
  // no longer listed, or now matched, goes. `busy` says a game can't be changed now.
  Changes Apply(const config::Config& config, store::GameStore& games,
                const std::vector<std::string>& apps,
                const std::function<bool(const std::string&)>& busy);

 private:
  std::atomic<bool> reachable_ = true;
  mutable std::mutex mutex_;
  std::optional<std::vector<std::string>> listed_;
  std::map<std::string, std::string> apps_;     // TitleKey -> the server's name
  std::map<std::string, std::string> matched_;  // a game here -> the server and its name there
};

}  // namespace mira::stream
