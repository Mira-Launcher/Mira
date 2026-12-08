#include <doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

#include "config/Config.h"
#include "library/Relocate.h"
#include "lutris/LutrisImporter.h"
#include "runner/Exec.h"
#include "store/GameStore.h"
#include "support/TestEnv.h"

using namespace mira;
using test::TempDir;
namespace fs = std::filesystem;

namespace {

// Every LutrisRow with runner != 'wine' is inserted too, to exercise the
// skip path, matching a real pga.db (Steam-runner rows sit alongside
// wine-runner ones there).
struct FixtureRow {
  std::string name;
  std::string slug;
  std::string runner;
  std::string configpath;
  std::vector<std::string> categories;  // real Lutris category names, e.g. ".hidden"
  std::int64_t lastplayed = 0;
  double playtime = 0;  // hours, as Lutris keeps it
};

// Schema matches a real pga.db exactly (confirmed via `.schema` against a
// real Lutris install): categories.name is UNIQUE, games_categories is a
// plain join table of game_id/category_id.
Result<void> BuildFixtureDb(const fs::path& db_path, const std::vector<FixtureRow>& rows) {
  std::string sql =
      "CREATE TABLE games (id INTEGER PRIMARY KEY, name TEXT, slug TEXT, runner TEXT, "
      "configpath TEXT, lastplayed INTEGER, playtime REAL, installed INTEGER DEFAULT 1);"
      "CREATE TABLE categories (id INTEGER PRIMARY KEY, name TEXT UNIQUE);"
      "CREATE TABLE games_categories (game_id INTEGER, category_id INTEGER);";
  std::map<std::string, int> category_ids;
  int next_category_id = 1;
  int game_id = 1;
  for (const FixtureRow& row : rows) {
    sql += std::format(
        "INSERT INTO games (id, name, slug, runner, configpath, lastplayed, playtime) "
        "VALUES ({}, '{}', '{}', '{}', '{}', {}, {});",
        game_id, row.name, row.slug, row.runner, row.configpath, row.lastplayed, row.playtime);
    for (const std::string& category : row.categories) {
      const auto [it, inserted] = category_ids.try_emplace(category, next_category_id);
      if (inserted) {
        sql += std::format("INSERT INTO categories (id, name) VALUES ({}, '{}');", next_category_id,
                           category);
        ++next_category_id;
      }
      sql += std::format("INSERT INTO games_categories (game_id, category_id) VALUES ({}, {});",
                         game_id, it->second);
    }
    ++game_id;
  }
  const auto sqlite3 = runner::FindOnPath("sqlite3");
  if (!sqlite3) return Err("sqlite3_missing", "sqlite3 not found");
  Command command;
  command.argv = {*sqlite3, db_path.string(), sql};
  const Result<runner::ExecResult> result = runner::RunAndWait(command);
  if (!result || result->exit_code != 0) {
    return Err("fixture_db_failed", !result ? result.error().message : result->output);
  }
  return {};
}

// The fixtures build pga.db with the sqlite3 tool, which the importer also reads it with.
bool HaveSqlite3() {
  return test::Has(runner::FindOnPath("sqlite3").has_value(), "sqlite3");
}

struct Fixture {
  fs::path lutris_dir;
  fs::path state_dir;
  config::Config config;
  store::GameStore games;
  api::EventBus events;

  explicit Fixture(const char* name)
      : lutris_dir(TempDir((std::string(name) + "-lutris").c_str())),
        state_dir(TempDir((std::string(name) + "-state").c_str())),
        config(state_dir / "settings.toml"),
        games(state_dir / "mira.db") {
    config.Load();
    test::Isolate(config);
    REQUIRE(config.Set("lutris.data_dir", lutris_dir.string()).has_value());
    games.Load();
    fs::create_directories(lutris_dir / "games");
  }
};

// <lutris>/games/<config>.yml, as Lutris writes it for a game.
void WriteYaml(const Fixture& fx, const std::string& config, const std::string& exe,
               const std::string& prefix = "", const std::string& args = "") {
  std::string yaml = "game:\n  exe: " + exe + "\n";
  if (!prefix.empty()) yaml += "  prefix: " + prefix + "\n";
  if (!args.empty()) yaml += "  args: " + args + "\n";
  test::Touch(fx.lutris_dir / "games" / (config + ".yml"), yaml);
}

}  // namespace

