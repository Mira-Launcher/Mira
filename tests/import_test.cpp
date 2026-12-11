#include "library/Import.h"

#include <doctest.h>

#include <filesystem>
#include <format>
#include <json.hpp>

#include "core/Strings.h"
#include "library/ImportSummary.h"
#include "library/PeVersion.h"
#include "support/TestEnv.h"

using namespace mira;
using test::TestEnv;
using test::Touch;
namespace fs = std::filesystem;

TEST_CASE("import moves a dropped path into the right library root") {
  TestEnv env("import");
  const fs::path games = env.dir / "Games";
  const fs::path apps = env.dir / "Applications";
  REQUIRE(env.config.Set("other_folders", nlohmann::json::array({games.string(), apps.string()}))
              .has_value());

  const fs::path folder = env.dir / "dropped" / "Some Game";
  fs::create_directories(folder);
  const auto as_game = library::ImportInto(env.config, folder, library::ImportKind::kGame);
  REQUIRE(as_game.has_value());
  CHECK(*as_game == games / "Some Game");

  const fs::path file = env.dir / "dropped" / "tool.AppImage";
  Touch(file, "", true);
  const auto as_app = library::ImportInto(env.config, file, library::ImportKind::kApp);
  REQUIRE(as_app.has_value());
  CHECK(*as_app == apps / "tool.AppImage");

  const fs::path again = env.dir / "again" / "Some Game";
  fs::create_directories(again);
  const auto taken = library::ImportInto(env.config, again, library::ImportKind::kGame);
  REQUIRE_FALSE(taken.has_value());
  CHECK(taken.error().code == "target_exists");

  const auto inside = library::ImportInto(env.config, *as_game, library::ImportKind::kGame);
  REQUIRE_FALSE(inside.has_value());
  CHECK(inside.error().code == "already_in_library");

  // A folder with a generic name is named for its program's product name, when it has one.
  const fs::path wine_exe = "/usr/lib/wine/x86_64-windows/conhost.exe";
  const std::string product = strings::CleanGameName(library::PeProductName(wine_exe));
  if (fs::exists(wine_exe) && !strings::IsGenericName(product)) {
    const fs::path generic = env.dir / "dropped2" / "New folder";
    fs::create_directories(generic);
    fs::copy_file(wine_exe, generic / "conhost.exe");
    const auto named = library::ImportInto(env.config, generic, library::ImportKind::kGame);
    REQUIRE(named.has_value());
    CHECK(named->filename() == product);
  }

  // Out of free names, the drop is left under the name it came with.
  const fs::path crowded = env.dir / "crowded" / "Taken";
  fs::create_directories(crowded);
  fs::create_directories(games / "Taken");
  for (int copy = 2; copy <= 21; ++copy)
    fs::create_directories(games / std::format("Taken ({})", copy));
  const auto none = library::ImportUnderFreeName(env.config, crowded, library::ImportKind::kGame);
  REQUIRE_FALSE(none.has_value());
  CHECK(fs::exists(crowded));
}

TEST_CASE("a source's game whose install folder is gone goes Missing, and other sources' stay") {
  TestEnv env("import-gone-missing");
  const auto add = [&](const std::string& id, const std::string& source, const fs::path& dir) {
    model::Game game;
    game.id = id;
    game.name = id;
    game.source = source;
    game.install_path = dir.string();
    game.status = model::GameStatus::Ready;
    REQUIRE(env.games.Upsert(game).has_value());
  };
  const fs::path present = env.dir / "present";
  fs::create_directories(present);
  add("heroic-gone", "heroic", env.dir / "gone-heroic");
  add("heroic-present", "heroic", present);
  add("amazon-gone", "amazon", env.dir / "gone-amazon");
  const auto status = [&](const char* id) { return env.games.Find(id)->status; };

  library::MarkGoneMissing(env.events, env.games, "heroic");
  CHECK(status("heroic-gone") == model::GameStatus::Missing);
  CHECK(status("heroic-present") == model::GameStatus::Ready);
  // A source that doesn't list its installs never marks its own.
  CHECK(status("amazon-gone") == model::GameStatus::Ready);
}
