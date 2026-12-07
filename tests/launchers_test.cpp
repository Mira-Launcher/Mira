#include "launchers/Launchers.h"

#include <doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>

#include "config/Config.h"
#include "launchers/Autodesk.h"
#include "launchers/Launchers.h"
#include "launchers/Office.h"
#include "library/WinePrefix.h"
#include "migrate/GameEnv.h"
#include "runner/WindowsTheme.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

TEST_CASE("launchers: Ubisoft installs are read from system.reg") {
  const fs::path prefix = test::TempDir("launcher-reg");
  fs::create_directories(prefix / "drive_c");
  std::ofstream(prefix / "system.reg")
      << "WINE REGISTRY Version 2\n\n"
         "[Software\\\\Wow6432Node\\\\Ubisoft\\\\Launcher\\\\Installs\\\\5595] 1700000000\n"
         "\"InstallDir\"=\"C:/Program Files (x86)/Ubisoft/Ubisoft Game "
         "Launcher/games/Trackmania/\"\n\n"
         "[Software\\\\Wow6432Node\\\\Ubisoft\\\\Launcher\\\\Installs\\\\5595\\\\Nested] "
         "1700000000\n"
         "\"InstallDir\"=\"C:\\\\nope\"\n";

  const auto installs = library::ReadRegSubkeys(
      prefix / "system.reg", "Software\\Wow6432Node\\Ubisoft\\Launcher\\Installs");
  REQUIRE(installs.size() == 1);
  const std::string dir = installs.at("5595").at("InstallDir");
  CHECK(launchers::HostPath(prefix, dir) ==
        prefix / "drive_c/Program Files (x86)/Ubisoft/Ubisoft Game Launcher/games/Trackmania");
}

TEST_CASE("launchers: Battle.net and EA games are found in their prefixes, and go missing") {
  test::TestEnv env("launcher-import");
  const fs::path battlenet = env.dir / "prefixes" / "battle-net";
  const fs::path ea = env.dir / "prefixes" / "ea";
  test::Touch(battlenet / "drive_c" / "Program Files (x86)" / "Hearthstone" / "Hearthstone.exe");
  test::Touch(battlenet / "drive_c" / "Program Files" / "Diablo IV" / "Diablo IV.exe");
  const fs::path titanfall = ea / "drive_c" / "Program Files" / "EA Games" / "Titanfall2";
  test::Touch(titanfall / "Titanfall2.exe");
  test::Touch(titanfall / "__Installer" / "installerdata.xml",
              "<DiPManifest>"
              "<contentIDs><contentID>1063734</contentID><contentID>1065733</contentID>"
              "</contentIDs>"
              "<gameTitles><gameTitle locale=\"en_US\">Titanfall 2</gameTitle></gameTitles>"
              "</DiPManifest>");

  for (const auto& [id, prefix] : {std::pair{"battlenet", battlenet}, std::pair{"ea", ea}}) {
    model::Game host;
    host.id = "launcher-" + std::string(id);
    host.source = "launcher";
    host.source_ref = id;
    host.data_dir = prefix.string();
    host.status = model::GameStatus::Ready;
    REQUIRE(env.games.Upsert(host));
  }

  const auto import = [&env](const char* launcher) {
    return launchers::Import(env.config, env.games, env.events, *launchers::Find(launcher));
  };
  const auto blizzard = import("battlenet");
  REQUIRE(blizzard);
  CHECK(blizzard->added == 2);
  const auto hearthstone = env.games.Find("battlenet-wtcg");
  REQUIRE(hearthstone);
  CHECK(hearthstone->name == "Hearthstone");
  CHECK(hearthstone->source_ref == "WTCG");
  CHECK(hearthstone->exe_path == "Hearthstone.exe");
  CHECK(env.games.Find("battlenet-fen"));

  REQUIRE(import("ea"));
  const auto game = env.games.Find("ea-titanfall2");
  REQUIRE(game);
  CHECK(game->name == "Titanfall 2");
  CHECK(game->source_ref == "1063734,1065733");

  // Uninstalled through Battle.net itself.
  fs::remove_all(battlenet / "drive_c" / "Program Files" / "Diablo IV");
  REQUIRE(import("battlenet"));
  CHECK(env.games.Find("battlenet-fen")->status == model::GameStatus::Missing);
  CHECK(env.games.Find("battlenet-wtcg")->status == model::GameStatus::Ready);

  // Nothing to import from a launcher that isn't installed.
  CHECK_FALSE(import("ubisoft"));
}

