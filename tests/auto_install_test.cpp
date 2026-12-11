#include <doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>

#include "core/Paths.h"
#include "core/Strings.h"
#include "library/AutoInstall.h"
#include "library/InstallSize.h"
#include "library/PeVersion.h"
#include "proc/Session.h"
#include "runner/IRunner.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

namespace {

fs::path TempFile(const char* name) {
  const fs::path dir = test::TestsRoot() / "auto-install";
  fs::create_directories(dir);
  const fs::path file = dir / name;
  fs::remove(file);
  return file;
}

void Write(const fs::path& path, std::string_view head, std::string_view tail, size_t padding) {
  std::ofstream out(path, std::ios::binary);
  out << head;
  out << std::string(padding, '\0');
  out << tail;
}

// A VS_VERSIONINFO String: lengths and type, the UTF-16 key, padding to 4, the UTF-16 value.
std::string Entry(const std::string& key, const std::string& value) {
  const auto wide = [](const std::string& text) {
    std::string out;
    for (char c : text) out += {c, '\0'};
    return out + std::string(2, '\0');
  };
  std::string out(6, '\0');
  out += wide(key);
  while (out.size() % 4 != 0) out += '\0';
  out += wide(value);
  while (out.size() % 4 != 0) out += '\0';
  return out;
}

}  // namespace

TEST_CASE("A game installed elsewhere takes the installed folder's name unless it was renamed") {
  model::Game game;
  game.install_path = "/games/setup_clustertruck";
  game.name = strings::CleanGameName("setup_clustertruck");
  library::AdoptInstallFolder(game, "/prefixes/ct/drive_c/GOG Games/ClusterTruck");
  CHECK(game.name == strings::CleanGameName("ClusterTruck"));
  CHECK(game.install_path == "/prefixes/ct/drive_c/GOG Games/ClusterTruck");
  CHECK(game.installer_dir == "/games/setup_clustertruck");

  model::Game renamed;
  renamed.install_path = "/games/setup_clustertruck";
  renamed.name = "My Trucks";
  library::AdoptInstallFolder(renamed, "/prefixes/ct/drive_c/GOG Games/ClusterTruck");
  CHECK(renamed.name == "My Trucks");

  // Named before CleanGameName dropped "setup" and capitalised.
  model::Game older;
  older.install_path = "/games/setup_crate_escape_(64bit)";
  older.name = "setup crate escape (64bit)";
  library::AdoptInstallFolder(older, "/prefixes/ce/drive_c/GOG Games/Crate Escape");
  CHECK(older.name == "Crate Escape");

  // Loose in Downloads: named after its file, not the folder.
  model::Game loose;
  loose.install_path = "/home/me/Downloads";
  loose.exe_path = "Hitman.Absolution.Setup.exe";
  loose.name = strings::CleanGameName("Hitman.Absolution.Setup");
  library::AdoptInstallFolder(loose, "/prefixes/ha/drive_c/Games/Hitman Absolution HD");
  CHECK(loose.name == "Hitman Absolution HD");
}

TEST_CASE("Installers are recognised by their markers, MSI by extension, and run accordingly") {
  const fs::path inno = TempFile("inno-head.exe");
  Write(inno, "junk...Inno Setup junk", "", 0);
  CHECK(library::DetectInstallerFormat(inno) == library::InstallerFormat::kInnoSetup);

  // Bigger than the 2MB sniff window on each end, marker only in the tail.
  const fs::path nsis = TempFile("nsis-tail.exe");
  Write(nsis, std::string(64, 'a'), "...Nullsoft...", 3 * 1024 * 1024);
  CHECK(library::DetectInstallerFormat(nsis) == library::InstallerFormat::kNsis);

  const fs::path plain = TempFile("plain.exe");
  Write(plain, "just a normal game binary, nothing special here", "", 0);
  CHECK(library::DetectInstallerFormat(plain) == library::InstallerFormat::kUnknown);

  const fs::path msi = TempFile("setup.msi");
  Write(msi, "Inno Setup", "", 0);
  CHECK(library::DetectInstallerFormat(msi) == library::InstallerFormat::kMsi);

  const fs::path text = TempFile("readme.txt");
  Write(text, "Inno Setup", "", 0);
  CHECK(library::DetectInstallerFormat(text) == library::InstallerFormat::kUnknown);

  CHECK(runner::WindowsProgram("/g/setup.msi").front() == "msiexec");
  CHECK(runner::WindowsProgram("/g/setup.msi").back() == "/g/setup.msi");
  CHECK(runner::WindowsProgram("/g/start.BAT").front() == "cmd");
  CHECK(runner::WindowsProgram("/g/game.exe") == std::vector<std::string>{"/g/game.exe"});
}

