#include "itch/Itch.h"

#include <doctest.h>
#include <httplib.h>

#include <filesystem>
#include <fstream>

#include "config/Config.h"
#include "core/Files.h"
#include "core/Lane.h"
#include "itch/Butlerd.h"
#include "itch/ItchImporter.h"
#include "itch/ItchInstaller.h"
#include "itch/ItchSource.h"
#include "itch/Uploads.h"
#include "library/Catalog.h"
#include "library/SourceRemoval.h"
#include "runner/Exec.h"
#include "support/TestEnv.h"
#include "support/WebServer.h"

using namespace mira;
namespace fs = std::filesystem;

namespace {

// A stand-in for the real `butler`, pointed at by itch.butler_bin.
// Unlike Legendary/gogdl's one-shot-subprocess fakes, this has to be a
// real (if tiny) JSON-RPC server, not just a script that prints canned
// text -- Butlerd.cpp's whole job is a live daemon connection (spawn,
// read the listen-notification off a mix of log noise, connect a TCP
// socket, Meta.Authenticate, then read a response back off a stream that
// may carry unrelated notifications first), and that's exactly the code
// this pins as a regression the same way epic_test.cpp's fake legendary
// pins ParseJsonTail. Written in Python (itself confirmed present on
// this dev machine via gogdl's own shebang) since a real socket server
// isn't practical in /bin/sh.
void WriteFakeButler(const fs::path& path) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path);
  out << R"PY(#!/usr/bin/env python3
import json, os, socket, sys, threading

# DetectButler's own VersionOf() runs "<path> --version" directly (not
# through "daemon") to probe the binary -- has to actually answer that and
# exit, or it hangs forever in the socket-server loop below instead.
if len(sys.argv) > 1 and sys.argv[1] == "--version":
    print("butler version 15.31.0")
    sys.exit(0)

srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.bind(("127.0.0.1", 0))
srv.listen(1)
port = srv.getsockname()[1]
secret = "test-secret"

print(json.dumps({"type": "log", "message": "butlerd: creating new DB", "time": 0}), flush=True)
print(json.dumps({"type": "butlerd/listen-notification", "secret": secret,
                  "tcp": {"address": "127.0.0.1:%d" % port}}), flush=True)

