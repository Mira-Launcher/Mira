#include <doctest.h>

#include <fstream>

#include "library/LaunchOptions.h"
#include "support/TestEnv.h"

using namespace mira;
using nlohmann::json;

TEST_CASE("Launch options are checked, given ids, and picked as the default") {
  CHECK(library::LaunchProblem(
      json{{"options", json::array({{{"name", "A"}, {"exe", "a"}, {"mode", "x"}}})}}));
  CHECK(library::LaunchProblem(
      json{{"options", json::array({{{"name", "A"}, {"exe", "a"}, {"id", "game"}}})}}));
  CHECK(library::LaunchProblem(json{{"options", json::array({{{"exe", "a"}}})}}));

  const json launch = library::WithLaunchIds(
      {{"default", "mod-tool"},
       {"options", json::array({{{"name", "Mod Tool"}, {"exe", "/t"}},
                                {{"name", "Mod Tool"}, {"exe", "/u"}, {"mode", "tool"}}})}});
  CHECK_FALSE(library::LaunchProblem(launch));
  CHECK(launch["options"][0]["id"] == "mod-tool");
  CHECK(launch["options"][1]["id"] == "mod-tool-2");

  model::Game game;
  game.launch = launch;
  REQUIRE(library::DefaultLaunch(game));
  CHECK(library::DefaultLaunch(game)->exe == "/t");
  game.launch["default"] = "mod-tool-2";  // a tool can't be what Play starts
  CHECK_FALSE(library::DefaultLaunch(game));
}

TEST_CASE("Launch placeholders fill in the game's paths, as Wine paths for a prefix") {
  model::Game game;
  game.install_path = "/games/My Game";
  game.exe_path = "bin/game.exe";
  game.data_dir = "/prefixes/my-game";
  CHECK(library::FillLaunchPlaceholders("--dir={game_dir}", game, false) == "--dir=/games/My Game");
  CHECK(library::FillLaunchPlaceholders("{game_exe}", game, true) ==
        "Z:\\games\\My Game\\bin\\game.exe");
  CHECK(library::FillLaunchPlaceholders("{prefix}{prefix}", game, false) ==
        "/prefixes/my-game/prefixes/my-game");
}

TEST_CASE("A downloaded self-update newer than the installed version is found") {
  namespace fs = std::filesystem;
  const fs::path root = test::TempDir("self-update");
  fs::create_directories(root / "current");
  fs::create_directories(root / "packages");
  const auto write = [](const fs::path& file, const std::string& text) {
    std::ofstream(file) << text;
  };
  const fs::path exe = root / "current" / "App.exe";
  write(exe, "");
  write(root / "current" / "sq.version", "<package><metadata><id>App</id><version>1.9.2</version>");
  write(root / "packages" / "App-1.9.2-full.nupkg", "");
  CHECK_FALSE(library::PendingSelfUpdate(exe));  // no updater beside it
  write(root / "Update.exe", "");
  CHECK_FALSE(library::PendingSelfUpdate(exe));  // only the installed one
  write(root / "packages" / "App-1.10.0-full.nupkg", "");
  write(root / "packages" / "App-1.11.0-delta.nupkg", "");
  CHECK(library::PendingSelfUpdate(exe) == root / "packages" / "App-1.10.0-full.nupkg");
}
