#include <doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>

#include "api/EventBus.h"
#include "api/Routes.h"
#include "api/Services.h"
#include "config/Config.h"
#include "epic/EpicImporter.h"
#include "epic/Legendary.h"
#include "epic/Playtime.h"
#include "library/Catalog.h"
#include "library/SourceRegistry.h"
#include "library/StoreProgress.h"
#include "store/GameStore.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"
#include "support/WebServer.h"

using namespace mira;
namespace fs = std::filesystem;

namespace {

// A stand-in for the real `legendary`, pointed at by epic.legendary_bin.
// Deliberately a real executable rather than a mocked subprocess layer: the
// bugs this file exists to pin down were all in how legendary's *actual*
// output gets read, so the test has to go through a real fork/exec/pipe the
// same way RunAndWait does.
//
// `status_body`/`installed_body`/`list_body` are what it prints on stdout
// for each subcommand; `stderr_noise` is written to stderr first, which is
// the part that matters -- see the noise tests below.
// `install` prints a download progress line and from then on lists
// `after_install_body` as installed, the way a real install changes it.
void WriteFakeLegendary(const fs::path& path, const std::string& stderr_noise,
                        const std::string& status_body, const std::string& installed_body,
                        const std::string& list_body,
                        const std::string& after_install_body = "[]") {
  fs::create_directories(path.parent_path());
  // Written aside and renamed, so a run still going never sees a half-written script.
  const fs::path staged = path.string() + ".new";
  std::ofstream out(staged);
  out << "#!/bin/sh\n"
      // %b, not %s: stderr_noise carries literal "\n" escapes that need
      // interpreting into real newlines for the line-based JSON scan
      // (ParseJsonTail) to see genuinely separate lines, the same as
      // legendary's own multi-line log output does.
      << "printf '%b' \"" << stderr_noise << "\" >&2\n"
      << "case \"$1\" in\n"
      << "  status) printf '%s\\n' '" << status_body << "' ;;\n"
      << "  list-installed) if [ -f \"$0.installed\" ]; then cat \"$0.installed\";"
      << " else printf '%s\\n' '" << installed_body << "'; fi ;;\n"
      << "  install)\n"
      << "    printf '%s\\n' \"$*\" > \"$0.args\"\n"
      << "    printf '%s\\n' '[DLManager] INFO: = Progress: 50.00% (1/2), ETA: 00:00:30' >&2\n"
      << "    printf '%s\\n' '" << after_install_body << "' > \"$0.installed\" ;;\n"
      << "  list) printf '%s\\n' '" << list_body << "' ;;\n"
      << "  --version) printf 'legendary version \"0.20.34\"\\n' ;;\n"
      << "esac\n"
      << "exit 0\n";
  out.close();
  fs::permissions(staged, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec);
  fs::rename(staged, path);

  // The saved session epic::Status reads, matching what `status` reports.
  const fs::path user = epic::LegendaryConfigDir() / "user.json";
  const std::string account = nlohmann::json::parse(status_body).value("account", "");
  if (account == "<not logged in>") {
    fs::remove(user);
  } else {
    fs::create_directories(user.parent_path());
    std::ofstream(user) << nlohmann::json{{"displayName", account},
                                          {"refresh_expires_at", "2999-01-01T00:00:00.000Z"}};
  }
}

constexpr const char* kLoggedIn =
    R"({"account": "Tester", "games_available": 2, "games_installed": 1})";
constexpr const char* kLoggedOut =
    R"({"account": "<not logged in>", "games_available": 0, "games_installed": 0})";

// Real legendary log lines, tags and all -- "[Core]" starts with a literal
// '[' that a naive "find the first bracket" JSON scan mistakes for the
// opening of a top-level array.
constexpr const char* kNoise =
    "[Core] INFO: Trying to re-use existing login session...\\n[cli] INFO: Getting game list...\\n";

struct Fixture : test::TestEnv {
  explicit Fixture(const char* name) : TestEnv(name) {}

  void UseFakeLegendary(const std::string& noise, const std::string& status_body,
                        const std::string& installed_body = "[]",
                        const std::string& list_body = "[]") {
    const fs::path bin = dir / "legendary";
    WriteFakeLegendary(bin, noise, status_body, installed_body, list_body);
    REQUIRE(config.Set("epic.legendary_bin", bin.string()));
  }
};

}  // namespace

