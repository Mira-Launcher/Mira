#include "api/Services.h"

#include <fcntl.h>
#include <httplib.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

#include "achievements/Achievements.h"
#include "api/ErrorCodes.h"
#include "api/Http.h"
#include "config/Resolver.h"
#include "config/Schema.h"
#include "core/Command.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/LogHub.h"
#include "core/Paths.h"
#include "core/Timing.h"
#include "desktop/DesktopEntries.h"
#include "epic/EosOverlay.h"
#include "epic/Legendary.h"
#include "epic/Playtime.h"
#include "launchers/Launchers.h"
#include "library/AutoInstall.h"
#include "library/FolderTags.h"
#include "library/LaunchOptions.h"
#include "library/PrefixNaming.h"
#include "library/SafeFs.h"
#include "library/Scanner.h"
#include "library/ScriptPresets.h"
#include "library/SourceRegistry.h"
#include "library/SourceRemoval.h"
#include "library/Stores.h"
#include "metadata/MetadataFetcher.h"
#include "modmanagers/Purge.h"
#include "proc/ProcessIndex.h"
#include "runner/Exec.h"
#include "runner/ProtonRunner.h"
#include "runner/RefMigration.h"
#include "runner/RunnerRegistry.h"
#include "runner/RunnerUpdates.h"
#include "saves/Backups.h"
#include "saves/Manifest.h"
#include "saves/Match.h"
#include "saves/Saves.h"
#include "saves/remote/Apply.h"
#include "saves/remote/RemoteConfig.h"
#include "steam/Achievements.h"
#include "steam/GridArt.h"
#include "steam/QuietInstall.h"
#include "steam/SteamDetector.h"
#include "steam/SteamScanner.h"
#include "steam/SteamWebApi.h"
#include "stream/SunshineApps.h"

namespace mira::api {
namespace {

// Lets go of a claim when called, so a game can start while its saves, copied aside, upload.
std::function<void()> Releasing(proc::ProcessSupervisor::Reservation& claim) {
  return [&claim] { const proc::ProcessSupervisor::Reservation released = std::move(claim); };
}
using nlohmann::json;

// The files steam.sync_art wrote into Steam's folders.
std::filesystem::path SteamArtList(const config::Config& config) {
  return config.File().parent_path() / "steam-art.json";
}

// `sort_root`: the library folder (as config::LibraryRootTexts spells it) the game is sorted in, or
// null when its folder never moves. `folder_tags`: that folder's folder tags, or null while it
// isn't sorted. `folder`: the folder tag the game's folder is in, or null when none.
void AddSorting(json& record, const library::SortRules& rules, const model::Game& game) {
  record["sort_root"] = nullptr;
  record["folder_tags"] = nullptr;
  record["folder"] = nullptr;
  const std::filesystem::path root = library::SortRootOf(rules, game);
  if (root.empty()) return;
  for (std::size_t i = 0; i < rules.roots.size(); ++i) {
    if (rules.roots[i] == root) record["sort_root"] = rules.roots_as_written[i];
  }
  if (!library::SortsByTags(rules, root)) return;
  record["folder_tags"] = library::FolderTagsOf(rules, root);
  if (const std::string folder = library::FolderTagFor(rules, root, game.tags, game.folder_tag);
      !folder.empty())
    record["folder"] = folder;
}

}  // namespace

Services::Services(config::Config& config_in, store::GameStore& games_in, EventBus& events_in)
    : config(config_in),
      games(games_in),
      events(events_in),
      supervisor(games_in, events_in, config_in.GetInt("launch.stop_timeout_s")) {
  // Importers and the scanner publish bare records; this gives every game
  // event the same `running` and `art` as GET /v1/games.
  events.SetGameRecordHook([this](json& game) {
    if (!game.contains("art")) Decorate(game);  // a Record() already is
  });
  events.SetArtHook([this](const std::string& id) { return games.Metadata().ArtVersions(id); });
  events.SetFilter([this](std::string& type, json& payload, bool live) {
    if (live && config.GetBool("stream.serve_games") &&
        (type.starts_with("game.") || type.starts_with("games.")))
      SyncServedGames();
    return FilterEvent(type, payload, live);
  });
  supervisor.SetExitHook([this](const std::string& id) {
    display.Stop(id);
    {
      std::vector<std::filesystem::path> files;
      {
        const std::lock_guard lock(exit_files_mutex_);
        if (auto found = exit_files_.extract(id)) files = std::move(found.mapped());
      }
      std::error_code ec;
      for (const std::filesystem::path& file : files) std::filesystem::remove(file, ec);
    }
    StopSharedIfIdle(id);
    RefreshAchievementsAfterPlay(id);
    if (config.GetBool("epic.sync_playtime") && id.starts_with("epic-"))
      playtime_sends.Post([this, id] { epic::SendPlaytime(config, games, id); });
    // Its tags may have changed while it ran.
    SavesAfterPlay(id, [this, id] { SortByTags({id}); });
  });
  fetches.OnNewGameFetched([this](const std::string& id) { TagFromSteam(id); });
  fetches.KeepFor([this](const std::string& id) {
    return games.Find(id).has_value() ||
           std::ranges::any_of(games.Removed(), [&](const auto& gone) { return gone.id == id; });
  });
  library_roots_ = config::LibraryRoots(config);
  mira_folders_ = config.GetPathArray("mira_folders");
}

void Services::TagFromSteam(const std::string& id) {
  if (!config.GetBool("tags.steam") || !config.GetBool("tags.steam_new_games")) return;
  // Its title may not be the one it was found by; confirming it fetches again.
  if (const auto game = games.Find(id); !game || game->status == model::GameStatus::NotSetUp)
    return;
  const json record = games.Metadata().Read(id);
  const json steam =
      record.contains("steam_tags") ? record["steam_tags"].value("tags", json()) : json();
  if (!steam.is_array() || steam.empty()) return;
  // The user's tags as the library spells them: the other games' and the folder tags.
  std::vector<std::string> mine = config.GetStringArray("tags.folders");
  const auto library = games.Snapshot();
  for (const model::Game& game : *library) {
    if (game.id == id) continue;
    for (const std::string& tag : game.tags) {
      if (library::SameTag(tag, "favorite") || library::SameTag(tag, "hidden") ||
          library::SameTag(tag, "app"))
        continue;
      if (std::ranges::none_of(mine,
                               [&](const std::string& m) { return library::SameTag(m, tag); }))
        mine.push_back(tag);
    }
  }
  bool added = false;
  auto updated = games.Update(id, [&](model::Game& game) {
    for (const json& name : steam) {
      if (!name.is_string()) continue;
      const auto known = std::ranges::find_if(
          mine, [&](const std::string& m) { return library::SameTag(m, name.get<std::string>()); });
      if (known == mine.end() || std::ranges::any_of(game.tags, [&](const std::string& t) {
            return library::SameTag(t, *known);
          }))
        continue;
      game.tags.push_back(*known);
      added = true;
    }
  });
  if (!updated || !added) return;
  events.Publish("game.updated", Record(*updated));
  SortByTags({id});
}

Services::~Services() {
  events.SetGameRecordHook(nullptr);
  events.SetArtHook(nullptr);
  events.SetFilter(nullptr);
  BeginStopping();
  if (external_watch_.joinable()) external_watch_.join();
  supervisor.Stop();  // a tool's exit callback uses members destroyed before it
  // Their tasks report to `jobs`, which is destroyed before the lanes are.
  for (Lane* lane : {&tricks, &artwork_selects, &artwork_thumbs, &operations, &steam_installs,
                     &installs, &achievements, &achievement_icons, &served_games, &playtime_sends,
                     &saves, &folder_sorts, &catalog_checks})
    lane->Stop();
}

bool Services::Conceals(const model::Game& game) const {
  return store::IsHidden(game) && hidden.Locked();
}

bool Services::Conceals(const store::RemovedGame& game) const {
  return store::IsHidden(game) && hidden.Locked();
}

bool Services::Conceals(const std::string& id) const {
  // Something on disk (a found archive, the job extracting it) by its path.
  if (id.starts_with('/') && hidden.Locked())
    return std::ranges::contains(std::filesystem::path(id),
                                 std::filesystem::path(library::kHiddenFolder));
  return !id.empty() && hidden.Locked() && games.IsHiddenKey(id);
}

void Services::LockHidden() {
  if (!hidden.Lock()) return;
  events.Refilter();
  PublishHiddenState();
}

json Services::HiddenState() const {
  return {{"password", hidden.HasPassword()}, {"locked", hidden.Locked()}};
}

void Services::PublishHiddenState() {
  events.Publish("hidden.changed", HiddenState());
}

void Services::LockHiddenWhenIdle() {
  if (hidden.Locked() || !hidden.HasPassword()) return;
  if (supervisor.AnyRunning()) return hidden.Touch();  // playing isn't idle
  const std::int64_t minutes = config.GetInt("hidden.lock_after_minutes");
  if (minutes > 0 && hidden.Idle() >= std::chrono::minutes(minutes)) LockHidden();
}

bool Services::FilterEvent(std::string& type, json& payload, bool live) {
  if (!payload.is_object()) return true;
  const auto text = [&](const char* key) {
    const auto found = payload.find(key);
    return found != payload.end() && found->is_string() ? found->get<std::string>() : std::string();
  };

  // A job's events after job.started carry only its id.
  if (type.starts_with("job.")) {
    // Its own target first: a replay after a lock comes when the live map has dropped it.
    std::string target = text("target");
    const std::string id = text("id");
    {
      std::lock_guard lock(job_targets_mutex_);
      if (type == "job.started" && live) job_targets_[id] = target;
      if (const auto found = job_targets_.find(id); target.empty() && found != job_targets_.end())
        target = found->second;
      if ((type == "job.finished" || type == "job.failed") && live) job_targets_.erase(id);
    }
    // A progress replay of an ended job: the registry keeps it a while.
    if (target.empty())
      if (const auto job = jobs.Find(id)) target = job->value("target", std::string());
    return !Conceals(target);
  }
  if (!hidden.Locked()) return true;

  // Removals pass: a client drops what it has, and a just-hidden game has to leave it.
  if (type == "game.removed" || type == "games.removed" || type == "library.hidden_changed")
    return true;

  if (const auto games_list = payload.find("games");
      games_list != payload.end() && games_list->is_array()) {
    std::vector<std::string> concealed;
    json kept = json::array();
    const std::set<std::string> hidden_keys = games.HiddenKeys();
    for (json& game : *games_list) {
      const std::string id = game.is_object() ? game.value("id", std::string()) : std::string();
      if (!id.empty() && hidden_keys.contains(id)) {
        concealed.push_back(id);
      } else {
        kept.push_back(std::move(game));
      }
    }
    *games_list = std::move(kept);
    if (type == "games.updated" && live && !concealed.empty())
      events.Publish("games.removed", {{"ids", concealed}});
    return !games_list->empty() || concealed.empty();
  }

  const std::string id = text("id");
  if (Conceals(id)) {
    // A game hidden while locked leaves every client.
    if ((type == "game.updated" || type == "game.added") && live) {
      type = "game.removed";
      payload = {{"id", id}};
      return true;
    }
    return false;
  }
  if (Conceals(text("game_id"))) return false;
  if (type.starts_with("library.archive_") && Conceals(text("path"))) return false;
  if (const std::string source = text("source"), ref = text("ref"); !source.empty() && !ref.empty())
    return !Conceals(source + "-" + ref);
  return true;
}

void Services::BeginStopping() {
  {
    // Under the lock, so the watcher can't check the flag and then miss the wake.
    const std::lock_guard lock(stop_mutex_);
    stopping.store(true, std::memory_order_relaxed);
  }
  stop_wake_.notify_all();
  {
    const std::lock_guard lock(saves_doing_mutex_);  // so a launch can't check, then miss it
  }
  store_installs.ForgetTries();
  saves_done_.notify_all();  // launches waiting for saves work
  events.WakeWaiters();      // open event streams
}

void Services::StartExternalWatch() {
  external_watch_ = std::thread(&Services::WatchExternalGames, this);
}

void Services::ReloadSettings() {
  auto changed = config.Reload();
  if (!changed) {
    log::Warn("{}", changed.error().message);
    events.PublishNotification(
        model::NotifyLevel::Error,
        std::format("{}. {}", changed.error().message, changed.error().hint));
    return;
  }
  if (const auto problems = config.TakeEditProblems(); !problems.empty()) {
    std::string list;
    for (const std::string& problem : problems) list += (list.empty() ? "" : "; ") + problem;
    events.PublishNotification(
        model::NotifyLevel::Warning,
        std::format("Part of the edit to settings.toml isn't used: {}.", list),
        {{"persistent", true}});
  }
  if (changed->empty()) return;  // Mira's own save, or an edit that changed no setting
  log::Info("settings.toml was edited: {} setting(s) changed", changed->size());
  SettingsChanged(*changed);
}

void Services::SettingsChanged(const std::vector<std::string>& keys) {
  // The window's layout and the GUI's own choices ("frontend") change nothing mirad does: a resize
  // or zoom saved mustn't reset catalog backoff or resync desktop entries.
  if (std::ranges::any_of(keys, [](const std::string& key) { return key != "frontend"; }))
    ApplySettings(keys);
  // What changed, with the values a client can apply without asking again (never a secret's).
  json values = json::object();
  for (const std::string& key : keys) {
    const config::Entry* entry = config::Schema::Instance().Find(key);
    if (entry != nullptr && !entry->is_secret) values[key] = config.Get(key);
  }
  events.Publish("config.changed",
                 {{"keys", keys}, {"values", values}, {"frontend", config.FrontendSettings()}});
}

void Services::ApplySettings(const std::vector<std::string>& keys) {
  catalogs.SettingsChanged();
  // Another key or account: Steam's stored owned list was someone else's answer, as after a
  // sign-in.
  if (std::ranges::any_of(keys, [](const std::string& key) {
        return key == "steam.web_api_key" || key == "steam.steamid64";
      })) {
    catalogs.SignedOut("steam");
    games.Metadata().DropCatalog("steam");
  }
  if (std::ranges::any_of(keys, [](const std::string& key) {
        return key == "other_folders" || key == "mira_folders";
      }))
    MarkLeftRootsMissing();
  if (std::ranges::contains(keys, std::string("mira_folders"))) ResetInstallRootsOfRemoved();
  if (std::ranges::contains(keys, std::string("log.level")))
    log::SetLevel(config.GetString("log.level"));
  if (std::ranges::contains(keys, std::string("launch.stop_timeout_s")))
    supervisor.SetStopTimeout(config.GetInt("launch.stop_timeout_s"));
  if (std::ranges::contains(keys, std::string("epic.eos_overlay")))
    operations.Post([this] { EnsureEosOverlay(); });
  if (std::ranges::any_of(
          keys, [](const std::string& key) { return key.starts_with("desktop_entries."); }))
    SyncDesktopEntries();
  if (std::ranges::contains(keys, std::string("stream.serve_games"))) SyncServedGames();
  // Sorting folders are watched like the roots, and games move to match the new folders.
  if (std::ranges::any_of(keys, [](const std::string& key) {
        return key == "other_folders" || key == "mira_folders" || key == "tags.folders" ||
               key == "tags.sorted_roots";
      })) {
    SortingChanged();
  }
  // A new SteamGridDB key, or fetching turned back on: the games still without a cover get one.
  const bool new_key = std::ranges::contains(keys, std::string("steamgriddb.api_key")) &&
                       !config.GetString("steamgriddb.api_key").empty();
  if (new_key || (std::ranges::contains(keys, std::string("metadata.fetch")) &&
                  config.GetBool("metadata.fetch"))) {
    for (const model::Game& game : games.All()) {
      // A cover Steam's CDN stood in for (no key yet) is replaced; a picked one is kept.
      const nlohmann::json art = games.Metadata().Read(game.id).value("artwork", nlohmann::json{});
      const bool stand_in = new_key && art.is_object() && art.value("source", "") == "steam_cdn" &&
                            !art.value("chosen", false);
      if (stand_in || !games.Metadata().ArtVersions(game.id).contains("cover"))
        fetches.Enqueue(config, events, game, /*force=*/true, /*announce=*/false);
    }
  }
  // Another Steam folder: its libraries are watched and its games imported, not the old one's.
  if (std::ranges::contains(keys, std::string("steam.root"))) {
    if (on_roots_changed) on_roots_changed();
    if (games.Source("steam").enabled && steam::FindSteamRoot(config)) ScanSteamLater();
  }
  if (std::ranges::contains(keys, std::string("steam.sync_art"))) {
    if (config.GetBool("steam.sync_art")) {
      for (const model::Game& game : games.All()) SyncSteamArt(game.id);
    } else if (const auto root = steam::FindSteamRoot(config)) {
      if (auto removed = steam::RemoveGridArt(*root, SteamArtList(config)); !removed)
        log::Warn("could not take Mira's art out of Steam: {}", removed.error().message);
    }
  }
}

void Services::RefetchIfIdentityChanged(const model::Game& before, const model::Game& after) {
  // Checked first: a batch edit calls this for every game, and most change neither.
  if (before.name == after.name && before.overrides == after.overrides) return;
  // Fetched even with automatic fetching off: the user just said which game it is.
  const auto identity = [this](const model::Game& game) {
    const config::Resolver resolved(config, game.overrides);
    return std::tuple(game.name, resolved.GetInt("metadata.steam_appid"),
                      resolved.GetInt("metadata.steamgriddb_id"));
  };
  if (identity(before) != identity(after))
    fetches.Enqueue(config, events, after, /*force=*/true, /*announce=*/false);
}

void Services::SyncDesktopEntries() {
  if (auto synced = desktop::DesktopEntries(config, games.Metadata()).Sync(games.All()); !synced) {
    log::Warn("could not update application menu entries: {}", synced.error().message);
  }
}

void Services::SyncDesktopEntry(const std::string& game_id) {
  if (auto synced =
          desktop::DesktopEntries(config, games.Metadata()).SyncOne(game_id, games.Find(game_id));
      !synced) {
    log::Warn("could not update the application menu entry of {}: {}", game_id,
              synced.error().message);
  }
}

void Services::SyncServedGames() {
  if (served_games_pending_.exchange(true)) return;
  served_games.Post([this] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // a scan changes many at once
    served_games_pending_ = false;
    if (auto synced = stream::SyncSunshineApps(config, games.Metadata(), games.All(),
                                               games.Dir() / "stream-covers");
        !synced) {
      log::Warn("could not update Sunshine's app list: {}", synced.error().message);
    }
  });
}

