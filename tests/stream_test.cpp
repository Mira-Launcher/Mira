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

#include "config/Resolver.h"
#include "core/Files.h"
#include "metadata/ImageFit.h"
#include "metadata/MetadataFetcher.h"
#include "runner/Exec.h"
#include "store/GameStore.h"
#include "store/MetadataStore.h"
#include "stream/Moonlight.h"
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

TEST_CASE("Moonlight's app list is read past its progress lines, without Sunshine's own apps") {
  const auto names = stream::ParseAppList(
      "Establishing connection to PC...\nLoading app list...\n"
      "Name, ID, HDR Support, App Collection Game, Hidden, Direct Launch, Boxart URL\n"
      "\"Desktop\",1,true,false,false,false,\"file:///a.png\"\n"
      "\"Low Res Desktop\",5,true,false,false,false,\"\"\n"
      "\"Steam Big Picture\",2,true,false,false,false,\"\"\n"
      "\"Say \"\"Hi\"\", Bob\",3,true,false,false,false,\"\"\n"
      "\"Celeste\",4,false,false,false,false,\"\"\n");
  REQUIRE(names);
  CHECK(*names == std::vector<std::string>{"Say \"Hi\", Bob", "Celeste"});
  CHECK_FALSE(stream::ParseAppList("Failed to connect to desk\n"));
}

TEST_CASE("The computers to stream from are the ones paired in Moonlight") {
  test::TestEnv env("stream-computers");
  const test::EnvVar xdg("XDG_CONFIG_HOME", (env.dir / "xdg").c_str());
  test::Touch(env.dir / "bin" / "moonlight", "#!/bin/sh\n", /*executable=*/true);
  const test::PathPrepend path(env.dir / "bin");
  CHECK(stream::ReadSetup().installed);
  CHECK(stream::ReadSetup().computers.empty());
  test::Touch(env.dir / "xdg" / "Moonlight Game Streaming Project" / "Moonlight.conf",
              "[General]\n1\\hostname=no\n1\\srvcert=CERTIFICATE\n[hosts]\n"
              "1\\apps\\1\\name=Desktop\n1\\hostname=desk\n"
              "1\\srvcert=@ByteArray(-----BEGIN CERTIFICATE-----\\nx)\n"
              "2\\hostname=attic\n2\\srvcert=@ByteArray()\n"
              "3\\hostname=\"den, old\"\n3\\srvcert=@ByteArray(-----BEGIN CERTIFICATE-----)\n"
              "size=3\n");
  CHECK(stream::ReadSetup().computers == std::vector<std::string>{"desk", "den, old"});

  test::LiveServer server(env.dir / "mira");
  auto http = server.Client();
  for (const nlohmann::json& entry : test::GetJson(http, "/v1/config/schema"))
    if (entry["key"] == "stream.server")
      CHECK(entry["one_of"] == nlohmann::json{"", "desk", "den, old"});
}

TEST_CASE("A game has the same title key however its name is written") {
  CHECK(stream::TitleKey("Assassin's Creed® II™") == stream::TitleKey("Assassins Creed II"));
  CHECK(stream::TitleKey("Portal") != stream::TitleKey("Portal 2"));
  CHECK(stream::TitleKey("Ведьмак 3") == stream::TitleKey("ВЕДЬМАК 3"));
  CHECK(stream::TitleKey("Ведьмак 3") != stream::TitleKey("Witcher 3"));
  CHECK(stream::TitleKey("!!!") != stream::TitleKey("???"));
}