namespace {

// A game waiting on `installer`, a shell script standing in for the .exe. Tests run
// Windows games natively, so it runs as itself with the arguments Wine would get.
model::Game AddWaitingGame(test::LiveServer& server, const std::string& id, const fs::path& folder,
                           const std::string& script) {
  test::Touch(folder / "setup_celeste.exe", "#!/bin/sh\n" + script, /*executable=*/true);
  model::Game game;
  game.id = id;
  game.name = strings::CleanGameName(folder.filename().string());
  game.platform = model::Platform::Windows;
  game.status = model::GameStatus::NotSetUp;
  game.setup = model::SetupStep::Install;
  game.install_path = folder.string();
  game.exe_path = "setup_celeste.exe";
  game.data_dir = (folder.parent_path() / "prefix").string();
  fs::create_directories(fs::path(game.data_dir) / "drive_c");
  REQUIRE(server.games().Upsert(game));
  return game;
}

// The first `type` event about game `id`, as WaitForEvent finds the first of any game's.
std::optional<model::Event> WaitForEvent(test::LiveServer& server, std::string_view type,
                                         const std::string& id) {
  std::optional<model::Event> found;
  test::WaitUntil([&] {
    for (const model::Event& event : server.events().Since(0)) {
      if (event.type == type && event.payload.value("id", "") == id) found = event;
    }
    return found.has_value();
  });
  return found;
}

}  // namespace