bool Services::StopPendingLaunch(const std::string& id) {
  if (supervisor.ReservedFor(id) != "launched") return false;
  const std::lock_guard lock(launch_stops_mutex_);
  launch_stops_.insert(id);
  return true;
}

bool Services::TakeLaunchStop(const std::string& id) {
  const std::lock_guard lock(launch_stops_mutex_);
  return launch_stops_.erase(id) > 0;
}

void Services::SyncSteamArt(const std::string& game_id) {
  constexpr std::string_view kPrefix = "steam-";
  if (!game_id.starts_with(kPrefix) || !config.GetBool("steam.sync_art")) return;
  const auto root = steam::FindSteamRoot(config);
  if (!root) return;
  // Only picks: Mira's automatic art for a Steam game is Steam's own.
  const nlohmann::json info = games.Metadata().Read(game_id);
  steam::GridPicks picks;
  for (const auto& [slot, key] : {std::pair{"cover", "artwork"}, std::pair{"hero", "hero"},
                                  std::pair{"logo", "logo"}, std::pair{"icon", "icon"}}) {
    if (!info.contains(key) || !info[key].is_object() || !info[key].value("chosen", false))
      continue;
    if (auto art = games.Metadata().ArtFor(game_id, slot)) picks[slot] = art->file;
  }
  if (auto synced =
          steam::SyncGridArt(*root, game_id.substr(kPrefix.size()), picks, SteamArtList(config));
      !synced) {
    log::Warn("could not put {}'s art into Steam: {}", game_id, synced.error().message);
  }
}

void Services::AfterImport(const std::vector<model::Game>& added) {
  SyncDesktopEntries();
  QueueMetadata(added);
}

nlohmann::json Services::FinishImport(const std::string& source,
                                      const library::ImportSummary& summary) {
  // A store lists only what's installed, so a game uninstalled in its own client would stay Ready.
  std::vector<std::string> uninstalled;
  for (const model::Game& game : games.All()) {
    const bool settled =
        game.status == model::GameStatus::Ready || game.status == model::GameStatus::Missing;
    if (game.source != source || !settled || game.install_path.empty() ||
        supervisor.IsRunning(game.id)) {
      continue;
    }
    const std::filesystem::path folder = game.install_path;
    std::error_code ec;
    if (std::filesystem::exists(game.exe_path.empty() ? folder : folder / game.exe_path, ec) || ec)
      continue;
    // Left out of the store's list while the folder it was in is still there: uninstalled, so it
    // moves to the store's Not installed list, keeping what the user set on it. Otherwise (a disk
    // not mounted) it's only missing for now.
    if (summary.lists_installed && !summary.listed.contains(game.id) &&
        std::filesystem::is_directory(folder.parent_path(), ec)) {
      uninstalled.push_back(game.id);
      continue;
    }
    if (game.status != model::GameStatus::Ready || game.exe_path.empty()) continue;
    // Rechecked under the store lock: an install may have started on it since the snapshot.
    const auto still = [&](const model::Game& g) {
      return g.status == game.status && g.install_path == game.install_path &&
             g.exe_path == game.exe_path;
    };
    if (auto missing = games.UpdateMany({game.id},
                                        [&](model::Game& g) {
                                          if (!still(g)) return false;
                                          g.status = model::GameStatus::Missing;
                                          return true;
                                        });
        missing && !missing->empty()) {
      events.Publish("game.updated", model::ToJson(missing->front()));
    }
  }
  std::erase_if(uninstalled, [&](const std::string& id) {
    const auto now = games.Find(id);
    return !now ||
           (now->status != model::GameStatus::Ready && now->status != model::GameStatus::Missing);
  });
  if (auto removed = games.RemoveMany(uninstalled); removed && !removed->empty()) {
    for (const std::string& id : *removed) SyncDesktopEntry(id);
    events.Publish("games.removed", {{"ids", *removed}});
  }
  games.MarkSourceAdded(source, true);
  events.Publish("sources.changed", {{"source", source}});
  AfterImport(summary.added_games);
  return {{"added", summary.added}, {"updated", summary.updated}};
}

void Services::OfferNewPrograms(const std::string& game_id, const std::string& by,
                                const std::set<std::filesystem::path>& before) {
  const auto game = games.Find(game_id);
  if (!game || game->data_dir.empty()) return;
  // Real, as NewPrograms' paths are.
  std::error_code ec;
  std::filesystem::path prefix = std::filesystem::weakly_canonical(game->data_dir, ec);
  if (ec) prefix = std::filesystem::path(game->data_dir).lexically_normal();
  if (!prefix.has_filename()) prefix = prefix.parent_path();  // a trailing slash
  // Ones the game already starts are left out.
  const auto full = [&](const std::string& exe) {
    return (std::filesystem::path(game->install_path) / exe).lexically_normal();
  };
  std::set<std::filesystem::path> known = {full(game->exe_path)};
  for (const library::LaunchOption& option : library::LaunchOptions(*game))
    known.insert(full(library::FillLaunchPlaceholders(option.exe, *game, false)));
  json programs = json::array();
  for (const library::InstalledApp& app : library::NewPrograms(config, prefix, before)) {
    const std::filesystem::path exe = (app.dir / app.exe_path).lexically_normal();
    if (known.contains(exe)) continue;
    // In the prefix by {prefix}, so it still points there once the prefix moves.
    const std::filesystem::path in_prefix = exe.lexically_relative(prefix);
    programs.push_back({{"name", exe.stem().string()},
                        {"exe", in_prefix.empty() || *in_prefix.begin() == ".."
                                    ? exe.string()
                                    : "{prefix}/" + in_prefix.string()}});
  }
  if (programs.empty()) return;
  log::Info("{} installed {} program(s) into {}'s prefix", by, programs.size(), game_id);
  events.Publish("game.programs_found", {{"id", game_id}, {"by", by}, {"programs", programs}});
}

Services::RecordSettings Services::CurrentRecordSettings() const {
  return {.rules = library::SortRules(config)};
}

json Services::Record(const model::Game& game, const RecordSettings* settings) {
  json record = model::ToJson(game);
  AddRecordFields(record, game, settings != nullptr ? *settings : CurrentRecordSettings());
  return record;
}

void Services::Decorate(json& record) {
  AddRecordFields(record, model::GameFromJson(record), CurrentRecordSettings());
}

void Services::AddRecordFields(json& record, const model::Game& game,
                               const RecordSettings& settings) {
  // So a client can resync after a reconnect.
  record["running"] = supervisor.IsRunning(game.id);
  record["tools"] = json::array();
  for (const proc::ProcessSupervisor::Tool& tool : supervisor.Tools(game.id))
    record["tools"].push_back({{"id", tool.id}, {"name", tool.name}});
  record["art"] = games.Metadata().ArtVersions(game.id);
  if (std::string page = library::StorePage(games, game); !page.empty())
    record["store_url"] = std::move(page);
  AddSorting(record, settings.rules, game);
  if (game.source == "steam") {
    const std::lock_guard lock(steam_others_mutex_);
    if (steam_others_.contains(game.id)) record["owned_by_other_account"] = true;
    // Steam is updating it; it still launches, through Steam.
    if (steam_updating_.contains(game.id) && game.status == model::GameStatus::Ready)
      record["status"] = "updating";
    if (steam_update_waiting_.contains(game.id)) {
      record["update_waiting"] = true;
      // Steam installs a queued update before it starts the game.
      if (config::Resolver(config, game.overrides).GetString("steam.launch_mode") == "steam")
        record["play_updates"] = true;
    }
  }
}

