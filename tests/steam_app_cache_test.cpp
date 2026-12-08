#include <doctest.h>
#include <sqlite3.h>

#include <chrono>
#include <cstdint>
#include <format>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "core/Files.h"
#include "steam/AppCache.h"
#include "steam/QuietInstall.h"
#include "steam/SteamSession.h"
#include "support/TestEnv.h"

using namespace mira;
namespace fs = std::filesystem;

namespace {

std::string Le(std::uint64_t value, int width) {
  std::string bytes;
  for (int i = 0; i < width; ++i) bytes += char((value >> (8 * i)) & 0xff);
  return bytes;
}

// A type byte and a NUL-terminated name.
std::string Key(char type, const std::string& name) {
  return std::string(1, type) + name + std::string(1, '\0');
}

std::string TextField(const std::string& name, const std::string& text) {
  return Key('\x01', name) + text + std::string(1, '\0');
}

std::string IntField(const std::string& name, std::uint64_t value) {
  return Key('\x02', name) + Le(value, 4);
}

const std::string kEnd(1, '\x08');

}  // namespace

TEST_CASE("Owned games come from Steam's app cache when there's no Web API key") {
  // Each KeyValues block ends with one more end byte, as in Steam's files.
  // Package 0 is Steam's default and owns nothing; package 5 owns apps 20 and 30.
  std::string packages = Le(0x06565528, 4) + Le(1, 4);
  auto package = [&](std::uint64_t id, const std::string& body) {
    packages += Le(id, 4) + std::string(24, '\0') + Le(0, 8) + body + kEnd;
  };
  package(0, Key('\0', "0") + Key('\0', "appids") + IntField("0", 10) + kEnd + kEnd);
  package(5, Key('\0', "5") + Key('\0', "appids") + IntField("0", 20) + IntField("1", 30) + kEnd +
                 kEnd);
  packages += Le(0xFFFFFFFF, 4);

  std::string apps = Le(0x07564428, 4) + Le(1, 4);
  auto app = [&](std::uint64_t id, const std::string& type, const std::string& name) {
    const std::string body = Key('\0', "appinfo") + Key('\0', "common") + TextField("name", name) +
                             TextField("type", type) + kEnd + kEnd + kEnd;
    apps += Le(id, 4) + Le(60 + body.size(), 4) + std::string(60, '\0') + body;
  };
  app(10, "game", "Free");
  app(20, "Game", "Owned");
  app(30, "Tool", "Tool");
  apps += Le(0, 4);

  const fs::path root = test::TempDir("steam-app-cache");
  test::Touch(root / "appcache" / "packageinfo.vdf", packages);
  test::Touch(root / "appcache" / "appinfo.vdf", apps);

  const auto owned = steam::OwnedFromAppCache(root);
  REQUIRE(owned.size() == 1);
  CHECK(owned[0].appid == "20");
  CHECK(owned[0].name == "Owned");
}

namespace {

// appinfo.vdf (v28, inline keys) holding these apps' KeyValues bodies.
void WriteAppInfo(const fs::path& root, const std::vector<std::pair<int, std::string>>& apps) {
  std::string data = Le(0x07564428, 4) + Le(1, 4);
  for (const auto& [id, inner] : apps) {
    const std::string body = Key('\0', "appinfo") + inner + kEnd + kEnd;
    data += Le(id, 4) + Le(60 + body.size(), 4) + std::string(60, '\0') + body;
  }
  data += Le(0, 4);
  test::Touch(root / "appcache" / "appinfo.vdf", data);
}

std::string Common(const std::string& name, const std::string& sort_as = {}) {
  return Key('\0', "common") + TextField("name", name) + TextField("type", "game") +
         (sort_as.empty() ? std::string() : TextField("sortas", sort_as)) + kEnd;
}

// A depot with its config fields and its public manifest's size (as text, like Steam writes
// sizes past 2 GiB) and download (as a number).
std::string Depot(const std::string& id, const std::string& config, const std::string& size,
                  std::uint64_t download, const std::string& extra = {}) {
  return Key('\0', id) + Key('\0', "config") + config + kEnd + Key('\0', "manifests") +
         Key('\0', "public") + TextField("size", size) + IntField("download", download) + kEnd +
         kEnd + extra + kEnd;
}

}  // namespace