TEST_CASE(
    "Installers run in their prefix, report what they installed, and say how to go on when they "
    "installed nothing") {
  test::LiveServer server(test::TempDir("auto-install"));
  {  // An installer that uses a publisher's folder moves the game to the game's own folder
    const fs::path state = test::TempDir("auto-install-publisher");
    const fs::path ubisoft = state / "prefix" / "drive_c" / "Program Files" / "Ubisoft";
    const fs::path game_dir = ubisoft / "Crate Escape";
    // The publisher's launcher, also new in the prefix, isn't the game.
    const fs::path launcher_data = ubisoft / "Ubisoft Game Launcher" / "data";
    AddWaitingGame(server, "publisher", state / "setup_crate_escape",
                   "mkdir -p '" + game_dir.string() + "/bin' '" + launcher_data.string() +
                       "'\nprintf cache > '" + launcher_data.string() +
                       "/cache.bin'\nprintf game > '" + game_dir.string() +
                       "/bin/CrateEscape.exe'\nprintf x > '" + game_dir.string() +
                       "/unins000.dat'\n");
    httplib::Client client = server.Client();

    auto started = client.Post("/v1/games/publisher/install");
    REQUIRE(started != nullptr);
    REQUIRE(WaitForEvent(server, "game.install.finished", "publisher"));

    const auto game = server.games().Find("publisher");
    REQUIRE(game);
    CHECK(game->install_path == game_dir.string());
    CHECK(game->exe_path == "bin/CrateEscape.exe");
    CHECK(game->name == "Crate Escape");
  }
  {  // An installer that installs nothing leaves the game waiting, with a way forward
    const fs::path state = test::TempDir("auto-install-nothing");
    AddWaitingGame(server, "nothing", state / "setup_celeste", "echo installer ran\nexit 0\n");
    const fs::path log_file = proc::GameLogPath(server.games().Dir(), "nothing");
    test::Touch(log_file, "[mira-run] session start, game_id=nothing\nlast launch\n");
    httplib::Client client = server.Client();

    REQUIRE(client.Post("/v1/games/nothing/install"));
    const auto failed = WaitForEvent(server, "game.install.failed", "nothing");
    REQUIRE(failed);
    CHECK(failed->payload["code"] == "no_executable");
    CHECK(failed->payload["fix"]["step"] == "exe");
    const auto game = server.games().Find("nothing");
    CHECK(model::WaitsFor(*game, model::SetupStep::Install));
    CHECK_FALSE(game->last_error.empty());

    // Trying again adds to the install's log, so the first run's output is still there to read; the
    // last launch's log is kept beside it.
    const auto read = [](const fs::path& path) {
      std::ifstream in(path);
      return std::string(std::istreambuf_iterator<char>(in), {});
    };
    REQUIRE(client.Post("/v1/games/nothing/install"));
    const auto failures = [&] {
      return std::ranges::count(server.events().Since(0), std::string("game.install.failed"),
                                &model::Event::type);
    };
    REQUIRE(test::WaitUntil([&] { return failures() == 2; }));
    const std::string log = read(log_file);
    size_t runs = 0;
    for (size_t at = log.find("installer ran"); at != std::string::npos;
         at = log.find("installer ran", at + 1)) {
      ++runs;
    }
    CHECK(runs == 2);
    CHECK(read(log_file.string() + ".1").contains("last launch"));
    CHECK_FALSE(log.contains("last launch"));
  }
  {  // An installer that puts the game in its prefix moves the game there, renamed to match
    const fs::path state = test::TempDir("auto-install-into-prefix");
    // Offered for deleting only in a library root.
    const fs::path root = state / "Games";
    fs::create_directories(root);
    REQUIRE(server.MutableConfig().Set("other_folders", nlohmann::json::array({root.string()})));
    const fs::path installed = root / "prefix" / "drive_c" / "Program Files" / "Celeste Classic";
    AddWaitingGame(server, "prefix", root / "setup_celeste_1.4",
                   "mkdir -p '" + installed.string() + "'\nprintf game > '" + installed.string() +
                       "/Celeste.exe'\n");
    // Packed beside the installer, as a repack's checksum tool is: not what it installed.
    test::Touch(state / "setup_celeste_1.4" / "MD5" / "QuickSFV.exe", "tool");
    httplib::Client client = server.Client();

    auto started = client.Post("/v1/games/prefix/install");
    REQUIRE(started != nullptr);
    REQUIRE(WaitForEvent(server, "game.install.finished", "prefix"));

    const auto game = server.games().Find("prefix");
    REQUIRE(game);
    CHECK(model::WaitsFor(*game, model::SetupStep::Confirm));
    // Moved out of the prefix into the library, a link left where the installer put it.
    CHECK(game->install_path == (root / "Celeste Classic").string());
    CHECK(fs::is_symlink(installed));
    CHECK(fs::equivalent(installed / "Celeste.exe", root / "Celeste Classic" / "Celeste.exe"));
    CHECK(game->exe_path == "Celeste.exe");
    CHECK(game->name == "Celeste Classic");
    CHECK(game->installer_dir == (root / "setup_celeste_1.4").string());
    const auto leftover = WaitForEvent(server, "game.installer_leftover", "prefix");
    REQUIRE(leftover);
    CHECK(leftover->payload["installer_dir"] == (root / "setup_celeste_1.4").string());
    REQUIRE(server.MutableConfig().Set("other_folders", nlohmann::json::array()));
  }
  {  // An installer in a folder named like its game steps aside, so the game takes the name
    const fs::path root = test::TempDir("auto-install-setup-aside") / "Games";
    fs::create_directories(root);
    REQUIRE(server.MutableConfig().Set("other_folders", nlohmann::json::array({root.string()})));
    const fs::path installed = root / "prefix" / "drive_c" / "Program Files" / "Celeste Classic";
    AddWaitingGame(server, "aside", root / "Celeste Classic",
                   "mkdir -p '" + installed.string() + "'\nprintf game > '" + installed.string() +
                       "/Celeste.exe'\n");
    REQUIRE(server.Client().Post("/v1/games/aside/install"));
    REQUIRE(WaitForEvent(server, "game.install.finished", "aside"));

    const auto game = server.games().Find("aside");
    REQUIRE(game);
    CHECK(game->install_path == (root / "Celeste Classic").string());
    CHECK(game->installer_dir == (root / "Celeste Classic (setup)").string());
    CHECK(fs::exists(root / "Celeste Classic (setup)" / "setup_celeste.exe"));
    REQUIRE(server.MutableConfig().Set("other_folders", nlohmann::json::array()));
  }
  {  // A recognised installer runs quietly into its prefix, logging as it goes
    const fs::path state = test::TempDir("auto-install-quiet");
    const fs::path release = state / "release";
    const fs::path library = state / "Games";
    fs::create_directories(library);
    REQUIRE(server.MutableConfig().Set("other_folders", nlohmann::json::array({library.string()})));
    // Already in the prefix folder, so it's kept for an installer outside the library.
    const fs::path prefix = server.config().GetPath("prefix_root") / "quiet";
    // "Inno Setup" in the file is what marks it as one; it installs where /DIR= says, Z: being /,
    // and waits for `release` so the test can read the log meanwhile.
    const model::Game waiting =
        AddWaitingGame(server, "quiet", state / "setup_celeste",
                       "# Inno Setup\nprintf '%s\\n' \"$*\" > \"$0.args\"\n"
                       "cat /proc/self/cgroup > \"$0.cgroup\"\n"
                       "for arg; do case \"$arg\" in\n"
                       "  /DIR=Z:*) dir=$(printf '%s' \"${arg#/DIR=Z:}\" | tr '\\\\' /) ;;\n"
                       "  /LOG=C:*) echo 'Inno: extracting' > " +
                           (prefix / "drive_c").string() +
                           "/\"$(printf '%s' \"${arg#/LOG=C:}\" | tr '\\\\' /)\" ;;\n"
                           "esac; done\n"
                           "echo unpacking fg-01.bin\n"
                           "while [ ! -e '" +
                           release.string() +
                           "' ]; do sleep 0.05; done\n"
                           "mkdir -p \"$dir\"\nprintf game > \"$dir/Celeste.exe\"\n");
    fs::create_directories(prefix / "drive_c");
    REQUIRE(server.games().Update("quiet", [&](model::Game& g) { g.data_dir = prefix.string(); }));
    REQUIRE(server.MutableConfig().Set("install.inno_args", "/QUIET /SP-"));
    REQUIRE(server.MutableConfig().Set("install.show_progress", false));
    httplib::Client client = server.Client();

    auto started = client.Post("/v1/games/quiet/install");
    REQUIRE(started != nullptr);
    CHECK(started->status == 202);

    // The game's log window shows the installer's output, live, while it runs.
    nlohmann::json shown_log;
    CHECK(test::WaitUntil([&] {
      auto log = client.Get("/v1/logs/game:quiet");
      if (log == nullptr) return false;
      shown_log = nlohmann::json::parse(log->body);
      return shown_log["lines"].dump().contains("unpacking fg-01.bin");
    }));
    CHECK(shown_log["active"] == true);
    test::Touch(release);
    REQUIRE(WaitForEvent(server, "game.install.finished", "quiet"));

    const fs::path target = library / waiting.name;
    const auto game = server.games().Find("quiet");
    REQUIRE(game);
    CHECK(model::WaitsFor(*game, model::SetupStep::Confirm));
    CHECK(game->install_path == target.string());
    CHECK(game->exe_path == "Celeste.exe");
    CHECK(game->installer_dir == (state / "setup_celeste").string());
    std::ifstream args(state / "setup_celeste" / "setup_celeste.exe.args");
    std::string passed;
    std::getline(args, passed);
    // Into the library folder Mira picked, as a Z: path.
    CHECK(passed.contains("/DIR=" + paths::ZDrivePath(target)));
    // Its own scope, so running out of memory takes the installer, not mirad.
    const auto cgroup_of = [](const fs::path& file) {
      std::ifstream in(file);
      std::string line;
      std::getline(in, line);
      return line;
    };
    const std::string installer_cgroup =
        cgroup_of(state / "setup_celeste" / "setup_celeste.exe.cgroup");
    CHECK(installer_cgroup.ends_with(".scope"));
    CHECK(installer_cgroup != cgroup_of("/proc/self/cgroup"));
    auto ended = client.Get("/v1/logs/game:quiet");
    REQUIRE(ended != nullptr);
    const auto ended_log = nlohmann::json::parse(ended->body);
    CHECK(ended_log["lines"].dump().contains("exited with code 0"));
    CHECK_MESSAGE(ended_log["lines"].dump().contains("Inno: extracting"),
                  ended_log["lines"].dump());
    CHECK(ended_log["active"] == false);

    auto progress = client.Get("/v1/games/quiet/install/progress");
    REQUIRE(progress != nullptr);
    const auto shown = nlohmann::json::parse(progress->body);
    CHECK(shown["state"] == "finished");
    CHECK(shown["kind"] == "install");
    CHECK(shown["unit"] == "bytes");

    auto again = client.Post("/v1/games/quiet/install");
    REQUIRE(again != nullptr);
    CHECK(again->status == 409);
    REQUIRE(server.MutableConfig().Set("other_folders", nlohmann::json::array()));
  }
  {  // An installer's progress is guessed from the storage Steam's requirements ask for
    const fs::path state = test::TempDir("auto-install-estimate");
    const fs::path release = state / "release";
    const fs::path dir = state / "prefix" / "drive_c" / "Games" / "Celeste";
    // Writes 1 MiB of a game Steam says needs 2 MB, then waits.
    AddWaitingGame(server, "estimate", state / "setup_celeste",
                   "# Inno Setup\nmkdir -p '" + dir.string() + "'\nhead -c 1048576 /dev/zero > '" +
                       dir.string() + "/data.bin'\nwhile [ ! -e '" + release.string() +
                       "' ]; do sleep 0.05; done\nprintf game > '" + dir.string() +
                       "/Celeste.exe'\n");
    REQUIRE(server.MutableConfig().Set("install.show_progress", false));
    REQUIRE(
        server.games()
            .Metadata()
            .Write("estimate",
                   {{"steam",
                     {{"pc_requirements",
                       {{"minimum", "<ul><li><strong>Storage:</strong> 2 MB available space</li>"},
                        {"recommended", "<strong>Hard Disk Space: 1MB </strong>"}}}}}})
            .has_value());
    httplib::Client client = server.Client();
    const auto installer = nlohmann::json::parse(client.Get("/v1/games/estimate/installer")->body);
    CHECK(installer["estimated_install_bytes"] == 2 * 1024 * 1024);

    REQUIRE(client.Post("/v1/games/estimate/install")->status == 202);
    // The installer writes 1 MB and waits; read before it's done writing, progress is still
    // climbing.
    nlohmann::json progress;
    CHECK(test::WaitUntil([&] {
      progress = nlohmann::json::parse(client.Get("/v1/games/estimate/install/progress")->body);
      return progress["done"].get<double>() >= 0.475 * 2 * 1024 * 1024;
    }));
    CHECK(progress["total"] == 2 * 1024 * 1024);
    CHECK(progress["done"].get<double>() == doctest::Approx(1024 * 1024).epsilon(0.05));
    test::Touch(release);
    REQUIRE(WaitForEvent(server, "game.install.finished", "estimate"));

    // Without a storage line there's no guess.
    CHECK(library::EstimatedInstallBytes(nlohmann::json::object()) == -1);
    CHECK(library::EstimatedInstallBytes(
              {{"steam",
                {{"pc_requirements", {{"minimum", "<strong>OS:</strong> Windows 10"}}}}}}) == -1);
  }
}

