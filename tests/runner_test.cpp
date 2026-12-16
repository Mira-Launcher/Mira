#include <doctest.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <system_error>
#include <utility>
#include <vector>

#include "config/Config.h"
#include "config/Schema.h"
#include "library/GameIdentity.h"
#include "library/GamePatch.h"
#include "runner/AntiCheat.h"
#include "runner/AntiCheatRuntime.h"
#include "runner/Curl.h"
#include "runner/Downloader.h"
#include "runner/Exec.h"
#include "runner/Gpu.h"
#include "runner/NativeRunner.h"
#include "runner/ProtonRunner.h"
#include "runner/RefMigration.h"
#include "runner/RunnerRegistry.h"
#include "runner/RunnerUpdates.h"
#include "runner/UmuDatabase.h"
#include "runner/WineRunner.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

TEST_CASE(
    "NativeRunner builds the command from install_path and exe_path, and runs scripts and "
    "AppImages") {
  runner::NativeRunner native;
  model::Game game;
  game.install_path = "/games/Celeste";
  game.exe_path = "Celeste";
  game.args = "-fullscreen -novideo";
  game.env["FOO"] = "bar";
  auto command = native.BuildCommand(game, std::nullopt);
  REQUIRE(command.has_value());
  CHECK(command->argv ==
        std::vector<std::string>{"/games/Celeste/Celeste", "-fullscreen", "-novideo"});
  CHECK(command->cwd == "/games/Celeste");
  CHECK(command->env.at("FOO") == "bar");

  // An absolute exe_path runs as-is, in its own folder, whatever install_path is.
  game = {};
  game.install_path = "/nonexistent/.var/app/com.example.App";
  game.exe_path = "/usr/bin/flatpak";
  game.args = "run com.example.App";
  command = native.BuildCommand(game, std::nullopt);
  REQUIRE(command.has_value());
  CHECK(command->argv == std::vector<std::string>{"/usr/bin/flatpak", "run", "com.example.App"});
  CHECK(command->cwd == "/usr/bin");

  const fs::path dir = test::TempDir("native-exe");
  const fs::perms plain = fs::perms::owner_read | fs::perms::owner_write;
  game = {};
  game.install_path = dir.string();

  // A .sh runs through its #! line's interpreter, with or without its execute bit; sh without one.
  const fs::path script = dir / "start.sh";
  std::ofstream(script) << "#!/usr/bin/env bash\necho hi\n";
  game.exe_path = "start.sh";
  for (const fs::perms perms : {plain, fs::perms::owner_all}) {
    fs::permissions(script, perms);
    command = native.BuildCommand(game, std::nullopt);
    REQUIRE(command.has_value());
    CHECK(command->argv == std::vector<std::string>{"/usr/bin/env", "bash", script.string()});
  }
  std::ofstream(script) << "echo hi\n";
  command = native.BuildCommand(game, std::nullopt);
  REQUIRE(command.has_value());
  CHECK(command->argv == std::vector<std::string>{"sh", script.string()});

  // Any other exe with no execute bit is rejected.
  const fs::path exe = dir / "game";
  std::ofstream(exe) << "not actually elf, doesn't matter here";
  fs::permissions(exe, plain);
  game.exe_path = "game";
  command = native.BuildCommand(game, std::nullopt);
  REQUIRE_FALSE(command.has_value());
  CHECK(command.error().code == "not_executable");

  // An AppImage missing its execute bit (as a browser download leaves it) is chmodded instead.
  const fs::path appimage = dir / "Game.AppImage";
  std::ofstream(appimage) << "not a real appimage, doesn't matter here";
  fs::permissions(appimage, plain);
  game.exe_path = "Game.AppImage";
  command = native.BuildCommand(game, std::nullopt);
  REQUIRE(command.has_value());
  CHECK(command->argv[0] == appimage.string());
  std::error_code ec;
  CHECK((fs::status(appimage, ec).permissions() & fs::perms::owner_exec) != fs::perms::none);
  fs::remove_all(dir);

  // A Windows drive path runs as written, not under install_path.
  const runner::WineRunner wine;
  game = {};
  game.install_path = "/games/Foo";
  game.data_dir = "/prefixes/foo";
  game.exe_path = "C:\\Tools\\setup.exe";
  command = wine.BuildCommand(game, model::RunnerBuild{"wine", "system", "/usr/bin/wine", "", ""});
  REQUIRE(command.has_value());
  CHECK(command->argv == std::vector<std::string>{"/usr/bin/wine", "C:\\Tools\\setup.exe"});
}

