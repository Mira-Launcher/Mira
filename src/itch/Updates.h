#pragma once

#include "api/EventBus.h"
#include "config/Config.h"
#include "store/GameStore.h"

namespace mira::itch {

// Sets each installed itch.io game's store_update to its newer build's name, or "" when it's up to
// date, publishing game.updated for each change. Games butler installed are asked of butler
// (CheckUpdate); those Mira downloaded itself (GameStore::StoreInstalls) are compared with the
// builds they came from. A game whose check couldn't be made keeps what it had.
void CheckUpdates(const config::Config& config, store::GameStore& games, api::EventBus& events);

}  // namespace mira::itch