srv.settimeout(5)  # a client that never connects fails the test instead of hanging it
conn, _ = srv.accept()
buf = b""
f = conn.makefile("rwb")
locations = {}
queued = {}
while True:
    line = f.readline()
    if not line:
        break
    req = json.loads(line)
    method = req.get("method")
    rid = req.get("id")
    if method == "Meta.Authenticate":
        if req["params"].get("secret") != secret:
            f.write((json.dumps({"jsonrpc": "2.0", "id": rid,
                                 "error": {"message": "bad secret"}}) + "\n").encode())
        else:
            f.write((json.dumps({"jsonrpc": "2.0", "id": rid, "result": {}}) + "\n").encode())
    elif method == "Test.WithNotificationFirst":
        # A notification (no "id") pushed before the real response -- the
        # client must skip it, not mistake it for the answer to this call.
        f.write((json.dumps({"jsonrpc": "2.0", "method": "Progress", "params": {}}) + "\n").encode())
        f.write((json.dumps({"jsonrpc": "2.0", "id": rid, "result": {"ok": True}}) + "\n").encode())
    elif method == "Fetch.ProfileOwnedKeys":
        f.write((json.dumps({"jsonrpc": "2.0", "id": rid, "result": {"items": [
            {"game": {"id": 42, "title": "A Fetched Game"}}
        ]}}) + "\n").encode())
    elif method == "Profile.LoginWithAPIKey":
        if req["params"].get("apiKey") == "bad-key":
            f.write((json.dumps({"jsonrpc": "2.0", "id": rid,
                                 "error": {"message": "invalid API key"}}) + "\n").encode())
        else:
            f.write((json.dumps({"jsonrpc": "2.0", "id": rid,
                                 "result": {"profile": {"id": 7}}}) + "\n").encode())
    elif method == "Fetch.Caves":
        # Installed games. mirad keeps one butlerd for the whole process, so
        # whichever test started this one, the list is in the shared test dir.
        shared = os.path.dirname(os.path.dirname(sys.argv[0]))
        with open(os.path.join(shared, "itch-caves.json")) as caves:
            items = json.load(caves)
        # Two caves a page, so a list of more comes with a cursor.
        start = int(req["params"].get("cursor", 0))
        result = {"items": items[start:start + 2]}
        if start + 2 < len(items):
            result["nextCursor"] = str(start + 2)
        f.write((json.dumps({"jsonrpc": "2.0", "id": rid, "result": result}) + "\n").encode())
    elif method == "Install.Locations.Add":
        # butler saves a location over the one with the same id.
        locations[req["params"]["id"]] = req["params"]["path"]
        f.write((json.dumps({"jsonrpc": "2.0", "id": rid, "result": {}}) + "\n").encode())
    elif method == "Fetch.GameUploads":
        # A game's builds: those the test wrote for it, else one Linux build on itch.io.
        shared = os.path.dirname(os.path.dirname(sys.argv[0]))
        path = os.path.join(shared, "itch-uploads.json")
        listed = json.load(open(path)) if os.path.exists(path) else {}
        uploads = listed.get(str(req["params"]["gameId"]), [
            {"id": 900, "storage": "hosted", "type": "default", "displayName": "Game",
             "filename": "game.zip", "platforms": {"linux": "all"}}])
        f.write((json.dumps({"jsonrpc": "2.0", "id": rid, "result": {"uploads": uploads}}) + "\n").encode())
    elif method == "Fetch.Game":
        f.write((json.dumps({"jsonrpc": "2.0", "id": rid, "result": {
            "game": {"id": req["params"]["gameId"], "title": "Game %d" % req["params"]["gameId"]}}}) + "\n").encode())
    elif method == "Install.Queue":
        game = req["params"]["game"]
        # Which build Mira asked for, for the test to read.
        shared = os.path.dirname(os.path.dirname(sys.argv[0]))
        with open(os.path.join(shared, "itch-queued-upload"), "w") as out:
            out.write(str(req["params"].get("upload", {}).get("id", "")))
        with open(os.path.join(shared, "itch-queued-cave"), "w") as out:
            out.write(req["params"].get("caveId", ""))
        queued["install-%d" % game["id"]] = (locations[req["params"]["installLocationId"]], game)
        f.write((json.dumps({"jsonrpc": "2.0", "id": rid, "result": {
            "id": "install-%d" % game["id"], "stagingFolder": "/nonexistent/staging"}}) + "\n").encode())
    elif method == "Install.Perform":
        # Like butler: the game's folder is named by its URL's slug, else "game-<id>", inside
        # the location; the install becomes a cave.
        # One from before a restart is known only by its staging folder, <location>/downloads/<id>.
        staging = req["params"]["stagingFolder"]
        left = (os.path.dirname(os.path.dirname(staging)), {"id": int(req["params"]["id"].split("-")[1])})
        location, game = queued.pop(req["params"]["id"], left)
        folder = os.path.join(location, "game-%d" % game["id"])
        os.makedirs(folder, exist_ok=True)
        exe = os.path.join(folder, "Game.x86_64")
        open(exe, "w").close()
        os.chmod(exe, 0o755)
        shared = os.path.dirname(os.path.dirname(sys.argv[0]))
        with open(os.path.join(shared, "itch-caves.json")) as caves:
            items = json.load(caves)
        items.append({"id": "cave-%d" % game["id"],
                      "game": {"id": game["id"], "title": "Game %d" % game["id"]},
                      "installInfo": {"installFolder": folder},
                      "upload": {"platforms": {"linux": "all"}}})
        with open(os.path.join(shared, "itch-caves.json"), "w") as caves:
            json.dump(items, caves)
        f.write((json.dumps({"jsonrpc": "2.0", "id": rid, "result": {}}) + "\n").encode())
    elif method == "CheckUpdate":
        # The updates the test wrote, as butler reports them.
        shared = os.path.dirname(os.path.dirname(sys.argv[0]))
        path = os.path.join(shared, "itch-updates.json")
        updates = json.load(open(path)) if os.path.exists(path) else []
        f.write((json.dumps({"jsonrpc": "2.0", "id": rid, "result": {"updates": updates}}) + "\n").encode())
    else:
        f.write((json.dumps({"jsonrpc": "2.0", "id": rid, "result": {}}) + "\n").encode())
    f.flush()
)PY";
  out.close();
  fs::permissions(path, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec);
}

