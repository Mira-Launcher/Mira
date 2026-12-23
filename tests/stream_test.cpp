#include <doctest.h>
#include <stb_image_write.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <filesystem>
#include <json.hpp>
#include <string>
#include <vector>

#include "core/Files.h"
#include "metadata/ImageFit.h"
#include "metadata/MetadataFetcher.h"
#include "runner/Exec.h"
#include "store/MetadataStore.h"
#include "stream/SunshineApps.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
using nlohmann::ordered_json;
namespace fs = std::filesystem;

namespace {

model::Game Ready(const std::string& id, const std::string& name) {
  model::Game game;
  game.id = id;
  game.name = name;
  game.status = model::GameStatus::Ready;
  game.platform = model::Platform::Native;
  game.exe_path = "game";
  return game;
}

ordered_json Apps() {
  return ordered_json::parse(files::ReadFile(stream::SunshineAppsFile()).value());
}

constexpr const char* kTheirs = R"json({
  "env": {"PATH": "$(PATH)"},
  "apps": [
    {"name": "Desktop", "image-path": "desktop.png"},
    {"name": "Portal", "cmd": "portal"}
  ]
})json";

}  // namespace

TEST_CASE("Mira's entries in Sunshine's app list leave everyone else's alone") {
  const ordered_json theirs = ordered_json::parse(kTheirs);
  auto merged = stream::WithGames(theirs, {{"a", "Portal", ""}, {"b", "Cash $(HOME)", "/c/b.png"}},
                                  "/opt/my mira/mira");
  REQUIRE(merged);
  CHECK((*merged)["env"] == theirs["env"]);
  REQUIRE((*merged)["apps"].size() == 4);
  CHECK((*merged)["apps"][0] == theirs["apps"][0]);
  CHECK((*merged)["apps"][1] == theirs["apps"][1]);
  // Moonlight starts an app by its name, so a name already taken gets a number.
  CHECK((*merged)["apps"][2]["name"] == "Portal (2)");
  CHECK((*merged)["apps"][2]["cmd"] == "\"/opt/my mira/mira\" stream-serve a");
  CHECK_FALSE((*merged)["apps"][2].contains("image-path"));
  // Sunshine would expand $(HOME).
  CHECK((*merged)["apps"][3]["name"] == "Cash $$(HOME)");
  CHECK((*merged)["apps"][3]["image-path"] == "/c/b.png");

  // What the user adds to one of Mira's entries is kept, and the same games change nothing.
  (*merged)["apps"][2]["prep-cmd"] = ordered_json::parse(R"([{"do": "x", "undo": "y"}])");
  const auto again = stream::WithGames(
      *merged, {{"a", "Portal", ""}, {"b", "Cash $(HOME)", "/c/b.png"}}, "/opt/my mira/mira");
  REQUIRE(again);
  CHECK(*again == *merged);

  CHECK(stream::WithGames(*again, {}, "mira") == theirs);
  CHECK_FALSE(stream::WithGames(ordered_json::parse(R"({"apps": 3})"), {}, "mira"));
  CHECK_FALSE(stream::WithGames(ordered_json::array(), {}, "mira"));
}

TEST_CASE("Sunshine is offered ready games while stream.serve_games is on") {
  test::TestEnv env("sunshine-apps");
  const fs::path file = stream::SunshineAppsFile();
  const fs::path covers = env.dir / "stream-covers";
  store::MetadataStore cache(env.dir);
  cache.Load();
  const fs::path art = metadata::ArtworkDir(env.config, "celeste");
  fs::create_directories(art);
  // A JPEG, which Sunshine can't send as it is.
  const std::vector<unsigned char> pixels(2 * 3 * 3, 90);
  REQUIRE(stbi_write_jpg((art / "cover.jpg").c_str(), 2, 3, 3, pixels.data(), 90) != 0);
  REQUIRE(cache.Write("celeste", nlohmann::json::parse(R"({"artwork": {"file": "cover.jpg"}})"))
              .has_value());

  model::Game hidden = Ready("hidden", "Hidden");
  hidden.tags = {"hidden"};
  model::Game app = Ready("app", "App");
  app.tags = {"app"};
  model::Game missing = Ready("missing", "Missing");
  missing.status = model::GameStatus::Missing;
  model::Game opted_out = Ready("out", "Out");
  opted_out.overrides = {{"stream.serve_games", false}};
  model::Game steam = Ready("steam-400", "Half-Life");
  steam.exe_path = "";
  steam.runner_ref = "steam:400";
  const std::vector<model::Game> games = {hidden,    app,   missing,
                                          opted_out, steam, Ready("celeste", "Celeste")};
  const auto sync = [&] { return stream::SyncSunshineApps(env.config, cache, games, covers); };

  // Without Sunshine nothing is made for it.
  fs::remove_all(file.parent_path());
  REQUIRE(env.config.Set("stream.serve_games", true).has_value());
  REQUIRE(sync().has_value());
  CHECK_FALSE(fs::exists(file.parent_path()));

  test::Touch(file, kTheirs);
  REQUIRE(sync().has_value());
  ordered_json apps = Apps()["apps"];
  REQUIRE(apps.size() == 4);
  CHECK(apps[2]["name"] == "Celeste");
  CHECK(apps[3]["name"] == "Half-Life");
  const fs::path cover = apps[2]["image-path"].get<std::string>();
  CHECK(cover.extension() == ".png");
  CHECK(metadata::FileContentType(cover) == "image/png");
  CHECK(files::ReadFile(file.string() + ".before-mira") == kTheirs);

  // Unchanged, it isn't written again.
  const auto old = fs::file_time_type::clock::now() - std::chrono::hours(1);
  fs::last_write_time(file, old);
  REQUIRE(sync().has_value());
  CHECK(fs::last_write_time(file) == old);

  REQUIRE(env.config.Set("stream.serve_games", false).has_value());
  REQUIRE(sync().has_value());
  CHECK(Apps() == ordered_json::parse(kTheirs));
  CHECK_FALSE(fs::exists(cover));

  // One Mira can't read is left as it is.
  REQUIRE(env.config.Set("stream.serve_games", true).has_value());
  test::Touch(file, "{ not json");
  CHECK_FALSE(sync().has_value());
  CHECK(files::ReadFile(file) == "{ not json");
  fs::remove_all(file.parent_path());
}

