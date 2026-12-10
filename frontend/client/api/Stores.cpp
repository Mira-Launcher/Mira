#include "Stores.h"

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

std::string StorePath(const std::string& source, const std::string& action) {
  return "/v1/stores/" + source + "/" + action;
}

StoreStatusResult GetStoreStatusSync(const std::string& source) {
  const std::string path = StorePath(source, "status");
  // Humble's status asks humble-cli itself, over the network.
  return ReadReply<StoreStatusResult>(
      transport::Get(path, {.read_timeout = std::chrono::seconds(30)}), "GET " + path,
      Shape::Object, [](StoreStatusResult& result, const json& body) {
        result.tool_installed = body.value("installed", false);
        const json tool = body.value("tool", json::object());
        if (tool.is_object()) {
          result.tool_version = tool.value("version", std::string());
        }
        const json helper = body.value("helper", json::object());
        if (helper.is_object()) {
          result.helper_name = helper.value("name", std::string());
          result.helper_installed = helper.value("installed", false);
          result.helper_version = helper.value("version", std::string());
        }
        result.authenticated = body.value("signed_in", false);
        result.account = body.value("account", std::string());
      });
}

StoreActionResult SignInStoreSync(const std::string& source, const std::string& credential) {
  const transport::Reply reply =
      transport::PostJson(StorePath(source, "login"), {{"credential", credential}},
                          {.read_timeout = std::chrono::seconds(60)});
  return {reply.ok, reply.error};
}

StoreActionResult SignOutStoreSync(const std::string& source) {
  const transport::Reply reply = transport::Post(StorePath(source, "logout"));
  return {reply.ok, reply.error};
}

StoreLibraryResult GetStoreLibrarySync(const std::string& source, bool fresh) {
  // Every store at once asks each in turn, so it gets longer.
  std::string path = source.empty() ? "/v1/library" : "/v1/library?source=" + PercentEncode(source);
  if (fresh) path += source.empty() ? "?fresh=1" : "&fresh=1";
  return ReadReply<StoreLibraryResult>(
      transport::Get(path, {.read_timeout = std::chrono::seconds(source.empty() ? 180 : 60)}),
      "GET /v1/library", Shape::Array, [source](StoreLibraryResult& result, const json& body) {
        for (const json& entry : body) {
          if (!entry.is_object()) continue;
          std::vector<std::string> steam_tags = mapping::Strings(entry, "steam_tags");
          const json reviews = entry.value("steam_reviews", json::object());
          result.titles.push_back(
              {.ref = entry.value("ref", std::string()),
               .title = entry.value("title", std::string()),
               .installed = entry.value("installed", false),
               .owned = entry.value("owned", true),
               .hidden = entry.value("hidden", false),
               .source = entry.value("source", source),
               .protondb_tier = entry.value("protondb_tier", std::string()),
               .steam_tags = std::move(steam_tags),
               .review_summary = reviews.value("score_description", std::string()),
               .review_percent = reviews.value("percent_positive", -1),
               .store_url = entry.value("store_url", std::string()),
               .host = entry.value("host", std::string()),
               .category = entry.value("category", std::string())});
        }
      });
}

StoreActionResult InstallStoreTitleSync(const std::string& source, const std::string& ref,
                                        bool update, const std::string& library) {
  json body = {{"source", source}, {"ref", ref}};
  if (!library.empty()) body["library"] = library;
  const transport::Reply reply =
      transport::PostJson(update ? "/v1/library/update" : "/v1/library/install", body);
  return {reply.ok, reply.error};
}

SteamLibrariesResult GetSteamLibrariesSync() {
  return ReadReply<SteamLibrariesResult>(
      transport::Get("/v1/steam/libraries"), "GET /v1/steam/libraries", Shape::Array,
      [](SteamLibrariesResult& result, const json& body) {
        for (const json& entry : body) {
          if (!entry.is_object()) continue;
          result.libraries.push_back(
              {entry.value("path", std::string()), entry.value("free_bytes", std::int64_t{-1})});
        }
      });
}

