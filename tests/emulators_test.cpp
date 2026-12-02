#include "emulators/Emulators.h"

#include <doctest.h>

#include <algorithm>
#include <filesystem>

#include "core/Strings.h"
#include "library/Scanner.h"
#include "library/SourceRemoval.h"
#include "runner/EmulatorRunner.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

TEST_CASE("emulators: each one is listed under exactly one maker") {
  for (const emulators::Emulator& emulator : emulators::All()) {
    INFO("emulator: ", emulator.id);
    const auto count = std::ranges::count_if(emulators::Makers(), [&](const emulators::Maker& m) {
      return std::ranges::contains(m.emulators, std::string_view(emulator.id));
    });
    CHECK(count == 1);
  }
  for (const emulators::Maker& maker : emulators::Makers())
    for (const std::string_view id : maker.emulators) CHECK(emulators::Find(id) != nullptr);
}

TEST_CASE("emulators: ROM names lose their dump tags but keep disc numbers") {
  CHECK(emulators::CleanName("Metroid Fusion (USA) [!].gba") == "Metroid Fusion");
  CHECK(emulators::CleanName("Final_Fantasy_VII (USA) (Disc 2).cue") ==
        "Final Fantasy VII (Disc 2)");
  CHECK(emulators::CleanName("Chrono Trigger (Rev 1).sfc") == "Chrono Trigger");
}

TEST_CASE("emulators: a folder imports its games, hides what a cue names, and they go missing") {
  test::TestEnv env("emulators-import");
  const emulators::Emulator& duckstation = *emulators::Find("duckstation");
  const emulators::Emulator& rpcs3 = *emulators::Find("rpcs3");
  const fs::path ps1 = emulators::RomDir(env.config, duckstation);
  // A cue naming its own folder mustn't make the folder one of the game's files.
  test::Touch(ps1 / "Crash" / "Crash Bandicoot (USA).cue",
              "FILE \"Crash Bandicoot (USA).bin\" BINARY\nFILE \".\" BINARY\n");
  test::Touch(ps1 / "Crash" / "Crash Bandicoot (USA).bin");
  test::Touch(ps1 / "Spyro (USA).chd");
  test::Touch(ps1 / "notes.txt");
  // A playlist beside the folder of its discs is one game.
  test::Touch(ps1 / "Legend.m3u", "Legend/Legend (Disc 1).chd\nLegend/Legend (Disc 2).chd\n");
  test::Touch(ps1 / "Legend" / "Legend (Disc 1).chd");
  test::Touch(ps1 / "Legend" / "Legend (Disc 2).chd");
  test::Touch(ps1 / "Homebrew" / "EBOOT.PBP");
  test::Touch(ps1 / "Homebrew" / "module.pbp");
  test::Touch(emulators::RomDir(env.config, rpcs3) / "BLUS30001" / "PS3_GAME" / "USRDIR" /
              "EBOOT.BIN");

  const auto summary = emulators::Import(env.config, env.games, env.events, duckstation);
  REQUIRE(summary);
  CHECK(summary->added == 4);
  const auto crash = env.games.Find("duckstation-crash-crash-bandicoot-usa");
  REQUIRE(crash);
  CHECK(crash->name == "Crash Bandicoot");
  CHECK(crash->exe_path == "Crash Bandicoot (USA).cue");
  CHECK(crash->runner_ref == "emulator:duckstation");
  CHECK(emulators::GameFiles(env.config, *crash).size() == 2);
  CHECK(env.games.Find("duckstation-homebrew-eboot")->name == "Homebrew");

  REQUIRE(emulators::Import(env.config, env.games, env.events, rpcs3));
  const auto ps3 = env.games.Find("rpcs3-blus30001");
  REQUIRE(ps3);
  CHECK(ps3->exe_path == "PS3_GAME/USRDIR/EBOOT.BIN");

  // A DOS game is its folder, started by the file named like it; one the user picks stays picked.
  const emulators::Emulator& dosbox = *emulators::Find("dosbox");
  const fs::path dos = emulators::RomDir(env.config, dosbox);
  test::Touch(dos / "Doom" / "SETUP.EXE");
  test::Touch(dos / "Doom" / "DOOM.EXE");
  test::Touch(dos / "Keen" / "INSTALL.BAT");
  test::Touch(dos / "Keen" / "KEEN4E.EXE");
  REQUIRE(emulators::Import(env.config, env.games, env.events, dosbox));
  CHECK(env.games.Find("dosbox-doom")->exe_path == "DOOM.EXE");
  CHECK(env.games.Find("dosbox-keen")->exe_path == "KEEN4E.EXE");
  CHECK(emulators::StartChoices(env.config, *env.games.Find("dosbox-keen")) ==
        std::vector<std::string>{"KEEN4E.EXE", "INSTALL.BAT"});
  CHECK(emulators::StartChoices(env.config, *env.games.Find("dosbox-doom")).empty());
  REQUIRE(env.games.Update("dosbox-doom", [](model::Game& g) { g.exe_path = "SETUP.EXE"; }));
  REQUIRE(emulators::Import(env.config, env.games, env.events, dosbox));
  CHECK(env.games.Find("dosbox-doom")->exe_path == "SETUP.EXE");
  CHECK(env.games.All().size() == 7);

  fs::remove(ps1 / "Spyro (USA).chd");
  REQUIRE(emulators::Import(env.config, env.games, env.events, duckstation));
  CHECK(env.games.Find("duckstation-spyro-usa")->status == model::GameStatus::Missing);
}

