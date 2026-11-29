#include <doctest.h>

#include <filesystem>
#include <format>
#include <json.hpp>
#include <set>

#include "api/EventBus.h"
#include "config/Config.h"
#include "desktop/DesktopEntryScanner.h"
#include "store/GameStore.h"
#include "support/TestEnv.h"

using namespace mira;
using test::TempDir;
namespace fs = std::filesystem;

namespace {

// The scanner also walks $XDG_DATA_HOME/applications, $XDG_DATA_DIRS and the two well-known
// Flatpak export dirs, which on a real desktop find real installed apps. Both variables point at
// an empty directory so only this fixture's extra_dirs entry is scanned, and PATH is a directory
// holding only the commands the entries name. All three are put back afterwards.
struct Fixture {
  fs::path apps_dir;
  fs::path state_dir;
  fs::path empty_data_home;
  fs::path bin_dir;
  test::EnvVar data_home;
  test::EnvVar data_dirs;
  test::EnvVar path;
  config::Config config;
  store::GameStore games;
  api::EventBus events;

  explicit Fixture(const char* name)
      : apps_dir(TempDir(std::string(name) + "-apps")),
        state_dir(TempDir(std::string(name) + "-state")),
        empty_data_home(TempDir(std::string(name) + "-empty-data-home")),
        bin_dir(TempDir(std::string(name) + "-bin")),
        data_home("XDG_DATA_HOME", empty_data_home.c_str()),
        data_dirs("XDG_DATA_DIRS", empty_data_home.c_str()),
        path("PATH", bin_dir.c_str()),
        config(state_dir / "settings.toml"),
        games(state_dir / "mira.db") {
    for (const char* command : {"flatpak", "first-game", "second-game", "app-game"})
      test::Touch(bin_dir / command, "", /*executable=*/true);
    config.Load();
    test::Isolate(config);
    REQUIRE(config.Set("desktop_import.extra_dirs", nlohmann::json::array({apps_dir.string()}))
                .has_value());
    games.Load();
  }
};

void WriteEntry(const fs::path& file, const std::string& fields) {
  test::Touch(file, "[Desktop Entry]\nType=Application\n" + fields);
}

}  // namespace

TEST_CASE("DesktopEntryScanner lists Flatpak and native entries and skips the rest") {
  Fixture fx("desktop-scan-candidates");
  test::Touch(fx.apps_dir / "com.example.App.desktop",
              "[Desktop Entry]\n"
              "Type=Application\n"
              "Name=Example App\n"
              "Icon=com.example.App\n"
              "Exec=flatpak run --branch=stable --command=example com.example.App @@u %u @@\n"
              "X-Flatpak=com.example.App\n");
  const fs::path native_dir = TempDir("desktop-scan-candidates-exe");
  test::Touch(native_dir / "game", "", /*executable=*/true);
  WriteEntry(fx.apps_dir / "native-game.desktop",
             std::format("Name=Native Game\nCategories=Game;ActionGame;\nExec=\"{}/game\" "
                         "--fullscreen\n",
                         native_dir.string()));
  test::Touch(fx.apps_dir / "mira-celeste.desktop",
              "[Desktop Entry]\n"
              "Type=Application\n"
              "Name=Celeste\n"
              "Exec=mira launch celeste\n"
              "X-Mira-Game-Id=celeste\n");
  WriteEntry(fx.apps_dir / "steam-game.desktop",
             "Name=Some Steam Game\nExec=steam steam://rungameid/12345\n");
  WriteEntry(fx.apps_dir / "hidden.desktop",
             "Name=Hidden Thing\nExec=/usr/bin/hiddenthing\nNoDisplay=true\n");
  test::Touch(fx.apps_dir / "not-an-app.desktop",
              "[Desktop Entry]\nType=Link\nName=A Link\nURL=https://example.com\n");
  // Its command isn't installed.
  WriteEntry(fx.apps_dir / "gone.desktop", "Name=Gone\nExec=not-installed\n");

  desktop::DesktopEntryScanner scanner(fx.config, fx.games, fx.events);
  auto candidates = scanner.ListCandidates();
  REQUIRE(candidates.has_value());

  // Not an exact size: /var/lib/flatpak/exports is scanned unconditionally, so a real machine's
  // own Flatpak apps may add candidates.
  bool found_flatpak = false, found_native = false;
  for (const auto& c : *candidates) {
    CHECK(c.id != "celeste");            // Mira's own entry, never a candidate
    CHECK(c.id != "gone");               // its command isn't installed
    CHECK(c.name != "Some Steam Game");  // Steam-style Exec=, covered by SteamScanner
    CHECK(c.name != "Hidden Thing");     // NoDisplay=true
    CHECK(c.name != "A Link");           // Type=Link, not Application
    if (c.id == "com.example.App") {
      found_flatpak = true;
      CHECK(c.name == "Example App");
      CHECK(c.icon == "com.example.App");
      CHECK(c.flatpak);
      CHECK(c.command == "com.example.App");
      CHECK(c.app);  // no Game category
    }
    if (c.id == "native-game") {
      found_native = true;
      CHECK(c.name == "Native Game");
      CHECK_FALSE(c.flatpak);
      CHECK(c.command == (native_dir / "game").string());
      CHECK_FALSE(c.app);
    }
  }
  CHECK(found_flatpak);
  CHECK(found_native);
}