// Picks up games started outside Mira (the Steam client, a running launcher) so
// they show as playing and count playtime.
void Services::WatchExternalGames() {
  constexpr auto kScanEvery = std::chrono::seconds(3);
  constexpr auto kIdleScanEvery =
      std::chrono::seconds(15);  // no Steam or launcher games to look for
  proc::ProcessIndex index;
  auto wait = kScanEvery;
  struct Candidate {
    model::Game game;
    std::string appid;    // Steam
    std::string win_dir;  // launcher
  };
  std::vector<Candidate> candidates;
  // Rebuilt only when the library or settings change: resolving every Steam game's settings
  // each pass costs more than the /proc scan itself.
  std::optional<std::pair<std::uint64_t, std::uint64_t>> built_for;
  for (;;) {
    {
      std::unique_lock lock(stop_mutex_);
      const auto stopped = [this] { return stopping.load(std::memory_order_relaxed); };
      if (stop_wake_.wait_for(lock, core::Waited(wait), stopped)) return;
    }
    Guarded("the watch for games started elsewhere", [&] {
      LockHiddenWhenIdle();
      RetryRemoteSyncs();
      const bool steam_uninstalling = CheckSteamUninstalls();

      const std::pair revisions{games.Revision(), config.Revision()};
      if (built_for != revisions) {
        built_for = revisions;
        candidates.clear();
        const auto library = games.Snapshot();
        for (const model::Game& game : *library) {
          if (game.runner_ref.starts_with("steam:")) {
            if (config::Resolver(config, game.overrides).GetBool("steam.track_process")) {
              candidates.push_back({game, game.runner_ref.substr(6), ""});
            }
          } else if (launchers::Find(game.source) && !game.data_dir.empty()) {
            candidates.push_back({game, "", launchers::TrackedPath(game)});
          }
        }
      }
      wait = candidates.empty() && !steam_uninstalling ? kIdleScanEvery : kScanEvery;
      if (candidates.empty()) return;  // nothing to watch: don't touch /proc

      index.Refresh();
      std::set<std::string> steam_running;
      for (const auto& [pid, info] : index.Processes()) {
        if (!info.steam_launch.empty()) steam_running.insert(info.steam_launch);
      }
      const auto post_script = [&](const model::Game& game) {
        // Not its post-exit steps: started outside Mira, the game never ran its pre-launch ones.
        return library::OwnScript(
            config::Resolver(config, game.overrides).GetString("launch.post_script"),
            game.install_path);
      };
      const auto post_timeout = [&](const model::Game& game) {
        return config::Resolver(config, game.overrides).GetInt("launch.post_timeout_s");
      };
      for (const Candidate& candidate : candidates) {
        // A reserved game is mid-launch (or move/delete); the next pass sees it.
        if (supervisor.IsRunning(candidate.game.id) ||
            !supervisor.ReservedFor(candidate.game.id).empty())
          continue;
        if (!candidate.appid.empty()) {
          if (!steam_running.contains(candidate.appid)) continue;
          if (supervisor.TrackSteamLaunch(candidate.game, candidate.appid,
                                          post_script(candidate.game),
                                          post_timeout(candidate.game))) {
            events.Publish("game.launched",
                           {{"id", candidate.game.id}, {"via", "steam"}, {"tracked", true}});
          }
          continue;
        }
        const bool running = std::ranges::any_of(index.Processes(), [&](const auto& item) {
          return proc::InPrefix(item.second.prefix, candidate.game.data_dir) &&
                 proc::UnderWindowsPath(item.second.argv0, candidate.win_dir);
        });
        if (running && supervisor.TrackLauncherLaunch(candidate.game, candidate.win_dir, 10,
                                                      post_script(candidate.game),
                                                      post_timeout(candidate.game))) {
          events.Publish("game.launched",
                         {{"id", candidate.game.id}, {"via", "launcher"}, {"tracked", true}});
        }
      }
    });
  }
}

void Services::QueueMetadata(const std::vector<model::Game>& games) {
  for (const model::Game& game : games) fetches.EnqueueNew(config, events, game);
}

library::ScanSummary Services::Scan() {
  if (config.GetBool("metadata.fetch")) AwaitFirstSaveManifest();
  std::unique_lock lock(scan_mutex_);
  while (scan_.valid()) {
    const std::shared_future<library::ScanSummary> running = scan_;
    const bool current = scan_settings_ == config.Revision();
    lock.unlock();
    if (current) return running.get();
    running.wait();  // it began with other library folders, so it doesn't answer this one
    lock.lock();
  }
  scan_settings_ = config.Revision();
  std::promise<library::ScanSummary> done;
  scan_ = done.get_future().share();
  lock.unlock();
  try {
    library::Scanner scanner(config, games, events);
    scanner.UseUnclearMoves(unclear_moves);
    scanner.UseMetadataQueue(fetches);
    scanner.UseInstallLane(installs);
    scanner.UseRunningCheck([this](const std::string& id) { return supervisor.IsRunning(id); });
    library::ScanSummary summary = scanner.ScanAll();
    SyncServedGames();  // also what changed while mirad was off
    QueueMetadata(summary.added_games);
    lock.lock();
    scan_ = {};
    lock.unlock();
    done.set_value(summary);
    return summary;
  } catch (...) {
    // Waiters get the same failure rather than waiting forever.
    lock.lock();
    scan_ = {};
    lock.unlock();
    done.set_exception(std::current_exception());
    throw;
  }
}

void Services::ReconcileSessions() {
  supervisor.Reconcile();
  // A game still running that changed the monitor keeps it changed until it exits.
  for (const std::string& id : supervisor.RunningIds()) {
    const auto game = games.Find(id);
    if (!game) continue;
    const config::Resolver resolver(config, game->overrides);
    if (resolver.GetBool("display.hdr") || !resolver.GetString("display.resolution").empty())
      display.Adopt(id);
  }
  // A client that stayed open across a restart asks for every game once it reconnects, which
  // clears games the old daemon showed as running.
}

JobRegistry::Work Services::OneImportAtATime(const std::string& target, JobRegistry::Work work) {
  std::shared_ptr<std::mutex> lock;
  {
    const std::lock_guard guard(import_locks_mutex_);
    auto& slot = import_locks_[target];
    if (!slot) slot = std::make_shared<std::mutex>();
    lock = slot;
  }
  return [lock, work = std::move(work)](JobRegistry::Progress& progress) {
    const std::lock_guard held(*lock);
    // Cancelled while the one before it ran.
    if (ThisTaskCancelled() || ThisTaskStop().stop_requested())
      return Result<json>(Err(codes::kCancelled, "Cancelled"));
    return work(progress);
  };
}

void Services::StartJob(const httplib::Request& req, httplib::Response& res,
                        const std::string& kind, const std::string& target,
                        const std::string& label, JobRegistry::Work work, Lane* lane,
                        std::function<void()> cancelled) {
  if (kind == "import") work = OneImportAtATime(target, std::move(work));
  const std::string id = jobs.Start(kind, target, label, std::move(work),
                                    req.get_param_value("job"), lane, std::move(cancelled));
  SendJson(res, {{"status", "running"}, {"job", id}}, 202);
}

Result<json> Services::RefreshMetadata(std::vector<model::Game> games,
                                       JobRegistry::Progress& progress) {
  struct Tally {
    std::mutex mutex;
    std::condition_variable changed;
    int done = 0;
    int failed = 0;
  };
  const auto tally = std::make_shared<Tally>();
  const int total = static_cast<int>(games.size());
  progress.Report(0, total);
  for (model::Game& game : games) {
    fetches.Enqueue(config, events, std::move(game), /*force=*/true, /*announce=*/false,
                    [tally](bool ok) {
                      std::lock_guard lock(tally->mutex);
                      ++tally->done;
                      if (!ok) ++tally->failed;
                      tally->changed.notify_all();
                    });
  }
  std::unique_lock lock(tally->mutex);
  int reported = 0;
  while (tally->done < total) {
    // Polled, so quitting mid-refresh doesn't wait out every fetch still queued.
    if (stopping.load(std::memory_order_relaxed)) {
      return Err("shutting_down", "mirad stopped before the refresh finished");
    }
    // Cancelled: the fetches already queued still land; the job stops waiting on them.
    if (ThisTaskStop().stop_requested()) return Err(codes::kCancelled, "Cancelled");
    tally->changed.wait_for(lock, std::chrono::milliseconds(250));
    if (tally->done == reported) continue;
    reported = tally->done;
    lock.unlock();
    progress.Report(reported, total);
    lock.lock();
  }
  return json{{"refreshed", total - tally->failed}, {"failed", tally->failed}};
}

Result<json> Services::ScanSteam() {
  for (;;) {
    steam_rescan_ = false;
    // Uninstalls Mira handed to Steam first, so they go with the choices made for them.
    CheckSteamUninstalls();
    steam::SteamScanner scanner(config, games, events);
    auto summary = scanner.Scan();
    if (!summary) return std::unexpected(summary.error());
    if (const auto root = steam::FindSteamRoot(config)) {
      std::set<std::string> others;
      for (const std::string& appid : steam::OwnedByOthers(*root, steam::LocalSteamId(config)))
        others.insert("steam-" + appid);
      std::set<std::string> updating;
      std::set<std::string> waiting;
      for (const steam::SteamApp& app : scanner.Apps()) {
        if (app.updating) updating.insert("steam-" + app.appid);
        if (app.update_waiting) waiting.insert("steam-" + app.appid);
      }
      std::set<std::string> changed;
      {
        const std::lock_guard lock(steam_others_mutex_);
        std::ranges::set_symmetric_difference(updating, steam_updating_,
                                              std::inserter(changed, changed.end()));
        std::ranges::set_symmetric_difference(waiting, steam_update_waiting_,
                                              std::inserter(changed, changed.end()));
        steam_others_ = std::move(others);
        steam_updating_ = std::move(updating);
        steam_update_waiting_ = std::move(waiting);
      }
      // Their status reads Updating, Update ready or Ready again.
      for (const std::string& id : changed)
        if (const auto game = games.Find(id)) events.Publish("game.updated", Record(*game));
    }
    auto finished = FinishImport("steam", *summary);
    // A change seen while this one ran may have come after Steam's folders were read.
    if (!steam_rescan_) return finished;
  }
}

void Services::ScanSteamLater() {
  if (jobs.RunningFor("steam")) {
    steam_rescan_ = true;
    return;
  }
  jobs.Start("import", "steam", "Importing from Steam",
             OneImportAtATime("steam", [this](JobRegistry::Progress& progress) {
               progress.Uncancellable();
               return ScanSteam();
             }));
}

namespace {
constexpr const char* kQueuedInstallsKey = "installs.queued";
}  // namespace

void Services::KeepQueuedInstall(const std::string& id, const json& request) {
  const std::lock_guard lock(queued_installs_mutex_);
  json kept = json::parse(games.Secret(kQueuedInstallsKey), nullptr, false);
  if (!kept.is_object()) kept = json::object();
  if (request.is_null()) {
    kept.erase(id);
  } else {
    kept[id] = request;
  }
  if (auto done = games.SetSecret(kQueuedInstallsKey, core::Dump(kept)); !done)
    log::Warn("couldn't save the queued installs: {}", done.error().message);
}

std::string Services::QueueInstall(const std::string& id, bool interactive,
                                   const std::optional<std::filesystem::path>& installer,
                                   const std::optional<std::filesystem::path>& target,
                                   const std::string& requested_job) {
  const auto game = games.Find(id);
  KeepQueuedInstall(id, {{"interactive", interactive},
                         {"installer", installer ? json(installer->string()) : json(nullptr)},
                         {"target", target ? json(target->string()) : json(nullptr)}});
  return jobs.Start(
      "install", id, "Installing " + (game ? game->name : id),
      [this, id, interactive, installer, target](JobRegistry::Progress&) -> Result<json> {
        if (ThisTaskStop().stop_requested()) {  // mirad stopping: stays queued for the next start
          library::CancelInstall(id);
          return std::unexpected(Error{"cancelled", "Cancelled", "", {}});
        }
        KeepQueuedInstall(id, nullptr);
        if (auto done = library::RunInstall(
                config, games, events, &fetches, id,
                interactive ? library::InstallMode::kInteractive : library::InstallMode::kAuto,
                installer, target);
            !done) {
          return std::unexpected(done.error());
        }
        return json{{"id", id}};
      },
      requested_job, &operations, [this, id] {  // cancelled before it ran
        KeepQueuedInstall(id, nullptr);
        library::CancelInstall(id);
      });
}

