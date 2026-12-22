#include "itch/ItchInstaller.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <json.hpp>
#include <mutex>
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

// What an install under way has got to, kept until it's done or cancelled, so one that mirad's end
// or a failure cut short continues: {"upload", "cave", "id", "staging"} for butler's, or {"target",
// "done", "files", "download"} for one through the download queue.
constexpr const char* kNotesKey = "itch.installing";
std::mutex notes_mutex;

json NoteOf(const store::GameStore& games, const std::string& ref) {
  const std::lock_guard lock(notes_mutex);
  return core::JsonObject(json::parse(games.Secret(kNotesKey), nullptr, false), ref.c_str());
}

void SetNote(store::GameStore& games, const std::string& ref, const json& note) {
  const std::lock_guard lock(notes_mutex);
  json notes = json::parse(games.Secret(kNotesKey), nullptr, false);
  if (!notes.is_object()) notes = json::object();
  if (note.is_null()) {
    if (notes.erase(ref) == 0) return;
  } else {
    notes[ref] = note;
  }
  if (auto kept = games.SetSecret(kNotesKey, core::Dump(notes)); !kept)
    log::Warn("couldn't note the install of itch.io game {}: {}", ref, kept.error().message);
}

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

Result<void> InstallHosted(config::Config& config, store::GameStore& games, api::EventBus& events,
                           const std::string& ref, std::int64_t numeric_id, std::int64_t profile_id,
                           const Upload& upload, const std::string& cave_id) {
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
  const auto perform = [&](const std::string& id, const std::string& staging) {
    const Result<json> performed = CallLong(
        config, "Install.Perform", {{"id", id}, {"stagingFolder", staging}}, on_notification);
    if (!performed && ThisTaskCancelled()) {
      (void)Call(config, "Install.Cancel", {{"id", id}});
      SetNote(games, ref, nullptr);
    }
    return performed;
  };

  // The same install cut short before: butler continues from what its staging folder holds.
  const json note = NoteOf(games, ref);
  const std::string left = core::JsonString(note, "staging");
  std::error_code ec;
  if (!left.empty() && core::JsonInt(note, "upload") == upload.id &&
      core::JsonString(note, "cave") == cave_id && fs::is_directory(left, ec)) {
    const Result<json> continued = perform(core::JsonString(note, "id"), left);
    if (continued) return {};
    if (ThisTaskStop().stop_requested()) return std::unexpected(continued.error());
    log::Info("couldn't continue the install of itch.io game {} ({}); starting it over", ref,
              continued.error().message);
  }

  const Result<json> queued = Call(config, "Install.Queue", params);
  if (!queued) return std::unexpected(queued.error());
  const std::string install_id = core::JsonString(*queued, "id");
  const std::string staging_folder = core::JsonString(*queued, "stagingFolder");
  if (install_id.empty() || staging_folder.empty()) {
    return Err("itch_queue_failed", "Install.Queue didn't return an id/stagingFolder");
  }
  SetNote(
      games, ref,
      {{"upload", upload.id}, {"cave", cave_id}, {"id", install_id}, {"staging", staging_folder}});
  return perform(install_id, staging_folder).transform([](const json&) {});
}

// Waits for the download queue to install it, passing its progress on. Cancelling the install
// removes the download; mirad stopping leaves it, for the next start.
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
    if (ThisTaskStop().stop_requested() && !ThisTaskCancelled())
      return Err("shutting_down", "Mira closed while it was downloading.");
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
  json builds = json::array();
  for (const Upload& upload : plan.external)
    builds.push_back({{"id", upload.id}, {"updated_at", upload.updated_at}});
  json note = NoteOf(games, ref);
  if (note.value("builds", json()) != builds) note = {{"builds", builds}};
  fs::path target = core::JsonString(note, "target");  // where one cut short was going
  if (existing && !existing->install_path.empty()) {
    target = existing->install_path;  // an update goes over it
  } else if (target.empty()) {
    const fs::path parent = config::InstallParent(config, config.GetPath("itch.install_root"), ref);
    const std::string name = strings::FolderName(title);
    target = library::FreeName(parent / (name.empty() ? "game-" + ref : name));
  }

  // Each build is its own file, one after another into the same folder.
  note["target"] = target.string();
  for (auto i = static_cast<std::size_t>(core::JsonInt(note, "done")); i < links.size(); ++i) {
    // The queue keeps its own downloads over a restart.
    std::string download = core::JsonString(note, "download");
    const auto kept = downloads.Get(download);
    if (!kept || core::JsonString(*kept, "state") == "failed") {
      if (kept) (void)downloads.Remove(download);
      const Result<json> added = downloads.AddInto(title, {links[i]}, id, target, page.url);
      if (!added) return std::unexpected(added.error());
      download = core::JsonString(*added, "id");
      note["download"] = download;
      SetNote(games, ref, note);
    }
    const Result<json> finished = WaitForDownload(downloads, events, ref, download);
    if (!finished) {
      if (finished.error().code == codes::kCancelled) SetNote(games, ref, nullptr);
      return std::unexpected(finished.error());
    }
    if (i == 0) note["files"] = core::JsonArray(*finished, "files");
    note["done"] = i + 1;
    note.erase("download");
    SetNote(games, ref, note);
  }

  // What the update check compares against: the builds as they were, and the file it got.
  const json files = core::JsonArray(note, "files");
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
  SetNote(games, ref, nullptr);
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
    // One butler finished just before mirad went down: only its import is left.
    if (!games.Contains("itch-" + game_id) &&
        !core::JsonString(NoteOf(games, game_id), "staging").empty()) {
      if (ItchImporter(config, games, events).Import() && games.Contains("itch-" + game_id)) {
        SetNote(games, game_id, nullptr);
        return {};
      }
    }
    const auto existing = games.Find("itch-" + game_id);
    const std::string cave = existing && !games.StoreInstallOf(existing->id)
                                 ? CaveAt(config, *profile_id, existing->install_path)
                                 : std::string();
    if (auto installed = InstallHosted(config, games, events, game_id, *numeric_id, *profile_id,
                                       *plan.hosted, cave);
        !installed)
      return installed;
    ItchImporter importer(config, games, events);
    if (auto imported = importer.Import(); !imported) return std::unexpected(imported.error());
    SetNote(games, game_id, nullptr);
    return {};
  }
  if (plan.external.empty())
    return Err("itch_no_build", "itch.io has no Linux or Windows build of this game");
  return InstallExternal(config, games, events, downloads, game_id, *numeric_id, *profile_id, plan);
}

}  // namespace mira::itch