StoreActionResult SetTitlesHiddenSync(const std::string& source,
                                      const std::vector<std::string>& refs, bool hidden) {
  const transport::Reply reply = transport::PostJson(
      "/v1/library/hidden", {{"source", source}, {"refs", refs}, {"hidden", hidden}});
  return {reply.ok, reply.error};
}

StoreActionResult PauseStoreInstallSync(const std::string& source, const std::string& ref) {
  const transport::Reply reply =
      transport::PostJson("/v1/library/install/pause", {{"source", source}, {"ref", ref}});
  return {reply.ok, reply.error};
}

StoreActionResult DiscardPausedInstallSync(const std::string& source, const std::string& ref) {
  const transport::Reply reply = transport::Delete(
      "/v1/library/install/paused?source=" + PercentEncode(source) + "&ref=" + PercentEncode(ref));
  return {reply.ok, reply.error};
}

PausedInstallsResult ListPausedInstallsSync() {
  return ReadReply<PausedInstallsResult>(
      transport::Get("/v1/library/install/paused"), "GET /v1/library/install/paused", Shape::Array,
      [](PausedInstallsResult& result, const json& body) {
        for (const json& entry : body) {
          if (!entry.is_object()) continue;
          result.installs.push_back({.source = entry.value("source", std::string()),
                                     .ref = entry.value("ref", std::string()),
                                     .update = entry.value("update", false)});
        }
      });
}

HumbleLibraryResult GetHumbleLibrarySync() {
  return ReadReply<HumbleLibraryResult>(
      transport::Get("/v1/stores/humble/bundles", {.read_timeout = std::chrono::seconds(60)}),
      "GET /v1/stores/humble/bundles", Shape::Array,
      [](HumbleLibraryResult& result, const json& body) {
        for (const json& entry : body) {
          if (!entry.is_object()) continue;
          result.bundles.push_back({.key = entry.value("key", std::string()),
                                    .name = entry.value("name", std::string()),
                                    .claimed = entry.value("claimed", false)});
        }
      });
}

StoreActionResult QueueTitleArtworkSync(const std::string& source,
                                        const std::vector<StoreTitle>& titles) {
  json list = json::array();
  for (const StoreTitle& title : titles)
    list.push_back({{"ref", title.ref}, {"title", title.title}});
  const transport::Reply reply =
      transport::PostJson("/v1/library/artwork", {{"source", source}, {"titles", list}});
  return {reply.ok, reply.error};
}

RemovalPlanResult GetRemovalPlanSync(const std::string& source) {
  return ReadReply<RemovalPlanResult>(
      transport::Get("/v1/sources/" + PercentEncode(source) + "/removal"),
      "GET /v1/sources/" + source + "/removal", Shape::Object,
      [](RemovalPlanResult& result, const json& body) {
        for (const json& game : body.value("games", json::array())) {
          result.games.push_back({.id = game.value("id", std::string()),
                                  .name = game.value("name", std::string()),
                                  .deletes = game.value("deletes", std::string())});
        }
        result.program_dir = body.value("program_dir", std::string());
        result.rom_folder = body.value("rom_folder", std::string());
        for (auto [key, list] : {std::pair{"in_program_dir", &result.in_program_dir},
                                 {"packages", &result.packages},
                                 {"uninstall", &result.uninstall},
                                 {"data", &result.data}}) {
          *list = mapping::Strings(body, key);
        }
        result.kept = mapping::Strings(body, "kept");
        for (const json& game : body.value("purged", json::array())) {
          if (game.is_object()) result.purged.push_back(game.value("name", std::string()));
        }
        result.signs_out = body.value("signs_out", false);
        result.roms = body.value("roms", 0);
        result.move_to = body.value("move_to", std::vector<std::string>());
        for (const json& tool : body.value("tools", json::array())) {
          if (tool.is_object()) result.tools.push_back(tool.value("name", std::string()));
        }
      });
}

void FillRemoveSource(RemoveSourceResult& result, const json& body) {
  result.removed = body.value("removed", 0);
  result.problems = mapping::Strings(body, "problems");
}