TEST_CASE("The stream server's games join the library, merge with copies here and leave again") {
  test::TestEnv env("stream-library");
  store::GameStore& games = env.games;
  REQUIRE(env.config.Set("stream.server", "desk").has_value());
  REQUIRE(games.Upsert(Ready("celeste", "Celeste")).has_value());
  model::Game renamed = Ready("hk", "HK");
  renamed.overrides = {{"stream.app", "Hollow Knight"}};
  REQUIRE(games.Upsert(renamed).has_value());

  stream::ServerGames server;
  std::string busy;
  const auto apply = [&](const std::vector<std::string>& apps) {
    return server.Apply(env.config, games, apps, [&](const std::string& id) { return id == busy; });
  };
  auto changes = apply({"CELESTE", "Hollow Knight", "Portal"});
  REQUIRE(changes.added.size() == 1);
  CHECK(changes.matched == std::vector<std::string>{"celeste", "hk"});
  const std::string portal = changes.added[0].id;
  CHECK(portal == "stream-portal");
  CHECK(server.AppFor(env.config, *games.Find("celeste")) == "CELESTE");
  CHECK(server.AppFor(env.config, *games.Find("hk")) == "Hollow Knight");
  CHECK(server.AppFor(env.config, *games.Find(portal)) == "Portal");
  // It isn't offered on to other computers.
  CHECK_FALSE(stream::IsServed(*games.Find(portal)));

  changes = apply({"CELESTE", "Hollow Knight", "Portal"});
  CHECK(changes.added.empty());
  CHECK(changes.removed.empty());
  CHECK(changes.matched.empty());

  // Gone from the server, but not while it's played; its tags are back when it is.
  REQUIRE(games.Update(portal, [](model::Game& game) { game.tags = {"Puzzle"}; }).has_value());
  busy = portal;
  CHECK(apply({"CELESTE"}).removed.empty());
  busy.clear();
  CHECK(apply({"CELESTE"}).removed == std::vector<std::string>{portal});
  CHECK_FALSE(games.Find(portal));
  REQUIRE(apply({"Portal"}).added.size() == 1);
  CHECK(games.Find(portal)->tags == std::vector<std::string>{"Puzzle"});

  // Installed here: the copy here takes over.
  REQUIRE(games.Update(portal, [](model::Game& game) { game.play_seconds = 60; }).has_value());
  const store::PlaySession played{.game_id = portal,
                                  .started_at = 100,
                                  .ended_at = 160,
                                  .duration_seconds = 60,
                                  .exit_code = 0};
  REQUIRE(games.FinishSession(played, [](model::Game&) {}).has_value());
  REQUIRE(games.Upsert(Ready("steam-400", "Portal")).has_value());
  changes = apply({"Portal"});
  CHECK(changes.removed == std::vector<std::string>{portal});
  CHECK(games.Find("steam-400")->tags == std::vector<std::string>{"Puzzle"});
  CHECK(games.Find("steam-400")->play_seconds == 60);
  CHECK(games.Sessions("steam-400", -1).size() == 1);
  CHECK(games.Sessions(portal, -1).empty());  // else it would count twice once it's back
}

namespace {

// A stand-in for Moonlight, first on PATH, and a library that streams from "desk", which has
// Celeste (here too) and Portal. `ran` names what was played, in order.
struct Client {
  explicit Client(const char* name)
      : bin(test::TempDir(name)), path(bin), server(bin / "mira"), http(server.Client()) {
    // Fails while `off` exists, as Moonlight does for a server it can't reach.
    test::Touch(
        bin / "moonlight",
        std::format("#!/bin/sh\n"
                    "[ -e '{0}/off' ] && {{ echo 'Failed to connect to desk'; exit 255; }}\n"
                    "case $1 in\n"
                    "list) printf 'Name, ID, x\\n\"Celeste\",1,\\n\"Portal\",2,\\n';;\n"
                    "stream) echo \"$@\" >> '{0}/ran'; exec sleep 600;;\n"
                    "quit) echo \"$@\" >> '{0}/ran';;\n"
                    "esac\n",
                    bin.string()),
        /*executable=*/true);
    test::Touch(bin / "celeste" / "game",
                std::format("#!/bin/sh\necho here >> '{}/ran'\nexec sleep 600\n", bin.string()),
                /*executable=*/true);
    model::Game celeste = Ready("celeste", "Celeste");
    celeste.install_path = (bin / "celeste").string();
    REQUIRE(server.games().Upsert(celeste).has_value());
    From("desk");
  }

  void From(const char* computer) {
    REQUIRE(server.MutableConfig().Set("stream.server", computer).has_value());
    REQUIRE(server.services().RefreshServerGames(true).has_value());
  }
  nlohmann::json Stream(const std::string& id) {
    return test::GetJson(http, "/v1/games/" + id).value("stream", nlohmann::json());
  }
  int Launch(const std::string& id, const char* body) {
    const auto res = http.Post("/v1/games/" + id + "/launch", body, "application/json");
    REQUIRE(res);
    return res->status;
  }
  // Launches the game, stops it once it runs, and returns what ran: "here" or Moonlight's
  // arguments.
  std::string Play(const std::string& id, const char* body) {
    fs::remove(bin / "ran");
    CHECK(Launch(id, body) == 200);
    std::string ran;
    CHECK(test::WaitUntil([&] {
      ran = files::ReadFile(bin / "ran").value_or("");
      return ran.ends_with('\n');
    }));
    REQUIRE(http.Post("/v1/games/" + id + "/stop"));
    REQUIRE(test::WaitUntil([&] {
      return !server.services().supervisor.IsRunning(id) &&
             server.services().supervisor.ReservedFor(id).empty();
    }));
    return ran.substr(0, ran.find('\n'));
  }