TEST_CASE("Steam's owned games come in its library's order") {
  std::string packages = Le(0x06565528, 4) + Le(1, 4);
  packages += Le(5, 4) + std::string(24, '\0') + Le(0, 8) + Key('\0', "5") + Key('\0', "appids") +
              IntField("0", 1) + IntField("1", 2) + IntField("2", 3) + IntField("3", 4) + kEnd +
              kEnd + kEnd;
  packages += Le(0xFFFFFFFF, 4);
  const fs::path root = test::TempDir("steam-app-order");
  test::Touch(root / "appcache" / "packageinfo.vdf", packages);
  WriteAppInfo(root, {{1, Common("Hollow Knight")},
                      {2, Common("celeste")},
                      {3, Common("Balatro")},
                      {4, Common("The Binding of Isaac", "Binding of Isaac")}});

  std::vector<std::string> names;
  for (const steam::OwnedGame& game : steam::OwnedFromAppCache(root)) names.push_back(game.name);
  CHECK(names ==
        std::vector<std::string>{"Balatro", "The Binding of Isaac", "celeste", "Hollow Knight"});

  // The Web API's list, by appid, gets the same order.
  std::vector<steam::OwnedGame> listed = {{"1", "Hollow Knight"}, {"4", "The Binding of Isaac"}};
  steam::SortLikeSteam(listed, root);
  CHECK(listed[0].name == "The Binding of Isaac");
}

TEST_CASE("A Steam title's size comes from the depots Steam would install") {
  const fs::path root = test::TempDir("steam-app-size");
  const std::string linux_game =
      Key('\0', "depots") + TextField("baselanguages", "english") +
      Depot("101", TextField("oslist", "windows"), "5000000000", 1000) +
      Depot("102", TextField("oslist", "linux"), "6000000000", 2000) +
      Depot("103", "", "10", 5) +  // every platform's
      Depot("104", TextField("oslist", "linux") + TextField("language", "german"), "999", 999) +
      Depot("105", TextField("oslist", "linux"), "777", 777,
            IntField("sharedinstall", 1) + IntField("depotfromapp", 228980)) +
      Depot("106", "", "555", 555, IntField("dlcappid", 107)) +  // DLC not owned
      Depot("107", TextField("oslist", "linux"), "1000", 1, IntField("dlcappid", 108)) + kEnd;
  // The account owns DLC 108.
  test::Touch(root / "appcache" / "packageinfo.vdf",
              Le(0x06565528, 4) + Le(1, 4) + Le(5, 4) + std::string(24, '\0') + Le(0, 8) +
                  Key('\0', "5") + Key('\0', "appids") + IntField("0", 108) + kEnd + kEnd + kEnd +
                  Le(0xFFFFFFFF, 4));
  const std::string windows_game =
      Key('\0', "depots") +
      Depot("201", TextField("oslist", "windows") + IntField("osarch", 32), "100", 50) +
      Depot("202", TextField("oslist", "windows") + IntField("osarch", 64), "200", 80) + kEnd;
  WriteAppInfo(root, {{100, Common("Hollow Knight") + linux_game},
                      {200, Common("Satisfactory") + windows_game},
                      {300, Common("Balatro")}});

  const auto linux_size = steam::AppSizeFromAppCache(root, "100");
  REQUIRE(linux_size.has_value());
  CHECK(linux_size->install_bytes == 6000001010);
  CHECK(linux_size->download_bytes == 2006);

  const auto windows_size = steam::AppSizeFromAppCache(root, "200");
  REQUIRE(windows_size.has_value());
  CHECK(windows_size->install_bytes == 200);
  CHECK(windows_size->download_bytes == 80);

  CHECK_FALSE(steam::AppSizeFromAppCache(root, "300").has_value());
  CHECK_FALSE(steam::AppSizeFromAppCache(root, "400").has_value());
}

