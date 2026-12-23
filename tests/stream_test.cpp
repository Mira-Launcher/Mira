#include <doctest.h>
#include <stb_image_write.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <filesystem>
#include <format>
#include <json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "core/Files.h"
#include "metadata/ImageFit.h"
#include "metadata/MetadataFetcher.h"
#include "runner/Exec.h"
#include "store/MetadataStore.h"
#include "stream/SunshineApps.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
using nlohmann::ordered_json;
namespace fs = std::filesystem;

namespace {

model::Game Ready(const std::string& id, const std::string& name) {
  model::Game game;
  game.id = id;
  game.name = name;
  game.status = model::GameStatus::Ready;
  game.platform = model::Platform::Native;
  game.exe_path = "game";
  return game;
}

// Sunshine's config folder, one of its own for each test, so none sees another's app list.
struct Sunshine {
  explicit Sunshine(const char* name)
      : config(test::TempDir(name)), env("XDG_CONFIG_HOME", config.c_str()) {}

  ordered_json List() const { return ordered_json::parse(files::ReadFile(file).value_or("")); }

  fs::path config;
  test::EnvVar env;
  fs::path file = stream::SunshineAppsFile();
};

// The entries' names in order, on one line so that a failed check shows them.
std::string Names(const ordered_json& list) {
  std::string names;
  for (const ordered_json& app : list.at("apps"))
    names += (names.empty() ? "" : ", ") + app.at("name").get<std::string>();
  return names;
}

const ordered_json& Named(const ordered_json& list, std::string_view name) {
  for (const ordered_json& app : list.at("apps"))
    if (app.at("name") == name) return app;
  throw std::runtime_error(std::format("no entry named {} in {}", name, Names(list)));
}

constexpr const char* kTheirs = R"json({
  "env": {"PATH": "$(PATH)"},
  "apps": [
    {"name": "Desktop", "image-path": "desktop.png"},
    {"name": "Portal", "cmd": "portal"}
  ]
})json";

}  // namespace

TEST_CASE("Mira's entries in Sunshine's app list leave everyone else's alone") {
  const ordered_json theirs = ordered_json::parse(kTheirs);
  const std::vector<stream::ServedGame> games = {{"a", "Portal", ""},
                                                 {"b", "Cash $(HOME)", "/c/b.png"}};
  ordered_json dropped = ordered_json::object();
  const auto with = [&](const ordered_json& list, const std::vector<stream::ServedGame>& served) {
    return stream::WithGames(list, served, "/opt/my mira/mira", dropped);
  };
  auto merged = with(theirs, games);
  REQUIRE(merged);
  CHECK((*merged)["env"] == theirs["env"]);
  // Moonlight starts an app by its name, so a name already taken gets a number. Sunshine would
  // expand $(HOME).
  REQUIRE(Names(*merged) == "Desktop, Portal, Portal (2), Cash $$(HOME)");
  CHECK(Named(*merged, "Desktop") == theirs["apps"][0]);
  CHECK(Named(*merged, "Portal") == theirs["apps"][1]);
  CHECK(Named(*merged, "Portal (2)")["cmd"] == "\"/opt/my mira/mira\" stream-serve a");
  CHECK_FALSE(Named(*merged, "Portal (2)").contains("image-path"));
  CHECK(Named(*merged, "Cash $$(HOME)")["image-path"] == "/c/b.png");

  // What the user adds to one of Mira's entries is kept, also while its game isn't served, and the
  // same games change nothing.
  (*merged)["apps"][2]["prep-cmd"] = ordered_json::parse(R"([{"do": "x", "undo": "y"}])");
  CHECK(with(*merged, games) == merged);
  CHECK(with(*merged, {}) == theirs);
  CHECK(dropped.size() == 1);
  CHECK(with(theirs, games) == merged);
  CHECK(dropped.empty());

  // An entry of the user's own for a game Mira serves, and one that differs only in case, which
  // Moonlight takes for the same name.
  ordered_json copied = *merged;
  copied["apps"].push_back({{"name", "CASH $$(HOME) (2)"}, {"cmd", "mira stream-serve b"}});
  copied["apps"].push_back({{"name", "Doom"}, {"cmd", "doom"}});
  const auto kept = with(copied, {{"b", "Cash $(HOME)", ""}, {"d", "DOOM", ""}});
  REQUIRE(kept);
  CHECK(Names(*kept) == "Desktop, Portal, CASH $$(HOME) (2), Doom, Cash $$(HOME), DOOM (2)");

  CHECK_FALSE(with(ordered_json::parse(R"({"apps": 3})"), {}));
  CHECK_FALSE(with(ordered_json::array(), {}));
}