TEST_CASE(
    "A downloaded installer's game keeps its links through installs, and comes back as itself") {
  test::LiveServer server(test::TempDir("auto-install-download"));
  const fs::path state = test::TempDir("auto-install-download-state");
  const fs::path root = state / "Games";
  fs::create_directories(root);
  REQUIRE(server.MutableConfig().Set("other_folders", nlohmann::json::array({root.string()})));
  const fs::path installed = root / "prefix" / "drive_c" / "Program Files" / "Hades";
  const std::string script = "mkdir -p '" + installed.string() + "'\nprintf game > '" +
                             installed.string() + "/Hades.exe'\n";
  const std::vector<std::string> links = {"https://example.com/setup_hades.zip"};
  const fs::path placed = root / "setup_hades";
  httplib::Client client = server.Client();
  const auto install = [&](int nth) {
    REQUIRE(client.Post("/v1/games/hades/install"));
    REQUIRE(test::WaitUntil([&] {
      return std::ranges::count_if(server.events().Since(0), [](const model::Event& event) {
               return event.type == "game.install.finished" &&
                      event.payload.value("id", "") == "hades";
             }) == nth;
    }));
    const auto game = server.games().Find("hades");
    REQUIRE(game);
    CHECK(game->install_path == (root / "Hades").string());
    CHECK(game->download_links == links);
  };

  // As the download queue leaves it: noted, then found by a scan.
  REQUIRE(server.games().NoteDownload(placed.string(), links, ""));
  AddWaitingGame(server, "hades", placed, script);
  install(1);
  REQUIRE(test::AwaitJob(client, client.Post("/v1/library/scan"))["state"] == "finished");
  CHECK(server.games().Find("hades")->download_links == links);

  REQUIRE(client.Patch("/v1/games/hades", R"({"tags": ["favorite"]})", "application/json"));
  REQUIRE(test::AwaitJob(client, client.Delete("/v1/games/hades?delete_files=true"))["state"] ==
          "finished");
  REQUIRE_FALSE(server.games().Contains("hades"));
  CHECK_FALSE(fs::exists(root / "Hades"));

  // Downloaded again: the installer's folder is found by a scan as the removed game, waiting to
  // install, with what it kept.
  test::Touch(placed / "setup_celeste.exe", "#!/bin/sh\n" + script, /*executable=*/true);
  REQUIRE(server.games().NoteDownload(placed.string(), links, "hades"));
  REQUIRE(test::AwaitJob(client, client.Post("/v1/library/scan"))["state"] == "finished");
  const auto back = server.games().Find("hades");
  REQUIRE(back);
  CHECK(model::WaitsFor(*back, model::SetupStep::Install));
  CHECK(back->tags == std::vector<std::string>{"favorite"});
  CHECK(back->download_links == links);
  install(2);
}

