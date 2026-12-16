#include <doctest.h>

#include <filesystem>
#include <format>

#include "steam/SteamDetector.h"
#include "steam/SteamScanner.h"
#include "steam/SteamWebApi.h"
#include "support/TestEnv.h"

using namespace mira;
using test::Touch;
namespace fs = std::filesystem;

namespace {

// SteamID64s and the userdata/ folder each maps to.
constexpr const char* kRecentUser = "76561198000000001";
constexpr const char* kOtherUser = "76561198000000002";
constexpr const char* kRecentFolder = "39734273";
constexpr const char* kOtherFolder = "39734274";

// `fields` adds manifest keys, as in R"("LastPlayed" "0")"; `flags` is Steam's StateFlags.
void InstallApp(const fs::path& steam, const std::string& appid, const std::string& name,
                const std::string& fields = "", int flags = 4) {
  Touch(steam / "steamapps" / std::format("appmanifest_{}.acf", appid),
        std::format(R"("AppState" {{ "appid" "{0}" "name" "{1}" "installdir" "{1}" )"
                    R"("StateFlags" "{3}" {2} }})",
                    appid, name, fields, flags));
  Touch(steam / "steamapps" / "common" / name / "game", "", /*executable=*/true);
}

void WriteActivity(const fs::path& steam, const char* folder, const std::string& apps) {
  Touch(
      steam / "userdata" / folder / "config" / "localconfig.vdf",
      std::format(
          R"("UserLocalConfigStore" {{ "Software" {{ "Valve" {{ "Steam" {{ "apps" {{ {} }} }} }} }} }})",
          apps));
}

}  // namespace

TEST_CASE(
    "A Steam scan takes the later last played and the larger playtime from Steam's own records") {
  test::TestEnv env("steam-activity");
  REQUIRE(env.config.Set("steam.import_playtime", true).has_value());
  const fs::path steam = env.config.GetPath("steam.root");
  InstallApp(steam, "400", "Portal");
  InstallApp(steam, "620", "Portal 2");
  Touch(
      steam / "config" / "loginusers.vdf",
      std::format(
          R"("users" {{ "{}" {{ "MostRecent" "1" "Timestamp" "100" }} "{}" {{ "Timestamp" "200" }} }})",
          kRecentUser, kOtherUser));
  WriteActivity(
      steam, kRecentFolder,
      R"("400" { "LastPlayed" "1700000000" "Playtime" "90" } "620" { "LastPlayed" "1600000000" })");
  WriteActivity(steam, kOtherFolder, R"("400" { "LastPlayed" "1800000000" "Playtime" "9000" })");

  // Played later in Mira than Steam remembers.
  model::Game portal2;
  portal2.id = "steam-620";
  portal2.source = "steam";
  portal2.name = "Portal 2";
  portal2.last_played_at = 1650000000;
  portal2.play_seconds = 600;
  REQUIRE(env.games.Upsert(portal2).has_value());

  steam::SteamScanner scanner(env.config, env.games, env.events);
  REQUIRE(scanner.Scan().has_value());

  const auto portal = env.games.Find("steam-400");
  REQUIRE(portal.has_value());
  CHECK(portal->last_played_at == 1700000000);  // the signed-in account's, not the other one's
  CHECK(portal->play_seconds == 90 * 60);
  const auto kept = env.games.Find("steam-620");
  REQUIRE(kept.has_value());
  CHECK(kept->last_played_at == 1650000000);
  CHECK(kept->play_seconds == 600);

  // The configured Steam ID picks the account.
  REQUIRE(env.config.Set("steam.steamid64", kOtherUser).has_value());
  REQUIRE(scanner.Scan().has_value());
  CHECK(env.games.Find("steam-400")->last_played_at == 1800000000);

  // Turning the import off leaves Mira's own record alone.
  REQUIRE(env.config.Set("steam.steamid64", "").has_value());
  REQUIRE(env.config.Set("steam.import_playtime", false).has_value());
  InstallApp(steam, "70", "Half-Life");
  WriteActivity(steam, kRecentFolder, R"("70" { "LastPlayed" "1700000000" "Playtime" "5" })");
  REQUIRE(scanner.Scan().has_value());
  CHECK_FALSE(env.games.Find("steam-70")->last_played_at.has_value());
}

