#include "heroic/HeroicImporter.h"

#include <algorithm>
#include <fstream>
#include <json.hpp>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "core/Json.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "library/Detector.h"
#include "library/ImportSummary.h"
#include "library/Relocate.h"
#include "runner/RunnerRegistry.h"

namespace mira::heroic {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

// One installed game, as Heroic's files describe it.
struct Installed {
  std::string store;  // "epic", "gog", "amazon" or "sideload"
  std::string app;    // Heroic's appName
  std::string title;
  fs::path exe = {};     // absolute
  fs::path folder = {};  // the game's folder, holding exe; its own folder when Heroic has none
  std::string args = {};
  bool native = false;
};

// A file Heroic wrote, or a discarded json when it's missing or broken.
json ReadJson(const fs::path& file) {
  std::ifstream in(file);
  if (!in) return json(json::value_t::discarded);
  return json::parse(in, nullptr, /*allow_exceptions=*/false, /*ignore_comments=*/true);
}

// legendaryConfig/legendary/installed.json: {"<app>": {title, install_path, executable, platform,
// is_dlc, launch_parameters}}.
bool ReadEpic(const fs::path& dir, std::vector<Installed>& out, HeroicImportSummary& summary) {
  const json installed = ReadJson(dir / "legendaryConfig" / "legendary" / "installed.json");
  if (!installed.is_object()) return false;
  for (const auto& [app, entry] : installed.items()) {
    if (core::JsonBool(entry, "is_dlc")) continue;
    const std::string platform = core::JsonString(entry, "platform");
    if (platform == "Mac") {
      ++summary.unsupported;
      continue;
    }
    const std::string executable = core::JsonString(entry, "executable");
    const std::string install_path = core::JsonString(entry, "install_path");
    if (executable.empty() || install_path.empty()) {
      ++summary.incomplete;
      continue;
    }
    out.push_back({.store = "epic",
                   .app = app,
                   .title = core::JsonString(entry, "title", app),
                   .exe = fs::path(install_path) / executable,
                   .folder = install_path,
                   .args = core::JsonString(entry, "launch_parameters"),
                   .native = platform == "Linux"});
  }
  return true;
}

// gog_store/installed.json: {"installed": [{appName, install_path, platform, is_dlc}]}, the titles
// in gog_store/library.json, and the program in the game's goggame-<app>.info (start.sh on Linux).
bool ReadGog(const fs::path& dir, std::vector<Installed>& out, HeroicImportSummary& summary) {
  const json installed = ReadJson(dir / "gog_store" / "installed.json");
  if (!installed.is_object() || !installed.contains("installed")) return false;
  std::map<std::string, std::string> titles;
  const json library = ReadJson(dir / "gog_store" / "library.json");
  if (library.is_object() && library.contains("games") && library["games"].is_array()) {
    for (const json& game : library["games"])
      titles[core::JsonString(game, "app_name")] = core::JsonString(game, "title");
  }
  for (const json& entry : installed["installed"]) {
    if (core::JsonBool(entry, "is_dlc")) continue;
    const std::string app = core::JsonString(entry, "appName");
    const fs::path install_path = core::JsonString(entry, "install_path");
    const std::string platform = core::JsonString(entry, "platform");
    if (platform == "osx") {
      ++summary.unsupported;
      continue;
    }
    if (install_path.empty()) {
      ++summary.incomplete;
      continue;
    }
    Installed game{.store = "gog",
                   .app = app,
                   .title = titles[app].empty() ? install_path.filename().string() : titles[app],
                   .folder = install_path,
                   .native = platform == "linux"};
    const json info = ReadJson(install_path / ("goggame-" + app + ".info"));
    if (info.is_object() && info.contains("playTasks") && info["playTasks"].is_array()) {
      for (const json& task : info["playTasks"]) {
        if (!core::JsonBool(task, "isPrimary") || core::JsonString(task, "path").empty()) continue;
        game.exe = install_path / core::JsonString(task, "path");
        game.args = core::JsonString(task, "arguments");
        break;
      }
    }
    if (game.native && game.exe.empty()) game.exe = install_path / "start.sh";
    if (app.empty() || game.exe.empty()) {
      ++summary.incomplete;
      continue;
    }
    out.push_back(std::move(game));
  }
  return true;
}

// nile_config/nile/installed.json: [{id, path}], the titles in library.json and the program in the
// game's fuel.json. Amazon's games are all Windows ones.
bool ReadAmazon(const fs::path& dir, std::vector<Installed>& out, HeroicImportSummary& summary) {
  const fs::path nile = dir / "nile_config" / "nile";
  const json installed = ReadJson(nile / "installed.json");
  if (!installed.is_array()) return false;
  std::map<std::string, std::string> titles;
  const json library = ReadJson(nile / "library.json");
  for (const json& game : library.is_array() ? library : json::array()) {
    if (game.is_object() && game.contains("product")) {
      // installed.json names the product's id; the entry's own is the entitlement's.
      const std::string title = core::JsonString(game["product"], "title");
      titles.try_emplace(core::JsonString(game["product"], "id"), title);
      titles.try_emplace(core::JsonString(game, "id"), title);
    }
  }
  for (const json& entry : installed) {
    const std::string app = core::JsonString(entry, "id");
    const fs::path install_path = core::JsonString(entry, "path");
    if (install_path.empty()) {
      ++summary.incomplete;
      continue;
    }
    const json fuel = ReadJson(install_path / "fuel.json");
    const json main = core::JsonObject(fuel, "Main");
    std::string command = core::JsonString(main, "Command");
    std::ranges::replace(command, '\\', '/');  // fuel.json's paths are Windows ones
    if (app.empty() || command.empty()) {
      ++summary.incomplete;
      continue;
    }
    std::vector<std::string> args;
    if (main.contains("Args") && main["Args"].is_array()) {
      for (const json& arg : main["Args"])
        if (arg.is_string()) args.push_back(arg.get<std::string>());
    }
    out.push_back({.store = "amazon",
                   .app = app,
                   .title = titles[app].empty() ? install_path.filename().string() : titles[app],
                   .exe = install_path / command,
                   .folder = install_path,
                   .args = strings::JoinArgs(args),
                   .native = false});
  }
  return true;
}

// sideload_apps/library.json: {"games": [{app_name, title, install: {executable, platform}}]}.
bool ReadSideloaded(const fs::path& dir, std::vector<Installed>& out,
                    HeroicImportSummary& summary) {
  const json library = ReadJson(dir / "sideload_apps" / "library.json");
  if (!library.is_object() || !library.contains("games") || !library["games"].is_array())
    return false;
  for (const json& entry : library["games"]) {
    if (!entry.is_object()) {
      ++summary.incomplete;
      continue;
    }
    const json install = entry.value("install", json::object());
    const std::string platform = strings::ToLower(core::JsonString(install, "platform"));
    const fs::path exe = core::JsonString(install, "executable");
    if (platform != "windows" && platform != "linux" && platform != "native") {
      ++summary.unsupported;  // a browser game, or a macOS one
      continue;
    }
    if (core::JsonString(entry, "app_name").empty() || !exe.is_absolute()) {
      ++summary.incomplete;
      continue;
    }
    out.push_back({.store = "sideload",
                   .app = core::JsonString(entry, "app_name"),
                   .title = core::JsonString(entry, "title", exe.stem().string()),
                   .exe = exe,
                   .folder = exe.parent_path(),
                   .args = {},
                   .native = platform != "windows"});
  }
  return true;
}

// The game's Wine prefix from GamesConfig/<app>.json, else Heroic's default one from config.json.
// A Proton prefix keeps it in pfx/.
std::optional<fs::path> PrefixOf(const fs::path& dir, const std::string& app) {
  const json config = ReadJson(dir / "GamesConfig" / (app + ".json"));
  fs::path prefix;
  if (config.is_object() && config.contains(app) && config[app].is_object())
    prefix = core::JsonString(config[app], "winePrefix");
  if (prefix.empty()) {
    const json defaults = ReadJson(dir / "config.json");
    if (defaults.is_object() && defaults.contains("defaultSettings") &&
        defaults["defaultSettings"].is_object())
      prefix = core::JsonString(defaults["defaultSettings"], "winePrefix");
  }
  if (prefix.empty()) return std::nullopt;
  std::error_code ec;
  if (fs::exists(prefix / "pfx" / "drive_c", ec)) return prefix / "pfx";
  return prefix;
}

// The Wine or Proton build name from GamesConfig/<app>.json, else Heroic's default one.
std::string WineVersionOf(const fs::path& dir, const std::string& app) {
  const auto name_in = [](const json& settings) {
    const json version = settings.is_object() ? settings.value("wineVersion", json()) : json();
    return version.is_object() ? core::JsonString(version, "name") : std::string();
  };
  const json config = ReadJson(dir / "GamesConfig" / (app + ".json"));
  if (config.is_object() && config.contains(app))
    if (std::string name = name_in(config[app]); !name.empty()) return name;
  const json defaults = ReadJson(dir / "config.json");
  return defaults.is_object() ? name_in(defaults.value("defaultSettings", json())) : std::string();
}

}  // namespace

