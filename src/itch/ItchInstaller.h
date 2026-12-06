#pragma once

#include <json.hpp>
#include <string>

#include "api/EventBus.h"
#include "config/Config.h"
#include "core/Result.h"
#include "downloads/Queue.h"
#include "store/GameStore.h"

namespace mira::itch {

// Installs or updates one itch.io title. Mira picks the build (itch::PlanInstall): one on itch.io
// goes through butlerd's Install.Queue -> Install.Perform, then ItchImporter picks up the cave;
// builds on other sites go through `downloads` into the itch.io folder, and Mira keeps the game's
// record itself (GameStore::SetStoreInstall). Either way a game that isn't a native Linux build
// gets a Wine/Proton prefix.
Result<void> InstallTitle(config::Config& config, store::GameStore& games, api::EventBus& events,
                          downloads::Queue& downloads, const std::string& game_id);

// Where the build InstallTitle would install comes from, without installing it:
// {"from": "itch" | "elsewhere" | "none", "builds": [{"name", "site"}]}, the builds being the
// one butler would get, or every mirror on another site.
Result<nlohmann::json> DescribeInstall(const config::Config& config, const std::string& game_id);

}  // namespace mira::itch
