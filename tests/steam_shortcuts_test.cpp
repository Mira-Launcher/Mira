#include <doctest.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>

#include "core/Paths.h"
#include "steam/Shortcuts.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

namespace {

std::string Read(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  std::stringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

}  // namespace

TEST_CASE("The Mira shortcut is added to Steam once, keeping the user's own shortcuts") {
  const fs::path root = test::TempDir("steam-shortcuts");
  const fs::path file = root / "userdata" / "42" / "config" / "shortcuts.vdf";
  fs::create_directories(file.parent_path());
  // One existing shortcut: AppName "Game", appid 7, an empty tags object.
  using namespace std::string_literals;
  const std::string game =
      "\x00"
      "0\x00"
      "\x01"
      "AppName\x00"
      "Game\x00"
      "\x02"
      "appid\x00"
      "\x07\x00\x00\x00"
      "\x00"
      "tags\x00"
      "\x08"
      "\x08"s;
  test::Touch(file,
              "\x00"
              "shortcuts\x00"s +
                  game + "\x08\x08"s);

  auto change =
      steam::EnsureShortcut(root, steam::kMiraShortcut, "/opt/Mira.AppImage", "--big-screen");
  REQUIRE(change);
  CHECK(change->added == std::vector<std::string>{"42"});
  const std::string written = Read(file);
  CHECK(written.find(game) != std::string::npos);
  CHECK(written.find("\x01"
                     "Exe\x00"
                     "\"/opt/Mira.AppImage\"\x00"s) != std::string::npos);
  CHECK(written.find("\x01"
                     "LaunchOptions\x00"
                     "--big-screen\x00"s) != std::string::npos);

  change = steam::EnsureShortcut(root, steam::kMiraShortcut, "/opt/Mira.AppImage", "--big-screen");
  REQUIRE(change);
  CHECK(change->added.empty());
  CHECK(change->updated.empty());
  CHECK(Read(file) == written);

  change =
      steam::EnsureShortcut(root, steam::kMiraShortcut, "/home/a/Mira.AppImage", "--big-screen");
  REQUIRE(change);
  CHECK(change->updated == std::vector<std::string>{"42"});
}

TEST_CASE("Turning off Add Mira to Steam takes the shortcut out, keeping the user's own") {
  const fs::path dir = test::TempDir("steam-shortcut-off");
  test::LiveServer server(dir);
  auto client = server.Client();
  const fs::path steam = dir / "steam-root";
  fs::create_directories(steam / "steamapps");
  const fs::path file = steam / "userdata" / "42" / "config" / "shortcuts.vdf";
  fs::create_directories(file.parent_path());
  REQUIRE(server.MutableConfig().Set("steam.root", steam.string()));
  REQUIRE(steam::EnsureShortcut(steam, "Game", "/opt/Game", ""));
  // The user's own shortcut named Mira, to another program, is neither taken over nor removed.
  REQUIRE(steam::EnsureShortcut(steam, steam::kMiraShortcut, "/usr/bin/stream-tv", ""));
  const auto patch = [&](bool on) {
    const nlohmann::json body = {{"steam", {{"mira_shortcut", on}}}};
    REQUIRE(client.Patch("/v1/config", body.dump(), "application/json")->status == 200);
  };

  patch(true);
  const nlohmann::json add = {{"exe", "/opt/Mira.AppImage"}, {"launch_options", "--big-screen"}};
  REQUIRE(client.Post("/v1/steam/shortcut", add.dump(), "application/json")->status == 200);
  CHECK(Read(file).find("/opt/Mira.AppImage") != std::string::npos);

  // Written while Steam runs: Steam's rewrite as it exits drops it, so it's written again after.
  const fs::path pid = paths::Home() / ".steam" / "steam.pid";
  auto running = std::make_optional<test::SteamStandIn>(pid.parent_path());
  test::Touch(pid, std::to_string(running->pid()));
  REQUIRE(client.Post("/v1/steam/shortcut", add.dump(), "application/json")->status == 200);
  REQUIRE(steam::RemoveShortcut(steam, steam::kMiraShortcut));
  running.reset();  // Steam exits
  fs::remove(pid);
  CHECK(
      test::WaitUntil([&] { return Read(file).find("/opt/Mira.AppImage") != std::string::npos; }));

  patch(false);
  CHECK(Read(file).find("/opt/Mira.AppImage") == std::string::npos);
  CHECK(Read(file).find("/opt/Game") != std::string::npos);
  CHECK(Read(file).find("/usr/bin/stream-tv") != std::string::npos);
}