TEST_CASE("A game Steam installed but never started isn't recently played") {
  test::TestEnv env("steam-install-stamp");
  REQUIRE(env.config.Set("steam.import_playtime", true).has_value());
  const fs::path steam = env.config.GetPath("steam.root");
  Touch(steam / "config" / "loginusers.vdf",
        std::format(R"("users" {{ "{}" {{ "MostRecent" "1" }} }})", kRecentUser));
  constexpr std::int64_t kInstalled = 1800000000;
  const std::string fresh = std::format(R"("LastPlayed" "0" "LastUpdated" "{}")", kInstalled);
  // Installed just now: Steam stamped LastPlayed as it installed.
  InstallApp(steam, "400", "Portal", fresh);
  // Reinstalled, but played long before.
  InstallApp(steam, "620", "Portal 2", fresh);
  // Started since it was installed.
  InstallApp(steam, "70", "Half-Life",
             std::format(R"("LastPlayed" "{}" "LastUpdated" "{}")", kInstalled + 60, kInstalled));
  WriteActivity(steam, kRecentFolder,
                std::format(R"("400" {{ "LastPlayed" "{}" }} "620" {{ "LastPlayed" "1700000000" }})"
                            R"( "70" {{ "LastPlayed" "{}" }})",
                            kInstalled - 120, kInstalled + 60));
  steam::SteamScanner scanner(env.config, env.games, env.events);
  REQUIRE(scanner.Scan().has_value());
  CHECK_FALSE(env.games.Find("steam-400")->last_played_at.has_value());
  CHECK(env.games.Find("steam-620")->last_played_at == 1700000000);
  CHECK(env.games.Find("steam-70")->last_played_at == kInstalled + 60);
}

TEST_CASE("Flathub's Steam is found, with its own pid file") {
  test::TestEnv env("steam-flatpak");
  const fs::path home = env.dir / "home";
  const fs::path flatpak = home / ".var/app/com.valvesoftware.Steam";
  fs::create_directories(flatpak / ".local/share/Steam/steamapps");
  REQUIRE(env.config.Set("steam.root", "").has_value());

  std::optional<fs::path> root;
  fs::path pid_file;
  {
    const test::EnvVar home_var("HOME", home.c_str());
    root = steam::FindSteamRoot(env.config);
    pid_file = steam::SteamPidFile(env.config);
  }

  REQUIRE(root.has_value());
  CHECK(*root == flatpak / ".local/share/Steam");
  CHECK(pid_file == flatpak / ".steam/steam.pid");
}

namespace {

std::string Key(char type, const std::string& name) {
  return std::string(1, type) + name + std::string(1, '\0');
}

std::string Text(const std::string& name, const std::string& text) {
  return Key('\x01', name) + text + std::string(1, '\0');
}

// appinfo.vdf (v28) holding Steam Play's config: app 730 maps to the tool "proton-stable", app
// 1245040.
void WriteSteamPlayConfig(const fs::path& steam) {
  const auto le = [](std::uint64_t value) {
    std::string bytes;
    for (int i = 0; i < 4; ++i) bytes += char((value >> (8 * i)) & 0xff);
    return bytes;
  };
  const std::string end(1, '\x08');
  const std::string inner = Key('\0', "extended") + Key('\0', "compat_tools") +
                            Key('\0', "proton-stable") + Key('\x02', "appid") + le(1245040) + end +
                            end + Key('\0', "app_mappings") + Key('\0', "730") +
                            Text("tool", "proton-stable") + end + end + end;
  const std::string body = Key('\0', "appinfo") + inner + end + end;
  Touch(steam / "appcache" / "appinfo.vdf", le(0x07564428) + le(1) + le(891390) +
                                                le(60 + body.size()) + std::string(60, '\0') +
                                                body + le(0));
}

}  // namespace

