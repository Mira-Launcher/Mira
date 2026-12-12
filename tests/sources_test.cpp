#include <doctest.h>

#include <algorithm>
#include <filesystem>
#include <json.hpp>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

#include "gog/Gog.h"
#include "net/Http.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
using nlohmann::json;
using test::AwaitJob;
using test::GetJson;
using test::LiveServer;
using test::TempDir;
using test::Touch;
namespace fs = std::filesystem;

namespace {

void WriteManifest(const fs::path& library, const std::string& appid, const std::string& name,
                   const std::string& installdir) {
  Touch(library / "steamapps" / ("appmanifest_" + appid + ".acf"),
        "\"AppState\"\n{\n\t\"appid\"\t\t\"" + appid + "\"\n\t\"name\"\t\t\"" + name +
            "\"\n\t\"installdir\"\t\t\"" + installdir + "\"\n\t\"StateFlags\"\t\t\"4\"\n}\n");
}

// What every source's games look like in the library.
model::Game SourceGame(const std::string& id, const std::string& source,
                       const fs::path& install_path, const std::string& data_dir = "") {
  model::Game game;
  game.id = id;
  game.name = id;
  game.source = source;
  game.install_path = install_path.string();
  game.data_dir = data_dir;
  game.status = model::GameStatus::Ready;
  return game;
}

}  // namespace