TEST_CASE("Turning stream.serve_games on and hiding a game change Sunshine's list at once") {
  const fs::path file = stream::SunshineAppsFile();
  test::Touch(file, kTheirs);
  test::LiveServer server(test::TempDir("sunshine-live"));
  REQUIRE(server.games().Upsert(Ready("celeste", "Celeste")).has_value());
  auto client = server.Client();
  const auto patched = [&](const std::string& path, const char* body) {
    const auto res = client.Patch(path, body, "application/json");
    REQUIRE(res);
    CHECK(res->status == 200);
  };
  patched("/v1/config", R"({"stream": {"serve_games": true}})");
  CHECK(test::WaitUntil([] { return Apps()["apps"].size() == 3; }));
  patched("/v1/games/celeste", R"({"tags": ["hidden"]})");
  CHECK(test::WaitUntil([] { return Apps()["apps"].size() == 2; }));
  fs::remove_all(file.parent_path());
}

TEST_CASE("mira stream-serve lasts as long as the game and stops it when the stream ends") {
  if (!test::Has(test::SystemdUserSession(), "systemd user session")) return;
  test::LiveServer server(test::TempDir("stream-serve"));
  const auto add = [&](const std::string& id, const char* script) {
    const fs::path dir = test::TempDir("stream-serve-" + id);
    test::Touch(dir / "game", script, /*executable=*/true);
    model::Game game = Ready(id, id);
    game.install_path = dir.string();
    REQUIRE(server.games().Upsert(game).has_value());
  };
  add("long", "#!/bin/sh\nexec sleep 600\n");
  add("short", "#!/bin/sh\nexec sleep 2\n");
  const auto serve = [&](const std::string& id) {
    Command command;
    command.argv = {MIRA_TEST_CLI, "stream-serve", id};
    command.env["MIRA_SOCKET"] = server.socket_path().string();
    const auto pid = runner::SpawnDetached(command);
    REQUIRE(pid.has_value());
    return *pid;
  };
  // Its exit code once it ends; nullopt if it doesn't.
  const auto ended = [](pid_t pid) {
    int status = 0;
    const bool done = test::WaitUntil([&] { return ::waitpid(pid, &status, WNOHANG) == pid; },
                                      std::chrono::seconds(20));
    if (!done) ::kill(pid, SIGKILL);
    return done && WIFEXITED(status) ? std::optional(WEXITSTATUS(status)) : std::nullopt;
  };
  const auto running = [&](const std::string& id) {
    return server.services().supervisor.IsRunning(id);
  };

  // The player ends the stream.
  pid_t pid = serve("long");
  REQUIRE(test::WaitUntil([&] { return running("long"); }));
  ::kill(pid, SIGTERM);
  CHECK(ended(pid) == 0);
  CHECK_FALSE(running("long"));

  // The game quits.
  pid = serve("short");
  REQUIRE(test::WaitUntil([&] { return running("short"); }));
  CHECK(ended(pid) == 0);

  // One that's already running is streamed as it is.
  auto client = server.Client();
  const auto launched = client.Post("/v1/games/long/launch");
  REQUIRE(launched);
  REQUIRE(launched->status == 200);
  pid = serve("long");
  int status = 0;
  CHECK_FALSE(test::WaitUntil([&] { return ::waitpid(pid, &status, WNOHANG) == pid; },
                              std::chrono::seconds(2)));
  ::kill(pid, SIGTERM);
  CHECK(ended(pid) == 0);
  CHECK(test::WaitUntil([&] { return !running("long"); }));

  CHECK(ended(serve("nothing")) == 1);
}
