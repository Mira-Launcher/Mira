#include "library/ImportSummary.h"

#include <algorithm>
#include <filesystem>

#include "api/EventBus.h"
#include "core/Log.h"
#include "library/PrefixNaming.h"
#include "runner/RunnerRegistry.h"
#include "saves/Backups.h"

namespace mira::library {

namespace fs = std::filesystem;

void RecordImported(ImportSummary& summary, api::EventBus& events, const model::Game& game,
                    bool existed) {
  summary.listed.insert(game.id);
  if (existed) {
    ++summary.updated;
    events.Publish("game.updated", model::ToJson(game));
  } else {
    ++summary.added;
    summary.added_games.push_back(game);
    events.Publish("game.added", model::ToJson(game));
  }
}

void AdoptGameAt(const config::Config& config, store::GameStore& games, api::EventBus& events,
                 const std::string& id, const std::string& install_path) {
  if (install_path.empty() || games.Contains(id)) return;
  const auto at_path = games.FindByInstallPath(install_path);
  if (!at_path || (at_path->source != "scan" && at_path->source != "manual")) return;
  if (auto done = games.Rekey(at_path->id, id); !done) {
    log::Warn("couldn't merge {} into {}: {}", at_path->id, id, done.error().message);
    return;
  }
  events.Publish("game.removed", {{"id", at_path->id}});
  // Its save backups follow it.
  const fs::path old_backups = saves::GameBackups(config, at_path->id);
  const fs::path new_backups = saves::GameBackups(config, id);
  std::error_code ec;
  if (!old_backups.empty() && !new_backups.empty() && fs::exists(old_backups, ec) &&
      !fs::exists(new_backups, ec))
    fs::rename(old_backups, new_backups, ec);
  if (ec) log::Warn("couldn't move the save backups of {}: {}", at_path->id, ec.message());
}

bool SaveImported(ImportSummary& summary, api::EventBus& events, store::GameStore& games,
                  const std::optional<model::Game>& existing, model::Game& game,
                  std::string_view what) {
  if (auto saved = games.Merge(existing, game); !saved) {
    log::Error("failed to save {} game {}: {}", what, game.id, saved.error().message);
    summary.listed.insert(game.id);  // still installed, only not saved
    return false;
  }
  RecordImported(summary, events, game, existing.has_value());
  return true;
}

void ProvisionOnImport(model::Game& game, const std::optional<model::Game>& existing,
                       const config::Config& config, const store::GameStore& games,
                       const runner::RunnerRegistry& provisioner) {
  if (NeedsProvisioning(existing)) {
    if (game.data_dir.empty()) game.data_dir = PrefixDir(config, games, game).string();
    const model::Game provisioned = provisioner.ProvisionGame(game);
    runner::TakeRunner(game, provisioned);
    game.data_dir = provisioned.data_dir;
    game.status = provisioned.status;
    game.last_error = provisioned.last_error;
  } else {
    game.status = model::GameStatus::Ready;
  }
}

void MarkGoneMissing(api::EventBus& events, store::GameStore& games, std::string_view source) {
  std::vector<std::string> gone;
  for (const model::Game& game : *games.Snapshot()) {
    std::error_code ec;
    if (game.source == source && game.status != model::GameStatus::Missing &&
        !game.install_path.empty() && !fs::exists(game.install_path, ec) && !ec)
      gone.push_back(game.id);
  }
  if (gone.empty()) return;
  auto updated = games.UpdateMany(gone, [](model::Game& game) {
    game.status = model::GameStatus::Missing;
    return true;
  });
  if (!updated)
    return log::Error("couldn't mark {} games missing: {}", source, updated.error().message);
  for (const model::Game& game : *updated) events.Publish("game.updated", model::ToJson(game));
}

}  // namespace mira::library