TEST_CASE(
    "Steam's accounts and installed games list, a scan adds them, and removing Steam keeps files") {
  const fs::path state = TempDir("sources-steam");
  LiveServer server(state);
  const fs::path steam = server.config().GetPath("steam.root");
  const fs::path second = state / "library2";
  httplib::Client client = server.Client();
  fs::create_directories(steam / "steamapps");
  Touch(
      steam / "config" / "loginusers.vdf",
      R"("users" { "76561198000000001" { "AccountName" "older" "PersonaName" "Old" "Timestamp" "100" }
                     "76561198000000002" { "AccountName" "newer" "PersonaName" "New" "Timestamp" "300" }
                     "76561198000000003" { "AccountName" "main" "PersonaName" "Main" "MostRecent" "1" "Timestamp" "200" } })");
  const auto accounts = [&] {
    auto res = client.Get("/v1/steam/accounts");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    return json::parse(res->body);
  };

  // Accounts on this computer list the most recent first, and the chosen one is selected.
  const json listed = accounts();
  REQUIRE(listed["accounts"].size() == 3);
  CHECK(listed["accounts"][0]["account_name"] == "main");
  CHECK(listed["accounts"][0]["persona_name"] == "Main");
  CHECK(listed["accounts"][1]["account_name"] == "newer");
  CHECK(listed["accounts"][2]["account_name"] == "older");
  CHECK(listed["found"].get<bool>());
  CHECK(listed["selected"] == "76561198000000003");
  REQUIRE(server.MutableConfig().Set("steam.steamid64", "76561198000000001"));
  CHECK(accounts()["selected"] == "76561198000000001");

  // Installed games, most recently played first, without being added.
  for (const auto& [appid, name] :
       {std::pair{"400", "Portal"}, {"620", "Portal 2"}, {"70", "Half-Life"}}) {
    WriteManifest(steam, appid, name, name);
    fs::create_directories(steam / "steamapps" / "common" / name);
  }
  Touch(steam / "userdata" / "39734273" / "config" / "localconfig.vdf",
        R"("UserLocalConfigStore" { "Software" { "Valve" { "Steam" { "apps" {
             "400" { "LastPlayed" "1000" } "620" { "LastPlayed" "3000" } } } } } })");
  const json installed = GetJson(client, "/v1/steam/installed");
  CHECK(installed["found"].get<bool>());
  REQUIRE(installed["games"].size() == 3);
  CHECK(installed["games"][0]["name"] == "Portal 2");
  CHECK(installed["games"][0]["last_played_at"] == 3000);
  CHECK(installed["games"][1]["appid"] == "400");
  CHECK(installed["games"][2]["appid"] == "70");
  CHECK_FALSE(installed["games"][2].contains("last_played_at"));
  CHECK(GetJson(client, "/v1/games").empty());

  // Set up Mira asks for all of it at once, and whether a key lists the games owned.
  const json detected = GetJson(client, "/v1/system/detect");
  CHECK(detected["steam"]["selected"] == "76561198000000001");
  CHECK(detected["steam"]["accounts"].size() == 3);
  CHECK(detected["steam"]["games"] == installed["games"]);
  CHECK_FALSE(detected["steam"]["key"].get<bool>());
  CHECK_FALSE(detected["lutris"].get<bool>());
  CHECK(detected["vulkan"]["missing"].is_array());
  REQUIRE(server.MutableConfig().Set("steam.web_api_key", "0123456789ABCDEF0123456789ABCDEF"));
  CHECK(accounts()["key"].get<bool>());

  // A key copied from Steam's page is found in what was copied; a longer hash isn't one.
  const auto find_key = [&](const std::string& text) {
    auto res = client.Post("/v1/steam/key/find", json{{"text", text}}.dump(), "application/json");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    return json::parse(res->body)["key"];
  };
  CHECK(find_key("Key: 0A1B2C3D4E5F60718293A4B5C6D7E8F9\nDomain Name: localhost") ==
        "0A1B2C3D4E5F60718293A4B5C6D7E8F9");
  CHECK(find_key("0a1b2c3d4e5f60718293a4b5c6d7e8f9") == "0a1b2c3d4e5f60718293a4b5c6d7e8f9");
  CHECK(find_key("da39a3ee5e6b4b0d3255bfef95601890afd80709").is_null());
  CHECK(find_key("Celeste").is_null());

  // A scan adds games from every library but Valve's tools.
  Touch(steam / "steamapps" / "libraryfolders.vdf",
        "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"" + steam.string() +
            "\"\n\t}\n\t\"1\"\n\t{\n\t\t\"path\"\t\t\"" + second.string() + "\"\n\t}\n}\n");
  // Native: no compatdata.
  WriteManifest(steam, "570", "Dota 2", "dota 2 beta");
  fs::create_directories(steam / "steamapps" / "common" / "dota 2 beta");
  // Native too: Steam left an empty compatdata folder, with no prefix in it.
  WriteManifest(steam, "1030300", "Hollow Knight Silksong", "Hollow Knight Silksong");
  fs::create_directories(steam / "steamapps" / "common" / "Hollow Knight Silksong");
  fs::create_directories(steam / "steamapps" / "compatdata" / "1030300");
  // Windows, in the second library: Steam made it a prefix.
  WriteManifest(second, "1145360", "Hades", "Hades");
  fs::create_directories(second / "steamapps" / "common" / "Hades");
  fs::create_directories(second / "steamapps" / "compatdata" / "1145360" / "pfx");
  // Never listed: a Proton build, the redistributables, and a manifest with nothing on disk.
  WriteManifest(second, "2805730", "Proton 9.0", "Proton 9.0");
  Touch(second / "steamapps" / "common" / "Proton 9.0" / "proton");
  WriteManifest(steam, "228980", "Steamworks Common Redistributables", "Steamworks Shared");
  fs::create_directories(steam / "steamapps" / "common" / "Steamworks Shared");
  WriteManifest(steam, "999", "Uninstalled", "Gone");

  const json first = AwaitJob(client, client.Post("/v1/steam/scan"));
  REQUIRE(first["state"] == "finished");
  CHECK(first["result"]["added"] == 6);
  CHECK(server.games().All().size() == 6);

  const json dota = GetJson(client, "/v1/games/steam-570");
  CHECK(dota["runner_ref"] == "steam:570");
  CHECK(dota["platform"] == "native");
  CHECK(dota["status"] == "ready");
  CHECK(GetJson(client, "/v1/games/steam-1030300")["platform"] == "native");
  const json hades = GetJson(client, "/v1/games/steam-1145360");
  CHECK(hades["platform"] == "windows");
  CHECK(hades["install_path"] == (second / "steamapps" / "common" / "Hades").string());
  CHECK(hades["data_dir"] == (second / "steamapps" / "compatdata" / "1145360").string());

  // Scanning again keeps the user's edits.
  REQUIRE(client.Patch("/v1/games/steam-570", R"({"tags": ["favorite"], "args": "-novid"})",
                       "application/json"));
  const json again = AwaitJob(client, client.Post("/v1/steam/scan"));
  CHECK(again["result"]["added"] == 0);
  CHECK(again["result"]["updated"] == 0);  // Steam says nothing new about any of them
  const json kept = GetJson(client, "/v1/games/steam-570");
  CHECK(kept["tags"] == json::array({"favorite"}));
  CHECK(kept["args"] == "-novid");

  // Removing Steam forgets its games but never touches their files.
  REQUIRE(server.games().Upsert(SourceGame("celeste", "scan", state / "Celeste")));
  const json plan = GetJson(client, "/v1/sources/steam/removal");
  REQUIRE(plan["games"].size() == 6);
  for (const json& game : plan["games"]) CHECK(game["deletes"] == "");
  CHECK_FALSE(plan["signs_out"].get<bool>());

  const json job = AwaitJob(client, client.Post("/v1/sources/steam/remove"));
  REQUIRE(job["state"] == "finished");
  CHECK(job["result"]["removed"] == 6);
  CHECK(job["result"]["problems"].empty());
  CHECK(fs::exists(steam / "steamapps" / "common" / "dota 2 beta"));
  CHECK_FALSE(server.games().Find("steam-570"));
  CHECK(server.games().Find("celeste"));
  CHECK_FALSE(server.games().Source("steam").added);
}