TEST_CASE("launchers: games are matched by their folder as Wine shows it") {
  model::Game game;
  game.data_dir = "/games/prefixes/battle-net";
  game.install_path = "/games/prefixes/battle-net/drive_c/Program Files (x86)/Hearthstone";
  CHECK(launchers::WindowsDir(game) == "c:/program files (x86)/hearthstone");
  game.install_path = "/mnt/Games/Trackmania/";
  CHECK(launchers::WindowsDir(game) == "z:/mnt/games/trackmania");

  // On a drive the prefix maps as D:, by that letter.
  const fs::path prefix = test::TempDir("launcher-drives");
  fs::create_directories(prefix / "dosdevices");
  fs::create_directories(prefix / "disk" / "Games" / "Anno");
  fs::create_directory_symlink(prefix / "disk", prefix / "dosdevices" / "d:");
  game.data_dir = prefix.string();
  game.install_path = (prefix / "disk" / "Games" / "Anno").string();
  CHECK(launchers::WindowsDir(game) == "d:/games/anno");
}

TEST_CASE(
    "launchers: Microsoft 365 and Creative Cloud apps are imported as apps with their own exe") {
  test::TestEnv env("launcher-office");
  const fs::path prefix = env.dir / "prefixes" / "microsoft-365";
  const fs::path office16 =
      prefix / "drive_c" / "Program Files" / "Microsoft Office" / "root" / "Office16";
  test::Touch(office16 / "EXCEL.EXE");
  test::Touch(office16 / "WINWORD.EXE");

  model::Game host;
  host.id = "launcher-office";
  host.source = "launcher";
  host.source_ref = "office";
  host.data_dir = prefix.string();
  host.status = model::GameStatus::Ready;
  REQUIRE(env.games.Upsert(host));

  const auto imported =
      launchers::Import(env.config, env.games, env.events, *launchers::Find("office"));
  REQUIRE(imported);
  CHECK(imported->added == 2);
  const auto excel = env.games.Find("office-excel");
  REQUIRE(excel);
  CHECK(excel->name == "Excel");
  CHECK(excel->exe_path == "EXCEL.EXE");
  CHECK(std::ranges::find(excel->tags, "app") != excel->tags.end());
  CHECK_FALSE(env.games.Find("office-powerpoint"));
  // One app uninstalled from the shared folder goes missing; the other stays.
  fs::remove(office16 / "WINWORD.EXE");
  REQUIRE(launchers::Import(env.config, env.games, env.events, *launchers::Find("office")));
  CHECK(env.games.Find("office-word")->status == model::GameStatus::Missing);
  CHECK(env.games.Find("office-excel")->status == model::GameStatus::Ready);

  // Creative Cloud: the newest year's folder, and Lightroom Classic isn't Lightroom.
  const fs::path adobe =
      env.dir / "prefixes" / "creative-cloud" / "drive_c" / "Program Files" / "Adobe";
  test::Touch(adobe / "Adobe Photoshop 2025" / "Photoshop.exe");
  test::Touch(adobe / "Adobe Photoshop 2026" / "Photoshop.exe");
  test::Touch(adobe / "Adobe Lightroom Classic" / "Lightroom.exe");
  host.id = "launcher-adobe";
  host.source_ref = "adobe";
  host.data_dir = (env.dir / "prefixes" / "creative-cloud").string();
  REQUIRE(env.games.Upsert(host));
  // Added by hand before, with the id the import would give Lightroom: it stays the user's.
  model::Game mine;
  mine.id = "adobe-lightroom-classic";
  mine.name = "My Lightroom";
  mine.source = "manual";
  mine.install_path = (env.dir / "mine").string();
  REQUIRE(env.games.Upsert(mine));
  // Scanned before: the import takes that row over, keeping its name.
  model::Game scanned;
  scanned.id = "adobe-photoshop-2026";
  scanned.name = "My Photoshop";
  scanned.source = "scan";
  scanned.install_path = (adobe / "Adobe Photoshop 2026").string();
  REQUIRE(env.games.Upsert(scanned));
  const auto from_adobe =
      launchers::Import(env.config, env.games, env.events, *launchers::Find("adobe"));
  REQUIRE(from_adobe);
  CHECK(from_adobe->added == 1);  // Lightroom; Photoshop took over its scanned row
  const auto photoshop = env.games.Find("adobe-photoshop");
  REQUIRE(photoshop);
  CHECK(fs::path(photoshop->install_path).filename() == "Adobe Photoshop 2026");
  CHECK(photoshop->name == "My Photoshop");
  CHECK_FALSE(env.games.Find("adobe-photoshop-2026"));
  CHECK(photoshop->exe_path == "Photoshop.exe");
  CHECK(std::ranges::find(photoshop->tags, "app") != photoshop->tags.end());
  CHECK(env.games.Find("adobe-lightroom-classic")->source == "manual");
  const auto lightroom = env.games.Find("adobe-lightroom-classic-2");
  REQUIRE(lightroom);
  CHECK(lightroom->source == "adobe");
  CHECK_FALSE(env.games.Find("adobe-lightroom"));
  // Found again by its own row, not added a third time.
  REQUIRE(launchers::Import(env.config, env.games, env.events, *launchers::Find("adobe")));
  CHECK_FALSE(env.games.Find("adobe-lightroom-classic-3"));
}