TEST_CASE("A Steam game installs without Steam's dialog when that's sure, else through it") {
  test::TestEnv env("steam-quiet-install");
  const test::EnvVar home("HOME", env.dir.c_str());  // never the real Steam's pid file
  const test::EnvVar display("DISPLAY", nullptr);    // nor its windows
  const test::EnvVar runtime("XDG_RUNTIME_DIR", env.dir.c_str());  // nor its restart note
  const fs::path root = env.dir / "steam";
  // It signs in again by itself after a restart.
  test::Touch(root / "config" / "loginusers.vdf",
              "\"users\"\n{\n\"1\"\n{\n\"RememberPassword\" \"1\"\n}\n}\n");
  fs::create_directories(root / "steamapps");
  test::Touch(root / "appcache" / "packageinfo.vdf",
              Le(0x06565528, 4) + Le(1, 4) + Le(5, 4) + std::string(24, '\0') + Le(0, 8) +
                  Key('\0', "5") + Key('\0', "appids") + IntField("0", 20) + kEnd + kEnd + kEnd +
                  Le(0xFFFFFFFF, 4));
  const auto with_folder = [](const std::string& name) {
    return Common(name) + Key('\0', "config") + TextField("installdir", name + " Game") + kEnd;
  };
  WriteAppInfo(root, {{20, with_folder("Owned")}, {30, with_folder("Other")}});
  // Steam: logs what it's asked, and once started downloads the game, rewriting its manifest as it
  // goes, as Steam does (what Mira wrote is kept aside to check).
  const fs::path log = env.dir / "steam.log";
  const fs::path manifest = root / "steamapps" / "appmanifest_20.acf";
  const fs::path seen = env.dir / "seen.acf";
  // Steam runs, with an option (600): it's asked to close, and started again with it.
  const fs::path pid_file = env.dir / ".steam" / "steam.pid";
  const test::SteamStandIn running(env.dir);
  test::Touch(pid_file, std::to_string(running.pid()));
  test::Touch(env.dir / "bin" / "steam",
              "#!/bin/sh\necho \"$@\" >> '" + log.string() + "'\n" +
                  "[ \"$1\" = -shutdown ] && kill $(cat '" + pid_file.string() + "') && exit 0\n" +
                  "[ \"$1\" = 600 ] || exit 0\n" + "cp '" + manifest.string() + "' '" +
                  seen.string() + "'\n" +
                  "printf '\"AppState\"\\n{\\n\"appid\" \"20\"\\n\"StateFlags\" \"4\"\\n"
                  "\"BytesDownloaded\" \"10\"\\n\"BytesToDownload\" \"10\"\\n}\\n' > '" +
                  manifest.string() + "'\n",
              true);
  const test::PathPrepend path(env.dir / "bin");
  const auto logged = [&](const std::string& text) {
    return test::WaitUntil([&] {
      const auto content = files::ReadFile(log);
      return content && content->find(text) != std::string::npos;
    });
  };

  // Followed until Steam has it installed.
  const auto quiet = steam::InstallWithoutDialog(env.config, "20", {}, [](auto, auto) {});
  REQUIRE(quiet.has_value());
  CHECK(*quiet == "quiet");
  CHECK(logged("-shutdown"));
  CHECK(logged("\n600\n"));
  const std::string written = files::ReadFile(seen).value_or("");
  CHECK(written.find("\"StateFlags\"\t\t\"1026\"") != std::string::npos);
  CHECK(written.find("\"installdir\"\t\t\"Owned Game\"") != std::string::npos);

  // Not the account's, or already Steam's: its own dialog, and no manifest of Mira's.
  CHECK(steam::InstallWithoutDialog(env.config, "30").value_or("") == "dialog");
  CHECK(logged("steam://install/30"));
  CHECK_FALSE(fs::exists(root / "steamapps" / "appmanifest_30.acf"));
  CHECK(steam::InstallWithoutDialog(env.config, "20").value_or("") == "dialog");
  CHECK(logged("steam://install/20"));
}

