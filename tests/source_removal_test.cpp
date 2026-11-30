#include <doctest.h>

#include "emulators/Emulators.h"
#include "library/SourceRemoval.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

TEST_CASE(
    "Removing sources deletes only inside a root, plans none for a launcher's apps and keeps "
    "emulator data") {
  test::TestEnv env("remove-sources");

  // DeleteInside never deletes the root, above it, or beside it.
  const fs::path root = env.dir / "delete-inside";
  const fs::path beside = env.dir / "delete-inside-outside";
  test::Touch(root / "a" / "b" / "file");
  test::Touch(beside / "keep");
  CHECK_FALSE(library::DeleteInside(root.string(), {root}));
  CHECK_FALSE(library::DeleteInside(root.string(), {root / "a" / "b"}));
  CHECK_FALSE(library::DeleteInside(beside.string(), {root}));
  CHECK(fs::exists(beside / "keep"));
  CHECK(library::DeleteInside((root / "a").string(), {root}));
  CHECK_FALSE(fs::exists(root / "a"));

  // Removing a launcher: its apps' folder goes with the launcher's.
  const fs::path prefix = env.dir / "prefix";
  const fs::path program = prefix / "drive_c" / "Program Files" / "Microsoft Office";
  test::Touch(program / "root" / "Office16" / "WINWORD.EXE");

  model::Game launcher;
  launcher.id = "launcher-office";
  launcher.name = "Microsoft 365";
  launcher.source = "launcher";
  launcher.source_ref = "office";
  launcher.data_dir = prefix.string();
  launcher.install_path = (program / "root" / "Office16").string();
  REQUIRE(env.games.Upsert(launcher).has_value());

  model::Game word = launcher;
  word.id = "office-word";
  word.name = "Word";
  word.source = "office";
  word.source_ref = "word";
  word.exe_path = "WINWORD.EXE";
  REQUIRE(env.games.Upsert(word).has_value());

  const auto plan = library::PlanRemoval(env.config, env.games, "office");
  REQUIRE(plan.has_value());
  REQUIRE(plan->games.size() == 1);
  CHECK(
      plan->games.front().deletes.empty());  // not "its folder", which is the launcher's to delete
  // Deleting the launcher itself takes Word, which is named for it.
  CHECK(plan->in_program_dir == std::vector<std::string>{"Word"});

  const auto removed = library::RemoveSource(env.config, env.games, env.events, "office");
  REQUIRE(removed.has_value());
  CHECK(removed->problems.empty());  // no false "also holds Microsoft 365"
  CHECK(fs::exists(program));        // the prefix and what's in it stay unless data is deleted

  // An emulator: Mira's download goes, and its settings and saves only when asked.
  const fs::path home = env.dir / "home";
  const test::EnvVar home_var("HOME", home.c_str());
  const test::EnvVar config_home("XDG_CONFIG_HOME", (home / ".config").c_str());
  const fs::path tool = env.dir / "tools" / "mgba";
  test::Touch(tool / "mgba.AppImage");
  test::Touch(home / ".config" / "mgba" / "config.ini");

  const fs::path roms = emulators::RomDir(env.config, *emulators::Find("mgba"));
  test::Touch(roms / "Puzzle.gba");
  const auto mgba_plan = library::PlanRemoval(env.config, env.games, "mgba");
  REQUIRE(mgba_plan.has_value());
  CHECK(mgba_plan->program_dir == tool.string());
  CHECK(mgba_plan->uninstall.empty());  // a download, not a package
  REQUIRE(mgba_plan->data.size() == 1);

  // Its ROM folder is kept unless asked.
  CHECK(mgba_plan->rom_folder == roms.string());
  REQUIRE(library::RemoveSource(env.config, env.games, env.events, "mgba").has_value());
  CHECK(fs::exists(roms / "Puzzle.gba"));
  // While it holds a game of its own, only together with deleting it.
  model::Game rom;
  rom.id = "mgba-puzzle";
  rom.name = "Puzzle";
  rom.source = "mgba";
  rom.runner_ref = "emulator:mgba";
  rom.install_path = roms.string();
  rom.exe_path = "Puzzle.gba";
  REQUIRE(env.games.Upsert(rom).has_value());
  REQUIRE(library::RemoveSource(env.config, env.games, env.events, "mgba", false,
                                {.delete_rom_folder = true})
              .has_value());
  CHECK(fs::exists(roms / "Puzzle.gba"));
  // With no games of its own in it, it can go on its own.
  REQUIRE(library::RemoveSource(env.config, env.games, env.events, "mgba", false,
                                {.delete_rom_folder = true})
              .has_value());
  CHECK_FALSE(fs::exists(roms));
  CHECK_FALSE(env.games.Source("mgba").enabled);  // a later import doesn't add it back
  CHECK_FALSE(fs::exists(tool));
  CHECK(fs::exists(home / ".config" / "mgba" / "config.ini"));
  REQUIRE(library::RemoveSource(env.config, env.games, env.events, "mgba", /*delete_data=*/true)
              .has_value());
  CHECK_FALSE(fs::exists(home / ".config" / "mgba"));
}
