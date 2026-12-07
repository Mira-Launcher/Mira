#include <doctest.h>
#include <unistd.h>

#include <filesystem>
#include <json.hpp>

#include "core/Files.h"
#include "library/ScriptPresets.h"
#include "proc/Session.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string Read(const fs::path& path) {
  return files::ReadFile(path).value_or("");
}

}  // namespace

TEST_CASE("A relative own script is looked for in the game's folder") {
  const fs::path dir = test::TempDir("own-script");
  test::Touch(dir / "game" / "before.sh", "echo hi\n");
  const std::string quoted = "sh '" + (dir / "game" / "before.sh").string() + "'";
  CHECK(library::OwnScript("before.sh", dir / "game") == quoted);
  CHECK(library::OwnScript("before.sh") == "before.sh");  // no folder: commands
  // A bare name that's also a command stays the command.
  test::Touch(dir / "game" / "true", "echo shadowed\n");
  CHECK(library::OwnScript("true", dir / "game") == "true");
}

TEST_CASE(
    "Ready-made launch steps change the computer only while the game runs, and bad ones are "
    "refused") {
  const fs::path dir = test::TempDir("script-steps");
  const fs::path state = dir / "state";
  // Stand-ins that keep the state the real tools would change: the Steam status and the power
  // profile.
  test::Touch(dir / "bin" / "steam",
              "#!/bin/sh\necho \"${1##*/}\" > '" + (state / "steam").string() + "'\n",
              /*executable=*/true);
  const std::string profile = (state / "profile").string();
  test::Touch(dir / "bin" / "powerprofilesctl",
              "#!/bin/sh\ncase \"$1\" in\n  get) cat '" + profile +
                  "' ;;\n"
                  "  set) [ -e '" +
                  (state / "no-performance").string() +
                  "' ] && [ \"$2\" = performance ] && exit 1\n"
                  "       echo \"$2\" > '" +
                  profile + "' ;;\nesac\n",
              /*executable=*/true);
  test::Touch(state / "steam", "online\n");
  test::Touch(state / "profile", "power-saver\n");
  const test::PathPrepend path(dir / "bin");
  // Steam counts as running by its pid file.
  const test::EnvVar home("HOME", dir.c_str());
  const test::SteamStandIn steam(dir);
  test::Touch(dir / ".steam" / "steam.pid", std::to_string(steam.pid()));

  test::LiveServer server(dir / "server");
  // The game notes what it finds while it runs.
  test::Touch(dir / "game" / "run.sh",
              "#!/bin/sh\ncd '" + state.string() +
                  "' && cat steam profile ran-before 2>/dev/null > seen && mv seen seen-by-game\n",
              /*executable=*/true);
  model::Game game;
  game.id = "celeste";
  game.name = "Celeste";
  game.platform = model::Platform::Native;
  game.status = model::GameStatus::Ready;
  game.install_path = (dir / "game").string();
  game.exe_path = "run.sh";
  REQUIRE(server.games().Upsert(game).has_value());
  auto client = server.Client();
  const auto set_config = [&](const json& edits) {
    return client.Patch("/v1/games/celeste/config", edits.dump(), "application/json");
  };
  // A script given by its path, not executable, as a .sh file saved from a text editor is.
  test::Touch(dir / "before.sh", "echo pre > '" + (state / "ran-before").string() + "'\n");
  REQUIRE(set_config({{"launch.pre_steps", json::array({"steam-invisible", "performance-profile"})},
                      {"launch.post_steps", json::array({"steam-online", "restore-power-profile"})},
                      {"launch.pre_script", "~/before.sh"},
                      {"launch.post_script", "touch '" + (state / "ran-after").string() + "'"}})
              ->status == 200);
  const auto launch = [&] {
    for (const char* leftover : {"seen-by-game", "ran-before", "ran-after"})
      fs::remove(state / leftover);
    const auto launched = client.Post("/v1/games/celeste/launch");
    REQUIRE(launched != nullptr);
    INFO(launched->body);
    REQUIRE(launched->status == 200);
    REQUIRE(test::WaitUntil([&] { return fs::exists(state / "seen-by-game"); }));
  };
  const auto back = [&](const std::string& steam) {
    const bool done = test::WaitUntil([&] {
      // mira-run records the session after the steps; until then it still has the database open.
      const auto game = server.games().Find("celeste");
      return fs::exists(state / "ran-after") && Read(state / "steam") == steam &&
             Read(state / "profile") == "power-saver\n" && game && game->last_session_at > 0 &&
             !server.services().supervisor.IsRunning("celeste");
    });
    if (!done) {
      MESSAGE("ran-after: " << fs::exists(state / "ran-after")
                            << ", steam: " << Read(state / "steam")
                            << "profile: " << Read(state / "profile") << "game log:\n"
                            << Read(proc::GameLogPath(server.games().Dir(), "celeste")));
    }
    return done;
  };

  // While playing they're all on, and afterwards everything is as it was.
  launch();
  CHECK(Read(state / "seen-by-game") == "invisible\nperformance\npre\n");
  REQUIRE(back("online\n"));

  // A step that can't be applied doesn't keep the game or the other steps from running.
  test::Touch(state / "no-performance");
  launch();
  CHECK(Read(state / "seen-by-game") == "invisible\npower-saver\npre\n");
  REQUIRE(back("online\n"));
  fs::remove(state / "no-performance");

  // An after-playing step works on its own.
  test::Touch(state / "steam", "invisible\n");
  REQUIRE(set_config({{"launch.pre_steps", json::array()},
                      {"launch.post_steps", json::array({"steam-online"})}})
              ->status == 200);
  launch();
  CHECK(Read(state / "seen-by-game") == "invisible\npower-saver\npre\n");
  REQUIRE(back("online\n"));

  // A failing pre-launch script cancels the launch and changes nothing.
  fs::remove(state / "seen-by-game");
  REQUIRE(set_config({{"launch.pre_script", "exit 3"}})->status == 200);
  const auto launched = client.Post("/v1/games/celeste/launch");
  REQUIRE(launched != nullptr);
  CHECK(launched->status == 409);
  CHECK(json::parse(launched->body)["error"]["code"] == "pre_launch_failed");
  CHECK_FALSE(fs::exists(state / "seen-by-game"));
  CHECK(Read(state / "steam") == "online\n");
  CHECK(Read(state / "profile") == "power-saver\n");

  // Only known steps, each once, can be chosen.
  CHECK(set_config({{"launch.pre_steps", json::array({"reboot"})}})->status == 400);
  CHECK(
      set_config({{"launch.post_steps", json::array({"steam-online", "steam-online"})}})->status ==
      400);
}