TEST_CASE("The page Steam showed last is found in its browser's history, as a steam:// URL") {
  test::TestEnv env("steam-last-page");
  const fs::path root = env.dir / "steam";
  const fs::path history = root / "config" / "htmlcache" / "Default" / "History";
  fs::create_directories(history.parent_path());
  sqlite3* db = nullptr;
  REQUIRE(sqlite3_open(history.c_str(), &db) == SQLITE_OK);
  // Chromium's times: microseconds since 1601. The session started at 1000 s past 1970.
  const auto at = [](std::int64_t unix_seconds) {
    return std::to_string((unix_seconds + 11644473600LL) * 1000000LL);
  };
  const auto visits = [&](const std::vector<std::pair<std::string, std::int64_t>>& rows) {
    std::string sql =
        "DROP TABLE IF EXISTS urls; DROP TABLE IF EXISTS visits;"
        "CREATE TABLE urls(id INTEGER PRIMARY KEY, url TEXT);"
        "CREATE TABLE visits(id INTEGER PRIMARY KEY, url INTEGER, visit_time INTEGER);";
    for (size_t i = 0; i < rows.size(); ++i) {
      sql += std::format(
          "INSERT INTO urls VALUES({0}, '{1}'); INSERT INTO visits VALUES({0}, {0}, {2});", i + 1,
          rows[i].first, at(rows[i].second));
    }
    REQUIRE(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
  };
  const auto since = std::chrono::clock_cast<std::chrono::file_clock>(
      std::chrono::sys_seconds(std::chrono::seconds(1000)));
  const std::string library = "data:text/html,%3Cbody%3E%3C!--tracking:ab12cd:/library/app/";

  // A store page, past Steam's own frame loaded after it.
  visits({{library + "70--%3E", 1100},
          {"https://store.steampowered.com/app/287980/Mini_Metro/", 1200},
          {"https://steamloopback.host/index.html", 1200}});
  CHECK(steam::LastPage(root, since) ==
        "steam://openurl/https://store.steampowered.com/app/287980/Mini_Metro/");
  // A game's library page.
  visits({{"https://store.steampowered.com/app/10/", 1100}, {library + "70--%3E", 1200}});
  CHECK(steam::LastPage(root, since) == "steam://nav/games/details/70");
  // Nothing before the session, nor a page that can't be opened again (nor one behind it).
  visits({{library + "70--%3E", 900}});
  CHECK(steam::LastPage(root, since).empty());
  visits({{library + "70--%3E", 1100}, {"https://store.steampowered.com/checkout/", 1200}});
  CHECK(steam::LastPage(root, since).empty());
  sqlite3_close(db);
}

TEST_CASE("Steam closed for an install when mirad stopped is started again as it was") {
  test::TestEnv env("steam-restart-recovery");
  const test::EnvVar home("HOME", env.dir.c_str());
  const test::EnvVar runtime("XDG_RUNTIME_DIR", env.dir.c_str());
  const test::EnvVar display("DISPLAY", nullptr);
  const fs::path log = env.dir / "steam.log";
  test::Touch(env.dir / "bin" / "steam", "#!/bin/sh\necho \"$@\" >> '" + log.string() + "'\n",
              true);
  const test::PathPrepend path(env.dir / "bin");
  // Mira's manifest, still as written, is taken back; Steam starts with its own options, in the
  // tray.
  const fs::path manifest = env.dir / "appmanifest_20.acf";
  test::Touch(manifest, "written");
  test::Touch(env.dir / "mira-steam-restart.json",
              R"({"args": ["-no-cef-sandbox"], "main": 1, "manifest": ")" + manifest.string() +
                  R"(", "written": "written"})");
  steam::RecoverSteamRestart(env.config);
  CHECK(test::WaitUntil(
      [&] { return files::ReadFile(log).value_or("") == "-no-cef-sandbox -silent\n"; }));
  CHECK_FALSE(fs::exists(manifest));
  CHECK_FALSE(fs::exists(env.dir / "mira-steam-restart.json"));
  // Once done, nothing more.
  steam::RecoverSteamRestart(env.config);
  CHECK(files::ReadFile(log).value_or("") == "-no-cef-sandbox -silent\n");
}

TEST_CASE("Steam signs in by itself as the AutoLogin account when none is marked most recent") {
  const fs::path root = test::TempDir("steam-login-users");
  fs::create_directories(root / "config");
  const auto users = [&root](const char* first_remembers) {
    std::ofstream(root / "config" / "loginusers.vdf") << (std::format(R"("users"
{{
  "1" {{ "RememberPassword" "{}" "AutoLogin" "1" "timestamp" "100" }}
  "2" {{ "RememberPassword" "0" "AutoLogin" "0" "timestamp" "200" }}
}})",
                                                                      first_remembers));
  };
  users("1");
  CHECK(steam::SignsInByItself(root));
  users("0");
  CHECK_FALSE(steam::SignsInByItself(root));
}
