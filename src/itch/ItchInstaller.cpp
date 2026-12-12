#include "itch/ItchInstaller.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <json.hpp>
#include <thread>

#include "api/ErrorCodes.h"
#include "core/Json.h"
#include "core/Lane.h"
#include "core/Log.h"
#include "core/StoreErrors.h"
#include "core/Strings.h"
#include "downloads/Links.h"
#include "itch/Butlerd.h"
#include "itch/Itch.h"
#include "itch/ItchImporter.h"
#include "itch/Uploads.h"
#include "library/ArchiveExtractor.h"
#include "runner/RunnerRegistry.h"

namespace mira::itch {
namespace {
namespace fs = std::filesystem;
using nlohmann::json;

struct GamePage {
  std::string title;
  std::string url;
};

GamePage PageOf(const config::Config& config, std::int64_t game, const std::string& fallback) {
  const Result<json> fetched = Call(config, "Fetch.Game", {{"gameId", game}});
  const json found = fetched ? core::JsonObject(*fetched, "game") : json::object();
  const std::string title = core::JsonString(found, "title");
  return {title.empty() ? fallback : title, core::JsonString(found, "url")};
}

// butler's own copy of an installed game, which an update goes over.
std::string CaveAt(const config::Config& config, std::int64_t profile_id,
                   const std::string& install_folder) {
  const Result<std::vector<json>> caves =
      FetchAllPages(config, "Fetch.Caves", {{"profileId", profile_id}});
  if (!caves) return {};
  for (const json& cave : *caves) {
    if (core::JsonString(core::JsonObject(cave, "installInfo"), "installFolder") == install_folder)
      return core::JsonString(cave, "id");
  }
  return {};
}

Result<void> InstallHosted(config::Config& config, api::EventBus& events, const std::string& ref,
                           std::int64_t numeric_id, std::int64_t profile_id, const Upload& upload,
                           const std::string& cave_id) {
  const Result<std::string> location = EnsureInstallLocation(config, ref);
  if (!location) return std::unexpected(location.error());

  // Install.Queue takes the build Mira picked and returns {id, stagingFolder}; Install.Perform
  // fetches it using exactly those two values back.
  json params = {{"game", {{"id", numeric_id}}},
                 {"upload", upload.raw},
                 {"profileId", profile_id},
                 {"installLocationId", *location}};
  if (!cave_id.empty()) {
    params["caveId"] = cave_id;
    params["reason"] = "update";
  }
  const Result<json> queued = Call(config, "Install.Queue", params);
  if (!queued) return std::unexpected(queued.error());

  const std::string install_id = queued->value("id", std::string());
  const std::string staging_folder = queued->value("stagingFolder", std::string());
  if (install_id.empty() || staging_folder.empty()) {
    return Err("itch_queue_failed", "Install.Queue didn't return an id/stagingFolder");
  }

  // Progress arrives as notifications; passed on about once a second.
  auto last_sent = std::chrono::steady_clock::time_point{};
  const auto on_notification = [&](const std::string& method, const json& params) {
    if (method != "Progress") return;
    const auto now = std::chrono::steady_clock::now();
    if (now - last_sent < std::chrono::seconds(1)) return;
    last_sent = now;
    events.Publish("library.install.progress", {{"source", "itch"},
                                                {"ref", ref},
                                                {"progress", core::JsonDouble(params, "progress")},
                                                {"eta", core::JsonDouble(params, "eta")},
                                                {"bps", core::JsonDouble(params, "bps")}});
  };
  const Result<json> performed =
      CallLong(config, "Install.Perform", {{"id", install_id}, {"stagingFolder", staging_folder}},
               on_notification);
  if (!performed && performed.error().code == codes::kCancelled)
    (void)Call(config, "Install.Cancel", {{"id", install_id}});
  return performed.transform([](const json&) {});
}

// Waits for the download queue to install it, passing its progress on. Cancelling the install
// removes the download.
Result<json> WaitForDownload(downloads::Queue& downloads, api::EventBus& events,
                             const std::string& ref, const std::string& id) {
  int busy_waits = 0;
  while (true) {
    const std::optional<json> download = downloads.Get(id);
    if (!download) return Err(codes::kCancelled, "The download was removed.");
    const std::string state = core::JsonString(*download, "state");
    if (state == "done") return *download;
    if (state == "failed") {
      const json error = core::JsonObject(*download, "error");
      const json fix = core::JsonObject(error, "fix");
      return std::unexpected(Error{core::JsonString(error, "code", "download_failed"),
                                   core::JsonString(error, "message"),
                                   core::JsonString(error, "hint"),
                                   {core::JsonString(fix, "kind"), core::JsonString(fix, "target"),
                                    core::JsonString(fix, "step")}});
    }
    if (ThisTaskStop().stop_requested()) {
      auto removed = downloads.Remove(id);
      // Mid-extraction it can't be stopped: waited out, so it's placed with its game, not alone.
      if (!removed && removed.error().code == "download_busy" && ++busy_waits < 600) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        continue;
      }
      if (!removed)
        log::Warn("couldn't remove the download of itch.io game {}: {}", ref,
                  removed.error().message);
      return Err(codes::kCancelled, "The install was cancelled.");
    }
    const std::int64_t total = core::JsonInt(*download, "total");
    const std::int64_t done = core::JsonInt(*download, "done");
    const std::int64_t speed = core::JsonInt(*download, "speed");
    double progress = total > 0 ? static_cast<double>(done) / static_cast<double>(total) : 0;
    if (state == "service")
      progress = core::JsonDouble(core::JsonObject(*download, "service"), "progress");
    events.Publish("library.install.progress",
                   {{"source", "itch"},
                    {"ref", ref},
                    {"progress", progress},
                    {"eta", speed > 0 ? static_cast<double>(total - done) / speed : -1.0},
                    {"bps", speed},
                    {"downloaded", done},
                    {"total", total > 0 ? total : -1}});
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
}

// A game whose builds are on another site: Mira's download queue gets each of its builds, and Mira
// keeps what butler would have.
Result<void> InstallExternal(config::Config& config, store::GameStore& games, api::EventBus& events,
                             downloads::Queue& downloads, const std::string& ref,
                             std::int64_t numeric_id, std::int64_t profile_id,
                             const InstallPlan& plan) {
  const std::optional<std::int64_t> key_id = DownloadKeyId(config, profile_id, numeric_id);
  std::vector<std::string> links;
  Error last;
  for (const Upload& upload : plan.external) {
    Result<std::string> link = ExternalLink(config, upload.id, key_id);
    if (link) {
      links.push_back(*link);
    } else {
      last = link.error();
    }
  }
  if (links.empty()) return std::unexpected(last);

  const std::string id = "itch-" + ref;
  const auto existing = games.Find(id);
  const GamePage page = PageOf(config, numeric_id, existing ? existing->name : ref);
  const std::string& title = page.title;
  fs::path target;
  if (existing && !existing->install_path.empty()) {
    target = existing->install_path;  // an update goes over it
  } else {
    const fs::path parent = config::InstallParent(config, config.GetPath("itch.install_root"), ref);
    const std::string name = strings::FolderName(title);
    target = library::FreeName(parent / (name.empty() ? "game-" + ref : name));
  }

  // Each build is its own file, one after another into the same folder.
  json done;
  for (const std::string& link : links) {
    const Result<json> added = downloads.AddInto(title, {link}, id, target, page.url);
    if (!added) return std::unexpected(added.error());
    const Result<json> finished =
        WaitForDownload(downloads, events, ref, core::JsonString(*added, "id"));
    if (!finished) return std::unexpected(finished.error());
    if (done.is_null()) done = *finished;
  }

  // What the update check compares against: the builds as they were, and the file it got.
  json builds = json::array();
  for (const Upload& upload : plan.external)
    builds.push_back({{"id", upload.id}, {"updated_at", upload.updated_at}});
  const json files = core::JsonArray(done, "files");
  json record = {{"for_linux", plan.for_linux},
                 {"version", plan.external.front().display_name},
                 {"builds", builds}};
  if (!files.empty()) {
    record["file"] = {{"name", core::JsonString(files.front(), "name")},
                      {"size", core::JsonInt(files.front(), "total")}};
  }
  if (!existing) {
    model::Game game;
    game.id = id;
    game.source = "itch";
    game.source_ref = ref;
    game.name = title;
    game.install_path = target.string();
    // Added now: the import only dates a record it creates.
    game.created_at = game.updated_at = model::NowSeconds();
    if (auto saved = games.Upsert(game); !saved) return saved;
  }
  if (auto kept = games.SetStoreInstall(id, record); !kept) return kept;

  library::ImportSummary summary;
  const runner::RunnerRegistry provisioner(config);
  ItchImporter(config, games, events)
      .ImportInstall(summary, provisioner, id, ref, title, target.string(), plan.for_linux);
  if (const auto updated = games.Update(id, [](model::Game& game) { game.store_update.clear(); }))
    events.Publish("game.updated", model::ToJson(*updated));
  return {};
}

}  // namespace

Result<json> DescribeInstall(const config::Config& config, const std::string& game_id) {
  if (auto ready = CheckReady(config); !ready) return std::unexpected(ready.error());
  const Result<std::int64_t> numeric_id = GameNumber(game_id);
  if (!numeric_id) return std::unexpected(numeric_id.error());
  const Result<InstallPlan> plan = PlanFor(config, *numeric_id, /*fresh=*/true);
  if (!plan) return std::unexpected(plan.error());
  json builds = json::array();
  const auto add = [&](const Upload& upload) {
    builds.push_back(
        {{"name", upload.display_name},
         {"site", upload.host.empty() ? std::string("itch.io") : ExternalSite(config, upload)}});
  };
  if (plan->hosted) add(*plan->hosted);
  std::ranges::for_each(plan->external, add);
  return json{{"from", plan->hosted     ? "itch"
                       : builds.empty() ? "none"
                                        : "elsewhere"},
              {"builds", builds}};
}

Result<void> InstallTitle(config::Config& config, store::GameStore& games, api::EventBus& events,
                          downloads::Queue& downloads, const std::string& game_id) {
  if (auto ready = CheckReady(config); !ready) return ready;
  const Result<std::int64_t> numeric_id = GameNumber(game_id);
  if (!numeric_id) return std::unexpected(numeric_id.error());
  const Result<std::int64_t> profile_id = CurrentProfileId(config);
  if (!profile_id) return std::unexpected(profile_id.error());
  const Result<InstallPlan> planned = PlanFor(config, *numeric_id, /*fresh=*/true);
  if (!planned) return std::unexpected(planned.error());
  const InstallPlan& plan = *planned;

  if (plan.hosted) {
    const auto existing = games.Find("itch-" + game_id);
    const std::string cave = existing && !games.StoreInstallOf(existing->id)
                                 ? CaveAt(config, *profile_id, existing->install_path)
                                 : std::string();
    if (auto installed =
            InstallHosted(config, events, game_id, *numeric_id, *profile_id, *plan.hosted, cave);
        !installed)
      return installed;
    ItchImporter importer(config, games, events);
    if (auto imported = importer.Import(); !imported) return std::unexpected(imported.error());
    return {};
  }
  if (plan.external.empty())
    return Err("itch_no_build", "itch.io has no Linux or Windows build of this game");
  return InstallExternal(config, games, events, downloads, game_id, *numeric_id, *profile_id, plan);
}

}  // namespace mira::itch