void Services::ResumeInstalls() {
  json kept;
  {
    const std::lock_guard lock(queued_installs_mutex_);
    kept = json::parse(games.Secret(kQueuedInstallsKey), nullptr, false);
  }
  if (!kept.is_object()) return;
  for (const auto& [id, request] : kept.items()) {
    const auto game = games.Find(id);
    const bool installer = request.is_object() && request.value("installer", json()).is_string();
    const bool waits = game && (model::WaitsFor(*game, model::SetupStep::Install) ||
                                (installer && game->status == model::GameStatus::NotSetUp));
    if (!waits || !library::BeginInstall(id)) {
      KeepQueuedInstall(id, nullptr);
      continue;
    }
    const auto path = [&](const char* key) -> std::optional<std::filesystem::path> {
      const json value = request.value(key, json());
      if (!value.is_string()) return std::nullopt;
      return std::filesystem::path(value.get<std::string>());
    };
    QueueInstall(id, request.value("interactive", false), path("installer"), path("target"));
  }
}

void Services::ProvisionLater(const model::Game& game, bool sort_after) {
  jobs.Start(
      "provision", game.id, "Setting up " + game.name,
      [this, id = game.id, sort_after](JobRegistry::Progress&) -> Result<json> {
        const auto current = games.Find(id);
        if (!current) return Err(codes::kGameNotFound, "the game was removed");
        // Stopped by mirad stopping: still Setting up, so the next start sets it up.
        if (ThisTaskStop().stop_requested()) return Err(codes::kCancelled, "Cancelled");
        // A scan is setting it up already, or it's being moved or deleted.
        const auto hold = library::HoldForSetup(id);
        if (!hold) return Record(*current);
        // A move, sort or delete waits out the setup, or the prefix would split.
        std::optional<proc::ProcessSupervisor::Reservation> claim;
        if (auto taken = Claim(id, "set up"); taken) claim.emplace(std::move(*taken));
        const model::Game provisioned = runner::RunnerRegistry(config).ProvisionGame(*current);
        auto saved = games.Update(id, [&](model::Game& g) {
          runner::TakeRunner(g, provisioned);
          g.status = provisioned.status;
          g.last_error = provisioned.last_error;
        });
        if (!saved) return std::unexpected(saved.error());
        SyncDesktopEntry(id);
        json record = Record(*saved);
        events.Publish("game.updated", record);
        claim.reset();
        if (sort_after) SortByTags({id});
        if (saved->status != model::GameStatus::Ready)
          return Err("provision_failed", saved->last_error);
        return record;
      },
      std::string(), &operations,
      // Cancelled by the user: not left showing "Setting up".
      [this, id = game.id] {
        if (auto saved =
                games.Update(id, [](model::Game& g) { g.status = model::GameStatus::NotSetUp; }))
          events.Publish("game.updated", Record(*saved));
      });
}

void Services::DropPrefixLater(const model::Game& windows) {
  jobs.Start(
      "delete", windows.id, "Removing " + windows.name + "'s prefix",
      [this, windows](JobRegistry::Progress&) -> Result<json> {
        auto folders_lock = games.LockFolders();
        const auto claim = Claim(windows.id, "deleted");
        if (!claim) return std::unexpected(claim.error());
        const auto current = games.Find(windows.id);
        if (!current) return Err(codes::kGameNotFound, "the game was removed");
        // Turned back, or given another prefix, since: nothing to drop.
        if (current->platform != model::Platform::Native || current->data_dir != windows.data_dir)
          return json{{"dropped", false}};
        // Read as the Windows game it was, so its saves are found in the prefix.
        {
          const SavesWork work(*this, windows.id, "backing_up");
          CheckSaveManifest();
          auto taken = saves::TakeSnapshot(config, windows,
                                           saves::SurveyFor(config, games.Metadata(), windows),
                                           saves::kBeforeNative);
          if (!taken && taken.error().code != codes::kSavesNotFound) {
            Error kept = taken.error();
            kept.message = std::format("{}'s prefix was kept: {}", windows.name, kept.message);
            return std::unexpected(kept);
          }
          if (taken) {
            const std::string snapshot = (*taken)["snapshot"].value("id", "");
            if (auto pinned = saves::PinSnapshot(config, windows.id, snapshot, true); !pinned)
              log::Warn("couldn't pin {}'s backup {}: {}", windows.id, snapshot,
                        pinned.error().message);
            events.Publish("game.saves_changed", {{"id", windows.id}});
          }
        }
        if (auto deleted = DeleteGameData(windows, games.All(), /*files=*/false, /*prefix=*/true,
                                          /*forget=*/false, /*backups=*/false);
            !deleted)
          return std::unexpected(deleted.error());
        auto saved = games.Update(windows.id, [](model::Game& game) { game.data_dir.clear(); });
        if (!saved) return std::unexpected(saved.error());
        folders_lock.unlock();
        events.Publish("game.updated", Record(*saved));
        return json{{"dropped", true}};
      },
      std::string(), &operations);
}

Result<proc::ProcessSupervisor::Reservation> Services::Claim(const std::string& game_id,
                                                             const std::string& purpose) {
  if (auto claim = supervisor.Reserve(game_id, purpose)) return std::move(*claim);
  if (supervisor.IsRunning(game_id)) return std::unexpected(GameRunningError(game_id));
  return std::unexpected(GameBusyError(game_id, supervisor.ReservedFor(game_id)));
}

void Services::SortByTags(std::vector<std::string> ids) {
  const library::SortRules rules(config);
  std::erase_if(ids, [&](const std::string& id) {
    const auto game = games.Find(id);
    // Its installer may be writing there.
    return !game || library::Installing(id) || !library::NeedsPlacing(rules, *game);
  });
  if (ids.empty()) return;
  const std::string target = ids.size() == 1 ? ids.front() : std::string();
  jobs.Start(
      "relocate", target, "Sorting game folders by tag",
      [this, ids](JobRegistry::Progress& progress) -> Result<json> {
        json moved = json::array();
        json failed = json::array();
        std::optional<Error> last_error;
        int done = 0;
        for (const std::string& id : ids) {
          if (ThisTaskStop().stop_requested()) break;  // the rest stay as they are
          progress.Report(done++, static_cast<int>(ids.size()));
          // Per game, so scans can run between moves.
          auto folders_lock = games.LockFolders();
          const auto game = games.Find(id);
          if (!game || !library::NeedsPlacing(config, *game)) continue;  // changed meanwhile
          const auto claim = Claim(id, "moved");
          if (!claim) continue;
          auto placed = library::Place(config, *game, *games.Snapshot());
          if (!placed) {
            log::Warn("couldn't sort {} by its tags: {}", id, placed.error().message);
            failed.push_back(BatchFailure(id, placed.error()));
            last_error = placed.error();
            continue;
          }
          auto saved = games.Update(id, [&](model::Game& stored) {
            stored.install_path = placed->install_path;
            stored.data_dir = placed->data_dir;
            stored.library_link = placed->library_link;
            stored.updated_at = model::NowSeconds();
          });
          if (!saved) {
            log::Error("moved {} to {} but couldn't save it: {}", id, placed->install_path,
                       saved.error().message);
            // Back where the stored paths point. A loose AppImage moved alone, out of a
            // folder that stays.
            if (placed->install_path != game->install_path) {
              namespace fs = std::filesystem;
              std::error_code ec;
              const bool loose = fs::is_directory(game->install_path, ec);
              const fs::path exe = loose ? fs::path(game->exe_path) : fs::path();
              fs::rename(fs::path(placed->install_path) / exe, fs::path(game->install_path) / exe,
                         ec);
              if (ec) log::Error("couldn't move {} back: {}", id, ec.message());
            }
            failed.push_back(BatchFailure(id, saved.error()));
            last_error = saved.error();
            continue;
          }
          library::PruneEmptyContainers(config, library::SortingFolderOf(config, *game),
                                        *games.Snapshot());
          folders_lock.unlock();
          events.Publish("game.updated", Record(*saved));
          moved.push_back(id);
        }
        // A single game's failure is the job's, so a client shows it.
        if (ids.size() == 1 && last_error) return std::unexpected(*last_error);
        return json{{"moved", std::move(moved)}, {"failed", std::move(failed)}};
      },
      std::string(), &folder_sorts);
}

void Services::PublishAllGames() {
  events.Publish("library.changed", json::object());
}

void Services::MarkLeftRootsMissing() {
  const std::vector<std::filesystem::path> roots = config::LibraryRoots(config);
  std::vector<std::filesystem::path> left;
  bool gained = false;
  {
    const std::lock_guard lock(roots_mutex_);
    for (const std::filesystem::path& root : library_roots_)
      if (!std::ranges::contains(roots, root)) left.push_back(root);
    gained = std::ranges::any_of(roots, [&](const std::filesystem::path& root) {
      return !std::ranges::contains(library_roots_, root);
    });
    library_roots_ = roots;
  }
  // A folder added back already holds games, which the watcher alone wouldn't revisit.
  if (gained) operations.Post([this] { Scan(); });
  if (left.empty()) return;
  for (const model::Game& game : games.All()) {
    // Only what a library folder holds: a store keeps its own games wherever they are, and a game
    // installed in its prefix lives there, not in the folder its link was in.
    if ((game.source != "scan" && game.source != "manual") || game.install_path.empty() ||
        game.status == model::GameStatus::Missing ||
        !paths::IsWithin(game.install_path, left, /*allow_equal=*/true) ||
        paths::IsWithin(game.install_path, roots, /*allow_equal=*/true)) {
      continue;
    }
    if (auto missing =
            games.Update(game.id, [](model::Game& g) { g.status = model::GameStatus::Missing; })) {
      events.Publish("game.updated", model::ToJson(*missing));
      log::Info("{} is no longer in a library folder, marking missing", game.install_path);
    }
  }
}

void Services::ResetInstallRootsOfRemoved() {
  const std::vector<std::filesystem::path> now = config.GetPathArray("mira_folders");
  std::vector<std::filesystem::path> removed;
  {
    const std::lock_guard lock(roots_mutex_);
    for (const std::filesystem::path& folder : mira_folders_)
      if (!std::ranges::contains(now, folder)) removed.push_back(folder);
    mira_folders_ = now;
  }
  if (removed.empty()) return;
  for (const char* key : {"epic.install_root", "gog.install_root", "itch.install_root",
                          "amazon.install_root", "free.install_root", "humble.download_root"}) {
    const std::filesystem::path root = config.GetPath(key);
    if (config.GetString(key).empty() || !paths::IsWithin(root, removed, /*allow_equal=*/true))
      continue;
    if (auto reset = config.Reset(key); !reset)
      log::Warn("couldn't reset {}: {}", key, reset.error().message);
  }
}

void Services::SortingChanged() {
  if (on_roots_changed) on_roots_changed();
  PublishAllGames();
  SortAllByTags();
}

void Services::SortAllByTags() {
  const library::SortRules rules(config);
  std::vector<std::string> ids;
  const auto library = games.Snapshot();
  for (const model::Game& game : *library)
    if (library::NeedsPlacing(rules, game)) ids.push_back(game.id);
  SortByTags(std::move(ids));
}