TEST_CASE("Legendary is found, read for its saved session, and imported from and cataloged") {
  Fixture fixture("epic-tool");
  fixture.UseFakeLegendary("", kLoggedOut);

  const runner::ToolStatus tool = epic::DetectLegendary(fixture.config);
  CHECK(tool.installed);
  CHECK(tool.source == "override");
  CHECK(tool.path == (fixture.dir / "legendary").string());

  runner::AuthStatus status = epic::Status(fixture.config);
  REQUIRE(status.tool.installed);
  CHECK_FALSE(status.authenticated);
  CHECK(status.account.empty());

  const Result<void> login = epic::Login(fixture.config, R"({"redirectUrl": "https://example"})");
  REQUIRE_FALSE(login);
  CHECK(login.error().code == "invalid_code");

  // `list` has two titles, only one of them installed: both are cataloged, but only the
  // installed one is imported.
  fixture.UseFakeLegendary(
      kNoise, kLoggedIn,
      R"([{"app_name": "abc", "title": "A Game", "install_path": "/tmp/mira-tests/agame", "executable": "A.exe"}])",
      R"([{"app_name": "abc", "app_title": "A Game"}, {"app_name": "xyz", "app_title": "Not Installed"}])");
  status = epic::Status(fixture.config);
  CHECK(status.authenticated);
  CHECK(status.account == "Tester");

  // Past its refresh token's expiry legendary can't sign in without a new code.
  std::ofstream(epic::LegendaryConfigDir() / "user.json")
      << R"({"displayName": "Tester", "refresh_expires_at": "2020-01-01T00:00:00.000Z"})";
  CHECK_FALSE(epic::Status(fixture.config).authenticated);

  std::filesystem::create_directories(
      "/tmp/mira-tests/agame");  // an entry without its folder is skipped
  epic::EpicImporter importer(fixture.config, fixture.games, fixture.events);
  const Result<library::ImportSummary> summary = importer.Import();
  REQUIRE(summary);
  CHECK(summary->added == 1);
  CHECK(summary->updated == 0);

  const auto game = fixture.games.Find("epic-abc");
  REQUIRE(game);
  CHECK(game->name == "A Game");
  CHECK(game->source == "epic");
  CHECK(game->source_ref == "abc");  // the handle install/update/metadata all key off
  CHECK(game->exe_path == "A.exe");
  CHECK(game->platform == model::Platform::Windows);
  // Legendary makes no prefix of its own, so the importer has to name one
  // before provisioning -- the empty data_dir here is what broke a real
  // install with "game has no data_dir set".
  CHECK(game->data_dir == (fixture.dir / "prefixes" / "a-game").string());

  // Again, nothing is added twice.
  const Result<library::ImportSummary> second = importer.Import();
  REQUIRE(second);
  CHECK(second->added == 0);
  CHECK(second->updated == 0);  // nothing new
  CHECK(fixture.games.All().size() == 1);
  CHECK_FALSE(fixture.games.Find("epic-xyz"));

  const Result<std::vector<library::CatalogEntry>> entries =
      library::FindSource("epic")->Catalog(fixture.config, fixture.games);
  REQUIRE(entries);
  REQUIRE(entries->size() == 2);

  const auto installed = std::ranges::find(*entries, "abc", &library::CatalogEntry::ref);
  const auto owned_only = std::ranges::find(*entries, "xyz", &library::CatalogEntry::ref);
  REQUIRE(installed != entries->end());
  REQUIRE(owned_only != entries->end());

  CHECK(owned_only->title == "Not Installed");
}

TEST_CASE("Playtime syncs with Epic both ways, counting each played second once") {
  Fixture fixture("epic-playtime-sync");
  fixture.UseFakeLegendary(
      kNoise, kLoggedIn,
      R"([{"app_name": "abc", "title": "A Game", "install_path": "/tmp/mira-tests/agame", "executable": "A.exe"}, )"
      R"({"app_name": "def", "title": "Another", "install_path": "/tmp/mira-tests/another", "executable": "B.exe"}])");
  for (const char* dir : {"/tmp/mira-tests/agame", "/tmp/mira-tests/another"})
    std::filesystem::create_directories(dir);
  std::ofstream(epic::LegendaryConfigDir() / "user.json")
      << R"({"displayName": "Tester", "refresh_expires_at": "2999-01-01T00:00:00.000Z",
             "expires_at": "2999-01-01T00:00:00.000Z", "access_token": "token",
             "account_id": "acct"})";

  // Epic's library service: totals per game, and sent pieces added to them as Epic does.
  std::mutex mutex;
  // "def" was never played through Epic, so Epic doesn't list it yet.
  std::map<std::string, std::int64_t> epic = {{"abc", 7200}};
  std::int64_t longest_piece = 0;
  int gets = 0;
  test::WebServer server;
  server.routes.Get(
      "/library/api/public/playtime/account/acct/all",
      [&](const httplib::Request& req, httplib::Response& res) {
        const std::lock_guard lock(mutex);
        ++gets;
        if (req.get_header_value("Authorization") != "Bearer token") return void(res.status = 401);
        nlohmann::json out = nlohmann::json::array();
        for (const auto& [app, total] : epic)
          out.push_back({{"accountId", "acct"}, {"artifactId", app}, {"totalTime", total}});
        res.set_content(out.dump(), "application/json");
      });
  std::int64_t other_account = 100;  // another account's total for "abc"
  server.routes.Get("/library/api/public/playtime/account/acct2/all", [&](const httplib::Request&,
                                                                          httplib::Response& res) {
    const std::lock_guard lock(mutex);
    res.set_content(
        nlohmann::json::array({{{"artifactId", "abc"}, {"totalTime", other_account}}}).dump(),
        "application/json");
  });
  server.routes.Put("/library/api/public/playtime/account/acct/bulk",
                    [&](const httplib::Request& req, httplib::Response& res) {
                      const std::lock_guard lock(mutex);
                      const nlohmann::json body = nlohmann::json::parse(req.body);
                      for (const nlohmann::json& piece : body["playtimeAddList"]) {
                        const auto seconds = [](const nlohmann::json& at) {
                          std::tm tm{};
                          strptime(at.get<std::string>().c_str(), "%Y-%m-%dT%H:%M:%S", &tm);
                          return static_cast<std::int64_t>(timegm(&tm));
                        };
                        const std::int64_t length =
                            seconds(piece["endTime"]) - seconds(piece["startTime"]);
                        longest_piece = std::max(longest_piece, length);
                        epic[piece["artifactId"]] += length;
                      }
                      res.status = 204;
                    });
  const std::string service_url = server.Start();
  const test::EnvVar endpoint("MIRA_EPIC_LIBRARY_URL", service_url.c_str());
  REQUIRE(fixture.config.Set("epic.sync_playtime", true));
  model::Game played;
  played.id = "epic-def";
  played.play_seconds = 600;  // Mira's own sessions
  REQUIRE(fixture.games.Upsert(played));
  const auto seconds = [&](const char* id) { return fixture.games.Find(id)->play_seconds; };

  // The first time, the higher of the two.
  epic::EpicImporter importer(fixture.config, fixture.games, fixture.events);
  REQUIRE(importer.Import());
  CHECK(seconds("epic-abc") == 7200);
  CHECK(seconds("epic-def") == 600);

  // Five minutes in the Epic Games Launcher are added.
  {
    const std::lock_guard lock(mutex);
    epic["def"] += 300;
  }
  REQUIRE(importer.Import());
  CHECK(seconds("epic-def") == 900);

  // A 150 s session in Mira goes to Epic in pieces of at most a minute, and isn't counted back.
  const std::int64_t later = model::NowSeconds() + 1;  // after the first import's second
  REQUIRE(fixture.games.FinishSession({.game_id = "epic-def",
                                       .started_at = later,
                                       .ended_at = later + 150,
                                       .duration_seconds = 150},
                                      [](model::Game& game) { game.play_seconds += 150; }));
  epic::SendPlaytime(fixture.config, fixture.games, "epic-def");
  {
    const std::lock_guard lock(mutex);
    CHECK(epic["def"] == 450);
    CHECK(longest_piece == 60);
  }
  REQUIRE(importer.Import());
  CHECK(seconds("epic-def") == 1050);
  // Sent once: the import's retry has nothing left to send.
  {
    const std::lock_guard lock(mutex);
    CHECK(epic["def"] == 450);
  }

  // A backlog of more than a hundred sessions goes over two sends, the oldest first, none lost.
  for (int i = 0; i < 101; ++i) {
    const std::int64_t at = later + 1000 + i * 10;
    REQUIRE(fixture.games.FinishSession(
        {.game_id = "epic-def", .started_at = at, .ended_at = at + 2, .duration_seconds = 2},
        [](model::Game& game) { game.play_seconds += 2; }));
  }
  epic::SendPlaytime(fixture.config, fixture.games, "epic-def");
  epic::SendPlaytime(fixture.config, fixture.games, "epic-def");
  {
    const std::lock_guard lock(mutex);
    CHECK(epic["def"] == 450 + 202);
  }
  REQUIRE(importer.Import());

  // A title Epic leaves out once keeps its baseline, so its total isn't added again on return.
  {
    const std::lock_guard lock(mutex);
    epic.erase("def");
  }
  REQUIRE(importer.Import());
  {
    const std::lock_guard lock(mutex);
    epic["def"] = 652;
  }
  REQUIRE(importer.Import());
  CHECK(seconds("epic-def") == 1252);

  // Another account's total isn't counted against this one's: it starts over.
  std::ofstream(epic::LegendaryConfigDir() / "user.json")
      << R"({"displayName": "Other", "refresh_expires_at": "2999-01-01T00:00:00.000Z",
             "expires_at": "2999-01-01T00:00:00.000Z", "access_token": "token",
             "account_id": "acct2"})";
  REQUIRE(importer.Import());
  CHECK(seconds("epic-abc") == 7200);
  {
    const std::lock_guard lock(mutex);
    other_account += 60;
  }
  REQUIRE(importer.Import());
  CHECK(seconds("epic-abc") == 7260);

  // Off, Epic isn't asked.
  REQUIRE(fixture.config.Set("epic.sync_playtime", false));
  const int asked = gets;
  REQUIRE(importer.Import());
  CHECK(gets == asked);
}

