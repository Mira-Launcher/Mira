#include <httplib.h>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>

#include "api/ErrorCodes.h"
#include "api/Http.h"
#include "api/Routes.h"
#include "api/Services.h"
#include "config/Resolver.h"
#include "config/Schema.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "library/Detector.h"
#include "library/FolderTags.h"
#include "library/GameIdentity.h"
#include "library/GamePatch.h"
#include "library/LaunchOptions.h"
#include "library/PrefixNaming.h"
#include "library/Relocate.h"
#include "library/SafeFs.h"
#include "library/SourceRemoval.h"
#include "proc/Session.h"
#include "runner/RunnerRegistry.h"
#include "runner/UmuDatabase.h"
#include "saves/Backups.h"
#include "saves/Resolve.h"

namespace mira::api {
namespace {
using httplib::Request;
using httplib::Response;
using nlohmann::json;

// A batch reply's entry for an id no game has.
json UnknownGame(const std::string& id) {
  return BatchFailure(id, Error{"game_not_found", "no such game", {}, {}});
}

// A game's save backups folder for the remove card, or null when it has none.
json SavesFolder(const config::Config& config, const std::string& id) {
  if (saves::GameBackups(config, id).empty()) return nullptr;
  std::error_code ec;
  for (const std::filesystem::path& root : saves::BackupRoots(config))
    if (std::filesystem::is_directory(root / id, ec)) return (root / id).string();
  return nullptr;
}

// Whether the game's Proton build has its protonfix, and an installed build that does when it
// doesn't. Nothing for a game no installed build has a fix for.
std::optional<json> ProtonFixStatus(config::Config& config, const model::Game& game) {
  const runner::RunnerRegistry registry(config);
  const std::string ref = registry.ResolveRef(game);
  if (!ref.starts_with("proton:")) return std::nullopt;
  const runner::UmuMatch identity = runner::UmuIdentity(config, game);
  const auto resolved = registry.Resolve(ref, &game);
  if (resolved && resolved->build && runner::HasProtonFix(resolved->build->path, identity)) {
    return json{{"gameid", identity.gameid}, {"applies", true}, {"build", resolved->build->name}};
  }
  // Proton's alone: discovering Wine runs every build's `wine --version`.
  for (const model::RunnerBuild& build : registry.FindByKind("proton")->Discover(config)) {
    if (runner::HasProtonFix(build.path, identity)) {
      return json{{"gameid", identity.gameid}, {"applies", false}, {"fixed_in", build.Reference()}};
    }
  }
  return std::nullopt;
}

// The most recently written file in `dir`, or empty.
std::filesystem::path NewestFile(const std::filesystem::path& dir) {
  std::filesystem::path newest;
  std::filesystem::file_time_type newest_at{};
  std::error_code ec;
  for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code file_ec;
    if (!it->is_regular_file(file_ec)) continue;
    const auto at = it->last_write_time(file_ec);
    if (!file_ec && (newest.empty() || at > newest_at)) {
      newest = it->path();
      newest_at = at;
    }
  }
  return newest;
}

// PATCH /v1/games/{id} with `b`, already checked; `more` also changes the game in the same save.
void PatchGame(Services& s, const std::string& id, const json& b, Response& res,
               const std::function<void(model::Game&)>& more = {}) {
  const auto before = s.games.Find(id);
  // Turned into a Windows or web game without a data folder: it gets one, as POST
  // /v1/games/manual does. A game turned native keeps its data_dir, so switching back reuses the
  // same prefix.
  std::string prefix_dir;
  if (before && !model::NeedsRunnerSetup(before->platform) && before->data_dir.empty()) {
    const model::Game patched = library::ParseGamePatch(*before, b);
    if (model::NeedsRunnerSetup(patched.platform) && patched.data_dir.empty()) {
      prefix_dir = library::PrefixDir(s.config, s.games, patched).string();
    }
  }
  // Turned into a ready Windows or web game: its prefix or browser is set up in the background,
  // as POST /v1/games/manual does, and it is setting_up until then.
  // So is a game Mira found nothing to run in, once it's given a page or program.
  const bool turned = before && library::ParseGamePatch(*before, b).platform != before->platform;
  const bool was_unknown = before && before->platform == model::Platform::Unknown;
  bool provision = false;
  // Pointing it at another folder or prefix waits for a move, delete or setup that would undo it.
  std::optional<proc::ProcessSupervisor::Reservation> claim;
  if (before && (b.contains("install_path") || b.contains("data_dir"))) {
    auto held = s.Claim(id, "changed");
    if (!held && held.error().code != codes::kGameRunning) return SendError(res, 409, held.error());
    if (held) claim.emplace(std::move(*held));
  }
  auto result = s.games.Update(id, [&](model::Game& game) {
    game = library::ParseGamePatch(game, b);
    if (more) more(game);
    if (model::NeedsRunnerSetup(game.platform) && game.data_dir.empty()) game.data_dir = prefix_dir;
    provision = turned && model::NeedsRunnerSetup(game.platform) &&
                (game.status == model::GameStatus::Ready ||
                 (was_unknown && model::WaitsFor(game, model::SetupStep::Failed)));
    if (provision) game.status = model::GameStatus::SettingUp;
  });
  claim.reset();
  if (!result) return SendStoreError(res, result.error());
  s.SyncDesktopEntry(id);
  SendJson(res, s.events.Publish("game.updated", s.Record(*result)).payload);
  if (provision) s.ProvisionLater(*result);
  // Turned native, with its prefix asked to go: its saves are backed up from it first.
  if (before && b.value("drop_prefix", false) && before->platform == model::Platform::Windows &&
      result->platform == model::Platform::Native && !before->data_dir.empty() &&
      before->source != "steam" && !before->runner_ref.starts_with("steam:"))
    s.DropPrefixLater(*before);
  if (before) s.RefetchIfIdentityChanged(*before, *result);
  if (b.contains("name")) s.MatchServerGames();
  // A new folder too: a game sorted by a link needs its link pointed at it.
  if (before &&
      (before->tags != result->tags || before->folder_tag != result->folder_tag ||
       before->install_path != result->install_path || before->data_dir != result->data_dir))
    s.SortByTags({id});
}

// The removed game `id`, unless it's hidden while hidden games are locked.
std::optional<store::RemovedGame> FindRemoved(const Services& s, const std::string& id) {
  for (store::RemovedGame& game : s.games.Removed()) {
    if (game.id == id && !s.Conceals(game)) return std::move(game);
  }
  return std::nullopt;
}

}  // namespace

