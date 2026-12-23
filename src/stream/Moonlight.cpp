#include "stream/Moonlight.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <set>

#include "config/Resolver.h"
#include "core/Files.h"
#include "core/Log.h"
#include "core/Strings.h"
#include "runner/Exec.h"

namespace mira::stream {
namespace {

constexpr std::string_view kFlatpak = "com.moonlight_stream.Moonlight";
constexpr int kListTimeoutS = 20;

// How Moonlight is started here, or nullopt when it isn't installed.
std::optional<std::vector<std::string>> Moonlight() {
  for (const char* name : {"moonlight", "moonlight-qt"})
    if (auto found = runner::FindOnPath(name)) return std::vector{*found};
  Command info;
  info.argv = {"flatpak", "info", std::string(kFlatpak)};
  info.timeout_s = 10;
  if (!runner::FindOnPath("flatpak")) return std::nullopt;
  if (const auto ran = runner::RunAndWait(info); !ran || ran->exit_code != 0) return std::nullopt;
  return std::vector<std::string>{"flatpak", "run", std::string(kFlatpak)};
}

Error SetUpMoonlight(std::string code, std::string message) {
  return {std::move(code), std::move(message), "Set it up first, then try again.",
          Fix::Link(std::string(kSetupGuide), "setup")};
}

Result<Command> MoonlightCommand(const config::Config& config, std::vector<std::string> args) {
  const std::string server = config.GetString("stream.server");
  if (server.empty())
    return std::unexpected(Error{"no_stream_server", "no computer to stream from is set",
                                 "Pick one in Settings.", Fix::Setting("stream.server")});
  auto argv = Moonlight();
  if (!argv)
    return std::unexpected(SetUpMoonlight("moonlight_missing", "Moonlight isn't installed"));
  Command command;
  command.argv = std::move(*argv);
  command.argv.insert(command.argv.end(), args.begin(), args.end());
  command.argv.insert(command.argv.end(), {"--", server});  // a name may start with a dash
  return command;
}

// The first field of a CSV line, whose quotes are doubled inside it.
std::optional<std::string> FirstField(std::string_view line) {
  if (!line.starts_with('"')) return std::nullopt;
  std::string field;
  for (std::size_t i = 1; i < line.size(); ++i) {
    if (line[i] != '"') {
      field += line[i];
    } else if (i + 1 < line.size() && line[i + 1] == '"') {
      field += line[++i];
    } else {
      return field;
    }
  }
  return std::nullopt;
}

}  // namespace

std::vector<std::string> PairedComputers(std::string_view settings) {
  struct Host {
    std::string name;
    bool paired = false;
  };
  std::map<std::string, Host> hosts;  // by its number in the [hosts] array
  bool in_hosts = false;
  for (const std::string& line : strings::Split(settings, '\n')) {
    if (line.starts_with('[')) in_hosts = line.starts_with("[hosts]");
    const auto slash = line.find('\\');
    if (!in_hosts || slash == std::string::npos) continue;
    const std::string_view field = std::string_view(line).substr(slash + 1);
    if (field.starts_with("hostname=")) {
      std::string_view name = field.substr(field.find('=') + 1);
      if (name.size() > 1 && name.starts_with('"') && name.ends_with('"'))
        name = name.substr(1, name.size() - 2);
      hosts[line.substr(0, slash)].name = name;
    } else if (field.starts_with("srvcert=")) {  // the certificate pairing exchanged
      hosts[line.substr(0, slash)].paired = field.contains("CERTIFICATE");
    }
  }
  std::vector<std::string> names;
  for (const auto& [number, host] : hosts)
    if (host.paired && !host.name.empty() && !std::ranges::contains(names, host.name))
      names.push_back(host.name);
  return names;
}

Setup ReadSetup() {
  namespace fs = std::filesystem;
  const char* home_env = std::getenv("HOME");
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  const fs::path home = home_env ? home_env : "";
  fs::path config = xdg && *xdg ? fs::path(xdg) : home / ".config";
  Setup setup;
  setup.installed = runner::FindOnPath("moonlight") || runner::FindOnPath("moonlight-qt");
  if (!setup.installed) {
    config = home / ".var/app" / kFlatpak / "config";
    std::error_code ec;
    for (const fs::path& root : {home / ".local/share/flatpak", fs::path("/var/lib/flatpak")})
      setup.installed = setup.installed || fs::exists(root / "app" / kFlatpak, ec);
  }
  if (!setup.installed) return setup;
  if (const auto text =
          files::ReadFile(config / "Moonlight Game Streaming Project" / "Moonlight.conf"))
    setup.computers = PairedComputers(*text);
  return setup;
}

std::optional<std::vector<std::string>> ParseAppList(std::string_view output) {
  bool listing = false;  // Moonlight prints its progress first
  std::vector<std::string> names;
  for (const std::string& line : strings::Split(output, '\n')) {
    if (!listing) {
      listing = line.starts_with("Name, ID,");
      continue;
    }
    auto name = FirstField(line);
    if (name && !name->empty() && *name != "Desktop" && *name != "Low Res Desktop" &&
        *name != "Steam Big Picture")
      names.push_back(std::move(*name));
  }
  if (!listing) return std::nullopt;
  return names;
}

std::string TitleKey(std::string_view name) {
  std::string key = strings::IdSlug(name);
  std::erase(key, '-');
  return key;
}

Result<std::vector<std::string>> ListServer(const config::Config& config) {
  auto command = MoonlightCommand(config, {"list", "--csv"});
  if (!command) return std::unexpected(command.error());
  command->timeout_s = kListTimeoutS;
  command->env = {{"QT_QPA_PLATFORM", "offscreen"}, {"LC_ALL", "C.UTF-8"}, {"LANGUAGE", "C"}};
  const auto ran = runner::RunAndWait(*command);
  if (!ran && ran.error().code != "exec_timeout") return std::unexpected(ran.error());
  if (ran && ran->exit_code == 0)
    if (auto names = ParseAppList(ran->output)) return *names;
  const std::string server = config.GetString("stream.server");
  if (ran && ran->output.contains("has not been paired"))
    return std::unexpected(SetUpMoonlight("moonlight_not_paired",
                                          std::format("Moonlight isn't paired with {}", server)));
  return std::unexpected(Error{"stream_server_unreachable",
                               std::format("{} didn't answer", server),
                               "Check that it's on, on the same network, and running Sunshine.",
                               {}});
}

Result<Command> StreamCommand(const config::Config& config, const std::string& app) {
  auto command = MoonlightCommand(config, {"stream", "--quit-after"});
  if (command) command->argv.push_back(app);
  return command;
}

Result<void> QuitOnServer(const config::Config& config) {
  auto command = MoonlightCommand(config, {"quit"});
  if (!command) return std::unexpected(command.error());
  command->timeout_s = kListTimeoutS;
  command->env = {{"QT_QPA_PLATFORM", "offscreen"}};
  const auto ran = runner::RunAndWait(*command);
  if (!ran && ran.error().code != "exec_timeout") return std::unexpected(ran.error());
  if (ran && ran->exit_code == 0) return {};
  return std::unexpected(
      Error{"stream_quit_failed",
            std::format("couldn't quit what's running on {}", config.GetString("stream.server")),
            "Check that it's on and on the same network.",
            {}});
}

std::optional<std::string> ServerGames::AppFor(const config::Config& config,
                                               const model::Game& game) const {
  if (config.GetString("stream.server").empty()) return std::nullopt;
  if (OnlyOnServer(game)) return game.source_ref;
  const std::string picked = config::Resolver(config, game.overrides).GetString("stream.app");
  const std::string& name = picked.empty() ? game.name : picked;
  const std::lock_guard lock(mutex_);
  if (listed_ && std::ranges::contains(*listed_, name)) return name;
  const auto found = apps_.find(TitleKey(name));
  return found == apps_.end() ? std::nullopt : std::optional(found->second);
}

std::optional<std::vector<std::string>> ServerGames::Listed() const {
  const std::lock_guard lock(mutex_);
  return listed_;
}

ServerGames::Changes ServerGames::Apply(const config::Config& config, store::GameStore& games,
                                        const std::vector<std::string>& apps,
                                        const std::function<bool(const std::string&)>& busy) {
  Changes changes;
  std::map<std::string, std::string> listed;
  for (const std::string& app : apps) listed.emplace(TitleKey(app), app);
  {
    const std::lock_guard lock(mutex_);
    apps_ = std::move(listed);
    listed_ = apps;
  }

  const std::vector<model::Game> library = games.All();
  std::map<std::string, std::string> here;    // the server's name -> the game here that is it
  std::map<std::string, std::string> remote;  // the server's name -> its server-only game
  std::map<std::string, std::string> matched;
  for (const model::Game& game : library) {
    if (OnlyOnServer(game))
      remote.emplace(game.source_ref, game.id);
    else if (const auto app = AppFor(config, game)) {
      here.emplace(*app, game.id);
      matched.emplace(game.id, std::format("{}\n{}", config.GetString("stream.server"), *app));
    }
  }
  {
    const std::lock_guard lock(mutex_);
    for (const auto& [id, app] : matched)
      if (const auto was = matched_.find(id); was == matched_.end() || was->second != app)
        changes.matched.push_back(id);
    for (const auto& [id, app] : matched_)
      if (!matched.contains(id)) changes.matched.push_back(id);
    matched_ = std::move(matched);
  }

  const std::set<std::string> offered(apps.begin(), apps.end());
  for (const model::Game& game : library) {
    if (!OnlyOnServer(game) || busy(game.id)) continue;
    const auto local = here.find(game.source_ref);
    if (local == here.end()) {
      // Its record is kept, so its tags and playtime are back if the server lists it again.
      if (!offered.contains(game.source_ref) && games.Remove(game.id))
        changes.removed.push_back(game.id);
      continue;
    }
    // Installed here since: that copy takes over what the user set on this one.
    if (auto moved = games.MoveSessions(game.id, local->second); !moved)
      log::Warn("couldn't move {}'s play history: {}", game.name, moved.error().message);
    auto merged = games.Update(local->second, [&](model::Game& to) {
      for (const std::string& tag : game.tags)
        if (!std::ranges::contains(to.tags, tag)) to.tags.push_back(tag);
      to.play_seconds += game.play_seconds;
      to.last_played_at = std::max(to.last_played_at, game.last_played_at);
    });
    if (!merged) continue;
    changes.updated.push_back(std::move(*merged));
    if (games.Remove(game.id, /*forget=*/true)) changes.removed.push_back(game.id);
  }

  std::set<std::string> added;
  for (const std::string& app : apps) {
    if (here.contains(app) || remote.contains(app) || !added.insert(app).second) continue;
    model::Game game;
    const std::string id = std::format("{}-{}", kSource, strings::IdSlug(app));
    game.id = id;
    for (int n = 2; games.Find(game.id); ++n) game.id = std::format("{}-{}", id, n);
    game.name = app;
    game.source = kSource;
    game.source_ref = app;
    game.platform = model::Platform::Native;
    game.status = model::GameStatus::Ready;
    game.reviewed = true;
    game.created_at = model::NowSeconds();
    if (auto saved = games.Upsert(game); !saved) {
      log::Warn("couldn't add {} from the stream server: {}", app, saved.error().message);
      continue;
    }
    if (auto stored = games.Find(game.id)) changes.added.push_back(std::move(*stored));
  }
  return changes;
}

}  // namespace mira::stream