TEST_CASE("DesktopEntryScanner imports Flatpak, native and bare-command entries") {
  Fixture fx("desktop-scan-import");
  WriteEntry(fx.apps_dir / "com.example.App.desktop",
             "Name=Example App\nExec=flatpak run com.example.App\nX-Flatpak=com.example.App\n");
  const fs::path exe_dir = TempDir("desktop-scan-import-exe");
  test::Touch(exe_dir / "game", "", /*executable=*/true);
  WriteEntry(fx.apps_dir / "native-game.desktop",
             std::format("Name=Native Game\nExec=\"{}/game\" --fullscreen\n", exe_dir.string()));
  WriteEntry(fx.apps_dir / "first.desktop", "Name=First\nExec=first-game\n");
  WriteEntry(fx.apps_dir / "second.desktop", "Name=Second\nExec=second-game\n");
  WriteEntry(fx.apps_dir / "app.desktop", "Name=App\nExec=app-game\n");
  desktop::DesktopEntryScanner scanner(fx.config, fx.games, fx.events);

  // A Flatpak-style entry gets the run-<app-id> convention.
  auto flatpak = scanner.Import({"com.example.App"});
  REQUIRE(flatpak.has_value());
  CHECK(flatpak->added == 1);
  REQUIRE(flatpak->added_games.size() == 1);
  const model::Game& game = flatpak->added_games[0];
  CHECK(game.name == "Example App");
  CHECK(game.exe_path == (fx.bin_dir / "flatpak").string());
  CHECK(game.args == "run com.example.App");
  CHECK(game.platform == model::Platform::Native);
  CHECK(game.install_path.ends_with(".var/app/com.example.App"));
  CHECK(game.status == model::GameStatus::Ready);

  // An app imported with a bare command is updated to an absolute one on re-import.
  model::Game legacy = game;
  legacy.exe_path = "flatpak";
  REQUIRE(fx.games.Upsert(legacy).has_value());
  auto reimported = scanner.Import({"com.example.App"});
  REQUIRE(reimported.has_value());
  CHECK(reimported->updated == 1);
  CHECK(fx.games.Find(game.id)->exe_path == (fx.bin_dir / "flatpak").string());

  // A plain native entry; re-importing it updates rather than duplicates.
  auto first = scanner.Import({"native-game"});
  REQUIRE(first.has_value());
  CHECK(first->added == 1);
  REQUIRE(first->added_games.size() == 1);
  CHECK(first->added_games[0].exe_path == (exe_dir / "game").string());
  CHECK(first->added_games[0].args == "--fullscreen");
  CHECK(first->added_games[0].install_path == exe_dir.string());
  CHECK_FALSE(std::ranges::contains(first->added_games[0].tags, std::string("app")));
  // Picked as an app the second time, it's tagged one.
  auto second = scanner.Import({"native-game"}, {"native-game"});
  REQUIRE(second.has_value());
  CHECK(second->added == 0);
  CHECK(second->updated == 1);
  CHECK(std::ranges::contains(fx.games.Find(first->added_games[0].id)->tags, std::string("app")));

  // Bare-command entries import as two games and stay listed until imported.
  REQUIRE(scanner.Import({"first"}).has_value());
  auto candidates = scanner.ListCandidates();
  REQUIRE(candidates.has_value());
  const auto listed = [&](const char* id) {
    return std::ranges::contains(*candidates, std::string(id), &desktop::DesktopEntryCandidate::id);
  };
  CHECK_FALSE(listed("first"));
  CHECK(listed("second"));
  auto bare = scanner.Import({"second"});
  REQUIRE(bare.has_value());
  CHECK(bare->added == 1);
  std::set<std::string> commands;
  for (const model::Game& stored : fx.games.All()) commands.insert(stored.exe_path);
  CHECK(commands.contains((fx.bin_dir / "first-game").string()));
  CHECK(commands.contains((fx.bin_dir / "second-game").string()));

  // An imported app gets no Mira menu entry by default, and keeps a user's choice.
  auto added = scanner.Import({"app"});
  REQUIRE(added.has_value());
  REQUIRE(added->added_games.size() == 1);
  CHECK(added->added_games[0].overrides["desktop_entries.enabled"] == false);
  const std::string id = added->added_games[0].id;
  REQUIRE(fx.games.Update(
      id, [](model::Game& stored) { stored.overrides["desktop_entries.enabled"] = true; }));
  REQUIRE(scanner.Import({"app"}).has_value());
  CHECK(fx.games.Find(id)->overrides["desktop_entries.enabled"] == true);
}