TEST_CASE(
    "DeduplicateBuilds keeps the first of one build found twice, and different builds in order") {
  // On a normal Steam setup ~/.steam/steam is a symlink to
  // ~/.local/share/Steam and both get searched, so every Proton build there
  // shows up once per path.
  const fs::path root = test::TempDir("runner-dedupe");
  const fs::path real = root / "real" / "GE-Proton11-7";
  fs::create_directories(real);
  const fs::path link = root / "link";
  std::error_code ec;
  fs::create_directory_symlink(root / "real", link, ec);
  REQUIRE_FALSE(ec);

  const std::vector<model::RunnerBuild> unique = runner::DeduplicateBuilds({
      {"proton", "GE-Proton11-7", real.string(), "2", "GE-Proton11-7"},
      {"proton", "GE-Proton11-7", (link / "GE-Proton11-7").string(), "2", "GE-Proton11-7"},
  });
  REQUIRE(unique.size() == 1);
  CHECK(unique[0].path == real.string());
  fs::remove_all(root);

  // Different directories with the same "kind:name": that is all a game
  // stores, so no client could pick between them.
  CHECK(runner::DeduplicateBuilds(
            {
                {"proton", "GE-Proton11-7", "/a/GE-Proton11-7", "2", "GE-Proton11-7"},
                {"proton", "GE-Proton11-7", "/b/GE-Proton11-7", "2", "GE-Proton11-7"},
            })
            .size() == 1);

  // Genuinely different builds stay, in order.
  const std::vector<model::RunnerBuild> different = runner::DeduplicateBuilds({
      {"proton", "GE-Proton11-7", "/a/GE-Proton11-7", "2", "GE-Proton11-7"},
      {"proton", "GE-Proton11-6", "/a/GE-Proton11-6", "1", "GE-Proton11-6"},
      {"wine", "system", "/usr/bin/wine", "wine-11.17", "system"},
  });
  REQUIRE(different.size() == 3);
  CHECK(different[0].name == "GE-Proton11-7");  // newest-first order preserved
  CHECK(different[2].kind == "wine");
}

TEST_CASE(
    "RunnerRegistry rejects bad references, provisions native games and keeps a game's own ref") {
  // Isolated, discovery finds no wine or proton builds at all.
  test::TestEnv env("runner-registry");
  runner::RunnerRegistry registry(env.config);

  CHECK_FALSE(registry.Resolve("no-colon-here").has_value());
  CHECK_FALSE(registry.Resolve("not_a_real_kind:whatever").has_value());
  CHECK_FALSE(registry.Resolve("proton:GE-Proton-Nonexistent").has_value());

  // native has no build concept at all, so it still resolves.
  auto resolved = registry.Resolve("native:native");
  REQUIRE(resolved.has_value());
  CHECK_FALSE(resolved->build.has_value());

  model::Game game;
  game.id = "celeste";
  game.platform = model::Platform::Native;
  game.install_path = "/games/Celeste";
  game.exe_path = "Celeste";
  model::Game provisioned = registry.ProvisionGame(game);
  CHECK(provisioned.status == model::GameStatus::Ready);
  CHECK(provisioned.runner_ref.empty());  // the default isn't pinned

  // An empty ref on a native game is the default; a game's own ref is kept.
  CHECK(registry.ResolveRef(game).starts_with("native:"));
  model::Game windows;
  windows.platform = model::Platform::Windows;
  windows.runner_ref = "wine:system";
  CHECK(registry.ResolveRef(windows) == "wine:system");
}