SourceRunnerResult SourceRunnerFrom(const transport::Reply& reply, const std::string& endpoint) {
  return ReadReply<SourceRunnerResult>(
      reply, endpoint, Shape::Object, [](SourceRunnerResult& result, const json& body) {
        result.runner_ref = body.value("runner_ref", std::string());
        result.games = body.value("games", 0);
        result.differing = body.value("differing", 0);
      });
}

SourceRunnerResult GetSourceRunnerSync(const std::string& source) {
  return SourceRunnerFrom(transport::Get("/v1/sources/" + PercentEncode(source) + "/runner"),
                          "GET /v1/sources/" + source + "/runner");
}

SourceRunnerResult SetSourceRunnerSync(const std::string& source, const std::string& runner_ref,
                                       bool apply_to_games) {
  return SourceRunnerFrom(
      transport::PostJson("/v1/sources/" + PercentEncode(source) + "/runner",
                          {{"runner_ref", runner_ref}, {"apply_to_games", apply_to_games}}),
      "POST /v1/sources/" + source + "/runner");
}

ItchCollectionsResult GetItchCollectionsSync() {
  return ReadReply<ItchCollectionsResult>(
      transport::Get("/v1/stores/itch/collections"), "GET /v1/stores/itch/collections",
      Shape::Array, [](ItchCollectionsResult& result, const json& body) {
        for (const json& entry : body) {
          if (!entry.is_object()) continue;
          result.collections.push_back({.id = entry.value("id", std::int64_t{0}),
                                        .title = entry.value("title", std::string()),
                                        .games_count = entry.value("games_count", std::int64_t{0}),
                                        .own = entry.value("own", false)});
        }
      });
}

StoreActionResult AddItchCollectionSync(const std::string& link) {
  const transport::Reply reply =
      transport::PostJson("/v1/stores/itch/collections", {{"link", link}});
  return {reply.ok, reply.error};
}

StoreActionResult RemoveItchCollectionSync(std::int64_t id) {
  const transport::Reply reply =
      transport::Delete("/v1/stores/itch/collections/" + std::to_string(id));
  return {reply.ok, reply.error};
}

LoginUrlResult BeginStoreLoginSync(const std::string& source) {
  const std::string path = StorePath(source, "login/begin");
  return ReadReply<LoginUrlResult>(
      transport::Post(path, {.read_timeout = std::chrono::seconds(30)}), "POST " + path,
      Shape::Object, [](LoginUrlResult& result, const json& body) {
        result.url = body.value("url", std::string());
        if (result.url.empty()) throw std::runtime_error("no url");
      });
}

// What `path` found in copied text, answered as its `field`.
FoundCredentialResult FindInTextSync(const std::string& path, const std::string& text,
                                     const char* field) {
  return ReadReply<FoundCredentialResult>(transport::PostJson(path, {{"text", text}}),
                                          "POST " + path, Shape::Object,
                                          [field](FoundCredentialResult& result, const json& body) {
                                            if (body.contains(field) && body[field].is_string())
                                              result.credential = body[field].get<std::string>();
                                          });
}

FoundCredentialResult FindStoreCredentialSync(const std::string& source, const std::string& text) {
  return FindInTextSync(StorePath(source, "login/find"), text, "credential");
}

FoundCredentialResult FindSteamKeySync(const std::string& text) {
  return FindInTextSync("/v1/steam/key/find", text, "key");
}

}  // namespace

void ReadSteamAccounts(SteamAccountsResult& result, const json& body) {
  for (const json& entry : body.value("accounts", json::array())) {
    if (!entry.is_object()) continue;
    result.accounts.push_back({entry.value("steamid64", std::string()),
                               entry.value("account_name", std::string()),
                               entry.value("persona_name", std::string())});
  }
  result.selected = body.value("selected", std::string());
  result.installed = body.value("installed", false);
  result.found = body.value("found", false);
  result.key = body.value("key", false);
}