TEST_CASE("Only games that are ready to play and not hidden are served") {
  const model::Game ready = Ready("celeste", "Celeste");
  CHECK(stream::IsServed(ready));
  model::Game game = ready;  // Steam starts it, so it has no program of its own
  game.exe_path = "";
  game.runner_ref = "steam:400";
  CHECK(stream::IsServed(game));
  game = ready;
  game.tags = {"hidden"};
  CHECK_FALSE(stream::IsServed(game));
  game.tags = {"app"};
  CHECK_FALSE(stream::IsServed(game));
  game = ready;
  game.status = model::GameStatus::Missing;
  CHECK_FALSE(stream::IsServed(game));
  game = ready;
  game.source = "launcher";
  CHECK_FALSE(stream::IsServed(game));
  game = ready;
  game.platform = model::Platform::Folder;
  CHECK_FALSE(stream::IsServed(game));
}

TEST_CASE("Sunshine's app list follows stream.serve_games and is written only when it changes") {
  const Sunshine sunshine("sunshine-apps-config");
  test::TestEnv env("sunshine-apps");
  store::MetadataStore cache(env.dir);
  cache.Load();
  const fs::path art = metadata::ArtworkDir(env.config, "celeste");
  fs::create_directories(art);
  // A JPEG, which Sunshine can't send as it is.
  const std::vector<unsigned char> pixels(2 * 3 * 3, 90);
  REQUIRE(stbi_write_jpg((art / "cover.jpg").c_str(), 2, 3, 3, pixels.data(), 90) != 0);
  REQUIRE(cache.Write("celeste", nlohmann::json::parse(R"({"artwork": {"file": "cover.jpg"}})"))
              .has_value());

  model::Game hidden = Ready("hidden", "Hidden");
  hidden.tags = {"hidden"};
  model::Game opted_out = Ready("out", "Out");
  opted_out.overrides = {{"stream.serve_games", false}};
  const std::vector<model::Game> games = {hidden, opted_out, Ready("celeste", "Celeste")};
  const auto sync = [&] {
    return stream::SyncSunshineApps(env.config, cache, games, env.dir / "stream-covers");
  };
  const auto serve = [&](bool on) {
    REQUIRE(env.config.Set("stream.serve_games", on).has_value());
  };

  // Without Sunshine nothing is made for it.
  serve(true);
  REQUIRE(sync().has_value());
  CHECK_FALSE(fs::exists(sunshine.file.parent_path()));

  test::Touch(sunshine.file, kTheirs);
  REQUIRE(sync().has_value());
  REQUIRE(Names(sunshine.List()) == "Desktop, Portal, Celeste");
  const fs::path cover = Named(sunshine.List(), "Celeste").value("image-path", "");
  CHECK(cover.extension() == ".png");
  CHECK(metadata::FileContentType(cover) == "image/png");
  CHECK(files::ReadFile(sunshine.file.string() + ".before-mira") == kTheirs);

  // Unchanged, it isn't written again.
  fs::last_write_time(sunshine.file, fs::file_time_type::clock::now() - std::chrono::hours(1));
  const auto written = fs::last_write_time(sunshine.file);  // as the disk rounds it
  REQUIRE(sync().has_value());
  CHECK(fs::last_write_time(sunshine.file) == written);

  // What the user added to Mira's entry is back with it.
  ordered_json list = sunshine.List();
  list["apps"].back()["prep-cmd"] = {{{"do", "x"}, {"undo", "y"}}};
  test::Touch(sunshine.file, list.dump());
  serve(false);
  REQUIRE(sync().has_value());
  CHECK(sunshine.List() == ordered_json::parse(kTheirs));
  CHECK_FALSE(fs::exists(cover));
  serve(true);
  REQUIRE(sync().has_value());
  CHECK(Named(sunshine.List(), "Celeste")["prep-cmd"] == list["apps"].back()["prep-cmd"]);

  // One Mira can't read is left as it is.
  test::Touch(sunshine.file, "{ not json");
  CHECK_FALSE(sync().has_value());
  CHECK(files::ReadFile(sunshine.file) == "{ not json");
}

TEST_CASE("Turning stream.serve_games on and hiding a game change Sunshine's list at once") {
  const Sunshine sunshine("sunshine-live-config");
  test::Touch(sunshine.file, kTheirs);
  test::LiveServer server(test::TempDir("sunshine-live"));
  REQUIRE(server.games().Upsert(Ready("celeste", "Celeste")).has_value());
  auto client = server.Client();
  const auto patch = [&](const std::string& path, const char* body) {
    const auto res = client.Patch(path, body, "application/json");
    REQUIRE(res);
    REQUIRE_MESSAGE(res->status == 200, res->body);
  };
  const auto becomes = [&](std::string_view names) {
    return test::WaitUntil([&] { return Names(sunshine.List()) == names; });
  };
  patch("/v1/config", R"({"stream": {"serve_games": true}})");
  CHECK(becomes("Desktop, Portal, Celeste"));
  patch("/v1/games/celeste", R"({"tags": ["hidden"]})");
  CHECK(becomes("Desktop, Portal"));

  // Whatever changes the library says so in an event, as a scan does.
  REQUIRE(server.games().Upsert(Ready("doom", "Doom")).has_value());
  server.services().events.Publish("game.added", {{"id", "doom"}});
  CHECK(becomes("Desktop, Portal, Doom"));
}