TEST_CASE("ResolveRef expands \"auto\" to a real installed windows runner, not native") {
  // Regression: /launch and /run used to hardcode native:native for any
  // empty runner_ref, silently ignoring default_runner.windows entirely
  // (including its "auto" case) for every Windows game with no runner_ref
  // set yet -- e.g. a fresh Lutris import.
  test::TestEnv env("resolveref-windows-auto");
  config::Config& config = env.config;
  // Isolation runs Windows games natively; this is about the shipped default.
  REQUIRE(config.Set("default_runner.windows",
                     config::Schema::Instance().Find("default_runner.windows")->default_value));
  runner::RunnerRegistry registry(config);

  model::Game game;
  game.platform = model::Platform::Windows;
  const std::string ref = registry.ResolveRef(game);
  CHECK(ref != "native:native");

  CHECK((ref == "proton:auto" || ref == "wine:auto"));

  // auto prefers a distro package, then the preferred source, then the newest.
  const model::RunnerBuild packaged{.kind = "wine",
                                    .name = "system",
                                    .path = "/usr/bin/wine",
                                    .version = "wine-9.0",
                                    .release = "system"};
  const model::RunnerBuild tkg{.kind = "wine",
                               .name = "wine-11.17-staging-tkg-amd64",
                               .path = "/home/u/w/wine-11.17-staging-tkg-amd64/bin/wine",
                               .version = "wine-11.17",
                               .release = "wine-11.17-staging-tkg-amd64"};
  const model::RunnerBuild vanilla{.kind = "wine",
                                   .name = "wine-11.18-amd64",
                                   .path = "/home/u/w/wine-11.18-amd64/bin/wine",
                                   .version = "wine-11.18",
                                   .release = "wine-11.18-amd64"};
  CHECK(runner::PickAuto(config, {tkg, packaged, vanilla}).name == "system");
  CHECK(runner::PickAuto(config, {vanilla, tkg}).name == tkg.name);

  // Listed Proton first, then Wine in the order auto prefers it.
  const model::RunnerBuild proton{
      .kind = "proton", .name = "GE-Proton11-7", .release = "GE-Proton11-7"};
  const auto listed = runner::InAutoOrder(config, {vanilla, tkg, proton, packaged});
  REQUIRE(listed.size() == 4);
  CHECK(listed[0].name == proton.name);
  CHECK(listed[1].name == "system");
  CHECK(listed[2].name == tkg.name);
  CHECK(listed[3].name == vanilla.name);
}

TEST_CASE("A Proton build Steam updates in place keeps its reference across updates") {
  test::TestEnv env("in-place-runner");
  REQUIRE(env.config.Set("runner_scan_common_dirs", false));
  // Steam's own Proton lives in steamapps/common and is replaced by each update.
  const fs::path common = env.dir / "steamapps" / "common";
  const fs::path tools = env.dir / "compatibilitytools.d";
  REQUIRE(env.config.Set("runner_search_paths",
                         nlohmann::json::array({common.string(), tools.string()})));
  const auto install = [](const fs::path& dir, const std::string& release) {
    fs::create_directories(dir);
    std::ofstream(dir / "proton").close();
    std::ofstream(dir / "toolmanifest.vdf").close();
    std::ofstream(dir / "version") << "1700000000 " << release;
  };
  install(common / "Proton 11.0", "proton-11.0-3-x86_64");
  install(tools / "GE-Proton10-4", "GE-Proton10-4");

  // An update changes the release inside, not the reference.
  install(common / "Proton 11.0", "proton-11.0-4-x86_64");
  const runner::RunnerRegistry registry(env.config);
  const auto resolved = registry.Resolve("proton:Proton 11.0");
  REQUIRE(resolved.has_value());
  CHECK(resolved->build->release == "proton-11.0-4-x86_64");
}

TEST_CASE("A game on a removed Proton build runs on the newest build of its line") {
  test::TestEnv env("replaced-runner");
  REQUIRE(env.config.Set("runner_scan_common_dirs", false));
  const fs::path tools = env.dir / "compatibilitytools.d";
  REQUIRE(env.config.Set("runner_search_paths", nlohmann::json::array({tools.string()})));
  const auto install = [&tools](const std::string& name, const std::string& version) {
    fs::create_directories(tools / name);
    std::ofstream(tools / name / "proton").close();
    std::ofstream(tools / name / "toolmanifest.vdf").close();
    std::ofstream(tools / name / "version") << version << " " << name;
  };
  install("GE-Proton11-8", "1700000000");
  install("GE-Proton11-9", "1700000100");
  install("cachyos-11.0-20261005-slr", "1700000200");
  const runner::RunnerRegistry registry(env.config);

  const auto resolved = registry.Resolve("proton:GE-Proton11-7");
  REQUIRE(resolved.has_value());
  CHECK(resolved->build->name == "GE-Proton11-9");
  // Another line's build isn't a stand-in.
  CHECK_FALSE(registry.Resolve("proton:Kron4ek-Proton-9").has_value());

  // What a game and a setting name follows the build that runs in its place; a setting left at
  // its default, a build still installed and another line's build stay as they are.
  model::Game game;
  game.id = "nightmare";
  game.runner_ref = "proton:GE-Proton11-7";
  REQUIRE(env.games.Upsert(game).has_value());
  game.id = "kept";
  game.runner_ref = "proton:GE-Proton11-8";
  REQUIRE(env.games.Upsert(game).has_value());
  game.id = "other";
  game.runner_ref = "proton:Kron4ek-Proton-9";
  REQUIRE(env.games.Upsert(game).has_value());
  REQUIRE(env.config.Set("launchers.runner", "proton:GE-Proton11-7"));
  const nlohmann::json app_default =
      config::Schema::Instance().Find("launchers.app_runner")->default_value;
  std::vector<std::string> moved;
  runner::RepointRemovedBuilds(env.config, env.games, &moved);
  CHECK(moved == std::vector<std::string>{"nightmare"});
  CHECK(env.games.Find("nightmare")->runner_ref == "proton:GE-Proton11-9");
  CHECK(env.games.Find("kept")->runner_ref == "proton:GE-Proton11-8");
  CHECK(env.games.Find("other")->runner_ref == "proton:Kron4ek-Proton-9");
  CHECK(env.config.GetString("launchers.runner") == "proton:GE-Proton11-9");
  CHECK(env.config.Get("launchers.app_runner") == app_default);
}

