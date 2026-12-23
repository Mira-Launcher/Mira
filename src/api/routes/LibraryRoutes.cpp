#include <httplib.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <limits>
#include <map>
#include <ranges>
#include <set>
#include <thread>

#include "api/ErrorCodes.h"
#include "api/Http.h"
#include "api/Routes.h"
#include "api/Services.h"
#include "core/Command.h"
#include "core/Json.h"
#include "core/Lane.h"
#include "core/Log.h"
#include "core/Strings.h"
#include "desktop/DesktopEntryScanner.h"
#include "emulators/Emulators.h"
#include "heroic/HeroicImporter.h"
#include "launchers/Launchers.h"
#include "library/ArchiveExtractor.h"
#include "library/AutoInstall.h"
#include "library/Catalog.h"
#include "library/Detector.h"
#include "library/FolderTags.h"
#include "library/FoundArchives.h"
#include "library/GameSetup.h"
#include "library/Import.h"
#include "library/InstallSize.h"
#include "library/Relocate.h"
#include "library/Scanner.h"
#include "library/SourceRegistry.h"
#include "library/SourceRemoval.h"
#include "library/SourceRunner.h"
#include "lutris/LutrisImporter.h"
#include "metadata/MetadataFetcher.h"
#include "modmanagers/ModManagers.h"
#include "runner/Exec.h"
#include "runner/GameMode.h"
#include "saves/Backups.h"
#include "steam/FriendsStatus.h"
#include "steam/QuietInstall.h"
#include "steam/SteamDetector.h"
#include "steam/SteamWebApi.h"
#include "system/Packages.h"

