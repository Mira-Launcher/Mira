#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "config/Config.h"
#include "core/Command.h"
#include "core/Result.h"
#include "model/Types.h"
#include "runner/IRunner.h"

namespace mira::runner {

// Collapses builds that are the same runner found more than once, the same
// directory reached through a symlinked search path, or two entries sharing
// a "kind:name" reference, which no client can tell apart. Order is
// preserved and the first occurrence wins. Exposed for its own test; every
// discovery goes through it.
std::vector<model::RunnerBuild> DeduplicateBuilds(std::vector<model::RunnerBuild> builds);

// What "<kind>:auto" picks from `builds` (non-empty): a distro-packaged build
// first, then the preferred download source (GE-Proton, Wine staging-tkg),
// then the newest.
const model::RunnerBuild& PickAuto(const config::Config& config,
                                   const std::vector<model::RunnerBuild>& builds);

// `builds` with Proton before Wine, each kind in the order "auto" prefers (best first). Other
// kinds follow in their own order.
std::vector<model::RunnerBuild> InAutoOrder(const config::Config& config,
                                            std::vector<model::RunnerBuild> builds);

// Owns every IRunner and resolves a "kind:name" reference (name may be
// "auto"/"latest" for the newest discovered build) to a concrete runner +
// build. The one place a game's runner_ref gets turned into actual work.
// Held while something provisions or runs winetricks in a prefix, so two never touch one prefix at
// once.
std::unique_lock<std::mutex> LockPrefix(const std::string& data_dir);

// A game's runner_config key: its pinned build was picked by "auto", not by the user.
inline constexpr const char* kAutoPicked = "auto_picked";

// Orders builds of one kind, newest highest, as "latest" picks.
std::int64_t BuildOrder(const model::RunnerBuild& build);

// Gives `game` the runner ProvisionGame chose for `provisioned`, and whether "auto" chose it, so
// a better fit can move it later.
void TakeRunner(model::Game& game, const model::Game& provisioned);

class RunnerRegistry {
 public:
  explicit RunnerRegistry(config::Config& config);

  std::vector<model::RunnerBuild> DiscoverAll() const;

  // Looks up a runner by kind alone, with no build resolution, for
  // anything that only needs the runner itself (e.g. its SettingsSchema()),
  // not a "kind:name" reference. nullptr if no runner of that kind exists.
  const IRunner* FindByKind(const std::string& kind) const;

  struct Resolved {
    const IRunner* runner;
    std::optional<model::RunnerBuild> build;  // unset for a runner with no builds (native)
  };
  // With `game`, "auto" prefers a build with the game's protonfix, then the Proton Steam picks for
  // it.
  Result<Resolved> Resolve(const std::string& runner_ref, const model::Game* game = nullptr) const;

  // For a game whose pinned build "auto" chose (kAutoPicked), the build "auto" would choose now
  // when that's a better fit for it, as above, or its pinned build was removed; nullopt otherwise.
  std::optional<model::RunnerBuild> BetterAutoPick(const model::Game& game) const;

  // For a "kind:name" whose build isn't installed anymore, the newest installed build of its line
  // (GE-Proton10-9 for GE-Proton10-7: the same name but for the numbers), which runs in its place.
  // Nothing while the build is installed, for "auto"/"latest", or when no build of the line is.
  std::optional<model::RunnerBuild> StandIn(const std::string& runner_ref) const;

  // The installed Proton build another launcher recorded by name ("lutris-GE-Proton8-26",
  // "Proton - GE-Proton9-1"), ignoring case, punctuation and GE-Proton/Proton-GE order, as a
  // "kind:name" reference; empty when none matches.
  std::string RefForRecordedName(std::string_view recorded) const;

  // Turns game.runner_ref into a concrete "kind:name" string, without
  // provisioning anything: empty -> default_runner.<platform>, "auto" ->
  // best available windows runner. Used by launch paths that must not
  // re-run a runner's Provision() (wineboot, prefix init, ...) on every
  // launch the way ProvisionGame does -- only ProvisionGame's own callers
  // (install/scan/confirm) should provision.
  std::string ResolveRef(const model::Game& game) const;

  // Resolves game.runner_ref (or, if unset, default_runner.<platform>),
  // pins the concrete reference onto the returned copy, and provisions it.
  // Can't fail in the Result sense: "no runner found" or "provisioning
  // failed" are both normal outcomes, reflected as not_set_up (failed)
  // with last_error set, same as AutoSetup does for "no executable found".
  // Doesn't persist anything; the caller saves the result via GameStore.
  model::Game ProvisionGame(model::Game game) const;

 private:
  // Discovered builds for one kind, computed once per registry instance.
  const std::vector<model::RunnerBuild>& BuildsFor(const std::string& kind) const;

  config::Config& config_;
  std::map<std::string, std::unique_ptr<IRunner>> runners_;

  mutable std::mutex cache_mutex_;
  mutable std::map<std::string, std::vector<model::RunnerBuild>> cache_;
};

}  // namespace mira::runner