TEST_CASE("Epic's store through the API: sign-in, stored list, install, hiding and pausing") {
  const fs::path state = test::TempDir("epic-api");
  const fs::path game_dir = state / "Games" / "AGame";
  test::Touch(game_dir / "A.exe");
  test::LiveServer server(state);
  const std::string game_entry = R"({"app_name": "abc", "title": "A Game", "install_path": ")" +
                                 game_dir.string() + R"(", "executable": "A.exe"})";
  const auto fake = [&](const std::string& status, const std::string& list) {
    WriteFakeLegendary(state / "legendary", kNoise, status, "[]", list, "[" + game_entry + "]");
  };
  const std::string abc = R"({"app_name": "abc", "app_title": "A Game"})";
  const std::string xyz = R"({"app_name": "xyz", "app_title": "Another"})";
  httplib::Client client = server.Client();
  REQUIRE(server.MutableConfig().Set("epic.legendary_bin", (state / "legendary").string()));

  // The count of each event type already dealt with: waits for the next one.
  std::map<std::string, size_t> seen;
  const auto await = [&](const std::string& type) {
    std::optional<model::Event> latest;
    test::WaitUntil([&] {
      size_t count = 0;
      std::optional<model::Event> last;
      for (const model::Event& event : server.events().Since(0)) {
        if (event.type != type) continue;
        ++count;
        last = event;
      }
      if (count <= seen[type]) return false;
      seen[type] = count;
      latest = last;
      return true;
    });
    return latest;
  };
  const auto library = [&](const std::string& query = "") {
    auto res = client.Get("/v1/library?source=epic" + query);
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
    return nlohmann::json::parse(res->body);
  };
  const auto titles = [&](const std::string& query = "") {
    std::vector<std::string> out;
    for (const auto& entry : library(query)) out.push_back(entry["title"]);
    return out;
  };
  const auto entry = [&](const std::string& ref) {
    for (const auto& item : library()) {
      if (item["ref"] == ref) return item;
    }
    FAIL("no title " << ref);
    return nlohmann::json();
  };
  const auto last_event = [&] {
    const auto events = server.events().Since(0);
    return events.empty() ? std::int64_t{0} : events.back().id;
  };
  // The first re-check of epic finished after event `after`, and whether it changed the list.
  const auto checked = [&](std::int64_t after) -> std::optional<bool> {
    std::optional<bool> changed;
    test::WaitUntil([&] {
      for (const auto& event : server.events().Since(after)) {
        if (event.type == "library.catalog_checked" && event.payload["source"] == "epic") {
          changed = event.payload["changed"].get<bool>();
          return true;
        }
      }
      return false;
    });
    return changed;
  };
  const auto install = [&](const std::string& ref) {
    const nlohmann::json body = {{"source", "epic"}, {"ref", ref}};
    return client.Post("/v1/library/install", body.dump(), "application/json");
  };

  // Signed out, an install fails with a way to sign in.
  WriteFakeLegendary(state / "legendary", "", kLoggedOut, "[]", "[]");
  auto refused = install("abc");
  REQUIRE(refused != nullptr);
  const auto failed = await("library.install.failed");
  REQUIRE(failed);
  CHECK(failed->payload["ref"] == "abc");
  CHECK(failed->payload["code"] == "not_authenticated");
  CHECK(failed->payload["fix"]["kind"] == "source");
  CHECK(failed->payload["fix"]["target"] == "epic");
  CHECK(std::ranges::none_of(server.events().Since(0), [](const model::Event& event) {
    return event.type == "library.install.finished";
  }));

  // The listing answers from the stored list and re-checks the store behind it. Never listed:
  // asked at once.
  fake(kLoggedIn, "[" + abc + "]");
  CHECK(titles() == std::vector<std::string>{"A Game"});

  fake(kLoggedIn, "[" + abc + ", " + xyz + "]");
  std::int64_t before = last_event();
  CHECK(titles() == std::vector<std::string>{"A Game"});
  CHECK(checked(before) == true);
  before = last_event();
  CHECK(titles() == std::vector<std::string>{"A Game", "Another"});
  CHECK(checked(before) == false);

  // Steam's reviews of a title come with it, as a share of positive ones.
  REQUIRE(server.games().Metadata().Write("epic-xyz", {{"steam_reviews",
                                                        {{"score_description", "Very Positive"},
                                                         {"total_positive", 87},
                                                         {"total_negative", 13},
                                                         {"total_reviews", 100}}}}));
  before = last_event();
  const auto reviewed = library();
  REQUIRE(reviewed.size() == 2);
  CHECK_FALSE(reviewed[0].contains("steam_reviews"));
  CHECK(reviewed[1]["steam_reviews"] == nlohmann::json{{"score_description", "Very Positive"},
                                                       {"percent_positive", 87},
                                                       {"total_reviews", 100}});
  REQUIRE(checked(before).has_value());

  // `fresh` asks now.
  fake(kLoggedIn, "[]");
  CHECK(titles("&fresh=1").empty());
  fake(kLoggedIn, "[" + abc + ", " + xyz + "]");
  CHECK(titles("&fresh=1") == std::vector<std::string>{"A Game", "Another"});

  // Hide a title before it's installed.
  const auto set_hidden = [&](const nlohmann::json& refs, bool hide) {
    const nlohmann::json body = {{"source", "epic"}, {"refs", refs}, {"hidden", hide}};
    auto res = client.Post("/v1/library/hidden", body.dump(), "application/json");
    REQUIRE(res != nullptr);
    return res->status;
  };
  const auto hidden = [&](const std::string& ref) { return entry(ref)["hidden"].get<bool>(); };
  const auto tagged = [&] {
    const auto game = server.games().Find("epic-abc");
    REQUIRE(game);
    return std::ranges::contains(game->tags, std::string("hidden"));
  };
  CHECK_FALSE(entry("abc")["installed"].get<bool>());
  CHECK_FALSE(hidden("abc"));
  CHECK(set_hidden({"abc"}, true) == 200);
  CHECK(hidden("abc"));
  CHECK_FALSE(hidden("xyz"));
  CHECK(await("library.hidden_changed"));

  // Installing reports progress and tracks the game, which comes out hidden.
  auto started = install("abc");
  REQUIRE(started != nullptr);
  CHECK(started->status == 202);
  REQUIRE(await("library.install.finished"));
  const auto progress = await("library.install.progress");
  REQUIRE(progress);
  CHECK(progress->payload["progress"] == doctest::Approx(0.5));
  CHECK(progress->payload["eta"] == 30);
  const auto game = server.games().Find("epic-abc");
  REQUIRE(game);
  CHECK(game->install_path == game_dir.string());
  CHECK(entry("abc")["installed"].get<bool>());
  CHECK(entry("abc")["game_id"] == "epic-abc");
  // Into Mira's Epic folder, not legendary's own default.
  std::ifstream args_file(state / "legendary.args");
  std::string args;
  std::getline(args_file, args);
  CHECK(args.find("--base-path " + server.config().GetPath("epic.install_root").string()) !=
        std::string::npos);
  CHECK(tagged());
  CHECK(hidden("abc"));
  auto bad = install("../x");
  REQUIRE(bad != nullptr);
  CHECK(bad->status == 400);

  // While installed, the game's tag is what changes.
  CHECK(set_hidden({"abc"}, false) == 200);
  CHECK_FALSE(tagged());
  CHECK_FALSE(hidden("abc"));
  CHECK(set_hidden({"abc"}, true) == 200);
  CHECK(tagged());

  // Removing the hidden game leaves its title hidden.
  auto removed = client.Delete("/v1/games/epic-abc");
  REQUIRE(removed != nullptr);
  REQUIRE(removed->status == 200);
  CHECK(hidden("abc"));
  CHECK(set_hidden({"abc"}, false) == 200);
  CHECK_FALSE(hidden("abc"));
  CHECK(set_hidden({"../x"}, true) == 400);
  CHECK(set_hidden({"abc"}, true) == 200);
  const nlohmann::json no_flag = {{"source", "epic"}, {"refs", {"abc"}}};
  CHECK(client.Post("/v1/library/hidden", no_flag.dump(), "application/json")->status == 400);

  // Pausing an install stops legendary gracefully, and installing again resumes it. The first
  // install stalls until stopped and notes the SIGTERM; the second one finishes.
  const fs::path slow = state / "legendary-slow";
  std::ofstream(slow)
      << "#!/bin/sh\n"
      << "if [ \"$1\" = install ] && [ ! -f \"$0.started\" ]; then\n"
      << "  touch \"$0.started\"\n"
      << "  trap 'touch \"$0.term\"; exit 1' TERM\n"
      << "  printf '%s\\n' '[DLManager] INFO: = Progress: 10.00% (1/10), ETA: 00:01:30' >&2\n"
      << "  sleep 30 & wait\n"
      << "fi\n"
      << "exec \"" << (state / "legendary").string() << "\" \"$@\"\n";
  fs::permissions(slow, fs::perms::owner_all);
  REQUIRE(server.MutableConfig().Set("epic.legendary_bin", slow.string()));
  const std::string body = nlohmann::json{{"source", "epic"}, {"ref", "abc"}}.dump();

  REQUIRE(client.Post("/v1/library/install", body, "application/json")->status == 202);
  REQUIRE(await("library.install.progress"));
  auto paused = client.Post("/v1/library/install/pause", body, "application/json");
  REQUIRE(paused != nullptr);
  CHECK(paused->status == 200);
  REQUIRE(await("library.install.paused"));
  CHECK(fs::exists(state / "legendary-slow.term"));
  CHECK(nlohmann::json::parse(client.Get("/v1/library/install/paused")->body).size() == 1);
  CHECK(client.Post("/v1/library/install/pause", body, "application/json")->status == 409);

  REQUIRE(client.Post("/v1/library/install", body, "application/json")->status == 202);
  REQUIRE(await("library.install.finished"));
  CHECK(server.games().Find("epic-abc"));
  CHECK(nlohmann::json::parse(client.Get("/v1/library/install/paused")->body).empty());
}