struct Fixture : test::TestEnv {
  explicit Fixture(const char* name) : TestEnv(name) {}

  void UseFakeButler() {
    const fs::path bin = dir / "butler";
    WriteFakeButler(bin);
    REQUIRE(config.Set("itch.butler_bin", bin.string()));
  }
};

}  // namespace

TEST_CASE("ParseCollectionLink reads the id from each link form") {
  CHECK(itch::ParseCollectionLink("https://itch.io/c/8213205/ex03s-collection") == 8213205);
  CHECK(itch::ParseCollectionLink("itch.io/c/8213205") == 8213205);
  CHECK(itch::ParseCollectionLink(" 8213205 ") == 8213205);
  CHECK_FALSE(itch::ParseCollectionLink("https://noelcody.itch.io/moss-moss"));
  CHECK_FALSE(itch::ParseCollectionLink(""));
}

TEST_CASE(
    "itch.io: butler is detected, called and logged in to, and its installed games imported") {
  Fixture fixture("itch-import");
  fixture.UseFakeButler();

  const runner::ToolStatus status = itch::DetectButler(fixture.config);
  CHECK(status.installed);
  CHECK(status.source == "override");

  // A call connects, authenticates the transport and returns a real result.
  const Result<nlohmann::json> owned =
      itch::Call(fixture.config, "Fetch.ProfileOwnedKeys", {{"fresh", true}});
  REQUIRE(owned);
  REQUIRE(owned->contains("items"));
  REQUIRE((*owned)["items"].size() == 1);
  CHECK((*owned)["items"][0]["game"]["title"] == "A Fetched Game");

  // A notification pushed ahead of the real response is skipped.
  const Result<nlohmann::json> notified =
      itch::Call(fixture.config, "Test.WithNotificationFirst", {});
  REQUIRE(notified);
  CHECK(notified->value("ok", false));

  // The key is stored only once butlerd accepts it.
  REQUIRE_FALSE(itch::Login(fixture.config, "bad-key"));
  CHECK_FALSE(fs::exists(itch::ApiKeyFile(fixture.config)));

  const fs::path moss = fixture.dir / "installs" / "moss-moss";
  const fs::path ripples = fixture.dir / "installs" / "ripples";
  test::Touch(moss / "MossMoss.x86_64", "", /*executable=*/true);
  test::Touch(ripples / "Ripples.exe");
  const auto cave = [](int id, const char* title, const fs::path& folder, const char* platform) {
    return nlohmann::json{{"id", "cave-" + std::to_string(id)},
                          {"game", {{"id", id}, {"title", title}}},
                          {"installInfo", {{"installFolder", folder.string()}}},
                          {"upload", {{"platforms", {{platform, "all"}}}}}};
  };
  test::Touch(fixture.dir.parent_path() / "itch-caves.json",
              nlohmann::json::array(
                  {cave(101, "Moss Moss", moss, "linux"), cave(202, "Ripples", ripples, "windows")})
                  .dump());

  itch::ItchImporter importer(fixture.config, fixture.games, fixture.events);
  CHECK_FALSE(importer.Import());  // not signed in yet
  REQUIRE(itch::Login(fixture.config, "good-key"));
  CHECK(itch::Status(fixture.config).authenticated);

  const auto first = importer.Import();
  REQUIRE(first);
  CHECK(first->added == 2);
  const auto native = fixture.games.Find("itch-101");
  REQUIRE(native);
  CHECK(native->platform == model::Platform::Native);
  CHECK(native->exe_path == "MossMoss.x86_64");
  CHECK(native->status == model::GameStatus::Ready);
  const auto windows = fixture.games.Find("itch-202");
  REQUIRE(windows);
  CHECK(windows->platform == model::Platform::Windows);
  CHECK(windows->exe_path == "Ripples.exe");
  CHECK(windows->data_dir == (fixture.dir / "prefixes" / "ripples").string());

  test::Touch(ripples / "bin" / "Launcher.exe");
  REQUIRE(fixture.games.Update("itch-202",
                               [](model::Game& game) { game.exe_path = "bin/Launcher.exe"; }));
  const auto second = importer.Import();
  REQUIRE(second);
  CHECK(second->updated == 0);  // the exe picked by hand stays
  CHECK(fixture.games.Find("itch-202")->exe_path == "bin/Launcher.exe");
  // One gone from disk is looked for again.
  fs::remove(ripples / "bin" / "Launcher.exe");
  REQUIRE(importer.Import());
  CHECK(fixture.games.Find("itch-202")->exe_path == "Ripples.exe");

  // A second install of a game lands on a row of its own, and the first keeps its row; a list of
  // more than a page is read whole.
  const fs::path moss_copy = fixture.dir / "installs" / "moss-copy";
  test::Touch(moss_copy / "MossMoss.x86_64", "", /*executable=*/true);
  auto copy = cave(101, "Moss Moss", moss_copy, "linux");
  copy["id"] = "cave-copy";
  test::Touch(fixture.dir.parent_path() / "itch-caves.json",
              nlohmann::json::array({cave(101, "Moss Moss", moss, "linux"),
                                     cave(202, "Ripples", ripples, "windows"), copy})
                  .dump());
  REQUIRE(importer.Import());
  CHECK(fixture.games.Find("itch-101")->install_path == moss.string());
  const auto extra = fixture.games.Find("itch-101-cave-copy");
  REQUIRE(extra);
  CHECK(extra->install_path == moss_copy.string());

  // Listed in another order, each install keeps the row at its folder.
  test::Touch(fixture.dir.parent_path() / "itch-caves.json",
              nlohmann::json::array({copy, cave(202, "Ripples", ripples, "windows"),
                                     cave(101, "Moss Moss", moss, "linux")})
                  .dump());
  REQUIRE(importer.Import());
  CHECK(fixture.games.Find("itch-101")->install_path == moss.string());
  CHECK(fixture.games.Find("itch-101-cave-copy")->install_path == moss_copy.string());

  // With the first install gone, the second keeps its own row.
  test::Touch(fixture.dir.parent_path() / "itch-caves.json",
              nlohmann::json::array({cave(202, "Ripples", ripples, "windows"), copy}).dump());
  REQUIRE(importer.Import());
  CHECK(fixture.games.Find("itch-101-cave-copy")->install_path == moss_copy.string());
  const auto plain = fixture.games.Find("itch-101");
  CHECK((!plain || plain->install_path == moss.string()));
}