void RegisterGameRoutes(Router& http, Services& s) {
  // --- games ----------------------------------------------------------------

  // Leaves out games tagged "hidden" unless a tag is asked for or include_hidden=true (and always
  // while hidden games are locked).
  http.Get("/v1/games", [&s](const Request& req, Response& res) {
    const auto all = s.games.Snapshot();
    json out = json::array();
    const auto status_filter = req.params.find("status");
    const auto tag_filter = req.params.find("tag");
    const bool include_hidden = BoolParam(req, "include_hidden");
    const Services::RecordSettings settings = s.CurrentRecordSettings();
    for (const model::Game& game : *all) {
      if (s.Conceals(game)) continue;
      if (status_filter != req.params.end() &&
          status_filter->second != model::ToString(game.status)) {
        continue;
      }
      if (tag_filter != req.params.end()) {
        if (std::ranges::none_of(game.tags, [&](const std::string& tag) {
              return library::SameTag(tag, tag_filter->second);
            }))
          continue;
      } else if (!include_hidden && std::ranges::contains(game.tags, std::string("hidden"))) {
        continue;
      }
      out.push_back(s.Record(game, &settings));
    }
    SendJson(res, std::move(out));
  });

  http.Get(R"(/v1/games/([^/]+))", [&s](const Request& req, Response& res) {
    auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");
    json body = s.Record(*game);
    // What an empty runner_ref runs with, so an editor can show that runner's options.
    model::Game unpinned = *game;
    unpinned.runner_ref.clear();
    body["default_runner"] = runner::RunnerRegistry(s.config).ResolveRef(unpinned);
    body["identity"] = library::ToJson(library::Identify(s.config, *game));
    if (const std::string kept = library::TrackedByStore(*game); !kept.empty())
      body["files_kept_by"] = kept;
    if (const auto fix = ProtonFixStatus(s.config, *game)) body["protonfix"] = *fix;
    if (const auto log = NewestFile(proc::ProtonLogDir(s.games.Dir(), game->id)); !log.empty())
      body["proton_log"] = log.string();
    SendJson(res, body);
  });

  // The game's finished sessions, newest first.
  http.Get(R"(/v1/games/([^/]+)/sessions)", [&s](const Request& req, Response& res) {
    auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");
    int limit = 50;
    if (auto it = req.params.find("limit"); it != req.params.end()) {
      const std::string& raw = it->second;
      if (std::from_chars(raw.data(), raw.data() + raw.size(), limit).ec != std::errc() ||
          limit < 1) {
        return SendError(res, 400, "invalid_param", "?limit= must be a whole number, 1 or more");
      }
    }
    json sessions = json::array();
    for (const store::PlaySession& session : s.games.Sessions(game->id, limit)) {
      sessions.push_back({{"started_at", session.started_at},
                          {"ended_at", session.ended_at},
                          {"duration_seconds", session.duration_seconds},
                          {"exit_code", session.exit_code},
                          {"signal", session.signal},
                          {"incomplete", session.incomplete}});
    }
    SendJson(res, {{"sessions", sessions}});
  });

  http.Patch(R"(/v1/games/([^/]+))", [&s](const Request& req, Response& res) {
    const std::string id = req.matches[1];
    const auto body = BodyObject(req, res, "a JSON object");
    if (!body) return;
    if (const auto problem = library::GamePatchProblem(*body))
      return SendError(res, 400, "invalid_body", *problem);

    // A new install_path points the game at where its files were moved outside Mira; nothing moves.
    if (body->contains("install_path")) {
      const auto current = s.games.Find(id);
      if (!current) return SendError(res, 404, codes::kGameNotFound, "no such game");
      const std::filesystem::path wanted =
          paths::Expand((*body)["install_path"].get<std::string>());
      if (wanted.lexically_normal() !=
          std::filesystem::path(current->install_path).lexically_normal()) {
        const auto claim = s.Claim(id, "moved");  // not while it runs from the old folder
        if (!claim) return SendError(res, 409, claim.error());
        library::Scanner scanner(s.config, s.games, s.events);
        if (auto repointed = scanner.Repoint(id, wanted); !repointed)
          return SendError(res, 400, repointed.error());
      }
    }

    PatchGame(s, id, *body, res);
  });

  // Adds one launch option, so an add can't bring back one removed since the client last read.
  // An option for the same program and name is already there: left as it is.
  http.Post(R"(/v1/games/([^/]+)/launch/options)", [&s](const Request& req, Response& res) {
    const std::string id = req.matches[1];
    const auto body = BodyObject(req, res, R"({"name", "exe", "mode"?, "args"?, "native"?})");
    if (!body) return;
    json option = *body;
    option.erase("id");  // made from the name
    if (const auto problem = library::LaunchProblem({{"options", json::array({option})}}))
      return SendError(res, 400, "invalid_body", *problem);
    if (!s.games.Find(id)) return SendError(res, 404, codes::kGameNotFound, "no such game");
    PatchGame(s, id, json::object(), res, [&](model::Game& game) {
      json launch = game.launch.is_object() ? game.launch : json::object();
      if (!launch.contains("options") || !launch["options"].is_array())
        launch["options"] = json::array();
      const bool there = std::ranges::any_of(launch["options"], [&](const json& have) {
        return have.value("exe", std::string()) == option.value("exe", std::string()) &&
               have.value("name", std::string()) == option.value("name", std::string());
      });
      if (!there) launch["options"].push_back(option);
      game.launch = library::WithLaunchIds(std::move(launch));
    });
  });

  // Detects the game's program again from scratch: the old candidates are dropped and the program
  // stays when it's still found. A game no program was found for then waits to be confirmed.
  http.Post(R"(/v1/games/([^/]+)/detect)", [&s](const Request& req, Response& res) {
    const std::string id = req.matches[1];
    const auto before = s.games.Find(id);
    if (!before) return SendError(res, 404, codes::kGameNotFound, "no such game");
    std::error_code ec;
    if (before->install_path.empty() || !std::filesystem::is_directory(before->install_path, ec))
      return SendError(res, 409, "not_installed", "the game has no install folder to look in");
    const library::Detector::Result detected =
        library::Detector(library::SettingsFromConfig(s.config))
            .Detect(before->install_path, before->name);
    // A game nothing was found for before: it waits to be confirmed, with no prefix until then.
    const bool first_found = before->exe_path.empty() && !detected.candidates.empty() &&
                             model::WaitsFor(*before, model::SetupStep::Failed);
    // Another program goes through the patch, so a game turned Windows or native by it gets its
    // prefix and setup as one picked by hand would. The same one leaves the game's platform alone.
    json patch = json::object();
    // A program picked by hand stays while it's still on disk.
    const bool kept_pick =
        !before->exe_path.empty() &&
        std::filesystem::exists(before->install_path / std::filesystem::path(before->exe_path), ec);
    if (!first_found && !kept_pick && !detected.candidates.empty() &&
        !std::ranges::contains(detected.candidates, before->exe_path,
                               &model::Candidate::rel_path)) {
      const model::Candidate& picked = detected.candidates.front();
      patch["exe_path"] = picked.rel_path;
      if (picked.kind != model::Platform::Unknown) patch["platform"] = model::ToString(picked.kind);
    }
    PatchGame(s, id, patch, res, [&](model::Game& game) {
      // Checked again on the stored game: a program confirmed during the walk stays.
      const bool found_now =
          first_found && game.exe_path.empty() && model::WaitsFor(game, model::SetupStep::Failed);
      game.candidates = detected.candidates;
      if (found_now) game.exe_path = game.candidates.front().rel_path;
      for (model::Candidate& candidate : game.candidates)
        candidate.chosen = candidate.rel_path == game.exe_path;
      game.reviewed = false;
      if (found_now) {
        game.platform = game.candidates.front().kind;
        game.setup = game.candidates.front().is_installer ? model::SetupStep::Install
                                                          : model::SetupStep::Confirm;
        game.last_error.clear();
      }
    });
  });

  // One save, one menu sync and one event for any number of games, so a
  // multi-select doesn't cost a request (and a full rewrite) per game.
  http.Patch("/v1/games", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape =
        R"({"ids": [...], "add_tags"?: [...], "remove_tags"?: [...], "folder_tag"?: "...", "config"?: {...}})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const json& b = *body;
    const auto ids = StringList(b, "ids");
    const auto add_tags = StringList(b, "add_tags");
    const auto remove_tags = StringList(b, "remove_tags");
    const json config = b.value("config", json::object());
    const json folder_tag = b.value("folder_tag", json());
    if (!ids || !add_tags || !remove_tags || !config.is_object() ||
        !(folder_tag.is_null() || folder_tag.is_string())) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    if (auto problem = library::ValidateOverridesPatch(config))
      return SendError(res, 400, "invalid_setting", *problem);

    auto updated = s.games.UpdateMany(*ids, [&](model::Game& game) {
      const std::vector<std::string> old_tags = game.tags;
      const std::string old_pick = game.folder_tag;
      const json old_overrides = game.overrides;
      const auto has = [&](const std::string& tag) {
        return std::ranges::any_of(game.tags,
                                   [&](const std::string& t) { return library::SameTag(t, tag); });
      };
      std::erase_if(game.tags, [&](const std::string& tag) {
        return std::ranges::any_of(*remove_tags,
                                   [&](const std::string& r) { return library::SameTag(r, tag); });
      });
      for (const std::string& tag : *add_tags) {
        if (!has(tag)) game.tags.push_back(tag);
      }
      // The game's folder from now on, whatever tags.folders' order says; "" goes back to it.
      if (folder_tag.is_string()) {
        const std::string pick = folder_tag.get<std::string>();
        if (!pick.empty() && !has(pick)) game.tags.push_back(pick);
        game.folder_tag = pick;
      }
      library::DropStalePick(game);
      library::ApplyOverridesPatch(game, config);
      return game.tags != old_tags || game.folder_tag != old_pick ||
             game.overrides != old_overrides;
    });
    if (!updated) return SendStoreError(res, updated.error());

    json games = json::array();
    const Services::RecordSettings settings = s.CurrentRecordSettings();
    for (const model::Game& game : *updated) games.push_back(s.Record(game, &settings));
    if (!updated->empty()) {
      // Of the tags only hidden changes a menu entry, as an override can.
      const auto names_hidden = [](const std::vector<std::string>& tags) {
        return std::ranges::any_of(
            tags, [](const std::string& tag) { return library::SameTag(tag, "hidden"); });
      };
      if (!config.empty() || names_hidden(*add_tags) || names_hidden(*remove_tags)) {
        for (const model::Game& game : *updated) s.SyncDesktopEntry(game.id);
      }
      s.events.Publish("games.updated", {{"games", games}});
    }
    SendJson(res, {{"games", std::move(games)}});
    std::vector<std::string> changed;
    for (const model::Game& game : *updated) changed.push_back(game.id);
    s.SortByTags(std::move(changed));
  });

  http.Get(R"(/v1/games/([^/]+)/config)", [&s](const Request& req, Response& res) {
    auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");
    config::Resolver resolver(s.config, game->overrides);
    json body = resolver.EffectiveDocument();
    const std::string_view platform = model::ToString(game->platform);
    // Secrets read as "" here as in GET /v1/config; "set" says whether one is.
    for (const config::Entry& entry : config::Schema::Instance().Entries()) {
      if (entry.scope != config::Scope::Global && body.contains(entry.key)) {
        body[entry.key]["applies"] =
            entry.applies.Matches(game->source, platform, game->runner_ref) &&
            // Nothing to match it to without a computer to stream from.
            (entry.key != "stream.app" || !s.config.GetString("stream.server").empty());
      }
      if (!entry.is_secret || !body.contains(entry.key)) continue;
      json& setting = body[entry.key];
      setting["set"] = setting["value"].is_string() && !setting["value"].get<std::string>().empty();
      setting["value"] = "";
    }
    SendJson(res, std::move(body));
  });

  http.Patch(R"(/v1/games/([^/]+)/config)", [&s](const Request& req, Response& res) {
    const std::string id = req.matches[1];
    const auto body = BodyObject(req, res, "a flat {\"dotted.key\": value} object");
    if (!body) return;
    if (auto problem = library::ValidateOverridesPatch(*body)) {
      return SendError(res, 400, "invalid_setting", *problem);
    }
    const auto before = s.games.Find(id);
    auto result = s.games.Update(id, [&](model::Game& game) {
      library::ApplyOverridesPatch(game, *body);
      // Written against the game's folders, so they follow it when it or its prefix moves.
      const auto extra = game.overrides.find("saves.extra_paths");
      if (body->contains("saves.extra_paths") && extra != game.overrides.end() &&
          extra->is_array()) {
        const saves::Roots roots = saves::RootsFor(s.config, game);
        for (json& path : *extra)
          if (path.is_string()) path = saves::Shorten(path.get<std::string>(), roots);
      }
    });
    if (!result) return SendStoreError(res, result.error());
    // An override can turn desktop_entries.enabled off for this game.
    s.SyncDesktopEntry(id);
    SendJson(res, s.events.Publish("game.updated", s.Record(*result)).payload);
    if (before) s.RefetchIfIdentityChanged(*before, *result);
    if (body->contains("stream.app")) s.MatchServerGames();
  });

  http.Delete(R"(/v1/games/([^/]+))", [&s](const Request& req, Response& res) {
    auto game = s.games.Find(req.matches[1]);
    if (!game) return SendError(res, 404, codes::kGameNotFound, "no such game");

    const bool purge = BoolParam(req, "purge");
    const auto flag = [&](const char* name) { return purge || BoolParam(req, name); };
    // Save backups are the user's own: never implied by purge.
    const bool backups = BoolParam(req, "delete_saves");
    if (flag("delete_files") && game->source == "steam") {
      return s.StartJob(
          req, res, "delete", game->id, "Uninstalling " + game->name,
          [&s, game = *game, backups,
           metadata = flag("delete_metadata")](JobRegistry::Progress& progress) -> Result<json> {
            progress.Uncancellable();
            if (auto handed = s.UninstallThroughSteam({&game, 1}, backups, metadata); !handed)
              return std::unexpected(handed.error());
            return json{{"handed_to", "steam"}};
          });
    }
    // Deleting files or a prefix can take minutes (a store's uninstaller, a big folder), so it's
    // a job rather than a request holding one of the server's threads.
    if (flag("delete_files") || flag("delete_prefix")) {
      const std::string id = game->id;
      const bool metadata = flag("delete_metadata");
      return s.StartJob(req, res, "delete", id, "Removing " + game->name,
                        [&s, id, files = flag("delete_files"), prefix = flag("delete_prefix"),
                         metadata, backups](JobRegistry::Progress& progress) -> Result<json> {
                          progress.Uncancellable();
                          auto folders_lock = s.games.LockFolders();
                          const auto current = s.games.Find(id);
                          if (!current) return Err(codes::kGameNotFound, "the game was removed");
                          const auto claim =
                              s.Claim(id, "deleted");  // no launch from files being deleted
                          if (!claim) return std::unexpected(claim.error());
                          if (auto deleted = s.DeleteGameData(*current, s.games.All(), files,
                                                              prefix, metadata, backups);
                              !deleted) {
                            return std::unexpected(deleted.error());
                          }
                          if (auto removed = s.games.Remove(id, metadata); !removed)
                            return std::unexpected(removed.error());
                          folders_lock.unlock();
                          s.SyncDesktopEntry(id);
                          s.downloads.CancelForGame(id);
                          s.events.Publish("game.removed", {{"id", id}});
                          s.MatchServerGames();
                          return json::object();
                        });
    }
    const auto folders_lock = s.games.LockFolders();
    const auto claim = s.Claim(game->id, "deleted");
    if (!claim) return SendError(res, 409, claim.error());
    if (auto deleted = s.DeleteGameData(*game, s.games.All(), flag("delete_files"),
                                        flag("delete_prefix"), flag("delete_metadata"), backups);
        !deleted) {
      const std::string& code = deleted.error().code;
      const bool refused = code == codes::kSharedPrefix || code == codes::kSharedFolder ||
                           code == codes::kPathOutsideRoot;
      return SendError(res, refused ? 409 : 500, deleted.error());
    }

    auto result = s.games.Remove(req.matches[1], flag("delete_metadata"));
    if (!result) return SendStoreError(res, result.error());
    s.SyncDesktopEntry(req.matches[1]);
    s.downloads.CancelForGame(req.matches[1]);
    s.events.Publish("game.removed", {{"id", req.matches[1].str()}});
    s.MatchServerGames();
    SendJson(res, json::object());
  });

  // DELETE /v1/games/{id} for many games, with one save, menu sync and event.
  // A game whose files can't be deleted stays in the library.
  // What removing each game can delete, for a client to show before asking.
  // Removed games that left something on disk (a prefix, save backups, or files to add back), or
  // every one with all=true. Hidden ones stay out while hidden games are locked.
  http.Get("/v1/removed-games", [&s](const Request& req, Response& res) {
    const bool all = BoolParam(req, "all");
    json list = json::array();
    for (const store::RemovedGame& game : s.games.Removed()) {
      if (s.Conceals(game)) continue;
      const std::string prefix = s.games.KeptDataDir(game.id);
      const std::uintmax_t backup_bytes = saves::GameBackupBytes(s.config, game.id);
      std::error_code ec;
      const bool files =
          !game.install_path.empty() &&
          std::filesystem::exists(std::filesystem::path(game.install_path) / game.exe_path, ec);
      if (!all && prefix.empty() && backup_bytes == 0 && !files && game.download_links.empty())
        continue;
      list.push_back({{"id", game.id},
                      {"name", game.name},
                      {"source", game.source},
                      {"tags", game.tags},
                      {"removed_at", game.removed_at},
                      {"play_seconds", game.play_seconds},
                      {"last_played_at", game.last_played_at},
                      {"art", s.games.Metadata().ArtVersions(game.id)},
                      {"install_path", files ? game.install_path : std::string()},
                      {"exe_path", files ? game.exe_path : std::string()},
                      {"prefix", prefix},
                      {"prefix_bytes", prefix.empty() ? 0 : paths::TreeBytes(prefix)},
                      {"saves_bytes", backup_bytes},
                      {"download_links", game.download_links}});
    }
    SendJson(res, list);
  });

  // Downloads a removed game again from the links it was downloaded from, into the Mira folder it
  // was in; the game found in the download comes back with what it kept.
  http.Post(R"(/v1/removed-games/([^/]+)/download)", [&s](const Request& req, Response& res) {
    const std::string id = req.matches[1].str();
    if (s.games.Contains(id)) return SendError(res, 409, "game_in_library", "the game is back");
    const std::optional<store::RemovedGame> game = FindRemoved(s, id);
    if (!game) return SendError(res, 404, "not_removed", "no removed game with that id");
    if (game->download_links.empty())
      return SendError(res, 409, "no_download_links", "it wasn't downloaded from links");
    // Asked again (a second click): the download already under way.
    if (auto queued = s.downloads.ForGame(id)) return SendJson(res, *queued);
    std::filesystem::path folder;
    for (std::filesystem::path dir = game->install_path; folder.empty() && dir.has_relative_path();
         dir = dir.parent_path()) {
      if (config::IsMiraFolder(s.config, dir)) folder = dir;
    }
    const auto added = s.downloads.Add(game->name, game->download_links, "", folder.string(), id);
    if (!added) return SendError(res, 400, added.error());
    SendJson(res, *added, 201);
  });

  // Forgets removed games: deletes what each kept (its prefix and save backups), its fetched info
  // and record, and with history its play history.
  http.Post("/v1/removed-games/forget", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape = R"({"ids": [...], "history"?: bool})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const auto ids = StringList(*body, "ids");
    if (!ids) return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    const bool history = body->value("history", false);
    s.StartJob(req, res, "delete", "", "Forgetting removed games",
               [&s, ids = *ids, history](JobRegistry::Progress& progress) -> Result<json> {
                 progress.Uncancellable();
                 json forgotten = json::array();
                 json failed = json::array();
                 // In a prefixes folder, or kept in the game's own folder on a library disk.
                 std::vector<std::filesystem::path> roots = library::PrefixRoots(s.config);
                 std::ranges::move(config::LibraryRoots(s.config), std::back_inserter(roots));
                 int done = 0;
                 for (const std::string& id : ids) {
                   progress.Report(done++, static_cast<int>(ids.size()));
                   // A scan can't bring the game back while its kept prefix is deleted.
                   const auto folders_lock = s.games.LockFolders();
                   if (s.games.Contains(id)) {
                     failed.push_back(
                         BatchFailure(id, Error{"game_in_library", "the game is back", {}, {}}));
                     continue;
                   }
                   if (!FindRemoved(s, id)) {
                     failed.push_back(BatchFailure(
                         id, Error{"not_removed", "no removed game with that id", {}, {}}));
                     continue;
                   }
                   if (const std::string prefix = s.games.KeptDataDir(id); !prefix.empty()) {
                     if (auto deleted = library::safefs::Delete(prefix, roots); !deleted) {
                       failed.push_back(BatchFailure(id, deleted.error()));
                       continue;
                     }
                   }
                   if (auto deleted = saves::DeleteBackups(s.config, id); !deleted) {
                     failed.push_back(BatchFailure(id, deleted.error()));
                     continue;
                   }
                   s.games.Metadata().Remove(id);
                   if (auto forgot = s.games.ForgetRemoved(id, history); !forgot) {
                     failed.push_back(BatchFailure(id, forgot.error()));
                     continue;
                   }
                   forgotten.push_back(id);
                 }
                 if (!forgotten.empty())
                   s.events.Publish("removed_games.forgotten", {{"ids", forgotten}});
                 return json{{"forgotten", forgotten}, {"failed", failed}};
               });
  });

  http.Post("/v1/games/removal", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape = R"({"ids": [...]})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const auto ids = StringList(*body, "ids");
    if (!ids) return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    const std::vector<model::Game> library = s.games.All();
    // A prefix is shared only with games that stay, not with ones removed in the same batch.
    std::vector<model::Game> staying = library;
    std::erase_if(staying,
                  [&](const model::Game& game) { return std::ranges::contains(*ids, game.id); });
    json plans = json::array();
    for (const std::string& id : *ids) {
      const auto game = std::ranges::find(library, id, &model::Game::id);
      if (game == library.end()) {
        plans.push_back(UnknownGame(id));
        continue;
      }
      const library::GameRemoval plan = library::PlanGameRemoval(s.config, *game, staying);
      plans.push_back({{"id", plan.id},
                       {"name", plan.name},
                       {"kind", plan.kind},
                       {"tool", plan.tool},
                       {"files", plan.files},
                       {"files_in_prefix", plan.files_in_prefix},
                       {"folder_is_prefix", plan.folder_is_prefix},
                       {"prefix", plan.prefix},
                       {"prefix_shared_with", plan.prefix_shared_with},
                       {"saves", SavesFolder(s.config, plan.id)}});
    }
    SendJson(res, plans);
  });

  // What moving each game into Mira's folders does, for a client to show before asking.
  http.Post("/v1/games/relocation", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape = R"({"ids": [...]})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const auto ids = StringList(*body, "ids");
    if (!ids) return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    const std::vector<model::Game> library = s.games.All();
    const auto part = [](const library::RelocatePart& p) {
      return json{{"action", p.action},
                  {"from", p.from},
                  {"to", p.to},
                  {"reason", p.reason},
                  {"copies", p.copies}};
    };
    json plans = json::array();
    for (const std::string& id : *ids) {
      const auto game = std::ranges::find(library, id, &model::Game::id);
      if (game == library.end()) {
        plans.push_back(UnknownGame(id));
        continue;
      }
      json entry = {{"id", game->id}, {"name", game->name}};
      if (const auto plan = library::PlanRelocate(s.config, *game, {}, library)) {
        entry["files"] = part(plan->files);
        entry["prefix"] = part(plan->prefix);
      } else {
        entry["error"] = ErrorJson(plan.error());
      }
      plans.push_back(std::move(entry));
    }
    SendJson(res, plans);
  });

  // The sizes behind POST /v1/games/removal's plans, as a job, since big folders take a while.
  http.Post("/v1/games/removal/sizes", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape = R"({"ids": [...]})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const auto ids = StringList(*body, "ids");
    if (!ids) return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    s.StartJob(
        req, res, "removal-sizes", "", "Measuring games",
        [&s, ids = *ids](JobRegistry::Progress& progress) -> Result<json> {
          progress.Uncancellable();
          const std::vector<model::Game> library = s.games.All();
          json sizes = json::object();
          for (const std::string& id : ids) {
            const auto game = std::ranges::find(library, id, &model::Game::id);
            if (game == library.end()) continue;
            const library::GameRemoval plan = library::PlanGameRemoval(s.config, *game, library);
            const std::uintmax_t files = paths::TreeBytes(plan.files);
            std::uintmax_t prefix =
                plan.prefix.empty() || plan.folder_is_prefix ? 0 : paths::TreeBytes(plan.prefix);
            // A game installed inside its prefix: the rest of the prefix.
            if (!plan.files_in_prefix.empty()) prefix -= std::min(prefix, files);
            sizes[id] = {{"files", files},
                         {"prefix", prefix},
                         {"saves", saves::GameBackupBytes(s.config, id)}};
          }
          return sizes;
        });
  });

  http.Post("/v1/games/delete", [&s](const Request& req, Response& res) {
    constexpr std::string_view kShape =
        R"({"ids": [...], "delete_files"?, "delete_prefix"?, "delete_metadata"?})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const auto ids = StringList(*body, "ids");
    if (!ids) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    const bool purge = body->value("purge", false);
    const bool files = purge || body->value("delete_files", false);
    const bool prefix = purge || body->value("delete_prefix", false);
    const bool metadata = purge || body->value("delete_metadata", false);
    const bool backups = body->value("delete_saves", false);

    s.StartJob(
        req, res, "delete", "", "Removing games",
        [&s, ids = *ids, files, prefix, metadata,
         backups](JobRegistry::Progress& progress) -> Result<json> {
          progress.Uncancellable();
          std::vector<std::string> deletable;
          json failed = json::array();
          json handed_to_steam = json::array();
          auto folders_lock = s.games.LockFolders();
          // Every game claimed first, so none can launch mid-delete. Games that share a folder and
          // are removed together don't keep it from each other; one that couldn't be claimed
          // (running, being moved) stays, and keeps its folder.
          std::map<std::string, proc::ProcessSupervisor::Reservation> claims;
          for (const std::string& id : ids) {
            if (claims.contains(id)) continue;
            if (!s.games.Contains(id)) {
              failed.push_back(UnknownGame(id));
              continue;
            }
            if (auto claim = s.Claim(id, "deleted")) {
              claims.emplace(id, std::move(*claim));
            } else {
              failed.push_back(BatchFailure(id, claim.error()));
            }
          }
          std::vector<model::Game> staying = s.games.All();
          std::erase_if(staying, [&](const model::Game& game) { return claims.contains(game.id); });
          int done = 0;
          std::vector<model::Game> steam_games;  // uninstalled together, in one Steam restart
          for (const std::string& id : ids) {
            progress.Report(done++, static_cast<int>(ids.size()));
            if (!claims.contains(id)) continue;
            const auto game = s.games.Find(id);
            if (!game) continue;
            if (files && game->source == "steam") {
              steam_games.push_back(*game);
              continue;
            }
            if (auto deleted = s.DeleteGameData(*game, staying, files, prefix, metadata, backups);
                !deleted) {
              failed.push_back(BatchFailure(id, deleted.error()));
              staying.push_back(*game);  // it stays, so a folder it shares stays too
              continue;
            }
            deletable.push_back(id);
          }
          auto removed = s.games.RemoveMany(deletable, metadata);
          folders_lock.unlock();
          if (!steam_games.empty()) {
            if (auto handed = s.UninstallThroughSteam(steam_games, backups, metadata); !handed) {
              for (const model::Game& game : steam_games)
                failed.push_back(BatchFailure(game.id, handed.error()));
            } else {
              for (const model::Game& game : steam_games) handed_to_steam.push_back(game.id);
            }
          }
          if (!removed) return std::unexpected(removed.error());
          if (!removed->empty()) {
            for (const std::string& removed_id : *removed) {
              s.SyncDesktopEntry(removed_id);
              s.downloads.CancelForGame(removed_id);
            }
            s.events.Publish("games.removed", {{"ids", *removed}});
            s.MatchServerGames();  // a copy on the server is a game of its own now
          }
          return json{{"removed", *removed},
                      {"handed_to_steam", std::move(handed_to_steam)},
                      {"failed", std::move(failed)}};
        });
  });

  // --- manual add -----------------------------------------------------------

  http.Post("/v1/games/manual", [&s](const Request& req, Response& res) {
    // One at a time: two programs whose names slug alike would get the same new id.
    static std::mutex adding;
    const std::lock_guard lock(adding);
    constexpr std::string_view kShape =
        R"({"install_path": "...", "exe_path": "...", "name"?, "platform"?, "is_installer"?, "app"?})";
    const auto body = BodyObject(req, res, kShape);
    if (!body) return;
    const json& b = *body;
    if (!b.contains("install_path") || !b["install_path"].is_string() || !b.contains("exe_path") ||
        !b["exe_path"].is_string() || b["install_path"].get<std::string>().empty() ||
        b["exe_path"].get<std::string>().empty()) {
      return SendError(res, 400, "invalid_body", std::format("expected {}", kShape));
    }
    std::filesystem::path install_path =
        std::filesystem::path(b["install_path"].get<std::string>()).lexically_normal();
    if (!install_path.has_filename()) install_path = install_path.parent_path();  // "dir/"
    const std::string exe_path = library::StoredExePath(install_path.string(), b["exe_path"]);
    const bool is_installer = b.value("is_installer", false);

    model::Platform platform;
    if (b.contains("platform") && !library::IsSettablePlatform(b["platform"])) {
      return SendError(res, 400, "invalid_body",
                       R"("platform" must be "windows", "native" or "web")");
    }
    if (b.contains("platform")) {
      platform = model::PlatformFromString(b["platform"].get<std::string>());
    } else {
      platform = library::PlatformOfFile(exe_path);
    }

    const auto is_appimage = [](const std::string& exe) {
      return strings::ToLower(std::filesystem::path(exe).extension().string()) == ".appimage";
    };
    const bool appimage = is_appimage(exe_path);
    // The same program again updates its game, and so does another program in a folder that is
    // one game's. An AppImage is a game of its own (two in ~/Applications are two games).
    std::optional<model::Game> existing;
    std::optional<model::Game> folder_game;
    for (const model::Game& known : s.games.All()) {
      if (known.install_path != install_path.string()) continue;
      if (known.exe_path == exe_path) {
        existing = known;
        break;
      }
      // A loose installer's folder (Downloads) is nobody's game folder.
      const bool loose_installer =
          is_installer || model::WaitsFor(known, model::SetupStep::Install);
      if (!appimage && !is_appimage(known.exe_path) && !folder_game && !loose_installer)
        folder_game = known;
    }
    if (!existing) existing = folder_game;
    model::Game game;
    if (existing) game = *existing;
    // An AppImage is the program itself, so it names the game rather than the folder it sits in.
    const std::string default_name = appimage ? std::filesystem::path(exe_path).stem().string()
                                              : install_path.filename().string();
    // Adding a known game again keeps its name and args unless the body sets them.
    game.name = b.value("name", std::string());
    if (game.name.empty())
      game.name = existing ? existing->name : strings::CleanGameName(default_name);
    game.id = existing ? game.id : s.games.NextId(game.name, install_path.string(), exe_path);
    game.source = "manual";
    game.install_path = install_path.string();
    game.exe_path = exe_path;
    game.args = b.value("args", game.args);
    game.platform = platform;
    if (b.value("app", false) && !std::ranges::contains(game.tags, std::string("app")))
      game.tags.push_back("app");
    game.updated_at = model::NowSeconds();
    if (!existing) game.created_at = game.updated_at;
    if (is_installer) {
      // An installer isn't the game, so it isn't provisioned or launchable yet.
      game.status = model::GameStatus::NotSetUp;
      game.setup = model::SetupStep::Install;
      game.last_error.clear();
    } else {
      // A Windows game's prefix (a web game's browser) is set up in the background; it's
      // setting_up until then.
      game.status = model::NeedsRunnerSetup(platform) ? model::GameStatus::SettingUp
                                                      : model::GameStatus::Ready;
      game.setup = model::SetupStep::None;  // its program, picked by hand: no installer to wait on
      game.last_error.clear();
    }
    // An installer needs the prefix too: it installs the game into it. A web game keeps its browser
    // profile there.
    // A native game keeps its prefix link, so switching back to Windows reuses it.
    if (model::NeedsRunnerSetup(platform) && game.data_dir.empty()) {
      game.data_dir = library::PrefixDir(s.config, s.games, game).string();
    }

    auto result = s.games.Upsert(game);
    if (!result) return SendError(res, 500, result.error());

    s.SyncDesktopEntry(game.id);
    if (!existing) s.fetches.EnqueueNew(s.config, s.events, game);
    SendJson(res,
             s.events.Publish(existing ? "game.updated" : "game.added", s.Record(game)).payload);
    if (game.status == model::GameStatus::SettingUp) s.ProvisionLater(game);
  });
}

}  // namespace mira::api