void ReadSteamInstalled(SteamInstalledResult& result, const json& body) {
  for (const json& entry : body.value("games", json::array())) {
    if (!entry.is_object()) continue;
    result.games.push_back(
        {entry.value("appid", std::string()), entry.value("name", std::string())});
  }
  result.found = body.value("found", false);
}

namespace {

SteamAccountsResult GetSteamAccountsSync() {
  return ReadReply<SteamAccountsResult>(transport::Get("/v1/steam/accounts"),
                                        "GET /v1/steam/accounts", Shape::Object, ReadSteamAccounts);
}

LaunchersResult GetLaunchersSync() {
  return ReadReply<LaunchersResult>(
      transport::Get("/v1/launchers"), "GET /v1/launchers", Shape::Array,
      [](LaunchersResult& result, const json& body) {
        for (const json& entry : body) {
          if (!entry.is_object()) continue;
          std::vector<LauncherApp> apps;
          for (const json& app : entry.value("apps", json::array())) {
            apps.push_back({app.value("ref", std::string()), app.value("name", std::string())});
          }
          result.launchers.push_back(
              {.id = entry.value("id", std::string()),
               .name = entry.value("name", std::string()),
               .kind = entry.value("kind", std::string("games")),
               .game_id = entry.value("game_id", std::string()),
               .installed = entry.value("installed", false),
               .install_state = entry.value("install_state", std::string()),
               .interactive_install = entry.value("interactive_install", false),
               .packages = entry.value("packages", std::string()),
               .prefix = entry.value("prefix", std::string()),
               .runner_ref = entry.value("runner_ref", std::string()),
               .error = entry.value("error", std::string()),
               .apps = std::move(apps),
               .app = entry.value("app", false),
               .installer = entry.value("installer", std::string())});
        }
      });
}

StoreActionResult AddOfficeAppsSync(const std::vector<std::string>& refs) {
  const transport::Reply reply =
      transport::PostJson("/v1/launchers/office/apps", json{{"apps", refs}});
  return {reply.ok, reply.error};
}

StoreActionResult InstallLauncherSync(const std::string& id, const std::string& installer) {
  const std::string path = "/v1/launchers/" + PercentEncode(id) + "/install";
  const transport::Reply reply = installer.empty()
                                     ? transport::Post(path)
                                     : transport::PostJson(path, json{{"installer", installer}});
  return {reply.ok, reply.error};
}

StoreActionResult OpenLauncherSync(const std::string& id) {
  const transport::Reply reply =
      transport::PostJson("/v1/launchers/" + PercentEncode(id) + "/open", json::object());
  return {reply.ok, reply.error};
}

SourcesResult ListSourcesSync() {
  return ReadReply<SourcesResult>(
      transport::Get("/v1/sources"), "GET /v1/sources", Shape::Object,
      [](SourcesResult& result, const json& body) {
        for (const json& item : body.value("sources", json::array())) {
          SourceState source;
          source.id = item.value("id", std::string());
          source.added = item.value("added", false);
          source.in_library = item.value("in_library", true);
          source.in_sidebar = item.value("in_sidebar", true);
          source.in_hidden_sidebar = item.value("in_hidden_sidebar", source.in_sidebar);
          source.position = item.value("position", 0);
          source.imported_at = item.value("imported_at", std::int64_t(0));
          source.games = item.value("games", 0);
          result.sources.push_back(std::move(source));
        }
        result.hidden_sidebar_mirrors = body.value("hidden_sidebar_mirrors", true);
      });
}

PatchConfigResult PatchSourceSync(const std::string& id, std::optional<bool> in_library,
                                  std::optional<bool> in_sidebar) {
  json body = json::object();
  if (in_library) body["in_library"] = *in_library;
  if (in_sidebar) body["in_sidebar"] = *in_sidebar;
  const transport::Reply reply = transport::Patch("/v1/sources/" + PercentEncode(id), body);
  return {reply.ok, reply.error};
}

PatchConfigResult SetSourceInHiddenSidebarSync(const std::string& id, bool in_sidebar) {
  const transport::Reply reply =
      transport::Patch("/v1/sources/" + PercentEncode(id), json{{"in_hidden_sidebar", in_sidebar}});
  return {reply.ok, reply.error};
}

PatchConfigResult AddSourceSync(const std::string& id) {
  const transport::Reply reply =
      transport::Patch("/v1/sources/" + PercentEncode(id), json{{"added", true}});
  return {reply.ok, reply.error};
}

PatchConfigResult SetSourceOrderSync(const std::vector<std::string>& ids) {
  const json body = {{"order", ids}};
  const transport::Reply reply =
      transport::Put("/v1/sources/order", body.dump(), "application/json");
  return {reply.ok, reply.error};
}

}  // namespace