TEST_CASE("An itch.io install goes into the store folder, or a folder named by its ID") {
  Fixture fixture("itch-install");
  fixture.UseFakeButler();
  test::Touch(fixture.dir.parent_path() / "itch-caves.json", "[]");
  REQUIRE(itch::Login(fixture.config, "good-key"));
  const fs::path root = fixture.config.GetPath("itch.install_root");
  downloads::Queue queue(fixture.config, fixture.games, fixture.events);

  REQUIRE(itch::InstallTitle(fixture.config, fixture.games, fixture.events, queue, "55"));
  const auto by_title = fixture.games.Find("itch-55");
  REQUIRE(by_title);
  CHECK(fs::path(by_title->install_path).parent_path() == root);

  REQUIRE(fixture.config.Set("install.folder_naming", "id"));
  REQUIRE(itch::InstallTitle(fixture.config, fixture.games, fixture.events, queue, "56"));
  const auto by_id = fixture.games.Find("itch-56");
  REQUIRE(by_id);
  CHECK(fs::path(by_id->install_path).parent_path() == root / "56");

  // Listing the store's games checks butler's for updates, which marks the game with the new
  // build's name until it's up to date.
  test::Touch(
      fixture.dir.parent_path() / "itch-updates.json",
      R"([{"caveId": "cave-55", "choices": [{"upload": {"displayName": "Celeste 1.4"}}]}])");
  library::CatalogCache catalogs;
  Lane checks("checks", 1);
  REQUIRE(catalogs.List(fixture.config, fixture.games, fixture.events, checks, "itch", false));
  checks.WaitIdle();
  CHECK(fixture.games.Find("itch-55")->store_update == "Celeste 1.4");
  CHECK(fixture.games.Find("itch-56")->store_update.empty());
  itch::ItchImporter importer(fixture.config, fixture.games, fixture.events);

  // Updating goes over butler's own copy.
  REQUIRE(itch::InstallTitle(fixture.config, fixture.games, fixture.events, queue, "55"));
  CHECK(files::ReadFile(fixture.dir.parent_path() / "itch-queued-cave") == "cave-55");
  fs::remove(fixture.dir.parent_path() / "itch-updates.json");
  REQUIRE(importer.Import());
  CHECK(fixture.games.Find("itch-55")->store_update.empty());

  // One cut short by mirad's end goes on from its staging folder instead of being queued anew.
  const fs::path staging = root / "downloads" / "install-57";
  fs::create_directories(staging);
  const nlohmann::json note = {
      {"57", {{"upload", 900}, {"cave", ""}, {"id", "install-57"}, {"staging", staging.string()}}}};
  REQUIRE(fixture.games.SetSecret("itch.installing", note.dump()));
  fs::remove(fixture.dir.parent_path() / "itch-queued-upload");
  REQUIRE(itch::InstallTitle(fixture.config, fixture.games, fixture.events, queue, "57"));
  CHECK(fixture.games.Find("itch-57"));
  CHECK_FALSE(fs::exists(fixture.dir.parent_path() / "itch-queued-upload"));
  CHECK(fixture.games.Secret("itch.installing") == "{}");
}