Result<void> Services::DeleteGameData(const model::Game& game, std::span<const model::Game> staying,
                                      bool files, bool prefix, bool forget, bool backups) {
  // A desktop-entry import only links to another app's own files; a prefix Mira made for it is
  // Mira's.
  if (game.source == "desktop-entry") files = false;
  // Steam games go with Steam's own files (UninstallThroughSteam), compatdata and all.
  if (game.source == "steam") files = prefix = false;
  // A game whose folder is its prefix (an old import's) goes as the prefix, under its rules.
  if (std::error_code ec; files && !game.data_dir.empty() &&
                          std::filesystem::weakly_canonical(game.install_path, ec) ==
                              std::filesystem::weakly_canonical(game.data_dir, ec)) {
    files = false;
    prefix = true;
  }
  // A launcher's own files are in its prefix.
  if (game.source == "launcher" && game.install_path.empty()) files = false;
  std::vector<model::Game> others(staying.begin(), staying.end());
  std::erase_if(others, [&](const model::Game& other) { return other.id == game.id; });
  // A game that's gone takes the prefix Mira made for it along: Mira's folders are Mira's to keep
  // tidy, and its saves are backed up first. A prefix another game shares, or one Mira didn't
  // make, stays.
  const bool prefix_asked = prefix;
  if (files && !game.data_dir.empty() &&
      paths::IsWithin(game.data_dir, library::PrefixRoots(config)))
    prefix = true;
  // Refused before anything is deleted, so a refusal leaves the game whole.
  if (prefix && !game.data_dir.empty()) {
    // Compared as canonical paths, since a typed one can be spelled differently.
    std::error_code ec;
    const auto prefix_path = std::filesystem::weakly_canonical(game.data_dir, ec);
    const auto sharer = std::ranges::find_if(others, [&](const model::Game& other) {
      if (!other.data_dir.empty() &&
          std::filesystem::weakly_canonical(other.data_dir, ec) == prefix_path)
        return true;
      // Or installed inside it, with a prefix of its own.
      return !other.install_path.empty() &&
             paths::IsWithin(other.install_path, {prefix_path}, /*allow_equal=*/true);
    });
    if (sharer != others.end() && !prefix_asked) {
      prefix = false;
    } else if (sharer != others.end()) {
      return Err(
          codes::kSharedPrefix,
          std::format("\"{}\" also uses {}, so it wasn't deleted", sharer->name, game.data_dir),
          "Remove the launcher it came with to delete its prefix.");
    }
  }
  if (files || prefix) {
    for (const modmanagers::ModManager& manager : modmanagers::All()) {
      if (modmanagers::OnGame(game, manager) &&
          std::ranges::contains(supervisor.Tools(game.id), manager.id,
                                &proc::ProcessSupervisor::Tool::id))
        return std::unexpected(modmanagers::OpenError(manager, game.name));
    }
    // A mod manager's mods and settings in a kept prefix, or its deployment in kept files.
    if (auto purged = modmanagers::PurgeBeforeDelete(game, others, files, prefix); !purged)
      return purged;
  }
  // Through the store's own tool where it has one, so its records stay in sync.
  if (files && game.source == "office") {
    // The apps share one folder, so Office's own installer takes just this one out.
    if (const auto host = games.Find(launchers::GameId(*launchers::Find("office")))) {
      std::vector<std::string> apps = launchers::InstalledOfficeApps(*host);
      std::erase(apps, game.source_ref);
      if (auto removed = launchers::SetOfficeApps(config, games, events, std::move(apps)); !removed)
        return removed;
    } else {
      // Its files went with Office; only the entry is left to remove.
      log::Warn("no Microsoft 365 install for {}, so only its entry is removed", game.name);
    }
  } else if (files) {
    // Asked for this game, so its own folder outside Mira's folders goes too.
    if (auto deleted = library::DeleteGameFiles(config, game, staying, /*outside=*/true); !deleted)
      return deleted;
    library::PruneEmptyContainers(config, library::SortingFolderOf(config, game), others);
  }
  // Its link in a library folder goes with it, whatever else is kept; after the file delete, which
  // can refuse.
  if (!game.library_link.empty()) {
    library::RemoveLink(game);
    library::PruneEmptyContainers(config, library::SortingFolderOf(config, game), others);
  }
  // The installer it came from, still in a library folder, would be scanned back in as a game.
  if (std::error_code ec; files && std::filesystem::is_directory(game.installer_dir, ec)) {
    if (auto deleted = library::DeleteInstallerFolder(config, game, games.All()); !deleted)
      log::Warn("kept {}'s installer folder: {}", game.id, deleted.error().message);
  }
  if (std::error_code ec;
      prefix && !game.data_dir.empty() && std::filesystem::exists(game.data_dir, ec)) {
    // Its saves in the prefix outlive it, unless the backups go too.
    if (!backups) {
      CheckSaveManifest();
      const auto taken = saves::TakeSnapshot(
          config, game, saves::SurveyFor(config, games.Metadata(), game), saves::kBeforeDelete);
      if (!taken && taken.error().code != codes::kSavesNotFound)
        return std::unexpected(taken.error());
    }
    // Also one kept in the game's own folder (a disk with no Mira folder), when that folder is
    // the library's.
    std::vector<std::filesystem::path> roots = library::PrefixRoots(config);
    if (std::filesystem::path(game.install_path) / "prefix" ==
            std::filesystem::path(game.data_dir).lexically_normal() &&
        paths::IsWithin(game.install_path, config::LibraryRoots(config)))
      roots.push_back(game.install_path);
    if (auto deleted = library::safefs::Delete(game.data_dir, roots); !deleted) return deleted;
  }
  // Its shader cache goes with its files or prefix; it's rebuilt if the game comes back.
  if ((files || prefix) && !game.id.empty()) {
    std::error_code ec;
    std::filesystem::remove_all(paths::ShaderCacheDir(game.id), ec);
  }
  // Last: a game whose files couldn't go stays, and keeps its backups.
  if (backups) {
    if (auto deleted = saves::DeleteBackups(config, game.id); !deleted) return deleted;
  }
  // Metadata lives in Mira's own folder, keyed by id, so no root check is needed.
  if (forget) {
    games.Metadata().Remove(game.id);
  } else if (game.source != "steam" && library::FindStore(game.source) == nullptr) {
    games.Metadata().KeepCoverAndPicks(game.id);
  }
  return {};
}

Result<void> Services::UninstallThroughSteam(std::span<const model::Game> steam_games, bool backups,
                                             bool metadata) {
  std::vector<std::string> appids;
  for (const model::Game& game : steam_games) {
    if (game.source != "steam" || !game.runner_ref.starts_with("steam:"))
      return Err("not_steam", std::format("\"{}\" isn't a Steam game", game.name));
    appids.push_back(game.runner_ref.substr(6));
  }
  // Kept for the scan that sees them gone: long enough to answer Steam's prompt, when it asks, and
  // a cancelled uninstall leaves the game as it was.
  {
    const std::lock_guard lock(steam_uninstalls_mutex_);
    for (const model::Game& game : steam_games)
      steam_uninstalls_[game.id] = {std::chrono::steady_clock::now() + std::chrono::minutes(30),
                                    backups, metadata};
  }
  auto removed = steam::UninstallWithoutDialog(config, appids);
  if (!removed) {
    const std::lock_guard lock(steam_uninstalls_mutex_);
    for (const model::Game& game : steam_games) steam_uninstalls_.erase(game.id);
    return std::unexpected(removed.error());
  }
  return {};
}

bool Services::CheckSteamUninstalls() {
  std::map<std::string, SteamUninstall> waiting;
  {
    const std::lock_guard lock(steam_uninstalls_mutex_);
    std::erase_if(steam_uninstalls_, [now = std::chrono::steady_clock::now()](const auto& entry) {
      return entry.second.until < now;
    });
    waiting = steam_uninstalls_;
  }
  if (waiting.empty()) return false;
  const auto root = steam::FindSteamRoot(config);
  if (!root) return true;
  const std::vector<std::filesystem::path> libraries = steam::LibraryFolders(*root);
  std::vector<std::string> gone;
  for (const auto& [id, uninstall] : waiting) {
    // Gone once Steam has no manifest for it anywhere: one updating or not fully installed still
    // has one.
    const std::string manifest = std::format("appmanifest_{}.acf", id.substr(6));
    std::error_code ec;
    if (std::ranges::any_of(libraries, [&](const std::filesystem::path& library) {
          return std::filesystem::exists(library / "steamapps" / manifest, ec);
        }))
      continue;
    // Not on a library drive that's gone meanwhile: its manifest can't be seen either.
    const auto game = games.Find(id);
    if (game && !game->install_path.empty() &&
        !std::filesystem::is_directory(std::filesystem::path(game->install_path).parent_path(), ec))
      continue;
    gone.push_back(id);
  }
  if (gone.empty()) return true;
  {
    const std::lock_guard lock(steam_uninstalls_mutex_);
    for (const std::string& id : gone) steam_uninstalls_.erase(id);
  }
  for (const bool forget : {false, true}) {
    std::vector<std::string> ids;
    for (const std::string& id : gone) {
      if (waiting.at(id).metadata == forget) ids.push_back(id);
    }
    auto removed = games.RemoveMany(ids, forget);
    if (!removed || removed->empty()) continue;
    for (const std::string& id : *removed) {
      SyncDesktopEntry(id);
      if (waiting.at(id).backups) {
        if (auto deleted = saves::DeleteBackups(config, id); !deleted)
          log::Warn("kept {}'s save backups: {}", id, deleted.error().message);
      }
      if (forget) games.Metadata().Remove(id);
    }
    events.Publish("games.removed", {{"ids", *removed}});
  }
  return waiting.size() > gone.size();
}

void Services::InstallRunner(const httplib::Request& req, httplib::Response& res,
                             const std::string& kind, const std::string& source,
                             const runner::ReleaseAsset& asset, const std::string& replacing,
                             std::set<std::string> also_move) {
  const std::string name = runner::ReleaseName(kind, asset);
  StartJob(
      req, res, "runner", kind + ":" + name, "Downloading " + runner::BuildLabel(kind, name),
      [this, kind, source, asset, replacing,
       also_move = std::move(also_move)](JobRegistry::Progress&) {
        return DownloadRunner(kind, source, asset, replacing, also_move);
      },
      &operations);
}

Result<json> Services::DownloadRunner(const std::string& kind, const std::string& source,
                                      const runner::ReleaseAsset& asset,
                                      const std::string& replacing,
                                      const std::set<std::string>& also_move) {
  const std::string name = runner::ReleaseName(kind, asset);
  const json base = {{"kind", kind},
                     {"tag", asset.tag},
                     {"name", name},
                     {"label", runner::BuildLabel(kind, name)},
                     {"source", source}};
  events.Publish("runners.download.started", base);

  // Its own live log, apart from any other download running at the same time.
  const std::string channel = "runner:" + kind + ":" + name;
  loghub::Begin(channel);
  loghub::Append(channel, std::format("Downloading {} {}\n", kind, asset.tag));
  int reported = -1;
  const auto on_progress = [this, &base, &channel, &reported](double fraction) {
    json event = base;
    event["progress"] = fraction;
    events.Publish("runners.download.progress", std::move(event));
    const int tenth = static_cast<int>(fraction * 10);
    if (tenth > reported) {
      reported = tenth;
      loghub::Append(channel, std::format("{}%\n", tenth * 10));
    }
  };
  if (auto installed = runner::DownloadAndInstall(config, kind, asset, on_progress); !installed) {
    loghub::Append(channel, "Failed: " + installed.error().message + "\n");
    loghub::End(channel);
    log::Error("runner download failed ({} {}): {}", kind, asset.tag, installed.error().message);
    events.Publish("runners.download.failed", FailedEvent(base, installed.error()));
    return std::unexpected(installed.error());
  }
  log::Info("installed {} {}", kind, asset.tag);
  loghub::Append(channel, "Installed.\n");
  loghub::End(channel);
  library::RetryBrokenProvisioning(config, games, events);
  json finished = base;
  if (!replacing.empty()) {
    // The settings, the games "auto" set up and those the user asked for move to the new build;
    // any other game whose build was chosen by hand keeps the old one, which stays installed.
    const runner::RunnerRegistry registry(config);
    const std::vector<model::RunnerBuild> builds = runner::BuildsOfKind(registry, kind);
    const auto fresh = std::ranges::find_if(builds, [&](const model::RunnerBuild& build) {
      return runner::IsInstalledAs(kind, build.release, runner::BuildDir(build).filename().string(),
                                   asset);
    });
    if (fresh != builds.end()) {
      const std::string to = fresh->Reference();
      std::vector<std::string> ids;
      runner::MoveToUpdate(config, games, replacing, to, also_move, &ids);
      json moved = json::array();
      const RecordSettings settings = CurrentRecordSettings();
      for (const std::string& id : ids) {
        if (const auto game = games.Find(id)) moved.push_back(Record(*game, &settings));
      }
      if (!moved.empty()) events.Publish("games.updated", {{"games", moved}});
      events.Publish("runners.updated",
                     {{"kind", kind}, {"from", replacing}, {"to", to}, {"games", moved.size()}});
      finished["replaced"] = replacing;
    }
  }
  events.Publish("runners.download.finished", finished);
  return finished;
}

void Services::RepointRemovedRunners() {
  std::vector<std::string> ids;
  if (runner::RepointRemovedBuilds(config, games, &ids) == 0 || ids.empty()) return;
  json moved = json::array();
  const RecordSettings settings = CurrentRecordSettings();
  for (const std::string& id : ids) {
    if (const auto game = games.Find(id)) moved.push_back(Record(*game, &settings));
  }
  events.Publish("games.updated", {{"games", moved}});
}

void Services::RemoveAfterExit(const std::string& game_id,
                               std::vector<std::filesystem::path> files) {
  if (files.empty()) return;
  const std::lock_guard lock(exit_files_mutex_);
  auto& kept = exit_files_[game_id];
  kept.insert(kept.end(), files.begin(), files.end());
}