TEST_CASE("A runner update moves what follows the old build, and hand-picked games only if asked") {
  test::TestEnv env("runner-update-move");
  const auto add = [&env](const std::string& id, const std::string& ref, bool auto_picked) {
    model::Game game;
    game.id = id;
    game.runner_ref = ref;
    if (auto_picked) game.runner_config[runner::kAutoPicked] = true;
    REQUIRE(env.games.Upsert(game).has_value());
  };
  add("celeste", "proton:GE-Proton11-8", /*auto_picked=*/true);
  add("hollow-knight", "proton:GE-Proton11-8", false);
  add("balatro", "proton:GE-Proton11-8", false);
  add("satisfactory", "proton:Kron4ek-Proton-9", true);
  REQUIRE(env.config.Set("launchers.runner", "proton:GE-Proton11-8"));

  std::vector<std::string> moved;
  runner::MoveToUpdate(env.config, env.games, "proton:GE-Proton11-8", "proton:GE-Proton11-9",
                       {"balatro"}, &moved);
  std::ranges::sort(moved);
  CHECK(moved == std::vector<std::string>{"balatro", "celeste"});
  CHECK(env.games.Find("celeste")->runner_ref == "proton:GE-Proton11-9");
  CHECK(env.games.Find("balatro")->runner_ref == "proton:GE-Proton11-9");
  CHECK(env.games.Find("hollow-knight")->runner_ref == "proton:GE-Proton11-8");
  CHECK(env.games.Find("satisfactory")->runner_ref == "proton:Kron4ek-Proton-9");
  CHECK(env.config.GetString("launchers.runner") == "proton:GE-Proton11-9");
}

TEST_CASE("A runner release is offered as an update only once 72 hours pass without a newer one") {
  using namespace std::chrono;
  const system_clock::time_point now = sys_days{2026y / December / 16} + 12h;
  runner::ReleaseAsset release;
  release.published_at = "2026-12-14T12:00:01Z";  // just under 72 hours old
  CHECK_FALSE(runner::Settled(release, now));
  release.published_at = "2026-12-13T12:00:00Z";
  CHECK(runner::Settled(release, now));
  release.published_at = "2026-12-16T09:30:00.000+01:00";  // GitLab's form
  CHECK_FALSE(runner::Settled(release, now));
  release.published_at = "";  // a source without dates still gets updates
  CHECK(runner::Settled(release, now));
}

TEST_CASE("Steam's Proton is found in a library on another drive") {
  test::TestEnv env("steam-library-proton");
  const fs::path root = env.dir / "steam";
  const fs::path library = env.dir / "games-drive";
  test::Touch(root / "steamapps" / "libraryfolders.vdf",
              "\"libraryfolders\"\n{\n \"0\" { \"path\" \"" + root.string() +
                  "\" }\n \"1\" { \"path\" \"" + library.string() + "\" }\n}\n");
  const fs::path proton = library / "steamapps" / "common" / "Proton 9.0";
  test::Touch(proton / "proton");
  test::Touch(proton / "toolmanifest.vdf");
  REQUIRE(env.config.Set("steam.root", root.string()));
  REQUIRE(env.config.Set("runner_scan_common_dirs", true));

  const runner::RunnerRegistry registry(env.config);
  CHECK(registry.Resolve("proton:Proton 9.0").has_value());
}

