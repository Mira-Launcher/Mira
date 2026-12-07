#include "core/Lane.h"

#include <doctest.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>

#include "support/TestEnv.h"

using namespace mira;

TEST_CASE("a lane runs tasks in order on one worker and never exceeds its worker count") {
  Lane one("test-one", 1);
  std::string order;
  for (char c : std::string("abc")) one.Post([&order, c] { order += c; });
  one.WaitIdle();
  CHECK(order == "abc");

  Lane two("test-two", 2);
  std::atomic<int> active = 0;
  std::atomic<int> peak = 0;
  for (int i = 0; i < 8; ++i) {
    two.Post([&] {
      const int now = ++active;
      int seen = peak.load();
      while (now > seen && !peak.compare_exchange_weak(seen, now)) {
      }
      // NOLINT(mira-test-sleep): holds the task so tasks overlap
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      --active;
    });
  }
  two.WaitIdle();
  CHECK(peak <= 2);
}

TEST_CASE("an idle lane's threads exit, and the lane starts new ones for later work") {
  using namespace std::chrono_literals;
  Lane lane("test-idle", 3, 100ms);
  std::atomic<int> waiting = 0;
  std::atomic<bool> release = false;
  for (int i = 0; i < 3; ++i) {
    lane.Post([&] {
      ++waiting;
      while (!release) std::this_thread::sleep_for(1ms);
    });
  }
  REQUIRE(test::WaitUntil([&] { return waiting == 3; }));
  CHECK(lane.Workers() == 3);
  release = true;
  lane.WaitIdle();
  CHECK(test::WaitUntil([&] { return lane.Workers() == 0; }));

  std::atomic<bool> ran = false;
  lane.Post([&] { ran = true; });
  CHECK(test::WaitUntil([&] { return ran.load(); }));
}

TEST_CASE(
    "stopping a lane signals the running task, drops the queue and survives a throwing task") {
  std::atomic<bool> saw_stop = false;
  std::atomic<bool> started = false;
  std::atomic<int> ran_after = 0;
  {
    Lane lane("test-stop", 1);
    lane.Post([] { throw std::runtime_error("boom"); });
    lane.Post([&] {
      started = true;
      while (!ThisTaskStop().stop_requested())
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      saw_stop = true;
    });
    lane.Post([&] { ++ran_after; });
    while (!started) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(saw_stop);
  CHECK(ran_after == 0);
}

TEST_CASE("a cancel outlives a nested cancellable step") {
  std::stop_source outer;
  outer.request_stop();
  bool inside = false;
  bool after = false;
  RunCancellable(outer.get_token(), [&] {
    RunCancellable(std::stop_token(), [&] { inside = ThisTaskCancelled(); });
    after = ThisTaskCancelled();
  });
  CHECK(inside);  // the job's cancel is seen inside the step too
  CHECK(after);
}