TEST_CASE("A game installed right in C: is found and named by its installer, GOG or its exe") {
  const std::string block = Entry("CompanyName", "GOG.com") + Entry("ProductName", "Hollow Knight");
  CHECK(library::VersionString(block, "ProductName") == "Hollow Knight");
  CHECK(library::VersionString(block, "FileDescription").empty());

  test::TestEnv env("installed-name");
  const fs::path prefix = env.dir / "prefix";
  test::Touch(prefix / "drive_c" / "windows" / "system32" / "kernel32.dll");
  const std::set<fs::path> before = library::ProgramFolders(env.config, prefix);
  const fs::path game = prefix / "drive_c" / "HollowKnight";
  test::Touch(game / "hollow_knight.exe", "game");
  test::Touch(game / "unins000.exe", "uninstaller");
  test::Touch(prefix / "drive_c" / "Tiny" / "tiny.exe", "x");  // smaller: not the game
  // Bigger, but a runtime the game set up, kept by Windows Installer.
  test::Touch(
      prefix / "drive_c" / "ProgramData" / "Package Cache" / "{F4499EE3}" / "vc_runtime.exe",
      std::string(100000, 'x'));
  const auto found = library::NewInstall(env.config, prefix, before);
  REQUIRE(found);
  CHECK(found->dir.filename() == "HollowKnight");
  CHECK(found->exe_path == "hollow_knight.exe");

  // The folder's own name is all there is, until the installer's registry entry says better.
  CHECK(library::InstalledName(prefix, *found) == "HollowKnight");
  test::Touch(prefix / "system.reg",
              "WINE REGISTRY Version 2\n\n"
              "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Uninstall\\\\Other_is1] 1\n"
              "\"DisplayName\"=\"Something Else\"\n"
              "\"InstallLocation\"=\"C:\\\\Other\\\\\"\n\n"
              "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Uninstall\\\\HK_is1] 1\n"
              "\"DisplayName\"=\"Hollow Knight version 1.5.78\"\n"
              "\"UninstallString\"=\"\\\"C:\\\\hollowknight\\\\unins000.exe\\\"\"\n");
  CHECK(library::InstalledName(prefix, *found) == "Hollow Knight");
  test::Touch(game / "goggame-1308320804.info", R"({"name": "Hollow Knight: Voidheart"})");
  CHECK(library::InstalledName(prefix, *found) == "Hollow Knight: Voidheart");

  // Installed outside drive C, to a folder picked in the installer (Z: is /): found by the
  // uninstall entry it registered.
  fs::create_directories(prefix / "dosdevices");
  fs::create_symlink("/", prefix / "dosdevices" / "z:");
  const std::set<fs::path> later = library::ProgramFolders(env.config, prefix);
  const fs::path outside = env.dir / "My Games" / "Celeste";
  test::Touch(outside / "Celeste.exe", std::string(4096, 'x'));
  std::string windows = "Z:" + outside.string();
  std::ranges::replace(windows, '/', '\\');
  std::string escaped;
  for (char c : windows) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
  test::Touch(prefix / "user.reg",
              "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Uninstall\\\\Celeste] 1\n"
              "\"DisplayName\"=\"Celeste\"\n\"InstallLocation\"=\"" +
                  escaped + "\"\n");
  const auto moved = library::NewInstall(env.config, prefix, later);
  REQUIRE(moved);
  CHECK(moved->dir == fs::weakly_canonical(outside));
  CHECK(library::InstalledName(prefix, *moved) == "Celeste");
}