TEST_CASE("A Steam game Valve maps to Proton is Windows before its first launch") {
  test::TestEnv env("steam-unlaunched-proton");
  const fs::path steam = env.config.GetPath("steam.root");
  InstallApp(steam, "730", "Mapped");
  InstallApp(steam, "400", "Plain");
  Touch(
      steam / "steamapps" / "appmanifest_1245040.acf",
      R"("AppState" { "appid" "1245040" "name" "Proton" "installdir" "Proton" "StateFlags" "4" })");
  Touch(steam / "steamapps" / "common" / "Proton" / "proton", "", /*executable=*/true);
  WriteSteamPlayConfig(steam);

  steam::SteamScanner scanner(env.config, env.games, env.events);
  REQUIRE(scanner.Scan().has_value());
  CHECK(env.games.Find("steam-730")->platform == model::Platform::Windows);
  CHECK(env.games.Find("steam-400")->platform == model::Platform::Native);
}

TEST_CASE(
    "A Steam game with no Linux build is Windows before its first launch, and a native mark on it "
    "is put right") {
  test::TestEnv env("steam-windows-only");
  const fs::path steam = env.config.GetPath("steam.root");
  InstallApp(steam, "500", "Windows Only");
  InstallApp(steam, "600", "Both");
  InstallApp(steam, "700", "Unlisted");
  const auto le = [](std::uint64_t value) {
    std::string bytes;
    for (int i = 0; i < 4; ++i) bytes += char((value >> (8 * i)) & 0xff);
    return bytes;
  };
  const std::string end(1, '\x08');
  std::string appinfo = le(0x07564428) + le(1);
  for (const auto& [id, oslist] : {std::pair{500, "windows"}, std::pair{600, "windows,linux"}}) {
    const std::string body =
        Key('\0', "appinfo") + Key('\0', "common") + Text("oslist", oslist) + end + end + end;
    appinfo += le(id) + le(60 + body.size()) + std::string(60, '\0') + body;
  }
  Touch(steam / "appcache" / "appinfo.vdf", appinfo + le(0));
  model::Game marked;  // imported as native before Mira read Steam's platforms
  marked.id = "steam-500";
  marked.source = "steam";
  marked.platform = model::Platform::Native;
  REQUIRE(env.games.Upsert(marked).has_value());

  steam::SteamScanner scanner(env.config, env.games, env.events);
  REQUIRE(scanner.Scan().has_value());
  CHECK(env.games.Find("steam-500")->platform == model::Platform::Windows);
  CHECK(env.games.Find("steam-600")->platform == model::Platform::Native);
  CHECK(env.games.Find("steam-700")->platform == model::Platform::Native);
}

TEST_CASE(
    "A Steam game in two libraries comes from the newer manifest and a picked Proton counts") {
  test::TestEnv env("steam-two-libraries");
  const fs::path steam = env.config.GetPath("steam.root");
  const fs::path other = env.dir / "lib2";
  Touch(steam / "steamapps" / "libraryfolders.vdf",
        std::format(R"("libraryfolders" {{ "0" {{ "path" "{}" }} }})", other.string()));
  const auto manifest = [](const fs::path& library, const char* name, int updated) {
    Touch(
        library / "steamapps" / "appmanifest_400.acf",
        std::format(
            R"("AppState" {{ "appid" "400" "name" "{0}" "installdir" "{0}" "StateFlags" "4" "LastUpdated" "{1}" }})",
            name, updated));
    Touch(library / "steamapps" / "common" / name / "game", "", /*executable=*/true);
  };
  manifest(steam, "Old", 100);
  manifest(other, "New", 200);
  Touch(
      steam / "config" / "config.vdf",
      R"("InstallConfigStore" { "Software" { "Valve" { "Steam" { "CompatToolMapping" { "400" { "name" "proton_9" } } } } } })");

  const std::vector<steam::SteamApp> apps = steam::ListApps(steam);
  REQUIRE(apps.size() == 1);
  CHECK(apps[0].name == "New");
  CHECK_FALSE(apps[0].is_native);
}

TEST_CASE("A Steam game's queued update waits, and one Steam has started is updating") {
  test::TestEnv env("steam-updating");
  const fs::path steam = env.config.GetPath("steam.root");
  InstallApp(steam, "400", "Portal");
  InstallApp(steam, "620", "Portal 2", "", 4 | 2);         // update required
  InstallApp(steam, "70", "Half-Life", "", 4 | 2 | 1024);  // update started

  for (const steam::SteamApp& app : steam::ListApps(steam)) {
    CAPTURE(app.appid);
    CHECK(app.update_waiting == (app.appid == "620"));
    CHECK(app.updating == (app.appid == "70"));
  }
}

