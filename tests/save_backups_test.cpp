#include <doctest.h>
#include <httplib.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <json.hpp>
#include <string>

#include "core/Files.h"
#include "core/Paths.h"
#include "library/WinePrefix.h"
#include "saves/Backups.h"
#include "saves/Resolve.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
using nlohmann::json;
using test::GetJson;
namespace fs = std::filesystem;

namespace {

constexpr const char* kManifest = R"yaml(---
"Saver":
  files:
    "<base>/saves/*.sav":
      tags:
        - save
)yaml";

std::size_t Count(test::LiveServer& server, std::string_view type) {
  return static_cast<std::size_t>(std::ranges::count_if(
      server.events().Since(0), [&](const model::Event& event) { return event.type == type; }));
}

// A native game whose saves are <base>/saves/*.sav, listed as "Saver".
struct SaverGame {
  test::LiveServer& server;
  httplib::Client client;
  fs::path folder;

  explicit SaverGame(test::LiveServer& live) : server(live), client(live.Client()) {
    const fs::path dir = server.config().File().parent_path();
    test::Touch(dir / "endpoints" / "save-locations.yaml", kManifest);
    REQUIRE(test::AwaitJob(client, client.Post("/v1/saves/manifest/update"))["state"] ==
            "finished");
    folder = dir / "games" / "saver";
    test::Touch(folder / "run.sh", "#!/bin/sh\n", /*executable=*/true);
    Add();
  }

  void Add(const json& overrides = json::object()) {
    model::Game game;
    game.id = "saver";
    game.name = "Saver";
    game.source = "manual";
    game.platform = model::Platform::Native;
    game.status = model::GameStatus::Ready;
    game.install_path = folder.string();
    game.exe_path = "run.sh";
    game.overrides = overrides;
    REQUIRE(server.games().Upsert(game).has_value());
  }

  // Launches it and waits for it to exit.
  void Play() {
    const auto exits = [&] {
      return std::ranges::count_if(server.events().Since(0), [](const model::Event& event) {
        return event.type == "game.state" && event.payload.value("state", "") == "exited";
      });
    };
    const auto before = exits();
    REQUIRE(client.Post("/v1/games/saver/launch")->status < 300);
    REQUIRE(test::WaitUntil([&] { return exits() > before; }));
  }

  json Saves() { return GetJson(client, "/v1/games/saver/saves"); }

  json BackUp() { return test::AwaitJob(client, client.Post("/v1/games/saver/saves/backup")); }
};

}  // namespace