TEST_CASE("RunAndWait kills a timed-out command and what it spawned, output closed or not") {
  const auto timed_out = [](const char* script) {
    mira::Command command;
    command.argv = {"sh", "-c", script};
    command.timeout_s = 1;  // the smallest it takes
    const auto result = mira::runner::RunAndWait(command);
    return !result.has_value() && result.error().code == "exec_timeout";
  };
  const auto started = std::chrono::steady_clock::now();
  auto closed = std::async(std::launch::async, timed_out, "exec >/dev/null 2>&1; sleep 30");
  CHECK(timed_out("sleep 30 & sleep 30"));
  CHECK(closed.get());
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
}

TEST_CASE("RunAndWait feeds input to stdin, drops unset_prefixes, and caps input at 4096 bytes") {
  test::EnvVar leaked("MIRA_TEST_LEAKED", "1");
  mira::Command command;
  command.argv = {"sh", "-c", "cat; env"};
  command.input = "hello\n";
  command.unset_prefixes = {"MIRA_TEST_"};
  command.env["MIRA_TEST_KEPT"] = "2";
  const auto result = mira::runner::RunAndWait(command);
  REQUIRE(result);
  CHECK(result->output.starts_with("hello\n"));
  CHECK(result->output.find("MIRA_TEST_LEAKED=") == std::string::npos);
  CHECK(result->output.find("MIRA_TEST_KEPT=2") != std::string::npos);

  command.input = std::string(4097, 'x');
  const auto too_long = mira::runner::RunAndWait(command);
  REQUIRE_FALSE(too_long);
  CHECK(too_long.error().code == "exec_input_too_long");
}

