#include "Library.h"

#include <cctype>
#include <chrono>
#include <json.hpp>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "../Async.h"
#include "../Jobs.h"
#include "../JsonMapping.h"
#include "../Transport.h"
#include "Request.h"

namespace mira_gui::api {
namespace {

using nlohmann::json;

GamesResult GetGamesSync(const std::string& status_filter, const std::string& tag_filter,
                         bool include_hidden) {
  std::string path = "/v1/games";
  std::string separator = "?";
  if (!status_filter.empty()) {
    path += separator + "status=" + status_filter;
    separator = "&";
  }
  if (!tag_filter.empty()) {
    path += separator + "tag=" + tag_filter;
    separator = "&";
  }
  if (include_hidden) path += separator + "include_hidden=true";
  return ReadReply<GamesResult>(transport::Get(path), "GET /v1/games", Shape::Array,
                                [](GamesResult& result, const json& body) {
                                  for (const json& entry : body) {
                                    result.games.push_back(mapping::ToGameSummary(entry));
                                  }
                                });
}

void FillScan(ScanResult& result, const json& body) {
  result.added = body.value("added", 0);
  result.missing = body.value("missing", 0);
  result.restored = body.value("restored", 0);
}

void FillLutrisImport(LutrisImportResult& result, const json& body) {
  result.added = body.value("added", 0);
  result.updated = body.value("updated", 0);
  result.other_runner = body.value("other_runner", 0);
  result.incomplete = body.value("incomplete", 0);
}

DesktopEntryCandidatesResult GetDesktopEntryCandidatesSync() {
  return ReadReply<DesktopEntryCandidatesResult>(
      transport::Get("/v1/desktop-entries/candidates"), "GET /v1/desktop-entries/candidates",
      Shape::Array, [](DesktopEntryCandidatesResult& result, const json& body) {
        for (const json& entry : body) {
          DesktopEntryCandidate c;
          c.id = entry.value("id", std::string());
          c.name = entry.value("name", std::string());
          c.icon = entry.value("icon", std::string());
          c.command = entry.value("command", std::string());
          c.flatpak = entry.value("flatpak", false);
          c.app = entry.value("app", false);
          result.candidates.push_back(std::move(c));
        }
      });
}

DesktopEntryImportResult ImportDesktopEntriesSync(const std::vector<std::string>& ids,
                                                  const std::vector<std::string>& apps) {
  return ReadReply<DesktopEntryImportResult>(
      transport::PostJson("/v1/desktop-entries/import", json{{"ids", ids}, {"apps", apps}}),
      "POST /v1/desktop-entries/import", Shape::Object, FillAddedUpdated<DesktopEntryImportResult>);
}

DesktopEntrySyncResult SyncDesktopEntriesSync() {
  const transport::Reply reply = transport::Post("/v1/desktop-entries/sync");
  return {reply.ok, reply.error};
}

void FillRelocate(RelocateLibraryResult& result, const json& body) {
  result.moved = body.value("moved", 0);
  result.failed = body.value("failed", 0);
  result.skipped = body.value("skipped", 0);
  result.errors = mapping::ToGameFailures(body, "errors");
}

// No `ids` relocates every game.
void RelocateLibraryJob(QObject* context, std::optional<std::vector<std::string>> ids,
                        std::function<void(RelocateLibraryResult)> callback) {
  RunJob<RelocateLibraryResult>(
      context, "relocate",
      [ids](const std::string& query) {
        return ids ? transport::PostJson("/v1/library/relocate" + query, {{"ids", *ids}})
                   : transport::Post("/v1/library/relocate" + query);
      },
      FillRelocate, std::move(callback));
}

void FillImportPath(ImportPathResult& result, const json& body) {
  result.path = body.value("path", std::string());
}

}  // namespace

void ListAllGamesAsync(QObject* context, std::function<void(GamesResult)> callback) {
  async::Run(
      context, [] { return GetGamesSync(std::string(), std::string(), true); },
      std::move(callback));
}

void ScanLibraryAsync(QObject* context, std::function<void(ScanResult)> callback) {
  RunJob<ScanResult>(
      context, "scan",
      [](const std::string& query) { return transport::Post("/v1/library/scan" + query); },
      FillScan, std::move(callback));
}

void ScanSteamAsync(QObject* context, std::function<void(SteamScanResult)> callback) {
  RunJob<SteamScanResult>(
      context, "scan",
      [](const std::string& query) { return transport::Post("/v1/steam/scan" + query); },
      FillAddedUpdated<SteamScanResult>, std::move(callback));
}

void SetSteamStatusAsync(QObject* context, const std::string& status,
                         std::function<void(StoreActionResult)> callback) {
  async::Run(
      context,
      [status] {
        const transport::Reply reply =
            transport::PostJson("/v1/steam/status", json{{"status", status}});
        return StoreActionResult{reply.ok, reply.error};
      },
      std::move(callback));
}

void UpdateSteamShortcutAsync(QObject* context, const std::string& exe,
                              const std::string& launch_options) {
  async::Run(
      context,
      [exe, launch_options] {
        return transport::PostJson("/v1/steam/shortcut",
                                   json{{"exe", exe}, {"launch_options", launch_options}})
            .ok;
      },
      std::function<void(bool)>([](bool) {}));
}

void OpenSteamAsync(QObject* context, std::function<void(StoreActionResult)> callback) {
  async::Run(
      context,
      [] {
        const transport::Reply reply = transport::PostJson("/v1/steam/open", json::object());
        return StoreActionResult{reply.ok, reply.error};
      },
      std::move(callback));
}

void OpenSteamBigPictureAsync(QObject* context, std::function<void(StoreActionResult)> callback) {
  async::Run(
      context,
      [] {
        const transport::Reply reply = transport::PostJson("/v1/steam/bigpicture", json::object());
        return StoreActionResult{reply.ok, reply.error};
      },
      std::move(callback));
}

void GetUpdatesAsync(QObject* context, bool refresh, std::function<void(UpdatesResult)> callback) {
  async::Run(
      context,
      [refresh] {
        return ReadReply<UpdatesResult>(
            transport::Get(refresh ? "/v1/updates?refresh=1" : "/v1/updates",
                           {.read_timeout = std::chrono::seconds(60)}),
            "GET /v1/updates", Shape::Array, [](UpdatesResult& result, const nlohmann::json& body) {
              for (const nlohmann::json& entry : body) {
                result.updates.push_back(
                    {entry.value("kind", std::string()), entry.value("id", std::string()),
                     entry.value("name", std::string()), entry.value("installed", std::string()),
                     entry.value("latest", std::string()), entry.value("url", std::string()),
                     entry.value("install", std::string()), entry.value("release", std::string()),
                     entry.value("error", std::string()), entry.value("newest", std::string())});
              }
            });
      },
      std::move(callback), async::Lane::Slow);
}

void UpdateMiraAsync(QObject* context, std::function<void(MiraUpdateResult)> callback) {
  RunJob<MiraUpdateResult>(
      context, "mira_update",
      [](const std::string& query) { return transport::Post("/v1/updates/mira" + query); },
      [](MiraUpdateResult& result, const nlohmann::json& body) {
        result.install = body.value("install", std::vector<std::string>());
      },
      std::move(callback));
}

void ShutdownDaemonAsync(QObject* context, std::function<void()> done) {
  async::Run(
      context,
      [] {
        transport::Post("/v1/shutdown");
        return true;
      },
      std::function<void(bool)>([done = std::move(done)](bool) { done(); }));
}

void GetImporterAsync(QObject* context, const std::string& importer,
                      std::function<void(ImporterStatusResult)> callback) {
  async::Run(
      context,
      [importer] {
        const std::string path = "/v1/" + importer;
        return ReadReply<ImporterStatusResult>(
            transport::Get(path), "GET " + path, Shape::Object,
            [](ImporterStatusResult& result, const nlohmann::json& body) {
              result.found = body.value("found", false);
            });
      },
      std::move(callback));
}

void ImportLutrisAsync(QObject* context, std::function<void(LutrisImportResult)> callback) {
  RunJob<LutrisImportResult>(
      context, "import",
      [](const std::string& query) { return transport::Post("/v1/lutris/import" + query); },
      FillLutrisImport, std::move(callback));
}

void ImportHeroicAsync(QObject* context, std::function<void(HeroicImportResult)> callback) {
  RunJob<HeroicImportResult>(
      context, "import",
      [](const std::string& query) { return transport::Post("/v1/heroic/import" + query); },
      [](HeroicImportResult& result, const json& body) {
        result.added = body.value("added", 0);
        result.updated = body.value("updated", 0);
        result.unsupported = body.value("unsupported", 0);
        result.incomplete = body.value("incomplete", 0);
      },
      std::move(callback));
}

void GetDesktopEntryCandidatesAsync(QObject* context,
                                    std::function<void(DesktopEntryCandidatesResult)> callback) {
  async::Run(context, [] { return GetDesktopEntryCandidatesSync(); }, std::move(callback));
}

void ImportDesktopEntriesAsync(QObject* context, const std::vector<std::string>& ids,
                               const std::vector<std::string>& apps,
                               std::function<void(DesktopEntryImportResult)> callback) {
  async::Run(
      context, [ids, apps] { return ImportDesktopEntriesSync(ids, apps); }, std::move(callback));
}

void SyncDesktopEntriesAsync(QObject* context,
                             std::function<void(DesktopEntrySyncResult)> callback) {
  async::Run(context, [] { return SyncDesktopEntriesSync(); }, std::move(callback));
}

void RelocateLibraryAsync(QObject* context, std::function<void(RelocateLibraryResult)> callback) {
  RelocateLibraryJob(context, std::nullopt, std::move(callback));
}

void RelocateGamesAsync(QObject* context, const std::vector<std::string>& ids,
                        std::function<void(RelocateLibraryResult)> callback) {
  RelocateLibraryJob(context, ids, std::move(callback));
}

void ListUnclearMovesAsync(QObject* context, std::function<void(UnclearMovesResult)> callback) {
  async::Run(
      context,
      [] {
        return ReadReply<UnclearMovesResult>(
            transport::Get("/v1/library/unclear"), "GET /v1/library/unclear", Shape::Object,
            [](UnclearMovesResult& result, const json& reply) {
              for (const json& entry : reply.value("moves", json::array())) {
                result.moves.push_back(mapping::ToUnclearMove(entry));
              }
            });
      },
      std::move(callback));
}

void SettleUnclearMoveAsync(QObject* context, const std::string& folder, const std::string& id,
                            std::function<void(SettleMoveResult)> callback) {
  async::Run(
      context,
      [folder, id] {
        json body = {{"folder", folder}};
        if (!id.empty()) body["id"] = id;
        return ReadReply<SettleMoveResult>(transport::PostJson("/v1/library/unclear", body),
                                           "POST /v1/library/unclear", Shape::Object,
                                           [](SettleMoveResult& result, const json& reply) {
                                             result.game = mapping::ToGameSummary(reply);
                                           });
      },
      std::move(callback));
}

void ListUnclearDropsAsync(QObject* context, std::function<void(UnclearDropsResult)> callback) {
  async::Run(
      context,
      [] {
        return ReadReply<UnclearDropsResult>(
            transport::Get("/v1/library/drops"), "GET /v1/library/drops", Shape::Object,
            [](UnclearDropsResult& result, const json& reply) {
              for (const json& entry : reply.value("drops", json::array())) {
                result.drops.push_back(mapping::ToUnclearDrop(entry));
              }
            });
      },
      std::move(callback));
}

void SortDropAsync(QObject* context, const std::string& path, const std::string& choice,
                   std::function<void(ImportPathResult)> callback) {
  RunJob<ImportPathResult>(
      context, "sort_drop",
      [path, choice](const std::string& query) {
        return transport::PostJson("/v1/library/drops" + query,
                                   json{{"path", path}, {"choice", choice}});
      },
      FillImportPath, std::move(callback));
}

void ListArchivesAsync(QObject* context, std::function<void(FoundArchivesResult)> callback) {
  async::Run(
      context,
      [] {
        return ReadReply<FoundArchivesResult>(
            transport::Get("/v1/library/archives"), "GET /v1/library/archives", Shape::Object,
            [](FoundArchivesResult& result, const json& reply) {
              for (const json& entry : reply.value("archives", json::array()))
                result.archives.push_back(mapping::ToFoundArchive(entry));
            });
      },
      std::move(callback));
}

void InspectArchiveAsync(QObject* context, const std::string& path, const std::string& password,
                         std::function<void(ArchiveContentsResult)> callback) {
  async::Run(
      context,
      [path, password] {
        return ReadReply<ArchiveContentsResult>(
            transport::PostJson("/v1/library/archives/inspect",
                                json{{"path", path}, {"password", password}},
                                {.read_timeout = std::chrono::seconds(180)}),
            "POST /v1/library/archives/inspect", Shape::Object,
            [](ArchiveContentsResult& result, const json& reply) {
              result.archive = mapping::ToFoundArchive(reply);
              result.password_needed = reply.value("password_needed", false);
              result.suggested_name = mapping::Str(reply, "suggested_name");
              for (const json& program : reply.value("programs", json::array()))
                result.programs.push_back({.path = mapping::Str(program, "path"),
                                           .bytes = program.value("bytes", std::int64_t{0}),
                                           .installer = program.value("installer", false)});
              result.unpacked_bytes = reply.value("unpacked_bytes", std::int64_t{0});
              if (reply.contains("free_bytes") && reply["free_bytes"].is_number())
                result.free_bytes = reply["free_bytes"].get<std::int64_t>();
            });
      },
      std::move(callback), async::Lane::Slow);
}

void ExtractArchiveAsync(QObject* context, const std::string& path, const std::string& password,
                         bool delete_archive, const SetupChoices& choices,
                         std::function<void(GameActionResult)> callback) {
  async::Run(
      context,
      [=] {
        json body = mapping::FromSetupChoices(choices);
        body["path"] = path;
        body["password"] = password;
        body["delete_archive"] = delete_archive;
        const transport::Reply reply = transport::PostJson("/v1/library/archives/extract", body);
        return GameActionResult{reply.ok, reply.error};
      },
      std::move(callback));
}

void LeaveArchiveAsync(QObject* context, const std::string& path,
                       std::function<void(GameActionResult)> callback) {
  async::Run(
      context,
      [path] {
        const transport::Reply reply =
            transport::PostJson("/v1/library/archives/leave", json{{"path", path}});
        return GameActionResult{reply.ok, reply.error};
      },
      std::move(callback));
}

void SearchTitlesAsync(QObject* context, const std::string& query,
                       std::function<void(TitleMatchesResult)> callback) {
  async::Run(
      context,
      [query] {
        return ReadReply<TitleMatchesResult>(
            transport::Get("/v1/metadata/search?q=" + PercentEncode(query)),
            "GET /v1/metadata/search", Shape::Object,
            [](TitleMatchesResult& result, const json& reply) {
              for (const json& match : reply.value("matches", json::array()))
                result.matches.push_back({.appid = match.value("appid", std::int64_t{0}),
                                          .name = mapping::Str(match, "name")});
            });
      },
      std::move(callback), async::Lane::Slow);
}

void ClassifyImportAsync(QObject* context, const std::string& path,
                         std::function<void(ImportGuessResult)> callback) {
  async::Run(
      context,
      [path] {
        return ReadReply<ImportGuessResult>(
            transport::PostJson("/v1/library/import/classify", json{{"path", path}}),
            "POST /v1/library/import/classify", Shape::Object,
            [](ImportGuessResult& result, const json& reply) {
              result.kind = reply.value("kind", std::string());
              result.name = reply.value("name", std::string());
              result.reason = reply.value("reason", std::string());
              for (const json& program : reply.value("programs", json::array())) {
                result.programs.push_back({program.value("path", std::string()),
                                           program.value("platform", std::string()),
                                           program.value("installer", false)});
              }
              result.installer = reply.value("installer", false);
            });
      },
      std::move(callback));
}

void ImportPathAsync(QObject* context, const std::string& path, const std::string& kind,
                     std::function<void(ImportPathResult)> callback) {
  RunJob<ImportPathResult>(
      context, "import_path",
      [path, kind](const std::string& query) {
        return transport::PostJson("/v1/library/import" + query,
                                   json{{"path", path}, {"kind", kind}});
      },
      FillImportPath, std::move(callback));
}

}  // namespace mira_gui::api