Result<json> Services::RefreshAchievements(const std::string& id) {
  const auto game = games.Find(id);
  if (!game) return Err(codes::kGameNotFound, "the game was removed");
  auto fetched = achievements::Fetch(config, *game);
  if (!fetched) return std::unexpected(fetched.error());
  store::MetadataStore& cache = games.Metadata();
  const json before = cache.ReadAchievements(id);
  // A percentages call that failed keeps the rarity known before.
  if (!before.is_null()) {
    const auto known = achievements::FromJson(before);
    for (auto& item : fetched->items) {
      if (item.rarity >= 0) continue;
      const auto old =
          std::ranges::find(known.items, item.key, &std::remove_reference_t<decltype(item)>::key);
      if (old != known.items.end()) item.rarity = old->rarity;
    }
  }
  const bool changed =
      before.is_null() || !achievements::SameContent(achievements::FromJson(before), *fetched);
  json value = achievements::ToJson(*fetched);
  // A Steam account picked later reads its own.
  if (game->source == "steam") value["account"] = steam::AchievementsAccount(config);
  if (auto written = cache.WriteAchievements(id, fetched->fetched_at, value); !written)
    return std::unexpected(written.error());
  achievements::PruneIcons(cache.ArtworkDir(id) / "achievements", *fetched);
  const json counts = achievements::ApiJson(*fetched);
  json result = {{"id", id}, {"total", counts["total"]}, {"unlocked", counts["unlocked"]}};
  // An empty set has nothing to show: the card stays hidden.
  if (changed && !fetched->items.empty()) events.Publish("game.achievements_ready", result);
  result["changed"] = changed;
  return result;
}

namespace {
constexpr char kSaveManifestJob[] = "saves-manifest";  // the job's target
}  // namespace

std::string Services::UpdateSaveManifest(const std::string& requested_job) {
  std::lock_guard lock(save_manifest_mutex_);
  if (auto running = jobs.RunningFor(kSaveManifestJob)) return *running;
  save_manifest_arriving_ = false;
  return jobs.Start(
      "saves", kSaveManifestJob, "Updating the list of where games keep their saves",
      [this](JobRegistry::Progress&) {
        auto updated = saves::UpdateManifest(config, games.Metadata(), games.Dir(),
                                             [this] { save_manifest_arriving_ = true; });
        // Every game's save locations may have moved with it, so open views look again.
        if (updated && updated->value("changed", false))
          events.Publish("saves.manifest_changed", json::object());
        return updated;
      },
      requested_job, &saves);
}

void Services::CheckSaveManifest() {
  if (saves::ManifestDue(config, games.Metadata())) UpdateSaveManifest();
}

void Services::AwaitFirstSaveManifest() {
  CheckSaveManifest();
  if (games.Metadata().SaveEntryCount() > 0) return;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  const auto stopped = [this] { return stopping.load(std::memory_order_relaxed); };
  std::unique_lock lock(stop_mutex_);
  // Ends with the job, failed too, as without a network.
  while (jobs.RunningFor(kSaveManifestJob) &&
         (save_manifest_arriving_ || std::chrono::steady_clock::now() < deadline))
    if (stop_wake_.wait_for(lock, std::chrono::milliseconds(50), stopped)) return;
}

Services::SavesWork::SavesWork(Services& services, std::string id, std::string doing)
    : services_(services), id_(std::move(id)) {
  const std::lock_guard publishing(services_.saves_activity_mutex_);
  {
    const std::lock_guard lock(services_.saves_doing_mutex_);
    services_.saves_doing_[id_].emplace_back(this, doing);
  }
  services_.events.Publish("game.saves_activity", {{"id", id_}, {"doing", doing}});
}

void Services::SavesWork::Now(const std::string& doing) const {
  {
    const std::lock_guard publishing(services_.saves_activity_mutex_);
    {
      const std::lock_guard lock(services_.saves_doing_mutex_);
      for (auto& work : services_.saves_doing_[id_])
        if (work.first == this) work.second = doing;
    }
    services_.events.Publish("game.saves_activity", {{"id", id_}, {"doing", doing}});
  }
  services_.saves_done_.notify_all();
}

Services::SavesWork::~SavesWork() {
  std::string doing;
  {
    const std::lock_guard publishing(services_.saves_activity_mutex_);
    {
      const std::lock_guard lock(services_.saves_doing_mutex_);
      auto& works = services_.saves_doing_[id_];
      std::erase_if(works, [this](const auto& work) { return work.first == this; });
      if (works.empty())
        services_.saves_doing_.erase(id_);
      else
        doing = works.back().second;
    }
    services_.events.Publish("game.saves_activity", {{"id", id_}, {"doing", doing}});
  }
  // A launch waits only for work that isn't an upload, so one left uploading wakes it too.
  if (doing.empty() || doing == "uploading") services_.saves_done_.notify_all();
}

std::string Services::SavesDoing(const std::string& id) {
  const std::lock_guard lock(saves_doing_mutex_);
  const auto found = saves_doing_.find(id);
  return found == saves_doing_.end() ? std::string() : found->second.back().second;
}

json Services::OperationsJson() {
  json out = json::array();
  for (const json& job : jobs.Running()) {
    Operation operation = {.id = job.value("id", ""),
                           .kind = job.value("kind", ""),
                           .game_id = "",
                           .state = job.value("state", ""),
                           .done = job.value("done", std::int64_t{0}),
                           .total = job.value("total", std::int64_t{0}),
                           .unit = job.value("unit", ""),
                           .message = job.value("message", ""),
                           .cancellable = job.value("cancellable", true)};
    if (const std::string target = job.value("target", ""); games.Contains(target))
      operation.game_id = target;
    out.push_back(OperationJson(operation));
  }
  for (const Operation& install : library::RunningInstalls()) out.push_back(OperationJson(install));
  for (const Operation& download : downloads.Running()) out.push_back(OperationJson(download));
  {
    const std::lock_guard lock(saves_doing_mutex_);
    for (const auto& [game_id, works] : saves_doing_) {
      out.push_back(OperationJson({.id = game_id,
                                   .kind = "saves",
                                   .game_id = game_id,
                                   .state = "running",
                                   .done = 0,
                                   .total = 0,
                                   .unit = "",
                                   .message = works.back().second,
                                   .cancellable = false}));
    }
  }
  // Hidden games stay hidden while locked.
  json shown = json::array();
  for (json& entry : out)
    if (!entry.contains("game_id") || !Conceals(entry["game_id"].get<std::string>()))
      shown.push_back(std::move(entry));
  return shown;
}

Services::SavesWait Services::WaitForSavesWork(const std::string& id) {
  // At most a minute in all, so a stuck backup can't hold a launch for ever.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  // Just exited: the after-play work isn't registered yet.
  while (supervisor.Exiting(id) && std::chrono::steady_clock::now() < deadline &&
         !stopping.load(std::memory_order_relaxed))
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  std::unique_lock lock(saves_doing_mutex_);
  const auto uploading = [&] {
    const auto found = saves_doing_.find(id);
    return found != saves_doing_.end() && found->second.back().second == "uploading";
  };
  if (!saves_done_.wait_until(lock, deadline, [&] {
        return !saves_doing_.contains(id) || uploading() ||
               stopping.load(std::memory_order_relaxed);
      }))
    log::Warn("starting {} while its saves work from the last session still runs", id);
  if (stopping.load(std::memory_order_relaxed)) return SavesWait::kStopping;
  return uploading() ? SavesWait::kUploading : SavesWait::kFree;
}

Result<json> Services::BackUpSaves(const std::string& id, std::string_view reason) {
  const auto claim = Claim(id, "saves");
  if (!claim) return std::unexpected(claim.error());
  return BackUpSavesHeld(id, reason);
}

Result<json> Services::BackUpSavesHeld(const std::string& id, std::string_view reason) {
  const auto game = games.Find(id);
  if (!game) return Err(codes::kGameNotFound, "no such game");
  const SavesWork work(*this, id, "backing_up");
  CheckSaveManifest();
  auto taken =
      saves::TakeSnapshot(config, *game, saves::SurveyFor(config, games.Metadata(), *game), reason);
  if (taken && taken->value("taken", false)) events.Publish("game.saves_changed", {{"id", id}});
  return taken;
}

Result<json> Services::RestoreSaves(const std::string& id, const std::string& snapshot_id) {
  const auto claim = Claim(id, "saves");
  if (!claim) return std::unexpected(claim.error());
  const auto game = games.Find(id);
  if (!game) return Err(codes::kGameNotFound, "no such game");
  const auto snapshot = saves::FindGameSnapshot(config, id, snapshot_id);
  if (!snapshot) return Err(codes::kSnapshotNotFound, "no such backup");

  const SavesWork work(*this, id, "restoring");
  auto before =
      saves::TakeSnapshot(config, *game, saves::SurveyFor(config, games.Metadata(), *game),
                          saves::kBeforeRestore, snapshot->id);
  if (!before && before.error().code != codes::kSavesNotFound)
    return std::unexpected(before.error());
  auto restored = saves::RestoreSnapshot(config, *game, *snapshot);
  events.Publish("game.saves_changed", {{"id", id}});
  if (!restored) {
    Error error = restored.error();
    if (before) error.hint = "The saves from before are kept as a backup, so they can be put back.";
    return std::unexpected(std::move(error));
  }
  return json{{"restored", snapshot->id},
              {"files", snapshot->files.size()},
              {"undo", before ? (*before)["snapshot"]["id"] : json(nullptr)}};
}

Result<json> Services::SyncCloudSaves(const std::string& id, saves::CloudAction action,
                                      std::string_view leaf) {
  auto claim = Claim(id, "saves");
  if (!claim) return std::unexpected(claim.error());
  const auto game = games.Find(id);
  if (!game) return Err(codes::kGameNotFound, "no such game");
  return SyncCloud(*game, action, [] { return Result<void>(); }, Releasing(*claim), leaf);
}

Result<json> Services::SyncCloud(const model::Game& game, saves::CloudAction action,
                                 const std::function<Result<void>()>& before_download,
                                 const std::function<void()>& uploading, std::string_view leaf,
                                 bool offline) {
  TakeSavesChecked(game.id);  // what this finds counts instead
  const SavesWork work(*this, game.id, "syncing");
  const auto snapshot = [&] {
    if (auto ready = before_download(); !ready) return ready;
    auto taken = saves::TakeSnapshot(config, game, saves::SurveyFor(config, games.Metadata(), game),
                                     saves::kBeforeCloudDownload);
    if (!taken && taken.error().code != codes::kSavesNotFound)
      return Result<void>(std::unexpected(taken.error()));
    return Result<void>();
  };
  if (!RemoteEligible(game)) {
    auto synced = saves::RunCloud(config, games.Metadata(), games, game, action, snapshot);
    events.Publish("game.saves_changed", {{"id", game.id}});
    return synced;
  }
  const std::shared_ptr<std::mutex> one_at_a_time = [&] {
    const std::lock_guard lock(remote_syncs_mutex_);
    auto& mutex = remote_syncs_[game.id];
    if (!mutex) mutex = std::make_shared<std::mutex>();
    return mutex;
  }();
  std::unique_lock running(*one_at_a_time);
  auto synced = saves::remote::RunRemote(
      config, games.Metadata(), games, game, RemoteDevice(), action, snapshot,
      [&] {
        work.Now("uploading");
        if (uploading) uploading();
      },
      leaf, offline);
  if (!offline) {
    NoteRemote(game, synced);
    if (synced) MirrorSaves(game.id);
  }
  events.Publish("game.saves_changed", {{"id", game.id}});
  return synced;
}

bool Services::CloudSyncs(const model::Game& game) const {
  const config::Resolver settings(config, game.overrides);
  return saves::CloudFor(game) != nullptr && settings.GetBool("saves.enabled") &&
         settings.GetBool("saves.cloud") && !saves::KnownUnsupported(games.Metadata(), game);
}

bool Services::RemoteEligible(const model::Game& game) const {
  if (!saves::remote::FindRemote(config, "primary") || CloudSyncs(game) ||
      saves::SteamCloudKeeps(config, game, saves::FindEntry(config, games.Metadata(), game)))
    return false;
  // With nowhere to look, a sync would only say there are no saves, before and after every play.
  const saves::Survey survey = saves::SurveyFor(config, games.Metadata(), game);
  return std::ranges::any_of(
      survey.locations, [](const saves::Location& location) { return !location.path.empty(); });
}

bool Services::RemoteSyncs(const model::Game& game) const {
  const config::Resolver settings(config, game.overrides);
  return settings.GetBool("saves.enabled") && settings.GetBool("saves.remote") &&
         RemoteEligible(game);
}