std::optional<fs::path> FindHeroicConfigDir(const config::Config& config) {
  // A folder set is the only place looked: Heroic isn't somewhere else as well.
  std::vector<fs::path> candidates;
  if (const fs::path configured = config.GetPath("heroic.config_dir"); !configured.empty()) {
    candidates.push_back(configured);
  } else {
    candidates.push_back(paths::EnvOr("XDG_CONFIG_HOME", paths::Home() / ".config") / "heroic");
    candidates.push_back(paths::Home() / ".var" / "app" / "com.heroicgameslauncher.hgl" / "config" /
                         "heroic");
  }
  std::error_code ec;
  for (const fs::path& candidate : candidates) {
    if (fs::exists(candidate / "config.json", ec) || fs::exists(candidate / "GamesConfig", ec))
      return candidate;
  }
  return std::nullopt;
}

HeroicImporter::HeroicImporter(config::Config& config, store::GameStore& games,
                               api::EventBus& events)
    : config_(config), games_(games), events_(events) {}

Result<HeroicImportSummary> HeroicImporter::Import() {
  HeroicImportSummary summary;
  if (!games_.SourceEnabled("heroic")) return summary;
  const auto dir = FindHeroicConfigDir(config_);
  if (!dir) {
    return Err("heroic_not_found", "Mira couldn't find Heroic Games Launcher's settings",
               "If Heroic keeps them somewhere unusual, set its config folder.",
               Fix::Setting("heroic.config_dir"));
  }

  std::vector<Installed> installed;
  // A store whose file couldn't be read isn't taken as having nothing installed.
  std::set<std::string> unread;
  if (!ReadEpic(*dir, installed, summary)) unread.insert("epic");
  if (!ReadGog(*dir, installed, summary)) unread.insert("gog");
  if (!ReadAmazon(*dir, installed, summary)) unread.insert("amazon");
  if (!ReadSideloaded(*dir, installed, summary)) unread.insert("sideload");

  std::vector<model::Game> library = games_.All();
  const auto keep = [&](const model::Game& saved) {
    std::erase_if(library, [&](const model::Game& known) { return known.id == saved.id; });
    library.push_back(saved);
  };
  const runner::RunnerRegistry runners(config_);
  for (const Installed& found : installed) {
    std::string prefix;
    if (!found.native) {
      const auto prefix_dir = PrefixOf(*dir, found.app);
      if (!prefix_dir) {
        ++summary.incomplete;
        continue;
      }
      prefix = prefix_dir->string();
    }
    const std::string ref = found.store + ":" + found.app;
    // Heroic's folder for the game, the program relative to it (Binaries/Win64/Game.exe), so a
    // scan of that folder finds the same game.
    fs::path folder = found.folder.lexically_normal();
    if (!folder.has_filename()) folder = folder.parent_path();  // a trailing slash
    fs::path program = found.exe.lexically_normal().lexically_relative(folder);
    if (program.empty() || *program.begin() == "..") {
      folder = found.exe.lexically_normal().parent_path();
      program = found.exe.filename();
    }
    // A program loose in a prefix's C: drive: deleting the game would delete the drive.
    if (!found.native && folder == (fs::path(prefix) / "drive_c").lexically_normal()) {
      log::Warn("skipping heroic game {}: its folder is a prefix's whole drive_c", found.title);
      ++summary.incomplete;
      continue;
    }
    const std::string install_path = folder.string();
    const std::string exe_path = program.string();

    // By Heroic's id first; by folder for a game Mira found on its own. A game Mira installed from
    // its own store source at that folder is that store's, not Heroic's.
    std::optional<model::Game> existing;
    for (const model::Game& known : library) {
      if (known.source == "heroic" && known.source_ref == ref) existing = known;
    }
    if (!existing) {
      auto at_path = games_.FindByInstallPath(install_path);
      if (at_path && at_path->source != "manual" && at_path->source != "scan" &&
          at_path->source != "heroic")
        continue;
      if (at_path && (at_path->source != "heroic" || at_path->source_ref.empty()))
        existing = std::move(at_path);
    }

    // Heroic sets where the game is when it arrives; after that the program and folders are
    // Mira's to change, and Heroic's only come back if Mira's are gone.
    std::error_code ec;
    model::Game game = existing.value_or(model::Game{});
    game.id = existing ? game.id : games_.NextId(found.title, install_path);
    game.source = "heroic";
    game.source_ref = ref;
    // A rename stays; a game found by its folder before takes Heroic's title.
    if (!existing || existing->source != "heroic" || game.name.empty()) game.name = found.title;
    const bool own_program = existing && !existing->exe_path.empty() &&
                             fs::exists(fs::path(existing->install_path) / existing->exe_path, ec);
    if (!own_program) {
      game.install_path = install_path;
      game.exe_path = exe_path;
    }
    if (!existing || game.args == core::JsonString(existing->runner_config, "heroic_args"))
      game.args = found.args;
    game.runner_config["heroic_args"] = found.args;
    if (!existing || existing->data_dir.empty() || !fs::exists(existing->data_dir, ec))
      game.data_dir = prefix;
    library::ReplaceLostPrefix(game, config_, games_);
    if (game.candidates.empty() && library::SharedFolder(config_, game, library).empty()) {
      game.candidates = library::Detector(library::SettingsFromConfig(config_, &games_.Metadata()))
                            .Detect(game.install_path)
                            .candidates;
      for (model::Candidate& candidate : game.candidates)
        candidate.chosen = candidate.rel_path == game.exe_path;
      if (std::ranges::none_of(game.candidates, &model::Candidate::chosen)) {
        game.candidates.insert(
            game.candidates.begin(),
            {.rel_path = game.exe_path,
             .kind = found.native ? model::Platform::Native : model::Platform::Windows,
             .score = 1.0,
             .chosen = true,
             .is_installer = false});
      }
    }
    if (!existing || existing->platform == model::Platform::Unknown)  // one set by hand stays
      game.platform = found.native ? model::Platform::Native : model::Platform::Windows;
    // Heroic's build ("Proton - GE-Proton9-1"), when an installed one matches by name; else
    // default_runner.windows is used unless one is picked in Mira.
    if (!found.native && game.runner_ref.empty())
      game.runner_ref = runners.RefForRecordedName(WineVersionOf(*dir, found.app));
    game.status = model::GameStatus::Ready;
    game.last_error.clear();
    game.updated_at = model::NowSeconds();
    if (!existing) game.created_at = game.updated_at;

    if (library::SaveImported(summary, events_, games_, existing, game, "heroic")) keep(game);
  }
  for (const model::Game& known : library) {
    if (known.source == "heroic" &&
        unread.contains(known.source_ref.substr(0, known.source_ref.find(':'))))
      summary.listed.insert(known.id);
  }
  library::MarkGoneMissing(events_, games_, "heroic");
  summary.lists_installed = true;  // a game it no longer lists was uninstalled there
  return summary;
}

}  // namespace mira::heroic