namespace mira::api {
namespace {
using httplib::Request;

// Known sources, in default order.
const std::vector<std::string> kSourceIds = [] {
  std::vector<std::string> ids = {"local", "steam",  "epic",   "gog",
                                  "itch",  "amazon", "humble", "free"};
  for (const launchers::Launcher& launcher : launchers::All()) ids.push_back(launcher.id);
  ids.push_back("lutris");
  ids.push_back("heroic");
  for (const emulators::Emulator& emulator : emulators::All()) ids.push_back(emulator.id);
  for (const modmanagers::ModManager& manager : modmanagers::All()) ids.push_back(manager.id);
  return ids;
}();

using httplib::Response;
using nlohmann::json;

// Steam's accounts on this PC and the one Mira reads owned games and playtime for; `key`: whether
// a Web API key is saved, which lists the games owned but not installed.
json SteamAccountsJson(Services& s) {
  json accounts = json::array();
  std::string selected = steam::LocalSteamId(s.config);
  const auto root = steam::FindSteamRoot(s.config);
  if (root) {
    for (const steam::SteamAccount& account : steam::Accounts(*root)) {
      accounts.push_back({{"steamid64", account.steamid64},
                          {"account_name", account.account_name},
                          {"persona_name", account.persona_name},
                          {"most_recent", account.most_recent}});
    }
  }
  if (selected.empty() && !accounts.empty()) selected = accounts.front()["steamid64"];
  // Its program, not its folder: one left behind by a removed Steam stays, and one installed but
  // never started has none yet.
  const bool installed = runner::FindOnPath(steam::SteamCommand(s.config).front()).has_value();
  return {{"installed", installed},
          {"found", root.has_value()},
          {"accounts", accounts},
          {"selected", selected},
          {"key", !s.config.GetString("steam.web_api_key").empty()}};
}

// Steam's installed games, the most recently played first.
json SteamInstalledJson(Services& s) {
  const auto root = steam::FindSteamRoot(s.config);
  if (!root) return {{"found", false}, {"games", json::array()}};
  const auto activity = steam::ReadAppActivity(*root, steam::LocalSteamId(s.config));
  const auto played = [&activity](const steam::SteamApp& app) {
    const auto it = activity.find(app.appid);
    return it == activity.end() ? std::int64_t{0} : steam::PlayedAt(app, it->second);
  };
  std::vector<steam::SteamApp> apps = steam::ListApps(*root);
  std::ranges::stable_sort(apps, std::greater{}, played);
  json games = json::array();
  for (const steam::SteamApp& app : apps) {
    if (s.Conceals("steam-" + app.appid)) continue;
    json game = {{"appid", app.appid}, {"name", app.name}};
    if (const std::int64_t at = played(app); at > 0) game["last_played_at"] = at;
    games.push_back(std::move(game));
  }
  return {{"found", true}, {"games", games}};
}

}  // namespace

namespace {

// Queues the job that installs or updates a store's title, noted until it ends. `resumed` is one
// mirad's last end cut short. Returns the job's id.
std::string QueueStoreInstall(Services& s, library::ILibrarySource& src,
                              const StoreInstalls::Install& install, bool resumed,
                              const std::string& requested_job = {}) {
  const std::string target = StoreInstalls::Target(install);
  const json base = {{"source", install.source}, {"ref", install.ref}, {"update", install.update}};
  const bool kept = src.OnRestart() != library::ILibrarySource::AfterRestart::Leave;
  const std::uint64_t run = kept ? s.store_installs.Begin(install) : 0;
  s.events.Publish("library.install.started", base);

  // Settles a run that didn't finish, and says so.
  const auto ended = [&s, install, base, kept, run, resumed](const Error& error) {
    using Standing = StoreInstalls::Standing;
    const Standing standing = kept ? s.store_installs.StandingOf(install, run) : Standing::Current;
    if (standing == Standing::Replaced) return;  // resumed already, by a newer run
    if (standing == Standing::Paused) {
      log::Info("{} {} paused: {}", install.source, install.update ? "update" : "install",
                install.ref);
      s.events.Publish("library.install.paused", base);
      return;
    }
    // mirad is stopping: it stays noted, for the next start.
    if (kept && ThisTaskStop().stop_requested() && !ThisTaskCancelled()) return;
    if (kept && resumed && !ThisTaskCancelled()) {
      // Perhaps only too early (no network yet at login): kept for the user to resume.
      s.store_installs.Pause(install);
    } else if (kept) {
      s.store_installs.End(install, run);
    }
    s.events.Publish("library.install.failed", FailedEvent(base, error));
  };

  return s.jobs.Start(
      install.update ? "update" : "install", target,
      (install.update ? "Updating " : "Installing ") + install.ref,
      [&s, src = &src, install, target, base, kept, run,
       ended](JobRegistry::Progress& progress) -> Result<json> {
        if (const std::string loses = src->CancelLoses(); !loses.empty())
          progress.CancelLoses(loses);
        // No launch, delete, move or saves restore while the store tool writes its files.
        // A resume right after a pause waits for the paused run to let go of it.
        const auto claim = [&] {
          for (int waited = 0;; ++waited) {
            auto held = s.Claim(target, install.update ? "updated" : "installed");
            if (held || held.error().code != codes::kGameBusy || waited >= 30 ||
                ThisTaskStop().stop_requested())
              return held;
            std::this_thread::sleep_for(std::chrono::seconds(1));
          }
        }();
        if (!claim) {
          ended(claim.error());
          return std::unexpected(claim.error());
        }
        // An update writes over the game's folder, where some games keep their saves.
        if (install.update && s.games.Contains(target)) {
          if (const auto backed = s.BackUpSavesHeld(target, saves::kBeforeUpdate);
              !backed && backed.error().code != codes::kSavesNotFound)
            log::Warn("couldn't back up the saves of {} before its update: {}", target,
                      backed.error().message);
        }
        const Result<void> result =
            install.update ? src->Update(s.config, s.games, s.events, s.downloads, install.ref)
                           : src->Install(s.config, s.games, s.events, s.downloads, install.ref);
        if (!result) {
          log::Error("{} {} failed ({}): {}", install.source, install.update ? "update" : "install",
                     install.ref, result.error().message);
          ended(result.error());
          return std::unexpected(result.error());
        }
        if (kept) s.store_installs.End(install, run);
        log::Info("{} {} finished: {}", install.source, install.update ? "update" : "install",
                  install.ref);
        s.SyncDesktopEntry(target);
        if (const auto game = s.games.Find(target)) {
          if (install.update) {
            s.fetches.Enqueue(s.config, s.events, *game);
          } else {
            s.fetches.EnqueueNew(s.config, s.events, *game);
          }
        }
        s.events.Publish("library.install.finished", base);
        return json{{"source", install.source}, {"ref", install.ref}};
      },
      requested_job,
      install.source == "steam" && !install.update ? &s.steam_installs : &s.operations,
      // Cancelled or paused before its turn.
      [ended] { ended(Error{codes::kCancelled, "Cancelled", "", {}}); });
}

}  // namespace

void StartLibraryInstall(Services& s, const Request& req, Response& res,
                         library::ILibrarySource& src, const std::string& source,
                         const std::string& ref, bool is_update) {
  const StoreInstalls::Install install{.source = source, .ref = ref, .update = is_update};
  const std::string target = StoreInstalls::Target(install);
  // A second one would wait on the first's hold on the game, then fail its row. A paused one still
  // stopping can be resumed: the new job waits for its hold.
  if (s.jobs.RunningFor(target) && !s.store_installs.IsPaused(target))
    return SendError(res, 409, "already_installing", "that game is already installing");
  const std::string job =
      QueueStoreInstall(s, src, install, /*resumed=*/false, req.get_param_value("job"));
  SendJson(res, {{"status", "running"}, {"job", job}}, 202);
}

void ResumeStoreInstalls(Services& s) {
  // One that was under way at this many starts in a row may be what ends mirad.
  constexpr int kMaxTries = 2;
  for (StoreInstalls::Install& install : s.store_installs.Unfinished()) {
    library::ILibrarySource* src = library::FindSource(install.source);
    using AfterRestart = library::ILibrarySource::AfterRestart;
    if (src == nullptr || src->OnRestart() != AfterRestart::Resume || ++install.tries > kMaxTries) {
      log::Info("{} {} was cut short; waiting for the user to resume it", install.source,
                install.ref);
      s.store_installs.Pause(install);
      continue;
    }
    log::Info("taking up the {} {} of {} again", install.source,
              install.update ? "update" : "install", install.ref);
    QueueStoreInstall(s, *src, install, /*resumed=*/true);
  }
}

void RegisterLibraryRoutes(Router& http, Services& s) {
  // --- library ------------------------------------------------------------

  http.Post("/v1/stream/refresh", [&s](const Request&, Response& res) {
    s.RefreshServerGamesLater(/*asked=*/false);
    SendJson(res, {{"status", "refreshing"}}, 202);
  });

  http.Post("/v1/stream/quit", [&s](const Request&, Response& res) {
    if (auto quit = s.QuitOnServer(); !quit) return SendError(res, 502, quit.error());
    SendJson(res, {{"status", "quit"}});
  });

  http.Post("/v1/library/scan", [&s](const Request& req, Response& res) {
    s.RefreshServerGamesLater(/*asked=*/true);
    s.StartJob(req, res, "scan", "", "Scanning your library",
               [&s](JobRegistry::Progress& progress) -> Result<json> {
                 progress.Uncancellable();
                 const library::ScanSummary summary = s.Scan();
                 return json{{"added", summary.added},
                             {"missing", summary.missing},
                             {"restored", summary.restored},
                             {"moved", summary.moved}};
               });
  });

  http.Get("/v1/library/unclear", [&s](const Request&, Response& res) {
    json moves = json::array();
    for (const library::UnclearMove& move : s.unclear_moves.All()) {
      json entry = library::UnclearMoves::ToJson(move, s.games);
      json games = json::array();
      for (json& game : entry["games"]) {
        if (!s.Conceals(game.value("id", std::string()))) games.push_back(std::move(game));
      }
      if (games.empty()) continue;
      entry["games"] = std::move(games);
      moves.push_back(std::move(entry));
    }
    SendJson(res, {{"moves", std::move(moves)}});
  });

  http.Post("/v1/library/unclear", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape = R"({"folder": "...", "id"?: "..."})";
    const auto parsed = BodyObject(req, res, kShape);
    if (!parsed) return;
    const json& body = *parsed;
    if (!body.contains("folder") || !body["folder"].is_string() ||
        (body.contains("id") && !body["id"].is_string() && !body["id"].is_null())) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    const auto move = s.unclear_moves.Find(body["folder"].get<std::string>());
    if (!move) return SendError(res, 404, "move_not_found", "no unclear move for that folder");
    std::optional<std::string> id;
    if (body.contains("id") && body["id"].is_string()) {
      id = body["id"].get<std::string>();
      if (!std::ranges::contains(move->ids, *id)) {
        return SendError(res, 400, "invalid_body", "that game isn't one this folder could be");
      }
    }
    library::Scanner scanner(s.config, s.games, s.events);
    scanner.UseUnclearMoves(s.unclear_moves);
    auto settled = scanner.Settle(move->folder, id);
    if (!settled) return SendError(res, 409, settled.error());
    s.SyncDesktopEntry(settled->id);
    if (!id) {
      s.QueueMetadata({*settled});
      // Set up like a game a scan adds.
      if (settled->status == model::GameStatus::SettingUp && s.config.GetBool("auto_setup"))
        s.ProvisionLater(*settled);
    }
    SendJson(res, s.Record(*settled));
  });

