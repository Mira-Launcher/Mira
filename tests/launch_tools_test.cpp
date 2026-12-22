#include <doctest.h>

#include <filesystem>
#include <json.hpp>

#include "runner/Exec.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

json Record(httplib::Client& client, const std::string& id) {
  return json::parse(client.Get("/v1/games/" + id)->body);
}

}  // namespace

TEST_CASE("A tool a game opens is an error without a systemd scope, else open until it closes") {
  test::LiveServer server(test::TempDir("launch-tools"));
  const fs::path dir = server.config().File().parent_path();
  test::Touch(dir / "game" / "run.sh", "#!/bin/sh\n", /*executable=*/true);
  model::Game game;
  game.id = "fir";
  game.name = "Fir";
  game.platform = model::Platform::Native;
  game.status = model::GameStatus::Ready;
  game.install_path = (dir / "game").string();
  game.exe_path = "run.sh";
  REQUIRE(server.games().Upsert(game).has_value());
  auto client = server.Client();
  const auto tool = [&](const std::string& id, const std::string& name) {
    return json{{"id", id},
                {"name", name},
                {"mode", "tool"},
                {"exe", (dir / id / "launch.sh").string()},
                {"native", true}};
  };
  const auto set_options = [&](const json& options) {
    REQUIRE(client
                .Patch("/v1/games/fir", json{{"launch", {{"options", options}}}}.dump(),
                       "application/json")
                ->status == 200);
  };

  // Without a systemd scope, opening a tool is an error and it isn't run. systemd-run without a
  // user session fails before it runs anything.
  {
    test::Touch(dir / "bin" / "systemd-run",
                "#!/bin/sh\necho 'Failed to connect to user scope bus' >&2\nexit 1\n",
                /*executable=*/true);
    test::PathPrepend path(dir / "bin");
    test::Touch(dir / "stub" / "launch.sh", "#!/bin/sh\ntouch \"$0.ran\"\n", /*executable=*/true);
    set_options(json::array({tool("stub", "Stub")}));
    const auto opened =
        client.Post("/v1/games/fir/launch", R"({"option": "stub"})", "application/json");
    REQUIRE(opened != nullptr);
    CHECK(opened->status == 500);
    CHECK(json::parse(opened->body)["error"]["code"] == "cgroup_unavailable");
    CHECK(Record(client, "fir")["tools"].empty());
    CHECK_FALSE(fs::exists(dir / "stub" / "launch.sh.ran"));
  }

  if (!test::Has(test::SystemdUserSession(), "systemd user session")) return;
  // A launcher that starts the real program and exits at once, as many mod managers' do.
  test::Touch(dir / "manager" / "launch.sh", "#!/bin/sh\nsleep 300 &\ntouch \"$0.done\"\n",
              /*executable=*/true);
  // One whose launcher leaves nothing running, so it closes as soon as mirad sees the launcher end.
  test::Touch(dir / "check" / "launch.sh", "#!/bin/sh\n", /*executable=*/true);
  set_options(json::array({tool("manager", "Manager"), tool("check", "Check")}));
  CHECK(Record(client, "fir")["tools"].empty());
  // The tools a game.updated since event `after` last announced.
  const auto announced = [&](std::int64_t after) {
    std::optional<json> tools;
    for (const model::Event& event : server.events().Since(after)) {
      if (event.type == "game.updated") tools = event.payload["tools"];
    }
    return tools;
  };
  const auto last_id = [&] {
    const auto events = server.events().Since(0);
    return events.empty() ? std::int64_t{0} : events.back().id;
  };

  // One that fails at once did start: never taken for a missing systemd session.
  test::Touch(dir / "quick" / "launch.sh", "#!/bin/sh\nexit 3\n", /*executable=*/true);
  set_options(
      json::array({tool("manager", "Manager"), tool("check", "Check"), tool("quick", "Quick")}));
  for (int i = 0; i < 5; ++i) {
    const auto quick =
        client.Post("/v1/games/fir/launch", R"({"option": "quick"})", "application/json");
    REQUIRE(quick != nullptr);
    CHECK(json::parse(quick->body)["status"] == "opened");
  }
  REQUIRE(test::WaitUntil([&] { return Record(client, "fir")["tools"].empty(); }));

  const std::int64_t before_open = last_id();
  const auto opened =
      client.Post("/v1/games/fir/launch", R"({"option": "manager"})", "application/json");
  REQUIRE(opened != nullptr);
  CHECK(json::parse(opened->body)["status"] == "opened");
  CHECK(Record(client, "fir")["tools"] == json::array({{{"id", "manager"}, {"name", "Manager"}}}));
  CHECK(announced(before_open) == json::array({{{"id", "manager"}, {"name", "Manager"}}}));

  // Still open once its launcher has exited, since what it started runs on; not a play session.
  REQUIRE(test::WaitUntil([&] { return fs::exists(dir / "manager" / "launch.sh.done"); }));
  const std::int64_t after_launcher = last_id();
  // Once a tool opened after it has closed, mirad has seen the manager's launcher end too.
  REQUIRE(
      json::parse(client.Post("/v1/games/fir/launch", R"({"option": "check"})", "application/json")
                      ->body)["status"] == "opened");
  REQUIRE(test::WaitUntil([&] { return Record(client, "fir")["tools"].size() == 1; }));
  CHECK(Record(client, "fir")["tools"] == json::array({{{"id", "manager"}, {"name", "Manager"}}}));
  CHECK_FALSE(Record(client, "fir")["running"].get<bool>());
  for (const model::Event& event : server.events().Since(0)) CHECK(event.type != "game.state");

  const auto stopped = client.Post("/v1/games/fir/stop");
  REQUIRE(stopped != nullptr);
  CHECK(json::parse(stopped->body)["status"] == "stopping");
  CHECK(test::WaitUntil([&] { return Record(client, "fir")["tools"].empty(); }));
  CHECK(test::WaitUntil([&] { return announced(after_launcher) == json::array(); }));

  // Nothing left open: stopping again is the usual not_running.
  CHECK(json::parse(client.Post("/v1/games/fir/stop")->body)["status"] == "not_running");
}

TEST_CASE("Adding a launch option keeps the others as stored and skips a repeat") {
  test::LiveServer server(test::TempDir("launch-add"));
  model::Game game;
  game.id = "fir";
  game.name = "Fir";
  game.platform = model::Platform::Native;
  game.status = model::GameStatus::Ready;
  REQUIRE(server.games().Upsert(game).has_value());
  auto client = server.Client();
  const std::string body = R"({"name": "Tool", "exe": "/t", "mode": "alongside"})";
  CHECK(client.Post("/v1/games/fir/launch/options", body, "application/json")->status == 200);
  CHECK(client.Post("/v1/games/fir/launch/options", body, "application/json")->status == 200);
  const auto stored = server.games().Find("fir");
  REQUIRE(stored);
  REQUIRE(stored->launch["options"].size() == 1);
  CHECK(stored->launch["options"][0]["id"] == "tool");
  CHECK(
      client.Post("/v1/games/fir/launch/options", R"({"name": "x"})", "application/json")->status ==
      400);
}
