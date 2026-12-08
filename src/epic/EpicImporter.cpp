#include "epic/EpicImporter.h"

#include <algorithm>
#include <filesystem>
#include <json.hpp>

#include "core/Json.h"
#include "core/Log.h"
#include "epic/Legendary.h"
#include "epic/Playtime.h"
#include "library/ImportSummary.h"
#include "library/PrefixNaming.h"
#include "runner/RunnerRegistry.h"

namespace mira::epic {
namespace {
using nlohmann::json;

struct InstalledTitle {
  std::string app_name;
  std::string title;
  std::string install_path;
  std::string executable;
  std::string platform;  // Legendary's: "Windows", "Mac" or "Linux"
};

std::vector<InstalledTitle> ParseInstalled(const json& parsed) {
  std::vector<InstalledTitle> out;
  if (!parsed.is_array()) return out;
  for (const auto& entry : parsed) {
    InstalledTitle title;
    title.app_name = core::JsonString(entry, "app_name");
    // DLC shares its game's folder; a Mac build can't run here.
    if (title.app_name.empty() || core::JsonBool(entry, "is_dlc") ||
        core::JsonString(entry, "platform") == "Mac")
      continue;
    title.title = core::JsonString(entry, "title");
    title.install_path = core::JsonString(entry, "install_path");
    // Legendary keeps a removed game's entry.
    std::error_code ec;
    if (!std::filesystem::is_directory(title.install_path, ec)) continue;
    title.executable = core::JsonString(entry, "executable");
    title.platform = core::JsonString(entry, "platform");
    out.push_back(std::move(title));
  }
  return out;
}

}  // namespace

EpicImporter::EpicImporter(config::Config& config, store::GameStore& games, api::EventBus& events)
    : config_(config), games_(games), events_(events) {}

Result<library::ImportSummary> EpicImporter::Import() {
  library::ImportSummary summary;
  if (!games_.SourceEnabled("epic")) return summary;

  const Result<json> installed_json = RunLegendaryJson(config_, {"list-installed"});
  if (!installed_json) return std::unexpected(installed_json.error());

  const runner::RunnerRegistry provisioner(config_);
  const auto epic_playtime =
      config_.GetBool("epic.sync_playtime") ? Playtime(config_) : std::optional<AccountPlaytime>();

  for (const InstalledTitle& title : ParseInstalled(*installed_json)) {
    const std::string id = "epic-" + title.app_name;
    if (!library::AdoptGameAt(config_, games_, events_, id, title.install_path,
                              /*from_heroic=*/true))
      continue;
    const auto existing = games_.Find(id);
    // Preserve anything the user already configured across a re-import,
    // only the fields Legendary itself owns get overwritten, same contract
    // as SteamScanner::Scan/LutrisImporter::Import.
    model::Game game = existing.value_or(model::Game{});
    game.id = id;
    game.source = "epic";
    game.source_ref = title.app_name;
    if (!existing || game.name.empty())
      game.name = title.title.empty() ? title.app_name : title.title;
    game.install_path = title.install_path;
    // Keep a picked exe while it still exists, as LutrisImporter does.
    std::error_code ec;
    const bool own_exe =
        existing && !existing->exe_path.empty() &&
        std::filesystem::exists(std::filesystem::path(title.install_path) / existing->exe_path, ec);
    game.exe_path = own_exe ? existing->exe_path : title.executable;
    // One set native by hand stays native.
    if (!existing || existing->platform == model::Platform::Unknown)
      game.platform =
          title.platform == "Linux" ? model::Platform::Native : model::Platform::Windows;
    game.last_error.clear();
    game.updated_at = model::NowSeconds();
    if (!existing) game.created_at = game.updated_at;

    // Legendary makes no prefix of its own. Provisioned on first sight or
    // after a failed attempt, not on every re-import.
    library::ProvisionOnImport(game, existing, config_, games_, provisioner);

    if (library::Unchanged(existing, game)) {
      game = *existing;
    } else if (auto result = games_.Merge(existing, game); !result) {
      log::Error("failed to save epic game {}: {}", id, result.error().message);
      summary.listed.insert(id);  // still installed, only not saved
      continue;
    }
    // A game Epic doesn't list was never played through it: its total is 0. One that was listed
    // before keeps its baseline instead, so its total isn't counted again when it returns.
    if (epic_playtime) {
      const auto it = epic_playtime->seconds.find(title.app_name);
      const bool listed = it != epic_playtime->seconds.end();
      if (listed || !SameAccount(games_.StorePlaytimeOf(id), epic_playtime->account))
        TakePlaytime(games_, id, epic_playtime->account, listed ? it->second : 0);
      SendPlaytime(config_, games_, id);                      // what an earlier send couldn't
      if (const auto fresh = games_.Find(id)) game = *fresh;  // announced with its playtime
    }
    if (library::Unchanged(existing, game)) {
      summary.listed.insert(id);  // nothing new to announce
      continue;
    }
    library::RecordImported(summary, events_, game, existing.has_value());
  }

  // Titles the account owns but hasn't installed are deliberately NOT
  // upserted here: an entitlement isn't a tracked game, and persisting all
  // of them turned games.toml into 120 rows of placeholders carrying a
  // meaningless data_dir/runner_ref/play_seconds each. GET /v1/library lists
  // them instead; see library::CatalogCache.
  summary.lists_installed = true;
  return summary;
}

}  // namespace mira::epic