TEST_CASE("Windows theme: the desktop's color scheme and a prefix's light/dark setting are read") {
  CHECK(runner::ParseColorScheme("v u 1\n") == std::optional(true));
  CHECK(runner::ParseColorScheme("(<<uint32 2>>,)\n") == std::optional(false));
  CHECK_FALSE(runner::ParseColorScheme("v u 0\n").has_value());

  const std::string reg =
      "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Themes\\\\Personalize] "
      "1791\n#time=1\n"
      "\"AppsUseLightTheme\"=dword:00000000\n\n[Software\\\\Wine] 1\n";
  CHECK(runner::PrefixPrefersDark(reg) == std::optional(true));
  CHECK_FALSE(runner::PrefixPrefersDark("[Software\\\\Wine] 1\n").has_value());

  const std::string light = runner::WithPrefixTheme(reg, false);
  CHECK(runner::PrefixPrefersDark(light) == std::optional(false));
  CHECK(light.contains("\"SystemUsesLightTheme\"=dword:00000001"));
  CHECK(light.ends_with("[Software\\\\Wine] 1\n"));
  CHECK(runner::PrefixPrefersDark(runner::WithPrefixTheme("[Software\\\\Wine] 1\n", true)) ==
        std::optional(true));
  // An empty section right before another keeps the next one's values.
  const std::string next =
      "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Themes\\\\Personalize] 1\n"
      "[Other] 1\n\"AppsUseLightTheme\"=dword:00000001\n";
  CHECK(runner::WithPrefixTheme(next, true)
            .ends_with("[Other] 1\n\"AppsUseLightTheme\"=dword:00000001\n"));
}

TEST_CASE("launchers: Office's install percent comes from Click-to-Run's log, UTF-16 or not") {
  const fs::path prefix = test::TempDir("office-percent");
  const fs::path temp = prefix / "drive_c/users/steamuser/AppData/Local/Temp";
  fs::create_directories(temp);
  const auto line = [](int percent) {
    return "10/06/2026 14:49:46.611\tOFFICECL\tClick-To-Run\taqvqm\tMedium\t"
           "ScenarioController::UpdateScenarioProgress - {4CCD26FB-A773-42FB-8E44-CD53798BC0E7}=" +
           std::to_string(percent) + " \n";
  };
  // Timestamps come from the kernel's coarse clock, which can trail now() by a few milliseconds.
  const auto since = fs::file_time_type::clock::now() - std::chrono::seconds(10);
  CHECK_FALSE(launchers::office::InstallPercent(prefix, since).has_value());

  std::ofstream(temp / "ascii.log") << line(3) << line(11);
  CHECK(launchers::office::InstallPercent(prefix, since) == 11);

  {
    std::ofstream wide(temp / "wide.log", std::ios::binary);
    for (const char c : line(42)) wide.put(c).put('\0');
  }
  CHECK(launchers::office::InstallPercent(prefix, since) == 42);  // the newer log wins

  // A log from before the installer started is an earlier run's.
  CHECK_FALSE(launchers::office::InstallPercent(prefix, since + std::chrono::hours(1)).has_value());
}

TEST_CASE(
    "launchers: Office's configuration installs exactly the apps given, and none removes it") {
  const fs::path state = test::TempDir("office-apps");
  config::Config config(state / "settings.toml");
  config.Load();
  test::Isolate(config);

  const std::vector<std::string> apps = {"excel", "word"};
  const std::string some = launchers::office::Configuration(config, apps);
  CHECK(some.find("<ExcludeApp ID=\"Excel\"/>") == std::string::npos);
  CHECK(some.find("<ExcludeApp ID=\"Word\"/>") == std::string::npos);
  CHECK(some.find("<ExcludeApp ID=\"PowerPoint\"/>") != std::string::npos);
  CHECK(launchers::office::Configuration(config, {}).find("<Remove All=\"TRUE\"/>") !=
        std::string::npos);
}

