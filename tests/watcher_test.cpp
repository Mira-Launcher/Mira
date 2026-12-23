#include "library/Watcher.h"

#include <doctest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "config/Config.h"
#include "steam/SteamScanner.h"
#include "store/GameStore.h"
#include "support/TestEnv.h"

using namespace mira;
using test::TempDir;
using test::Touch;
namespace fs = std::filesystem;

namespace {

// What a test of something the watcher must not do waits for instead of a fixed time: a real game
// dropped into `root` afterwards. The watcher handles changes in order, and the scan that adds it
// covers the whole root, so once it's in the library, what came before has been dealt with.
void DropPartnerGame(const fs::path& root, const std::string& name, const std::string& id,
                     const store::GameStore& games) {
  Touch(root / name / "run", "", /*executable=*/true);
  REQUIRE(test::WaitUntil([&] { return games.Find(id).has_value(); }));
}

}  // namespace

TEST_CASE("Watcher follows its roots, skips its prefixes and runner folders, and offers archives") {
  const fs::path games_root = TempDir("watch-games");
  const fs::path apps_root = TempDir("watch-apps");
  const fs::path runner_root = TempDir("watch-runners");
  test::TestEnv env("watch-state");
  const auto roots = [&](std::vector<fs::path> list) {
    nlohmann::json array = nlohmann::json::array();
    for (const fs::path& root : list) array.push_back(root.string());
    REQUIRE(env.config.Set("other_folders", array).has_value());
  };
  roots({games_root, apps_root, runner_root});
  // runner_root is both a library root and a runner search path, which nothing forbids.
  REQUIRE(env.config.Set("runner_search_paths", nlohmann::json::array({runner_root.string()}))
              .has_value());
  REQUIRE(env.config.Set("prefix_root", (games_root / "prefix").string()).has_value());
  REQUIRE(env.config.Set("scan.delay_s", 0.1).has_value());
  store::GameStore& games = env.games;
  library::FoundArchives archives(env.events);
  library::Watcher watcher(env.config, games, env.events);
  watcher.UseFoundArchives(archives);
  std::thread watcher_thread([&] { watcher.Run(); });
  REQUIRE(test::WaitUntil([&] { return watcher.RootsWatched() > 0; }));

  // Both native, so this is about two watched roots, not provisioning a prefix.
  Touch(games_root / "Celeste" / "Celeste", "", /*executable=*/true);
  Touch(apps_root / "Hollow Knight" / "hollow_knight", "", /*executable=*/true);
  REQUIRE(test::WaitUntil([&] { return games.Find("celeste") && games.Find("hollow-knight"); }));

  auto celeste = games.Find("celeste");
  CHECK(model::WaitsFor(*celeste, model::SetupStep::Confirm));
  CHECK(celeste->platform == model::Platform::Native);
  CHECK(celeste->install_path == (games_root / "Celeste").string());
  auto hollow_knight = games.Find("hollow-knight");
  CHECK(hollow_knight->platform == model::Platform::Native);
  CHECK(hollow_knight->install_path == (apps_root / "Hollow Knight").string());

  // Its own prefix directory is never rediscovered as a game.
  fs::create_directories(games_root / "prefix" / "balatro" / "drive_c");
  Touch(games_root / "prefix" / "balatro" / "system.reg");

  // A Proton-shaped folder and a tarball in a runner search path are neither a game nor an archive.
  fs::create_directories(runner_root / "Fake-Proton-1" / "files" / "bin");
  Touch(runner_root / "Fake-Proton-1" / "proton", "", /*executable=*/true);
  const fs::path staging = TempDir("watch-archive-staging");
  Touch(staging / "Hades" / "Hades", "", /*executable=*/true);
  const fs::path tarball = runner_root / "Hades.tar.gz";
  REQUIRE(std::system(
              ("tar -C " + staging.string() + " -czf " + tarball.string() + " Hades").c_str()) ==
          0);
  DropPartnerGame(apps_root, "Tunic", "tunic", games);
  CHECK(games.All().size() == 3);
  CHECK_FALSE(games.Find("balatro").has_value());
  CHECK(fs::exists(tarball));
  CHECK(fs::exists(runner_root / "Fake-Proton-1" / "proton"));
  CHECK_FALSE(archives.Find(tarball).has_value());

  // A dropped archive is offered untouched.
  const auto pack = [&](const std::string& name) {
    const fs::path made = staging / name;
    REQUIRE(
        std::system(("cd " + staging.string() + " && 7z a -bso0 -bsp0 " + made.string() + " Hades")
                        .c_str()) == 0);
    fs::rename(made, games_root / name);
    return games_root / name;
  };
  const fs::path archive = pack("free.zip");
  CHECK(test::WaitUntil([&] { return archives.Find(archive).has_value(); }));
  CHECK(archives.Find(archive)->taken_by.empty());
  CHECK(fs::exists(archive));
  CHECK_FALSE(games.Find("hades").has_value());

  // Someone unpacks it after all: the card goes, and the folder is the game.
  fs::copy(staging / "Hades", games_root / "Hades", fs::copy_options::recursive);
  CHECK(test::WaitUntil([&] { return !archives.Find(archive); }));
  CHECK(test::WaitUntil([&] { return games.Find("hades").has_value(); }));

  // A game folder renamed in place is the same game, not a missing one and a new one.
  fs::rename(games_root / "Celeste", games_root / "Celeste GOTY");
  CHECK(test::WaitUntil([&] {
    const auto moved = games.Find("celeste");
    return moved && moved->install_path == (games_root / "Celeste GOTY").string();
  }));
  CHECK_FALSE(games.Find("celeste-goty").has_value());
  // Moved out of the library: missing once it settles.
  fs::rename(games_root / "Celeste GOTY", staging / "Celeste GOTY");
  CHECK(test::WaitUntil([&] {
    const auto gone = games.Find("celeste");
    return !gone || gone->status == model::GameStatus::Missing;
  }));

  // Another process that has it open and gets on with it: held back.
  const fs::path busy = staging / "busy.zip";
  {
    std::ofstream out(busy);
    out << std::string(1 << 20, 'x');
  }
  const std::string held = (games_root / "busy.zip").string();
  fs::rename(busy, held);
  // It reads until the watcher has seen it (a minute at most), however slow this machine is.
  const fs::path seen = staging / "seen";
  REQUIRE(std::system(("setsid -f sh -c 'exec 3<" + held + "; for i in $(seq 400); do [ -e " +
                       seen.string() + " ] && exit; head -c 1000 <&3 >/dev/null; sleep 0.15; done'")
                          .c_str()) == 0);
  CHECK(test::WaitUntil([&] {
    const auto found = archives.Find(held);
    return found && !found->taken_by.empty();
  }));
  Touch(seen);
  // Done without leaving anything: offered.
  CHECK(test::WaitUntil([&] {
    const auto found = archives.Find(held);
    return found && found->taken_by.empty();
  }));

  // It follows other_folders once they change and ReloadRoots is called.
  const fs::path new_root = TempDir("watch-new");
  // A game already in it is found when it's added, not only what changes later.
  Touch(new_root / "Hollow" / "hollow", "", /*executable=*/true);
  const int before = watcher.RootsWatched();
  roots({games_root, apps_root, runner_root, new_root});
  watcher.ReloadRoots();
  REQUIRE(test::WaitUntil([&] { return watcher.RootsWatched() > before; }));
  CHECK(test::WaitUntil([&] { return games.Find("hollow").has_value(); }));
  DropPartnerGame(new_root, "Celeste Two", "celeste-two", games);
  // A copy still settling when the roots reload is scanned once it settles.
  REQUIRE(env.config.Set("scan.delay_s", 1.0).has_value());
  Touch(new_root / "Gris" / "gris", "", /*executable=*/true);
  const auto copied = fs::file_time_type::clock::now();
  // Part-way through the 1 s settle window.
  REQUIRE(test::WaitUntil(
      [&] { return fs::file_time_type::clock::now() - copied >= std::chrono::milliseconds(300); }));
  watcher.ReloadRoots();
  CHECK(test::WaitUntil([&] { return games.Find("gris").has_value(); }));
  REQUIRE(env.config.Set("scan.delay_s", 0.1).has_value());

  // A root that is deleted and comes back is watched again.
  fs::remove_all(new_root);
  // Written again until it's seen, as nothing marks the deleted root as noticed.
  REQUIRE(test::WaitUntil([&] {
    Touch(new_root / "Tboi" / "tboi", "", /*executable=*/true);
    return games.Find("tboi").has_value();
  }));

  watcher.Stop();
  watcher_thread.join();
}