TEST_CASE(
    "SpawnDetached gives the child /dev/null, not mirad's own pipes, which may have no reader "
    "left") {
  // Mirad can outlive the window that started it, leaving its stdout and stderr as pipes nobody
  // reads. A launch that inherited them died on its first write.
  int broken[2];
  REQUIRE(::pipe(broken) == 0);
  ::close(broken[0]);  // nobody reads
  const int saved_out = ::dup(1);
  const int saved_err = ::dup(2);
  ::signal(SIGPIPE, SIG_IGN);
  ::dup2(broken[1], 1);
  ::dup2(broken[1], 2);

  Command command;
  command.argv = {"sh", "-c", "echo out; echo err >&2"};
  const auto pid = runner::SpawnDetached(command);
  int status = -1;
  if (pid) ::waitpid(*pid, &status, 0);

  ::dup2(saved_out, 1);
  ::dup2(saved_err, 2);
  ::close(saved_out);
  ::close(saved_err);
  ::close(broken[1]);

  REQUIRE(pid.has_value());
  CHECK(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
}

namespace {

void WriteUmuDatabase(const fs::path& cache) {
  fs::create_directories(cache / "mira");
  std::ofstream(cache / "mira" / "umu-database.csv")
      << "TITLE,STORE,CODENAME,UMU_ID,COMMON ACRONYM (Optional),NOTE (Optional)\n"
         "Age of Wonders,gog,1207658883,umu-61500,aow,\"a note, with a comma\"\n"
         "Age of Wonders,humble,ageofwonders,umu-61500,aow,\n"
         "Twin,none,none,umu-1,,\n"
         "Twin,none,none,umu-2,,\n";
}

// A Proton build Discover finds, with a protonfixes fix at `fixes` when set.
void FakeProton(const fs::path& dir, const std::string& name, int timestamp,
                const std::string& fixes = "") {
  fs::create_directories(dir / name);
  std::ofstream(dir / name / "proton").close();
  std::ofstream(dir / name / "toolmanifest.vdf").close();
  std::ofstream(dir / name / "version") << timestamp << " " << name;
  if (!fixes.empty()) {
    const fs::path fix = dir / name / "protonfixes" / fixes;
    fs::create_directories(fix.parent_path());
    std::ofstream(fix).close();
  }
}

}  // namespace

TEST_CASE("a game's umu GAMEID: its own setting, else the umu database, else its own id") {
  test::TestEnv env("umu-identity");
  REQUIRE(env.config.Set("umu.match", true));
  WriteUmuDatabase(env.dir / "cache");

  model::Game gog;
  gog.id = "gog-aow";
  gog.name = "AoW";
  gog.source = "gog";
  gog.source_ref = "1207658883";
  gog.platform = model::Platform::Windows;
  runner::UmuMatch id = runner::UmuIdentity(env.config, gog);
  CHECK(id.gameid == "umu-61500");
  CHECK(id.store == "gog");

  // A folder game by its exact title; an ambiguous title matches nothing.
  model::Game scanned;
  scanned.id = "aow";
  scanned.name = "Age of Wonders";
  scanned.platform = model::Platform::Windows;
  id = runner::UmuIdentity(env.config, scanned);
  CHECK(id.gameid == "umu-61500");
  CHECK(id.store.empty());
  scanned.name = "Twin";
  CHECK(runner::UmuIdentity(env.config, scanned).gameid == "umu-mira_aow");

  gog.runner_config["gameid"] = "umu-7";
  CHECK(runner::UmuIdentity(env.config, gog).gameid == "umu-7");
  gog.runner_config["gameid"] = "none";
  id = runner::UmuIdentity(env.config, gog);
  CHECK(id.gameid == "umu-mira_gogaow");
  CHECK(id.store == "gog");
}

TEST_CASE("which game it is: an offline GOG install's file, a chosen Steam game, its name") {
  test::TestEnv env("game-identity");
  REQUIRE(env.config.Set("umu.match", true));
  WriteUmuDatabase(env.dir / "cache");

  model::Game game;
  game.id = "aow";
  game.name = "aow-setup";
  game.source = "scan";
  game.platform = model::Platform::Windows;
  game.install_path = (env.dir / "aow").string();
  fs::create_directories(game.install_path);
  std::ofstream(env.dir / "aow" / "goggame-1207658883.info")
      << R"({"name": "Age of Wonders", "rootGameId": "1207658883"})";
  library::GameIdentity id = library::Identify(env.config, game);
  CHECK(id.store == "gog");
  CHECK(id.store_id == "1207658883");
  CHECK(id.umu_id == "umu-61500");
  CHECK(id.steam_appid == "61500");
  CHECK(id.steam_from == "umu");
  CHECK(runner::UmuIdentity(env.config, game).store == "gog");

  game.overrides["metadata.steam_appid"] = 1000;
  id = library::Identify(env.config, game);
  CHECK(id.steam_appid == "1000");
  CHECK(id.steam_from == "override");
  CHECK(id.umu_id == "umu-1000");

  // Nothing else places it: a steam_appid.txt, else the Steam game of its name.
  model::Game loose;
  loose.id = "loose";
  loose.name = "Loose";
  loose.platform = model::Platform::Windows;
  loose.steam_match = "4242";
  REQUIRE(env.config.Set("metadata.steam_by_name", true));
  id = library::Identify(env.config, loose);
  CHECK(id.steam_appid == "4242");
  CHECK(id.steam_from == "name");
  CHECK(id.umu_id == "umu-4242");
  loose.install_path = (env.dir / "loose").string();
  fs::create_directories(loose.install_path);
  std::ofstream(env.dir / "loose" / "steam_appid.txt") << "77\n";
  CHECK(library::Identify(env.config, loose).steam_from == "file");
}

TEST_CASE("a Steam game runs as its bare appid on a build that files its fix under it") {
  test::TestEnv env("umu-steam-fix");
  const fs::path dir = env.dir / "proton";
  FakeProton(dir, "plain", 1);
  FakeProton(dir, "steam", 1, "gamefixes-steam/1293830.py");
  FakeProton(dir, "umu", 1, "gamefixes-umu/umu-1293830.py");
  FakeProton(dir, "gog", 1, "gamefixes-gog/umu-1293830.py");
  const runner::UmuMatch steam{.gameid = "umu-1293830", .store = {}, .title = {}};

  CHECK(runner::ForBuild(dir / "plain", steam).gameid == "umu-1293830");
  CHECK_FALSE(runner::HasProtonFix(dir / "plain", steam));
  CHECK(runner::ForBuild(dir / "steam", steam).gameid == "1293830");
  CHECK(runner::HasProtonFix(dir / "steam", steam));
  // Its umu fix wins: it keeps the umu id, which keeps SteamAppId set.
  FakeProton(dir, "both", 1, "gamefixes-steam/1293830.py");
  FakeProton(dir, "both", 1, "gamefixes-umu/umu-1293830.py");
  CHECK(runner::ForBuild(dir / "both", steam).gameid == "umu-1293830");
  CHECK(runner::HasProtonFix(dir / "umu", steam));

  // A store's game is looked up in that store's folder only.
  const runner::UmuMatch gog{.gameid = "umu-1293830", .store = "gog", .title = {}};
  CHECK(runner::ForBuild(dir / "steam", gog).gameid == "umu-1293830");
  CHECK_FALSE(runner::HasProtonFix(dir / "steam", gog));
  CHECK(runner::HasProtonFix(dir / "gog", gog));
  // Mira's own ids are never a Steam game.
  const runner::UmuMatch own{.gameid = "umu-mira_fh4", .store = {}, .title = {}};
  CHECK(runner::ForBuild(dir / "steam", own).gameid == "umu-mira_fh4");
}

TEST_CASE("auto picks the Proton with the game's fix, and moves an auto-picked game to it") {
  test::TestEnv env("umu-auto-pick");
  REQUIRE(env.config.Set("umu.match", true));
  WriteUmuDatabase(env.dir / "cache");
  fs::create_directories(runner::BundledUmuRun().parent_path());
  std::ofstream(runner::BundledUmuRun()).close();
  const fs::path dir = env.dir / "proton";
  REQUIRE(env.config.Set("runner_search_paths", nlohmann::json::array({dir.string()})));
  FakeProton(dir, "UMU-Proton-10.0", 1800000000);
  // A build for the other architecture is never found, so never picked.
  FakeProton(dir, runner::kArmHost ? "UMU-Proton-11.0-x86_64" : "UMU-Proton-11.0-aarch64",
             1900000000);

  model::Game game;
  game.id = "gog-aow";
  game.name = "AoW";
  game.source = "gog";
  game.source_ref = "1207658883";
  game.platform = model::Platform::Windows;
  game.data_dir = (env.dir / "prefix").string();
  game.runner_ref = "proton:UMU-Proton-10.0";
  game.runner_config[runner::kAutoPicked] = true;
  CHECK_FALSE(runner::RunnerRegistry(env.config).BetterAutoPick(game));

  FakeProton(dir, "GE-Proton9-1", 1700000000, "gamefixes-gog/umu-61500.py");
  const runner::RunnerRegistry registry(env.config);
  const auto resolved = registry.Resolve("proton:auto", &game);
  REQUIRE(resolved);
  CHECK(resolved->build->name == "GE-Proton9-1");
  CHECK(registry.Resolve("proton:auto")->build->name == "UMU-Proton-10.0");
  const auto better = registry.BetterAutoPick(game);
  REQUIRE(better);
  CHECK(better->name == "GE-Proton9-1");
  // Its build removed, auto picks again.
  game.runner_ref = "proton:GE-Proton8-0";
  CHECK(registry.BetterAutoPick(game)->name == "GE-Proton9-1");

  // Chosen by hand: kept.
  game.runner_ref = "proton:GE-Proton9-1";
  const model::Game picked =
      library::ParseGamePatch(game, {{"runner_ref", "proton:UMU-Proton-10.0"}});
  CHECK_FALSE(picked.runner_config.contains(runner::kAutoPicked));
  CHECK_FALSE(registry.BetterAutoPick(picked));
}

TEST_CASE("a game's anti-cheat status comes by its Steam appid, else its title") {
  test::TestEnv env("anticheat");
  REQUIRE(env.config.Set("anticheat.check", true));
  REQUIRE(env.config.Set("umu.match", true));
  WriteUmuDatabase(env.dir / "cache");
  std::ofstream(env.dir / "cache" / "mira" / "anticheat.json") << R"([
    {"name": "Other Name", "status": "Denied", "anticheats": ["BattlEye"],
     "storeIds": {"steam": "61500"}},
    {"name": "Fine Game", "status": "Supported", "anticheats": ["Easy Anti-Cheat"]}])";

  model::Game gog;
  gog.id = "gog-aow";
  gog.source = "gog";
  gog.source_ref = "1207658883";  // umu-61500
  gog.platform = model::Platform::Windows;
  const auto denied = runner::FindAntiCheat(env.config, gog);
  REQUIRE(denied);
  CHECK(denied->Blocks());
  CHECK(denied->anticheats == std::vector<std::string>{"BattlEye"});

  model::Game scanned;
  scanned.id = "fine";
  scanned.name = "Fine Game";
  scanned.platform = model::Platform::Windows;
  const auto fine = runner::FindAntiCheat(env.config, scanned);
  REQUIRE(fine);
  CHECK_FALSE(fine->Blocks());
  scanned.platform = model::Platform::Native;
  CHECK_FALSE(runner::FindAntiCheat(env.config, scanned));
}

