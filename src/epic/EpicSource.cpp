#include "epic/EpicSource.h"

#include <algorithm>
#include <format>
#include <json.hpp>

#include "config/Resolver.h"
#include "core/Command.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/StoreErrors.h"
#include "epic/EosOverlay.h"
#include "epic/EpicImporter.h"
#include "epic/EpicInstaller.h"
#include "epic/Legendary.h"

namespace mira::epic {
using nlohmann::json;

Result<std::vector<library::CatalogEntry>> EpicSource::Catalog(
    const config::Config& config, const store::GameStore& games) const {
  std::vector<library::CatalogEntry> entries;
  if (!games.SourceEnabled("epic")) return entries;

  const Result<json> listed = RunLegendaryJson(config, {"list"});
  if (!listed) return std::unexpected(listed.error());
  if (!listed->is_array()) return entries;

  for (const json& item : *listed) {
    library::CatalogEntry entry;
    entry.source = "epic";
    entry.ref = core::JsonString(item, "app_name");
    if (entry.ref.empty()) continue;
    // `list --json` calls this "app_title"; `list-installed --json` calls
    // the same thing "title" -- accept either.
    entry.title = core::JsonString(item, "app_title", core::JsonString(item, "title"));
    if (entry.title.empty()) entry.title = entry.ref;
    library::MarkTracked(games, entry);
    entries.push_back(std::move(entry));
  }
  return entries;
}

Result<void> EpicSource::Install(config::Config& config, store::GameStore& games,
                                 api::EventBus& events, downloads::Queue&, const std::string& ref) {
  if (auto ready = CheckReady(config); !ready) return ready;
  return InstallTitle(config, games, events, "install", ref);
}

Result<void> EpicSource::Update(config::Config& config, store::GameStore& games,
                                api::EventBus& events, downloads::Queue&, const std::string& ref) {
  if (auto ready = CheckReady(config); !ready) return ready;
  return InstallTitle(config, games, events, "update", ref);
}

void EpicSource::CheckUpdates(const config::Config& config, store::GameStore& games,
                              api::EventBus& events) {
  if (!games.SourceEnabled("epic") || !CheckReady(config)) return;
  const Result<json> installed = RunLegendaryJson(config, {"list-installed", "--check-updates"});
  if (!installed) {
    log::Warn("couldn't check Epic for updates: {}", installed.error().message);
    return;
  }
  if (!installed->is_array()) return;
  for (const json& entry : *installed) {
    const std::string app = core::JsonString(entry, "app_name");
    const auto game = games.Find("epic-" + app);
    if (app.empty() || !game || core::JsonBool(entry, "is_dlc")) continue;
    const std::string available = core::JsonString(entry, "available_version");
    const std::string update =
        available.empty() || available == core::JsonString(entry, "version") ? "" : available;
    if (game->store_update == update) continue;
    if (const auto changed =
            games.Update(game->id, [&](model::Game& g) { g.store_update = update; }))
      events.Publish("game.updated", model::ToJson(*changed));
  }
}

namespace {

// `legendary launch <app> --json`: the parameters it would start the game with, nothing started.
// Its output holds a live exchange code, so it never goes into an error or a log.
Result<json> LaunchParameters(const config::Config& config, const std::string& app_name,
                              bool offline) {
  const runner::ToolStatus tool = DetectLegendary(config);
  if (!tool.installed) return Err("legendary_missing", "Legendary isn't installed");
  Command command;
  // The update check would fetch Epic's whole asset list first.
  command.argv = {tool.path, "launch", app_name, "--json", "--skip-version-check"};
  if (offline) command.argv.push_back("--offline");
  command.timeout_s = static_cast<int>(config.GetInt("epic.signin_timeout_s"));
  const auto result = runner::RunAndWait(command);
  if (!result) return std::unexpected(result.error());
  if (result->exit_code != 0) {
    return Err("legendary_failed", std::format("legendary launch exited {}", result->exit_code));
  }
  json parsed = core::ParseJsonTail(result->output);
  if (!parsed.is_object())
    return Err("legendary_json_error", "legendary launch gave no parameters");
  return parsed;
}

}  // namespace

Result<library::LaunchExtras> EpicSource::BeforeLaunch(const config::Config& config,
                                                       const model::Game& game,
                                                       bool sign_in) const {
  // It hands the game nothing, so it's set up signed in or not.
  if (game.platform == model::Platform::Windows && !game.data_dir.empty()) {
    const runner::ToolStatus overlay = DetectOverlay(config);
    const bool on = config::Resolver(config, game.overrides).GetBool("epic.eos_overlay");
    // Without Mira's copy, an overlay set up some other way stays.
    if (!on || overlay.installed) {
      if (auto set =
              SetOverlayIn(game.data_dir, on ? std::filesystem::path(overlay.path).parent_path()
                                             : std::filesystem::path());
          !set) {
        log::Warn("couldn't set up the EOS overlay for {}: {}", game.id, set.error().message);
      }
    }
  }
  if (!sign_in || game.source_ref.empty()) return library::LaunchExtras{};
  // Offline or with an expired sign-in, the ids still go in; only the sign-in itself is missing.
  const bool signed_in = Status(config).authenticated;
  if (!signed_in && AccountId().empty()) return StoreNotSignedIn("epic", "Epic Games");
  auto params = LaunchParameters(config, game.source_ref, !signed_in);
  if (!params && signed_in) {
    if (auto offline = LaunchParameters(config, game.source_ref, true)) params = std::move(offline);
  }
  if (!params) return std::unexpected(params.error());
  library::LaunchExtras extras;
  extras.redact = {"-AUTH_PASSWORD="};
  const json egl = params->value("egl_parameters", json::array());
  if (!egl.is_array()) return extras;
  for (const json& value : egl) {
    if (!value.is_string()) continue;
    std::string arg = value.get<std::string>();
    // An ownership token legendary wrote for this launch, read by the game through Wine.
    if (constexpr std::string_view kToken = "-epicovt="; arg.starts_with(kToken)) {
      const std::string file = arg.substr(kToken.size());
      extras.remove_after_exit.emplace_back(file);
      if (game.platform == model::Platform::Windows)
        arg = std::string(kToken) + paths::ZDrivePath(file);
    }
    extras.args.push_back(std::move(arg));
  }
  return extras;
}

}  // namespace mira::epic
