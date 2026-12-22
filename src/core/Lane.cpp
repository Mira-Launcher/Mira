#include "core/Lane.h"

#include <chrono>
#include <exception>

#include "core/Log.h"
#include "core/Memory.h"

namespace mira {
namespace {
thread_local std::stop_token current_stop;
thread_local std::stop_token current_cancel;
}  // namespace

bool Guarded(std::string_view what, const std::function<void()>& body) {
  try {
    body();
    return true;
  } catch (const std::exception& error) {
    log::Error("{} threw: {}", what, error.what());
  } catch (...) {
    log::Error("{} threw a non-std exception", what);
  }
  return false;
}

std::stop_token ThisTaskStop() {
  return current_stop;
}

bool ThisTaskCancelled() {
  return current_cancel.stop_requested();
}

void RunCancellable(std::stop_token cancel, const std::function<void()>& body) {
  std::stop_source either;
  const std::stop_token outer = current_stop;
  const std::stop_callback on_shutdown(outer, [&either] { either.request_stop(); });
  const std::stop_callback on_cancel(cancel, [&either] { either.request_stop(); });
  struct Restore {
    std::stop_token stop;
    std::stop_token cancel;  // an outer RunCancellable's
    ~Restore() {
      current_stop = stop;
      current_cancel = cancel;
    }
  } restore{outer, current_cancel};
  // This step's cancel or the job's around it, which a nested step mustn't hide.
  std::stop_source cancelled;
  const std::stop_callback on_outer_cancel(restore.cancel,
                                           [&cancelled] { cancelled.request_stop(); });
  const std::stop_callback on_own_cancel(cancel, [&cancelled] { cancelled.request_stop(); });
  current_stop = either.get_token();
  current_cancel = cancelled.get_token();
  body();
}

Lane::Lane(std::string name, int workers, std::chrono::milliseconds idle_exit)
    : name_(std::move(name)), max_workers_(workers), idle_exit_(idle_exit) {}

Lane::~Lane() {
  Stop();
}

void Lane::Post(std::function<void()> task) {
  std::list<Worker> finished;
  std::lock_guard lock(mutex_);
  if (stopped_) return;
  for (auto it = workers_.begin(); it != workers_.end();) {
    auto next = std::next(it);
    if (it->done) finished.splice(finished.end(), workers_, it);
    it = next;
  }
  queue_.push_back(std::move(task));
  if (live_ - busy_ < static_cast<int>(queue_.size()) && live_ < max_workers_) {
    Worker& worker = workers_.emplace_back();
    ++live_;
    worker.thread = std::jthread([this, &worker](std::stop_token stop) { Work(stop, &worker); });
  }
  wake_.notify_one();
  // `finished` joins here, after their threads already returned under the lock.
}

void Lane::Work(std::stop_token stop, Worker* self) {
  current_stop = stop;
  std::unique_lock lock(mutex_);
  while (true) {
    if (!wake_.wait_for(lock, stop, idle_exit_, [this] { return !queue_.empty(); })) {
      if (stop.stop_requested()) return;
      self->done = true;
      --live_;
      lock.unlock();
      // Quiet for a while: hand what the work freed back to the system.
      core::TrimHeap();
      return;
    }
    std::function<void()> task = std::move(queue_.front());
    queue_.pop_front();
    ++busy_;
    lock.unlock();
    Guarded(name_, task);
    lock.lock();
    --busy_;
    if (queue_.empty() && busy_ == 0) idle_.notify_all();
  }
}

void Lane::Stop() {
  std::list<Worker> workers;
  {
    std::lock_guard lock(mutex_);
    stopped_ = true;
    queue_.clear();
    workers = std::move(workers_);
  }
  for (Worker& worker : workers) worker.thread.request_stop();
  workers.clear();  // joins
}

int Lane::Workers() {
  std::lock_guard lock(mutex_);
  return live_;
}

void Lane::WaitIdle() {
  std::unique_lock lock(mutex_);
  idle_.wait(lock, [this] { return queue_.empty() && busy_ == 0; });
}

}  // namespace mira
