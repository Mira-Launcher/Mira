#pragma once

#include "library/ILibrarySource.h"

namespace mira::itch {

// Catalog via butlerd's Fetch.ProfileOwnedKeys; Install/Update wrap
// itch::InstallTitle.
class ItchSource : public library::ILibrarySource {
 public:
  std::string CancelLoses() const override { return "What it downloaded so far is deleted."; }
  std::string Name() const override { return "itch"; }

  Result<std::vector<library::CatalogEntry>> Catalog(const config::Config& config,
                                                     const store::GameStore& games) const override;

  Result<void> Install(config::Config& config, store::GameStore& games, api::EventBus& events,
                       downloads::Queue& downloads, const std::string& ref) override;
  Result<void> Update(config::Config& config, store::GameStore& games, api::EventBus& events,
                      downloads::Queue& downloads, const std::string& ref) override;
  void CheckUpdates(const config::Config& config, store::GameStore& games,
                    api::EventBus& events) override;
};

}  // namespace mira::itch