TEST_CASE("The itch.io build that installs is the game for this system, from itch.io first") {
  const auto upload = [](std::int64_t id, const char* storage, const char* name,
                         nlohmann::json platforms, const char* type = "default") {
    return nlohmann::json{{"id", id},
                          {"storage", storage},
                          {"type", type},
                          {"displayName", name},
                          {"filename", "file.zip"},
                          {"platforms", platforms}};
  };
  const nlohmann::json linux = {{"linux", "all"}};
  const nlohmann::json windows = {{"windows", "all"}};
  const nlohmann::json both = {{"linux", "all"}, {"windows", "all"}};
  const auto plan = [](nlohmann::json uploads) {
    return itch::PlanInstall(itch::ParseUploads(uploads));
  };

  // A Linux build, on itch.io or elsewhere, beats a Windows one; a patch, a
  // translation and a soundtrack are never the game.
  auto chosen = plan({upload(1, "external", "Celeste - PC (Pixeldrain)", both),
                      upload(2, "hosted", "Celeste - Update patch (1.0 to 1.1)", both),
                      upload(3, "hosted", "Celeste - French translation", both),
                      upload(4, "hosted", "Celeste OST", both, "soundtrack"),
                      upload(5, "hosted", "Celeste - Windows", windows),
                      upload(6, "hosted", "Celeste - Linux", linux)});
  REQUIRE(chosen.hosted);
  CHECK(chosen.hosted->id == 6);
  CHECK(chosen.for_linux);
  chosen =
      plan({upload(1, "external", "Celeste - PC", linux), upload(5, "hosted", "Win", windows)});
  CHECK_FALSE(chosen.hosted);
  CHECK(chosen.external.size() == 1);
  CHECK(chosen.for_linux);

  // The full game before its demo; an HTML game when that's all there is.
  auto demo = upload(7, "hosted", "Celeste demo", linux);
  demo["demo"] = true;
  chosen = plan({demo, upload(8, "hosted", "Celeste", linux)});
  CHECK(chosen.hosted->id == 8);
  chosen = plan({upload(9, "hosted", "Play in browser", nlohmann::json::object(), "html")});
  REQUIRE(chosen.hosted);
  CHECK(chosen.hosted->id == 9);

  // Only on other sites: every mirror of the system's build, in itch.io's order.
  chosen = plan({upload(10, "external", "Balatro - PC (MEGA)", windows),
                 upload(11, "hosted", "Balatro - patch", both),
                 upload(12, "external", "Balatro - Mac", {{"osx", "all"}}),
                 upload(13, "external", "Balatro - PC (Pixeldrain)", windows)});
  CHECK_FALSE(chosen.hosted);
  REQUIRE(chosen.external.size() == 2);
  CHECK(chosen.external[0].id == 10);
  CHECK(chosen.external[1].id == 13);
  CHECK(plan({upload(12, "external", "Mac", {{"osx", "all"}})}).external.empty());

  // A name like an update is still the game when it's the only build.
  chosen = plan({upload(20, "hosted", "Game-Update-Linux", linux)});
  REQUIRE(chosen.hosted);
  CHECK(chosen.hosted->id == 20);
}