json Services::RemoteState() {
  const auto slot = [&](const char* name) -> json {
    const auto info = saves::remote::FindRemote(config, name);
    if (!info) return nullptr;
    return {{"provider", info->provider}, {"name", info->name}, {"folder", info->folder}};
  };
  const std::map<std::string, std::optional<saves::remote::RemoteInfo>> remotes = {
      {"primary", saves::remote::FindRemote(config, "primary")},
      {"mirror", saves::remote::FindRemote(config, "mirror")}};
  json pending = json::array();
  std::int64_t synced_at = 0;
  for (const model::Game& game : games.All()) {
    if (Conceals(game)) continue;
    for (const char* name : {"primary", "mirror"}) {
      const auto& info = remotes.at(name);
      if (!info) continue;
      const auto row = games.RemoteSyncOf(game.id, name);
      if (!row || row->remote_id != info->id) continue;
      synced_at = std::max(synced_at, row->synced_at);
      if (row->pending || row->state == saves::kConflict || row->error == "saves_too_large")
        pending.push_back({{"id", game.id},
                           {"name", game.name},
                           {"slot", name},
                           {"state", row->state},
                           {"error", row->error}});
    }
  }
  const runner::ToolStatus rclone = saves::remote::DetectRclone(config);
  return {{"primary", slot("primary")},
          {"mirror", slot("mirror")},
          {"rclone", {{"installed", rclone.installed}, {"path", rclone.path}}},
          {"synced_at", synced_at},
          {"pending", std::move(pending)}};
}

Result<json> Services::SyncAllRemote(JobRegistry::Progress& progress) {
  std::vector<model::Game> all;
  for (model::Game& game : games.All())
    if (RemoteSyncs(game)) all.push_back(std::move(game));
  int done = 0;
  int synced = 0;
  json failed = json::array();
  for (const model::Game& game : all) {
    if (ThisTaskStop().stop_requested()) return Err(codes::kCancelled, "the sync was stopped");
    progress.Report(done++, static_cast<int>(all.size()), Conceals(game) ? "" : game.name);
    if (!RemoteSyncs(game)) continue;  // disconnected meanwhile
    auto claim = Claim(game.id, "saves");
    auto result = claim ? SyncCloud(
                              game, saves::CloudAction::Sync, [] { return Result<void>(); },
                              Releasing(*claim))
                        : Result<json>(std::unexpected(claim.error()));
    if (result) {
      ++synced;
      continue;
    }
    if (!Conceals(game)) failed.push_back({{"id", game.id}, {"code", result.error().code}});
    // The rest would fail the same way.
    if (result.error().code == codes::kRemoteOffline ||
        result.error().code == codes::kRemoteSignIn || result.error().code == codes::kRcloneMissing)
      return std::unexpected(result.error());
  }
  return json{{"synced", synced}, {"failed", std::move(failed)}};
}

void Services::MirrorSaves(const std::string& id) {
  if (!saves::remote::FindRemote(config, "mirror")) return;
  // No claim: it only reads, so it never holds up a launch.
  saves.Post([this, id] {
    const auto game = games.Find(id);
    if (!game || !RemoteSyncs(*game)) return;
    if (auto copied =
            saves::remote::RunMirror(config, games.Metadata(), games, *game, RemoteDevice());
        !copied)
      log::Warn("couldn't copy {}'s saves to the mirror: {}", id, copied.error().message);
  });
}

saves::remote::Device Services::RemoteDevice() {
  constexpr const char* kSecret = "saves_device";
  const std::lock_guard lock(remote_mutex_);
  if (const json stored = json::parse(games.Secret(kSecret), nullptr, false); stored.is_object())
    return {.id = core::JsonString(stored, "id"), .name = core::JsonString(stored, "name")};
  std::array<char, 256> host{};
  gethostname(host.data(), host.size() - 1);
  std::random_device random;
  saves::remote::Device device{.id = std::format("{:08x}{:08x}", random(), random()),
                               .name = host[0] != '\0' ? host.data() : "This computer"};
  if (auto saved = games.SetSecret(kSecret, json{{"id", device.id}, {"name", device.name}}.dump());
      !saved)
    log::Warn("couldn't keep this computer's sync name: {}", saved.error().message);
  return device;
}

void Services::OweRemote(const model::Game& game) {
  const auto remote = saves::remote::FindRemote(config, "primary");
  if (!remote) return;
  store::RemoteSync row =
      games.RemoteSyncOf(game.id, "primary").value_or(store::RemoteSync{.slot = "primary"});
  if (row.remote_id != remote->id)
    row = {.slot = "primary", .remote_id = remote->id, .key = row.key};
  row.pending = true;
  // Played since a download was cut short: finishing it would overwrite that session.
  saves::remote::DropApply(config, game);
  if (auto stored = games.SetRemoteSync(game.id, row); !stored)
    log::Warn("couldn't note {}'s saves to upload: {}", game.id, stored.error().message);
}

void Services::OweCloud(const std::string& id, bool owed) {
  if (!owed && !games.RemoteSyncOf(id, "cloud")) return;
  if (auto stored = games.SetRemoteSync(id, {.slot = "cloud", .pending = owed}); !stored)
    log::Warn("couldn't note {}'s cloud saves to sync: {}", id, stored.error().message);
}

void Services::NoteRemote(const model::Game& game, const Result<json>& synced) {
  const std::lock_guard lock(remote_mutex_);
  if (synced) {
    remote_failing_since_ = 0;
    remote_told_ = 0;
    return;
  }
  const auto row = games.RemoteSyncOf(game.id, "primary");
  if (synced.error().code == codes::kSavesConflict || synced.error().code == codes::kCancelled ||
      !row || !row->pending)
    return;
  // Activity hears of an outage at once; the desktop only once it has lasted a day.
  const std::int64_t now = model::NowSeconds();
  if (remote_failing_since_ == 0) remote_failing_since_ = now;
  const bool long_outage = now - remote_failing_since_ >= 24 * 60 * 60;
  const int tell = long_outage ? 2 : 1;
  if (remote_told_ >= tell) return;
  remote_told_ = tell;
  json extra = api::FailedEvent({{"id", game.id}}, synced.error());
  if (!long_outage) extra["quiet"] = true;
  events.PublishNotification(model::NotifyLevel::Warning,
                             std::format("{}'s saves are waiting to be uploaded.", game.name),
                             std::move(extra));
}

void Services::RetryRemoteSyncs() {
  const auto now = std::chrono::steady_clock::now();
  if (now < remote_retry_at_) return;
  remote_retry_at_ = now + std::chrono::minutes(15);
  for (const std::string& id : games.PendingRemoteSyncs("cloud"))
    saves.Post([this, id] {
      const auto game = games.Find(id);
      if (!game || !CloudSyncs(*game)) return OweCloud(id, false);
      auto claim = Claim(id, "saves");
      if (!claim) return;
      const auto synced = SyncCloud(
          *game, saves::CloudAction::Sync, [] { return Result<void>(); }, Releasing(*claim));
      // A conflict waits for the user.
      if (synced || synced.error().code == codes::kSavesConflict) OweCloud(id, false);
    });
  if (!saves::remote::FindRemote(config, "primary")) return;
  for (const std::string& id : games.PendingRemoteSyncs("mirror")) MirrorSaves(id);
  for (const std::string& id : games.PendingRemoteSyncs("primary"))
    saves.Post([this, id] {
      const auto game = games.Find(id);
      const auto row = games.RemoteSyncOf(id, "primary");
      // A conflict waits for the user.
      if (!game || !row || !row->pending || row->state == saves::kConflict || !RemoteSyncs(*game))
        return;
      auto claim = Claim(id, "saves");
      if (!claim) return;
      auto synced = SyncCloud(
          *game, saves::CloudAction::Sync, [] { return Result<void>(); }, Releasing(*claim));
      if (!synced && synced.error().code == codes::kSavesConflict)
        NotifySavesConflict(*game, synced.error(), "since they were last in sync");
    });
  saves.Post([this] { PullRemoteSaves(); });
}

bool Services::PullsSaves(const model::Game& game) const {
  const config::Resolver settings(config, game.overrides);
  std::error_code ec;
  // A folder on a drive that isn't mounted would look like saves that were deleted.
  return game.status == model::GameStatus::Ready && settings.GetBool("saves.enabled") &&
         settings.GetBool("saves.remote") && settings.GetBool("saves.sync_before_play") &&
         std::filesystem::exists(game.install_path, ec) &&
         (game.data_dir.empty() || std::filesystem::exists(game.data_dir, ec));
}

void Services::PullRemoteSaves() {
  const auto info = saves::remote::FindRemote(config, "primary");
  if (!info || !pulls_.empty()) return;  // still at the last ones
  std::vector<model::Game> candidates;
  const auto library = games.Snapshot();
  for (const model::Game& game : *library) {
    // One whose first sync failed is tried again by its next launch.
    const auto row = games.RemoteSyncOf(game.id, "primary");
    if (row && row->remote_id == info->id && row->state.empty()) continue;
    if (PullsSaves(game)) candidates.push_back(game);
  }
  if (candidates.empty()) return;
  const auto listed = saves::remote::ListGames(config, saves::remote::RemoteFor(config, *info));
  if (!listed) {
    log::Info("couldn't look for newer saves on {}: {}", info->name, listed.error().message);
    return;
  }
  // An upload cut short never gets a manifest, so each is only looked at so often.
  constexpr int kTries = 4;
  constexpr std::array<std::string_view, 4> kLasting = {"saves_too_large", "saves_unplaceable",
                                                        "remote_unsafe", "remote_damaged"};
  for (const model::Game& game : candidates) {
    const auto row = games.RemoteSyncOf(game.id, "primary");
    // Seen before, but its download failed.
    bool sync = row && row->state == saves::kCloudNewer &&
                !std::ranges::contains(kLasting, std::string_view(row->error));
    for (const std::string& id :
         saves::remote::Unread(config, games.Metadata(), games, game, *listed))
      if (pull_tries_[game.id + "/" + id]++ < kTries) sync = true;
    const bool conflict = row && row->state == saves::kConflict && pull_tries_[game.id] < kTries;
    if (sync || conflict) pulls_.emplace_back(game.id, sync);
  }
  if (!pulls_.empty()) saves.Post([this] { PullNext(); });
}

void Services::PullNext() {
  const auto [id, sync] = pulls_.back();
  pulls_.pop_back();
  // One game a task, so a backup after play waits for one download at most.
  if (!pulls_.empty()) saves.Post([this] { PullNext(); });
  if (const auto game = games.Find(id); game && RemoteSyncs(*game) && PullsSaves(*game))
    PullSaves(*game, sync);
}

void Services::CheckSavesSoon(const std::string& id) {
  saves.Post([this, id] {
    const auto game = games.Find(id);
    if (!game || supervisor.IsRunning(id) || !RemoteSyncs(*game) || !PullsSaves(*game)) return;
    const auto now = std::chrono::steady_clock::now();
    {
      const std::lock_guard lock(saves_checked_mutex_);
      std::erase_if(saves_checked_, [&](const auto& at) { return now - at.second > kSavesFresh; });
      if (saves_checked_.contains(id)) return;
    }
    const auto in_sync = [&] {
      return saves::remote::StillSynced(config, games.Metadata(), games, *game);
    };
    // Mostly nothing is new, which shows nothing and holds nothing up.
    if (!in_sync()) {
      PullSaves(*game, /*sync=*/true);
      const auto row = games.RemoteSyncOf(id, "primary");
      if (!row || row->state != saves::kSynced || !row->error.empty() || row->pending) return;
    }
    const std::lock_guard lock(saves_checked_mutex_);
    saves_checked_[id] = now;
  });
}

bool Services::TakeSavesChecked(const std::string& id) {
  const std::lock_guard lock(saves_checked_mutex_);
  const auto found = saves_checked_.find(id);
  if (found == saves_checked_.end()) return false;
  const bool fresh = std::chrono::steady_clock::now() - found->second <= kSavesFresh;
  saves_checked_.erase(found);
  return fresh;
}

void Services::PullSaves(const model::Game& game, bool sync) {
  const std::string& id = game.id;
  if (sync) {
    const auto row = games.RemoteSyncOf(id, "primary");
    const bool told = row && row->state == saves::kConflict;
    auto claim = Claim(id, "saves");
    if (!claim) return;  // being played: next time
    const auto synced =
        SyncCloud(game, saves::CloudAction::Sync, [] { return Result<void>(); }, Releasing(*claim));
    claim = std::unexpected(Error{});  // a launch needn't wait for the rest
    if (synced)
      log::Info("pulled {}'s saves: {}", id, synced->value("moved", std::string("no change")));
    else if (synced.error().code != codes::kSavesConflict)
      log::Warn("couldn't pull {}'s saves: {}", id, synced.error().message);
    else if (!told)
      NotifySavesConflict(game, synced.error(), "since they were last in sync");
  }
  KeepConflict(game);
}

void Services::KeepConflict(const model::Game& game) {
  const auto kept = saves::remote::KeepConflict(config, games, game);
  if (kept) return;
  if (kept.error().code == "remote_damaged") ++pull_tries_[game.id];
  log::Warn("couldn't keep the other side of {}'s save conflict: {}", game.id,
            kept.error().message);
}

