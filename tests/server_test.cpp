#include "api/Server.h"

#include <doctest.h>
#include <httplib.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <json.hpp>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <thread>

#include "api/EventBus.h"
#include "config/Config.h"
#include "config/Schema.h"
#include "core/Paths.h"
#include "library/GameIdentity.h"
#include "library/GameSetup.h"
#include "metadata/MetadataFetcher.h"
#include "runner/RunnerRegistry.h"
#include "store/GameStore.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
using test::AwaitJob;
using test::GetJson;
using test::LiveServer;
using test::TempDir;
namespace fs = std::filesystem;

namespace {

// Polling POST .../stop is the only externally-visible "has this launch
// actually finished yet" signal available over the API (ProcessSupervisor's
// own IsRunning() is test-only, not exposed to a client), so a 409 means
// ProcessSupervisor no longer considers the game running, i.e. the watcher
// thread already reaped it and recorded the outcome.
bool WaitForExit(httplib::Client& client, const std::string& id) {
  return test::WaitUntil([&] {
    auto res = client.Post(std::format("/v1/games/{}/stop", id));
    return res && res->status == 200 && res->body.find("not_running") != std::string::npos;
  });
}

// Unlike WaitForExit, this never calls stop -- for a test that cares about
// the game's actual output, repeatedly SIGTERMing it as a polling mechanism
// (WaitForExit's approach) races the signal against a fast script's own
// completion and can kill it before it finishes writing anything.
bool WaitForLogContains(httplib::Client& client, const std::string& id, std::string_view needle) {
  return test::WaitUntil([&] {
    auto res = client.Get(std::format("/v1/games/{}/log?lines=50", id));
    return res && res->status == 200 && res->body.find(needle) != std::string::npos;
  });
}

std::string LastError(httplib::Client& client, const std::string& id) {
  auto res = client.Get(std::format("/v1/games/{}", id));
  if (!res) return "<no response>";
  const auto body = nlohmann::json::parse(res->body, nullptr, false);
  if (body.is_discarded()) return "<unparseable>";
  return body.value("last_error", std::string());
}

// A small script, since command_wrappers/launch.env behavior needs actual
// env vars visible to a real child process to verify against, not something
// observable from argv alone over HTTP.
fs::path WriteEnvCheckScript(const fs::path& dir, std::string_view expect_foo) {
  fs::create_directories(dir);
  const fs::path script = dir / "check.sh";
  std::ofstream(script) << std::format("#!/bin/sh\n[ \"$FOO\" = \"{}\" ] && exit 0 || exit 9\n",
                                       expect_foo);
  return script;
}

// Sends `request` as-is over the socket and returns what came back within
// `wait`. For requests httplib's client won't send, e.g. without Content-Length.
std::string RawRequest(const fs::path& socket_path, const std::string& request,
                       std::chrono::seconds wait) {
  const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  REQUIRE(fd >= 0);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::strncpy(address.sun_path, socket_path.c_str(), sizeof(address.sun_path) - 1);
  REQUIRE(connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  const timeval timeout{.tv_sec = wait.count(), .tv_usec = 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  REQUIRE(write(fd, request.data(), request.size()) == static_cast<ssize_t>(request.size()));
  char buffer[4096];
  const ssize_t got = read(fd, buffer, sizeof(buffer));
  close(fd);
  return got > 0 ? std::string(buffer, static_cast<size_t>(got)) : std::string();
}

}  // namespace

namespace {

struct Frame {
  std::string id;
  std::string event;
  nlohmann::json data;
};

// Reads GET /v1/events until `enough` is true of the frames so far.
std::vector<Frame> ReadEvents(httplib::Client& client, const httplib::Headers& headers,
                              const std::function<bool(const std::vector<Frame>&)>& enough) {
  client.set_read_timeout(std::chrono::seconds(5));  // a missing event fails instead of hanging
  std::string buffer;
  std::vector<Frame> frames;
  client.Get("/v1/events", headers, [&](const char* data, size_t length) {
    buffer.append(data, length);
    for (size_t end = buffer.find("\n\n"); end != std::string::npos; end = buffer.find("\n\n")) {
      Frame frame;
      std::istringstream block(buffer.substr(0, end));
      for (std::string line; std::getline(block, line);) {
        if (line.starts_with("id: ")) frame.id = line.substr(4);
        if (line.starts_with("event: ")) frame.event = line.substr(7);
        if (line.starts_with("data: ")) frame.data = nlohmann::json::parse(line.substr(6));
      }
      frames.push_back(std::move(frame));
      buffer.erase(0, end + 2);
    }
    return !enough(frames);
  });
  return frames;
}

}  // namespace

TEST_CASE("A POST with no body and no Content-Length is answered without waiting for one") {
  LiveServer server(TempDir("server-bare-post"));
  // mirad's read timeout is 5 s; waiting 2 means an answer only counts if it didn't wait for a
  // body.
  const std::string reply =
      RawRequest(server.socket_path(), "POST /v1/games/nope/stop HTTP/1.1\r\nHost: x\r\n\r\n",
                 std::chrono::seconds(2));
  CHECK(reply.starts_with("HTTP/1.1 "));
}

TEST_CASE("Health names mirad's API and build, which a client compares with its own") {
  LiveServer server(TempDir("server-health"));
  httplib::Client client = server.Client();
  const auto reply = client.Get("/v1/health");
  REQUIRE(reply);
  const nlohmann::json body = nlohmann::json::parse(reply->body);
  CHECK(body["api"] == kApiVersion);
  REQUIRE(body["version"].is_string());
  CHECK_FALSE(body["version"].get<std::string>().empty());
  CHECK(body["commit"].is_string());
}

TEST_CASE("Editing a game by PATCH keeps what it should and refuses what it can't") {
  LiveServer server(TempDir("server-edit"));
  {  // PATCH /v1/games/{id} env: per-key null removes just that key

    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    game.env = {{"FOO", "1"}, {"BAR", "2"}};
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto res = client.Patch("/v1/games/celeste", R"({"env": {"BAR": null, "BAZ": "3"}})",
                            "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);

    auto stored = server.games().Find("celeste");
    REQUIRE(stored.has_value());
    CHECK(stored->env.contains("FOO"));
    CHECK_FALSE(stored->env.contains("BAR"));
    CHECK(stored->env.at("BAZ") == "3");
  }
  {  // PATCH /v1/games/{id} env: a top-level null clears every entry

    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    game.env = {{"FOO", "1"}, {"BAR", "2"}};
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto res = client.Patch("/v1/games/celeste", R"({"env": null})", "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);

    auto stored = server.games().Find("celeste");
    REQUIRE(stored.has_value());
    CHECK(stored->env.empty());
  }
  {  // launch merges by key, so a patch of one key keeps the others
    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    game.launch = {{"options", nlohmann::json::array({{{"id", "a"}, {"name", "A"}, {"exe", "a"}}})},
                   {"default", "a"},
                   {"only", false}};
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto res =
        client.Patch("/v1/games/celeste", R"({"launch": {"only": true}})", "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);
    auto stored = server.games().Find("celeste");
    REQUIRE(stored.has_value());
    CHECK(stored->launch["only"] == true);
    CHECK(stored->launch["default"] == "a");
    CHECK(stored->launch["options"].size() == 1);
  }
  {  // PATCH /v1/games/{id} tags replaces the array wholesale

    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    game.tags = {"platformer", "indie"};
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto res = client.Patch("/v1/games/celeste", R"({"tags": ["hidden"]})", "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);

    auto stored = server.games().Find("celeste");
    REQUIRE(stored.has_value());
    REQUIRE(stored->tags.size() == 1);
    CHECK(stored->tags[0] == "hidden");

    auto cleared = client.Patch("/v1/games/celeste", R"({"tags": []})", "application/json");
    REQUIRE(cleared != nullptr);
    CHECK(cleared->status == 200);
    CHECK(server.games().Find("celeste")->tags.empty());
  }
  {  // PATCH /v1/games/{id} keeps an executable outside the game's folder pointing at the same file
    model::Game game;
    game.id = "xenoblade";
    game.name = "Xenoblade";
    game.install_path = "/home/u/Games";
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    const auto patch = [&](const std::string& exe) {
      auto res = client.Patch("/v1/games/xenoblade", nlohmann::json{{"exe_path", exe}}.dump(),
                              "application/json");
      REQUIRE(res != nullptr);
      REQUIRE(res->status == 200);
      return server.games().Find("xenoblade")->exe_path;
    };
    CHECK(patch("../Applications/Eden.AppImage") == "/home/u/Applications/Eden.AppImage");
    CHECK(patch("bin/Game.exe") == "bin/Game.exe");
    CHECK(patch("/opt/game/run.sh") == "/opt/game/run.sh");
    CHECK(patch("/home/u/Games/bin/Other.exe") == "bin/Other.exe");  // inside: stored relative
  }
  {  // PATCH /v1/games/{id} sets a game's platform and refuses one Mira can't run
    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    game.platform = model::Platform::Windows;
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto set = client.Patch("/v1/games/celeste", R"({"platform": "native"})", "application/json");
    REQUIRE(set != nullptr);
    CHECK(set->status == 200);
    CHECK(server.games().Find("celeste")->platform == model::Platform::Native);

    for (const char* bad :
         {R"({"platform": "macos"})", R"({"platform": "unknown"})", R"({"platform": 1})"}) {
      auto res = client.Patch("/v1/games/celeste", bad, "application/json");
      REQUIRE(res != nullptr);
      CHECK(res->status == 400);
    }
    CHECK(server.games().Find("celeste")->platform == model::Platform::Native);
  }
  {  // PATCH /v1/games/{id} gives a game turned Windows a prefix folder, and keeps it when turned
     // back
    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    game.platform = model::Platform::Native;
    game.status = model::GameStatus::NotSetUp;
    game.setup = model::SetupStep::Install;  // not provisioned, so no real prefix is built
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto windows =
        client.Patch("/v1/games/celeste", R"({"platform": "windows"})", "application/json");
    REQUIRE(windows != nullptr);
    CHECK(windows->status == 200);
    const std::string prefix = server.games().Find("celeste")->data_dir;
    CHECK(fs::path(prefix).parent_path() == server.MutableConfig().GetPath("prefix_root"));

    auto native =
        client.Patch("/v1/games/celeste", R"({"platform": "native"})", "application/json");
    REQUIRE(native != nullptr);
    auto again =
        client.Patch("/v1/games/celeste", R"({"platform": "windows"})", "application/json");
    REQUIRE(again != nullptr);
    CHECK(server.games().Find("celeste")->data_dir == prefix);
  }
  {  // Reviewing a game keeps only its program, and detecting again rebuilds the list

    model::Game unsure;
    unsure.id = "splodey";
    unsure.name = "Splodey";
    unsure.exe_path = "Splodey.exe";
    unsure.candidates = {{.rel_path = "Splodey.exe", .score = 4.0, .chosen = true},
                         {.rel_path = "Launcher.exe", .score = 3.0}};
    REQUIRE(server.games().Upsert(unsure).has_value());
    model::Game folderless;
    folderless.id = "balatro";
    folderless.name = "Balatro";
    REQUIRE(server.games().Upsert(folderless).has_value());
    httplib::Client client = server.Client();

    auto confirmed = client.Patch("/v1/games/splodey", R"({"reviewed": true})", "application/json");
    REQUIRE(confirmed != nullptr);
    CHECK(confirmed->status == 200);
    const std::vector<model::Candidate> kept = server.games().Find("splodey")->candidates;
    REQUIRE(kept.size() == 1);
    CHECK(kept.front().rel_path == "Splodey.exe");

    // Detecting again rebuilds the list from the folder and asks for a check again.
    const fs::path folder = TempDir("server-needs-check-game");
    for (const char* exe : {"Splodey.exe", "Launcher.exe", "Editor.exe"})
      std::ofstream(folder / exe, std::ios::binary) << std::string("MZ\x90\0", 4);
    REQUIRE(server.games()
                .Update("splodey", [&](model::Game& game) { game.install_path = folder.string(); })
                .has_value());
    auto detected = client.Post("/v1/games/splodey/detect");
    REQUIRE(detected != nullptr);
    CHECK(detected->status == 200);
    const model::Game redone = *server.games().Find("splodey");
    CHECK(redone.candidates.size() == 3);
    CHECK(redone.exe_path == "Splodey.exe");
    CHECK_FALSE(redone.reviewed);
    CHECK(std::ranges::count_if(redone.candidates, &model::Candidate::chosen) == 1);

    auto missing = client.Post("/v1/games/balatro/detect");
    REQUIRE(missing != nullptr);
    CHECK(missing->status == 409);
  }
  {  // Detect again that picks a Windows program makes the game a Windows game
    const fs::path folder = TempDir("detect-platform-game") / "Hades";
    test::Touch(folder / "Hades.exe", std::string(4096, 'x'));
    model::Game game;
    game.id = "hades";
    game.name = "Hades";
    game.install_path = folder.string();
    game.exe_path = "start.sh";  // gone: the folder now holds the Windows build
    game.platform = model::Platform::Native;
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto res = client.Post("/v1/games/hades/detect");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    const nlohmann::json body = nlohmann::json::parse(res->body);
    CHECK(body["exe_path"] == "Hades.exe");
    CHECK(body["platform"] == "windows");

    // Still the same program: a platform set by hand stays.
    REQUIRE(server.games()
                .Update("hades", [](model::Game& g) { g.platform = model::Platform::Native; })
                .has_value());
    res = client.Post("/v1/games/hades/detect");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    CHECK(nlohmann::json::parse(res->body)["platform"] == "native");

    // A program picked by hand that Detect doesn't list stays while it's on disk.
    test::Touch(folder / "Picked.exe", "x");
    REQUIRE(server.games()
                .Update("hades", [](model::Game& g) { g.exe_path = "Picked.exe"; })
                .has_value());
    res = client.Post("/v1/games/hades/detect");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    CHECK(nlohmann::json::parse(res->body)["exe_path"] == "Picked.exe");
  }
  {  // PATCH /v1/games adds and removes tags on many games, keeping their other tags
    for (const char* id : {"a", "b", "c"}) {
      model::Game game;
      game.id = id;
      game.name = id;
      game.tags = {"indie"};
      if (std::string(id) == "b") game.tags.push_back("favorite");
      REQUIRE(server.games().Upsert(game).has_value());
    }

    httplib::Client client = server.Client();
    auto res = client.Patch(
        "/v1/games",
        R"({"ids": ["a", "b", "nope"], "add_tags": ["hidden"], "remove_tags": ["favorite"]})",
        "application/json");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    const nlohmann::json body = nlohmann::json::parse(res->body);
    CHECK(body["games"].size() == 2);

    CHECK(server.games().Find("a")->tags == std::vector<std::string>{"Indie", "hidden"});
    CHECK(server.games().Find("b")->tags == std::vector<std::string>{"Indie", "hidden"});
    CHECK(server.games().Find("c")->tags == std::vector<std::string>{"Indie"});

    // Already in that state: nothing changes, nothing is reported.
    auto again =
        client.Patch("/v1/games", R"({"ids": ["a"], "add_tags": ["hidden"]})", "application/json");
    REQUIRE(again != nullptr);
    CHECK(nlohmann::json::parse(again->body)["games"].empty());
  }
  {  // PATCH /v1/games sets per-game overrides, and rejects the whole batch on a bad key
    for (const char* id : {"a", "b"}) {
      model::Game game;
      game.id = id;
      game.name = id;
      REQUIRE(server.games().Upsert(game).has_value());
    }

    httplib::Client client = server.Client();
    auto res = client.Patch("/v1/games",
                            R"({"ids": ["a", "b"], "config": {"desktop_entries.enabled": false}})",
                            "application/json");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    CHECK(server.games().Find("a")->overrides["desktop_entries.enabled"] == false);
    CHECK(server.games().Find("b")->overrides["desktop_entries.enabled"] == false);

    auto bad = client.Patch("/v1/games", R"({"ids": ["a"], "config": {"other_folders": []}})",
                            "application/json");
    REQUIRE(bad != nullptr);
    CHECK(bad->status == 400);

    auto malformed = client.Patch("/v1/games", R"({"ids": "a"})", "application/json");
    REQUIRE(malformed != nullptr);
    CHECK(malformed->status == 400);
  }
}

TEST_CASE("Removing games keeps and deletes what each option says") {
  LiveServer server(TempDir("server-remove"));
  {  // Every removed game lists with its source, play history and cover, hidden ones only  while
     // unlocked
    const fs::path library_root = TempDir("server-removed-list-library");
    REQUIRE(server.MutableConfig()
                .Set("other_folders", nlohmann::json::array({library_root.string()}))
                .has_value());
    test::Touch(library_root / "Celeste" / "Celeste", "elf", /*executable=*/true);
    model::Game celeste;
    celeste.id = "celeste";
    celeste.name = "Celeste";
    celeste.source = "scan";
    celeste.install_path = (library_root / "Celeste").string();
    celeste.exe_path = "Celeste";
    model::Game balatro = celeste;
    balatro.id = "balatro";
    balatro.name = "Balatro";
    balatro.install_path = (library_root / "Balatro").string();  // nothing on disk
    balatro.tags = {"hidden"};
    for (const model::Game& game : {celeste, balatro}) REQUIRE(server.games().Upsert(game));
    REQUIRE(server.games().FinishSession({.game_id = "celeste",
                                          .started_at = 1700000000,
                                          .ended_at = 1700000600,
                                          .duration_seconds = 600},
                                         [](model::Game&) {}));
    test::Touch(server.games().Metadata().ArtworkDir("celeste") / "cover.png", "png");
    test::Touch(server.games().Metadata().ArtworkDir("celeste") / "h", "png");
    REQUIRE(server.games()
                .Metadata()
                .Write("celeste", {{"artwork", {{"file", "cover.png"}}}, {"hero", {{"file", "h"}}}})
                .has_value());

    httplib::Client client = server.Client();
    for (const char* id : {"celeste", "balatro"}) {
      const auto removed = client.Delete(std::string("/v1/games/") + id);
      REQUIRE(removed);
      REQUIRE(removed->status == 200);
    }

    const auto list = [&](const std::string& query) {
      const auto res = client.Get("/v1/removed-games" + query);
      REQUIRE(res);
      REQUIRE(res->status == 200);
      return nlohmann::json::parse(res->body);
    };
    // Without all, only what left something on disk.
    const nlohmann::json leftovers = list("");
    REQUIRE(leftovers.size() == 1);
    CHECK(leftovers[0]["id"] == "celeste");

    const nlohmann::json all = list("?all=true");
    REQUIRE(all.size() == 2);
    const auto entry = [&](const std::string& id) {
      const auto it = std::ranges::find_if(all, [&](const auto& e) { return e["id"] == id; });
      REQUIRE(it != all.end());
      return *it;
    };
    const nlohmann::json removed_celeste = entry("celeste");
    CHECK(removed_celeste["source"] == "scan");
    CHECK_FALSE(removed_celeste.contains("prefix_bytes"));
    CHECK(list("?sizes=true")[0].contains("prefix_bytes"));
    CHECK(removed_celeste["play_seconds"] == 600);
    CHECK(removed_celeste["last_played_at"] == 1700000600);
    CHECK(removed_celeste["install_path"] == celeste.install_path);
    CHECK(removed_celeste["art"].contains("cover"));
    CHECK_FALSE(removed_celeste["art"].contains("hero"));
    const nlohmann::json removed_balatro = entry("balatro");
    CHECK(removed_balatro["install_path"] == "");
    CHECK(removed_balatro["play_seconds"] == 0);
    const auto cover = client.Get("/v1/games/celeste/artwork?type=cover");
    REQUIRE(cover);
    CHECK(cover->status == 200);

    REQUIRE(client.Put("/v1/hidden/password", R"({"password": "p"})", "application/json"));
    REQUIRE(client.Post("/v1/hidden/lock", "{}", "application/json"));
    const nlohmann::json locked = list("?all=true");
    REQUIRE(locked.size() == 1);
    CHECK(locked[0]["id"] == "celeste");
  }
  {  // A removed game downloaded from links is listed and can be downloaded again, as itself
    const fs::path mira_folder = TempDir("server-redownload-mira");
    REQUIRE(server.MutableConfig()
                .Set("mira_folders", nlohmann::json::array({mira_folder.string()}))
                .has_value());
    const std::vector<std::string> links = {"https://example.com/hollow-knight.zip"};
    model::Game knight;
    knight.id = "hollow-knight";
    knight.name = "Hollow Knight";
    knight.install_path = (mira_folder / "Games" / "Hollow Knight").string();
    knight.download_links = links;
    model::Game plain = knight;
    plain.id = "satisfactory";
    plain.name = "Satisfactory";
    plain.install_path = (mira_folder / "Games" / "Satisfactory").string();
    plain.download_links.clear();
    for (const model::Game& game : {knight, plain}) {
      REQUIRE(server.games().Upsert(game));
      REQUIRE(server.games().FinishSession({.game_id = game.id,
                                            .started_at = 1700000000,
                                            .ended_at = 1700000600,
                                            .duration_seconds = 600},
                                           [](model::Game&) {}));
    }

    httplib::Client client = server.Client();
    const auto post = [&](const std::string& id) {
      return client.Post("/v1/removed-games/" + id + "/download", "", "application/json");
    };
    const auto in_library = post("hollow-knight");
    REQUIRE(in_library);
    CHECK(in_library->status == 409);
    for (const char* id : {"hollow-knight", "satisfactory"})
      REQUIRE(client.Delete(std::string("/v1/games/") + id)->status == 200);

    // Nothing left on disk, but it can be downloaded again.
    const auto listed = client.Get("/v1/removed-games");
    REQUIRE(listed);
    const nlohmann::json removed = nlohmann::json::parse(listed->body);
    const auto listed_id = [&](const std::string& id) {
      return std::ranges::find_if(removed, [&](const auto& e) { return e["id"] == id; });
    };
    REQUIRE(listed_id("hollow-knight") != removed.end());
    CHECK((*listed_id("hollow-knight"))["download_links"] == links);
    CHECK(listed_id("satisfactory") == removed.end());

    const auto unknown = post("celeste-classic");
    REQUIRE(unknown);
    CHECK(unknown->status == 404);
    const auto no_links = post("satisfactory");
    REQUIRE(no_links);
    CHECK(no_links->status == 409);
    CHECK(nlohmann::json::parse(no_links->body)["error"]["code"] == "no_download_links");

    const auto queued = post("hollow-knight");
    REQUIRE(queued);
    REQUIRE(queued->status == 201);
    const nlohmann::json download = nlohmann::json::parse(queued->body);
    CHECK(download["name"] == "Hollow Knight");
    CHECK(download["links"] == links);
    CHECK(download["game_id"] == "hollow-knight");
    CHECK(fs::path(download["folder"].get<std::string>()) == mira_folder);
    // Asked again, it's the same download, not a second one.
    const auto again = post("hollow-knight");
    REQUIRE(again);
    CHECK(again->status == 200);
    CHECK(nlohmann::json::parse(again->body)["id"] == download["id"]);
    const auto queue = client.Get("/v1/downloads");
    REQUIRE(queue);
    const nlohmann::json downloads = nlohmann::json::parse(queue->body);
    CHECK(std::ranges::count_if(
              downloads, [](const auto& d) { return d["game_id"] == "hollow-knight"; }) == 1);
    REQUIRE(client.Delete("/v1/downloads/" + download["id"].get<std::string>()));

    // Forgotten together: Hollow Knight with its play history, Satisfactory keeping it.
    const fs::path shaders = paths::ShaderCacheDir("hollow-knight");
    test::Touch(shaders / "cache.bin", "compiled");
    const auto forget = [&](const nlohmann::json& body) {
      return AwaitJob(client, client.Post("/v1/removed-games/forget", body.dump(),
                                          "application/json"))["result"];
    };
    nlohmann::json result =
        forget({{"ids", {"hollow-knight", "celeste-classic"}}, {"history", true}});
    CHECK(result["forgotten"] == nlohmann::json::array({"hollow-knight"}));
    CHECK_FALSE(fs::exists(shaders));
    REQUIRE(result["failed"].size() == 1);
    CHECK(result["failed"][0]["error"]["code"] == "not_removed");
    result = forget({{"ids", {"satisfactory"}}});
    CHECK(result["forgotten"] == nlohmann::json::array({"satisfactory"}));
    const auto forgotten_event = test::WaitForEvent(server.events(), "removed_games.forgotten");
    REQUIRE(forgotten_event);
    const auto everything = client.Get("/v1/removed-games?all=true");
    REQUIRE(everything);
    const nlohmann::json left = nlohmann::json::parse(everything->body);
    for (const char* id : {"hollow-knight", "satisfactory"})
      CHECK_FALSE(std::ranges::any_of(left, [&](const auto& e) { return e["id"] == id; }));
    // Play history is what a game added again takes back.
    for (const char* id : {"hollow-knight", "satisfactory"}) {
      model::Game again;
      again.id = id;
      again.name = id;
      REQUIRE(server.games().Upsert(again));
    }
    CHECK(server.games().Find("hollow-knight")->play_seconds == 0);
    CHECK(server.games().Find("satisfactory")->play_seconds == 600);
  }
  {  // DELETE /v1/games/{id}?purge=true removes files, prefix, and metadata together
    const fs::path library_root = TempDir("server-delete-purge-library");
    const fs::path prefix_root = TempDir("server-delete-purge-prefix");
    REQUIRE(server.MutableConfig()
                .Set("other_folders", nlohmann::json::array({library_root.string()}))
                .has_value());
    REQUIRE(server.MutableConfig().Set("prefix_root", prefix_root.string()).has_value());

    const fs::path install_path = library_root / "Celeste";
    const fs::path data_dir = prefix_root / "celeste";
    fs::create_directories(install_path);
    std::ofstream(install_path / "Celeste.exe") << "fake exe";
    fs::create_directories(data_dir);

    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    game.install_path = install_path.string();
    game.data_dir = data_dir.string();
    REQUIRE(server.games().Upsert(game).has_value());

    REQUIRE(server.games().Metadata().Write("celeste", nlohmann::json::object()).has_value());

    httplib::Client client = server.Client();
    CHECK(AwaitJob(client, client.Delete("/v1/games/celeste?purge=true"))["state"] == "finished");

    CHECK_FALSE(fs::exists(install_path));
    CHECK_FALSE(fs::exists(data_dir));
    CHECK_FALSE(server.games().Metadata().Has("celeste"));
    CHECK_FALSE(server.games().Find("celeste").has_value());
  }
  {  // DELETE /v1/games/{id}?delete_metadata=true removes cached metadata/artwork,  and only those
     // paths

    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    REQUIRE(server.games().Upsert(game).has_value());

    const fs::path artwork_dir = metadata::ArtworkDir(server.config(), "celeste");
    fs::create_directories(artwork_dir);
    std::ofstream(artwork_dir / "cover.png") << "not really a png";
    store::MetadataStore& cache = server.games().Metadata();
    REQUIRE(cache.Write("celeste", nlohmann::json::parse(R"({"artwork": {"file": "cover.png"}})"))
                .has_value());

    // A sibling game's own metadata must survive untouched.
    REQUIRE(cache.Write("peak", nlohmann::json::object()).has_value());

    httplib::Client client = server.Client();
    auto res = client.Delete("/v1/games/celeste?delete_metadata=true");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);

    CHECK_FALSE(cache.Has("celeste"));
    CHECK_FALSE(fs::exists(artwork_dir));
    CHECK(cache.Has("peak"));
  }
  {  // DELETE /v1/games/{id}/installer removes a leftover installer folder, never the game's own
    const fs::path state = TempDir("server-delete-installer");
    const fs::path lib = state / "lib";
    fs::create_directories(lib / "Setup Clustertruck");
    std::ofstream(lib / "Setup Clustertruck" / "setup.exe") << "x";
    fs::create_directories(lib / "Clustertruck");
    REQUIRE(server.MutableConfig()
                .Set("other_folders", nlohmann::json::array({lib.string()}))
                .has_value());

    model::Game moved;
    moved.id = "clustertruck";
    moved.name = "ClusterTruck";
    moved.install_path = (state / "prefix" / "drive_c" / "ClusterTruck").string();
    moved.installer_dir = (lib / "Setup Clustertruck").string();
    REQUIRE(server.games().Upsert(moved).has_value());
    model::Game in_place;  // the installer folder is also where the game lives
    in_place.id = "in-place";
    in_place.name = "In Place";
    in_place.install_path = (lib / "Clustertruck").string();
    in_place.installer_dir = (lib / "Clustertruck").string();
    REQUIRE(server.games().Upsert(in_place).has_value());

    httplib::Client client = server.Client();
    auto deleted = client.Delete("/v1/games/clustertruck/installer");
    REQUIRE(deleted != nullptr);
    CHECK(deleted->status == 200);
    CHECK_FALSE(fs::exists(lib / "Setup Clustertruck"));
    CHECK(server.games().Find("clustertruck")->installer_dir.empty());

    auto refused = client.Delete("/v1/games/in-place/installer");
    REQUIRE(refused != nullptr);
    CHECK(refused->status == 409);
    CHECK(fs::exists(lib / "Clustertruck"));
  }
  {  // DELETE /v1/games/{id}?delete_files=true removes a store game from Mira's store folder, and
     // only an AppImage from a shared one
    const fs::path gog_root = server.config().GetPath("gog.install_root");
    const fs::path library_root = TempDir("server-delete-store-library");
    REQUIRE(server.MutableConfig()
                .Set("other_folders", nlohmann::json::array({library_root.string()}))
                .has_value());

    test::Touch(gog_root / "Sapphire Safari" / "game.exe", "exe");
    model::Game gog;
    gog.id = "gog-1804860967";
    gog.name = "Sapphire Safari";
    gog.source = "gog";
    gog.source_ref = "1804860967";
    gog.install_path = (gog_root / "Sapphire Safari").string();
    REQUIRE(server.games().Upsert(gog).has_value());

    // An AppImage loose in a library root, next to another game.
    test::Touch(library_root / "osu.AppImage", "appimage", /*executable=*/true);
    test::Touch(library_root / "Celeste" / "Celeste.exe", "exe");
    model::Game osu;
    osu.id = "osu";
    osu.name = "osu!";
    osu.install_path = library_root.string();
    osu.exe_path = "osu.AppImage";
    model::Game celeste;
    celeste.id = "celeste";
    celeste.name = "Celeste";
    celeste.install_path = (library_root / "Celeste").string();
    REQUIRE(server.games().Upsert(osu).has_value());
    REQUIRE(server.games().Upsert(celeste).has_value());

    httplib::Client client = server.Client();
    const auto remove = [&](const std::string& id) {
      return AwaitJob(client, client.Delete("/v1/games/" + id + "?delete_files=true"));
    };
    CHECK(remove("gog-1804860967")["state"] == "finished");
    CHECK_FALSE(fs::exists(gog_root / "Sapphire Safari"));

    CHECK(remove("osu")["state"] == "finished");
    CHECK_FALSE(fs::exists(library_root / "osu.AppImage"));
    CHECK(fs::exists(library_root / "Celeste" / "Celeste.exe"));

    // A folder two games run from is neither game's alone to delete.
    model::Game launcher;
    launcher.id = "celeste-launcher";
    launcher.name = "Celeste Launcher";
    launcher.install_path = celeste.install_path;
    launcher.exe_path = "Launcher.exe";
    REQUIRE(server.games().Upsert(launcher).has_value());
    const auto refused = remove("celeste");
    CHECK(refused["state"] == "failed");
    CHECK(refused["error"]["code"] == "shared_folder");
    CHECK(fs::exists(library_root / "Celeste" / "Celeste.exe"));
    CHECK(server.games().Find("celeste").has_value());

    // Nor is a prefix two games run in, as a launcher's games share its.
    // Refused before its files go too, so the game is left whole.
    const fs::path prefix = server.config().GetPath("prefix_root") / "battle-net";
    test::Touch(prefix / "system.reg", "reg");
    test::Touch(library_root / "Hearthstone" / "Hearthstone.exe");
    for (const char* id : {"battlenet-wtcg", "battlenet-pro"}) {
      model::Game shared;
      shared.id = id;
      shared.name = id;
      shared.data_dir = prefix.string();
      if (id == std::string("battlenet-wtcg")) {
        shared.install_path = (library_root / "Hearthstone").string();
        shared.exe_path = "Hearthstone.exe";
      }
      REQUIRE(server.games().Upsert(shared).has_value());
    }
    const auto kept = AwaitJob(
        client, client.Delete("/v1/games/battlenet-wtcg?delete_files=true&delete_prefix=true"));
    CHECK(kept["error"]["code"] == "shared_prefix");
    CHECK(fs::exists(prefix / "system.reg"));
    CHECK(fs::exists(library_root / "Hearthstone" / "Hearthstone.exe"));
  }
  {  // POST /v1/games/delete removes many games, deletes files only where allowed, and keeps a
     // failed one
    const fs::path library_root = TempDir("server-batch-delete-library");
    const fs::path outside = TempDir("server-batch-delete-outside");
    REQUIRE(server.MutableConfig()
                .Set("other_folders", nlohmann::json::array({library_root.string()}))
                .has_value());

    const auto add = [&](const std::string& id, const fs::path& install_path,
                         const std::string& source) {
      fs::create_directories(install_path);
      model::Game game;
      game.id = id;
      game.name = id;
      game.source = source;
      game.install_path = install_path.string();
      REQUIRE(server.games().Upsert(game).has_value());
    };
    add("inside", library_root / "Inside", "scan");
    add("linked", library_root / "Linked", "desktop-entry");  // another app's files, never deleted
    add("outside", outside / "Outside", "manual");            // outside every root: refused
    add("kept", library_root / "Kept", "scan");

    httplib::Client client = server.Client();
    const auto job = AwaitJob(
        client,
        client.Post("/v1/games/delete",
                    R"({"ids": ["inside", "linked", "outside", "nope"], "delete_files": true})",
                    "application/json"));
    REQUIRE(job["state"] == "finished");
    const auto& body = job["result"];
    CHECK(body["removed"] == nlohmann::json::array({"inside", "linked"}));
    REQUIRE(body["failed"].size() == 2);
    CHECK(body["failed"][0]["id"] == "nope");  // unknown ids are claimed first
    CHECK(body["failed"][0]["error"]["code"] == "game_not_found");
    CHECK(body["failed"][1]["id"] == "outside");
    CHECK_FALSE(body["failed"][1]["error"]["code"].get<std::string>().empty());

    CHECK_FALSE(fs::exists(library_root / "Inside"));
    CHECK(fs::exists(library_root / "Linked"));
    CHECK(fs::exists(outside / "Outside"));
    CHECK(server.games().Find("outside").has_value());
    CHECK(server.games().Find("kept").has_value());
    CHECK_FALSE(server.games().Find("inside").has_value());
    CHECK_FALSE(server.games().Find("linked").has_value());

    auto bad = client.Post("/v1/games/delete", R"({"ids": "inside"})", "application/json");
    REQUIRE(bad != nullptr);
    CHECK(bad->status == 400);
  }
  {  // POST /v1/games/delete deletes a folder shared only by games removed together
    const fs::path library_root = TempDir("server-batch-delete-shared-library");
    REQUIRE(server.MutableConfig()
                .Set("other_folders", nlohmann::json::array({library_root.string()}))
                .has_value());

    const auto add = [&](const std::string& id, const fs::path& install_path,
                         const std::string& exe) {
      test::Touch(install_path / exe, "", /*executable=*/true);
      model::Game game;
      game.id = id;
      game.name = id;
      game.source = "manual";
      game.install_path = install_path.string();
      game.exe_path = exe;
      REQUIRE(server.games().Upsert(game).has_value());
    };
    add("pair-a", library_root / "Pair", "a.sh");
    add("pair-b", library_root / "Pair", "b.sh");
    add("trio-a", library_root / "Trio", "a.sh");
    add("trio-b", library_root / "Trio", "b.sh");  // stays, so Trio does too

    httplib::Client client = server.Client();
    const auto job = AwaitJob(
        client, client.Post("/v1/games/delete",
                            R"({"ids": ["pair-a", "pair-b", "trio-a"], "delete_files": true})",
                            "application/json"));
    REQUIRE(job["state"] == "finished");
    CHECK(job["result"]["removed"] == nlohmann::json::array({"pair-a", "pair-b"}));
    REQUIRE(job["result"]["failed"].size() == 1);
    CHECK(job["result"]["failed"][0]["error"]["code"] == "shared_folder");
    CHECK_FALSE(fs::exists(library_root / "Pair"));
    CHECK(fs::exists(library_root / "Trio" / "b.sh"));
  }
}

TEST_CASE("Game lists, art and metadata routes answer from one library") {
  LiveServer server(TempDir("server-art"));
  {  // GET /v1/games excludes hidden-tagged games by default; ?tag= filters, including for hidden

    model::Game visible;
    visible.id = "celeste";
    visible.name = "Celeste";
    visible.tags = {"platformer"};
    REQUIRE(server.games().Upsert(visible).has_value());

    model::Game hidden;
    hidden.id = "umu-launcher";
    hidden.name = "umu-launcher";
    hidden.tags = {"hidden", "tool"};
    REQUIRE(server.games().Upsert(hidden).has_value());

    httplib::Client client = server.Client();

    auto default_list = client.Get("/v1/games");
    REQUIRE(default_list != nullptr);
    CHECK(default_list->body.find("\"celeste\"") != std::string::npos);
    CHECK(default_list->body.find("\"umu-launcher\"") == std::string::npos);

    auto hidden_list = client.Get("/v1/games?tag=hidden");
    REQUIRE(hidden_list != nullptr);
    CHECK(hidden_list->body.find("\"umu-launcher\"") != std::string::npos);
    CHECK(hidden_list->body.find("\"celeste\"") == std::string::npos);

    auto tool_list = client.Get("/v1/games?tag=Tool");  // as tags compare, ignoring case
    REQUIRE(tool_list != nullptr);
    CHECK(tool_list->body.find("\"umu-launcher\"") != std::string::npos);

    auto everything = client.Get("/v1/games?include_hidden=true");
    REQUIRE(everything != nullptr);
    CHECK(everything->body.find("\"celeste\"") != std::string::npos);
    CHECK(everything->body.find("\"umu-launcher\"") != std::string::npos);
  }
  {  // A game record lists its cached art slots, with a version that changes with the image
    for (const char* id : {"celeste", "hollow"}) {
      model::Game game;
      game.id = id;
      game.name = id;
      REQUIRE(server.games().Upsert(game).has_value());
    }
    // Only celeste has art: a cover, plus a hero whose file has gone missing.
    const fs::path art_dir = metadata::ArtworkDir(server.config(), "celeste");
    fs::create_directories(art_dir);
    std::ofstream(art_dir / "cover.jpg") << "first";
    const auto write_info = [&server] {
      REQUIRE(server.games()
                  .Metadata()
                  .Write("celeste",
                         nlohmann::json::parse(
                             R"({"artwork": {"file": "cover.jpg"}, "hero": {"file": "hero.jpg"}})"))
                  .has_value());
    };
    write_info();

    httplib::Client client = server.Client();
    const auto art_of = [&client](const std::string& id) {
      auto res = client.Get("/v1/games/" + id);
      REQUIRE(res != nullptr);
      return nlohmann::json::parse(res->body).value("art", nlohmann::json());
    };
    const nlohmann::json first = art_of("celeste");
    CHECK(first.contains("cover"));
    CHECK_FALSE(first.contains("hero"));
    CHECK(art_of("hollow") == nlohmann::json::object());

    // A new image in the slot, as a refresh or a pick writes it: the file, then the metadata.
    // The same size, written later.
    const auto written = fs::last_write_time(art_dir / "cover.jpg");
    std::ofstream(art_dir / "cover.jpg") << "fresh";
    fs::last_write_time(art_dir / "cover.jpg", written + std::chrono::minutes(1));
    write_info();
    const nlohmann::json second = art_of("celeste");
    REQUIRE(second.contains("cover"));
    CHECK(second["cover"] != first["cover"]);

    // Unchanged art keeps its version.
    CHECK(art_of("celeste") == second);
  }
  {  // GET /v1/games/{id}/artwork?type= serves the requested slot as its image type, 404s for an
     // unknown one

    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    REQUIRE(server.games().Upsert(game).has_value());

    const fs::path artwork_dir = metadata::ArtworkDir(server.config(), "celeste");
    fs::create_directories(artwork_dir);
    {
      std::ofstream cover(artwork_dir / "cover.jpg");
      cover << "cover-bytes";
    }
    {
      std::ofstream hero(artwork_dir / "hero.jpg");
      hero << "hero-bytes";
    }
    std::ofstream(artwork_dir / "icon.ico", std::ios::binary)
        << std::string("\0\0\1\0\1\0icon", 10);
    {
      REQUIRE(server.games()
                  .Metadata()
                  .Write("celeste",
                         nlohmann::json{
                             {"artwork",
                              {{"file", "cover.jpg"},
                               {"content_type", "image/jpeg"},
                               {"source", "steam_cdn"}}},
                             {"hero",
                              {{"file", "hero.jpg"},
                               {"content_type", "image/jpeg"},
                               {"source", "steam_cdn"}}},
                             // As records were written before types came from the bytes.
                             {"icon",
                              {{"file", "icon.ico"},
                               {"content_type", "image/jpeg"},
                               {"source", "steam_cdn"}}},
                         })
                  .has_value());
    }

    httplib::Client client = server.Client();

    auto cover_res = client.Get("/v1/games/celeste/artwork");
    REQUIRE(cover_res != nullptr);
    CHECK(cover_res->status == 200);
    CHECK(cover_res->body == "cover-bytes");

    auto hero_res = client.Get("/v1/games/celeste/artwork?type=hero");
    REQUIRE(hero_res != nullptr);
    CHECK(hero_res->status == 200);
    CHECK(hero_res->body == "hero-bytes");

    auto icon_res = client.Get("/v1/games/celeste/artwork?type=icon");
    REQUIRE(icon_res != nullptr);
    CHECK(icon_res->status == 200);
    CHECK(icon_res->get_header_value("Content-Type") == "image/vnd.microsoft.icon");

    auto missing_res = client.Get("/v1/games/celeste/artwork?type=logo");
    REQUIRE(missing_res != nullptr);
    CHECK(missing_res->status == 404);
  }
  {  // POST /v1/games/{id}/artwork validates before enqueuing a candidate download

    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();

    auto missing_game = client.Post("/v1/games/no-such-game/artwork?type=hero",
                                    R"({"candidate_id": 1})", "application/json");
    REQUIRE(missing_game != nullptr);
    CHECK(missing_game->status == 404);

    auto missing_type =
        client.Post("/v1/games/celeste/artwork", R"({"candidate_id": 1})", "application/json");
    REQUIRE(missing_type != nullptr);
    CHECK(missing_type->status == 400);

    auto bad_body = client.Post("/v1/games/celeste/artwork?type=hero",
                                R"({"candidate_id": "not-a-number"})", "application/json");
    REQUIRE(bad_body != nullptr);
    CHECK(bad_body->status == 400);

    auto ok = client.Post("/v1/games/celeste/artwork?type=hero", R"({"candidate_id": 1})",
                          "application/json");
    REQUIRE(ok != nullptr);
    CHECK(ok->status == 202);
  }
  {  // Artwork thumb routes validate the batch and serve only a cached preview

    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();

    auto missing_type = client.Post("/v1/games/celeste/artwork/thumbs", R"({"candidate_ids": [1]})",
                                    "application/json");
    REQUIRE(missing_type != nullptr);
    CHECK(missing_type->status == 400);

    auto empty = client.Post("/v1/games/celeste/artwork/thumbs?type=cover",
                             R"({"candidate_ids": []})", "application/json");
    REQUIRE(empty != nullptr);
    CHECK(empty->status == 400);

    auto ok = client.Post("/v1/games/celeste/artwork/thumbs?type=cover",
                          R"({"candidate_ids": [1, -1]})", "application/json");
    REQUIRE(ok != nullptr);
    CHECK(ok->status == 202);

    auto bad_page = client.Post("/v1/games/celeste/artwork/candidates?type=cover&page=-1", "",
                                "application/json");
    REQUIRE(bad_page != nullptr);
    CHECK(bad_page->status == 400);
    auto page = client.Post("/v1/games/celeste/artwork/candidates?type=cover&page=1", "",
                            "application/json");
    REQUIRE(page != nullptr);
    CHECK(page->status == 202);

    auto not_cached = client.Get("/v1/games/celeste/artwork/thumb?type=cover&candidate_id=7");
    REQUIRE(not_cached != nullptr);
    CHECK(not_cached->status == 404);

    auto no_id = client.Get("/v1/games/celeste/artwork/thumb?type=cover");
    REQUIRE(no_id != nullptr);
    CHECK(no_id->status == 400);

    const fs::path thumbs =
        fs::path(server.config().File()).parent_path() / "cache" / "thumbs" / "celeste";
    fs::create_directories(thumbs);
    std::ofstream(thumbs / "cover_7", std::ios::binary) << "\x89PNG fake";
    auto cached = client.Get("/v1/games/celeste/artwork/thumb?type=cover&candidate_id=7");
    REQUIRE(cached != nullptr);
    CHECK(cached->status == 200);
    CHECK(cached->get_header_value("Content-Type") == "image/png");

    // A quitting GUI throws them all away.
    auto cleared = client.Delete("/v1/artwork/thumbs");
    REQUIRE(cleared != nullptr);
    CHECK(cleared->status == 204);
    auto gone = client.Get("/v1/games/celeste/artwork/thumb?type=cover&candidate_id=7");
    REQUIRE(gone != nullptr);
    CHECK(gone->status == 404);
  }
  {  // /v1/library/artwork and /metadata serve a store title's cache and skip it when queuing
    REQUIRE(server.MutableConfig().Set("metadata.fetch", true).has_value());

    const fs::path artwork_dir = metadata::ArtworkDir(server.config(), "epic-Fortnite");
    fs::create_directories(artwork_dir);
    std::ofstream(artwork_dir / "cover.jpg") << "cover-bytes";
    REQUIRE(server.games()
                .Metadata()
                .Write("epic-Fortnite",
                       nlohmann::json::parse(
                           R"({"artwork": {"file": "cover.jpg", "content_type": "image/jpeg"},
                                                                  "details_fetched": 9999999999, "details_version": 3, "protondb": {"tier": "gold"}})"))
                .has_value());

    httplib::Client client = server.Client();

    auto cached = client.Get("/v1/library/artwork?source=epic&ref=Fortnite");
    REQUIRE(cached != nullptr);
    CHECK(cached->status == 200);
    CHECK(cached->body == "cover-bytes");

    auto missing = client.Get("/v1/library/artwork?source=epic&ref=Other");
    REQUIRE(missing != nullptr);
    CHECK(missing->status == 404);

    auto details = client.Get("/v1/library/metadata?source=epic&ref=Fortnite");
    REQUIRE(details != nullptr);
    CHECK(details->status == 200);
    CHECK(nlohmann::json::parse(details->body)["protondb"]["tier"] == "gold");
    CHECK(server.games().Metadata().ProtonDbTier("epic-Fortnite") == "gold");
    auto no_details = client.Get("/v1/library/metadata?source=epic&ref=Other");
    REQUIRE(no_details != nullptr);
    CHECK(no_details->status == 404);

    auto bad_ref = client.Get("/v1/library/artwork?source=epic&ref=..%2F..%2Fetc");
    REQUIRE(bad_ref != nullptr);
    CHECK(bad_ref->status == 400);

    auto bad_source = client.Get("/v1/library/artwork?source=nope&ref=Fortnite");
    REQUIRE(bad_source != nullptr);
    CHECK(bad_source->status == 400);

    auto bad_body = client.Post("/v1/library/artwork", R"({"source": "epic"})", "application/json");
    REQUIRE(bad_body != nullptr);
    CHECK(bad_body->status == 400);

    // Only cached or unusable titles, so nothing reaches the network.
    auto skipped =
        client.Post("/v1/library/artwork",
                    R"({"source": "epic", "titles": [{"ref": "Fortnite", "title": "Fortnite"},
                                 {"ref": "a/b", "title": "Slash"}, {"ref": "NoName"}, 7]})",
                    "application/json");
    REQUIRE(skipped != nullptr);
    CHECK(skipped->status == 202);
    CHECK(nlohmann::json::parse(skipped->body)["queued"] == 0);

    REQUIRE(server.MutableConfig().Set("metadata.fetch", false).has_value());
    auto disabled = client.Post("/v1/library/artwork",
                                R"({"source": "epic", "titles": [{"ref": "X", "title": "X"}]})",
                                "application/json");
    REQUIRE(disabled != nullptr);
    CHECK(nlohmann::json::parse(disabled->body)["queued"] == 0);
  }
  {  // POST /v1/games/metadata/refresh is a job that reports each known game's outcome
    // Offline: with no SteamGridDB key and no lookup by name, a non-Steam fetch fails at once.
    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    const auto job =
        AwaitJob(client, client.Post("/v1/games/metadata/refresh",
                                     R"({"ids": ["celeste", "nope"]})", "application/json"));
    CHECK(job.value("state", std::string()) == "finished");
    CHECK(job["result"].value("refreshed", -1) == 0);
    CHECK(job["result"].value("failed", -1) == 1);

    auto bad =
        client.Post("/v1/games/metadata/refresh", R"({"ids": "celeste"})", "application/json");
    REQUIRE(bad != nullptr);
    CHECK(bad->status == 400);
  }
}

TEST_CASE("Launching a game applies its wrappers, env and settings, and its log fills") {
  LiveServer server(TempDir("server-launch"));
  {  // GET /v1/games/{id}/log is an empty list before any launch, not a 404 or 500

    model::Game game;
    game.id = "never-launched";
    game.name = "never-launched";
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto res = client.Get("/v1/games/never-launched/log");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);
    const auto body = nlohmann::json::parse(res->body, nullptr, false);
    REQUIRE(body.contains("lines"));
    CHECK(body["lines"].empty());
  }
  {  // POST /v1/games/{id}/launch refuses a game that isn't set up with a message

    model::Game game;
    game.id = "setup-game";
    game.name = "setup-game";
    game.platform = model::Platform::Windows;
    game.status = model::GameStatus::NotSetUp;
    game.setup = model::SetupStep::Install;
    game.install_path = "/tmp";
    game.exe_path = "Setup.exe";
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto res = client.Post("/v1/games/setup-game/launch");
    REQUIRE(res != nullptr);
    CHECK(res->status == 409);
    const auto error = nlohmann::json::parse(res->body, nullptr, false)["error"];
    CHECK(error.value("code", "") == "not_set_up");
    CHECK_FALSE(error.value("message", "").empty());
  }
  {  // POST /v1/games/{id}/launch refuses a command_wrappers entry that isn't on PATH

    model::Game game;
    game.id = "true-game";
    game.name = "true-game";
    game.platform = model::Platform::Native;
    game.status = model::GameStatus::Ready;
    game.install_path = "/bin";
    game.exe_path = "true";
    game.overrides["command_wrappers"] =
        nlohmann::json::array({"this-wrapper-does-not-exist-anywhere-xyz"});
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto res = client.Post("/v1/games/true-game/launch");
    REQUIRE(res != nullptr);
    CHECK(res->status == 400);
    CHECK(res->body.find("wrapper_not_found") != std::string::npos);
  }
  {  // POST /v1/games/{id}/launch splits a multi-token command_wrappers entry into separate argv

    model::Game game;
    game.id = "wrapped-game";
    game.name = "wrapped-game";
    game.platform = model::Platform::Native;
    game.status = model::GameStatus::Ready;
    game.install_path = "/bin";
    game.exe_path = "true";
    // If this weren't split on spaces, exec would look for a binary literally
    // named "sh -c true" and fail with exit 127, so a passing "true" here is
    // only possible if ApplyCommandWrappers actually split it into ["sh",
    // "-c", "true"].
    game.overrides["command_wrappers"] = nlohmann::json::array({"sh -c true"});
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto launched = client.Post("/v1/games/wrapped-game/launch");
    REQUIRE(launched != nullptr);
    CHECK(launched->status == 200);

    REQUIRE(WaitForExit(client, "wrapped-game"));
    CHECK(LastError(client, "wrapped-game").empty());
  }
  {  // POST /v1/games/{id}/launch applies launch.env, and a game's own env wins over it
    httplib::Client client = server.Client();
    // The game's script exits non-zero, which shows as last_error, unless FOO is `expected`.
    const auto launch = [&](const std::string& id, const std::string& expected,
                            std::map<std::string, std::string> env) {
      const fs::path install_dir = TempDir("server-launch-env-" + id);
      WriteEnvCheckScript(install_dir, expected);
      model::Game game;
      game.id = id;
      game.name = id;
      game.platform = model::Platform::Native;
      game.status = model::GameStatus::Ready;
      game.install_path = install_dir.string();
      game.exe_path = "check.sh";  // no +x needed: NativeRunner always runs .sh through sh
      game.env = std::move(env);
      game.overrides["launch.env"] = nlohmann::json::array({"FOO=from-launch-env"});
      REQUIRE(server.games().Upsert(game).has_value());
      auto launched = client.Post("/v1/games/" + id + "/launch");
      REQUIRE(launched != nullptr);
      CHECK(launched->status == 200);
      REQUIRE(WaitForExit(client, id));
      CHECK(LastError(client, id).empty());
    };
    launch("env-game", "from-launch-env", {});
    launch("env-precedence-game", "from-game-env", {{"FOO", "from-game-env"}});
  }
  {  // POST /v1/games/{id}/launch: launch.mangohud loads its layout, off for a game drops
     // launch.env's, and the shader cache is large
    httplib::Client client = server.Client();
    const auto launch = [&](const std::string& id, const std::string& check,
                            nlohmann::json overrides) {
      const fs::path dir = TempDir("server-launch-mangohud-" + id);
      std::ofstream(dir / "check.sh") << "#!/bin/sh\n" << check << " && exit 0 || exit 9\n";
      model::Game game;
      game.id = id;
      game.name = id;
      game.platform = model::Platform::Native;
      game.status = model::GameStatus::Ready;
      game.install_path = dir.string();
      game.exe_path = "check.sh";
      game.overrides = std::move(overrides);
      REQUIRE(server.games().Upsert(game).has_value());
      auto launched = client.Post("/v1/games/" + id + "/launch");
      REQUIRE(launched != nullptr);
      CHECK(launched->status == 200);
      REQUIRE(WaitForExit(client, id));
      CHECK(LastError(client, id).empty());
    };
    launch("mangohud-on", R"([ "$MANGOHUD" = 1 ] && [ "$MANGOHUD_CONFIG" = "preset=1" ])",
           {{"launch.mangohud", true}, {"launch.mangohud_layout", "fps"}});
    launch("mangohud-off", R"([ -z "$MANGOHUD" ])",
           {{"launch.mangohud", false}, {"launch.env", nlohmann::json::array({"MANGOHUD=1"})}});
    launch("shader-cache",
           R"([ -n "$MESA_SHADER_CACHE_MAX_SIZE" ] && [ -d "$MESA_SHADER_CACHE_DIR" ])", {});
  }
  {  // POST /v1/games/{id}/launch with launch.gamemode never blocks or fails the launch

    model::Game game;
    game.id = "gamemode-game";
    game.name = "gamemode-game";
    game.platform = model::Platform::Native;
    game.status = model::GameStatus::Ready;
    game.install_path = "/bin";
    game.exe_path = "true";
    game.overrides["launch.gamemode"] = true;
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto launched = client.Post("/v1/games/gamemode-game/launch");
    REQUIRE(launched != nullptr);
    CHECK(launched->status == 200);

    // Whether a real gamemoded is reachable on this machine or not, the
    // launch itself must always complete cleanly -- GameMode registration is
    // best-effort and must never surface as a launch failure or a crash.
    REQUIRE(WaitForExit(client, "gamemode-game"));
    CHECK(LastError(client, "gamemode-game").empty());
  }
  {  // POST /v1/games/{id}/launch through mira-run populates GET .../log with the game's own output
    const fs::path install_dir = TempDir("server-log-populated-install");
    const fs::path script = install_dir / "run.sh";
    std::ofstream(script) << "#!/bin/sh\necho hello-from-the-game\n";

    model::Game game;
    game.id = "logged-game";
    game.name = "logged-game";
    game.platform = model::Platform::Native;
    game.status = model::GameStatus::Ready;
    game.install_path = install_dir.string();
    game.exe_path = "run.sh";  // no +x needed, see NativeRunner's .sh handling
    REQUIRE(server.games().Upsert(game).has_value());

    httplib::Client client = server.Client();
    auto launched = client.Post("/v1/games/logged-game/launch");
    REQUIRE(launched != nullptr);
    CHECK(launched->status == 200);

    CHECK(WaitForLogContains(client, "logged-game", "hello-from-the-game"));
  }
}

TEST_CASE("Runner deletion removes only an installed build") {
  LiveServer server(TempDir("server-runner"));
  {  // GET /v1/runners/{kind}/schema reflects what each runner actually reads out of runner_config
    httplib::Client client = server.Client();

    auto proton = client.Get("/v1/runners/proton/schema");
    REQUIRE(proton != nullptr);
    CHECK(proton->status == 200);
    CHECK(proton->body.find("\"gameid\"") != std::string::npos);

    auto native = client.Get("/v1/runners/native/schema");
    REQUIRE(native != nullptr);
    CHECK(native->status == 200);
    CHECK(nlohmann::json::parse(native->body).is_array());

    auto bogus = client.Get("/v1/runners/bogus/schema");
    REQUIRE(bogus != nullptr);
    CHECK(bogus->status == 404);
  }
  {  // DELETE /v1/runners/{reference} rejects a kind with no separate builds, or a non-concrete
     // name
    httplib::Client client = server.Client();

    auto native = client.Delete("/v1/runners/native:whatever");
    REQUIRE(native != nullptr);
    CHECK(native->status == 400);
    CHECK(native->body.find("not_a_build") != std::string::npos);

    auto auto_ref = client.Delete("/v1/runners/proton:auto");
    REQUIRE(auto_ref != nullptr);
    CHECK(auto_ref->status == 400);
    CHECK(auto_ref->body.find("invalid_reference") != std::string::npos);
  }
  {  // DELETE /v1/runners/{reference} refuses the system Wine, outside every search root
    // A stand-in system wine first on PATH, so this runs whether or not the machine has Wine.
    const fs::path bin = TempDir("server-runner-delete-outside-bin");
    test::Touch(bin / "wine", "#!/bin/sh\necho wine-9.0\n", /*executable=*/true);
    const test::PathPrepend path(bin);
    httplib::Client client = server.Client();

    auto listed = client.Get("/v1/runners");
    REQUIRE(listed != nullptr);
    REQUIRE(listed->body.find("\"wine:system\"") != std::string::npos);

    auto deleted = client.Delete("/v1/runners/wine:system");
    REQUIRE(deleted != nullptr);
    CHECK(deleted->status == 400);
    CHECK(deleted->body.find("path_outside_root") != std::string::npos);
    CHECK(fs::exists(bin / "wine"));
  }
  {  // DELETE /v1/runners/{reference} removes an installed build's directory
    const fs::path state_dir = TempDir("server-runner-delete-state");
    const fs::path runners_dir = TempDir("server-runner-delete-runners");
    httplib::Client client = server.Client();

    // A minimal directory ProtonRunner::Discover recognizes (proton +
    // toolmanifest.vdf present, version file "<timestamp> <name>").
    const fs::path build_dir = runners_dir / "Fake-Proton-1";
    fs::create_directories(build_dir);
    std::ofstream(build_dir / "proton").close();
    std::ofstream(build_dir / "toolmanifest.vdf").close();
    std::ofstream(build_dir / "version") << "1700000000 Fake-Proton-1";

    auto patched = client.Patch(
        "/v1/config",
        nlohmann::json{{"runner_search_paths", nlohmann::json::array({runners_dir.string()})}}
            .dump(),
        "application/json");
    REQUIRE(patched != nullptr);
    REQUIRE(patched->status == 200);

    // The games set to it, and who picked it for each.
    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    game.runner_ref = "proton:Fake-Proton-1";
    game.runner_config[runner::kAutoPicked] = true;
    REQUIRE(server.games().Upsert(game).has_value());
    game.id = "balatro";
    game.name = "Balatro";
    game.runner_config = nlohmann::json::object();
    REQUIRE(server.games().Upsert(game).has_value());
    auto listed = client.Get("/v1/runners/proton:Fake-Proton-1/games");
    REQUIRE(listed != nullptr);
    REQUIRE(listed->status == 200);
    const nlohmann::json users = nlohmann::json::parse(listed->body);
    REQUIRE(users.size() == 2);
    for (const nlohmann::json& user : users) {
      CHECK(user["picked"] == (user["id"] == "celeste" ? "auto" : "user"));
    }
    auto bad = client.Post("/v1/runners/update",
                           R"({"reference": "proton:Fake-Proton-1", "games": "balatro"})",
                           "application/json");
    REQUIRE(bad != nullptr);
    CHECK(bad->status == 400);

    REQUIRE(fs::exists(build_dir));
    auto deleted = client.Delete("/v1/runners/proton:Fake-Proton-1");
    REQUIRE(deleted != nullptr);
    CHECK(deleted->status == 200);
    CHECK_FALSE(fs::exists(build_dir));
  }
}

TEST_CASE("Moving games plans, moves and refuses while a game is claimed") {
  LiveServer server(TempDir("server-move"));
  {  // The move plan says what moving each game does, and the move does that
    const fs::path library_root = TempDir("server-relocation-library");
    const fs::path elsewhere = TempDir("server-relocation-elsewhere");
    REQUIRE(server.MutableConfig()
                .Set("other_folders", nlohmann::json::array({library_root.string()}))
                .has_value());
    const fs::path prefixes = server.config().GetPath("prefix_root");
    const auto add = [&](const std::string& id, const std::string& source, const fs::path& folder,
                         const fs::path& prefix) {
      test::Touch(folder / "game.exe");
      if (!prefix.empty()) test::Touch(prefix / "system.reg");
      model::Game game;
      game.id = id;
      game.name = id;
      game.source = source;
      game.install_path = folder.string();
      game.data_dir = prefix.string();
      game.exe_path = "game.exe";
      game.status = model::GameStatus::Ready;
      REQUIRE(server.games().Upsert(game).has_value());
    };
    add("loose", "manual", elsewhere / "Loose", prefixes / "loose");
    add("steam-400", "steam", elsewhere / "Portal", elsewhere / "compatdata" / "400");
    add("inside", "manual", prefixes / "inside" / "drive_c" / "Games" / "Inside",
        prefixes / "inside");
    add("pair-a", "manual", elsewhere / "Pair", {});
    add("pair-b", "manual", elsewhere / "Pair" / "B", {});

    httplib::Client client = server.Client();
    auto res = client.Post("/v1/games/relocation",
                           R"({"ids": ["loose", "steam-400", "inside", "pair-a", "nope"]})",
                           "application/json");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    std::map<std::string, nlohmann::json> plan;
    for (const auto& entry : nlohmann::json::parse(res->body)) plan[entry["id"]] = entry;
    CHECK(plan.size() == 5);
    CHECK(plan["nope"]["error"]["code"] == "game_not_found");

    CHECK(plan["loose"]["files"]["action"] == "move");
    CHECK(plan["loose"]["files"]["from"] == (elsewhere / "Loose").string());
    CHECK(fs::path(plan["loose"]["files"]["to"].get<std::string>()).parent_path() == library_root);
    CHECK(plan["loose"]["files"]["copies"] == false);
    CHECK(plan["loose"]["prefix"]["action"] == "in_place");
    CHECK(plan["steam-400"]["files"]["action"] == "stay");
    CHECK_FALSE(plan["steam-400"]["files"]["reason"].get<std::string>().empty());
    CHECK(plan["steam-400"]["prefix"]["action"] == "stay");
    CHECK(plan["inside"]["files"]["action"] == "follow");
    CHECK(plan["pair-a"]["error"]["code"] == "shared_folder");
    // Planning moves nothing.
    CHECK(fs::exists(elsewhere / "Loose" / "game.exe"));

    const auto job = AwaitJob(client, client.Post("/v1/games/loose/relocate"));
    REQUIRE(job["state"] == "finished");
    CHECK(server.games().Find("loose")->install_path ==
          plan["loose"]["files"]["to"].get<std::string>());
    CHECK(server.games().Find("loose")->data_dir == (prefixes / "loose").string());
  }
  {  // POST /v1/library/relocate with ids moves only those games
    const fs::path library_root = TempDir("server-relocate-ids-library");
    const fs::path elsewhere = TempDir("server-relocate-ids-elsewhere");
    REQUIRE(server.MutableConfig()
                .Set("other_folders", nlohmann::json::array({library_root.string()}))
                .has_value());

    for (const char* id : {"picked", "left"}) {
      fs::create_directories(elsewhere / id);
      std::ofstream(elsewhere / id / "run.sh") << "#!/bin/sh\n";
      model::Game game;
      game.id = id;
      game.name = id;
      game.source = "manual";
      game.platform = model::Platform::Native;
      game.install_path = (elsewhere / id).string();
      game.exe_path = "run.sh";
      REQUIRE(server.games().Upsert(game).has_value());
    }

    httplib::Client client = server.Client();
    const auto job = AwaitJob(client, client.Post("/v1/library/relocate?job=my-move",
                                                  R"({"ids": ["picked"]})", "application/json"));
    CHECK(job["id"] == "my-move");  // the client's own token, so it can listen before the reply
    REQUIRE(job["state"] == "finished");
    const auto& body = job["result"];
    CHECK(body["moved"] == 1);
    CHECK(body["failed"] == 0);

    CHECK(fs::path(server.games().Find("picked")->install_path).parent_path() == library_root);
    CHECK(server.games().Find("left")->install_path == (elsewhere / "left").string());
    CHECK(fs::exists(elsewhere / "left" / "run.sh"));
  }
  {  // Cancelling a batch move stops it between games: the one in hand finishes, the rest stay
    const fs::path library_root = TempDir("server-relocate-cancel-library");
    const fs::path elsewhere = TempDir("server-relocate-cancel-elsewhere");
    REQUIRE(server.MutableConfig()
                .Set("other_folders", nlohmann::json::array({library_root.string()}))
                .has_value());
    for (const char* id : {"cancel-a", "cancel-b", "cancel-c"}) {
      test::Touch(elsewhere / id / "run.sh", "#!/bin/sh\n", /*executable=*/true);
      model::Game game;
      game.id = id;
      game.name = id;
      game.source = "manual";
      game.platform = model::Platform::Native;
      game.install_path = (elsewhere / id).string();
      game.exe_path = "run.sh";
      REQUIRE(server.games().Upsert(game).has_value());
    }
    httplib::Client client = server.Client();
    auto folders = server.games().LockFolders();  // holds the first move until the cancel is in
    const auto started =
        client.Post("/v1/library/relocate?job=cancel-move",
                    R"({"ids": ["cancel-a", "cancel-b", "cancel-c"]})", "application/json");
    REQUIRE(started != nullptr);
    REQUIRE(test::WaitUntil([&] {
      const auto job = client.Get("/v1/jobs/cancel-move");
      return job != nullptr && nlohmann::json::parse(job->body).value("total", 0) > 0;
    }));
    REQUIRE(client.Post("/v1/jobs/cancel-move/cancel") != nullptr);
    folders.unlock();
    const auto job = AwaitJob(client, started);
    CHECK(job["state"] == "cancelled");
    CHECK(job["error"]["code"] == "cancelled");
    int moved = 0;
    for (const char* id : {"cancel-a", "cancel-b", "cancel-c"})
      moved += fs::path(server.games().Find(id)->install_path).parent_path() == library_root;
    CHECK(moved == 1);
  }
  {  // A game can't launch while it's being moved, and can't be moved while it's launching
    const fs::path library_root = TempDir("server-claim-library");
    const fs::path elsewhere = TempDir("server-claim-elsewhere");
    REQUIRE(server.MutableConfig()
                .Set("other_folders", nlohmann::json::array({library_root.string()}))
                .has_value());
    test::Touch(elsewhere / "Game" / "run.sh", "#!/bin/sh\n", /*executable=*/true);
    model::Game game;
    game.id = "game";
    game.name = "Game";
    game.source = "manual";
    game.platform = model::Platform::Native;
    game.status = model::GameStatus::Ready;
    game.install_path = (elsewhere / "Game").string();
    game.exe_path = "run.sh";
    REQUIRE(server.games().Upsert(game).has_value());
    httplib::Client client = server.Client();

    {
      const auto moving = server.services().Claim("game", "moved");
      REQUIRE(moving.has_value());
      auto launch = client.Post("/v1/games/game/launch");
      REQUIRE(launch != nullptr);
      CHECK(launch->status == 409);
      CHECK(nlohmann::json::parse(launch->body)["error"]["code"] == "game_busy");
    }
    {  // Saves work and a move of one game exclude each other, and a running job is an operation
      const auto moving = server.services().Claim("game", "moved");
      REQUIRE(moving.has_value());
      CHECK(server.services().BackUpSaves("game", "manual").error().code == "game_busy");
    }
    {
      const auto saving = server.services().Claim("game", "saves");
      REQUIRE(saving.has_value());
      CHECK(server.services().Claim("game", "moved").error().code == "saves_busy");
      const auto release = std::make_shared<std::atomic<bool>>(false);
      const std::string moving_job = server.services().jobs.Start(
          "relocate", "game", "Moving",
          [release](api::JobRegistry::Progress& progress) -> Result<nlohmann::json> {
            progress.Report(2, 5, "two", "items");
            while (!*release) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return nlohmann::json::object();
          });
      REQUIRE(test::WaitUntil([&] {
        const auto operations = client.Get("/v1/operations");
        return operations != nullptr && operations->body.find("two") != std::string::npos;
      }));
      const auto listed = nlohmann::json::parse(client.Get("/v1/operations")->body)["operations"];
      const auto found = std::ranges::find(listed, moving_job, [](const nlohmann::json& entry) {
        return entry["id"].get<std::string>();
      });
      REQUIRE(found != listed.end());
      CHECK((*found)["kind"] == "relocate");
      CHECK((*found)["game_id"] == "game");
      CHECK((*found)["state"] == "running");
      CHECK((*found)["done"] == 2);
      CHECK((*found)["total"] == 5);
      CHECK((*found)["unit"] == "items");
      CHECK((*found)["cancellable"] == true);
      *release = true;
      REQUIRE(test::WaitUntil([&] {
        return server.services().jobs.Find(moving_job)->value("state", "") != "running";
      }));
    }
    {
      const auto launching = server.services().Claim("game", "launched");
      REQUIRE(launching.has_value());
      const auto job = AwaitJob(client, client.Post("/v1/games/game/relocate"));
      CHECK(job["state"] == "failed");
      CHECK(job["error"]["code"] == "game_busy");
      CHECK(fs::exists(elsewhere / "Game" / "run.sh"));
    }
  }
}

TEST_CASE("Adding games by hand classifies and sets them up") {
  LiveServer server(TempDir("server-manual"));
  {  // POST /v1/games/manual adds a ready native game outside any configured library root
    const fs::path outside_dir = TempDir("server-manual-add-outside");
    std::ofstream(outside_dir / "game") << "not really an exe";

    httplib::Client client = server.Client();
    const nlohmann::json body = {{"install_path", outside_dir.string()}, {"exe_path", "game"}};
    auto res = client.Post("/v1/games/manual", body.dump(), "application/json");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);

    const auto parsed = nlohmann::json::parse(res->body, nullptr, false);
    CHECK(parsed.value("status", "") == "ready");
    CHECK(parsed.value("platform", "") == "native");
    CHECK(parsed.value("install_path", "") == outside_dir.string());
    CHECK(parsed.value("exe_path", "") == "game");
    CHECK(parsed.value("source", "") == "manual");

    const std::string id = parsed.value("id", "");
    REQUIRE_FALSE(id.empty());
    CHECK(server.games().Find(id).has_value());

    // A name in another script keeps its letters in the id, which works in a path.
    const fs::path other_dir = TempDir("server-manual-add-named");
    std::ofstream(other_dir / "game") << "not really an exe";
    const nlohmann::json named = {
        {"install_path", other_dir.string()}, {"exe_path", "game"}, {"name", "Ведьмак 3"}};
    res = client.Post("/v1/games/manual", named.dump(), "application/json");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    CHECK(nlohmann::json::parse(res->body).value("id", "") == "ведьмак-3");
    res = client.Get("/v1/games/%D0%B2%D0%B5%D0%B4%D1%8C%D0%BC%D0%B0%D0%BA-3");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);
  }
  {  // Adding by hand: classify names a folder's programs and installers, and app tags it
    const fs::path folder = TempDir("server-add-by-hand-game");
    test::Touch(folder / "Nine Sols.exe", std::string(64, 'x'));
    test::Touch(folder / "tools" / "crashhandler.exe", std::string(64, 'x'));
    httplib::Client client = server.Client();
    const auto classify = [&](const fs::path& path) {
      auto res = client.Post("/v1/library/import/classify",
                             nlohmann::json{{"path", path.string()}}.dump(), "application/json");
      REQUIRE(res != nullptr);
      REQUIRE(res->status == 200);
      return nlohmann::json::parse(res->body);
    };

    const nlohmann::json game = classify(folder);
    REQUIRE(game["programs"].size() == 1);                  // the crash handler isn't offered
    CHECK(game["programs"][0]["path"] == "Nine Sols.exe");  // the name match, scored as a scan does
    CHECK(game["programs"][0]["platform"] == "windows");
    CHECK(game["installer"] == false);

    const fs::path msi = TempDir("server-add-by-hand-setup") / "setup.msi";
    test::Touch(msi, "msi");
    const nlohmann::json setup = classify(msi);
    REQUIRE(setup["programs"].size() == 1);
    CHECK(setup["programs"][0]["path"] == "setup.msi");
    CHECK(setup["installer"] == true);

    const fs::path tool = TempDir("server-add-by-hand-app");
    test::Touch(tool / "tool", "#!/bin/sh\n", /*executable=*/true);
    auto added = client.Post(
        "/v1/games/manual",
        nlohmann::json{{"install_path", tool.string()}, {"exe_path", "tool"}, {"app", true}}.dump(),
        "application/json");
    REQUIRE(added != nullptr);
    REQUIRE(added->status == 200);
    const auto record = nlohmann::json::parse(added->body);
    CHECK(std::ranges::contains(record["tags"], nlohmann::json("app")));

    // Winetricks' log in the prefix lists what's installed, each verb once.
    model::Game windows = *server.games().Find(record["id"]);
    windows.data_dir = TempDir("server-add-by-hand-prefix").string();
    test::Touch(fs::path(windows.data_dir) / "winetricks.log", "vcrun2022\ncorefonts\nvcrun2022\n");
    REQUIRE(server.games().Upsert(windows).has_value());
    auto verbs = client.Get("/v1/games/" + windows.id + "/tricks");
    REQUIRE(verbs != nullptr);
    CHECK(nlohmann::json::parse(verbs->body)["installed"] ==
          nlohmann::json::array({"vcrun2022", "corefonts"}));
  }
  {  // POST /v1/games/manual answers a Windows game at once and sets up its prefix in the
     // background
    const fs::path folder = TempDir("server-manual-windows-game");
    std::ofstream(folder / "Game.exe") << "not really an exe";

    httplib::Client client = server.Client();
    const nlohmann::json body = {{"install_path", folder.string()}, {"exe_path", "Game.exe"}};
    auto res = client.Post("/v1/games/manual", body.dump(), "application/json");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    const auto added = nlohmann::json::parse(res->body);
    CHECK(added["status"] == "setting_up");

    // No runner in the test environment, so the setup ends broken, but it ends.
    const std::string id = added["id"];
    CHECK(test::WaitUntil(
        [&] { return server.games().Find(id)->status != model::GameStatus::SettingUp; }));
  }
  {  // POST /v1/games/manual refuses a platform Mira can't run instead of adding the game
    const fs::path folder = TempDir("server-manual-bad-platform-game");
    std::ofstream(folder / "game") << "not really an exe";

    httplib::Client client = server.Client();
    const size_t known = server.games().All().size();
    const nlohmann::json body = {
        {"install_path", folder.string()}, {"exe_path", "game"}, {"platform", "macos"}};
    auto res = client.Post("/v1/games/manual", body.dump(), "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 400);
    CHECK(server.games().All().size() == known);
  }
  {  // POST /v1/games/manual re-adding a Windows game as native keeps its prefix link
    const fs::path folder = TempDir("server-manual-readd-native");
    test::Touch(folder / "game", "x", /*executable=*/true);
    httplib::Client client = server.Client();
    const auto add = [&](const char* platform) {
      const nlohmann::json body = {
          {"install_path", folder.string()}, {"exe_path", "game"}, {"platform", platform}};
      auto res = client.Post("/v1/games/manual", body.dump(), "application/json");
      REQUIRE(res != nullptr);
      REQUIRE(res->status == 200);
      return nlohmann::json::parse(res->body)["id"].get<std::string>();
    };
    const std::string id = add("windows");
    CHECK(test::WaitUntil(
        [&] { return server.games().Find(id)->status != model::GameStatus::SettingUp; }));
    const std::string prefix = server.games().Find(id)->data_dir;
    REQUIRE_FALSE(prefix.empty());
    CHECK(add("native") == id);
    CHECK(server.games().Find(id)->data_dir == prefix);
  }
  {  // POST /v1/games/manual adds each AppImage in a shared folder as its own game, named after it
    const fs::path applications = TempDir("server-manual-applications");
    const size_t known = server.games().All().size();
    test::Touch(applications / "Eden.AppImage", "appimage", /*executable=*/true);
    test::Touch(applications / "osu.AppImage", "appimage", /*executable=*/true);

    httplib::Client client = server.Client();
    const auto add = [&](const fs::path& folder, const std::string& exe) {
      const nlohmann::json body = {{"install_path", folder.string()}, {"exe_path", exe}};
      auto res = client.Post("/v1/games/manual", body.dump(), "application/json");
      REQUIRE(res != nullptr);
      REQUIRE(res->status == 200);
    };
    // Adding them again updates each one rather than adding copies.
    for (int pass = 0; pass < 2; ++pass) {
      for (const char* file : {"Eden.AppImage", "osu.AppImage"}) add(applications, file);
    }
    REQUIRE(server.games().All().size() == known + 2);
    CHECK(server.games().Find("eden").has_value());
    CHECK(server.games().Find("osu").has_value());

    // A folder of its own is one game, whichever of its programs is picked.
    const fs::path celeste = TempDir("server-manual-celeste");
    test::Touch(celeste / "Celeste", "elf", /*executable=*/true);
    test::Touch(celeste / "Celeste.bin.x86_64", "elf", /*executable=*/true);
    add(celeste, "Celeste");
    add(celeste, "Celeste.bin.x86_64");
    REQUIRE(server.games().All().size() == known + 3);
    CHECK(server.games().FindByInstallPath(celeste.string())->exe_path == "Celeste.bin.x86_64");
  }
  {  // POST /v1/games/manual with is_installer=true creates a game to install
    const fs::path outside_dir = TempDir("server-manual-add-installer-outside");
    std::ofstream(outside_dir / "Setup.exe") << "not really an installer";

    httplib::Client client = server.Client();
    const nlohmann::json body = {
        {"install_path", outside_dir.string()}, {"exe_path", "Setup.exe"}, {"is_installer", true}};
    auto res = client.Post("/v1/games/manual", body.dump(), "application/json");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);

    const auto parsed = nlohmann::json::parse(res->body, nullptr, false);
    CHECK(parsed.value("status", "") == "not_set_up");
    CHECK(parsed.value("setup", "") == "install");
    CHECK(parsed.value("platform", "") == "windows");
    CHECK(parsed.value("last_error", "x").empty());
    // The installer runs in the game's prefix, so it needs one before it can run.
    CHECK_FALSE(parsed.value("data_dir", "").empty());

    // Added again as the game's program, it no longer waits to install.
    const nlohmann::json program = {{"install_path", outside_dir.string()},
                                    {"exe_path", "Setup.exe"}};
    auto again = client.Post("/v1/games/manual", program.dump(), "application/json");
    REQUIRE(again != nullptr);
    const auto readded = nlohmann::json::parse(again->body);
    CHECK(readded.value("id", "") == parsed.value("id", ""));
    CHECK(readded.value("setup", "x").empty());
  }
  {  // POST /v1/games/manual to the same install_path updates rather than duplicates
    const fs::path outside_dir = TempDir("server-manual-add-dup-outside");
    std::ofstream(outside_dir / "game") << "not really an exe";

    httplib::Client client = server.Client();
    const nlohmann::json body = {
        {"install_path", outside_dir.string()}, {"exe_path", "game"}, {"name", "First Name"}};
    const size_t known = server.games().All().size();
    auto first = client.Post("/v1/games/manual", body.dump(), "application/json");
    REQUIRE(first != nullptr);
    REQUIRE(first->status == 200);
    const std::string id = nlohmann::json::parse(first->body).value("id", "");

    const nlohmann::json second_body = {
        {"install_path", outside_dir.string()}, {"exe_path", "game"}, {"name", "Second Name"}};
    auto second = client.Post("/v1/games/manual", second_body.dump(), "application/json");
    REQUIRE(second != nullptr);
    REQUIRE(second->status == 200);
    const auto parsed = nlohmann::json::parse(second->body, nullptr, false);
    CHECK(parsed.value("id", "") == id);
    CHECK(parsed.value("name", "") == "Second Name");
    CHECK(server.games().All().size() == known + 1);
  }
}

