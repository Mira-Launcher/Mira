#include <doctest.h>

#include <filesystem>
#include <fstream>

#include "config/Config.h"
#include "core/Files.h"
#include "core/Paths.h"
#include "library/PrefixNaming.h"
#include "library/Relocate.h"
#include "support/TestEnv.h"

using namespace mira;
using test::TempDir;
namespace fs = std::filesystem;
using nlohmann::json;

TEST_CASE("PrefixDir names prefixes by game name, avoids collisions, and follows the disk") {
  test::TestEnv env("prefix-naming");
  config::Config& config = env.config;
  const auto root_at = [&](const fs::path& root) {
    REQUIRE(config.Set("prefix_root", root.string()).has_value());
    return root;
  };
  model::Game game;
  game.id = "gog-1207660413";
  game.name = "Celeste";

  // Slugified game name by default; a real directory in the way adds a numeric suffix.
  const fs::path root = root_at(env.dir / "slug");
  CHECK(library::PrefixDir(config, game).filename() == "celeste");
  fs::create_directories(root / "celeste");
  CHECK(library::PrefixDir(config, game).filename() == "celeste-2");

  // A folder another game already owns is skipped though nothing is on disk, but a game's own
  // isn't a collision.
  const fs::path owned_root = root_at(env.dir / "owned");
  model::Game first;
  first.id = "a";
  first.name = "Celeste";
  first.data_dir = (owned_root / "celeste").string();
  REQUIRE(env.games.Upsert(first).has_value());
  model::Game second;
  second.id = "b";
  second.name = "Celeste";
  CHECK(library::PrefixDir(config, env.games, second).filename() == "celeste-2");
  CHECK(library::PrefixDir(config, env.games, first).filename() == "celeste");

  // A name with no letters or digits still gets a folder of its own.
  const fs::path empty_root = root_at(env.dir / "empty");
  model::Game symbols;
  symbols.id = "itch-42";
  symbols.name = "!!!";
  const fs::path symbols_prefix = library::PrefixDir(config, symbols);
  CHECK(symbols_prefix.parent_path() == empty_root);
  CHECK_FALSE(symbols_prefix.filename().empty());

  // A library folder outside a Mira folder keeps its prefixes in the default prefix root.
  const fs::path home = env.dir / "home";
  const fs::path prefix_root = root_at(home / "Mira" / "prefixes");
  REQUIRE(config.Set("other_folders", json::array({(home / "Games").string()})).has_value());
  game.id = "celeste";
  game.install_path = (home / "Games" / "Celeste").string();
  CHECK(library::PrefixDir(config, game) == prefix_root / "celeste");

  // With prefixes_in_one_folder off, another disk's Mira folder takes the game that is on it; a
  // library folder there that isn't inside it still does; with no Mira folder each game keeps its
  // prefix in its own folder.
  if (const auto other_disk = test::OtherDiskDir("prefix-naming-disk");
      test::Has(other_disk.has_value(), "a second disk")) {
    const fs::path mira = *other_disk / "Mira";
    fs::create_directories(mira / "Games" / "Celeste");
    REQUIRE(config.Set("mira_folders", json::array({mira.string()})).has_value());
    // By default every prefix stays in the prefix folder.
    game.install_path = (mira / "Games" / "Celeste").string();
    CHECK(library::PrefixDir(config, game) == prefix_root / "celeste");
    REQUIRE(config.Set("prefixes_in_one_folder", false).has_value());
    game.install_path = (home / "Games" / "Celeste").string();
    CHECK(library::PrefixDir(config, game).parent_path() == prefix_root);
    game.install_path = (mira / "Games" / "Celeste").string();
    CHECK(library::PrefixDir(config, game) == mira / "prefixes" / "celeste");

    const fs::path outside = *other_disk / "outside";
    fs::create_directories(outside / "Games" / "Celeste");
    REQUIRE(config.Set("other_folders", json::array({(outside / "Games").string()})).has_value());
    game.install_path = (outside / "Games" / "Celeste").string();
    CHECK(library::PrefixDir(config, game) == mira / "prefixes" / "celeste");

    const fs::path drive = *other_disk / "drive";
    fs::create_directories(drive / "Games" / "Celeste");
    REQUIRE(config.Set("mira_folders", json::array()).has_value());
    REQUIRE(config.Set("other_folders", json::array({(drive / "Games").string()})).has_value());
    game.install_path = (drive / "Games" / "Celeste").string();
    CHECK(library::PrefixDir(config, game) == drive / "Games" / "Celeste" / "prefix");
  }

  // The raw id when prefix_naming is "id".
  const fs::path id_root = root_at(env.dir / "id");
  REQUIRE(config.Set("prefix_naming", "id").has_value());
  game.id = "gog-1207660413";
  game.install_path.clear();
  CHECK(library::PrefixDir(config, game) == id_root / "gog-1207660413");
}

