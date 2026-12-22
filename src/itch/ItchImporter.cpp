#include "itch/ItchImporter.h"

#include <algorithm>
#include <json.hpp>
#include <map>
#include <set>

#include "core/Json.h"
#include "core/Log.h"
#include "itch/Butlerd.h"
#include "itch/Itch.h"
#include "itch/Updates.h"
#include "library/Detector.h"
#include "library/ImportSummary.h"
#include "runner/RunnerRegistry.h"

namespace mira::itch {
namespace {
using nlohmann::json;

struct Cave {
  std::string cave_id;
  std::string game_id;
  std::string title;
  std::string install_folder;
  bool is_linux_native = false;
};

// Field names confirmed against butlerd's own spec (butlerd/generous/
// spec/butlerd.json in itchio/butler).
std::vector<Cave> ParseCaves(const json& items) {
  std::vector<Cave> out;
  if (!items.is_array()) return out;
  for (const json& item : items) {
    Cave cave;
    cave.cave_id = core::JsonString(item, "id");
    if (cave.cave_id.empty()) continue;

    const json game = item.is_object() && item.contains("game") ? item["game"] : json::object();
    cave.game_id = std::to_string(core::JsonInt(game, "id"));
    cave.title = core::JsonString(game, "title");

    const json install_info = item.contains("installInfo") ? item["installInfo"] : json::object();
    cave.install_folder = core::JsonString(install_info, "installFolder");

    // Upload.platforms.linux is an enum string ("all"/"386"/"amd64") when
    // present, absent otherwise -- not a bool, confirmed against
    // butlerd's own spec (a naive .value<bool>() here throws on a real
    // linux upload).
    const json upload = item.contains("upload") ? item["upload"] : json::object();
    cave.is_linux_native = upload.contains("platforms") && upload["platforms"].is_object() &&
                           upload["platforms"].contains("linux");

    out.push_back(std::move(cave));
  }
  return out;
}

}  // namespace

ItchImporter::ItchImporter(config::Config& config, store::GameStore& games, api::EventBus& events)
    : config_(config), games_(games), events_(events) {}

Result<library::ImportSummary> ItchImporter::Import() {
  library::ImportSummary summary;
  if (!games_.SourceEnabled("itch")) return summary;

  const Result<std::int64_t> profile_id = CurrentProfileId(config_);
  if (!profile_id) return std::unexpected(profile_id.error());

  const Result<std::vector<json>> pages =
      FetchAllPages(config_, "Fetch.Caves", {{"profileId", *profile_id}});
  if (!pages) return std::unexpected(pages.error());

  const std::vector<Cave> caves = ParseCaves(json(*pages));
  const runner::RunnerRegistry provisioner(config_);

  // Each install's row id: the game's row already at its folder keeps its id; the rest take the
  // plain itch-<game> id if it's free, else one named by the cave.
  std::map<std::string, std::string> id_of;  // cave id -> row id
  // A game Mira downloaded itself keeps its row; butler installing it too makes a row of its own.
  std::set<std::string> taken;
  for (const std::string& id : games_.StoreInstalls()) taken.insert(id);
  for (const Cave& cave : caves) {
    const auto at = games_.FindByInstallPath(cave.install_folder);
    if (at && at->source == "itch" && at->source_ref == cave.game_id && !taken.contains(at->id)) {
      id_of[cave.cave_id] = at->id;
      taken.insert(at->id);
    }
  }
  for (const Cave& cave : caves) {
    if (id_of.contains(cave.cave_id)) continue;
    const std::string plain = "itch-" + cave.game_id;
    // A plain row at another install's folder was taken above.
    const bool free = !taken.contains(plain);
    const std::string id = free ? plain : plain + "-" + cave.cave_id;
    id_of[cave.cave_id] = id;
    taken.insert(id);
  }

  for (const Cave& cave : caves) {
    if (cave.game_id.empty() || cave.game_id == "0") continue;
    // A game installed twice has a row per install.
    ImportInstall(summary, provisioner, id_of[cave.cave_id], cave.game_id, cave.title,
                  cave.install_folder, cave.is_linux_native);
  }
  // Those Mira downloaded itself, which butler doesn't know.
  for (const std::string& id : games_.StoreInstalls()) {
    const auto game = games_.Find(id);
    if (!game || game->source != "itch") continue;
    const auto record = games_.StoreInstallOf(id);
    ImportInstall(summary, provisioner, id, game->source_ref, game->name, game->install_path,
                  record && record->value("for_linux", false));
  }
  summary.lists_installed = true;

  CheckUpdates(config_, games_, events_);
  return summary;
}

void ItchImporter::ImportInstall(library::ImportSummary& summary,
                                 const runner::RunnerRegistry& provisioner, const std::string& id,
                                 const std::string& game_id, const std::string& title,
                                 const std::string& install_folder, bool is_linux_native) {
  if (!library::AdoptGameAt(config_, games_, events_, id, install_folder)) return;
  const auto existing = games_.Find(id);

  model::Game game = existing.value_or(model::Game{});
  game.id = id;
  game.source = "itch";
  game.source_ref = game_id;
  if (!existing || game.name.empty())  // a rename stays
    game.name = title.empty() ? game_id : title;
  game.install_path = install_folder;
  if (!existing || existing->platform == model::Platform::Unknown)  // one set by hand stays
    game.platform = is_linux_native ? model::Platform::Native : model::Platform::Windows;
  game.last_error.clear();
  game.updated_at = model::NowSeconds();
  if (!existing) game.created_at = game.updated_at;

  // butlerd's Cave doesn't say which file to run -- reuse Mira's own
  // executable detector against the real install folder, same as a
  // manually-scanned game. Only when exe_path isn't already set, so a
  // user's own correction survives a re-import.
  // A kept one gone from disk (an update renamed it) is looked for again too.
  if (std::error_code ec;
      !game.exe_path.empty() &&
      !std::filesystem::exists(std::filesystem::path(install_folder) / game.exe_path, ec))
    game.exe_path.clear();
  if (game.exe_path.empty() && !install_folder.empty()) {
    const library::Detector::Result detected =
        library::Detector(library::SettingsFromConfig(config_, &games_.Metadata()))
            .Detect(install_folder, game.name);
    if (!detected.candidates.empty()) {
      game.exe_path = detected.candidates.front().rel_path;
      game.candidates = detected.candidates;
      // What it found to run says what it is (a Linux upload can hold a Game.exe).
      if (!existing || existing->platform == model::Platform::Unknown)
        game.platform = detected.candidates.front().kind;
    }
  }
  // An HTML upload names no platform, and its page is what runs.
  if (library::IsWebPage(game.exe_path)) game.platform = model::Platform::Web;
  // A runner of the other kind doesn't run it (one picked before the game was seen as web).
  if (existing && existing->platform != game.platform) {
    game.runner_ref.clear();
    if (game.runner_config.is_object()) game.runner_config.erase(runner::kAutoPicked);
  }

  const bool installer = std::ranges::any_of(game.candidates, [&](const model::Candidate& c) {
    return c.rel_path == game.exe_path && c.is_installer;
  });
  if (game.exe_path.empty()) {
    // Nothing to run (a tabletop game's PDF, an asset pack): left for the user to look at.
    game.status = model::GameStatus::NotSetUp;
    game.setup = model::SetupStep::Failed;
    game.last_error = "There's nothing in it to run. Its files are in its folder.";
  } else if (installer && game.status != model::GameStatus::Ready) {
    // Only a setup program: installed first, like a game found in a folder.
    game.status = model::GameStatus::NotSetUp;
    game.setup = model::SetupStep::Install;
  } else if (model::NeedsRunnerSetup(game.platform)) {
    library::ProvisionOnImport(game, existing, config_, games_, provisioner);
  } else {
    game.status = model::GameStatus::Ready;
  }

  library::SaveImported(summary, events_, games_, existing, game, "itch");
}

}  // namespace mira::itch