TEST_CASE("Saves are backed up after play, once per change, keeping mtimes and sharing copies") {
  test::LiveServer server(test::TempDir("saves-backup"));
  SaverGame saver(server);
  const fs::path backups = saves::GameBackups(server.config(), "saver");
  REQUIRE(backups.parent_path() == fs::path(server.config().GetString("saves.backup_root")));

  test::Touch(saver.folder / "saves/slot1.sav", "one");
  test::Touch(saver.folder / "saves/slot2.sav", "two");
  const auto written =
      fs::last_write_time(saver.folder / "saves/slot1.sav") - std::chrono::hours(5);
  fs::last_write_time(saver.folder / "saves/slot1.sav", written);
  CHECK(saver.Saves()["status"] == "ready");

  saver.Play();
  REQUIRE(test::WaitUntil([&] { return Count(server, "game.saves_changed") == 1; }));
  json saves = saver.Saves();
  CHECK(saves["status"] == "kept");
  REQUIRE(saves["snapshots"].size() == 1);
  // Taken as the game first launched; the session itself changed nothing.
  const json first = saves["snapshots"][0];
  CHECK(first["reason"] == "first");
  CHECK(first["files"] == 2);
  CHECK(first["bytes"] == 6);
  const fs::path copy = backups / first["id"].get<std::string>() / "files/install/saves/slot1.sav";
  CHECK(files::ReadFile(copy) == "one");
  CHECK(fs::last_write_time(copy) == written);

  // A session that changed nothing adds no snapshot; one that changed a file does, sharing the
  // unchanged file's copy.
  saver.Play();
  test::Touch(saver.folder / "saves/slot2.sav", "two!");
  saver.Play();
  REQUIRE(test::WaitUntil([&] { return Count(server, "game.saves_changed") == 2; }));
  server.services().saves.WaitIdle();
  saves = saver.Saves();
  REQUIRE(saves["snapshots"].size() == 2);
  const std::string second = saves["snapshots"][0]["id"];
  CHECK(saves["snapshots"][0]["reason"] == "after_play");
  CHECK(saves["snapshots"][1]["id"] == first["id"]);
  CHECK(fs::equivalent(copy, backups / second / "files/install/saves/slot1.sav"));
  CHECK_FALSE(
      fs::equivalent(backups / first["id"].get<std::string>() / "files/install/saves/slot2.sav",
                     backups / second / "files/install/saves/slot2.sav"));
  // The file both snapshots hard-link is counted once.
  CHECK(saves::BackupBytes(backups) == paths::TreeBytes(backups / first["id"].get<std::string>()) +
                                           paths::TreeBytes(backups / second) -
                                           fs::file_size(copy));

  // By hand: unchanged takes none; the newest saves.keep are kept.
  json job = saver.BackUp();
  REQUIRE(job["state"] == "finished");
  CHECK(job["result"]["taken"] == false);
  CHECK(job["result"]["snapshot"]["id"] == second);
  REQUIRE(server.MutableConfig().Set("saves.keep", 2).has_value());
  test::Touch(saver.folder / "saves/slot3.sav", "three");
  fs::create_directories(backups / "20200101T000000Z.partial/files");  // a backup cut short
  job = saver.BackUp();
  REQUIRE(job["state"] == "finished");
  CHECK(job["result"]["taken"] == true);
  CHECK(job["result"]["snapshot"]["reason"] == "manual");
  CHECK(job["result"]["snapshot"]["files"] == 3);
  saves = saver.Saves();
  REQUIRE(saves["snapshots"].size() == 2);
  CHECK(saves["snapshots"][1]["id"] == second);
  CHECK_FALSE(fs::exists(backups / first["id"].get<std::string>()));
  CHECK_FALSE(fs::exists(backups / "20200101T000000Z.partial"));
}

TEST_CASE(
    "Saves too big to back up fail with a fix, and an after-play failure is kept until fixed") {
  test::LiveServer server(test::TempDir("saves-too-large"));
  SaverGame saver(server);
  saver.Add({{"saves.max_mb", 1}});
  test::Touch(saver.folder / "saves/big.sav", std::string((1 << 20) + 1, 'x'));

  const json job = saver.BackUp();
  REQUIRE(job["state"] == "failed");
  CHECK(job["error"]["code"] == "saves_too_large");
  CHECK(job["error"]["fix"] == json{{"kind", "game"}, {"target", "saver"}, {"step", "saves"}});

  saver.Play();
  REQUIRE(test::WaitUntil([&] { return Count(server, "game.saves_changed") == 1; }));
  json saves = saver.Saves();
  CHECK(saves["snapshots"].empty());
  CHECK(saves["last_error"]["code"] == "saves_too_large");

  test::Touch(saver.folder / "saves/big.sav", "small now");
  saver.Play();
  REQUIRE(test::WaitUntil([&] { return Count(server, "game.saves_changed") == 3; }));
  saves = saver.Saves();
  CHECK(saves["snapshots"].size() == 1);
  CHECK_FALSE(saves.contains("last_error"));
  CHECK(saver.client.Post("/v1/games/nope/saves/backup")->status == 404);
}