void ListSourcesAsync(QObject* context, std::function<void(SourcesResult)> callback) {
  async::Run(context, [] { return ListSourcesSync(); }, std::move(callback));
}

void PatchSourceAsync(QObject* context, const std::string& id, std::optional<bool> in_library,
                      std::optional<bool> in_sidebar,
                      std::function<void(PatchConfigResult)> callback) {
  async::Run(
      context, [id, in_library, in_sidebar] { return PatchSourceSync(id, in_library, in_sidebar); },
      std::move(callback));
}

void SetSourceInHiddenSidebarAsync(QObject* context, const std::string& id, bool in_sidebar,
                                   std::function<void(PatchConfigResult)> callback) {
  async::Run(
      context, [id, in_sidebar] { return SetSourceInHiddenSidebarSync(id, in_sidebar); },
      std::move(callback));
}

void SetHiddenSidebarMirrorsAsync(QObject* context, bool mirrors,
                                  std::function<void(PatchConfigResult)> callback) {
  async::Run(
      context,
      [mirrors] {
        const transport::Reply reply = transport::Put(
            "/v1/sources/hidden-sidebar", json{{"mirrors", mirrors}}.dump(), "application/json");
        return PatchConfigResult{reply.ok, reply.error};
      },
      std::move(callback));
}

void AddSourceAsync(QObject* context, const std::string& id,
                    std::function<void(PatchConfigResult)> callback) {
  async::Run(context, [id] { return AddSourceSync(id); }, std::move(callback));
}

void SetSourceOrderAsync(QObject* context, const std::vector<std::string>& ids,
                         std::function<void(PatchConfigResult)> callback) {
  async::Run(context, [ids] { return SetSourceOrderSync(ids); }, std::move(callback));
}

void GetStoreStatusAsync(QObject* context, const std::string& source,
                         std::function<void(StoreStatusResult)> callback) {
  async::Run(
      context, [source] { return GetStoreStatusSync(source); }, std::move(callback),
      async::Lane::Slow);
}

void SetupStoreToolAsync(QObject* context, const std::string& source,
                         std::function<void(StoreActionResult)> callback) {
  RunJob<StoreActionResult>(
      context, "setup",
      [source](const std::string& query) {
        return transport::Post(StorePath(source, "setup") + query);
      },
      [](StoreActionResult&, const json&) {}, std::move(callback));
}

void SignInStoreAsync(QObject* context, const std::string& source, const std::string& credential,
                      std::function<void(StoreActionResult)> callback) {
  async::Run(
      context, [source, credential] { return SignInStoreSync(source, credential); },
      std::move(callback), async::Lane::Slow);
}

void SignOutStoreAsync(QObject* context, const std::string& source,
                       std::function<void(StoreActionResult)> callback) {
  async::Run(context, [source] { return SignOutStoreSync(source); }, std::move(callback));
}

void ImportStoreAsync(QObject* context, const std::string& source,
                      std::function<void(StoreImportResult)> callback) {
  RunJob<StoreImportResult>(
      context, "import",
      [source](const std::string& query) {
        return transport::Post(StorePath(source, "import") + query);
      },
      FillAddedUpdated<StoreImportResult>, std::move(callback));
}

void GetStoreLibraryAsync(QObject* context, const std::string& source, bool fresh,
                          std::function<void(StoreLibraryResult)> callback) {
  async::Run(
      context, [source, fresh] { return GetStoreLibrarySync(source, fresh); }, std::move(callback),
      async::Lane::Slow);
}