TEST_CASE("Setting a game up confirms, adopts and looks up art") {
  LiveServer server(TempDir("server-setup"));
  {  // POST /v1/games/{id}/confirm sets a game up with the user's answers, once
    const fs::path dir = TempDir("server-finish-install-game");
    std::ofstream(dir / "setup.exe") << "installer";

    model::Game game;
    game.id = "pending";
    game.name = "Pending";
    game.install_path = dir.string();
    game.exe_path = "setup.exe";
    game.status = model::GameStatus::NotSetUp;
    game.setup = model::SetupStep::Install;
    game.candidates = {{.rel_path = "setup.exe", .is_installer = true}};
    REQUIRE(server.games().Upsert(game));

    httplib::Client client = server.Client();
    // Still an installer: it waits for it to be run, under the name given.
    auto res = client.Post("/v1/games/pending/confirm", R"({"name": "Hades"})", "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);
    auto game_now = server.games().Find("pending");
    CHECK(model::WaitsFor(*game_now, model::SetupStep::Install));
    CHECK(game_now->name == "Hades");

    res =
        client.Post("/v1/games/pending/confirm", R"({"exe_path": "missing"})", "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 409);

    test::Touch(dir / "hades", "", /*executable=*/true);
    res = client.Post("/v1/games/pending/confirm",
                      R"({"exe_path": "hades", "app": true, "steam_appid": 1145360})",
                      "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);
    game_now = server.games().Find("pending");
    CHECK(game_now->status == model::GameStatus::Ready);
    CHECK(game_now->setup == model::SetupStep::None);
    CHECK(game_now->exe_path == "hades");
    CHECK(game_now->overrides["metadata.steam_appid"] == 1145360);
    CHECK(std::ranges::contains(game_now->tags, "app"));
    CHECK(library::Identify(server.config(), *game_now).steam_appid == "1145360");
    // 0 is the user's "not on Steam", which a guess by name or title doesn't undo.
    model::Game other = *game_now;
    other.status = model::GameStatus::NotSetUp;
    other.steam_match = "1145360";
    REQUIRE(library::ConfirmSetup(server.config(), server.games(), other, {.steam_appid = 0}));
    CHECK(library::Identify(server.config(), other).steam_from == "none");
    CHECK(library::Identify(server.config(), other).steam_appid.empty());

    res = client.Post("/v1/games/pending/confirm");
    REQUIRE(res != nullptr);
    CHECK(res->status == 409);
  }
  {  // POST /v1/games/{id}/confirm adopts the folder of a program installed in the prefix
    const fs::path prefix = TempDir("server-adopt-install-prefix");
    const fs::path app = prefix / "drive_c" / "Program Files" / "App";
    fs::create_directories(app);
    std::ofstream(app / "app.exe") << "app";
    const fs::path dir = TempDir("server-adopt-install-game");
    std::ofstream(dir / "App-Setup.exe") << "installer";

    model::Game game;
    game.id = "adopt";
    game.name = "Adopt";
    game.install_path = dir.string();
    game.exe_path = "App-Setup.exe";
    game.data_dir = prefix.string();
    game.platform = model::Platform::Windows;
    game.status = model::GameStatus::NotSetUp;
    game.setup = model::SetupStep::Install;
    REQUIRE(server.games().Upsert(game));

    httplib::Client client = server.Client();
    auto res = client.Post("/v1/games/adopt/confirm",
                           nlohmann::json{{"exe_path", (app / "app.exe").string()}}.dump(),
                           "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);
    const auto adopted = server.games().Find("adopt");
    REQUIRE(adopted);
    CHECK(adopted->install_path == app.string());
    CHECK(adopted->exe_path == "app.exe");
  }
  {  // Confirming looks up the moved game's art only while automatic metadata is on
    // No SteamGridDB key and no Steam lookup, so each fetch that runs fails offline with
    // game.metadata_failed.
    REQUIRE(server.MutableConfig().Set("metadata.steam_by_name", false).has_value());
    httplib::Client client = server.Client();

    const auto adopt = [&](const std::string& id) {
      const fs::path prefix = TempDir("server-adopt-metadata-" + id);
      const fs::path app = prefix / "drive_c" / "Program Files" / "App";
      fs::create_directories(app);
      std::ofstream(app / "app.exe") << "app";
      model::Game game;
      game.id = id;
      game.name = "Setup";
      game.install_path = TempDir("server-adopt-metadata-game-" + id).string();
      game.exe_path = "Setup.exe";
      game.data_dir = prefix.string();
      game.platform = model::Platform::Windows;
      game.status = model::GameStatus::NotSetUp;
      game.setup = model::SetupStep::Install;
      REQUIRE(server.games().Upsert(game));
      auto res = client.Post("/v1/games/" + id + "/confirm",
                             nlohmann::json{{"exe_path", (app / "app.exe").string()}}.dump(),
                             "application/json");
      REQUIRE(res != nullptr);
      REQUIRE(res->status == 200);
      server.services().fetches.WaitIdle();
      return std::ranges::any_of(server.events().Since(0), [&](const model::Event& event) {
        return event.type == "game.metadata_failed" &&
               event.payload.value("id", std::string()) == id;
      });
    };

    REQUIRE(server.MutableConfig().Set("metadata.fetch", false).has_value());
    CHECK_FALSE(adopt("off"));
    REQUIRE(server.MutableConfig().Set("metadata.fetch", true).has_value());
    CHECK(adopt("on"));
  }
  {  // POST /v1/games/{id}/install refuses a game with no installer to run
    model::Game game;
    game.id = "done";
    game.name = "Done";
    game.status = model::GameStatus::Ready;
    REQUIRE(server.games().Upsert(game));

    httplib::Client client = server.Client();
    auto res = client.Post("/v1/games/done/install");
    REQUIRE(res != nullptr);
    CHECK(res->status == 409);
  }
  {  // GET /v1/games/{id}/installer describes a hand-picked file; progress is idle before any
     // install
    const fs::path dir = TempDir("server-installer-info-game");
    std::ofstream(dir / "picked.exe") << "...Inno Setup...";

    model::Game game;
    game.id = "pick";
    game.name = "Pick";
    game.install_path = dir.string();
    game.status = model::GameStatus::NotSetUp;
    game.setup = model::SetupStep::Install;
    REQUIRE(server.games().Upsert(game));

    httplib::Client client = server.Client();
    auto res = client.Get("/v1/games/pick/installer", httplib::Params{{"path", "picked.exe"}},
                          httplib::Headers{});
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    const auto parsed = nlohmann::json::parse(res->body);
    CHECK(parsed.value("format", "") == "inno");
    CHECK(parsed.value("silent", false));

    res = client.Get("/v1/games/pick/install/progress");
    REQUIRE(res != nullptr);
    CHECK(nlohmann::json::parse(res->body).value("state", "") == "idle");
  }
}

TEST_CASE("Settings merge, mask secrets, announce changes and apply per game") {
  LiveServer server(TempDir("server-settings"));
  {  // PATCH /v1/config merges the frontend table, and a null deletes that key
    httplib::Client client = server.Client();

    auto set =
        client.Patch("/v1/config", R"({"frontend": {"tile_radius": 4, "theme": "mira-dark"}})",
                     "application/json");
    REQUIRE(set != nullptr);
    REQUIRE(set->status == 200);
    auto cleared =
        client.Patch("/v1/config", R"({"frontend": {"tile_radius": null}})", "application/json");
    REQUIRE(cleared != nullptr);
    REQUIRE(cleared->status == 200);

    auto config = client.Get("/v1/config");
    REQUIRE(config != nullptr);
    const nlohmann::json frontend = nlohmann::json::parse(config->body)["frontend"];
    CHECK_FALSE(frontend.contains("tile_radius"));
    CHECK(frontend.value("theme", "") == "mira-dark");
  }
  {  // A settings change is announced with the changed keys, the frontend table and the new
     // values, never a secret's
    httplib::Client client = server.Client();
    const std::int64_t before = server.events().LatestId();

    auto set = client.Patch("/v1/config",
                            R"({"steamgriddb": {"api_key": "secret-key"}, "launch":
                                {"stop_timeout_s": 7}, "frontend": {"theme": "mira-light"}})",
                            "application/json");
    REQUIRE(set != nullptr);
    REQUIRE(set->status == 200);
    auto reset = client.Post("/v1/config/reset?key=steamgriddb.api_key");
    REQUIRE(reset != nullptr);
    REQUIRE(reset->status == 200);

    std::vector<nlohmann::json> changes;
    for (const model::Event& event : server.events().Since(before)) {
      if (event.type == "config.changed") changes.push_back(event.payload);
    }
    REQUIRE(changes.size() == 2);
    const std::set<std::string> keys = changes[0]["keys"];
    CHECK(keys ==
          std::set<std::string>{"steamgriddb.api_key", "launch.stop_timeout_s", "frontend"});
    CHECK(changes[0]["frontend"].value("theme", "") == "mira-light");
    CHECK(changes[0]["values"]["launch.stop_timeout_s"] == 7);
    CHECK(changes[0].dump().find("secret-key") == std::string::npos);
    CHECK(changes[1]["keys"] == nlohmann::json::array({"steamgriddb.api_key"}));
  }
  {  // GET /v1/config and a game's settings leave secrets out, and say which are set
    httplib::Client client = server.Client();
    const auto config = [&](const char* path) { return GetJson(client, path); };
    CHECK(config("/v1/config")["secrets_set"] == nlohmann::json::array());

    REQUIRE(client
                .Patch("/v1/config", R"({"steamgriddb": {"api_key": "secret-key"}})",
                       "application/json")
                ->status == 200);
    const nlohmann::json masked = config("/v1/config");
    CHECK(masked.dump().find("secret-key") == std::string::npos);
    CHECK(masked["steamgriddb"]["api_key"] == "");
    CHECK(masked["secrets_set"] == nlohmann::json::array({"steamgriddb.api_key"}));
    CHECK(config("/v1/config?reveal=1")["steamgriddb"]["api_key"] == "secret-key");

    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    REQUIRE(server.games().Upsert(game));
    const nlohmann::json per_game = config("/v1/games/celeste/config");
    CHECK(per_game.dump().find("secret-key") == std::string::npos);
    CHECK(per_game["steamgriddb.api_key"]["set"] == true);
    CHECK(per_game["steam.web_api_key"]["set"] == false);

    REQUIRE(client.Post("/v1/config/reset?key=steamgriddb.api_key")->status == 200);
    CHECK(config("/v1/config")["secrets_set"] == nlohmann::json::array());
  }
  {  // A game's settings override the global ones, all or nothing, until set back to null
    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    REQUIRE(server.games().Upsert(game));
    httplib::Client client = server.Client();
    const auto setting = [&](const std::string& key) {
      return GetJson(client, "/v1/games/celeste/config")[key];
    };
    const auto patch = [&](const std::string& body) {
      auto res = client.Patch("/v1/games/celeste/config", body, "application/json");
      REQUIRE(res != nullptr);
      return res->status;
    };

    const config::Schema& schema = config::Schema::Instance();
    const bool gamemode = !schema.Find("launch.gamemode")->default_value.get<bool>();
    const std::int64_t log_mb =
        schema.Find("launch.log_max_mb")->default_value.get<std::int64_t>() + 5;
    CHECK(patch(nlohmann::json{{"launch.gamemode", gamemode}, {"launch.log_max_mb", log_mb}}
                    .dump()) == 200);
    CHECK(setting("launch.gamemode")["layer"] == "game");
    CHECK(setting("launch.gamemode")["value"] == gamemode);
    CHECK_FALSE(setting("other_folders")["overridable"].get<bool>());

    // A daemon-wide key in the batch rejects all of it.
    CHECK(patch(nlohmann::json{{"launch.log_max_mb", log_mb + 1},
                               {"other_folders", nlohmann::json::array()}}
                    .dump()) == 400);
    CHECK(setting("launch.log_max_mb")["value"] == log_mb);

    CHECK(patch(R"({"launch.gamemode": null})") == 200);
    CHECK(setting("launch.gamemode")["layer"] != "game");

    // An override typed equal to the setting stays pinned when the setting changes.
    REQUIRE(server.MutableConfig().Set("launch.log_max_mb", log_mb + 2));
    CHECK(patch(nlohmann::json{{"launch.log_max_mb", log_mb + 2}}.dump()) == 200);
    CHECK(setting("launch.log_max_mb")["layer"] == "game");
    REQUIRE(server.MutableConfig().Set("launch.log_max_mb", log_mb + 3));
    CHECK(setting("launch.log_max_mb")["value"] == log_mb + 2);

    auto missing = client.Get("/v1/games/nope/config");
    REQUIRE(missing != nullptr);
    CHECK(missing->status == 404);
  }
  {  // A game's settings say which of them it can use
    model::Game steam;
    steam.id = "steam-1145360";
    steam.name = "Hades";
    steam.source = "steam";
    steam.platform = model::Platform::Windows;
    REQUIRE(server.games().Upsert(steam));
    model::Game local;
    local.id = "celeste";
    local.name = "Celeste";
    local.platform = model::Platform::Native;
    REQUIRE(server.games().Upsert(local));
    httplib::Client client = server.Client();
    const auto config = [&](const std::string& id) {
      return GetJson(client, "/v1/games/" + id + "/config");
    };
    const nlohmann::json for_steam = config("steam-1145360");
    const nlohmann::json for_local = config("celeste");
    CHECK(for_steam["steam.launch_mode"]["applies"] == true);
    CHECK(for_local["steam.launch_mode"]["applies"] == false);
    CHECK(for_steam["launch.follow_system_theme"]["applies"] == true);
    CHECK(for_local["launch.follow_system_theme"]["applies"] == false);
    CHECK(for_steam["metadata.steam_appid"]["applies"] == false);
    CHECK(for_local["launch.gamemode"]["applies"] == true);
    CHECK_FALSE(for_local["other_folders"].contains("applies"));
  }
  {  // Resetting one setting leaves the others alone
    // Only a single key here: a full reset would also reset the test's isolation.
    httplib::Client client = server.Client();
    auto set =
        client.Patch("/v1/config", R"({"scan": {"delay_s": 9}, "launch": {"log_max_mb": 6}})",
                     "application/json");
    REQUIRE(set != nullptr);
    REQUIRE(set->status == 200);

    auto reset = client.Post("/v1/config/reset?key=scan.delay_s");
    REQUIRE(reset != nullptr);
    CHECK(reset->status == 200);
    CHECK(server.config().GetDouble("scan.delay_s") ==
          config::Schema::Instance().Find("scan.delay_s")->default_value.get<double>());
    CHECK(server.config().GetInt("launch.log_max_mb") == 6);

    auto unknown = client.Post("/v1/config/reset?key=no.such.key");
    REQUIRE(unknown != nullptr);
    CHECK(unknown->status == 400);
  }
  {  // Every setting the schema offers per game is one a game's settings accept
    // The GUI builds its settings pages from the schema, so what it lists must be what mirad takes.
    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    REQUIRE(server.games().Upsert(game));
    httplib::Client client = server.Client();

    const auto schema = GetJson(client, "/v1/config/schema");
    REQUIRE_FALSE(schema.empty());
    nlohmann::json per_game = nlohmann::json::object();
    for (const auto& entry : schema) {
      INFO("key: ", entry.value("key", ""));
      for (const char* field :
           {"key", "label", "type", "default", "scope", "category", "group", "group_label"}) {
        CHECK(entry.contains(field));
      }
      const std::string scope = entry.value("scope", "");
      CHECK((scope == "global" || scope == "per_game" || scope == "game_only"));
      if (scope != "global") per_game[entry["key"].get<std::string>()] = entry["default"];
    }
    REQUIRE_FALSE(per_game.empty());

    auto patched = client.Patch("/v1/games/celeste/config", per_game.dump(), "application/json");
    REQUIRE(patched != nullptr);
    INFO(patched->body);
    CHECK(patched->status == 200);
  }
}

TEST_CASE("An installer on a disc gets its prefix off the disc, silent or shown") {
  const fs::path state = TempDir("server-install-disc");
  // A stand-in Wine whose installer writes the game to its /DIR= (C: being the prefix's drive_c),
  // or to Program Files without one.
  test::Touch(
      state / "runners" / "wine" / "wine-9.0-amd64" / "bin" / "wine",
      "#!/bin/sh\ncase \"$1\" in\n  --version) echo wine-9.0 ;;\n"
      "  wineboot) mkdir -p \"$WINEPREFIX/drive_c\" ;;\n  reg) ;;\n"
      "  *) dir=\"$WINEPREFIX/drive_c/Program Files/Disc Game\"\n"
      "     for a in \"$@\"; do case \"$a\" in /DIR=C:*) dir=\"$WINEPREFIX/drive_c/$(printf %s "
      "\"${a#/DIR=C:}\" | tr '\\\\' /)\" ;; esac; done\n"
      "     mkdir -p \"$dir\" && head -c 300000 /dev/zero > \"$dir/DiscGame.exe\" ;;\nesac\n",
      /*executable=*/true);
  LiveServer server(state);
  REQUIRE(server.MutableConfig().Set("default_runner.windows", "wine:wine-9.0-amd64"));
  REQUIRE(server.MutableConfig().Set("install.runner", "wine:wine-9.0-amd64"));
  const fs::path root = state / "Games";
  fs::create_directories(root);
  REQUIRE(server.MutableConfig().Set("other_folders", nlohmann::json::array({root.string()})));
  const fs::path disc = TempDir("server-install-disc-media");
  test::Touch(disc / "setup.exe", "...Inno Setup...");
  const auto add = [&](const std::string& id) {
    model::Game game;
    game.id = id;
    game.name = "Disc Game";
    game.platform = model::Platform::Windows;
    game.install_path = disc.string();
    game.exe_path = "setup.exe";
    game.data_dir = (disc / "prefix").string();  // where it landed before: on the disc
    game.status = model::GameStatus::NotSetUp;
    game.setup = model::SetupStep::Install;
    REQUIRE(server.games().Upsert(game));
  };
  add("quiet");
  add("shown");
  httplib::Client client = server.Client();

  auto info = client.Get("/v1/games/quiet/installer");
  REQUIRE(info != nullptr);
  const auto targets = nlohmann::json::parse(info->body)["targets"];
  REQUIRE_FALSE(targets.empty());
  CHECK(targets[0].value("path", "") == root.string());

  auto bad = client.Post("/v1/games/quiet/install", R"({"target": "/somewhere/else"})",
                         "application/json");
  REQUIRE(bad != nullptr);
  CHECK(bad->status == 400);

  const nlohmann::json body = {{"target", root.string()}};
  CHECK(AwaitJob(client, client.Post("/v1/games/quiet/install", body.dump(), "application/json"))
            .value("state", "") == "finished");
  const model::Game quiet = *server.games().Find("quiet");
  CHECK(model::WaitsFor(quiet, model::SetupStep::Confirm));
  // Into the library folder picked, not the prefix.
  CHECK(quiet.install_path == (root / "Disc Game").string());
  CHECK(quiet.installer_dir == disc.string());

  // With no target picked, the first root.
  const nlohmann::json shown_body = {{"interactive", true}};
  CHECK(AwaitJob(client,
                 client.Post("/v1/games/shown/install", shown_body.dump(), "application/json"))
            .value("state", "") == "finished");
  const model::Game shown = *server.games().Find("shown");
  CHECK(model::WaitsFor(shown, model::SetupStep::Confirm));
  // Moved out of the prefix into the library.
  CHECK(paths::IsWithin(shown.install_path, {root}));

  for (const model::Game& game : {quiet, shown}) {
    CHECK_FALSE(paths::IsWithin(game.data_dir, {disc}, /*allow_equal=*/true));
    CHECK(fs::is_directory(fs::path(game.data_dir) / "drive_c"));
  }
  CHECK_FALSE(fs::exists(disc / "prefix"));
  // The disc isn't Mira's to offer to delete.
  for (const model::Event& event : server.events().Since(0))
    CHECK(event.type != "game.installer_leftover");
}

TEST_CASE(
    "A program run in a game's prefix makes one first, isn't played, and offers what it installs") {
  if (!test::Has(test::SystemdUserSession(), "systemd user session")) return;
  const fs::path state = TempDir("server-run-in-prefix");
  // A stand-in Wine: wineboot makes the prefix, reg is provisioning's too, anything else is logged
  // as run, and run with "Notes" installs a program for the user, an updater beside it and .NET.
  const fs::path log = state / "wine.log";
  const std::string notes = "$WINEPREFIX/drive_c/users/me/AppData/Local/Notes";
  test::Touch(state / "runners" / "wine" / "wine-9.0-amd64" / "bin" / "wine",
              "#!/bin/sh\ncase \"$1\" in\n  --version) echo wine-9.0 ;;\n"
              "  wineboot) mkdir -p \"$WINEPREFIX/drive_c/users/me/AppData/Local\" ;;\n"
              "  reg) ;;\n  *) echo \"$WINEPREFIX|$PROTON_VERB|$*\" >> '" +
                  log.string() + "'\n    [ \"$2\" = Notes ] && mkdir \"" + notes +
                  "\" && touch \"" + notes + "/Notes.exe\" \"" + notes +
                  "/Update.exe\" && mkdir -p \"$WINEPREFIX/drive_c/Program Files/dotnet\" && "
                  "touch \"$WINEPREFIX/drive_c/Program Files/dotnet/dotnet.exe\" ;;\nesac\n",
              /*executable=*/true);
  LiveServer server(state);
  REQUIRE(server.MutableConfig().Set("default_runner.windows", "wine:wine-9.0-amd64"));
  model::Game game;
  game.id = "celeste";
  game.name = "Celeste";
  game.platform = model::Platform::Windows;
  game.install_path = (state / "Celeste").string();
  game.exe_path = "Celeste.exe";
  game.data_dir = (state / "prefixes" / "celeste").string();
  test::Touch(state / "Celeste" / "Setup.exe");
  REQUIRE(server.games().Upsert(game));
  httplib::Client client = server.Client();

  auto ran = client.Post("/v1/games/celeste/run",
                         R"({"exe_path": "Setup.exe", "args": "/lang=en /x"})", "application/json");
  REQUIRE(ran != nullptr);
  CHECK(ran->status == 200);
  CHECK(fs::is_directory(fs::path(game.data_dir) / "drive_c"));

  std::string logged;
  CHECK(test::WaitUntil([&] {
    std::ifstream in(log);
    std::getline(in, logged);
    return !logged.empty();
  }));
  const std::string setup = (state / "Celeste" / "Setup.exe").string();
  // Not waiting for what else runs in the prefix.
  CHECK(logged == game.data_dir + "|run|" + setup + " /lang=en /x");
  const auto stored = server.games().Find("celeste");
  CHECK(stored->runner_ref.empty());         // the default isn't pinned
  CHECK(stored->exe_path == "Celeste.exe");  // running something else doesn't change the game
  CHECK(nlohmann::json::parse(client.Get("/v1/games/celeste")->body)["running"] == false);

  // In the prefix it had, what it installed is offered once it exits.
  auto installed = client.Post("/v1/games/celeste/run",
                               R"({"exe_path": "Setup.exe", "args": "Notes"})", "application/json");
  REQUIRE(installed != nullptr);
  CHECK(installed->status == 200);
  std::optional<nlohmann::json> found;
  CHECK(test::WaitUntil([&] {
    for (const model::Event& event : server.events().Since(0))
      if (event.type == "game.programs_found") found = event.payload;
    return found.has_value();
  }));
  REQUIRE(found);
  CHECK((*found)["by"] == "Setup.exe");
  CHECK((*found)["programs"] ==
        nlohmann::json::array(
            {{{"name", "Notes"},
              {"exe", "{prefix}/drive_c/users/me/AppData/Local/Notes/Notes.exe"}}}));

  auto missing =
      client.Post("/v1/games/celeste/run", R"({"exe_path": "Gone.exe"})", "application/json");
  REQUIRE(missing != nullptr);
  CHECK(missing->status == 409);
  CHECK(missing->body.find("program_missing") != std::string::npos);
}

TEST_CASE("POST /v1/games/{id}/run refuses a native program that can't start") {
  if (!test::Has(test::SystemdUserSession(), "systemd user session")) return;
  const fs::path state = TempDir("server-run-cannot-start");
  LiveServer server(state);
  model::Game game;
  game.id = "tool";
  game.name = "Tool";
  game.platform = model::Platform::Native;
  game.status = model::GameStatus::Ready;
  game.install_path = (state / "Tool").string();
  game.exe_path = "run.sh";
  test::Touch(state / "Tool" / "notes.txt", "not a program", /*executable=*/false);
  test::Touch(state / "Tool" / "broken", "#!/no/such/interpreter\n", /*executable=*/true);
  REQUIRE(server.games().Upsert(game));
  httplib::Client client = server.Client();

  auto not_executable =
      client.Post("/v1/games/tool/run", R"({"exe_path": "notes.txt"})", "application/json");
  REQUIRE(not_executable != nullptr);
  CHECK(not_executable->status == 409);

  auto ran = client.Post("/v1/games/tool/run", R"({"exe_path": "broken"})", "application/json");
  REQUIRE(ran != nullptr);
  CHECK(ran->status == 409);
  CHECK(ran->body.find("exec_failed") != std::string::npos);
  auto record = client.Get("/v1/games/tool");
  REQUIRE(record != nullptr);
  CHECK(nlohmann::json::parse(record->body).value("running", true) == false);
}

TEST_CASE("The library scan and event stream report and replay what happened") {
  auto owned = std::make_unique<LiveServer>(TempDir("server-events"));
  LiveServer& server = *owned;
  {  // The event stream replays history, marks where news starts, and resumes without gaps
    model::Game game;
    game.id = "hollow";
    game.name = "Celeste";
    REQUIRE(server.games().Upsert(game));
    httplib::Client client = server.Client();
    httplib::Client other = server.Client();
    const auto rename = [&](const std::string& name) {
      auto res = other.Patch("/v1/games/hollow", nlohmann::json{{"name", name}}.dump(),
                             "application/json");
      REQUIRE(res != nullptr);
      REQUIRE(res->status == 200);
    };
    rename("Celeste Classic");

    bool renamed_live = false;
    const auto first = ReadEvents(client, {}, [&](const std::vector<Frame>& frames) {
      if (frames.back().event == "stream.live" && !renamed_live) {
        renamed_live = true;
        rename("Celeste 64");
      }
      return frames.back().event == "game.updated" && frames.back().data["name"] == "Celeste 64";
    });
    const auto live = std::ranges::find(first, "stream.live", &Frame::event);
    REQUIRE(live != first.end());
    // History first, as state; the change made while connected comes after the marker.
    const auto replayed = std::ranges::find(first.begin(), live, "game.updated", &Frame::event);
    REQUIRE(replayed != live);
    // The marker carries the last replayed id, so a reconnect before any news resumes from there.
    CHECK(live->id == std::prev(live)->id);
    CHECK(replayed->data["name"] == "Celeste Classic");
    CHECK(std::stoll(first.back().id) > std::stoll(replayed->id));

    // Back after a drop: only what came after the last id seen, and no marker.
    const auto resumed =
        ReadEvents(client, {{"Last-Event-ID", replayed->id}}, [](const std::vector<Frame>& frames) {
          return frames.back().data.value("name", "") == "Celeste 64";
        });
    CHECK(std::ranges::none_of(resumed,
                               [](const Frame& frame) { return frame.event == "stream.live"; }));
    CHECK(std::ranges::none_of(resumed, [](const Frame& frame) {
      return frame.data.value("name", "") == "Celeste Classic";
    }));
    CHECK(resumed.back().id == first.back().id);
  }
  {  // A client that saw only the live marker resumes from it without a gap
    httplib::Client client = server.Client();
    const auto first = ReadEvents(client, {}, [](const std::vector<Frame>& frames) {
      return frames.back().event == "stream.live";
    });
    REQUIRE(!first.back().id.empty());

    model::Game game;
    game.id = "hades";
    game.name = "Hades";
    REQUIRE(server.games().Upsert(game));
    server.events().Publish("game.added", {{"id", "hades"}});
    const auto resumed = ReadEvents(
        client, {{"Last-Event-ID", first.back().id}},
        [](const std::vector<Frame>& frames) { return frames.back().event == "game.added"; });
    CHECK(std::ranges::none_of(resumed,
                               [](const Frame& frame) { return frame.event == "stream.gap"; }));
    // One from a mirad whose ids ran ahead of this one's is told it missed what it can't know.
    const std::string ahead = std::to_string(std::stoll(first.back().id) + 1'000'000);
    const auto told = ReadEvents(client, {{"Last-Event-ID", ahead}},
                                 [](const std::vector<Frame>& frames) { return !frames.empty(); });
    CHECK(told.front().event == "stream.gap");
  }
  {  // A library scan job adds a new game folder, then marks it missing once it's gone
    const fs::path state = TempDir("server-library-scan");
    const fs::path library = state / "Games";
    test::Touch(library / "Celeste" / "Celeste", "", /*executable=*/true);
    REQUIRE(server.MutableConfig().Set("other_folders", nlohmann::json::array({library.string()})));
    httplib::Client client = server.Client();

    const auto first = AwaitJob(client, client.Post("/v1/library/scan"));
    REQUIRE(first["state"] == "finished");
    CHECK(first["result"]["added"] == 1);
    REQUIRE(server.games().Find("celeste"));

    fs::remove_all(library / "Celeste");
    const auto second = AwaitJob(client, client.Post("/v1/library/scan"));
    CHECK(second["result"]["missing"] == 1);
    auto res = client.Get("/v1/games/celeste");
    REQUIRE(res != nullptr);
    CHECK(nlohmann::json::parse(res->body)["status"] == "missing");
  }
  // A stream still waiting on the next event doesn't hold up quitting, which would take its 20 s
  // wait.
  const auto quitting = std::chrono::steady_clock::now();
  owned.reset();
  CHECK(std::chrono::steady_clock::now() - quitting < std::chrono::seconds(10));
}
