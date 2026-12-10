#include <doctest.h>
#include <signal.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <json.hpp>
#include <sstream>

#include "library/Detector.h"
#include "runner/BrowserRunner.h"
#include "runner/Exec.h"
#include "runner/RunnerRegistry.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string Read(const fs::path& file) {
  std::ifstream in(file);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

json Record(httplib::Client& client, const std::string& id) {
  return json::parse(client.Get("/v1/games/" + id)->body);
}

// What the detector picks in `folder`: "<platform> <file>", or "" for nothing.
std::string Picked(const fs::path& folder) {
  const auto found = library::Detector({}).Detect(folder);
  if (found.candidates.empty()) return "";
  return std::string(model::ToString(found.candidates.front().kind)) + " " +
         found.candidates.front().rel_path;
}

}  // namespace

TEST_CASE(
    "Web games: a page that runs a game is found, but not a link, a document or a program's") {
  const fs::path dir = test::TempDir("web-detect");
  test::Touch(dir / "Celeste" / "Celeste.html",
              "<html><body><script>start()</script></body></html>");
  test::Touch(dir / "Celeste" / "img" / "cover.png");
  test::Touch(dir / "Hollow Knight" / "www" / "index.html",
              "<!doctype html><canvas id=game></canvas><script src=index.js></script>");
  CHECK(Picked(dir / "Celeste") == "web Celeste.html");
  CHECK(Picked(dir / "Hollow Knight") == "web www/index.html");

  // Pages beside a game that aren't it.
  test::Touch(
      dir / "Balatro" / "Visit our site.html",
      R"(<meta http-equiv="refresh" content="0; url=https://example.com"><script></script>)");
  test::Touch(dir / "Balatro" / "Play.html",
              "<script>window.location = 'https://store.example.com'</script>");
  test::Touch(dir / "Balatro" / "Game.html", R"(<a href="https://example.com">Our games</a>)");
  test::Touch(dir / "Balatro" / "README.html", "<script>highlight()</script>");
  test::Touch(dir / "Balatro" / "docs" / "index.html", "<script>search()</script>");
  test::Touch(dir / "Balatro" / "manual" / "deep" / "index.html", "<script>search()</script>");
  CHECK(Picked(dir / "Balatro") == "");

  // A program beside a game's own page (NW.js keeps it in www/) is what starts it.
  test::Touch(dir / "Satisfactory" / "Game.exe");
  test::Touch(dir / "Satisfactory" / "www" / "index.html", "<script>boot()</script>");
  CHECK(Picked(dir / "Satisfactory") == "windows Game.exe");
}

TEST_CASE(
    "Web games: a page makes a game a web game, a browser of its own opens it on one port and "
    "keeps saves, and no browser says to install one") {
  test::LiveServer server(test::TempDir("web"));
  const fs::path dir = server.config().File().parent_path();
  {  // A page picked for a game Mira found nothing to run in makes it a web game
    test::Touch(dir / "bin" / "chromium", "#!/bin/sh\n", /*executable=*/true);
    const test::PathPrepend path(dir / "bin");
    test::Touch(dir / "Balatro" / "play" / "start.html", "<script>start()</script>");
    model::Game game;
    game.id = "balatro";
    game.name = "Balatro";
    game.status = model::GameStatus::NotSetUp;
    game.last_error = "No executable found automatically. Set one manually.";
    game.install_path = (dir / "Balatro").string();
    game.data_dir = (dir / "prefixes" / "balatro").string();
    REQUIRE(server.games().Upsert(game).has_value());

    auto client = server.Client();
    REQUIRE(
        client.Patch("/v1/games/balatro", R"({"exe_path": "play/start.html"})", "application/json")
            ->status == 200);
    CHECK(Record(client, "balatro")["platform"] == "web");
    CHECK(test::WaitUntil([&] { return Record(client, "balatro")["status"] == "ready"; }));
    CHECK(Record(client, "balatro")["last_error"] == "");
  }
  if (test::Has(test::SystemdUserSession(), "systemd user session")) {
    // A browser of its own opens the served game, on one port, and keeps saves
    // Stands in for the browser found first: fetches its page as it was opened, and saves into its
    // profile.
    const fs::path browser = dir / "bin" / "helium-browser";
    test::Touch(browser,
                "#!/bin/sh\n"
                "for arg; do case \"$arg\" in --app=*) url=\"${arg#--app=}\";;"
                " --user-data-dir=*) profile=\"${arg#--user-data-dir=}\";; esac; done\n"
                "echo \"$url\" >> \"$0.urls\"\n"
                "curl -s -D \"$0.headers\" -o \"$0.page\" \"$url\"\n"
                "mkdir -p \"$profile/Default/Local Storage/leveldb\"\n"
                "echo saved > \"$profile/Default/Local Storage/leveldb/000003.log\"\n"
                "origin=$(echo \"$url\" | cut -d/ -f3 | tr : _)\n"
                "db=\"$profile/Default/IndexedDB\"\n"
                "mkdir -p \"$db/http_$origin.indexeddb.leveldb\" "
                "\"$db/chrome-extension_blocker_0.indexeddb.blob\"\n"
                "echo saved > \"$db/http_$origin.indexeddb.leveldb/000003.log\"\n"
                "echo filters > \"$db/chrome-extension_blocker_0.indexeddb.blob/1\"\n",
                /*executable=*/true);
    const test::PathPrepend path(dir / "bin");
    const fs::path game_dir = dir / "Celeste Classic";
    test::Touch(game_dir / "index.html", "<!doctype html><canvas></canvas><script></script>");

    auto client = server.Client();
    const auto added =
        client.Post("/v1/games/manual",
                    json{{"install_path", game_dir.string()}, {"exe_path", "index.html"}}.dump(),
                    "application/json");
    REQUIRE(added != nullptr);
    REQUIRE(added->status == 200);
    const std::string id = json::parse(added->body)["id"];
    CHECK(json::parse(added->body)["platform"] == "web");
    REQUIRE(test::WaitUntil([&] { return Record(client, id)["status"] == "ready"; }));
    const auto saved_files = [&] {
      int files = 0;
      const json saves = json::parse(client.Get("/v1/games/" + id + "/saves")->body);
      for (const json& location : saves["locations"]) files += location["files"].get<int>();
      return files;
    };
    CHECK(saved_files() == 0);  // nothing saved before it's played

    for (int run = 0; run < 2; ++run) {
      const auto launched = client.Post("/v1/games/" + id + "/launch");
      REQUIRE(launched != nullptr);
      REQUIRE(launched->status == 200);
      CHECK(test::WaitUntil([&] { return !Record(client, id)["running"].get<bool>(); }));
    }
    CHECK(Read(browser.string() + ".page") == "<!doctype html><canvas></canvas><script></script>");
    CHECK(Read(browser.string() + ".headers").find("Cross-Origin-Opener-Policy: same-origin") !=
          std::string::npos);
    // The page's address, which its saves are kept under, didn't change between launches.
    std::istringstream urls(Read(browser.string() + ".urls"));
    std::string first;
    std::string second;
    std::getline(urls, first);
    std::getline(urls, second);
    CHECK(first.starts_with("http://127.0.0.1:"));
    CHECK(first == second);
    // With that port taken, the game doesn't start somewhere its saves aren't.
    {
      const int port = std::stoi(first.substr(std::string_view("http://127.0.0.1:").size()));
      httplib::Server squatter;
      REQUIRE(squatter.bind_to_port("127.0.0.1", port));
      const auto refused = client.Post("/v1/games/" + id + "/launch");
      REQUIRE(refused != nullptr);
      CHECK(refused->status == 409);
      CHECK(json::parse(refused->body)["error"]["code"] == "web_port_busy");
    }

    const json saves = json::parse(client.Get("/v1/games/" + id + "/saves")->body);
    bool storage = false;
    for (const json& location : saves["locations"])
      storage = storage || (location["path"].get<std::string>().ends_with("Local Storage") &&
                            location["files"].get<int>() == 1);
    CHECK(storage);
    // Its Local Storage and IndexedDB, not what an extension keeps in the same profile.
    CHECK(saved_files() == 2);
  }
  {  // With no browser installed, the game says to install one
    fs::create_directories(dir / "empty-bin");
    const test::EnvVar path("PATH", (dir / "empty-bin").c_str());
    test::Touch(dir / "Celeste" / "Celeste.html", "<script>start()</script>");
    auto client = server.Client();
    const auto added = client.Post(
        "/v1/games/manual",
        json{{"install_path", (dir / "Celeste").string()}, {"exe_path", "Celeste.html"}}.dump(),
        "application/json");
    REQUIRE(added != nullptr);
    const std::string id = json::parse(added->body)["id"];
    REQUIRE(test::WaitUntil([&] { return Record(client, id)["status"] == "not_set_up"; }));

    const auto launched = client.Post("/v1/games/" + id + "/launch");
    REQUIRE(launched != nullptr);
    CHECK(launched->status == 409);
    // Where Mira can't check or install packages, it still says what's missing.
    CHECK(json::parse(launched->body)["error"]["message"].get<std::string>().find(
              "HTML games needs") != std::string::npos);
  }
}

TEST_CASE(
    "With only Firefox's family installed, a web game offers Chromium until Firefox is chosen") {
  test::TestEnv env("web-firefox-only");
  const fs::path bin = env.dir / "firefox-bin";
  test::Touch(bin / "firefox", "#!/bin/sh\n", /*executable=*/true);
  const test::EnvVar path("PATH", bin.c_str());
  model::Game game;
  game.id = "online";
  game.exe_path = "https://example.com/game/";
  game.data_dir = (env.dir / "data").string();
  const runner::BrowserRunner browser(env.config);
  const model::RunnerBuild firefox{
      .kind = "browser", .name = "firefox", .path = (bin / "firefox").string()};

  const auto asked = browser.BuildCommand(game, firefox);
  REQUIRE_FALSE(asked);
  CHECK(asked.error().code == "chromium_suggested");
  CHECK(asked.error().fix.target == "chromium");

  REQUIRE(env.config.Set("runners.browser_firefox", true));
  CHECK(browser.BuildCommand(game, firefox));
}

TEST_CASE(
    "A browser from Flathub plays a web game, and stopping the game stops only the instance it "
    "started") {
  if (!test::Has(test::SystemdUserSession(), "systemd user session")) return;
  test::LiveServer server(test::TempDir("web-flatpak"));
  const fs::path dir = server.config().File().parent_path();
  // Only what a launch needs on PATH, so no browser of this computer's is found.
  const fs::path bin = dir / "bin";
  fs::create_directories(bin);
  for (const char* tool : {"sh", "systemd-run", "systemctl", "sleep"}) {
    const auto found = runner::FindOnPath(tool);
    REQUIRE(found.has_value());
    fs::create_symlink(*found, bin / tool);
  }
  // Stands in for flatpak: `run` moves itself into a scope of its own, as flatpak does, and stays
  // as the app until it's stopped.
  test::Touch(bin / "flatpak",
              "#!/bin/sh\n"
              "[ \"$1\" = run ] || exit 1; shift\n"
              "echo \"$@\" > \"$0.args\"\n"
              "for arg; do case \"$arg\" in --*) ;; *) id=$arg; break;; esac; done\n"
              "echo $$ > \"$0.pid\"\n"
              "exec systemd-run --user --scope --quiet --unit=\"app-flatpak-$id-$$\" sleep 600\n",
              /*executable=*/true);
  const test::EnvVar path("PATH", bin.c_str());
  // Installed for this user the way Flatpak marks an app installed.
  const fs::path app = dir / "flatpak" / "app" / "org.chromium.Chromium";
  fs::create_directories(app / "x86_64" / "stable" / "0123abc");
  fs::create_directory_symlink("0123abc", app / "x86_64" / "stable" / "active");
  fs::create_directory_symlink("x86_64/stable", app / "current");
  const test::EnvVar user_dir("FLATPAK_USER_DIR", (dir / "flatpak").c_str());
  const test::EnvVar system_dir("FLATPAK_SYSTEM_DIR", (dir / "no-system-flatpak").c_str());

  auto client = server.Client();
  const json runners = test::GetJson(client, "/v1/runners");
  CHECK(std::ranges::any_of(runners, [](const json& build) {
    return build["kind"] == "browser" && build["name"] == "org.chromium.Chromium";
  }));

  model::Game game;
  game.id = "celeste-classic";
  game.name = "Celeste Classic";
  game.platform = model::Platform::Web;
  game.exe_path = "https://example.com/celeste/";
  game.install_path = (dir / "Celeste Classic").string();
  game.data_dir = (dir / "prefixes" / "celeste-classic").string();
  game.status = model::GameStatus::Ready;
  fs::create_directories(game.install_path);
  REQUIRE(server.games().Upsert(game).has_value());

  // The user's own Chromium from Flathub, in a scope of its own like any Flatpak instance.
  const fs::path own_pid = dir / "own.pid";
  REQUIRE(std::system(std::format("sh -c 'echo $$ > \"{}\"; exec systemd-run --user --scope "
                                  "--quiet --unit=app-flatpak-org.chromium.Chromium-own-$$ "
                                  "sleep 600' >/dev/null 2>&1 &",
                                  own_pid.string())
                          .c_str()) == 0);
  REQUIRE(test::WaitUntil([&] { return !Read(own_pid).empty(); }));
  const pid_t own = std::stoi(Read(own_pid));
  pid_t started = 0;
  struct Instances {
    const pid_t& own;
    const pid_t& started;
    ~Instances() {
      ::kill(own, SIGKILL);
      if (started > 0) ::kill(started, SIGKILL);
    }
  } instances{own, started};

  const auto launched = client.Post("/v1/games/celeste-classic/launch");
  REQUIRE(launched != nullptr);
  REQUIRE(launched->status == 200);
  REQUIRE(test::WaitUntil([&] { return !Read(bin / "flatpak.pid").empty(); }));
  started = std::stoi(Read(bin / "flatpak.pid"));
  // Out of the game's own group, as `flatpak run` is by the time its app shows a window.
  REQUIRE(test::WaitUntil([&] {
    return Read(std::format("/proc/{}/cgroup", started)).find("/app-flatpak-") != std::string::npos;
  }));
  // Its profile, under the game's own folder, is let into the sandbox, and the page opens.
  const std::string args = Read(bin / "flatpak.args");
  CHECK(args.find(game.data_dir) != std::string::npos);
  CHECK(args.find("https://example.com/celeste/") != std::string::npos);
  CHECK(Record(client, "celeste-classic")["running"].get<bool>());

  const auto stopped = client.Post("/v1/games/celeste-classic/stop");
  REQUIRE(stopped != nullptr);
  CHECK(stopped->status == 200);
  CHECK(test::WaitUntil([&] { return !Record(client, "celeste-classic")["running"].get<bool>(); },
                        std::chrono::seconds(10)));
  CHECK(::kill(started, 0) != 0);
  CHECK(::kill(own, 0) == 0);  // the user's own browser is left running
}