void InstallStoreTitleAsync(QObject* context, const std::string& source, const std::string& ref,
                            bool update, std::function<void(StoreActionResult)> callback,
                            const std::string& library) {
  async::Run(
      context,
      [source, ref, update, library] {
        return InstallStoreTitleSync(source, ref, update, library);
      },
      std::move(callback));
}

void GetSteamLibrariesAsync(QObject* context, std::function<void(SteamLibrariesResult)> callback) {
  async::Run(context, [] { return GetSteamLibrariesSync(); }, std::move(callback));
}

void GetInstallSizeAsync(QObject* context, const std::string& source, const std::string& ref,
                         std::function<void(InstallSizeResult)> callback) {
  async::Run(
      context,
      [source, ref] {
        const std::string path =
            "/v1/library/size?source=" + PercentEncode(source) + "&ref=" + PercentEncode(ref);
        return ReadReply<InstallSizeResult>(
            transport::Get(path), "GET /v1/library/size", Shape::Object,
            [](InstallSizeResult& result, const nlohmann::json& body) {
              result.download_bytes = body.value("download_bytes", std::int64_t{-1});
              result.install_bytes = body.value("install_bytes", std::int64_t{-1});
            });
      },
      std::move(callback), async::Lane::Slow);
}

void SetTitlesHiddenAsync(QObject* context, const std::string& source,
                          std::vector<std::string> refs, bool hidden,
                          std::function<void(StoreActionResult)> callback) {
  async::Run(
      context,
      [source, refs = std::move(refs), hidden] {
        return SetTitlesHiddenSync(source, refs, hidden);
      },
      std::move(callback));
}

void PauseStoreInstallAsync(QObject* context, const std::string& source, const std::string& ref,
                            std::function<void(StoreActionResult)> callback) {
  async::Run(
      context, [source, ref] { return PauseStoreInstallSync(source, ref); }, std::move(callback));
}

void DiscardPausedInstallAsync(QObject* context, const std::string& source, const std::string& ref,
                               std::function<void(StoreActionResult)> callback) {
  async::Run(
      context, [source, ref] { return DiscardPausedInstallSync(source, ref); },
      std::move(callback));
}

void ListPausedInstallsAsync(QObject* context, std::function<void(PausedInstallsResult)> callback) {
  async::Run(context, [] { return ListPausedInstallsSync(); }, std::move(callback));
}

void QueueTitleArtworkAsync(QObject* context, const std::string& source,
                            std::vector<StoreTitle> titles,
                            std::function<void(StoreActionResult)> callback) {
  async::Run(
      context,
      [source, titles = std::move(titles)] { return QueueTitleArtworkSync(source, titles); },
      std::move(callback));
}

void GetRemovalPlanAsync(QObject* context, const std::string& source,
                         std::function<void(RemovalPlanResult)> callback) {
  async::Run(context, [source] { return GetRemovalPlanSync(source); }, std::move(callback));
}

void RemoveSourceAsync(QObject* context, const std::string& source, bool delete_data,
                       bool delete_roms, const std::string& move_roms_to, bool delete_rom_folder,
                       std::function<void(RemoveSourceResult)> callback) {
  RunJob<RemoveSourceResult>(
      context, "remove_source",
      [source, delete_data, delete_roms, move_roms_to,
       delete_rom_folder](const std::string& query) {
        return transport::PostJson("/v1/sources/" + PercentEncode(source) + "/remove" + query,
                                   {{"delete_data", delete_data},
                                    {"delete_roms", delete_roms},
                                    {"move_roms_to", move_roms_to},
                                    {"delete_rom_folder", delete_rom_folder}});
      },
      FillRemoveSource, std::move(callback));
}

void GetSourceRunnerAsync(QObject* context, const std::string& source,
                          std::function<void(SourceRunnerResult)> callback) {
  async::Run(context, [source] { return GetSourceRunnerSync(source); }, std::move(callback));
}

