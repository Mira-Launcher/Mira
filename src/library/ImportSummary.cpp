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

bool AdoptGameAt(const config::Config& config, store::GameStore& games, api::EventBus& events,
                 const std::string& id, const std::string& install_path, bool from_heroic) {
  if (install_path.empty() || games.Contains(id)) return true;
  const auto at_path = games.FindByInstallPath(install_path);
  const bool adoptable = at_path && (at_path->source == "scan" || at_path->source == "manual" ||
                                     (from_heroic && at_path->source == "heroic"));
  if (!adoptable) return true;
  if (auto done = games.Rekey(at_path->id, id); !done) {
    log::Warn("couldn't merge {} into {}: {}", at_path->id, id, done.error().message);
    return false;
  }
  events.Publish("game.removed", {{"id", at_path->id}});
  // Its save backups follow it, in every folder they were made in.
  if (saves::GameBackups(config, at_path->id).empty() || saves::GameBackups(config, id).empty())
    return true;
  for (const fs::path& root : saves::BackupRoots(config)) {
    std::error_code ec;
    if (!fs::exists(root / at_path->id, ec) || fs::exists(root / id, ec)) continue;
    fs::rename(root / at_path->id, root / id, ec);
    if (ec) log::Warn("couldn't move the save backups of {}: {}", at_path->id, ec.message());
  }
  return true;
}

bool Unchanged(const std::optional<model::Game>& existing, const model::Game& game) {
  if (!existing) return false;
  model::Game same = game;
  same.updated_at = existing->updated_at;
  same.steam_match = existing->steam_match;  // the metadata's, not the library's
  return same == *existing;
}

bool SaveImported(ImportSummary& summary, api::EventBus& events, store::GameStore& games,
                  const std::optional<model::Game>& existing, model::Game& game,
                  std::string_view what) {
  // Nothing new about it: not saved or announced again.
  if (Unchanged(existing, game)) {
    game = *existing;
    summary.listed.insert(game.id);
    return true;
  }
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

void ReplaceLostPrefix(model::Game& game, config::Config& config, const store::GameStore& games) {
  std::error_code ec;
  if (game.data_dir.empty() || std::filesystem::exists(game.data_dir, ec) || ec) return;
  const std::string lost = game.data_dir;
  game.data_dir = PrefixDir(config, games, game).string();
  const model::Game provisioned = runner::RunnerRegistry(config).ProvisionGame(game);
  runner::TakeRunner(game, provisioned);
  game.data_dir = provisioned.data_dir;
  game.status = provisioned.status;
  game.last_error = provisioned.last_error;
  log::Info("{}'s prefix {} is gone, so Mira made one at {}", game.name, lost, game.data_dir);
}

void MarkGoneMissing(api::EventBus& events, store::GameStore& games, std::string_view source) {
  std::vector<std::string> gone;
  const auto library = games.Snapshot();
  for (const model::Game& game : *library) {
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