  // One game at a time, since a move can copy a whole game. Each moved game
  // publishes its own game.updated.
  http.Post("/v1/library/relocate", [&s](const Request& req, Response& res) {
    const json body = req.body.empty() ? json::object() : json::parse(req.body, nullptr, false);
    const auto ids = body.is_object() ? StringList(body, "ids") : std::nullopt;
    if (!ids) return SendError(res, 400, "invalid_body", R"(expected no body, or {"ids": [...]})");

    std::vector<model::Game> games = s.games.All();
    int skipped = 0;
    if (body.contains("ids")) {
      skipped = static_cast<int>(
          std::ranges::count_if(*ids, [&](const std::string& id) { return !s.games.Find(id); }));
      std::erase_if(games,
                    [&](const model::Game& game) { return !std::ranges::contains(*ids, game.id); });
    }
    s.StartJob(req, res, "relocate", "", "Moving games into Mira's folders",
               [&s, games = std::move(games),
                skipped](JobRegistry::Progress& progress) mutable -> Result<json> {
                 int moved = 0;
                 std::vector<std::string> moved_ids;
                 int done = 0;
                 json errors = json::array();
                 bool stopped = false;
                 for (const model::Game& listed : games) {
                   // Between games, so the one moving finishes and the rest stay put.
                   if ((stopped = ThisTaskStop().stop_requested())) break;
                   // A hidden game's name stays out of progress a locked client can read later.
                   progress.Report(done++, static_cast<int>(games.size()),
                                   store::IsHidden(listed) ? std::string() : listed.name);
                   // Per game, so scans can run between moves.
                   auto folders_lock = s.games.LockFolders();
                   // Read again now: earlier moves take time, and the game may have changed
                   // meanwhile.
                   const auto current = s.games.Find(listed.id);
                   if (!current) {
                     ++skipped;
                     continue;
                   }
                   const model::Game& game = *current;
                   // Held for the whole move, so the game can't launch from half-moved files.
                   const auto claim = s.Claim(game.id, "moved");
                   if (!claim) {
                     errors.push_back(BatchFailure(game.id, claim.error()));
                     continue;
                   }
                   auto relocated = library::Relocate(s.config, game, {}, s.games.All());
                   if (!relocated) {
                     log::Warn("relocate failed for {}: {}", game.id, relocated.error().message);
                     errors.push_back(BatchFailure(game.id, relocated.error()));
                     continue;
                   }
                   if (relocated->install_path == game.install_path &&
                       relocated->data_dir == game.data_dir &&
                       relocated->exe_path == game.exe_path) {
                     continue;
                   }
                   auto saved = s.games.Update(game.id, [&](model::Game& g) {
                     g.install_path = relocated->install_path;
                     g.exe_path = relocated->exe_path;
                     g.data_dir = relocated->data_dir;
                     g.source = relocated->source;
                     g.source_ref = relocated->source_ref;
                     g.updated_at = model::NowSeconds();
                   });
                   if (!saved) {
                     library::UndoRelocate(game, *relocated);
                     errors.push_back(BatchFailure(game.id, saved.error()));
                     continue;
                   }
                   library::PruneEmptyContainers(s.config, library::SortingFolderOf(s.config, game),
                                                 s.games.All());
                   s.events.Publish("game.updated", s.Record(*saved));
                   moved_ids.push_back(game.id);
                   ++moved;
                 }
                 s.SyncDesktopEntries();
                 // A game sorted by a link needs its link pointed at its new folder.
                 s.SortByTags(std::move(moved_ids));
                 if (stopped)
                   return Err(codes::kCancelled, std::format("Stopped after moving {}.", moved));
                 const int failed = static_cast<int>(errors.size());
                 return json{{"moved", moved},
                             {"failed", failed},
                             {"skipped", skipped},
                             {"errors", std::move(errors)}};
               });
  });

  // --- drops -------------------------------------------------------------

  http.Get("/v1/library/drops", [&s](const Request&, Response& res) {
    json drops = json::array();
    for (const library::Drop& drop : s.drops.All()) drops.push_back(library::Drops::ToJson(drop));
    SendJson(res, {{"drops", std::move(drops)}});
  });