TEST_CASE("a game shipping an anti-cheat gets Steam's runtime for it; a Steam game doesn't") {
  test::TestEnv env("anticheat-runtime");
  REQUIRE(env.config.Set("anticheat.runtimes", true));
  const fs::path steam = env.dir / "steam";
  const fs::path eac = steam / "steamapps" / "common" / "Proton EasyAntiCheat Runtime";
  fs::create_directories(eac / "v2");
  REQUIRE(env.config.Set("steam.root", steam.string()));

  model::Game game;
  game.id = "eac";
  game.name = "Shooter";
  game.platform = model::Platform::Windows;
  game.install_path = (env.dir / "shooter").string();
  fs::create_directories(env.dir / "shooter");
  CHECK(runner::AntiCheatRuntimeEnv(env.config, game)->empty());

  fs::create_directories(env.dir / "shooter" / "EasyAntiCheat");
  const auto runtimes = runner::AntiCheatRuntimeEnv(env.config, game);
  REQUIRE(runtimes);
  CHECK(runtimes->at("PROTON_EAC_RUNTIME") == eac.string());
  CHECK_FALSE(runtimes->contains("PROTON_BATTLEYE_RUNTIME"));

  game.runner_ref = "steam:123";
  CHECK(runner::AntiCheatRuntimeEnv(env.config, game)->empty());
}

