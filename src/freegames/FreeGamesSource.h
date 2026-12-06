#pragma once

#include "library/ILibrarySource.h"

namespace mira::freegames {

// The free games list as a store: each game installs with one click, no account.
class FreeGamesSource : public library::ILibrarySource {
 public:
  FreeGamesSource();

  std::string Name() const override { return "free"; }

  Result<std::vector<library::CatalogEntry>> Catalog(const config::Config& config,
                                                     const store::GameStore& games) const override;

  Result<void> Install(config::Config& config, store::GameStore& games, api::EventBus& events,
                       downloads::Queue& downloads, const std::string& ref) override;

  Result<void> Update(config::Config& config, store::GameStore& games, api::EventBus& events,
                      downloads::Queue& downloads, const std::string& ref) override;
};

}  // namespace mira::freegames