TEST_CASE("Backups go to the default Mira folder unless a backup folder is set, and all are kept") {
  test::LiveServer server(test::TempDir("saves-root"));
  const fs::path dir = server.config().File().parent_path();
  SaverGame saver(server);
  test::Touch(saver.folder / "saves/slot1.sav", "one");
  REQUIRE(server.MutableConfig().Set("saves.backup_root", "").has_value());
  REQUIRE(
      server.MutableConfig()
          .Set("mira_folders", json::array({(dir / "first").string(), (dir / "second").string()}))
          .has_value());
  REQUIRE(saver.BackUp()["state"] == "finished");
  CHECK(fs::is_directory(dir / "first/saves/saver"));
  REQUIRE(server.MutableConfig().Set("default_mira_folder", (dir / "second").string()).has_value());
  test::Touch(saver.folder / "saves/slot1.sav", "two");
  REQUIRE(saver.BackUp()["state"] == "finished");
  CHECK(fs::is_directory(dir / "second/saves/saver"));
  // The one made in the first folder is still listed, and restores from where it is.
  const json listed = saver.Saves()["snapshots"];
  REQUIRE(listed.size() == 2);
  const std::string older = listed[1]["id"];
  const json restored = test::AwaitJob(
      saver.client, saver.client.Post("/v1/games/saver/saves/restore",
                                      json{{"snapshot", older}}.dump(), "application/json"));
  CHECK(restored["state"] == "finished");
  CHECK(files::ReadFile(saver.folder / "saves/slot1.sav") == "one");

  REQUIRE(
      server.MutableConfig().Set("saves.backup_root", (dir / "elsewhere").string()).has_value());
  test::Touch(saver.folder / "saves/slot1.sav", "one more");
  REQUIRE(saver.BackUp()["state"] == "finished");
  CHECK(fs::is_directory(dir / "elsewhere/saver"));
  // Older backups stay where they were made.
  CHECK(fs::is_directory(dir / "first/saves/saver"));
}

TEST_CASE("A pinned backup outlives saves.keep until it's unpinned") {
  test::LiveServer server(test::TempDir("saves-pin"));
  SaverGame saver(server);
  REQUIRE(server.MutableConfig().Set("saves.keep", 1).has_value());
  const auto back_up = [&](const std::string& text) {
    test::Touch(saver.folder / "saves/slot1.sav", text);
    const json job = saver.BackUp();
    REQUIRE(job["state"] == "finished");
    return job["result"]["snapshot"]["id"].get<std::string>();
  };
  const auto pin = [&](const std::string& id, const std::string& body) {
    auto res = saver.client.Patch("/v1/games/saver/saves/" + id, body, "application/json");
    REQUIRE(res);
    return res->status;
  };
  const auto ids = [&] {
    std::vector<std::string> kept;
    const json saves = saver.Saves();
    for (const json& snapshot : saves["snapshots"]) kept.push_back(snapshot["id"]);
    return kept;
  };

  const std::string first = back_up("one");
  CHECK(pin(first, R"({"pinned": true})") == 200);
  CHECK(saver.Saves()["snapshots"][0]["pinned"] == true);
  back_up("two");
  const std::string third = back_up("three");
  CHECK(ids() == std::vector<std::string>{third, first});

  CHECK(pin(first, R"({"pinned": false})") == 200);
  const std::string fourth = back_up("four");
  CHECK(ids() == std::vector<std::string>{fourth});

  // One a later backup lacks files of (its folder gone) stays: the last copy that has them.
  test::Touch(saver.folder / "saves/slot2.sav", "two");
  const std::string full = back_up("five");
  fs::remove(saver.folder / "saves/slot2.sav");
  const std::string partial = back_up("six");
  CHECK(ids() == std::vector<std::string>{partial, full});

  // The clock went back since the newest backup: the next one still counts as newer.
  fs::path newest;
  for (const auto& entry :
       fs::recursive_directory_iterator(fs::path(server.config().GetString("saves.backup_root"))))
    if (entry.path().filename() == partial) newest = entry.path();
  REQUIRE(!newest.empty());
  json doc = json::parse(*files::ReadFile(newest / "snapshot.json"));
  doc["taken_at"] = 32503680000;  // 3000-01-01
  test::Touch(newest / "snapshot.json", doc.dump());
  fs::rename(newest, newest.parent_path() / "30000101T000000Z");
  back_up("seven");
  CHECK(ids() == std::vector<std::string>{"30000101T000000Z-2", full});

  // The oldest pinned with two kept: it stays beside the newest two, uncounted.
  REQUIRE(server.MutableConfig().Set("saves.keep", 2).has_value());
  CHECK(pin(full, R"({"pinned": true})") == 200);
  back_up("eight");
  const std::string ninth = back_up("nine");
  const std::vector<std::string> kept = ids();
  REQUIRE(kept.size() == 3);
  CHECK(kept.front() == ninth);
  CHECK(kept.back() == full);

  CHECK(pin("20200101T000000Z", R"({"pinned": true})") == 404);
  CHECK(pin(fourth, R"({"pinned": "yes"})") == 400);
}