TEST_CASE("LutrisImporter reads wine and native rows, refuses incomplete ones, and re-imports") {
  if (!HaveSqlite3()) return;

  Fixture fx("lutris-import");
  const fs::path base = fx.lutris_dir.parent_path();
  const std::string batman = (base / "batman").string();
  const std::string celeste = (base / "celeste").string();
  const std::string epic = (base / "epic-games-store").string();
  const std::string hades = (base / "hades").string();
  const std::string battlenet = (base / "battlenet").string();
  const std::string native = (base / "MyAppImageGame").string();
  const fs::path shared = base / "shared";
  const fs::path epic_install =
      fs::path(epic) / "drive_c" / "Program Files" / "Epic Games" / "Launcher";
  for (const fs::path& dir :
       {fs::path(batman) / "Binaries", fs::path(celeste), epic_install,
        fs::path(battlenet) / "drive_c", fs::path(native), shared / "drive_c" / "Games"})
    fs::create_directories(dir);
  test::Touch(shared / "drive_c" / "Games" / "one.exe");
  test::Touch(shared / "drive_c" / "Games" / "two.exe");
  test::Touch(fs::path(hades) / "Launcher.exe", std::string(4096, 'x'));
  test::Touch(fs::path(hades) / "bin" / "Game.exe", std::string(8192, 'x'));

  REQUIRE(BuildFixtureDb(
              fx.lutris_dir / "pga.db",
              {{"Batman: Arkham Asylum", "batman-arkham-asylum", "wine", "batman-123", {}},
               {"Celeste", "celeste", "wine", "celeste-1", {"open world", "favorites", ".hidden"}},
               {"Epic Games Store", "epic-games-store", "wine", "egs-1", {}},
               {"Celeste No Prefix", "celeste-no-prefix", "wine", "celeste-456", {}},
               // A steam-runner row has no yaml, as in a real pga.db.
               {"Half-Life", "half-life", "steam", "half-life-1", {}},
               // A launcher with no subdirectory would make install_path the whole shared C:.
               {"Hearthstone", "hearthstone", "wine", "hs-1", {}},
               {"My AppImage Game", "my-appimage-game", "linux", "native-1", {}},
               {"Broken", "broken", "linux", "native-2", {}},
               {"One", "one", "wine", "one-1", {}},
               {"Two", "two", "wine", "two-2", {}},
               {"Hades", "hades", "wine", "hades-1", {}}})
              .has_value());
  WriteYaml(fx, "batman-123", batman + "/Binaries/BmLauncher.exe", batman);
  WriteYaml(fx, "celeste-1", celeste + "/Celeste.exe", celeste);
  WriteYaml(fx, "egs-1", "drive_c/Program Files/Epic Games/Launcher/EpicGamesLauncher.exe", epic);
  WriteYaml(fx, "celeste-456", "/home/exo/Games/Celeste/Celeste.exe");
  WriteYaml(fx, "hs-1", "drive_c/launch-hdt.bat", battlenet);
  WriteYaml(fx, "native-1", native + "/MyGame.AppImage", "", "--fullscreen");
  WriteYaml(fx, "native-2", "MyGame.AppImage");
  WriteYaml(fx, "one-1", (shared / "drive_c/Games/one.exe").string(), shared.string());
  WriteYaml(fx, "two-2", (shared / "drive_c/Games/two.exe").string(), shared.string());
  WriteYaml(fx, "hades-1", hades + "/Launcher.exe", hades);

  lutris::LutrisImporter importer(fx.config, fx.games, fx.events);
  const auto summary = importer.Import();
  REQUIRE(summary.has_value());
  CHECK(summary->added == 7);
  CHECK(summary->other_runner == 1);
  CHECK(summary->incomplete == 3);
  CHECK(fx.games.All().size() == 7);  // the refused rows left nothing

  // install_path is the exe's own directory, data_dir the prefix verbatim.
  auto game = fx.games.Find("batman-arkham-asylum");
  REQUIRE(game.has_value());
  CHECK(game->install_path == batman + "/Binaries");
  CHECK(game->data_dir == batman);
  CHECK(game->exe_path == "BmLauncher.exe");
  CHECK(game->status == model::GameStatus::Ready);

  // A relative exe stays relative to the prefix.
  game = fx.games.Find("epic-games-store");
  REQUIRE(game.has_value());
  CHECK(game->install_path == epic_install.string());
  CHECK(game->data_dir == epic);
  CHECK(game->exe_path == "EpicGamesLauncher.exe");

  // A native ("linux") game has no prefix at all.
  game = fx.games.Find("my-appimage-game");
  REQUIRE(game.has_value());
  CHECK(game->platform == model::Platform::Native);
  CHECK(game->install_path == native);
  CHECK(game->exe_path == "MyGame.AppImage");
  CHECK(game->args == "--fullscreen");
  CHECK(game->data_dir.empty());
  CHECK(game->status == model::GameStatus::Ready);

  // Categories become tags, cased as Steam's, with .hidden and favorites mapped to Mira's.
  const auto tags = [&] {
    const std::vector<std::string> list = fx.games.Find("celeste")->tags;
    return std::set<std::string>(list.begin(), list.end());
  };
  CHECK(tags() == std::set<std::string>{"Open World", "favorite", "hidden"});

  // The folder's executables are offered.
  game = fx.games.Find("hades");
  REQUIRE(game.has_value());
  CHECK(std::ranges::any_of(
      game->candidates, [](const model::Candidate& c) { return c.rel_path == "bin/Game.exe"; }));
  CHECK(std::ranges::any_of(game->candidates, [](const model::Candidate& c) {
    return c.rel_path == "Launcher.exe" && c.chosen;
  }));

  // Changed by hand in Mira, none of it is undone by a re-import: a renamed tag isn't added back
  // beside it, a tag of its own stays, and the executable picked stays.
  REQUIRE(fx.games
              .Update("celeste",
                      [](model::Game& g) {
                        g.tags = {"open world", "favorite", "hidden", "my-own-tag"};
                      })
              .has_value());
  REQUIRE(
      fx.games.Update("hades", [](model::Game& g) { g.exe_path = "bin/Game.exe"; }).has_value());
  const auto second = importer.Import();
  REQUIRE(second.has_value());
  CHECK(second->added == 0);
  CHECK(second->updated == 0);  // the edits stay
  CHECK(fx.games.All().size() == 7);
  CHECK(tags() == std::set<std::string>{"open world", "favorite", "hidden", "my-own-tag"});
  CHECK(fx.games.Find("hades")->exe_path == "bin/Game.exe");
  CHECK(fx.games.Find("hades")->source == "lutris");
  // Two games whose programs share a folder aren't swapped.
  CHECK(fx.games.Find("one")->name == "One");
  CHECK(fx.games.Find("one")->exe_path == "one.exe");
  CHECK(fx.games.Find("two")->name == "Two");
  CHECK(fx.games.Find("two")->exe_path == "two.exe");
}