TEST_CASE("The Steam ID setting takes an ID, a profile link or a profile name") {
  CHECK(steam::ParseSteamIdText("76561198000000001").id == "76561198000000001");
  CHECK(steam::ParseSteamIdText("https://steamcommunity.com/profiles/76561198000000001/").id ==
        "76561198000000001");
  CHECK(steam::ParseSteamIdText("https://steamcommunity.com/id/gaben/").vanity == "gaben");
  CHECK(steam::ParseSteamIdText(" gaben ").vanity == "gaben");
  const steam::SteamIdText junk = steam::ParseSteamIdText("http://example.com/x");
  CHECK(junk.id.empty());
  CHECK(junk.vanity.empty());

  test::TestEnv env("steam-id-login");
  const fs::path steam = env.config.GetPath("steam.root");
  fs::create_directories(steam / "steamapps");
  Touch(steam / "config" / "loginusers.vdf",
        std::format(R"("users" {{ "{}" {{ "MostRecent" "1" "Timestamp" "100" }} }})", kRecentUser));
  const auto signed_in = steam::ResolveSteamId(env.config);
  REQUIRE(signed_in.has_value());
  CHECK(*signed_in == kRecentUser);
  REQUIRE(env.config.Set("steam.steamid64", "https://steamcommunity.com/profiles/76561198000000002")
              .has_value());
  CHECK(*steam::ResolveSteamId(env.config) == kOtherUser);
}

TEST_CASE("Steam needs a sign-in unless its last account keeps its password") {
  test::TestEnv env("steam-needs-sign-in");
  const fs::path steam = env.config.GetPath("steam.root");
  CHECK(steam::NeedsSignIn(steam));
  Touch(steam / "config" / "loginusers.vdf",
        R"("users" { "1" { "MostRecent" "1" "RememberPassword" "0" } })");
  CHECK(steam::NeedsSignIn(steam));
  Touch(steam / "config" / "loginusers.vdf",
        R"("users" { "1" { "MostRecent" "1" "RememberPassword" "1" } })");
  CHECK_FALSE(steam::NeedsSignIn(steam));
}

TEST_CASE("Snap Steam's folder is found") {
  test::TestEnv env("steam-snap");
  const fs::path home = env.dir / "home";
  fs::create_directories(home / "snap/steam/common/.local/share/Steam/steamapps");
  REQUIRE(env.config.Set("steam.root", "").has_value());
  std::optional<fs::path> root;
  {
    const test::EnvVar home_var("HOME", home.c_str());
    root = steam::FindSteamRoot(env.config);
  }
  REQUIRE(root.has_value());
  CHECK(*root == home / "snap/steam/common/.local/share/Steam");
}

TEST_CASE("A Steam game at a folder a scan already listed takes that game over") {
  test::TestEnv env("steam-adopts-scan-row");
  const fs::path steam = env.config.GetPath("steam.root");
  InstallApp(steam, "400", "Portal");
  model::Game scanned;
  scanned.id = "portal";
  scanned.name = "My Portal";
  scanned.source = "scan";
  scanned.install_path = (steam / "steamapps" / "common" / "Portal").string();
  scanned.tags = {"Puzzle"};
  REQUIRE(env.games.Upsert(scanned).has_value());
  REQUIRE(
      env.games
          .FinishSession(
              {.game_id = "portal", .started_at = 1000, .ended_at = 1600, .duration_seconds = 600},
              [](model::Game& game) { game.play_seconds = 600; })
          .has_value());

  steam::SteamScanner scanner(env.config, env.games, env.events);
  REQUIRE(scanner.Scan().has_value());

  CHECK_FALSE(env.games.Find("portal").has_value());
  const auto adopted = env.games.Find("steam-400");
  REQUIRE(adopted.has_value());
  CHECK(adopted->name == "My Portal");
  CHECK(adopted->tags == std::vector<std::string>{"Puzzle"});
  CHECK(adopted->play_seconds == 600);
  CHECK(env.games.Sessions("steam-400", 10).size() == 1);
  CHECK(env.games.Sessions("portal", 10).empty());
  CHECK(env.games.All().size() == 1);
}
