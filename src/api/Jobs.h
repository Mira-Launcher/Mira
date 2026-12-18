#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <initializer_list>
#include <json.hpp>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include "api/EventBus.h"
#include "core/Lane.h"
#include "core/Result.h"

namespace mira::api {

// Work too long to hold an HTTP request open for (a scan, an import, moving
// or deleting games): the request answers 202 with the job's id at once, and
// the outcome arrives as events, or from GET /v1/jobs/{id} for a client that
// wasn't listening.
//
// A job's record is the shared progress record (core/Operation.h: state, done, total, unit,
// message, cancellable) with its target and label; state is running, finished, failed or
// cancelled. Events: job.started {id, kind, target, label}, job.progress {id, done, total, unit,
// message}, then job.finished {id, kind, target, result} or job.failed {id, kind, target, error:
// {code, message, hint?, fix?}}, whose code is "cancelled" (and the job's state too) when a stop
// was asked for, whatever the work returned. job.progress carries "cancellable": false once the
// work says it can't be stopped, and "cancel_loses" once it says what a cancel would lose.
class JobRegistry {
 public:
  // What a job's work gets: a way to say how far along it is.
  class Progress {
   public:
    Progress(JobRegistry& registry, std::string id) : registry_(registry), id_(std::move(id)) {}
    // `unit` says what done and total count.
    void Report(int done, int total, const std::string& message = std::string(),
                const std::string& unit = "items");
    // Work that can't stop part way (a delete, an import) says so as it starts: a cancel then
    // errs not_cancellable, and clients don't offer one. Queued, it can still be cancelled.
    void Uncancellable();
    // Work whose cancel loses something says what as it starts (a sentence, see
    // ILibrarySource::CancelLoses), so clients ask before cancelling it.
    void CancelLoses(const std::string& what);

   private:
    // Sets `key` on the job's record and says so in a job.progress that names the job.
    void Mark(const char* key, const nlohmann::json& value);
    JobRegistry& registry_;
    std::string id_;
  };
  using Work = std::function<Result<nlohmann::json>(Progress& progress)>;

  explicit JobRegistry(EventBus& events) : events_(events) {}

  // A valid job token from a client: letters, digits, '-' and '_', 1-64 long.
  static bool IsValidId(const std::string& id);

  // Starts `work` in the background and returns its id: `requested` when the
  // client picked one (so it can listen before this reply lands), else a new
  // one. `label` is a human name for it ("Scanning your library"). Runs on `lane` when given, so
  // work that must not overlap (winetricks in one prefix) shares one, else on the registry's own.
  // Work cancelled before its turn never runs; `cancelled` runs instead, to undo what was set up
  // when it was queued.
  std::string Start(const std::string& kind, const std::string& target, const std::string& label,
                    Work work, const std::string& requested = std::string(), Lane* lane = nullptr,
                    std::function<void()> cancelled = {});

  // The job as GET /v1/jobs/{id} shows it, while running and for a while after.
  std::optional<nlohmann::json> Find(const std::string& id) const;

  // Stops a running job: the processes it runs are killed and it ends cancelled, as job.failed
  // with code "cancelled". Err job_not_found, not_running or not_cancellable.
  Result<void> Cancel(const std::string& id);
  // How many jobs are still running.
  int RunningCount() const;
  // The running jobs as GET /v1/jobs/{id} shows them.
  nlohmann::json Running() const;
  // The running job for `target`, of one of `kinds` when given.
  std::optional<std::string> RunningFor(const std::string& target,
                                        std::initializer_list<std::string_view> kinds = {}) const;

 private:
  void Update(const std::string& id, const std::function<void(nlohmann::json&)>& change);
  std::map<std::string, std::stop_source> cancels_;  // running jobs, under mutex_

  EventBus& events_;
  mutable std::mutex mutex_;
  std::deque<nlohmann::json> jobs_;  // newest last, capped
  std::uint64_t next_ = 0;
  Lane queue_{"jobs", 4};  // declared last: joined before the rest go
};

}  // namespace mira::api