void SetSourceRunnerAsync(QObject* context, const std::string& source,
                          const std::string& runner_ref, bool apply_to_games,
                          std::function<void(SourceRunnerResult)> callback) {
  async::Run(
      context,
      [source, runner_ref, apply_to_games] {
        return SetSourceRunnerSync(source, runner_ref, apply_to_games);
      },
      std::move(callback));
}

void GetItchCollectionsAsync(QObject* context,
                             std::function<void(ItchCollectionsResult)> callback) {
  async::Run(context, [] { return GetItchCollectionsSync(); }, std::move(callback));
}

void AddItchCollectionAsync(QObject* context, const std::string& link,
                            std::function<void(StoreActionResult)> callback) {
  async::Run(context, [link] { return AddItchCollectionSync(link); }, std::move(callback));
}

void RemoveItchCollectionAsync(QObject* context, std::int64_t id,
                               std::function<void(StoreActionResult)> callback) {
  async::Run(context, [id] { return RemoveItchCollectionSync(id); }, std::move(callback));
}

void GetHumbleLibraryAsync(QObject* context, std::function<void(HumbleLibraryResult)> callback) {
  async::Run(
      context, [] { return GetHumbleLibrarySync(); }, std::move(callback), async::Lane::Slow);
}

void DownloadHumbleBundleAsync(QObject* context, const std::string& bundle_key,
                               std::function<void(HumbleDownloadResult)> callback) {
  RunJob<HumbleDownloadResult>(
      context, "download",
      [bundle_key](const std::string& query) {
        return transport::PostJson("/v1/stores/humble/download" + query,
                                   {{"bundle_key", bundle_key}});
      },
      [](HumbleDownloadResult& result, const json& body) {
        result.path = body.value("path", std::string());
      },
      std::move(callback));
}

void BeginStoreLoginAsync(QObject* context, const std::string& source,
                          std::function<void(LoginUrlResult)> callback) {
  async::Run(context, [source] { return BeginStoreLoginSync(source); }, std::move(callback));
}

void FindStoreCredentialAsync(QObject* context, const std::string& source, const std::string& text,
                              std::function<void(FoundCredentialResult)> callback) {
  async::Run(
      context, [source, text] { return FindStoreCredentialSync(source, text); },
      std::move(callback));
}

void FindSteamKeyAsync(QObject* context, const std::string& text,
                       std::function<void(FoundCredentialResult)> callback) {
  async::Run(context, [text] { return FindSteamKeySync(text); }, std::move(callback));
}

void GetSteamAccountsAsync(QObject* context, std::function<void(SteamAccountsResult)> callback) {
  async::Run(context, [] { return GetSteamAccountsSync(); }, std::move(callback));
}

void GetLaunchersAsync(QObject* context, std::function<void(LaunchersResult)> callback) {
  async::Run(context, [] { return GetLaunchersSync(); }, std::move(callback));
}

void InstallLauncherAsync(QObject* context, const std::string& id,
                          std::function<void(StoreActionResult)> callback,
                          const std::string& installer) {
  async::Run(
      context, [id, installer] { return InstallLauncherSync(id, installer); }, std::move(callback));
}

void AddOfficeAppsAsync(QObject* context, const std::vector<std::string>& refs,
                        std::function<void(StoreActionResult)> callback) {
  async::Run(context, [refs] { return AddOfficeAppsSync(refs); }, std::move(callback));
}

void ImportLauncherAsync(QObject* context, const std::string& id,
                         std::function<void(StoreImportResult)> callback) {
  RunJob<StoreImportResult>(
      context, "import",
      [id](const std::string& query) {
        return transport::Post("/v1/launchers/" + PercentEncode(id) + "/import" + query);
      },
      FillAddedUpdated<StoreImportResult>, std::move(callback));
}

void OpenLauncherAsync(QObject* context, const std::string& id,
                       std::function<void(StoreActionResult)> callback) {
  async::Run(context, [id] { return OpenLauncherSync(id); }, std::move(callback));
}

}  // namespace mira_gui::api