  http.Post("/v1/library/drops", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape =
        R"({"path": "...", "choice": "game", "app" or an emulator id})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const std::string path = core::JsonString(*body, "path");
    const std::string choice = core::JsonString(*body, "choice");
    if (path.empty() || choice.empty()) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    s.StartJob(req, res, "sort_drop", path,
               "Sorting " + std::filesystem::path(path).filename().string(),
               [&s, path, choice](JobRegistry::Progress& progress) -> Result<json> {
                 progress.Uncancellable();
                 if (auto settled = s.drops.Settle(path, choice); !settled)
                   return std::unexpected(settled.error());
                 return json::object();
               });
  });

  // --- archives ----------------------------------------------------------

  http.Get("/v1/library/archives", [&s](const Request&, Response& res) {
    json archives = json::array();
    for (const library::FoundArchive& archive : s.found_archives.All())
      if (!s.Conceals(archive.path.string()))
        archives.push_back(library::FoundArchives::ToJson(archive));
    SendJson(res, {{"archives", std::move(archives)}});
  });

  // What's inside, so everything is asked before extracting. `password` is tried after the saved
  // ones.
  http.Post("/v1/library/archives/inspect", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"path": "...", "password"?: "..."})");
    if (!body) return;
    const auto archive = s.found_archives.Find(core::JsonString(*body, "path"));
    if (!archive || s.Conceals(archive->path.string()))
      return SendError(res, 404, codes::kArchiveNotFound, "no archive waits there");
    if (library::StillDownloading(archive->path))
      return SendError(res, 409, "archive_downloading",
                       "This archive is still downloading. Mira offers it again once it's done.");
    std::vector<std::string> passwords = s.downloads.Passwords();
    const std::string given = core::JsonString(*body, "password");
    if (!given.empty()) passwords.push_back(given);
    const auto listing = library::ListArchive(archive->path, passwords);
    if (!listing) return SendError(res, 409, listing.error());
    const std::string stem = library::StemWithoutArchiveExtension(archive->path).string();
    std::vector<library::Detector::ListedFile> files;
    std::map<std::string, std::uintmax_t> sizes;
    std::uintmax_t bytes = 0;
    for (const library::ArchiveEntry& entry : listing->entries) {
      files.push_back({entry.path, static_cast<std::int64_t>(entry.size)});
      sizes[entry.path.generic_string()] = entry.size;
      bytes += entry.size;
    }
    const library::Detector::Result found =
        library::Detector(library::SettingsFromConfig(s.config)).DetectListed(files, stem);
    json programs = json::array();
    for (const model::Candidate& candidate : found.candidates)
      programs.push_back({{"path", candidate.rel_path},
                          {"bytes", sizes[candidate.rel_path]},
                          {"platform", model::ToString(candidate.kind)},
                          {"installer", candidate.is_installer}});
    json answer = library::FoundArchives::ToJson(*archive);
    answer["password_needed"] = !listing->password.has_value();
    // Named for the one folder it holds when its own name says nothing.
    std::string name = strings::CleanGameName(stem);
    if (strings::IsGenericName(name) && !files.empty()) {
      const std::filesystem::path top = *files.front().path.begin();
      const bool single =
          std::ranges::all_of(files, [&](const library::Detector::ListedFile& file) {
            return file.path.has_parent_path() && *file.path.begin() == top;
          });
      if (single) name = strings::CleanGameName(top.string());
    }
    answer["suggested_name"] = name;
    answer["programs"] = std::move(programs);
    answer["unpacked_bytes"] = bytes;
    std::error_code ec;
    const auto space = std::filesystem::space(archive->path.parent_path(), ec);
    answer["free_bytes"] = ec ? json() : json(space.available);
    SendJson(res, answer);
  });

  http.Post("/v1/library/archives/extract", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(
        req, res,
        R"({"path": "...", "password"?, "delete_archive"?, "name"?, "exe_path"?, "app"?, "installer"?, "steam_appid"?})");
    if (!body) return;
    const auto archive = s.found_archives.Find(core::JsonString(*body, "path"));
    if (!archive || s.Conceals(archive->path.string()))
      return SendError(res, 404, codes::kArchiveNotFound, "no archive waits there");
    if (library::StillDownloading(archive->path))
      return SendError(res, 409, "archive_downloading",
                       "This archive is still downloading. Mira offers it again once it's done.");
    auto choices = library::ParseSetupChoices(*body);
    if (!choices) return SendError(res, 400, choices.error());
    if (body->contains("delete_archive") && !(*body)["delete_archive"].is_boolean())
      return SendError(res, 400, "invalid_body", "\"delete_archive\" must be true or false");
    const auto holder = library::HolderOf(archive->path, archive->outputs);
    if (holder && holder->certain)
      return SendError(res, 409, "archive_busy", std::format("{} is extracting it", holder->name));
    std::vector<std::string> passwords = s.downloads.Passwords();
    const std::string given = core::JsonString(*body, "password");
    if (!given.empty()) passwords.push_back(given);
    library::ExtractOptions options{.password = {},
                                    .choices = std::move(*choices),
                                    .delete_archive = body->value("delete_archive", true)};
    // Taken now, so a second request or a new folder of its name doesn't touch it.
    if (!s.found_archives.Take(archive->path))
      return SendError(res, 404, codes::kArchiveNotFound, "no archive waits there");
    // A job cancelled before its turn never runs: the archive is offered again once it's dropped.
    const std::shared_ptr<bool> started(new bool(false), [&s, archive = *archive](bool* ran) {
      std::error_code ec;
      if (!*ran && !s.stopping.load() && std::filesystem::exists(archive.path, ec))
        s.found_archives.Offer(archive);
      delete ran;
    });
    s.StartJob(
        req, res, "extract_archive", archive->path.string(),
        "Extracting " + archive->path.filename().string(),
        [&s, archive = *archive, options, passwords, given,
         started](JobRegistry::Progress& progress) mutable -> Result<json> {
          *started = true;
          const auto run = [&]() -> Result<std::filesystem::path> {
            const auto password = library::FindPassword(archive.path, passwords);
            if (!password) return std::unexpected(password.error());
            if (!*password)
              return Err("password_needed", given.empty() ? "No saved password opens it."
                                                          : "That password doesn't open it.");
            options.password = **password;
            if (!given.empty() && given == options.password) s.downloads.RememberPassword(given);
            return library::ExtractFound(s.config, archive, options,
                                         [&](int percent) { progress.Report(percent, 100); });
          };
          const auto placed = run();
          if (!placed) {
            // Still there to try again.
            std::error_code ec;
            if (std::filesystem::exists(archive.path, ec)) s.found_archives.Offer(archive);
            return std::unexpected(placed.error());
          }
          return json{{"folder", placed->string()}};
        });
  });

  // Another app extracts it: its folder is picked up like any other.
  http.Post("/v1/library/archives/leave", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"path": "..."})");
    if (!body) return;
    const std::string path = core::JsonString(*body, "path");
    if (s.Conceals(path) || !s.found_archives.Take(path))
      return SendError(res, 404, codes::kArchiveNotFound, "no archive waits there");
    res.status = 204;
  });

  // --- import ------------------------------------------------------------

  http.Post("/v1/library/import/classify", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape = R"({"path": "/absolute/path"})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const std::string path = core::JsonString(*body, "path");
    if (!std::filesystem::path(path).is_absolute()) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
      if (ec)
        return SendError(res, 500, "io_error",
                         std::format("couldn't check {}: {}", path, ec.message()));
      return SendError(res, 404, "not_found", path + " doesn't exist");
    }
    const library::ImportGuess guess = library::ClassifyImport(path);
    // The programs that could start it, best first: the folder's, scored as a scan would, or the
    // file itself.
    json programs = json::array();
    if (std::filesystem::is_directory(path, ec)) {
      const auto found =
          library::Detector(library::SettingsFromConfig(s.config)).Detect(path).candidates;
      for (const model::Candidate& candidate : found | std::views::take(8)) {
        programs.push_back({{"path", candidate.rel_path},
                            {"platform", std::string(model::ToString(candidate.kind))},
                            {"installer", candidate.is_installer}});
      }
    } else {
      const std::string name = std::filesystem::path(path).filename().string();
      programs.push_back({{"path", name},
                          {"platform", std::string(model::ToString(library::PlatformOfFile(path)))},
                          {"installer", library::LooksLikeInstaller(
                                            name, library::SettingsFromConfig(s.config))}});
    }
    const bool installer = !programs.empty() && programs.front()["installer"].get<bool>();
    json out{{"kind", std::string(library::ImportKindName(guess.kind))},
             {"name", guess.name},
             {"reason", guess.reason},
             {"installer", installer}};
    out["programs"] = std::move(programs);
    SendJson(res, out);
  });

  http.Post("/v1/library/import", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape = R"({"path": "/absolute/path", "kind": "game" or "app"})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const std::string path = core::JsonString(*body, "path");
    const std::optional<library::ImportKind> kind =
        library::ParseImportKind(core::JsonString(*body, "kind"));
    if (!std::filesystem::path(path).is_absolute() || !kind) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    s.StartJob(
        req, res, "import_path", path, "Adding " + std::filesystem::path(path).filename().string(),
        [&s, path, kind = *kind](JobRegistry::Progress& progress) -> Result<json> {
          progress.Uncancellable();
          const Result<std::filesystem::path> target = library::ImportInto(s.config, path, kind);
          if (!target) return std::unexpected(target.error());
          return json{{"path", target->string()}};
        });
  });

  // --- steam ------------------------------------------------------------

  http.Post("/v1/steam/scan", [&s](const Request& req, Response& res) {
    s.StartJob(req, res, "import", "steam", "Importing from Steam",
               [&s](JobRegistry::Progress& progress) {
                 progress.Uncancellable();
                 return s.ScanSteam();
               });
  });

  http.Get("/v1/steam/accounts",
           [&s](const Request&, Response& res) { SendJson(res, SteamAccountsJson(s)); });

  // The Web API key in text the user copied, so a client can save it once it's on the clipboard.
  // `null` when the text holds none.
  http.Post("/v1/steam/key/find", [](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"text": "..."})");
    if (!body) return;
    if (!body->contains("text") || !(*body)["text"].is_string())
      return SendError(res, 400, "invalid_body", R"(expected {"text": "..."})");
    const std::string key = steam::FindWebApiKey((*body)["text"].get<std::string>());
    SendJson(res, {{"key", key.empty() ? json(nullptr) : json(key)}});
  });

  http.Get("/v1/steam/libraries", [&s](const Request&, Response& res) {
    json libraries = json::array();
    for (const steam::InstallLibrary& library : steam::InstallLibraries(s.config))
      libraries.push_back({{"path", library.path.string()}, {"free_bytes", library.free_bytes}});
    SendJson(res, libraries);
  });

  http.Post("/v1/steam/open", [&s](const Request&, Response& res) {
    Command command;
    command.argv = steam::SteamCommand(s.config);
    if (auto spawned = runner::SpawnReaped(command); !spawned)
      return SendError(res, 500, spawned.error());
    SendJson(res, {{"status", "opened"}});
  });

  http.Get("/v1/steam/installed",
           [&s](const Request&, Response& res) { SendJson(res, SteamInstalledJson(s)); });

  // What Set up Mira shows it found, in one reply: Steam, its accounts and installed games, the
  // launchers it can import from, GameMode, and what Vulkan still needs.
  http.Get("/v1/system/detect", [&s](const Request&, Response& res) {
    json steam = SteamAccountsJson(s);
    steam["games"] = SteamInstalledJson(s)["games"];
    SendJson(res, {{"steam", std::move(steam)},
                   {"lutris", lutris::FindLutrisDataDir(s.config).has_value()},
                   {"heroic", heroic::FindHeroicConfigDir(s.config).has_value()},
                   {"gamemode",
                    {{"installed", gamemode::IsInstalled()},
                     {"daemon_running", gamemode::IsDaemonRunning()}}},
                   {"vulkan", system::Report("vulkan")}});
  });

  http.Post("/v1/steam/status", [&s](const Request& req, Response& res) {
    const json body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
    if (body.is_discarded() || !body.is_object())
      return SendError(res, 400, "invalid_body", "expected a JSON object");
    const auto set =
        steam::SetFriendsStatus(body.value("status", std::string()), steam::SteamPidFile(s.config),
                                steam::SteamCommand(s.config));
    if (!set) return SendError(res, codes::StatusOf(set.error().code, 409), set.error());
    SendJson(res, {{"status", body.value("status", std::string())}});
  });

  http.Post("/v1/steam/bigpicture", [&s](const Request&, Response& res) {
    Command command;
    command.argv = steam::SteamCommand(s.config);
    command.argv.push_back("steam://open/bigpicture");
    if (auto spawned = runner::SpawnReaped(command); !spawned)
      return SendError(res, 500, spawned.error());
    SendJson(res, {{"status", "opened"}});
  });

  // --- lutris -----------------------------------------------------------

  http.Get("/v1/lutris", [&s](const Request&, Response& res) {
    const auto dir = lutris::FindLutrisDataDir(s.config);
    SendJson(res, {{"found", dir.has_value()}, {"data_dir", dir ? dir->string() : ""}});
  });

  http.Post("/v1/lutris/import", [&s](const Request& req, Response& res) {
    s.StartJob(req, res, "import", "lutris", "Importing from Lutris",
               [&s](JobRegistry::Progress& progress) -> Result<json> {
                 progress.Uncancellable();
                 lutris::LutrisImporter importer(s.config, s.games, s.events);
                 auto summary = importer.Import();
                 if (!summary) return std::unexpected(summary.error());
                 json result = s.FinishImport("lutris", *summary);
                 result["other_runner"] = summary->other_runner;
                 result["incomplete"] = summary->incomplete;
                 return result;
               });
  });

  // --- heroic -----------------------------------------------------------

  http.Get("/v1/heroic", [&s](const Request&, Response& res) {
    const auto dir = heroic::FindHeroicConfigDir(s.config);
    SendJson(res, {{"found", dir.has_value()}, {"config_dir", dir ? dir->string() : ""}});
  });

  http.Post("/v1/heroic/import", [&s](const Request& req, Response& res) {
    s.StartJob(req, res, "import", "heroic", "Importing from Heroic",
               [&s](JobRegistry::Progress& progress) -> Result<json> {
                 progress.Uncancellable();
                 heroic::HeroicImporter importer(s.config, s.games, s.events);
                 auto summary = importer.Import();
                 if (!summary) return std::unexpected(summary.error());
                 json result = s.FinishImport("heroic", *summary);
                 result["unsupported"] = summary->unsupported;
                 result["incomplete"] = summary->incomplete;
                 return result;
               });
  });

  // --- sources --------------------------------------------------------------

  http.Get(R"(/v1/sources/([a-z0-9-]+)/removal)", [&s](const Request& req, Response& res) {
    auto plan = library::PlanRemoval(s.config, s.games, req.matches[1].str());
    if (!plan) return SendError(res, 404, plan.error());
    json games = json::array();
    for (const library::RemovalGame& game : plan->games) {
      games.push_back({{"id", game.id}, {"name", game.name}, {"deletes", game.deletes}});
    }
    json tools = json::array();
    for (const library::RemovalPlan::Tool& tool : plan->tools)
      tools.push_back({{"name", tool.name}, {"path", tool.path}});
    json purged = json::array();
    for (const library::RemovalGame& game : plan->purged)
      purged.push_back({{"id", game.id}, {"name", game.name}});
    SendJson(res, {{"source", plan->source},
                   {"tools", tools},
                   {"games", games},
                   {"program_dir", plan->program_dir},
                   {"in_program_dir", plan->in_program_dir},
                   {"packages", plan->packages},
                   {"uninstall", plan->uninstall},
                   {"data", plan->data},
                   {"kept", plan->kept},
                   {"roms", plan->roms},
                   {"move_to", plan->move_to},
                   {"rom_folder", plan->rom_folder},
                   {"purged", purged},
                   {"signs_out", plan->signs_out}});
  });

  http.Post(R"(/v1/sources/([a-z0-9-]+)/remove)", [&s](const Request& req, Response& res) {
    const std::string source = req.matches[1].str();
    // Checked now, so an unknown source is a 404 rather than a failed job.
    const auto plan = library::PlanRemoval(s.config, s.games, source);
    if (!plan) return SendError(res, 404, plan.error());
    // An import or setup still running would add games back after they're gone.
    if (s.jobs.RunningFor(source))
      return SendError(
          res, 409, "source_busy",
          std::format("{} is still busy (importing or setting up); remove it once that's done",
                      source));
    // A mod manager's games are purged, so none may be open in it, running or busy meanwhile.
    auto held = std::make_shared<std::vector<proc::ProcessSupervisor::Reservation>>();
    std::set<std::string> claimed;
    if (const modmanagers::ModManager* manager = modmanagers::Find(source)) {
      for (const library::RemovalGame& game : plan->purged) {
        if (std::ranges::contains(s.supervisor.Tools(game.id), manager->id,
                                  &proc::ProcessSupervisor::Tool::id))
          return SendError(res, 409, modmanagers::OpenError(*manager, game.name));
        auto claim = s.Claim(game.id, "removing a mod manager");
        if (!claim) return SendError(res, 409, claim.error());
        held->push_back(std::move(*claim));
        claimed.insert(game.id);
      }
    }
    // Its games leave the library, and may lose their files: none may be running or busy.
    for (const library::RemovalGame& game : plan->games) {
      if (std::ranges::contains(plan->purged, game.id, &library::RemovalGame::id)) continue;
      auto claim = s.Claim(game.id, "removing its source");
      if (!claim) return SendError(res, 409, claim.error());
      held->push_back(std::move(*claim));
      claimed.insert(game.id);
    }
    const json body = json::parse(req.body, nullptr, false);
    const bool delete_data = body.is_object() && body.value("delete_data", false);
    library::RomChoice roms;
    if (body.is_object()) {
      roms.delete_files = body.value("delete_roms", false);
      roms.move_to = body.value("move_roms_to", std::string());
      roms.delete_rom_folder = body.value("delete_rom_folder", false);
    }
    s.StartJob(req, res, "remove_source", source, "Removing " + source,
               [&s, source, delete_data, roms, held,
                claimed = std::move(claimed)](JobRegistry::Progress& progress) -> Result<json> {
                 progress.Uncancellable();
                 auto removed = library::RemoveSource(s.config, s.games, s.events, source,
                                                      delete_data, roms, claimed);
                 if (!removed) return std::unexpected(removed.error());
                 for (const StoreInstalls::Install& paused : s.store_installs.Paused())
                   if (paused.source == source)
                     s.store_installs.TakePaused(StoreInstalls::Target(paused));
                 s.SyncDesktopEntries();
                 s.events.Publish("sources.changed", {{"source", source}, {"ready", true}});
                 return json{{"removed", removed->removed}, {"problems", removed->problems}};
               });
  });

  const auto source_json = [](const std::map<std::string, int>& counts,
                              const store::SourceState& state) {
    const auto found = counts.find(state.id);
    return json{{"id", state.id},
                {"added", state.added || state.id == "local"},
                {"in_library", state.in_library},
                {"in_sidebar", state.in_sidebar},
                {"in_hidden_sidebar", state.in_hidden_sidebar.value_or(state.in_sidebar)},
                {"position", state.position},
                {"imported_at", state.imported_at},
                {"games", found == counts.end() ? 0 : found->second}};
  };

  // Every source, stored or not.
  const auto all_sources = [&s] {
    std::map<std::string, store::SourceState, std::less<>> saved;
    for (store::SourceState& state : s.games.Sources()) saved.emplace(state.id, std::move(state));
    std::vector<store::SourceState> states;
    for (const std::string& id : kSourceIds) {
      const auto found = saved.find(id);
      states.push_back(found != saved.end() ? found->second : store::SourceState{.id = id});
    }
    return states;
  };
  // Hidden mode's own list, starting from the one it mirrors now.
  const auto copy_sidebar = [&s, all_sources] {
    std::map<std::string, bool> shown;
    for (const store::SourceState& state : all_sources()) shown[state.id] = state.in_sidebar;
    s.games.SetHiddenSidebar(shown);
  };

  http.Get("/v1/sources", [&s, source_json, all_sources](const Request&, Response& res) {
    std::vector<store::SourceState> states = all_sources();
    // Never-ordered sources (position 0) go last, in default order.
    std::ranges::stable_sort(states, std::ranges::less{}, [](const store::SourceState& state) {
      return state.position == 0 ? std::numeric_limits<int>::max() : state.position;
    });
    const auto counts = s.games.CountBySource(s.hidden.Locked());
    json sources = json::array();
    for (const store::SourceState& state : states) sources.push_back(source_json(counts, state));
    SendJson(res,
             {{"sources", sources}, {"hidden_sidebar_mirrors", s.games.HiddenSidebarMirrors()}});
  });

  http.Put("/v1/sources/hidden-sidebar", [&s, copy_sidebar](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"mirrors": true})");
    if (!body) return;
    if (!body->contains("mirrors") || !(*body)["mirrors"].is_boolean())
      return SendError(res, 400, "invalid_body", R"(expected {"mirrors": true|false})");
    const bool mirrors = (*body)["mirrors"].get<bool>();
    if (mirrors) {
      s.games.SetHiddenSidebar({});
    } else if (s.games.HiddenSidebarMirrors()) {
      copy_sidebar();
    }
    SendJson(res, {{"hidden_sidebar_mirrors", s.games.HiddenSidebarMirrors()}});
    s.events.Publish("sources.changed", {{"source", ""}});
  });

  http.Patch(R"(/v1/sources/([a-z0-9-]+))", [&s, source_json, copy_sidebar](const Request& req,
                                                                            Response& res) {
    const std::string id = req.matches[1].str();
    if (std::ranges::find(kSourceIds, id) == kSourceIds.end()) {
      return SendError(res, 404, "unknown_source", std::format("no source named \"{}\"", id));
    }
    const auto body = BodyObject(req, res, R"({"in_library": true, "in_sidebar": true})");
    if (!body) return;
    // Added back while it's still being removed, the removal's end would undo it.
    if (const auto added = body->find("added");
        added != body->end() && added->is_boolean() && added->get<bool>()) {
      if (const auto running = s.jobs.RunningFor(id)) {
        const auto job = s.jobs.Find(*running);
        if (job && job->value("kind", "") == "remove_source")
          return SendError(res, 409, "source_busy",
                           std::format("{} is still being removed; add it once that's done", id));
      }
    }
    // A change made in hidden mode gives it a list of its own, from then on apart from in_sidebar.
    const auto hidden = body->find("in_hidden_sidebar");
    const bool hidden_change = hidden != body->end() && hidden->is_boolean();
    if (hidden_change && s.games.HiddenSidebarMirrors()) copy_sidebar();
    bool was_added = false;
    const store::SourceState state = s.games.UpdateSource(id, [&](store::SourceState& state) {
      if (hidden_change) state.in_hidden_sidebar = hidden->get<bool>();
      const auto flag = [&body](const char* key, bool& field) {
        if (body->contains(key) && (*body)[key].is_boolean()) field = (*body)[key].get<bool>();
      };
      was_added = state.added;
      flag("added", state.added);
      if (state.added && !was_added) {
        state.enabled = true;  // setting a source up means wanting its games
        state.in_library = true;
        state.in_sidebar = true;  // added back, it shows again like a new one
      }
      if (was_added && !state.added) state.enabled = false;  // taken off, it's off
      flag("in_library", state.in_library);
      flag("in_sidebar", state.in_sidebar);
    });
    // Steam added before it's installed is looked for from now on.
    if (id == "steam" && state.added != was_added && s.on_roots_changed) s.on_roots_changed();
    SendJson(res, source_json(s.games.CountBySource(s.hidden.Locked()), state));
    s.events.Publish("sources.changed", {{"source", id}});
  });

  http.Put("/v1/sources/order", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"order": ["steam", "..."]})");
    if (!body) return;
    const auto order = StringList(*body, "order");
    if (!order || !body->contains("order"))
      return SendError(res, 400, "invalid_body", R"(expected {"order": [...]})");
    std::vector<std::string> ids;
    for (const std::string& id : *order) {
      if (std::ranges::find(kSourceIds, id) != kSourceIds.end()) ids.push_back(id);
    }
    s.games.SetSourceOrder(ids);
    SendJson(res, {{"ok", true}});
    s.events.Publish("sources.changed", {{"source", ""}});
  });

  const auto send_source_runner = [](Response& res, const Result<library::SourceRunner>& runner) {
    if (!runner) {
      const int status = codes::StatusOf(runner.error().code, 400);
      return SendError(res, status, runner.error());
    }
    SendJson(res, {{"runner_ref", runner->runner_ref},
                   {"games", runner->games},
                   {"differing", runner->differing}});
  };

  http.Get(R"(/v1/sources/([a-z0-9-]+)/runner)", [&s, send_source_runner](const Request& req,
                                                                          Response& res) {
    send_source_runner(res, library::GetSourceRunner(s.config, s.games, req.matches[1].str()));
  });

  http.Post(R"(/v1/sources/([a-z0-9-]+)/runner)", [&s, send_source_runner](const Request& req,
                                                                           Response& res) {
    constexpr std::string_view kShape = R"({"runner_ref": "kind:name", "apply_to_games"?: bool})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const json& b = *body;
    if (!b.contains("runner_ref") || !b["runner_ref"].is_string()) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    const auto runner = library::SetSourceRunner(s.config, s.games, req.matches[1].str(),
                                                 b["runner_ref"].get<std::string>(),
                                                 b.value("apply_to_games", false));
    if (runner) {
      for (const std::string& id : runner->changed) {
        if (const auto game = s.games.Find(id)) s.events.Publish("game.updated", s.Record(*game));
      }
    }
    send_source_runner(res, runner);
  });

  // --- library (what the account owns, across sources) ------------------

  http.Get("/v1/library/size", [&s](const Request& req, Response& res) {
    const std::string source = Param(req, "source");
    const std::string ref = Param(req, "ref");
    if (source.empty() || ref.empty())
      return SendError(res, 400, "invalid_param", "source and ref are both needed");
    const auto size = library::FetchInstallSize(s.config, source, ref);
    if (!size) {
      const std::string& code = size.error().code;
      return SendError(res, codes::StatusOf(code, 502), size.error());
    }
    SendJson(res,
             {{"download_bytes", size->download_bytes}, {"install_bytes", size->install_bytes}});
  });

  http.Get("/v1/library", [&s](const Request& req, Response& res) {
    const std::string source = Param(req, "source");
    auto entries = s.catalogs.List(s.config, s.games, s.events, s.catalog_checks, source,
                                   BoolParam(req, "fresh"));
    if (!entries) {
      const bool unknown = entries.error().code == "unknown_source";
      return SendError(res, unknown ? 400 : StatusFor(entries.error(), 502), entries.error());
    }
    const auto steam_tags = metadata::StoredSteamTags(s.games.Metadata());
    const auto reviews = s.games.Metadata().SteamReviews();
    const std::set<std::string> hidden_keys = s.games.HiddenKeys();
    json out = json::array();
    const bool locked = s.hidden.Locked();
    for (const library::CatalogEntry& entry : *entries) {
      const std::string key = entry.source + "-" + entry.ref;
      const bool hidden = hidden_keys.contains(key);
      if (locked && hidden) continue;
      out.push_back({{"source", entry.source},
                     {"ref", entry.ref},
                     {"title", entry.title},
                     {"installed", entry.installed},
                     {"game_id", entry.game_id},
                     {"play_seconds", entry.play_seconds},
                     {"owned", entry.owned},
                     {"hidden", hidden}});
      if (!entry.url.empty()) out.back()["store_url"] = entry.url;
      if (!entry.host.empty() && !entry.installed) out.back()["host"] = entry.host;
      if (!entry.category.empty()) out.back()["category"] = entry.category;
      if (entry.update) out.back()["update"] = true;
      if (std::string tier = s.games.Metadata().ProtonDbTier(key); !tier.empty()) {
        out.back()["protondb_tier"] = std::move(tier);
      }
      if (const auto tags = steam_tags.find(key);
          tags != steam_tags.end() && tags->second && !tags->second->empty()) {
        out.back()["steam_tags"] = *tags->second;
      }
      if (const auto found = reviews.find(key);
          found != reviews.end() && found->second.is_object()) {
        const json& r = found->second;
        const std::int64_t total = r.value("total_reviews", std::int64_t{0});
        if (total > 0) {
          const std::int64_t positive = r.value("total_positive", std::int64_t{0});
          out.back()["steam_reviews"] = {
              {"score_description", r.value("score_description", std::string())},
              {"percent_positive", (positive * 100 + total / 2) / total},
              {"total_reviews", total}};
        }
      }
    }
    SendJson(res, std::move(out));
  });

  // Keyed by {source, ref}, since the title isn't tracked yet. "update" in the
  // event payload tells an update from an install.
  auto library_install_or_update = [&s](const Request& req, Response& res, bool is_update) {
    constexpr std::string_view kShape =
        R"({"source": "epic"|"steam"|"gog"|"itch"|"amazon", "ref": "..."})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const json& b = *body;
    if (!b.contains("source") || !b["source"].is_string() || !b.contains("ref") ||
        !b["ref"].is_string()) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    const std::string source = b["source"];
    const std::string ref = b["ref"];

    library::ILibrarySource* src = library::FindSource(source);
    if (src == nullptr) {
      return SendError(res, 400, "unknown_source",
                       std::format("no installable source named \"{}\"", source));
    }
    if (!IsSafeRef(ref)) return SendError(res, 400, "invalid_ref", "that ref isn't a store id");
    // A Steam game goes into the library picked from GET /v1/steam/libraries.
    if (source == "steam" && !is_update && !s.jobs.RunningFor(source + "-" + ref))
      steam::PickLibrary(ref, b.contains("library") && b["library"].is_string()
                                  ? b["library"].get<std::string>()
                                  : std::string());

    StartLibraryInstall(s, req, res, *src, source, ref, is_update);
  };
  http.Get("/v1/library/artwork", [&s](const Request& req, Response& res) {
    const std::string source = Param(req, "source");
    const std::string ref = Param(req, "ref");
    if (library::FindSource(source) == nullptr || !IsSafeRef(ref)) {
      return SendError(res, 400, "invalid_request", "expected ?source=<store>&ref=<ref>");
    }
    SendCachedArtwork(s.games.Metadata(), source + "-" + ref, "cover", res);
  });

  http.Get("/v1/library/metadata", [&s](const Request& req, Response& res) {
    const std::string source = Param(req, "source");
    const std::string ref = Param(req, "ref");
    if (library::FindSource(source) == nullptr || !IsSafeRef(ref)) {
      return SendError(res, 400, "invalid_request", "expected ?source=<store>&ref=<ref>");
    }
    if (!s.games.Metadata().Has(source + "-" + ref)) {
      return SendError(res, 404, "metadata_not_found", "no metadata cached for this title yet");
    }
    SendJson(res, s.games.Metadata().Read(source + "-" + ref));
  });

  http.Post("/v1/library/artwork", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape =
        R"({"source": "...", "titles": [{"ref": "...", "title": "..."}]})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const json& b = *body;
    const auto text = [](const json& object, const char* key) {
      const auto found = object.find(key);
      return found != object.end() && found->is_string() ? found->get<std::string>()
                                                         : std::string();
    };
    const std::string source = text(b, "source");
    if (library::FindSource(source) == nullptr || !b.contains("titles") ||
        !b["titles"].is_array()) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    if (!s.config.GetBool("metadata.fetch")) return SendJson(res, {{"queued", 0}});

    std::vector<model::Game> titles;
    for (const json& entry : b["titles"]) {
      if (!entry.is_object()) continue;
      model::Game title;
      title.source = source;
      title.source_ref = text(entry, "ref");
      title.name = text(entry, "title");
      title.id = source + "-" + title.source_ref;
      if (!IsSafeRef(title.source_ref) || title.name.empty() ||
          !metadata::TitleNeedsFetch(s.config, s.games.Metadata(), title.id))
        continue;
      // How Fetch tells a Steam game apart.
      if (source == "steam") title.runner_ref = "steam:" + title.source_ref;
      titles.push_back(std::move(title));
    }
    SendJson(res, {{"queued", s.fetches.EnqueueTitles(s.config, s.events, std::move(titles))}},
             202);
  });

  // An installed title's game takes or drops the tag; the rest are kept as hidden titles.
  http.Post("/v1/library/hidden", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape = R"({"source": "...", "refs": ["..."], "hidden": true})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const json& b = *body;
    const json refs = b.value("refs", json());
    const std::string source = core::JsonString(b, "source");
    if (library::FindSource(source) == nullptr || !refs.is_array() || !b.contains("hidden") ||
        !b["hidden"].is_boolean() || !std::ranges::all_of(refs, [](const json& ref) {
          return ref.is_string() && IsSafeRef(ref.get<std::string>());
        })) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    const bool hide = b["hidden"].get<bool>();
    std::vector<std::string> games, titles;
    for (const json& ref : refs) {
      const std::string key = source + "-" + ref.get<std::string>();
      (s.games.Find(key) ? games : titles).push_back(key);
    }
    const auto changed = s.games.UpdateMany(games, [hide](model::Game& game) {
      const bool hidden = std::ranges::contains(game.tags, std::string("hidden"));
      if (hidden == hide) return false;
      if (hide) {
        game.tags.push_back("hidden");
      } else {
        std::erase(game.tags, std::string("hidden"));
      }
      return true;
    });
    if (!changed) return SendError(res, 500, changed.error());
    for (const model::Game& game : *changed) {
      s.SyncDesktopEntry(game.id);
      s.events.Publish("game.updated", s.Record(game));
    }
    const auto kept = s.games.SetTitlesHidden(titles, hide);
    const json payload = {{"source", source}, {"refs", refs}, {"hidden", hide}};
    // The games above changed either way, so the change is announced even when titles failed.
    s.events.Publish("library.hidden_changed", payload);
    if (!kept) return SendError(res, 500, kept.error());
    SendJson(res, payload);
  });

  http.Post("/v1/library/install", [library_install_or_update](const Request& req, Response& res) {
    library_install_or_update(req, res, false);
  });
  http.Post("/v1/library/update", [library_install_or_update](const Request& req, Response& res) {
    library_install_or_update(req, res, true);
  });
  http.Post("/v1/library/install/pause", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape = R"({"source": "epic"|"gog"|"amazon", "ref": "..."})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const json& b = *body;
    if (!b.contains("source") || !b["source"].is_string() || !b.contains("ref") ||
        !b["ref"].is_string()) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    const std::string source = b["source"];
    const std::string ref = b["ref"];
    const library::ILibrarySource* src = library::FindSource(source);
    if (src == nullptr) {
      return SendError(res, 400, "unknown_source",
                       std::format("no installable source named \"{}\"", source));
    }
    if (!src->CanPause()) {
      return SendError(res, 409, "pause_unsupported",
                       std::format("{} installs can't be paused, only cancelled", source));
    }
    const std::string target = source + "-" + ref;
    const auto job = s.jobs.RunningFor(target, {"install", "update"});
    if (!job) return SendError(res, 409, codes::kNotRunning, "no install of that title is running");
    const bool update = s.jobs.Find(*job).value_or(json::object()).value("kind", "") == "update";
    s.store_installs.Pause({.source = source, .ref = ref, .update = update});
    if (const auto cancelled = s.jobs.Cancel(*job); !cancelled) {
      s.store_installs.TakePaused(target);
      return SendError(res, 409, cancelled.error());
    }
    SendJson(res, json{{"status", "pausing"}, {"job", *job}});
  });
  http.Get("/v1/library/install/paused", [&s](const Request&, Response& res) {
    json paused = json::array();
    for (const StoreInstalls::Install& install : s.store_installs.Paused()) {
      if (!s.Conceals(StoreInstalls::Target(install)))
        paused.push_back(
            {{"source", install.source}, {"ref", install.ref}, {"update", install.update}});
    }
    SendJson(res, std::move(paused));
  });
  http.Delete("/v1/library/install/paused", [&s](const Request& req, Response& res) {
    const std::string source = Param(req, "source");
    const std::string ref = Param(req, "ref");
    const auto paused = s.store_installs.TakePaused(source + "-" + ref);
    if (!paused) return SendError(res, 404, "not_paused", "no paused install of that title");
    s.events.Publish("library.install.failed",
                     FailedEvent({{"source", source}, {"ref", ref}, {"update", paused->update}},
                                 Error{"cancelled", "Cancelled", "", {}}));
    SendJson(res, json{{"status", "cancelled"}});
  });

  // --- desktop entries --------------------------------------------------

  http.Get("/v1/desktop-entries/candidates", [&s](const Request&, Response& res) {
    desktop::DesktopEntryScanner scanner(s.config, s.games, s.events);
    auto candidates = scanner.ListCandidates();
    if (!candidates) return SendError(res, 404, candidates.error());
    json out = json::array();
    for (const auto& c : *candidates)
      out.push_back({{"id", c.id},
                     {"name", c.name},
                     {"icon", c.icon},
                     {"command", c.command},
                     {"flatpak", c.flatpak},
                     {"app", c.app}});
    SendJson(res, std::move(out));
  });

  http.Post("/v1/desktop-entries/import", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape = R"({"ids": ["..."], "apps"?: ["..."]})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const auto listed = body->contains("ids") ? StringList(*body, "ids") : std::nullopt;
    const auto apps = StringList(*body, "apps");
    if (!listed || !apps)
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));

    desktop::DesktopEntryScanner scanner(s.config, s.games, s.events);
    auto summary = scanner.Import(*listed, *apps);
    if (!summary) return SendError(res, 404, summary.error());
    s.AfterImport(summary->added_games);
    SendJson(res, {{"added", summary->added}, {"updated", summary->updated}});
  });

  http.Post("/v1/desktop-entries/sync", [&s](const Request&, Response& res) {
    s.SyncDesktopEntries();
    SendJson(res, {{"ok", true}});
  });
}

}  // namespace mira::api
