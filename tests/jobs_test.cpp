#include "api/Jobs.h"

#include <doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>

#include "api/EventBus.h"
#include "core/Lane.h"
#include "runner/Exec.h"
#include "support/TestEnv.h"

using namespace mira;

TEST_CASE("Cancelling a job kills what it runs and ends it as cancelled") {
  api::EventBus events;
  api::JobRegistry jobs(events);
  nlohmann::json failure;
  const std::filesystem::path started_file = test::TempDir("jobs-cancel") / "started";
  const std::string id = jobs.Start(
      "install", "gog-1", "Installing", [&](api::JobRegistry::Progress&) -> Result<nlohmann::json> {
        Command command;
        command.argv = {"sh", "-c", "touch \"$0\"; exec sleep 30", started_file.string()};
        auto ran = runner::RunAndWait(command);
        failure = api::FailedEvent({{"source", "gog"}}, ran ? Error{} : ran.error());
        if (!ran) return std::unexpected(ran.error());
        return nlohmann::json::object();
      });
  REQUIRE(test::WaitUntil([&] { return std::filesystem::exists(started_file); }));

  // Left to run, the job would take its whole 30 s.
  const auto started = std::chrono::steady_clock::now();
  REQUIRE(jobs.Cancel(id).has_value());
  CHECK(test::WaitUntil([&] { return jobs.Find(id)->value("state", "") != "running"; }));
  CHECK(jobs.Find(id)->value("state", "") == "cancelled");
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(15));
  CHECK(jobs.Find(id)->at("error").value("code", "") == "cancelled");
  CHECK(failure.value("code", "") == "cancelled");  // the work's own *.failed event says so too

  CHECK(jobs.Cancel(id).error().code == "not_running");
  CHECK(jobs.Cancel("no-such-job").error().code == "job_not_found");
}

TEST_CASE("A job cancelled while it waits its turn never runs, and one that can't stop refuses") {
  api::EventBus events;
  api::JobRegistry jobs(events);
  Lane lane("jobs-test", 1);
  std::atomic<bool> release = false;
  std::atomic<bool> ran = false;
  std::atomic<bool> cleaned = false;
  std::atomic<bool> running = false;
  const auto ok = [](api::JobRegistry::Progress&) -> Result<nlohmann::json> { return {}; };
  const std::string blocker = jobs.Start(
      "delete", "a", "Busy",
      [&](api::JobRegistry::Progress& progress) -> Result<nlohmann::json> {
        progress.Uncancellable();
        running = true;
        while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return {};
      },
      "", &lane);
  const std::string queued = jobs.Start(
      "delete", "b", "Removing",
      [&](api::JobRegistry::Progress& progress) {
        ran = true;
        return ok(progress);
      },
      "", &lane, [&] { cleaned = true; });
  REQUIRE(jobs.Cancel(queued).has_value());
  REQUIRE(test::WaitUntil([&] { return running.load(); }));
  CHECK(jobs.Cancel(blocker).error().code == "not_cancellable");
  CHECK_FALSE(jobs.Find(blocker)->value("cancellable", true));
  release = true;
  CHECK(test::WaitUntil([&] { return jobs.Find(queued)->value("state", "") != "running"; }));
  CHECK(jobs.Find(queued)->value("state", "") == "cancelled");
  CHECK_FALSE(ran);
  CHECK(cleaned);
  CHECK(test::WaitUntil([&] { return jobs.Find(blocker)->value("state", "") == "finished"; }));
}

TEST_CASE("A job stopped part way ends cancelled even when its work returns normally") {
  api::EventBus events;
  api::JobRegistry jobs(events);
  std::atomic<bool> running = false;
  const std::string id =
      jobs.Start("relocate", "", "Moving", [&](api::JobRegistry::Progress& progress) {
        progress.Report(1, 3, "one done");
        running = true;
        while (!ThisTaskStop().stop_requested())
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return Result<nlohmann::json>(nlohmann::json{{"moved", 1}});  // the rest left as it is
      });
  REQUIRE(test::WaitUntil([&] { return running.load(); }));
  const nlohmann::json shown = *jobs.Find(id);
  CHECK(shown["done"] == 1);
  CHECK(shown["total"] == 3);
  CHECK(shown["unit"] == "items");
  CHECK(shown["message"] == "one done");
  REQUIRE(jobs.Cancel(id).has_value());
  CHECK(test::WaitUntil([&] { return jobs.Find(id)->value("state", "") != "running"; }));
  CHECK(jobs.Find(id)->value("state", "") == "cancelled");
  CHECK(jobs.Find(id)->at("result")["moved"] == 1);
}

TEST_CASE("A job that throws still fails, and a running job outlives the cap on kept jobs") {
  api::EventBus bus;
  std::atomic<bool> release{false};
  std::string thrower;
  std::string slow;
  {
    api::JobRegistry jobs(bus);
    thrower = jobs.Start("scan", "", "Scanning",
                         [](auto&) -> Result<nlohmann::json> { throw std::runtime_error("boom"); });
    slow = jobs.Start("import", "", "Importing", [&release](auto&) -> Result<nlohmann::json> {
      while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      return nlohmann::json::object();
    });
    for (int i = 0; i < 150; ++i) {
      jobs.Start("scan", "", "Scanning",
                 [](auto&) -> Result<nlohmann::json> { return nlohmann::json::object(); });
    }
    CHECK(jobs.Find(slow).has_value());
    release = true;
  }
  bool failed = false;
  for (const model::Event& event : bus.Since(0)) {
    if (event.type == "job.failed" && event.payload.value("id", "") == thrower) {
      failed = event.payload["error"].value("code", "") == "internal_error";
    }
  }
  CHECK(failed);
}

TEST_CASE("A job says what cancelling it loses, in its record and its progress, which names it") {
  api::EventBus events;
  api::JobRegistry jobs(events);
  std::atomic<bool> release = false;
  const std::string loses = "What Steam downloaded so far is deleted.";
  const std::string id =
      jobs.Start("install", "steam-20", "Installing", [&](api::JobRegistry::Progress& progress) {
        progress.CancelLoses(loses);
        while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return Result<nlohmann::json>{};
      });
  const std::string plain = jobs.Start("install", "epic-a", "Installing",
                                       [](api::JobRegistry::Progress&) -> Result<nlohmann::json> {
                                         return nlohmann::json::object();
                                       });

  // A client that connects late reads it from the record; one listening, from job.progress.
  REQUIRE(test::WaitUntil([&] { return jobs.Find(id)->contains("cancel_loses"); }));
  CHECK(jobs.Find(id)->value("cancel_loses", "") == loses);
  CHECK(std::ranges::any_of(events.Since(0), [&](const model::Event& event) {
    // Named too, for a client that connected after job.started.
    return event.type == "job.progress" && event.payload.value("id", "") == id &&
           event.payload.value("kind", "") == "install" &&
           event.payload.value("target", "") == "steam-20" &&
           event.payload.value("cancel_loses", "") == loses;
  }));
  CHECK(test::WaitUntil([&] { return jobs.Find(plain)->value("state", "") == "finished"; }));
  CHECK_FALSE(jobs.Find(plain)->contains("cancel_loses"));
  release = true;
  CHECK(test::WaitUntil([&] { return jobs.Find(id)->value("state", "") == "finished"; }));
}