TEST_CASE("An itch.io game hosted on other sites installs each of its builds") {
  Fixture fixture("itch-external");
  if (!test::Has(runner::FindOnPath("aria2c").has_value(), "aria2c")) return;
  if (!test::Has(runner::FindOnPath("7z").has_value(), "7z")) return;
  fixture.UseFakeButler();
  test::Touch(fixture.dir.parent_path() / "itch-caves.json", "[]");
  REQUIRE(itch::Login(fixture.config, "good-key"));

  const fs::path src = fixture.dir / "src";
  test::Touch(src / "Hollow Knight" / "hollow_knight.x86_64", "", /*executable=*/true);
  Command pack;
  pack.argv = {"7z", "a", (src / "game.zip").string(), (src / "Hollow Knight").string()};
  REQUIRE(runner::RunAndWait(pack)->exit_code == 0);

  // itch.io's API sends a build's download to its site.
  test::WebServer server;
  std::string base;
  server.routes.Get(R"(/uploads/(\d+)/download)",
                    [&](const httplib::Request& req, httplib::Response& res) {
                      if (req.get_header_value("Authorization") != "Bearer good-key")
                        return void(res.status = 401);
                      res.set_redirect(base + "/game.zip");
                    });
  server.routes.Get("/game.zip", [&](const httplib::Request&, httplib::Response& res) {
    res.set_content(*files::ReadFile(src / "game.zip"), "application/zip");
  });
  base = server.Start();
  const test::EnvVar api("MIRA_ITCH_API_URL", base.c_str());

  const auto upload = [](std::int64_t id, const char* storage, const char* name,
                         const char* host = "example.com") {
    return nlohmann::json{{"id", id},
                          {"storage", storage},
                          {"host", host},
                          {"type", "default"},
                          {"displayName", name},
                          {"filename", "file"},
                          {"updatedAt", "2026-10-01T00:00:00Z"},
                          {"platforms", {{"linux", "all"}, {"windows", "all"}}}};
  };
  test::Touch(fixture.dir.parent_path() / "itch-uploads.json",
              nlohmann::json{{"77",
                              {upload(70, "hosted", "Hollow Knight - Update patch"),
                               upload(71, "external", "Hollow Knight - PC (MEGA)"),
                               upload(72, "external", "Hollow Knight - PC (Pixeldrain)")}},
                             {"42", {upload(81, "external", "Celeste - PC", "www.pixeldrain.com")}}}
                  .dump());

  // Before installing, its title in the store's list names the site it comes from.
  const auto listed = itch::ItchSource().Catalog(fixture.config, fixture.games);
  REQUIRE(listed);
  const auto owned = std::ranges::find(*listed, "42", &library::CatalogEntry::ref);
  REQUIRE(owned != listed->end());
  CHECK(owned->host == "Pixeldrain");
  // So does the install's description.
  const auto described = itch::DescribeInstall(fixture.config, "77");
  REQUIRE(described);
  CHECK((*described)["from"] == "elsewhere");
  CHECK((*described)["builds"].size() == 2);
  CHECK((*described)["builds"][1]["site"] == "example.com");
  fs::remove(fixture.dir.parent_path() / "itch-queued-upload");
  downloads::Queue queue(fixture.config, fixture.games, fixture.events);
  queue.Start();
  REQUIRE(itch::InstallTitle(fixture.config, fixture.games, fixture.events, queue, "77"));
  const auto game = fixture.games.Find("itch-77");
  REQUIRE(game);
  CHECK(game->source == "itch");
  CHECK(fs::path(game->install_path).parent_path() == fixture.config.GetPath("itch.install_root"));
  CHECK(game->exe_path == "hollow_knight.x86_64");
  CHECK(game->platform == model::Platform::Native);
  CHECK(game->status == model::GameStatus::Ready);
  CHECK(game->created_at > 0);  // sorts as just added
  // Never through butler, so not its patch either.
  CHECK_FALSE(fs::exists(fixture.dir.parent_path() / "itch-queued-upload"));

  // butler doesn't list it, and an import keeps it.
  itch::ItchImporter importer(fixture.config, fixture.games, fixture.events);
  const auto imported = importer.Import();
  REQUIRE(imported);
  CHECK(imported->listed.contains("itch-77"));
  CHECK(fixture.games.Find("itch-77")->install_path == game->install_path);

  // A game with a build on itch.io goes to butler with the build Mira chose.
  test::Touch(fixture.dir.parent_path() / "itch-uploads.json",
              nlohmann::json{{"78",
                              {upload(80, "external", "Celeste - PC (MEGA)"),
                               upload(81, "hosted", "Celeste - Linux")}}}
                  .dump());
  REQUIRE(itch::InstallTitle(fixture.config, fixture.games, fixture.events, queue, "78"));
  CHECK(files::ReadFile(fixture.dir.parent_path() / "itch-queued-upload") == "81");

  // A page edited without a new file (its dates changed) isn't an update.
  const auto write_uploads = [&](const char* date) {
    auto newer = [&](std::int64_t id, const char* storage, const char* name) {
      auto out = upload(id, storage, name);
      out["updatedAt"] = date;
      return out;
    };
    test::Touch(fixture.dir.parent_path() / "itch-uploads.json",
                nlohmann::json{{"77",
                                {newer(70, "hosted", "Hollow Knight - Update patch"),
                                 newer(71, "external", "Hollow Knight 1.5 - PC (MEGA)"),
                                 newer(72, "external", "Hollow Knight 1.5 - PC (Pixeldrain)")}}}
                    .dump());
  };
  write_uploads("2026-11-01T00:00:00Z");
  REQUIRE(importer.Import());
  CHECK(fixture.games.Find("itch-77")->store_update.empty());

  // A new file is, by the build's name; updating puts it over the old folder.
  test::Touch(src / "Hollow Knight" / "new_area.pak", std::string(4096, 'x'));
  fs::remove(src / "game.zip");
  REQUIRE(runner::RunAndWait(pack)->exit_code == 0);
  write_uploads("2026-12-01T00:00:00Z");
  REQUIRE(importer.Import());
  CHECK(fixture.games.Find("itch-77")->store_update == "Hollow Knight 1.5 - PC (MEGA)");
  REQUIRE(itch::InstallTitle(fixture.config, fixture.games, fixture.events, queue, "77"));
  const auto updated = fixture.games.Find("itch-77");
  CHECK(updated->install_path == game->install_path);
  CHECK(fs::exists(fs::path(game->install_path) / "new_area.pak"));
  CHECK(fs::exists(fs::path(game->install_path) / "hollow_knight.x86_64"));
  CHECK(updated->store_update.empty());
  REQUIRE(importer.Import());
  CHECK(fixture.games.Find("itch-77")->store_update.empty());

  // butler has no copy to uninstall, so Mira deletes the folder itself.
  const auto installed = fixture.games.Find("itch-77");
  REQUIRE(library::DeleteGameFiles(fixture.config, *installed, fixture.games.All()));
  CHECK_FALSE(fs::exists(installed->install_path));
}