TEST_CASE(
    "Sources list in their chosen order, stores and launchers remove cleanly, unknown ones 404") {
  const fs::path state = TempDir("sources-stores");
  const fs::path install_root = state / "GOG Games";
  const fs::path outside = TempDir("sources-stores-outside");
  LiveServer server(state);
  httplib::Client client = server.Client();

  // Kept off the library page, reordered and listed in that order.
  auto patched = client.Patch("/v1/sources/epic", R"({"in_library": false, "in_sidebar": false})",
                              "application/json");
  REQUIRE(patched != nullptr);
  CHECK(patched->status == 200);
  auto ordered =
      client.Put("/v1/sources/order", R"({"order": ["gog", "local"]})", "application/json");
  REQUIRE(ordered != nullptr);
  CHECK(ordered->status == 200);

  const json sources = GetJson(client, "/v1/sources")["sources"];
  CHECK(sources[0]["id"] == "gog");
  CHECK(sources[1]["id"] == "local");
  CHECK(sources[1]["added"] == true);
  json epic;
  for (const json& source : sources) {
    if (source["id"] == "epic") epic = source;
  }
  CHECK(epic["in_library"] == false);
  CHECK(epic["in_sidebar"] == false);
  CHECK(epic["in_hidden_sidebar"] == false);  // hidden mode mirrors in_sidebar until changed there
  CHECK(GetJson(client, "/v1/sources")["hidden_sidebar_mirrors"] == true);

  const auto patch = [&](const char* id, const char* body) {
    auto res = client.Patch(std::string("/v1/sources/") + id, body, "application/json");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    return json::parse(res->body);
  };
  const auto hidden_list = [&] {
    const json listed = GetJson(client, "/v1/sources");
    std::map<std::string, bool> shown;
    for (const json& source : listed["sources"]) shown[source["id"]] = source["in_hidden_sidebar"];
    return std::pair{listed["hidden_sidebar_mirrors"].get<bool>(), shown};
  };
  // The first change in hidden mode gives it its own copy of the list.
  const json gog_listed = patch("gog", R"({"in_hidden_sidebar": false})");
  CHECK(gog_listed["in_hidden_sidebar"] == false);
  CHECK(gog_listed["in_sidebar"] == true);
  auto [mirrors, shown] = hidden_list();
  CHECK_FALSE(mirrors);
  CHECK(shown["epic"] == false);
  CHECK(shown["local"] == true);
  // From then on the normal list's changes leave it alone, and matching it again doesn't mirror.
  CHECK(patch("epic", R"({"in_sidebar": true})")["in_hidden_sidebar"] == false);
  CHECK(patch("local", R"({"in_sidebar": false})")["in_hidden_sidebar"] == true);
  patch("gog", R"({"in_hidden_sidebar": true})");
  std::tie(mirrors, shown) = hidden_list();
  CHECK_FALSE(mirrors);
  CHECK(shown["epic"] == false);
  CHECK(shown["local"] == true);

  // Mirroring again follows the normal list; leaving it copies the list as it is then.
  const auto set_mirrors = [&](const char* body) {
    auto res = client.Put("/v1/sources/hidden-sidebar", body, "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);
  };
  set_mirrors(R"({"mirrors": true})");
  std::tie(mirrors, shown) = hidden_list();
  CHECK(mirrors);
  CHECK(shown["epic"] == true);
  CHECK(shown["local"] == false);
  set_mirrors(R"({"mirrors": false})");
  patch("local", R"({"in_sidebar": true})");
  std::tie(mirrors, shown) = hidden_list();
  CHECK_FALSE(mirrors);
  CHECK(shown["epic"] == true);
  CHECK(shown["local"] == false);

  // A store's removal deletes only inside Mira's folders, keeps prefixes, and signs out.
  REQUIRE(server.MutableConfig().Set("gog.install_root", install_root.string()).has_value());
  Touch(install_root / "Celeste" / "celeste.exe");
  Touch(outside / "Hades" / "hades.exe");
  Touch(state / "prefixes" / "celeste" / "drive_c" / "users" / "save.dat");
  REQUIRE(server.games().Upsert(SourceGame("gog-1", "gog", install_root / "Celeste",
                                           (state / "prefixes" / "celeste").string())));
  REQUIRE(server.games().Upsert(SourceGame("gog-2", "gog", outside / "Hades")));
  Touch(gog::AuthConfigPath(server.config()), "{}");
  // The tools Mira downloaded for GOG go with it.
  const fs::path tools = server.config().File().parent_path() / "tools";
  Touch(tools / "gog" / "gogdl", "#!/bin/sh\necho 1.3.1\n", /*executable=*/true);
  Touch(tools / "comet" / "comet", "#!/bin/sh\necho 0.3.2\n", /*executable=*/true);

  const json gog_plan = GetJson(client, "/v1/sources/gog/removal");
  CHECK(gog_plan["signs_out"].get<bool>());
  CHECK(gog_plan["kept"] == json::array({(state / "prefixes" / "celeste").string()}));
  CHECK(gog_plan["tools"] ==
        json::array({{{"name", "gogdl"}, {"path", (tools / "gog").string()}},
                     {{"name", "comet"}, {"path", (tools / "comet").string()}}}));

  const json gog_job = AwaitJob(client, client.Post("/v1/sources/gog/remove"));
  REQUIRE(gog_job["state"] == "finished");
  CHECK(gog_job["result"]["removed"] == 2);
  // The game outside every Mira folder is reported and left on disk.
  REQUIRE(gog_job["result"]["problems"].size() == 1);
  CHECK(fs::exists(outside / "Hades" / "hades.exe"));
  CHECK_FALSE(fs::exists(install_root / "Celeste"));
  CHECK(fs::exists(state / "prefixes" / "celeste" / "drive_c" / "users" / "save.dat"));
  CHECK_FALSE(fs::exists(gog::AuthConfigPath(server.config())));
  CHECK_FALSE(fs::exists(tools / "gog"));
  CHECK_FALSE(fs::exists(tools / "comet"));
  CHECK(fs::exists(tools));
  CHECK(server.games().All().empty());
  CHECK_FALSE(server.games().Source("gog").added);

  // A launcher's games import from its prefix, and removing it keeps saves and the prefix.
  const fs::path prefix = state / "prefixes" / "ubisoft-connect";
  const fs::path program =
      prefix / "drive_c" / "Program Files (x86)" / "Ubisoft" / "Ubisoft Game Launcher";
  Touch(program / "UbisoftConnect.exe");
  Touch(program / "cache" / "assets.bin");
  Touch(program / "savegames" / "5595" / "1.save");
  Touch(program / "games" / "Trackmania" / "Trackmania.exe");
  Touch(prefix / "system.reg",
        "WINE REGISTRY Version 2\n\n"
        "[Software\\\\Wow6432Node\\\\Ubisoft\\\\Launcher\\\\Installs\\\\5595] 1700000000\n"
        "\"InstallDir\"=\"C:/Program Files (x86)/Ubisoft/Ubisoft Game "
        "Launcher/games/Trackmania/\"\n");
  model::Game host = SourceGame("launcher-ubisoft", "launcher", program, prefix.string());
  host.source_ref = "ubisoft";
  host.exe_path = "UbisoftConnect.exe";
  REQUIRE(server.games().Upsert(host));

  const json imported = AwaitJob(client, client.Post("/v1/launchers/ubisoft/import"));
  REQUIRE(imported["state"] == "finished");
  CHECK(imported["result"]["added"] == 1);
  const json trackmania = GetJson(client, "/v1/games/ubisoft-5595");
  CHECK(trackmania["install_path"] == (program / "games" / "Trackmania").string());
  CHECK(trackmania["data_dir"] == prefix.string());
  CHECK(trackmania["exe_path"] == "Trackmania.exe");
  CHECK(trackmania["source"] == "ubisoft");

  const json ubi_plan = GetJson(client, "/v1/sources/ubisoft/removal");
  REQUIRE(ubi_plan["games"].size() == 1);
  CHECK(ubi_plan["program_dir"] == program.string());
  CHECK(ubi_plan["kept"] == json::array({prefix.string(), (program / "savegames").string()}));

  const json removed = AwaitJob(
      client,
      client.Post("/v1/sources/ubisoft/remove", R"({"delete_data": true})", "application/json"));
  REQUIRE(removed["state"] == "finished");
  CHECK(removed["result"]["removed"] == 2);
  CHECK(removed["result"]["problems"].empty());
  CHECK_FALSE(fs::exists(program / "games"));
  CHECK_FALSE(fs::exists(program / "UbisoftConnect.exe"));
  CHECK_FALSE(fs::exists(program / "cache"));
  CHECK(fs::exists(program / "savegames" / "5595" / "1.save"));
  CHECK(fs::exists(prefix / "system.reg"));
  CHECK(server.games().All().empty());

  // An unknown source can't be planned or removed.
  auto unknown_plan = client.Get("/v1/sources/nope/removal");
  REQUIRE(unknown_plan != nullptr);
  CHECK(unknown_plan->status == 404);
  auto unknown_removed = client.Post("/v1/sources/nope/remove");
  REQUIRE(unknown_removed != nullptr);
  CHECK(unknown_removed->status == 404);

  // A source kept off the library page still lists and imports its games, and setting it up
  // again puts it back.
  REQUIRE(server.games().Upsert(SourceGame("steam-570", "steam", state / "Dota 2")));
  auto off = client.Patch("/v1/sources/steam", R"({"in_library": false})", "application/json");
  REQUIRE(off != nullptr);
  CHECK(off->status == 200);
  const json games = GetJson(client, "/v1/games");
  CHECK(std::ranges::any_of(games, [](const json& game) { return game["id"] == "steam-570"; }));
  CHECK(server.games().SourceEnabled("steam"));
  client.Patch("/v1/sources/steam", R"({"added": false})", "application/json");
  client.Patch("/v1/sources/steam", R"({"added": true})", "application/json");
  CHECK(server.games().Source("steam").in_library);

  // Microsoft 365's apps are asked for by name, and only once Office is being set up or is.
  {
    // Listed before Office is installed, so they can be picked first.
    const json launchers = GetJson(client, "/v1/launchers");
    const auto office =
        std::ranges::find(launchers, json("office"), [](const json& l) { return l["id"]; });
    REQUIRE(office != launchers.end());
    CHECK((*office)["installed"] == false);
    REQUIRE_FALSE((*office)["apps"].empty());
    for (const json& app : (*office)["apps"]) {
      CHECK_FALSE(app.value("ref", "").empty());
      CHECK_FALSE(app.value("name", "").empty());
    }

    const auto post = [&](const json& body) {
      auto res = client.Post("/v1/launchers/office/apps", body.dump(), "application/json");
      REQUIRE(res != nullptr);
      return std::pair{res->status, json::parse(res->body)};
    };
    const auto [unknown, unknown_body] = post({{"apps", {"word", "notepad"}}});
    CHECK(unknown == 400);
    CHECK(unknown_body["error"]["code"] == "unknown_app");
    CHECK(post({{"apps", json::array()}}).first == 400);
    CHECK(post({{"apps", {1}}}).first == 400);

    const auto [missing, missing_body] = post({{"apps", {"word", "excel"}}});
    CHECK(missing == 409);
    CHECK(missing_body["error"]["code"] == "launcher_not_installed");
  }

  // Copied text is searched for each store's credential, and other text finds none.
  {
    const auto find = [&](const std::string& store, const std::string& text) {
      auto res = client.Post("/v1/stores/" + store + "/login/find", json{{"text", text}}.dump(),
                             "application/json");
      REQUIRE(res != nullptr);
      REQUIRE(res->status == 200);
      return json::parse(res->body)["credential"];
    };
    const std::string epic_code = "7c1e05d8a3f94b6e9d2a41c0b8f3e5a7";
    CHECK(find("epic", R"({"redirectUrl":"https://localhost","authorizationCode":")" + epic_code +
                           R"(","sid":null})") == epic_code);
    // Firefox's JSON viewer, all of it selected and copied.
    CHECK(find("epic", "warning\t\"Do not share this code\"\nauthorizationCode\t\"" + epic_code +
                           "\"\nsid\tnull") == epic_code);
    CHECK(find("epic", "  " + epic_code + "\n") == epic_code);
    CHECK(find("epic", "https://www.epicgames.com/id/login").is_null());

    CHECK(
        find("gog", "https://embed.gog.com/on_login_success?origin=client&code=Kx9pR2vQ8mWZ&x=1") ==
        "Kx9pR2vQ8mWZ");
    CHECK(find("gog", "Kx9pR2vQ8mWZ").is_null());

    CHECK(
        find("amazon",
             "https://www.amazon.com/?openid.oa2.authorization_code=ANbXqzKp&openid.mode=id_res") ==
        "ANbXqzKp");
    CHECK(find("amazon", "https://www.amazon.com/ap/signin").is_null());

    CHECK(find("itch", " a7Xp3QnR9vLm2KwT8bYza7Xp3QnR9vLm2KwT8bYz ") ==
          "a7Xp3QnR9vLm2KwT8bYza7Xp3QnR9vLm2KwT8bYz");
    CHECK(find("itch", "Generate new API key").is_null());

    const std::string cookie = R"("eyJpZCI6IjY4NDE1OTI3NyJ9|1791245011|a3f9c2d4e5")";
    CHECK(find("humble", cookie + "\n") == cookie);
    CHECK(find("humble", "csrf_cookie").is_null());

    auto unknown =
        client.Post("/v1/stores/nope/login/find", json{{"text", "x"}}.dump(), "application/json");
    REQUIRE(unknown != nullptr);
    CHECK(unknown->status == 404);
  }
}

TEST_CASE("With a Web API key, Steam's owned list says why Steam couldn't be asked") {
  const fs::path state = TempDir("sources-steam-web-api");
  LiveServer server(state);
  httplib::Client client = server.Client();
  const std::string key = "0123456789ABCDEF0123456789ABCDEF";
  REQUIRE(server.MutableConfig().Set("steam.web_api_key", key));
  REQUIRE(server.MutableConfig().Set("steam.steamid64", "76561198000000001"));

  // What Steam's Web API answers: nullopt is no answer at all.
  std::optional<std::pair<long, std::string>> answer;
  net::SetFake([&answer](const net::Request& request) -> std::optional<Result<net::Response>> {
    if (!request.url.contains("GetOwnedGames")) return std::nullopt;
    if (!answer) return Err("fetch_failed", "couldn't fetch " + request.url);
    return net::Response{.status = answer->first, .body = answer->second, .url = request.url};
  });
  struct Unfake {
    ~Unfake() { net::SetFake({}); }
  } unfake;
  const auto owned = [&] {
    auto res = client.Get("/v1/library?source=steam");
    REQUIRE(res != nullptr);
    return std::pair{res->status, json::parse(res->body)};
  };
  // A setting changed: the next listing asks Steam again.
  const auto touch_setting = [&] {
    REQUIRE(
        client.Patch("/v1/config", R"({"steam": {"import_playtime": false}})", "application/json"));
  };

  // Offline: an error, never an empty list that reads as owning nothing, and never the key.
  auto [status, body] = owned();
  CHECK(status == 502);
  CHECK(body["error"]["code"] == "steam_web_api_unreachable");
  CHECK_FALSE(body.dump().contains(key));
  // Listing every store still answers with the ones that could be asked.
  auto every = client.Get("/v1/library");
  REQUIRE(every != nullptr);
  CHECK(every->status == 200);

  // A revoked key points at the key's setting.
  answer = {403, "<html><body>Forbidden</body></html>"};
  touch_setting();
  std::tie(status, body) = owned();
  CHECK(status == 502);
  CHECK(body["error"]["code"] == "steam_web_api_key_rejected");
  CHECK(body["error"]["fix"]["target"] == "steam.web_api_key");

  // A working key lists the account's games.
  answer = {200, R"({"response": {"game_count": 1, "games": [
                 {"appid": 504230, "name": "Celeste", "playtime_forever": 60}]}})"};
  touch_setting();
  std::tie(status, body) = owned();
  CHECK(status == 200);
  REQUIRE(body.size() == 1);
  CHECK(body[0]["title"] == "Celeste");

  // The key revoked later: the stored list stays, and its re-check says why it failed.
  answer = {403, "<html><body>Forbidden</body></html>"};
  const auto events = server.events().Since(0);
  const std::int64_t after = events.empty() ? 0 : events.back().id;
  std::tie(status, body) = owned();
  CHECK(status == 200);
  CHECK(body.size() == 1);
  std::optional<model::Event> checked;
  test::WaitUntil([&] {
    for (const model::Event& event : server.events().Since(after))
      if (event.type == "library.catalog_checked") checked = event;
    return checked.has_value();
  });
  REQUIRE(checked);
  CHECK(checked->payload["code"] == "steam_web_api_key_rejected");
  CHECK(checked->payload["fix"]["target"] == "steam.web_api_key");

  // Another account whose games are private: not the last account's list.
  answer = {200, R"({"response": {}})"};
  REQUIRE(client.Patch("/v1/config", R"({"steam": {"steamid64": "76561198000000002"}})",
                       "application/json"));
  std::tie(status, body) = owned();
  CHECK(status == 502);
  CHECK(body["error"]["code"] == "steam_owned_hidden");
}