TEST_CASE(
    "launchers: setup output drops the lines that only look like trouble, and keeps real ones") {
  const std::string noisy =
      "Proton: Error: unable to use parent for game drive, path /home\n"
      "Running office-setup.exe\n"
      "Unhandled Exception:\n"
      "System.IO.FileNotFoundException: Could not load file or assembly 'Windows, "
      "Version=255.255.255.255, Culture=neutral'\n"
      "File name: 'Windows, Version=255.255.255.255, Culture=neutral, PublicKeyToken=null'\n"
      "  at Microsoft.Office.C2R.InspectorOfficeGadget.Main (System.String[] args) [0x00133]\n"
      "[ERROR] FATAL UNHANDLED EXCEPTION: System.IO.FileNotFoundException: 'Windows, "
      "Version=255.255.255.255\n"
      "Unhandled Exception:\n"
      "System.TypeLoadException: Could not load type of field 'xpdAgent.Log:telemetryService' (5) "
      "due to: x\n"
      "Unhandled Exception:\n"
      "System.NullReferenceException: something that is wrong\n"
      "done\n";
  CHECK(launchers::WithoutNoise(noisy) ==
        "Running office-setup.exe\n"
        "Unhandled Exception:\n"
        "System.NullReferenceException: something that is wrong\n"
        "done\n");
  CHECK(launchers::WithoutNoise("") == "");
}

TEST_CASE(
    "launchers: an Autodesk install has failed once its log rolls back, and an earlier install's "
    "lines don't count") {
  const fs::path prefix = test::TempDir("autodesk-failed");
  const fs::path log = prefix / "drive_c/users/steamuser/AppData/Local/Autodesk/ODIS/Install.log";
  fs::create_directories(log.parent_path());
  std::ofstream(log)
      << "T1 Received Request On IPC channel:  {\"command\":\"ROLLBACK_PACKAGES\"}\n";
  launchers::autodesk::FailureWatch watch(prefix);
  CHECK_FALSE(watch.Failed());
  std::ofstream(log, std::ios::app)
      << "T2 [ InstallManager::HandleInstallFailure ]   Failed to install Package (upi2:  {C8} "
         "name: Revit 2027 )  Error Code:  1603\n";
  CHECK_FALSE(watch.Failed());
  std::ofstream(log, std::ios::app)
      << "T3 Received Request On IPC channel:  {\"command\":\"ROLLBACK_PACKAGES\"}\n";
  const auto failed = watch.Failed();
  REQUIRE(failed);
  CHECK(failed->contains("Revit 2027"));
}

TEST_CASE(
    "launchers: a prefix's registered command opens a sign-in link, with the link in place of %1") {
  const std::string reg =
      "[Software\\\\Classes\\\\adskidmgr] 1792004047\n\"URL Protocol\"=\"\"\n\n"
      "[Software\\\\Classes\\\\adskidmgr\\\\shell\\\\open\\\\command] 1792004047\n"
      "@=\"\\\"C:\\\\Program Files\\\\Autodesk\\\\Idm.exe\\\" \\\"%1\\\"\"\n\n"
      "[Software\\\\Classes\\\\other\\\\shell\\\\open\\\\command] 1\n@=\"x.exe\"\n";
  CHECK(launchers::UrlCommand(reg, "adskidmgr", "adskidmgr:/login?code=a&state=b") ==
        std::vector<std::string>{"C:\\Program Files\\Autodesk\\Idm.exe",
                                 "adskidmgr:/login?code=a&state=b"});
  CHECK(launchers::UrlCommand(reg, "other", "other:x") ==
        std::vector<std::string>{"x.exe", "other:x"});
  CHECK(launchers::UrlCommand(reg, "adsk.idmgr", "adsk.idmgr:/login").empty());
}

TEST_CASE("A game's own variables join its launch.env list, keeping what its launcher needs") {
  test::TestEnv env("game-env-move");
  REQUIRE(env.config.Set("launch.env", nlohmann::json::array({"DXVK_ASYNC=1", "FOO=global"})));
  model::Game celeste;
  celeste.id = "celeste";
  celeste.name = "Celeste";
  celeste.env = {{"FOO", "mine"}, {"BAR", "2"}};
  REQUIRE(env.games.Upsert(celeste));
  model::Game hearthstone;
  hearthstone.id = "battlenet-hearthstone";
  hearthstone.name = "Hearthstone";
  hearthstone.source = "battlenet";
  hearthstone.env = launchers::Find("battlenet")->env;
  REQUIRE(env.games.Upsert(hearthstone));

  migrate::MoveGameEnv(env.config, env.games);
  migrate::MoveGameEnv(env.config, env.games);  // once moved, nothing changes

  const model::Game moved = *env.games.Find("celeste");
  CHECK(moved.env.empty());
  CHECK(moved.overrides["launch.env"] ==
        nlohmann::json::array({"DXVK_ASYNC=1", "BAR=2", "FOO=mine"}));
  const model::Game kept = *env.games.Find("battlenet-hearthstone");
  CHECK(kept.env == launchers::Find("battlenet")->env);
  CHECK_FALSE(kept.overrides.contains("launch.env"));
}