TEST_CASE("A save folder added by path is kept against the game's folder") {
  test::LiveServer server(test::TempDir("saves-extra"));
  SaverGame saver(server);
  test::Touch(saver.folder / "profile/slot.dat", "data");
  const json body = {{"saves.extra_paths", json::array({(saver.folder / "profile").string()})}};
  auto res = saver.client.Patch("/v1/games/saver/config", body.dump(), "application/json");
  REQUIRE(res);
  REQUIRE(res->status == 200);
  CHECK(server.games().Find("saver")->overrides["saves.extra_paths"] ==
        json::array({"<base>/profile"}));

  const json saves = saver.Saves();
  CHECK(saves["folders"] == json{{"install", saver.folder.string()}, {"prefix", ""}});
  const json locations = saves["locations"];
  const auto extra = std::ranges::find(locations, json("<base>/profile"),
                                       [](const json& location) { return location["pattern"]; });
  REQUIRE(extra != locations.end());
  CHECK((*extra)["extra"] == true);
  CHECK((*extra)["files"] == 1);
  CHECK(locations[0]["extra"] == false);

  // One at a time: each edit changes the list as stored, so neither undoes the other.
  const auto folders = [&](const json& change) {
    auto res =
        saver.client.Post("/v1/games/saver/saves/folders", change.dump(), "application/json");
    REQUIRE(res);
    return std::pair(res->status, json::parse(res->body, nullptr, false));
  };
  CHECK(folders({{"add", (saver.folder / "more").string()}}).second["extra_paths"] ==
        json::array({"<base>/profile", "<base>/more"}));
  CHECK(folders({{"add", "/elsewhere/slots"}}).second["extra_paths"] ==
        json::array({"<base>/profile", "<base>/more", "/elsewhere/slots"}));
  CHECK(folders({{"add", (saver.folder / "more").string()}}).second["extra_paths"] ==
        json::array({"<base>/profile", "/elsewhere/slots", "<base>/more"}));
  CHECK(folders({{"remove", "<base>/profile"}}).second["extra_paths"] ==
        json::array({"/elsewhere/slots", "<base>/more"}));
  folders({{"remove", "/elsewhere/slots"}});
  CHECK(folders({{"remove", "<base>/more"}}).second["extra_paths"] == json::array());
  // A picked folder matches only itself, glob characters and all.
  CHECK(folders({{"add", (saver.folder / "Game [GOTY]/Saves?").string()}}).second["extra_paths"] ==
        json::array({"<base>/Game [[]GOTY]/Saves[?]"}));
  folders({{"remove", "<base>/Game [[]GOTY]/Saves[?]"}});
  CHECK_FALSE(server.games().Find("saver")->overrides.contains("saves.extra_paths"));
  // Only some files in a folder: its name escaped, the pattern for their names kept as a pattern.
  test::Touch(saver.folder / "Save [1]/slot1.rvdata2", "one");
  test::Touch(saver.folder / "Save [1]/slot2.rvdata2", "two");
  test::Touch(saver.folder / "Save [1]/Game.ini", "settings");
  CHECK(folders({{"add", (saver.folder / "Save [1]").string()}, {"matching", "*.rvdata2"}})
            .second["extra_paths"] == json::array({"<base>/Save [[]1]/*.rvdata2"}));
  const json typed = saver.Saves()["locations"];
  const auto rvdata = std::ranges::find(typed, json("<base>/Save [[]1]/*.rvdata2"),
                                        [](const json& location) { return location["pattern"]; });
  REQUIRE(rvdata != typed.end());
  CHECK((*rvdata)["files"] == 2);
  folders({{"remove", "<base>/Save [[]1]/*.rvdata2"}});
  CHECK(folders({{"add", "/a"}, {"matching", "../*.sav"}}).first == 400);
  CHECK(folders({{"remove", "/a"}, {"matching", "*.sav"}}).first == 400);
  CHECK(folders({{"add", "/a"}, {"remove", "/b"}}).first == 400);
  CHECK(folders(json::object()).first == 400);
}