TEST_CASE("A store install cut short by mirad's end is taken up again at its next start") {
  test::TestEnv env("epic-resume");
  const fs::path game_dir = env.dir / "Games" / "AGame";
  test::Touch(game_dir / "A.exe");
  WriteFakeLegendary(env.dir / "legendary", kNoise, kLoggedIn, "[]", "[]",
                     R"([{"app_name": "abc", "title": "A Game", "install_path": ")" +
                         game_dir.string() + R"(", "executable": "A.exe"}])");
  // Stalls the first time it installs.
  const fs::path slow = env.dir / "legendary-slow";
  std::ofstream(slow) << "#!/bin/sh\n"
                      << "if [ \"$1\" = install ] && [ ! -f \"$0.started\" ]; then\n"
                      << "  touch \"$0.started\"\n  sleep 30 & wait\nfi\n"
                      << "exec \"" << (env.dir / "legendary").string() << "\" \"$@\"\n";
  fs::permissions(slow, fs::perms::owner_all);
  REQUIRE(env.config.Set("epic.legendary_bin", slow.string()));
  {
    api::Services services(env.config, env.games, env.events);
    httplib::Response res;
    api::StartLibraryInstall(services, httplib::Request{}, res, *library::FindSource("epic"),
                             "epic", "abc", /*is_update=*/false);
    CHECK(res.status == 202);
    REQUIRE(test::WaitUntil([&] { return fs::exists(slow.string() + ".started"); }));
  }
  CHECK_FALSE(env.games.Contains("epic-abc"));
  {
    api::Services services(env.config, env.games, env.events);
    REQUIRE(services.store_installs.Unfinished().size() == 1);
    api::ResumeStoreInstalls(services);
    REQUIRE(test::WaitForEvent(env.events, "library.install.finished"));
    CHECK(env.games.Contains("epic-abc"));
    CHECK(services.store_installs.Unfinished().empty());
  }

  // One that was under way each time mirad went down waits for the user instead.
  REQUIRE(env.games.SetSecret("installs.paused", nlohmann::json{{"epic-abc",
                                                                 {{"source", "epic"},
                                                                  {"ref", "abc"},
                                                                  {"update", false},
                                                                  {"running", true},
                                                                  {"tries", 2}}}}
                                                     .dump()));
  api::Services services(env.config, env.games, env.events);
  api::ResumeStoreInstalls(services);
  CHECK(services.store_installs.IsPaused("epic-abc"));
  CHECK(services.jobs.RunningCount() == 0);
}