TEST_CASE("LutrisImporter keeps a game Mira moved, even one an older Mira left as a Lutris game") {
  if (!HaveSqlite3()) return;

  Fixture fx("lutris-moved");
  const fs::path library = fx.state_dir / "library";
  REQUIRE(fx.config.Set("other_folders", nlohmann::json::array({library.string()})).has_value());
  const fs::path base = fx.lutris_dir.parent_path();
  const fs::path game_dir = base / "lutris-moved-game" / "Blue Prince";
  const fs::path prefix_dir = base / "lutris-moved-prefix";
  const fs::path old_game_dir = base / "lutris-old-move-game";
  const fs::path old_prefix_dir = base / "lutris-old-move-prefix";
  test::Touch(game_dir / "BLUE PRINCE.exe", "exe");
  test::Touch(old_game_dir / "Game.exe", "exe");
  fs::create_directories(prefix_dir / "drive_c");
  fs::create_directories(old_prefix_dir / "drive_c");
  REQUIRE(BuildFixtureDb(fx.lutris_dir / "pga.db",
                         {{"Blue Prince", "blue-prince", "wine", "blue-prince-1", {}},
                          {"Jump King", "jump-king", "wine", "jump-king-1", {}}})
              .has_value());
  WriteYaml(fx, "blue-prince-1", (game_dir / "BLUE PRINCE.exe").string(), prefix_dir.string());
  WriteYaml(fx, "jump-king-1", (old_game_dir / "Game.exe").string(), old_prefix_dir.string());

  lutris::LutrisImporter importer(fx.config, fx.games, fx.events);
  REQUIRE(importer.Import().has_value());
  const auto imported = fx.games.Find("blue-prince");
  REQUIRE(imported.has_value());
  const auto moved = library::Relocate(fx.config, *imported, {}, fx.games.All());
  REQUIRE(moved.has_value());
  REQUIRE(fx.games.Upsert(*moved).has_value());

  // Only the prefix moved, the way the old move left Lutris games.
  const fs::path moved_prefix = fx.state_dir / "prefixes" / "jump-king";
  fs::create_directories(moved_prefix.parent_path());
  fs::rename(old_prefix_dir, moved_prefix);
  REQUIRE(fx.games.Update("jump-king", [&](model::Game& g) { g.data_dir = moved_prefix.string(); })
              .has_value());

  for (int round = 0; round < 2; ++round) {  // a second re-import changes nothing more
    const auto again = importer.Import();
    REQUIRE(again.has_value());
    CHECK(again->added == 0);
    CHECK(fx.games.All().size() == 2);
  }
  const auto kept = fx.games.Find("blue-prince");
  REQUIRE(kept.has_value());
  CHECK(kept->install_path == moved->install_path);
  CHECK(kept->data_dir == moved->data_dir);
  CHECK(fs::exists(fs::path(kept->install_path) / kept->exe_path));
  CHECK(kept->source == "manual");  // Lutris can't run it from there, so it's Mira's own
  const auto taken = fx.games.Find("jump-king");
  REQUIRE(taken.has_value());
  CHECK(taken->source == "manual");
  CHECK(taken->data_dir == moved_prefix.string());
}