TEST_CASE("Saves work is reported while it runs and refuses to overlap") {
  test::LiveServer server(test::TempDir("saves-doing"));
  SaverGame saver(server);
  test::Touch(saver.folder / "saves/slot1.sav", "one");

  REQUIRE(saver.BackUp()["state"] == "finished");
  std::vector<std::string> doing;
  for (const model::Event& event : server.events().Since(0))
    if (event.type == "game.saves_activity" && event.payload.value("id", "") == "saver")
      doing.push_back(event.payload.value("doing", "?"));
  CHECK(doing == std::vector<std::string>{"backing_up", ""});
  CHECK(saver.Saves()["doing"] == "");

  {
    auto claim = server.services().Claim("saver", "saves");
    REQUIRE(claim);
    const json job = saver.BackUp();
    REQUIRE(job["state"] == "failed");
    CHECK(job["error"]["code"] == "saves_busy");
  }
  CHECK(saver.BackUp()["state"] == "finished");
}

TEST_CASE("Removing a game keeps its save backups unless asked to delete them") {
  test::LiveServer server(test::TempDir("saves-removal"));
  SaverGame saver(server);
  const fs::path backups = saves::GameBackups(server.config(), "saver");
  test::Touch(saver.folder / "saves/slot1.sav", "one");
  REQUIRE(saver.BackUp()["state"] == "finished");

  const auto post = [&](const std::string& path) {
    auto res = saver.client.Post(path, R"({"ids": ["saver"]})", "application/json");
    REQUIRE(res);
    return res;
  };
  const json plans = json::parse(post("/v1/games/removal")->body);
  REQUIRE(plans.size() == 1);
  CHECK(plans[0]["saves"] == backups.string());
  const json sizes = test::AwaitJob(saver.client, post("/v1/games/removal/sizes"));
  CHECK(sizes["result"]["saver"]["saves"] == saves::BackupBytes(backups));
  CHECK(sizes["result"]["saver"]["saves"].get<std::uintmax_t>() > 3);

  // Its folder must be in a library folder for purge to delete it.
  REQUIRE(server.MutableConfig()
              .Set("other_folders", json::array({saver.folder.parent_path().string()}))
              .has_value());
  const json purged =
      test::AwaitJob(saver.client, saver.client.Delete("/v1/games/saver?purge=true"));
  INFO(purged.dump());
  REQUIRE(purged["state"] == "finished");
  CHECK_FALSE(fs::exists(saver.folder));
  CHECK(fs::exists(backups));
  saver.Add();  // added back under its id, it finds them
  CHECK(saver.Saves()["snapshots"].size() == 1);

  REQUIRE(saver.client.Delete("/v1/games/saver?delete_saves=true")->status == 200);
  CHECK_FALSE(fs::exists(backups));
}

