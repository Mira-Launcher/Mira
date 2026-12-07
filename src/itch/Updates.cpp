#include "itch/Updates.h"

#include <map>
#include <optional>
#include <set>

#include "core/Json.h"
#include "core/Log.h"
#include "downloads/Links.h"
#include "itch/Butlerd.h"
#include "itch/Itch.h"
#include "itch/Uploads.h"

namespace mira::itch {
namespace {
using nlohmann::json;

std::set<std::pair<std::int64_t, std::string>> Builds(const std::vector<Upload>& uploads) {
  std::set<std::pair<std::int64_t, std::string>> out;
  for (const Upload& upload : uploads) out.emplace(upload.id, upload.updated_at);
  return out;
}

// The newer build of a game Mira downloaded from another site, "" when there's none, nullopt when
// itch.io couldn't be asked.
std::optional<std::string> ExternalUpdate(const config::Config& config, std::int64_t profile_id,
                                          const model::Game& game, const json& record) {
  const Result<std::int64_t> number = GameNumber(game.source_ref);
  if (!number) return std::nullopt;
  const Result<InstallPlan> planned = PlanFor(config, *number, /*fresh=*/true);
  if (!planned) return std::nullopt;
  const InstallPlan& plan = *planned;
  if (plan.hosted) return std::nullopt;
  if (plan.external.empty()) return "";  // its builds were taken down: nothing newer to get

  std::set<std::pair<std::int64_t, std::string>> installed;
  for (const json& build : core::JsonArray(record, "builds"))
    installed.emplace(core::JsonInt(build, "id"), core::JsonString(build, "updated_at"));
  if (Builds(plan.external) == installed) return "";

  // A page edited without a new version (a mirror's link renewed) changes the dates too, so the
  // file behind the link decides, where Mira can read it; else the build's name.
  const std::string name = plan.external.front().display_name;
  const json file = core::JsonObject(record, "file");
  const std::optional<std::int64_t> key_id = DownloadKeyId(config, profile_id, *number);
  for (const Upload& upload : plan.external) {
    if (file.empty()) break;
    const Result<std::string> link = ExternalLink(config, upload.id, key_id);
    if (!link || downloads::Classify(*link) == downloads::LinkKind::Torrent) continue;
    const auto resolved = downloads::Resolve(*link);
    if (!resolved || resolved->empty()) continue;
    const std::int64_t size = core::JsonInt(file, "size");
    // A size either side doesn't know (0) can't tell them apart.
    const bool same = resolved->front().name == core::JsonString(file, "name") &&
                      (size == 0 || resolved->front().size == 0 || resolved->front().size == size);
    return same ? "" : name;
  }
  return name != core::JsonString(record, "version") ? name : "";
}

// Each game's newer build by its name, "" when it's up to date; left out when it couldn't be asked.
std::map<std::string, std::string> FindUpdates(const config::Config& config,
                                               const store::GameStore& games,
                                               std::int64_t profile_id) {
  std::map<std::string, std::string> out;
  // butler's copies, by the game Mira has at each one's folder.
  std::map<std::string, std::string> cave_rows;
  if (const Result<std::vector<json>> caves =
          FetchAllPages(config, "Fetch.Caves", {{"profileId", profile_id}})) {
    for (const json& cave : *caves) {
      const auto game = games.FindByInstallPath(
          core::JsonString(core::JsonObject(cave, "installInfo"), "installFolder"));
      if (game && game->source == "itch") cave_rows[core::JsonString(cave, "id")] = game->id;
    }
  }
  if (!cave_rows.empty()) {
    if (const Result<json> checked = Call(config, "CheckUpdate", json::object())) {
      for (const auto& [cave, row] : cave_rows) out[row] = "";
      for (const json& update : core::JsonArray(*checked, "updates")) {
        const auto row = cave_rows.find(core::JsonString(update, "caveId"));
        if (row == cave_rows.end()) continue;
        const json choices = core::JsonArray(update, "choices");
        const std::string name =
            choices.empty()
                ? std::string()
                : core::JsonString(core::JsonObject(choices.front(), "upload"), "displayName");
        out[row->second] = name.empty() ? "New version" : name;
      }
    } else {
      log::Warn("couldn't check itch.io for updates: {}", checked.error().message);
    }
  }
  for (const std::string& id : games.StoreInstalls()) {
    const auto game = games.Find(id);
    const auto record = games.StoreInstallOf(id);
    if (!game || !record) continue;
    if (const auto update = ExternalUpdate(config, profile_id, *game, *record)) out[id] = *update;
  }
  return out;
}

}  // namespace

void CheckUpdates(const config::Config& config, store::GameStore& games, api::EventBus& events) {
  if (!games.SourceEnabled("itch") || !CheckReady(config)) return;
  const Result<std::int64_t> profile_id = CurrentProfileId(config);
  if (!profile_id) return;
  for (const auto& [id, update] : FindUpdates(config, games, *profile_id)) {
    const auto game = games.Find(id);
    if (!game || game->store_update == update) continue;
    if (const auto changed = games.Update(id, [&](model::Game& g) { g.store_update = update; }))
      events.Publish("game.updated", model::ToJson(*changed));
  }
}

}  // namespace mira::itch