TEST_CASE(
    "CreateMissingRoots creates a missing root under home, parents included, but not one outside "
    "it") {
  test::TestEnv env("watcher-create-roots");
  const fs::path home = env.dir / "home";
  const fs::path outside = env.dir / "outside";
  fs::create_directories(home);
  fs::create_directories(outside);
  REQUIRE(env.config
              .Set("other_folders", nlohmann::json::array({(home / "Mira" / "Games").string(),
                                                           (outside / "Games").string()}))
              .has_value());

  {
    test::EnvVar at_home("HOME", home.c_str());
    library::CreateMissingRoots(env.config);
  }

  CHECK(fs::is_directory(home / "Mira" / "Games"));
  CHECK_FALSE(fs::exists(outside / "Games"));
}

TEST_CASE("Watcher picks up a library root created under a folder that doesn't exist yet") {
  test::TestEnv env("watch-missing-root");
  const fs::path parent = env.dir / "drive";
  const fs::path root = parent / "Games";
  REQUIRE(env.config.Set("other_folders", nlohmann::json::array({root.string()})).has_value());
  REQUIRE(env.config.Set("scan.delay_s", 0.1).has_value());
  library::Watcher watcher(env.config, env.games, env.events);
  std::thread watcher_thread([&] { watcher.Run(); });
  // NOLINT(mira-test-sleep): nothing observable marks the missing root as noticed
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  fs::create_directories(parent);
  Touch(root / "Tboi" / "tboi", "", /*executable=*/true);
  CHECK(test::WaitUntil([&] { return env.games.Find("tboi").has_value(); }));

  watcher.Stop();
  watcher_thread.join();
}