TEST_CASE("Relocate leaves a prefix where it belongs, and only moves what was asked") {
  test::TestEnv env("relocate-keeps-prefix");
  config::Config& config = env.config;
  const fs::path prefixes = env.dir / "prefixes";
  REQUIRE(config.Set("prefix_root", prefixes.string()).has_value());

  // Already at its named directory.
  fs::create_directories(prefixes / "celeste" / "drive_c");
  model::Game game;
  game.id = "gog-1207660413";
  game.name = "Celeste";
  game.data_dir = (prefixes / "celeste").string();
  auto relocated = library::Relocate(config, game);
  REQUIRE(relocated.has_value());
  CHECK(relocated->data_dir == game.data_dir);
  CHECK(fs::is_directory(prefixes / "celeste" / "drive_c"));

  // With only an install target, the files move and the prefix stays.
  const fs::path library = env.dir / "library";
  const fs::path elsewhere = env.dir / "elsewhere";
  REQUIRE(config.Set("other_folders", json::array({library.string()})).has_value());
  fs::create_directories(library / "old" / "Celeste");
  fs::create_directories(elsewhere / "pfx" / "drive_c");
  model::Game moved;
  moved.id = "celeste";
  moved.name = "Celeste";
  moved.install_path = (library / "old" / "Celeste").string();
  moved.data_dir = (elsewhere / "pfx").string();  // outside prefix_root
  library::RelocateRequest request;
  request.install_path = library / "new" / "Celeste";
  request.only_given = true;
  relocated = library::Relocate(config, moved, request);
  REQUIRE(relocated.has_value());
  CHECK(relocated->install_path == (library / "new" / "Celeste").string());
  CHECK(fs::is_directory(library / "new" / "Celeste"));
  CHECK(relocated->data_dir == moved.data_dir);
  CHECK(fs::is_directory(elsewhere / "pfx" / "drive_c"));

  // Undoing a lone AppImage's move puts back the file, not its folder.
  fs::create_directories(library / "apps" / "Tool");
  {
    std::ofstream(library / "apps" / "Tool" / "tool.AppImage") << "x";
  }
  fs::create_directories(library / "apps" / "Tool" / "data");
  model::Game image;
  image.id = "tool";
  image.name = "Tool";
  image.install_path = (library / "apps" / "Tool").string();
  image.exe_path = "tool.AppImage";
  library::RelocateRequest to_sorted;
  to_sorted.install_path = library / "sorted" / "Tool";
  to_sorted.only_given = true;
  relocated = library::Relocate(config, image, to_sorted);
  REQUIRE(relocated.has_value());
  CHECK(fs::exists(library / "sorted" / "Tool" / "tool.AppImage"));
  library::UndoRelocate(image, *relocated);
  CHECK(fs::exists(library / "apps" / "Tool" / "tool.AppImage"));
  CHECK(fs::is_directory(library / "apps" / "Tool" / "data"));

  // A store launcher's shared prefix stays.
  fs::create_directories(prefixes / "microsoft-365" / "drive_c");
  model::Game word;
  word.id = "office-word";
  word.name = "Word";
  word.source = "office";
  word.source_ref = "word";
  word.data_dir = (prefixes / "microsoft-365").string();
  relocated = library::Relocate(config, word);
  REQUIRE(relocated.has_value());
  CHECK(relocated->data_dir == word.data_dir);
  CHECK(fs::is_directory(prefixes / "microsoft-365" / "drive_c"));
  library::RelocateRequest to_word;
  to_word.data_dir = prefixes / "word";
  CHECK_FALSE(library::Relocate(config, word, to_word).has_value());

  // So does Steam's compatdata prefix.
  const fs::path compatdata = env.dir / "compatdata";
  fs::create_directories(compatdata / "1533420" / "pfx");
  model::Game steam;
  steam.id = "steam-1533420";
  steam.name = "Neon White";
  steam.source = "steam";
  steam.runner_ref = "steam:1533420";
  steam.data_dir = (compatdata / "1533420").string();
  relocated = library::Relocate(config, steam);
  REQUIRE(relocated.has_value());
  CHECK(relocated->data_dir == steam.data_dir);
  CHECK(fs::is_directory(compatdata / "1533420" / "pfx"));
  library::RelocateRequest to_steam;
  to_steam.data_dir = prefixes / "neon-white";
  CHECK_FALSE(library::Relocate(config, steam, to_steam).has_value());

  // A prefix that can't move puts the install back, and a finished move can be undone.
  fs::create_directories(library / "blocked-src" / "Game");
  test::Touch(library / "blocked-src" / "Game" / "game.bin", "x");
  fs::create_directories(prefixes / "blocked" / "drive_c");
  fs::create_directories(prefixes / "taken" / "occupied");
  model::Game blocked;
  blocked.id = "blocked";
  blocked.name = "Blocked";
  blocked.install_path = (library / "blocked-src" / "Game").string();
  blocked.data_dir = (prefixes / "blocked").string();
  library::RelocateRequest both;
  both.install_path = library / "blocked-dst" / "Game";
  both.data_dir = prefixes / "taken";
  CHECK_FALSE(library::Relocate(config, blocked, both).has_value());
  CHECK(fs::exists(library / "blocked-src" / "Game" / "game.bin"));
  CHECK_FALSE(fs::exists(library / "blocked-dst" / "Game"));
  CHECK(fs::is_directory(prefixes / "blocked" / "drive_c"));
  both.data_dir = prefixes / "moved";
  relocated = library::Relocate(config, blocked, both);
  REQUIRE(relocated.has_value());
  CHECK(fs::exists(library / "blocked-dst" / "Game" / "game.bin"));
  CHECK(fs::is_directory(prefixes / "moved" / "drive_c"));
  library::UndoRelocate(blocked, *relocated);
  CHECK(fs::exists(library / "blocked-src" / "Game" / "game.bin"));
  CHECK(fs::is_directory(prefixes / "blocked" / "drive_c"));

  // A failed store game is provisioned again.
  model::Game store_game;
  store_game.runner_ref = "proton:GE-Proton9-20";
  store_game.data_dir = "/prefixes/celeste";
  store_game.status = model::GameStatus::Ready;
  CHECK_FALSE(library::NeedsProvisioning(store_game));
  store_game.status = model::GameStatus::NotSetUp;
  CHECK(library::NeedsProvisioning(store_game));
  CHECK(library::NeedsProvisioning(std::nullopt));
}