Result<void> Services::SavesBeforeLaunch(const model::Game& game, std::string_view choice,
                                         std::string_view leaf) {
  // A side picked in a conflict is always applied; otherwise only a check that's turned on runs.
  const bool check =
      !choice.empty() || config::Resolver(config, game.overrides).GetBool("saves.sync_before_play");
  if ((CloudSyncs(game) || RemoteSyncs(game)) && choice != "skip" && check) {
    if (TakeSavesChecked(game.id) && choice.empty()) {
      log::Info("{}'s saves were just checked", game.id);
    } else if (auto synced = SyncBeforeLaunch(game, choice, leaf); !synced) {
      return synced;
    }
  }
  // A first backup, so even the first session can be undone; after the sync, which tells where
  // the cloud's saves go. Looked at once a run: a game with none found then gets its first
  // backup after play, and the survey would slow every launch.
  bool looked = false;
  {
    const std::lock_guard lock(first_backups_mutex_);
    looked = !first_backups_.insert(game.id).second;
  }
  if (!looked && saves::PlanFor(config, game, std::nullopt).backup &&
      saves::ListGameSnapshots(config, game.id).empty()) {
    const saves::Survey survey = saves::SurveyFor(config, games.Metadata(), game);
    if (survey.plan.backup) {
      const SavesWork work(*this, game.id, "backing_up");
      if (auto taken = saves::TakeSnapshot(config, game, survey, saves::kFirst);
          taken && taken->value("taken", false))
        events.Publish("game.saves_changed", {{"id", game.id}});
      else if (!taken && taken.error().code != codes::kSavesNotFound)
        log::Warn("couldn't back up {}'s saves before playing: {}", game.id, taken.error().message);
    }
  }
  return {};
}

Result<void> Services::SyncBeforeLaunch(const model::Game& game, std::string_view choice,
                                        std::string_view leaf) {
  // The cloud gets saves.cloud_timeout_s, then the game starts with the saves here. A download
  // under way is let finish, since stopping it would leave the saves half replaced.
  const auto timeout = std::chrono::seconds(config.GetInt("saves.cloud_timeout_s"));
  std::stop_source expired;
  std::mutex mutex;
  bool moving = false;
  std::jthread timer([&](std::stop_token done) {
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    wake.wait_for(lock, done, timeout, [] { return false; });
    if (!done.stop_requested() && !moving) expired.request_stop();
  });
  const auto started = std::chrono::steady_clock::now();
  const saves::CloudAction action = choice == "keep_local"  ? saves::CloudAction::Upload
                                    : choice == "use_cloud" ? saves::CloudAction::Download
                                                            : saves::CloudAction::Sync;
  Result<json> synced = Err(codes::kCancelled, "the cloud took too long");
  RunCancellable(expired.get_token(), [&] {
    synced = SyncCloud(
        game, action,
        [&]() -> Result<void> {
          const std::lock_guard lock(mutex);
          if (expired.stop_requested()) return Err(codes::kCancelled, "the cloud took too long");
          moving = true;
          return {};
        },
        {}, leaf);
  });
  timer.request_stop();
  // The remote can't be asked, as without a network: a conflict found earlier is settled from the
  // copy kept of its other side.
  if (!synced && synced.error().code != codes::kSavesConflict && RemoteSyncs(game) &&
      saves::remote::ConflictKept(config, games, game))
    synced = SyncCloud(game, action, [] { return Result<void>(); }, {}, leaf, /*offline=*/true);
  const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  if (synced) {
    log::Info("synced {}'s cloud saves before playing in {} ms", game.id, took.count());
    return {};
  }
  if (synced.error().code == codes::kSavesConflict) {
    NotifySavesConflict(game, synced.error(), "since they were last in sync");
    return std::unexpected(synced.error());
  }
  log::Warn(
      "starting {} with the saves on this computer after {} ms: {}", game.id, took.count(),
      expired.stop_requested() ? std::string("the cloud took too long") : synced.error().message);
  return {};
}

void Services::SavesAfterPlay(const std::string& id, std::function<void()> then) {
  const auto game = games.Find(id);
  if (!game || (!saves::PlanFor(config, *game, std::nullopt).backup && !CloudSyncs(*game) &&
                !RemoteSyncs(*game)))
    return then();
  if (RemoteSyncs(*game)) OweRemote(*game);
  // One stretch of work from the game's exit through the sync, so a client never sees it idle
  // between, even while the work waits its turn on the lane.
  auto work = std::make_shared<const SavesWork>(*this, id, "backing_up");
  saves.Post([this, id, then = std::move(then), work = std::move(work)]() mutable {
    struct Finally {
      const std::function<void()>& run;
      ~Finally() { run(); }
    } finally{then};
    std::shared_ptr<const SavesWork> held = std::move(work);  // ends before `then` runs
    const auto game = games.Find(id);
    if (!game) return;
    BackUpAfterPlay(*game);
    if (!CloudSyncs(*game) && !RemoteSyncs(*game)) return;
    auto claim = Claim(id, "saves");
    if (!claim) return;
    auto synced = SyncCloud(
        *game, saves::CloudAction::Sync, [] { return Result<void>(); }, Releasing(*claim));
    OweCloud(id, !synced && synced.error().code != codes::kSavesConflict &&
                     synced.error().code != codes::kCancelled && CloudSyncs(*game));
    if (synced) return;
    log::Warn("couldn't sync {}'s cloud saves after playing: {}", id, synced.error().message);
    // Saves changed on another computer while this one played: neither side is overwritten, and
    // the user is told, since saves that silently stay here would be confusing.
    if (synced.error().code == codes::kSavesConflict) {
      NotifySavesConflict(*game, synced.error(), "while you played");
      // A launch needn't wait for the download.
      claim = std::unexpected(Error{});
      held.reset();
      KeepConflict(*game);
    }
  });
}

void Services::NotifySavesConflict(const model::Game& game, const Error& error,
                                   std::string_view when) {
  std::string place;
  if (const auto remote = saves::remote::FindRemote(config, "primary"); remote && RemoteSyncs(game))
    place = "on " + remote->name;
  else if (const saves::CloudSide* side = saves::CloudFor(game))
    place = std::format("in {}'s cloud", side->Name());
  events.PublishNotification(model::NotifyLevel::Warning,
                             std::format("{}'s saves changed both here and {} {}.", game.name,
                                         place.empty() ? "elsewhere" : place, when),
                             api::FailedEvent({{"id", game.id}, {"persistent", true}}, error));
}

void Services::BackUpAfterPlay(const model::Game& game) {
  // Surveyed before claiming the game, so one with no saves found never holds up its next launch.
  // The plan again, now with the entry: Steam Cloud is only known from it.
  const saves::Survey survey = saves::SurveyFor(config, games.Metadata(), game);
  if (!survey.plan.backup || std::ranges::all_of(survey.locations, [](const saves::Location& at) {
        return at.files.empty();
      }))
    return;
  auto taken = BackUpSaves(game.id, saves::kAfterPlay);
  if (!taken &&
      (taken.error().code == codes::kSavesNotFound || taken.error().code == codes::kCancelled ||
       taken.error().code == codes::kGameRunning || taken.error().code == codes::kGameBusy ||
       taken.error().code == codes::kSavesBusy))
    return;
  const std::filesystem::path dir = saves::GameBackups(config, game.id);
  const json before = saves::LastFailure(dir);
  if (taken) {
    if (!before.is_null()) {
      saves::RecordFailure(dir, std::nullopt);
      events.Publish("game.saves_changed", {{"id", game.id}});
    }
    return;
  }
  log::Warn("couldn't back up {}'s saves: {}", game.id, taken.error().message);
  saves::RecordFailure(dir, taken.error());
  events.Publish("game.saves_changed", {{"id", game.id}});
}

void Services::StartShared(const model::Game& game, const Command& command) {
  const library::ILibrarySource* source = library::FindSource(game.source);
  if (source == nullptr || source->SharedProgram().empty()) return;
  const std::string name = source->SharedProgram();
  const std::filesystem::path log = games.Dir() / "logs" / (name + ".log");
  std::error_code ec;
  std::filesystem::create_directories(log.parent_path(), ec);
  const int log_fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (auto started = supervisor.StartShared(name, command, log_fd); !started)
    log::Warn("couldn't start {} with {}: {}", name, game.id, started.error().message);
  if (log_fd >= 0) ::close(log_fd);
}

// Once no game of `game_id`'s store is running, stops the program they share.
void Services::StopSharedIfIdle(const std::string& game_id) {
  const auto game = games.Find(game_id);
  if (!game) return;
  const library::ILibrarySource* source = library::FindSource(game->source);
  if (source == nullptr || source->SharedProgram().empty()) return;
  for (const std::string& id : supervisor.RunningIds()) {
    if (const auto other = games.Find(id); other && other->source == game->source) return;
  }
  supervisor.StopShared(source->SharedProgram());
}

void Services::RefreshAchievementsAfterPlay(const std::string& id) {
  if (!config.GetBool("achievements.enabled")) return;
  const auto game = games.Find(id);
  if (!game || !achievements::HasSource(*game)) return;
  // A game without achievements isn't asked about after every session.
  const json cached = games.Metadata().ReadAchievements(id);
  constexpr std::int64_t kWeek = 7 * 24 * 3600;
  if (cached.is_object() && cached.value("items", json::array()).empty() &&
      model::NowSeconds() - cached.value("fetched_at", std::int64_t{0}) < kWeek)
    return;
  const bool steam = game->runner_ref.starts_with("steam:");
  achievements.Post([this, id, steam] {
    auto refreshed = RefreshAchievements(id);
    // Steam writes its stats file a moment after the game exits.
    if (steam && refreshed && !refreshed->value("changed", false)) {
      std::mutex mutex;
      std::condition_variable_any wake;
      std::unique_lock lock(mutex);
      wake.wait_for(lock, ThisTaskStop(), std::chrono::seconds(5), [] { return false; });
      if (ThisTaskStop().stop_requested()) return;
      refreshed = RefreshAchievements(id);
    }
    if (!refreshed)
      log::Info("couldn't check {}'s achievements: {}", id, refreshed.error().message);
  });
}

void Services::RefreshSteamAchievements(const std::string& appid) {
  if (!config.GetBool("achievements.enabled")) return;
  const std::string ref = "steam:" + appid;
  for (const model::Game& game : games.All()) {
    if (game.runner_ref != ref) continue;
    achievements.Post([this, id = game.id] {
      if (auto refreshed = RefreshAchievements(id); !refreshed)
        log::Info("couldn't check {}'s achievements: {}", id, refreshed.error().message);
    });
  }
}

void Services::EnsureWindowsRunner() {
  if (!config.GetBool("runners.download_when_missing")) return;
  const auto has_runner = [this] {
    const runner::RunnerRegistry registry(config);
    return !runner::BuildsOfKind(registry, "proton").empty() ||
           !runner::BuildsOfKind(registry, "wine").empty();
  };
  if (has_runner()) return;
  // Proton builds only count with umu-run to start them.
  if (runner::UmuRunPath().empty()) {
    const auto umu = runner::ListReleases(config, "umu");
    if (!umu || umu->empty()) {
      log::Warn("no Wine or Proton runner is installed, and umu-launcher couldn't be found");
      return;
    }
    log::Info("no Wine or Proton runner is installed: downloading umu-launcher {}",
              umu->front().tag);
    if (auto path = runner::InstallToolBinary(config, "umu", umu->front(), "umu-run"); !path) {
      log::Error("umu-launcher download failed: {}", path.error().message);
      return;
    }
    if (has_runner()) return;
  }
  const auto family = runner::FamilyFor(config, "proton", "");
  const auto releases =
      family ? runner::ListFamilyReleases(*family) : Result<std::vector<runner::ReleaseAsset>>();
  if (!family || !releases || releases->empty()) {
    log::Warn("no Wine or Proton runner is installed, and the newest {} couldn't be found",
              family ? family->label : "Proton");
    return;
  }
  log::Info("no Wine or Proton runner is installed: downloading {}", releases->front().tag);
  (void)DownloadRunner("proton", family->id, releases->front(), "", {});
}

void Services::EnsureEosOverlay() {
  if (!config.GetBool("epic.eos_overlay") || epic::DetectOverlay(config).installed ||
      !epic::Status(config).authenticated)
    return;
  jobs.Start("setup", "epic", "Downloading the EOS overlay",
             [this](JobRegistry::Progress&) -> Result<json> {
               if (auto installed = epic::InstallOverlay(config); !installed) {
                 log::Warn("couldn't download the EOS overlay: {}", installed.error().message);
                 return std::unexpected(installed.error());
               }
               const std::string version = epic::DetectOverlay(config).version;
               log::Info("downloaded the EOS overlay {}", version);
               return json{{"tag", version}};
             });
}

}  // namespace mira::api