  fs::path bin;
  test::PathPrepend path;
  test::LiveServer server;
  httplib::Client http;
};

}  // namespace

TEST_CASE("The stream server's games are listed, and stay while it's out of reach") {
  Client client("stream-list");
  CHECK(client.Stream("stream-portal")["only"] == true);
  CHECK(client.Stream("celeste")["app"] == "Celeste");
  CHECK(client.Stream("celeste")["play"] == false);
  // Never streamed on for a computer that asked this one to play it.
  CHECK(client.Launch("stream-portal", R"({"where": "here"})") == 409);
  CHECK(client.Launch("celeste", R"({"where": "moon"})") == 400);

  test::Touch(client.bin / "off");
  const auto failed = client.server.services().RefreshServerGames(true);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code == "stream_server_unreachable");
  CHECK(client.server.games().Find("stream-portal"));
  CHECK(client.Stream("stream-portal")["reachable"] == false);

  // Another computer that doesn't answer: the last one's games aren't its own.
  const auto named =
      client.http.Patch("/v1/config", R"({"stream": {"server": "attic"}})", "application/json");
  REQUIRE(named);
  CHECK(test::WaitUntil([&] { return !client.server.games().Find("stream-portal"); }));
  CHECK(client.Stream("celeste").is_null());

  fs::remove(client.bin / "off");
  client.From("desk");
  CHECK(client.server.games().Find("stream-portal"));
  client.From("");
  CHECK_FALSE(client.server.games().Find("stream-portal"));
  CHECK(client.Stream("celeste").is_null());
}

TEST_CASE("Play streams a game or starts it here, whichever was last picked") {
  if (!test::Has(test::SystemdUserSession(), "systemd user session")) return;
  Client client("stream-play");
  CHECK(client.Play("stream-portal", "{}") == "stream --quit-after -- desk Portal");

  CHECK(client.Play("celeste", "{}") == "here");  // until told otherwise
  CHECK(client.Play("celeste", R"({"where": "stream"})") == "stream --quit-after -- desk Celeste");
  CHECK(client.Play("celeste", "{}") == "stream --quit-after -- desk Celeste");
  CHECK(client.Stream("celeste")["last"] == true);
  fs::remove(client.bin / "ran");
  REQUIRE(client.http.Post("/v1/stream/quit"));
  CHECK(files::ReadFile(client.bin / "ran") == "quit -- desk\n");
  CHECK(client.Stream("celeste")["last"] == false);
  // The copy here is played while the server is out of reach, and the choice stays.
  test::Touch(client.bin / "off");
  REQUIRE_FALSE(client.server.services().RefreshServerGames(true).has_value());
  CHECK(client.Play("celeste", "{}") == "here");
  CHECK(client.Play("celeste", R"({"where": "here"})") == "here");  // as the interface asks
  fs::remove(client.bin / "off");
  client.From("desk");
  CHECK(client.Stream("celeste")["play"] == true);
  // A stream from this computer doesn't change what was picked at it.
  CHECK(client.Play("celeste", R"({"where": "here", "served": true})") == "here");
  CHECK(client.Stream("celeste")["play"] == true);
  CHECK(client.Play("celeste", R"({"where": "here"})") == "here");
  CHECK(client.Stream("celeste")["play"] == false);
  // Its files are gone, so only the server can play it.
  REQUIRE(client.server.games()
              .Update("celeste", [](model::Game& g) { g.status = model::GameStatus::Missing; })
              .has_value());
  CHECK(client.Play("celeste", "{}") == "stream --quit-after -- desk Celeste");
  CHECK(client.Play("celeste", R"({"where": "stream"})") == "stream --quit-after -- desk Celeste");
  CHECK_FALSE(config::Resolver(client.server.services().config,
                               client.server.games().Find("celeste")->overrides)
                  .GetBool("stream.play"));  // there was nothing here to choose instead
}