namespace {

struct RelocateEnv {
  test::TestEnv env{"relocate-lutris"};
  fs::path library = env.dir / "library";
  fs::path prefixes = env.config.GetPath("prefix_root");
  fs::path outside = env.dir / "lutris-games";

  RelocateEnv() {
    REQUIRE(env.config.Set("other_folders", json::array({library.string()})).has_value());
  }

  model::Game LutrisGame(const std::string& id, const std::string& name, const fs::path& install,
                         const fs::path& prefix) {
    test::Touch(install / "Game.exe", "exe");
    fs::create_directories(prefix / "drive_c");
    model::Game game;
    game.id = id;
    game.name = name;
    game.source = "lutris";
    game.install_path = install.string();
    game.exe_path = "Game.exe";
    game.data_dir = prefix.string();
    return game;
  }

  Result<model::Game> Relocate(const model::Game& game, const std::vector<model::Game>& all) {
    return library::Relocate(env.config, game, {}, all);
  }
};

}  // namespace

TEST_CASE("Relocate moves a Lutris game into the library, with its prefix and its neighbours") {
  RelocateEnv setup;
  const auto in_setup = [&](const char* scenario) { return setup.outside / scenario; };

  // The files as well as the prefix.
  const model::Game blue = setup.LutrisGame("blue-prince", "Blue Prince", in_setup("blue") / "game",
                                            in_setup("blue") / "prefix");
  auto relocated = setup.Relocate(blue, {blue});
  REQUIRE(relocated.has_value());
  CHECK(paths::IsWithin(relocated->install_path, {setup.library}));
  CHECK(fs::exists(fs::path(relocated->install_path) / "Game.exe"));
  CHECK(paths::IsWithin(relocated->data_dir, {setup.prefixes}));
  CHECK(fs::is_directory(fs::path(relocated->data_dir) / "drive_c"));
  CHECK_FALSE(fs::exists(blue.install_path));

  // A prefix that holds the game as one folder.
  const fs::path prefix = in_setup("nine-sols");
  const model::Game nine = setup.LutrisGame("nine-sols", "Nine Sols",
                                            prefix / "drive_c" / "Games" / "Nine Sols", prefix);
  relocated = setup.Relocate(nine, {nine});
  REQUIRE(relocated.has_value());
  REQUIRE(paths::IsWithin(relocated->data_dir, {setup.prefixes}));
  CHECK(relocated->install_path ==
        (fs::path(relocated->data_dir) / "drive_c" / "Games" / "Nine Sols").string());
  CHECK(fs::exists(fs::path(relocated->install_path) / "Game.exe"));
  CHECK_FALSE(fs::exists(prefix));

  // The same when the install folder is the prefix itself. Lutris links the Wine user to Proton's
  // by an absolute path; a link elsewhere is the user's.
  const fs::path combined = in_setup("cuphead");
  const model::Game cuphead = setup.LutrisGame("cuphead", "Cuphead", combined, combined);
  const fs::path users = combined / "drive_c/users";
  fs::create_directories(users / "steamuser");
  fs::create_directory_symlink(users / "steamuser", users / "emondri");
  fs::create_directory_symlink(setup.outside, users / "elsewhere");
  relocated = setup.Relocate(cuphead, {cuphead});
  REQUIRE(relocated.has_value());
  CHECK(relocated->install_path == relocated->data_dir);
  CHECK(fs::exists(fs::path(relocated->install_path) / "Game.exe"));
  const fs::path moved_users = fs::path(relocated->data_dir) / "drive_c/users";
  CHECK(fs::read_symlink(moved_users / "emondri") == moved_users / "steamuser");
  CHECK(fs::read_symlink(moved_users / "elsewhere") == setup.outside);

  // An install folder that holds other games isn't moved.
  const fs::path shared = in_setup("shared") / "Installed-Games";
  model::Game loose = setup.LutrisGame("osu", "osu!", shared, in_setup("shared") / "unused");
  loose.data_dir.clear();
  const model::Game neighbour =
      setup.LutrisGame("jump-king", "Jump King", shared / "jump-king", shared / "jump-king");
  relocated = setup.Relocate(loose, {loose, neighbour});
  REQUIRE_FALSE(relocated.has_value());
  CHECK(relocated.error().code == "shared_folder");
  CHECK(fs::exists(shared / "Game.exe"));
  CHECK(fs::exists(shared / "jump-king" / "Game.exe"));

  // A program the game only runs stays where it is, without an error.
  const fs::path eden = setup.outside / "Applications" / "Eden.AppImage";
  test::Touch(eden, "appimage", /*executable=*/true);
  test::Touch(shared / "Xenoblade.xci", "rom");
  model::Game runs_eden = loose;
  runs_eden.exe_path = eden.string();
  runs_eden.args = "-f -g '" + (shared / "Xenoblade.xci").string() + "'";
  const auto kept = setup.Relocate(runs_eden, {runs_eden, neighbour});
  REQUIRE(kept.has_value());
  CHECK(kept->install_path == loose.install_path);
  CHECK(fs::exists(eden));

  // But an AppImage leaves it on its own, into a folder of its own.
  test::Touch(shared / "osu.AppImage", "appimage", /*executable=*/true);
  loose.exe_path = "osu.AppImage";
  relocated = setup.Relocate(loose, {loose, neighbour});
  REQUIRE(relocated.has_value());
  CHECK(paths::IsWithin(relocated->install_path, {setup.library}));
  CHECK(fs::exists(fs::path(relocated->install_path) / "osu.AppImage"));
  CHECK_FALSE(fs::exists(shared / "osu.AppImage"));
  CHECK(fs::exists(shared / "jump-king" / "Game.exe"));

  // An AppImage game moves as the file alone, even from a folder of other files.
  const fs::path folder = in_setup("appimages") / "Installed-Games";
  test::Touch(folder / "osu.AppImage", "appimage", /*executable=*/true);
  test::Touch(folder / "Switch-Games" / "game.xci", "rom");  // no game Mira knows, but not osu!'s
  model::Game osu;
  osu.id = "osu-2";
  osu.name = "osu!";
  osu.source = "lutris";
  osu.install_path = folder.string();
  osu.exe_path = "osu.AppImage";
  relocated = setup.Relocate(osu, {osu});
  REQUIRE(relocated.has_value());
  CHECK(paths::IsWithin(relocated->install_path, {setup.library}));
  CHECK(fs::exists(fs::path(relocated->install_path) / "osu.AppImage"));
  CHECK_FALSE(fs::exists(folder / "osu.AppImage"));
  CHECK(fs::exists(folder / "Switch-Games" / "game.xci"));

  // A program outside the game's folder is left alone and still pointed at.
  test::Touch(setup.outside / "Games" / "Xenoblade.xci", "rom");
  model::Game xenoblade;
  xenoblade.id = "xenoblade";
  xenoblade.name = "Xenoblade";
  xenoblade.install_path = (setup.outside / "Games").string();
  xenoblade.exe_path = "../Applications/Eden.AppImage";  // picked relative to the game's folder
  xenoblade.args = "-g '" + (setup.outside / "Games" / "Xenoblade.xci").string() + "'";
  relocated = setup.Relocate(xenoblade, {xenoblade});
  REQUIRE(relocated.has_value());
  CHECK(relocated->install_path == xenoblade.install_path);
  CHECK(relocated->exe_path == eden.string());
  CHECK(fs::exists(eden));
}

TEST_CASE("CopyTree keeps files, links and the exec bit") {
  const fs::path dir = TempDir("copy-tree");
  const fs::path from = dir / "from";
  const fs::path to = dir / "to";
  test::Touch(from / "bin" / "run.sh", "#!/bin/sh\n", /*executable=*/true);
  test::Touch(from / "data.txt", "bytes");
  fs::create_symlink("data.txt", from / "link");
  REQUIRE_FALSE(files::CopyTree(from, to));
  CHECK(files::ReadFile(to / "data.txt") == "bytes");
  CHECK(fs::is_symlink(to / "link"));
  CHECK(fs::read_symlink(to / "link") == "data.txt");
  CHECK((fs::status(to / "bin" / "run.sh").permissions() & fs::perms::owner_exec) !=
        fs::perms::none);
}