TEST_CASE("a hybrid laptop's game runs on the GPU picked for it") {
  test::TestEnv env("gpu-pick");
  const fs::path drm = env.dir / "drm";
  const auto card = [&](const char* name, const char* vendor, const char* device, bool boot) {
    fs::create_directories(drm / name / "device");
    std::ofstream(drm / name / "device" / "vendor") << vendor << "\n";
    std::ofstream(drm / name / "device" / "device") << device << "\n";
    std::ofstream(drm / name / "device" / "boot_vga") << (boot ? "1" : "0") << "\n";
  };
  card("card0", "0x8086", "0xa7a0", true);
  CHECK(runner::GpuEnv("dedicated", drm).empty());  // one GPU

  card("card1", "0x10de", "0x2860", false);
  fs::create_directories(drm / "card1-HDMI-A-1");
  CHECK(runner::GpuEnv("", drm).empty());
  CHECK(runner::GpuEnv("dedicated", drm).at("__NV_PRIME_RENDER_OFFLOAD") == "1");
  const auto integrated = runner::GpuEnv("integrated", drm);
  CHECK(integrated.at("MESA_VK_DEVICE_SELECT") == "8086:a7a0!");
  CHECK(integrated.at("__VK_LAYER_NV_optimus") == "non_NVIDIA_only");
}

TEST_CASE("ray tracing and upscaler flags follow the GPU a game runs on") {
  test::TestEnv env("gpu-kind");
  const fs::path drm = env.dir / "drm";
  const auto card = [&](const char* name, const char* device, const char* vram) {
    fs::create_directories(drm / name / "device");
    std::ofstream(drm / name / "device" / "vendor") << "0x1002\n";
    std::ofstream(drm / name / "device" / "device") << device << "\n";
    std::ofstream(drm / name / "device" / "mem_info_vram_total") << vram << "\n";
  };
  card("card0", "0x15bf", "536870912");  // an APU's 512 MB
  CHECK(runner::GameGpuFor("", drm).integrated);

  card("card1", "0x7550", "17163091968");  // an RX 9070 XT
  const runner::GameGpu any = runner::GameGpuFor("", drm);
  CHECK_FALSE(any.integrated);
  CHECK(any.rdna4);
  CHECK(runner::GameGpuFor("integrated", drm).integrated);
  CHECK_FALSE(runner::GameGpuFor("integrated", drm).rdna4);
}

TEST_CASE("a source's builds are still listed when GitHub stops answering") {
  test::TestEnv env("releases-rate-limited");
  bool answered = false;
  const test::FakeNet net([&answered](const std::string&) -> std::optional<std::string> {
    if (std::exchange(answered, true)) return R"({"message": "API rate limit exceeded"})";
    return R"([{"tag_name": "Fake-1", "assets": [{"name": "Fake-1.tar.gz", )"
           R"("browser_download_url": "https://example.invalid/f.gz"}]}])";
  });
  runner::RunnerFamily family{.id = "fake",
                              .kind = "proton",
                              .label = "Fake",
                              .repo = "nobody/rate-limited-builds",
                              .asset_pattern = "Fake-*.tar.gz",
                              .build_pattern = "Fake-*"};
  const auto first = runner::ListFamilyReleases(family, /*every=*/true);
  REQUIRE(first.has_value());
  REQUIRE(first->size() == 1);
  runner::ForgetCachedReleases();  // "Check again"
  const auto again = runner::ListFamilyReleases(family, /*every=*/true);
  REQUIRE(again.has_value());
  CHECK(again->size() == 1);
}