TEST_CASE("An installer folder is deleted only when it holds nothing but installer files") {
  test::TestEnv env("installer-folder-state");
  const fs::path lib = env.dir / "lib";
  REQUIRE(env.config.Set("other_folders", nlohmann::json::array({lib.string()})).has_value());
  test::Touch(lib / "Setup Game" / "setup.exe");
  test::Touch(lib / "Setup Game" / "setup-1.bin");
  test::Touch(lib / "Shared" / "setup.exe");
  test::Touch(lib / "Shared" / "my-notes.docx");
  model::Game game;
  game.id = "game";
  game.install_path = (env.dir / "prefix" / "drive_c" / "Game").string();
  game.installer_dir = (lib / "Shared").string();
  const auto shared = library::DeleteInstallerFolder(env.config, game, {game});
  REQUIRE_FALSE(shared.has_value());
  CHECK(shared.error().code == "installer_dir_in_use");
  CHECK(fs::exists(lib / "Shared" / "my-notes.docx"));
  game.installer_dir = (lib / "Setup Game").string();
  CHECK(library::DeleteInstallerFolder(env.config, game, {game}).has_value());
  CHECK_FALSE(fs::exists(lib / "Setup Game"));
}

TEST_CASE("An installer that ran but left no program to find isn't run again by the next scan") {
  test::TestEnv env("auto-install-again");
  REQUIRE(env.config.Set("auto_setup", true));
  const fs::path folder = env.dir / "Downloads" / "Game";
  test::Touch(folder / "setup.msi");
  library::RequestAutoInstall(folder);
  model::Game game;
  game.install_path = folder.string();
  game.exe_path = "setup.msi";
  game.status = model::GameStatus::NotSetUp;
  game.setup = model::SetupStep::Install;
  CHECK(library::AutoInstalls(env.config, game));
  game.last_error =
      "The installer finished, but Mira couldn't find the game. Choose its program (it's in drive "
      "C of its prefix).";
  CHECK_FALSE(library::AutoInstalls(env.config, game));
}