TEST_CASE("emulators: added files are copied or moved in, run, and move to another emulator") {
  test::TestEnv env("emulators-add");
  const emulators::Emulator& snes9x = *emulators::Find("snes9x");
  const emulators::Emulator& mesen = *emulators::Find("mesen");
  test::Touch(env.dir / "bin" / "snes9x", "", true);
  test::Touch(env.dir / "bin" / "Mesen", "", true);
  REQUIRE(env.config.Set("emulators.snes9x.bin", (env.dir / "bin" / "snes9x").string()));
  REQUIRE(env.config.Set("emulators.mesen.bin", (env.dir / "bin" / "Mesen").string()));
  const fs::path downloads = env.dir / "Downloads";
  test::Touch(downloads / "Super Metroid (USA).sfc");
  test::Touch(downloads / "Earthbound (USA).smc");
  test::Touch(downloads / "readme.txt");

  CHECK_FALSE(emulators::AddFiles(env.config, env.games, env.events, snes9x,
                                  {downloads / "readme.txt"}, false));
  test::Touch(downloads / "CMFileManager" / "EBOOT.PBP");
  REQUIRE(emulators::AddFiles(env.config, env.games, env.events, *emulators::Find("ppsspp"),
                              {downloads / "CMFileManager" / "EBOOT.PBP"}, false));
  CHECK(env.games.Find("ppsspp-cmfilemanager-eboot")->name == "CMFileManager");
  REQUIRE(emulators::AddFiles(env.config, env.games, env.events, snes9x,
                              {downloads / "Super Metroid (USA).sfc"}, false));
  REQUIRE(emulators::AddFiles(env.config, env.games, env.events, snes9x,
                              {downloads / "Earthbound (USA).smc"}, true));
  CHECK(fs::exists(downloads / "Super Metroid (USA).sfc"));
  CHECK_FALSE(fs::exists(downloads / "Earthbound (USA).smc"));
  // Moving one of two cues that share a track leaves the other cue its track.
  const emulators::Emulator& duckstation = *emulators::Find("duckstation");
  test::Touch(downloads / "Dino.bin");
  test::Touch(downloads / "Dino (USA).cue", "FILE \"Dino.bin\" BINARY\n");
  test::Touch(downloads / "Dino (Europe).cue", "FILE \"Dino.bin\" BINARY\n");
  REQUIRE(emulators::AddFiles(env.config, env.games, env.events, duckstation,
                              {downloads / "Dino (USA).cue"}, true));
  CHECK(fs::exists(downloads / "Dino.bin"));
  CHECK(fs::exists(emulators::RomDir(env.config, duckstation) / "Dino.bin"));
  CHECK_FALSE(fs::exists(downloads / "Dino (USA).cue"));
  // Deleting it leaves the track another cue beside it still names.
  const fs::path ps1 = emulators::RomDir(env.config, duckstation);
  test::Touch(ps1 / "Dino (Europe).cue", "FILE \"Dino.bin\" BINARY\n");
  const auto dino = env.games.Find("duckstation-dino-usa");
  REQUIRE(dino);
  REQUIRE(library::DeleteGameFiles(env.config, *dino, env.games.All()));
  CHECK_FALSE(fs::exists(ps1 / "Dino (USA).cue"));
  CHECK(fs::exists(ps1 / "Dino.bin"));

  auto game = env.games.Find("snes9x-super-metroid-usa");
  REQUIRE(game);
  const runner::EmulatorRunner runner(env.config);
  const auto command = runner.BuildCommand(*game, std::nullopt);
  REQUIRE(command);
  CHECK(command->argv ==
        std::vector<std::string>{
            (env.dir / "bin" / "snes9x").string(),
            (emulators::RomDir(env.config, snes9x) / "Super Metroid (USA).sfc").string()});

  // Others on this computer's PATH (ares, bsnes) may be offered too.
  CHECK(std::ranges::contains(emulators::Alternatives(env.config, *game), &mesen));
  const auto moved = emulators::MoveGame(env.config, env.games, *game, mesen);
  REQUIRE(moved);
  CHECK(moved->source == "mesen");
  CHECK(fs::exists(emulators::RomDir(env.config, mesen) / "Super Metroid (USA).sfc"));
  // Mesen's import finds it as the same game, and leaves Snes9x's games in a folder they share.
  REQUIRE(env.config.Set("emulators.mesen.game_dirs",
                         nlohmann::json::array({emulators::RomDir(env.config, snes9x).string()})));
  const auto summary = emulators::Import(env.config, env.games, env.events, mesen);
  REQUIRE(summary);
  CHECK(summary->added == 0);
  CHECK(env.games.Find("snes9x-earthbound-usa")->source == "snes9x");
}

