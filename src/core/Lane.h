#pragma once

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <list>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace mira {

// A named pool of at most `workers` threads running tasks in order. Threads start on first use and
// exit after `idle_exit` without work. Stop() drops queued tasks, signals running ones through
// ThisTaskStop() and joins them.
class Lane {
 public:
  Lane(std::string name, int workers,
       std::chrono::milliseconds idle_exit = std::chrono::seconds(30));
  ~Lane();
  Lane(const Lane&) = delete;
  Lane& operator=(const Lane&) = delete;

  void Post(std::function<void()> task);
  void Stop();
  // Blocks until nothing is queued or running. For tests.
  void WaitIdle();
  // Threads currently started and not yet exited. For tests.
  int Workers();

 private:
  struct Worker {
    std::jthread thread;
    bool done = false;
  };
  void Work(std::stop_token stop, Worker* self);

  std::string name_;
  int max_workers_;
  std::chrono::milliseconds idle_exit_;
  std::mutex mutex_;
  std::condition_variable_any wake_;
  std::condition_variable idle_;
  std::deque<std::function<void()>> queue_;
  int busy_ = 0;
  int live_ = 0;  // workers not done
  bool stopped_ = false;
  std::list<Worker> workers_;
};

// Runs `body`, logging what it throws under `what` instead of letting it end mirad: the outermost
// call of every thread, and of each pass of a thread that loops. False when it threw.
bool Guarded(std::string_view what, const std::function<void()>& body);

// The stop token of the Lane task running on this thread, or one that never stops elsewhere.
std::stop_token ThisTaskStop();

// Runs `body` with ThisTaskStop() also stopping once `cancel` does, for one
// job that can be cancelled on its own.
void RunCancellable(std::stop_token cancel, const std::function<void()>& body);
// Whether ThisTaskStop() stopped because the task was cancelled, not because mirad is shutting
// down.
bool ThisTaskCancelled();

}  // namespace mira
