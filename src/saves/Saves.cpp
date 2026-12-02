#include "saves/Saves.h"

#include <algorithm>
#include <cstring>
#include <format>

#include "config/Resolver.h"
#include "core/Strings.h"
#include "runner/BrowserRunner.h"
#include "saves/Backups.h"
#include "saves/Cloud.h"

namespace mira::saves {
namespace {
using nlohmann::json;

json EntryJson(const std::optional<Match>& match) {
  if (!match) return json::object();
  json entry = json::parse(match->entry.entry, nullptr, false);
  return entry.is_object() ? entry : json::object();
}

}  // namespace

bool SteamCloudKeeps(const config::Config& config, const model::Game& game,
                     const std::optional<Match>& match) {
  const json entry = EntryJson(match);
  return game.runner_ref.starts_with("steam:") &&
         config::Resolver(config, game.overrides).GetString("steam.launch_mode") == "steam" &&
         entry.contains("cloud") && entry["cloud"].is_object() &&
         entry["cloud"].value("steam", false);
}

Plan PlanFor(const config::Config& config, const model::Game& game,
             const std::optional<Match>& match) {
  const config::Resolver settings(config, game.overrides);
  if (!settings.GetBool("saves.enabled")) return {.status = "off"};
  if (settings.GetBool("saves.skip_cloud") && SteamCloudKeeps(config, game, match))
    return {.status = "steam_cloud"};
  return {.backup = true};
}

Survey SurveyFor(const config::Config& config, const store::MetadataStore& cache,
                 const model::Game& game) {
  Survey survey{.match = FindEntry(config, cache, game)};
  survey.plan = PlanFor(config, game, survey.match);
  const Roots roots = RootsFor(config, game);
  const json entry = EntryJson(survey.match);
  std::vector<std::string> patterns = FileLocations(entry, roots);
  // A web game saves into its browser's storage: Chromium's Local Storage and IndexedDB, Firefox's
  // storage. Only its own origin's, since the browser's extensions keep theirs there too (Helium's
  // ad blocker stores megabytes of filter lists). Local Storage is one database for every origin.
  if (game.platform == model::Platform::Web) {
    const int port = runner::WebGamePort(game);
    const std::string browser = game.runner_ref.starts_with("browser:")
                                    ? Escape(game.runner_ref.substr(std::strlen("browser:")))
                                    : "*";
    const bool firefox = runner::IsFirefoxFamily(
        game.runner_ref.substr(std::min(game.runner_ref.size(), std::strlen("browser:"))));
    const bool chromium = browser != "*" && !firefox;
    if (!firefox) {
      patterns.push_back(std::format("<prefix>/browser/{}/Default/Local Storage", browser));
      patterns.push_back(std::format(
          "<prefix>/browser/{}/Default/IndexedDB/http_127.0.0.1_{}.indexeddb.*", browser, port));
    }
    if (!chromium) {
      patterns.push_back(
          std::format("<prefix>/browser/{}/storage/default/http+++127.0.0.1+{}", browser, port));
    }
  }
  for (std::string& extra :
       config::Resolver(config, game.overrides).GetStringArray("saves.extra_paths"))
    patterns.push_back(std::move(extra));
  for (std::string& cloud : CachedCloudPatterns(cache, game))
    if (!std::ranges::contains(patterns, cloud)) patterns.push_back(std::move(cloud));
  for (const std::string& pattern : patterns) {
    Location location = Find(pattern, roots);
    // The list, the user and a store can each name the same folder, spelled differently.
    const auto key = [&](const std::string& path) {
      return roots.windows ? strings::ToLower(path) : path;
    };
    if (!location.path.empty() && std::ranges::any_of(survey.locations, [&](const Location& seen) {
          return key(seen.path) == key(location.path);
        }))
      continue;
    survey.locations.push_back(std::move(location));
  }
  const json registry = entry.value("registry", json::object());
  survey.registry = registry.is_object() && !registry.empty();
  return survey;
}

json Overview(const config::Config& config, const store::MetadataStore& cache,
              const store::GameStore& games, const model::Game& game) {
  const Survey survey = SurveyFor(config, cache, game);
  json answer = {{"enabled", survey.plan.status != "off"},
                 {"entry", survey.match ? json(survey.match->entry.name) : json(nullptr)},
                 {"match", survey.match ? json(survey.match->rule) : json(nullptr)},
                 {"locations", json::array()},
                 {"snapshots", json::array()}};
  bool found = false;
  const std::vector<std::string> extra =
      config::Resolver(config, game.overrides).GetStringArray("saves.extra_paths");
  for (const Location& location : survey.locations) {
    std::uintmax_t bytes = 0;
    for (const SaveFile& file : location.files) bytes += file.bytes;
    json item = {{"pattern", location.pattern},
                 {"path", location.path},
                 {"files", location.files.size()},
                 {"bytes", bytes},
                 {"skipped", location.skipped},
                 {"extra", std::ranges::contains(extra, location.pattern)}};
    if (!location.problem.empty()) item["problem"] = location.problem;
    answer["locations"].push_back(std::move(item));
    found = found || !location.files.empty();
  }
  const std::filesystem::path dir = GameBackups(config, game.id);
  const std::vector<Snapshot> snapshots = ListGameSnapshots(config, game.id);
  for (const Snapshot& snapshot : snapshots) answer["snapshots"].push_back(SnapshotJson(snapshot));
  if (json failure = LastFailure(dir); !failure.is_null())
    answer["last_error"] = std::move(failure);
  answer["cloud"] = CloudOverview(config, cache, games, game);
  const Roots roots = RootsFor(config, game);
  answer["folders"] = {{"install", roots.install.string()}, {"prefix", roots.prefix.string()}};

  if (!survey.plan.backup)
    answer["status"] = survey.plan.status;
  else if (!snapshots.empty())
    answer["status"] = "kept";
  else if (survey.locations.empty())
    answer["status"] = survey.registry ? "registry_only" : "no_entry";
  else
    answer["status"] = found ? "ready" : "no_files";
  return answer;
}

}  // namespace mira::saves
