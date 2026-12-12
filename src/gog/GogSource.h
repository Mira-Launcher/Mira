#pragma once

#include <json.hpp>

#include "library/ILibrarySource.h"

namespace mira::gog {

// Catalog reads GOG's own embed.gog.com API directly (bearer token from
// Gog.h's AccessToken) rather than through gogdl -- gogdl has no
// list-owned-games subcommand of its own (see Gog.h's class comment).
// Install/Update wrap gog::InstallTitle.
class GogSource : public library::ILibrarySource {
 public:
  std::string Name() const override { return "gog"; }
  bool CanPause() const override { return true; }

  Result<std::vector<library::CatalogEntry>> Catalog(const config::Config& config,
                                                     const store::GameStore& games) const override;

  Result<void> Install(config::Config& config, store::GameStore& games, api::EventBus& events,
                       downloads::Queue&, const std::string& ref) override;
  Result<void> Update(config::Config& config, store::GameStore& games, api::EventBus& events,
                      downloads::Queue&, const std::string& ref) override;

  // comet, while `gog.comet` is on for the game.
  Result<library::LaunchExtras> BeforeLaunch(const config::Config& config, const model::Game& game,
                                             bool sign_in) const override;
  std::string SharedProgram() const override { return "comet"; }

  // Each installed game's goggame-<id>.info names the build it is; GOG's build list, the newest.
  void CheckUpdates(const config::Config& config, store::GameStore& games,
                    api::EventBus& events) override;
};

// The newer build GOG lists (content-system's builds, newest first) than `installed`, as
// "<name> <version>", or "" when there's none or `installed` isn't on the main branch, which
// gogdl updates to; a beta's updates aren't told.
std::string NewerBuild(const nlohmann::json& builds, const std::string& installed,
                       const std::string& name);

}  // namespace mira::gog
