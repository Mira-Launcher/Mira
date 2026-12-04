#include "api/EventBus.h"

#include <doctest.h>

#include <atomic>
#include <thread>

using namespace mira;

TEST_CASE("WaitNext delivers a concurrent event, times out cleanly, and wakes on stop") {
  // The shape the SSE handler and the API thread run in production: one thread blocked in
  // WaitNext, another calling Publish. Under the tsan preset this exercises the condition-variable
  // handoff that Server.cpp relies on.
  api::EventBus bus;
  std::atomic<bool> stop{false};
  std::optional<model::Event> received;
  std::thread subscriber([&] { received = bus.WaitNext(0, stop, std::chrono::seconds(5)); });
  // NOLINT(mira-test-sleep): lets it start waiting; passes either way
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  bus.Publish("game.added", {{"id", "celeste"}});
  subscriber.join();
  REQUIRE(received.has_value());
  CHECK(received->type == "game.added");
  CHECK(received->payload.value("id", "") == "celeste");

  // No event and no stop.
  CHECK_FALSE(bus.WaitNext(received->id, stop, std::chrono::milliseconds(50)).has_value());

  // Stop set before the wait, then during it (shutdown's shape).
  stop = true;
  auto start = std::chrono::steady_clock::now();
  CHECK_FALSE(bus.WaitNext(received->id, stop, std::chrono::seconds(30)).has_value());
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
  stop = false;
  start = std::chrono::steady_clock::now();
  std::thread stopper([&] {
    // NOLINT(mira-test-sleep): stops a wait already under way
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop = true;
    bus.WakeWaiters();
  });
  CHECK_FALSE(bus.WaitNext(received->id, stop, std::chrono::seconds(30)).has_value());
  stopper.join();
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
}

TEST_CASE("Events carry their game's record and art from the hooks") {
  api::EventBus bus;
  bus.SetGameRecordHook(
      [](nlohmann::json& game) { game["running"] = game.value("id", "") == "celeste"; });
  bus.SetArtHook([](const std::string& id) { return nlohmann::json{{"cover", id + "-v2"}}; });

  // Every game record an event carries gets the record hook, and a state change its own running.
  CHECK(bus.Publish("game.updated", {{"id", "celeste"}}).payload.value("running", false));
  CHECK_FALSE(bus.Publish("game.added", {{"id", "hades"}}).payload.value("running", true));
  const auto many =
      bus.Publish("games.updated", {{"games", {{{"id", "celeste"}}, {{"id", "hades"}}}}}).payload;
  CHECK(many["games"][0].value("running", false));
  CHECK_FALSE(many["games"][1].value("running", true));
  // The state says it, whatever the hook would.
  CHECK_FALSE(bus.Publish("game.state", {{"id", "celeste"}, {"state", "exited"}})
                  .payload.value("running", true));
  CHECK(bus.Publish("game.state", {{"id", "hades"}, {"state", "running"}})
            .payload.value("running", false));
  // Not a game record.
  CHECK_FALSE(bus.Publish("game.removed", {{"id", "celeste"}}).payload.contains("running"));

  for (const char* type :
       {"game.metadata_ready", "game.metadata_failed", "game.artwork_selected"}) {
    CHECK(bus.Publish(type, {{"id", "celeste"}}).payload["art"]["cover"] == "celeste-v2");
  }
  CHECK_FALSE(bus.Publish("game.removed", {{"id", "celeste"}}).payload.contains("art"));
}