TEST_CASE("emulators: a download source reads as a repository whether given as one or a link") {
  CHECK(strings::GithubRepo("https://github.com/someone/duckstation") == "someone/duckstation");
  CHECK(strings::GithubRepo("someone/duckstation") == "someone/duckstation");
}

TEST_CASE(
    "emulators: an emulator's AppImage in a library folder sets up its source instead of a game") {
  CHECK(emulators::Recognize("DuckStation-x64.AppImage")->id == "duckstation");
  CHECK(emulators::Recognize("pcsx2-v2.2.0-linux-appimage-x64-Qt.AppImage")->id == "pcsx2");
  CHECK(emulators::Recognize("Dolphin_Emulator-x86_64.AppImage")->id == "dolphin");
  CHECK(emulators::Recognize("Eden Rising.AppImage") == nullptr);
  CHECK(emulators::Recognize("Ares-of-War-1.0.AppImage") == nullptr);
  CHECK(emulators::Recognize("Celeste.AppImage") == nullptr);

  test::TestEnv env("emulators-adopt");
  const fs::path root = env.dir / "Applications";
  test::Touch(root / "mGBA-0.10.5-appimage-x64.appimage", "", true);
  REQUIRE(env.config.Set("other_folders", nlohmann::json::array({root.string()})));
  library::Scanner(env.config, env.games, env.events).ScanAll();
  CHECK(env.games.All().empty());
  CHECK(env.config.GetString("emulators.mgba.bin") ==
        (root / "mGBA-0.10.5-appimage-x64.appimage").string());
  CHECK(env.games.Source("mgba").added);
}

TEST_CASE(
    "emulators: a desktop entry that runs one of its games becomes that game, kept in place or "
    "moved") {
  test::TestEnv env("emulators-existing");
  const emulators::Emulator& mgba = *emulators::Find("mgba");
  const fs::path elsewhere = env.dir / "my-roms";
  test::Touch(elsewhere / "Fusion.gba");
  test::Touch(elsewhere / "Zero.gba");
  for (const auto& [id, file] :
       {std::pair{"desktop-entry-fusion", "Fusion.gba"}, {"desktop-entry-zero", "Zero.gba"}}) {
    model::Game shortcut;
    shortcut.id = id;
    shortcut.name = file;
    shortcut.source = "desktop-entry";
    shortcut.exe_path = "/usr/bin/mgba-qt";
    shortcut.args = "-f " + (elsewhere / file).string();
    shortcut.play_seconds = 60;
    REQUIRE(env.games.Upsert(shortcut).has_value());
  }
  REQUIRE(emulators::FindExisting(env.config, env.games, mgba).shortcuts.size() == 2);

  REQUIRE(emulators::AdoptExisting(env.config, env.games, env.events, mgba, /*move=*/false));
  const auto kept = env.games.Find("desktop-entry-fusion");
  REQUIRE(kept);
  CHECK(kept->source == "mgba");
  CHECK(kept->install_path == elsewhere.string());
  CHECK(kept->play_seconds == 60);
  CHECK(kept->args.empty());
  // Outside its folder, so its next import leaves it alone.
  REQUIRE(emulators::Import(env.config, env.games, env.events, mgba));
  CHECK(env.games.Find("desktop-entry-fusion"));

  REQUIRE(env.games.Update("desktop-entry-zero", [&](model::Game& game) {
    game.source = "desktop-entry";
    game.exe_path = "/usr/bin/mgba-qt";
    game.args = (elsewhere / "Zero.gba").string();
  }));
  REQUIRE(emulators::AdoptExisting(env.config, env.games, env.events, mgba, /*move=*/true));
  const auto moved = env.games.Find("desktop-entry-zero");
  REQUIRE(moved);
  CHECK(moved->install_path == emulators::RomDir(env.config, mgba).string());
  CHECK(fs::exists(emulators::RomDir(env.config, mgba) / "Zero.gba"));
  CHECK_FALSE(fs::exists(elsewhere / "Zero.gba"));
}