TEST_CASE("ParseProgressLine reads legendary and gogdl download lines") {
  library::DownloadProgress progress;
  CHECK(library::ParseProgressLine(
      "[DLManager] INFO: = Progress: 42.50% (425/1000), Running for 00:01:00, ETA: 00:02:05",
      progress));
  CHECK(progress.fraction == doctest::Approx(0.425));
  CHECK(progress.eta_seconds == 125);
  CHECK_FALSE(
      library::ParseProgressLine("[DLManager] INFO:  + Download\t- 12.50 MiB/s (raw)", progress));
  CHECK(progress.bytes_per_second == doctest::Approx(12.5 * 1024 * 1024));
  CHECK(library::ParseProgressLine("= Progress: 7.00 70/1000, Running for: 00:00:10, ETA: 00:02:10",
                                   progress));
  CHECK(progress.fraction == doctest::Approx(0.07));

  // The download's size and how much of it has come.
  CHECK(progress.total_bytes == -1);
  library::ParseProgressLine("[cli] INFO: Download size: 812.50 MiB (Compression savings: 41.2%)",
                             progress);
  CHECK(progress.total_bytes == static_cast<std::int64_t>(812.5 * 1024 * 1024));
  CHECK(library::ParseProgressLine(
      "[DLManager] INFO:  - Downloaded: 98.25 MiB, Written: 120.00 MiB", progress));
  CHECK(progress.downloaded_bytes == static_cast<std::int64_t>(98.25 * 1024 * 1024));

  // A line with both, and a Progress line without an ETA drops the old one.
  CHECK(library::ParseProgressLine("Progress: 50.00%, Downloaded: 1.00 MiB", progress));
  CHECK(progress.fraction == doctest::Approx(0.5));
  CHECK(progress.eta_seconds == -1);
}