TEST_CASE(
    "A restore puts back a backup's files and times, waits for the game, and follows its prefix") {
  test::LiveServer server(test::TempDir("saves-restore"));
  const fs::path dir = server.config().File().parent_path();
  SaverGame saver(server);
  const fs::path slot1 = saver.folder / "saves/slot1.sav";
  test::Touch(slot1, "one");
  const auto written = fs::last_write_time(slot1) - std::chrono::hours(5);
  fs::last_write_time(slot1, written);
  json job = saver.BackUp();
  REQUIRE(job["state"] == "finished");
  const std::string kept = job["result"]["snapshot"]["id"];

  const auto restore = [&](const std::string& snapshot) {
    return test::AwaitJob(
        saver.client, saver.client.Post("/v1/games/saver/saves/restore",
                                        json{{"snapshot", snapshot}}.dump(), "application/json"));
  };
  test::Touch(slot1, "one, played on");
  test::Touch(saver.folder / "saves/slot2.sav", "new");
  job = restore(kept);
  REQUIRE(job["state"] == "finished");
  CHECK(job["result"]["restored"] == kept);
  CHECK(job["result"]["files"] == 1);
  CHECK(files::ReadFile(slot1) == "one");
  CHECK(fs::last_write_time(slot1) == written);
  CHECK(fs::exists(saver.folder / "saves/slot2.sav"));  // not in the backup: left alone
  const std::string undo = job["result"]["undo"];
  json saves = saver.Saves();
  REQUIRE(saves["snapshots"].size() == 2);
  CHECK(saves["snapshots"][0]["id"] == undo);
  CHECK(saves["snapshots"][0]["reason"] == "before_restore");

  job = restore(undo);
  REQUIRE(job["state"] == "finished");
  CHECK(files::ReadFile(slot1) == "one, played on");

  // Copies taken before a restore go once older than every kept backup.
  REQUIRE(server.MutableConfig().Set("saves.keep", 1).has_value());
  test::Touch(slot1, "one, played more");
  REQUIRE(saver.BackUp()["state"] == "finished");
  saves = saver.Saves();
  REQUIRE(saves["snapshots"].size() == 1);
  CHECK(saves["snapshots"][0]["reason"] == "manual");

  const std::string last = saves["snapshots"][0]["id"];
  // A backup deleted after the restore found it stops the restore before anything is replaced.
  {
    const auto found = saves::FindSnapshot(saves::GameBackups(server.config(), "saver"), last);
    REQUIRE(found);
    const auto game = server.games().Find("saver");
    REQUIRE(game);
    REQUIRE(saves::DeleteSnapshot(server.config(), "saver", last).has_value());
    test::Touch(slot1, "one, played again");
    const auto restored = saves::RestoreSnapshot(server.config(), *game, *found);
    REQUIRE_FALSE(restored);
    CHECK(restored.error().code == "snapshot_not_found");
    CHECK(files::ReadFile(slot1) == "one, played again");
    test::Touch(slot1, "one, played more");
    REQUIRE(saver.BackUp()["state"] == "finished");
  }
  const std::string last_kept = saver.Saves()["snapshots"][0]["id"];
  CHECK(saver.client
            .Post("/v1/games/saver/saves/restore", R"({"snapshot": "nope"})", "application/json")
            ->status == 404);
  CHECK(
      saver.client
          .Post("/v1/games/saver/saves/restore", R"({"snapshot": "../saver"})", "application/json")
          ->status == 404);
  REQUIRE(saver.client.Delete("/v1/games/saver/saves/" + last_kept)->status == 200);
  CHECK(saver.Saves()["snapshots"].empty());
  CHECK(saver.client.Delete("/v1/games/saver/saves/" + last_kept)->status == 404);
  CHECK(fs::exists(slot1));

  // From a prefix to another, and a native game has none.

  test::Touch(saver.folder / "saves/slot1.sav", "one");
  job = saver.BackUp();
  REQUIRE(job["state"] == "finished");
  const std::string kept_again = job["result"]["snapshot"]["id"];

  // Not while it runs.
  test::Touch(saver.folder / "run.sh",
              "#!/bin/sh\nwhile [ ! -e \"$(dirname \"$0\")/stop\" ]; do sleep 0.05; done\n",
              /*executable=*/true);
  REQUIRE(saver.client.Post("/v1/games/saver/launch")->status < 300);
  REQUIRE(test::WaitUntil([&] { return server.services().supervisor.IsRunning("saver"); }));
  job = test::AwaitJob(
      saver.client, saver.client.Post("/v1/games/saver/saves/restore",
                                      json{{"snapshot", kept_again}}.dump(), "application/json"));
  CHECK(job["error"]["code"] == "game_running");
  test::Touch(saver.folder / "stop");
  REQUIRE(test::WaitUntil([&] { return !server.services().supervisor.IsRunning("saver"); }));

  // A Windows game's saves follow it to another prefix, whose Windows user is Proton's.
  test::Touch(dir / "endpoints" / "save-locations.yaml", R"yaml(---
"Windowed":
  files:
    "<winAppData>/Windowed/*.sav":
      tags:
        - save
)yaml");
  REQUIRE(test::AwaitJob(saver.client, saver.client.Post("/v1/saves/manifest/update"))["state"] ==
          "finished");
  model::Game windowed;
  windowed.id = "windowed";
  windowed.name = "Windowed";
  windowed.source = "manual";
  windowed.platform = model::Platform::Windows;
  windowed.status = model::GameStatus::Ready;
  windowed.install_path = (dir / "games/windowed").string();
  windowed.data_dir = (dir / "prefixes/wine").string();
  fs::create_directories(dir / "prefixes/wine/drive_c");
  test::Touch(library::WindowsUserDir(dir / "prefixes/wine") / "AppData/Roaming/Windowed/a.sav",
              "wine");
  REQUIRE(server.games().Upsert(windowed).has_value());
  job = test::AwaitJob(saver.client, saver.client.Post("/v1/games/windowed/saves/backup"));
  REQUIRE(job["state"] == "finished");
  const std::string wine = job["result"]["snapshot"]["id"];

  windowed.data_dir = (dir / "prefixes/proton").string();
  fs::create_directories(dir / "prefixes/proton/pfx/drive_c/users/steamuser");
  REQUIRE(server.games().Upsert(windowed).has_value());
  job = test::AwaitJob(saver.client,
                       saver.client.Post("/v1/games/windowed/saves/restore",
                                         json{{"snapshot", wine}}.dump(), "application/json"));
  REQUIRE(job["state"] == "finished");
  CHECK(job["result"]["undo"].is_null());  // nothing there to keep
  CHECK(files::ReadFile(dir / "prefixes/proton/pfx/drive_c/users/steamuser/AppData/Roaming/"
                              "Windowed/a.sav") == "wine");

  // A native game has no prefix to put it in.
  windowed.platform = model::Platform::Native;
  windowed.data_dir.clear();
  REQUIRE(server.games().Upsert(windowed).has_value());
  job = test::AwaitJob(saver.client,
                       saver.client.Post("/v1/games/windowed/saves/restore",
                                         json{{"snapshot", wine}}.dump(), "application/json"));
  CHECK(job["error"]["code"] == "saves_unplaceable");

  // A game turned native keeps its prefix's saves in a pinned backup, then loses the prefix.
  test::Touch(dir / "endpoints" / "save-locations.yaml", R"yaml(---
"Ported":
  files:
    "<winAppData>/Ported/*.sav":
      tags:
        - save
)yaml");
  REQUIRE(test::AwaitJob(saver.client, saver.client.Post("/v1/saves/manifest/update"))["state"] ==
          "finished");
  const fs::path prefixes = server.config().GetPath("prefix_root");
  const fs::path ported_folder = dir / "games/ported";
  test::Touch(ported_folder / "Ported.exe", "MZ");
  test::Touch(ported_folder / "ported.x86_64", "#!/bin/sh\n", /*executable=*/true);
  const auto add = [&](const std::string& id, const fs::path& prefix) {
    model::Game game;
    game.id = id;
    game.name = id == "ported" ? "Ported" : "Ported Too";
    game.source = "manual";
    game.platform = model::Platform::Windows;
    game.status = model::GameStatus::Ready;
    game.install_path = ported_folder.string();
    game.exe_path = "Ported.exe";
    game.runner_ref = "wine:system";
    game.data_dir = prefix.string();
    fs::create_directories(prefix / "drive_c");
    REQUIRE(server.games().Upsert(game).has_value());
  };
  add("ported", prefixes / "ported");
  test::Touch(library::WindowsUserDir(prefixes / "ported") / "AppData/Roaming/Ported/slot1.sav",
              "progress");
  // The `nth` delete job of the game to end, as its job.finished or job.failed event.
  const auto ended = [&](const std::string& id, std::size_t nth) -> json {
    std::vector<json> done;
    REQUIRE(test::WaitUntil([&] {
      done.clear();
      for (const model::Event& event : server.events().Since(0))
        if ((event.type == "job.finished" || event.type == "job.failed") &&
            event.payload.value("kind", "") == "delete" && event.payload.value("target", "") == id)
          done.push_back(event.payload);
      return done.size() >= nth;
    }));
    return done[nth - 1];
  };
  const auto pick = [&](const std::string& id, const json& patch) {
    auto res = saver.client.Patch("/v1/games/" + id, patch.dump(), "application/json");
    REQUIRE(res);
    REQUIRE(res->status == 200);
    return json::parse(res->body);
  };

  // Its Linux program picked: native, on the native runner, and the prefix goes after a backup.
  const json turned = pick("ported", {{"exe_path", "ported.x86_64"}, {"drop_prefix", true}});
  CHECK(turned["platform"] == "native");
  CHECK(turned["runner_ref"] == "");
  CHECK(ended("ported", 1)["result"]["dropped"] == true);
  CHECK_FALSE(fs::exists(prefixes / "ported"));
  CHECK(server.games().Find("ported")->data_dir.empty());
  const json snapshots = GetJson(saver.client, "/v1/games/ported/saves")["snapshots"];
  REQUIRE(snapshots.size() == 1);
  CHECK(snapshots[0]["reason"] == "before_native");
  CHECK(snapshots[0]["pinned"] == true);
  CHECK(snapshots[0]["files"] == 1);

  // Without drop_prefix, or sharing its prefix with another game, the prefix stays.
  add("ported", prefixes / "shared");
  add("ported-too", prefixes / "shared");
  pick("ported", {{"exe_path", "ported.x86_64"}, {"drop_prefix", true}});
  CHECK(ended("ported", 2)["error"]["code"] == "shared_prefix");
  CHECK(fs::is_directory(prefixes / "shared"));
  add("ported-too", prefixes / "own");
  CHECK(pick("ported-too", {{"exe_path", "ported.x86_64"}})["platform"] == "native");
  CHECK(fs::is_directory(prefixes / "own"));
  CHECK(server.games().Find("ported-too")->data_dir == (prefixes / "own").string());

  // Deleting a game's files takes its prefix too, once the saves in it are backed up.
  REQUIRE(server.MutableConfig()
              .Set("other_folders", json::array({(dir / "games").string()}))
              .has_value());
  model::Game gone = *server.games().Find("ported-too");
  gone.id = "gone";
  gone.name = "Ported";  // the save list knows its saves by this name
  gone.install_path = (dir / "games/gone").string();
  gone.data_dir = (prefixes / "gone").string();
  gone.platform = model::Platform::Windows;
  gone.exe_path = "Ported.exe";
  gone.runner_ref = "wine:system";
  test::Touch(dir / "games/gone/Ported.exe", "MZ");
  test::Touch(library::WindowsUserDir(prefixes / "gone") / "AppData/Roaming/Ported/slot1.sav",
              "progress");
  REQUIRE(server.games().Upsert(gone).has_value());
  REQUIRE(test::AwaitJob(saver.client,
                         saver.client.Delete("/v1/games/gone?delete_files=true"))["state"] ==
          "finished");
  CHECK_FALSE(fs::exists(dir / "games/gone"));
  CHECK_FALSE(fs::exists(prefixes / "gone"));
  test::Touch(dir / "games/gone/Ported.exe", "MZ");
  REQUIRE(server.games().Upsert(gone).has_value());
  const json before_delete = GetJson(saver.client, "/v1/games/gone/saves")["snapshots"];
  REQUIRE(before_delete.size() == 1);
  CHECK(before_delete[0]["reason"] == "before_delete");
}