TEST_CASE("Watcher imports a Steam game once Steam has finished installing it") {
  test::TestEnv env("watch-steam");
  const fs::path steamapps = env.config.GetPath("steam.root") / "steamapps";
  fs::create_directories(steamapps);
  std::atomic<int> scans = 0;
  library::Watcher watcher(env.config, env.games, env.events);
  watcher.OnSteamChanged([&] {
    steam::SteamScanner scanner(env.config, env.games, env.events);
    REQUIRE(scanner.Scan().has_value());
    ++scans;
  });
  std::thread watcher_thread([&] { watcher.Run(); });
  REQUIRE(test::WaitUntil([&] { return watcher.RootsWatched() > 0; }));

  const auto write_manifest = [&](int state_flags) {
    Touch(steamapps / "appmanifest_504230.acf",
          std::format(R"("AppState" {{ "appid" "504230" "name" "Celeste" "installdir" "Celeste" )"
                      R"("StateFlags" "{}" }})",
                      state_flags));
  };
  Touch(steamapps / "common" / "Celeste" / "Celeste", "", /*executable=*/true);
  write_manifest(1026);  // downloading
  REQUIRE(test::WaitUntil([&] { return scans == 1; }));
  CHECK_FALSE(env.games.Find("steam-504230").has_value());

  write_manifest(4);  // fully installed
  CHECK(test::WaitUntil([&] { return env.games.Find("steam-504230").has_value(); }));

  watcher.Stop();
  watcher_thread.join();
}

TEST_CASE("Watcher tells which Steam game's achievement progress was written") {
  test::TestEnv env("watch-steam-stats");
  const fs::path steam = env.config.GetPath("steam.root");
  fs::create_directories(steam / "steamapps");
  const fs::path stats = steam / "appcache" / "stats";
  fs::create_directories(stats);
  std::mutex mutex;
  std::vector<std::string> told;
  library::Watcher watcher(env.config, env.games, env.events);
  watcher.OnSteamStats([&](const std::string& appid) {
    const std::lock_guard lock(mutex);
    told.push_back(appid);
  });
  std::thread watcher_thread([&] { watcher.Run(); });
  REQUIRE(test::WaitUntil([&] { return watcher.RootsWatched() > 0; }));

  Touch(stats / "UserGameStatsSchema_504230.bin", "schema");  // not progress
  Touch(stats / "UserGameStats_42_504230.bin", "1");
  Touch(stats / "UserGameStats_42_504230.bin", "2");  // written again: told once
  REQUIRE(test::WaitUntil([&] {
    const std::lock_guard lock(mutex);
    return !told.empty();
  }));
  // NOLINT(mira-test-sleep): a second, wrong call would come after the settle wait
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  {
    const std::lock_guard lock(mutex);
    CHECK(told == std::vector<std::string>{"504230"});
  }

  watcher.Stop();
  watcher_thread.join();
}