TEST_CASE("Stopping a game whose launch is still under way keeps it from starting") {
  test::LiveServer server(test::TempDir("stop-pending-launch"));
  REQUIRE(server.games().Upsert(Ready("celeste", "Celeste")).has_value());
  api::Services& s = server.services();
  const auto launching = s.supervisor.Reserve("celeste");
  const auto res = server.Client().Post("/v1/games/celeste/stop");
  REQUIRE(res);
  CHECK(res->body.contains("stopping"));
  CHECK(s.TakeLaunchStop("celeste"));
  CHECK_FALSE(s.TakeLaunchStop("celeste"));
}

namespace {

// `mira stream-serve` as Sunshine runs it, killed with this if it's still there.
class Serve {
 public:
  Serve(const test::LiveServer& server, const std::string& id) {
    Command command;
    command.argv = {MIRA_TEST_CLI, "stream-serve", id};
    command.env["MIRA_SOCKET"] = server.socket_path().string();
    const auto pid = runner::SpawnDetached(command);
    REQUIRE(pid.has_value());
    pid_ = *pid;
  }
  ~Serve() {
    if (pid_ <= 0) return;
    ::kill(pid_, SIGKILL);
    ::waitpid(pid_, nullptr, 0);
  }
  Serve(const Serve&) = delete;
  Serve& operator=(const Serve&) = delete;

  // Ends the stream as Sunshine does. Before it handles SIGTERM, that would just kill it.
  void End() const {
    REQUIRE(test::WaitUntil([&] {
      const std::string status = files::ReadFile(std::format("/proc/{}/status", pid_)).value_or("");
      const auto at = status.find("SigCgt:");
      return at != std::string::npos &&
             (std::stoull(status.substr(at + 7), nullptr, 16) >> (SIGTERM - 1) & 1) != 0;
    }));
    ::kill(pid_, SIGTERM);
  }

  // Its exit code once it ends by itself; -1 if it doesn't.
  int ExitCode() {
    int status = 0;
    if (!test::WaitUntil([&] { return ::waitpid(pid_, &status, WNOHANG) == pid_; },
                         std::chrono::seconds(30)))
      return -1;
    pid_ = -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  }

 private:
  pid_t pid_ = -1;
};

}  // namespace

TEST_CASE("mira stream-serve lasts as long as the game and stops it when the stream ends") {
  if (!test::Has(test::SystemdUserSession(), "systemd user session")) return;
  test::LiveServer server(test::TempDir("stream-serve"));
  // Notes each start, and plays until told to quit.
  const fs::path dir = test::TempDir("stream-serve-game");
  test::Touch(dir / "game",
              std::format("#!/bin/sh\necho >> '{0}/starts'\n"
                          "until [ -e '{0}/quit' ]; do sleep 0.05; done\n",
                          dir.string()),
              /*executable=*/true);
  model::Game game = Ready("celeste", "Celeste");
  game.install_path = dir.string();
  REQUIRE(server.games().Upsert(game).has_value());
  const auto running = [&] { return server.services().supervisor.IsRunning("celeste"); };
  const auto starts = [&] { return files::ReadFile(dir / "starts").value_or("").size(); };

  SUBCASE("The player ends the stream") {
    Serve serve(server, "celeste");
    REQUIRE(test::WaitUntil([&] { return starts() == 1; }));
    serve.End();
    CHECK(serve.ExitCode() == 0);
    CHECK_FALSE(running());
  }
  SUBCASE("The game quits") {
    Serve serve(server, "celeste");
    REQUIRE(test::WaitUntil([&] { return starts() == 1; }));
    test::Touch(dir / "quit");
    CHECK(serve.ExitCode() == 0);
  }
  SUBCASE("A game that's already running is streamed as it is") {
    const auto launched = server.Client().Post("/v1/games/celeste/launch");
    REQUIRE(launched);
    REQUIRE_MESSAGE(launched->status == 200, launched->body);
    REQUIRE(test::WaitUntil([&] { return starts() == 1; }));
    Serve serve(server, "celeste");
    serve.End();
    CHECK(serve.ExitCode() == 0);  // 1 if it hadn't taken the running game
    CHECK_FALSE(running());
    CHECK(starts() == 1);
  }
  SUBCASE("There is no such game") {
    CHECK(Serve(server, "nothing").ExitCode() == 1);
  }
  test::Touch(dir / "quit");  // whatever a failed check left running
}
