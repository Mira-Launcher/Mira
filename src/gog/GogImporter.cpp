#include "gog/GogImporter.h"

#include <algorithm>
#include <json.hpp>
#include <optional>

#include "api/ErrorCodes.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "gog/GameInfo.h"
#include "gog/Gog.h"
#include "library/ImportSummary.h"
#include "library/PrefixNaming.h"
#include "runner/RunnerRegistry.h"

namespace mira::gog {
namespace {
namespace fs = std::filesystem;
using nlohmann::json;

std::filesystem::path InstallRoot(const config::Config& config) {
  return config.GetPath("gog.install_root");
}

// GOG's product id, from the goggame-<id>.info every gogdl install carries.
std::optional<std::string> GogIdIn(const fs::path& dir) {
  if (auto info = ReadGameInfo(dir)) return std::move(info->id);
  return std::nullopt;
}

// The game directory itself when it holds a goggame-*.info; otherwise the single subdirectory of
// install.folder_naming "id"'s <install_root>/<id>/<Title>/ layout, or `dir`.
fs::path ResolveGameDir(const fs::path& dir) {
  if (GogIdIn(dir)) return dir;
  std::error_code ec;
  fs::path only;
  int count = 0;
  for (const fs::path& entry : paths::ListDir(dir)) {
    if (!fs::is_directory(entry, ec)) continue;
    only = entry;
    if (++count > 1) break;
  }
  return count == 1 ? only : dir;
}

}  // namespace

std::filesystem::path FindGameDir(const config::Config& config, const std::string& id) {
  std::error_code ec;
  for (const fs::path& entry : paths::ListDir(InstallRoot(config))) {
    if (!fs::is_directory(entry, ec)) continue;
    const fs::path dir = ResolveGameDir(entry);
    if (GogIdIn(dir) == id) return dir;
  }
  return {};
}

GogImporter::GogImporter(config::Config& config, store::GameStore& games, api::EventBus& events)
    : config_(config), games_(games), events_(events) {}

Result<model::Game> GogImporter::ImportPath(const std::string& id,
                                            const std::filesystem::path& path, bool refresh,
                                            bool* existed) {
  const std::string game_id = "gog-" + id;
  const fs::path game_dir = ResolveGameDir(path);
  if (!library::AdoptGameAt(config_, games_, events_, game_id, game_dir.string()))
    return Err(codes::kGameRunning,
               "the game in that folder is running; it's imported once it stops");
  const auto existing = games_.Find(game_id);
  if (existed != nullptr) *existed = existing.has_value();

  // gogdl's own `import <path>` output only confirms the install and
  // names/points at it -- everything Mira itself owns (id, source, tags,
  // prefix) is set here regardless of what that call returns. Output:
  // {"appName": "...", "title": "...", "tasks": [{"category":
  // "game", "type": "FileTask", "isPrimary": true, "path": "Game.exe"},
  // ...]} -- the primary "game" FileTask's path is the real launch target,
  // no heuristic detection needed the way EpicImporter/ItchImporter use.
  std::string title;
  std::string exe_path;
  // A Linux build has GOG's gameinfo and start.sh where a Windows one has goggame-<id>.info.
  std::error_code linux_ec;
  bool linux_build = fs::is_regular_file(game_dir / "gameinfo", linux_ec) &&
                     fs::is_regular_file(game_dir / "start.sh", linux_ec);
  // Asked again once its program is gone, as an update made outside Mira may rename it.
  std::error_code known_ec;
  const bool known = existing && !existing->exe_path.empty() &&
                     existing->install_path == game_dir.string() &&
                     fs::is_regular_file(game_dir / existing->exe_path, known_ec);
  if (!refresh && known) {
    title = existing->name;
  } else if (const Result<std::string> imported = RunGogdl(config_, {"import", game_dir.string()});
             imported) {
    const json parsed = core::ParseJsonTail(*imported);
    if (!parsed.is_discarded() && parsed.is_object()) {
      title = core::JsonString(parsed, "title");
      if (const std::string platform = core::JsonString(parsed, "platform"); !platform.empty())
        linux_build = platform == "linux";
      for (const json& task : core::JsonArray(parsed, "tasks")) {
        if (core::JsonString(task, "category") == "game" &&
            core::JsonString(task, "type") == "FileTask" && core::JsonBool(task, "isPrimary")) {
          exe_path = core::JsonString(task, "path");
          std::ranges::replace(exe_path, '\\', '/');
          break;
        }
      }
    }
  } else {
    log::Warn("gogdl import at {} failed: {}", game_dir.string(), imported.error().message);
  }

  model::Game game = existing.value_or(model::Game{});
  game.id = game_id;
  game.source = "gog";
  game.source_ref = id;
  // gogdl failing keeps the name it had; the bare GOG id it fell back to is replaced later.
  if (!title.empty() && (!existing || existing->name.empty() || existing->name == id)) {
    game.name = title;
  } else if (game.name.empty()) {
    game.name = id;
  }
  game.install_path = game_dir.string();
  // A program picked by hand stays while it's there; an update that removed it takes GOG's.
  std::error_code exe_ec;
  const bool kept_exe = existing && existing->install_path == game_dir.string() &&
                        !existing->exe_path.empty() && fs::path(existing->exe_path).is_relative() &&
                        fs::is_regular_file(game_dir / existing->exe_path, exe_ec);
  if (!exe_path.empty() && !kept_exe) game.exe_path = exe_path;
  // One set native by hand stays native.
  if (!existing || existing->platform == model::Platform::Unknown)
    game.platform = linux_build ? model::Platform::Native : model::Platform::Windows;
  game.last_error.clear();
  game.updated_at = model::NowSeconds();
  if (!existing) game.created_at = game.updated_at;

  const runner::RunnerRegistry provisioner(config_);
  library::ProvisionOnImport(game, existing, config_, games_, provisioner);

  if (library::Unchanged(existing, game)) return *existing;
  auto result = games_.Merge(existing, game);
  if (!result) return std::unexpected(result.error());

  events_.Publish(existing ? "game.updated" : "game.added", model::ToJson(game));
  return game;
}

Result<library::ImportSummary> GogImporter::Import() {
  library::ImportSummary summary;
  if (!games_.SourceEnabled("gog")) return summary;

  const fs::path root = InstallRoot(config_);
  std::error_code ec;
  if (!fs::is_directory(root, ec)) return summary;  // nothing installed yet is not an error

  for (const fs::path& entry : paths::ListDir(root)) {
    if (!fs::is_directory(entry, ec)) continue;
    // No goggame-*.info yet: gogdl is still downloading it.
    const std::optional<std::string> found = GogIdIn(ResolveGameDir(entry));
    if (!found) continue;
    const std::string& id = *found;
    summary.listed.insert("gog-" + id);

    bool existed = false;
    const Result<model::Game> imported = ImportPath(id, entry, /*refresh=*/false, &existed);
    if (!imported) {
      log::Error("failed to import gog game at {}: {}", entry.string(), imported.error().message);
      continue;
    }
    if (existed) {
      ++summary.updated;
    } else {
      ++summary.added;
      summary.added_games.push_back(*imported);
    }
  }
  summary.lists_installed = true;
  return summary;
}

}  // namespace mira::gog
