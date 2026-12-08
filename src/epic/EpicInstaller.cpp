#include "epic/EpicInstaller.h"

#include <algorithm>
#include <fstream>

#include "core/Json.h"
#include "core/Log.h"
#include "core/StoreErrors.h"
#include "core/Strings.h"
#include "epic/EpicImporter.h"
#include "epic/Legendary.h"
#include "library/StoreProgress.h"
#include "runner/RunnerRegistry.h"
#include "runner/Winetricks.h"

namespace mira::epic {
namespace {

// Runs the redistributables legendary lists for the game inside its prefix, once.
void RunPrerequisites(config::Config& config, store::GameStore& games,
                      const std::string& app_name) {
  const std::string id = "epic-" + app_name;
  const auto game = games.Find(id);
  if (!game || game->data_dir.empty() || core::JsonBool(game->runner_config, "epic_prereqs_done"))
    return;
  std::ifstream file(LegendaryConfigDir() / "installed.json");
  const nlohmann::json installed = nlohmann::json::parse(file, nullptr, false);
  if (!installed.is_object() || !installed.contains(app_name)) return;
  const nlohmann::json& info = installed[app_name].value("prereq_info", nlohmann::json::object());
  std::string path = core::JsonString(info, "path");
  if (path.empty()) return;
  std::ranges::replace(path, '\\', '/');
  std::vector<std::string> args = {(std::filesystem::path(game->install_path) / path).string()};
  for (std::string& arg : strings::SplitArgs(core::JsonString(info, "args")))
    args.push_back(std::move(arg));
  const auto ran = runner::RunWine(runner::RunnerRegistry(config), *game, args);
  if (!ran) return log::Warn("{}'s prerequisites didn't run: {}", game->name, ran.error().message);
  if (auto marked =
          games.Update(id, [](model::Game& g) { g.runner_config["epic_prereqs_done"] = true; });
      !marked)
    log::Warn("couldn't note {}'s prerequisites as done: {}", game->name, marked.error().message);
}

}  // namespace

Result<void> InstallTitle(config::Config& config, store::GameStore& games, api::EventBus& events,
                          const std::string& verb, const std::string& app_name) {
  // A leading '-' would be read as an option.
  if (app_name.empty() || app_name.starts_with('-'))
    return Err("invalid_ref", "that isn't an Epic app name");
  library::StoreProgress progress(events, "epic", app_name);
  std::vector<std::string> args = {verb, app_name, "-y"};
  // Without it legendary installs into its own default, ~/Games. An update stays where the game is.
  // By ID, the game's own folder goes inside one named by its app name.
  if (verb == "install") {
    const std::filesystem::path base =
        config::InstallParent(config, config.GetPath("epic.install_root"), app_name);
    args.insert(args.end(), {"--base-path", base.string()});
  }
  if (auto output =
          RunLegendary(config, args, [&progress](std::string_view chunk) { progress.Feed(chunk); });
      !output) {
    if (!Status(config).authenticated) return StoreNotSignedIn("epic", "Epic Games");
    return std::unexpected(output.error());
  }
  // Picks up the new/updated install and provisions a Wine/Proton prefix
  // for it. Also re-syncs the whole catalog as a side effect; harmless, and
  // not worth a narrower "import just this one title" path for what's
  // already a slow, human-triggered operation.
  EpicImporter importer(config, games, events);
  // Installed either way: the next import adds its row.
  const auto imported = importer.Import();
  if (!imported)
    log::Warn("installed, but the Epic import after it failed: {}", imported.error().message);
  if (verb == "update") {
    if (const auto updated =
            games.Update("epic-" + app_name, [](model::Game& g) { g.store_update.clear(); }))
      events.Publish("game.updated", model::ToJson(*updated));
  }
  // Legendary can exit 0 without installing; the import then finds no folder.
  if (imported && verb == "install" && !games.Contains("epic-" + app_name))
    return Err("install_failed", "legendary didn't install " + app_name);
  if (verb == "install") RunPrerequisites(config, games, app_name);
  return {};
}

}  // namespace mira::epic