TEST_CASE(
    "LutrisImporter brings Lutris's playtime and last played until Mira has played the game "
    "itself") {
  if (!HaveSqlite3()) return;

  Fixture fx("lutris-play");
  const fs::path game_dir = fx.lutris_dir.parent_path() / "lutris-play-game";
  fs::create_directories(game_dir);
  const auto build = [&](std::int64_t lastplayed, double hours) {
    fs::remove(fx.lutris_dir / "pga.db");
    REQUIRE(BuildFixtureDb(fx.lutris_dir / "pga.db",
                           {{"Celeste", "celeste", "wine", "celeste-1", {}, lastplayed, hours}})
                .has_value());
  };
  WriteYaml(fx, "celeste-1", game_dir.string() + "/Celeste.exe", game_dir.string());
  lutris::LutrisImporter importer(fx.config, fx.games, fx.events);

  build(1780112448, 118.5);
  REQUIRE(importer.Import().has_value());
  CHECK(fx.games.Find("celeste")->last_played_at == 1780112448);
  CHECK(fx.games.Find("celeste")->play_seconds == 118 * 3600 + 1800);

  build(1790000000, 120);  // played more in Lutris
  REQUIRE(importer.Import().has_value());
  CHECK(fx.games.Find("celeste")->play_seconds == 120 * 3600);

  // Once Mira has a session of its own, its record stays.
  REQUIRE(fx.games
              .Update("celeste",
                      [](model::Game& g) {
                        g.last_session_at = 1791000000;
                        g.last_played_at = 1791000000;
                        g.play_seconds = 5;
                      })
              .has_value());
  build(1792000000, 200);
  REQUIRE(importer.Import().has_value());
  CHECK(fx.games.Find("celeste")->last_played_at == 1791000000);
  CHECK(fx.games.Find("celeste")->play_seconds == 5);
}
