#include "api/Jobs.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <exception>
#include <format>

#include "api/ErrorCodes.h"
#include "core/Log.h"

namespace mira::api {
namespace {

using nlohmann::json;

// Finished jobs kept for GET /v1/jobs/{id}, oldest dropped first.
constexpr std::size_t kKeptJobs = 100;

}  // namespace

bool JobRegistry::IsValidId(const std::string& id) {
  return !id.empty() && id.size() <= 64 && std::ranges::all_of(id, [](unsigned char c) {
    return std::isalnum(c) || c == '-' || c == '_';
  });
}

void JobRegistry::Progress::Report(int done, int total, const std::string& message,
                                   const std::string& unit) {
  json progress = json::object();
  registry_.Update(id_, [&](json& job) {
    job["done"] = done;
    job["total"] = total;
    job["unit"] = unit;
    job["message"] = message;
    progress = {{"kind", job["kind"]}, {"target", job["target"]}};
  });
  progress.update(
      {{"id", id_}, {"done", done}, {"total", total}, {"unit", unit}, {"message", message}});
  registry_.events_.Publish("job.progress", std::move(progress));
}

void JobRegistry::Progress::Uncancellable() {
  Mark("cancellable", false);
}

void JobRegistry::Progress::CancelLoses(const std::string& what) {
  Mark("cancel_loses", what);
}

void JobRegistry::Progress::Mark(const char* key, const json& value) {
  json progress = json::object();
  registry_.Update(id_, [&](json& job) {
    job[key] = value;
    for (const char* field : {"kind", "target", "done", "total", "unit", "message"})
      progress[field] = job[field];
  });
  progress["id"] = id_;
  progress[key] = value;
  registry_.events_.Publish("job.progress", std::move(progress));
}

std::string JobRegistry::Start(const std::string& kind, const std::string& target,
                               const std::string& label, Work work, const std::string& requested,
                               Lane* lane, std::function<void()> cancelled) {
  std::string id;
  {
    std::lock_guard lock(mutex_);
    const bool taken = std::ranges::any_of(
        jobs_, [&](const json& job) { return job.value("id", "") == requested; });
    id = (IsValidId(requested) && !taken)
             ? requested
             : std::format("{}-{}-{}", kind,
                           std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count(),
                           next_++);
    jobs_.push_back({{"id", id},
                     {"kind", kind},
                     {"target", target},
                     {"label", label},
                     {"state", "running"},
                     {"done", 0},
                     {"total", 0},
                     {"unit", ""},
                     {"message", ""},
                     {"cancellable", true}});
    cancels_[id] = std::stop_source();
    // Oldest ended job first: a running one must stay findable.
    while (jobs_.size() > kKeptJobs) {
      const auto ended = std::ranges::find_if(
          jobs_, [](const json& job) { return job.value("state", "") != "running"; });
      if (ended == jobs_.end()) break;
      jobs_.erase(ended);
    }
  }
  const json identity = {{"id", id}, {"kind", kind}, {"target", target}};
  json started = identity;
  started["label"] = label;
  events_.Publish("job.started", started);

  (lane != nullptr ? *lane : queue_)
      .Post([this, id, identity, work = std::move(work), cancelled = std::move(cancelled)] {
        Progress progress(*this, id);
        std::stop_source cancel;
        {
          std::lock_guard lock(mutex_);
          cancel = cancels_[id];
        }
        Result<json> result;
        // Caught here so the job still ends: the queue would only log it.
        RunCancellable(cancel.get_token(), [&] {
          try {
            if (cancel.stop_requested()) {  // cancelled while it waited its turn
              if (cancelled) cancelled();
              result = std::unexpected(Error{"cancelled", "Cancelled", "", {}});
              return;
            }
            result = work(progress);
          } catch (const std::exception& e) {
            result = std::unexpected(Error{"internal_error", e.what(), "", {}});
          }
        });
        {
          std::lock_guard lock(mutex_);
          cancels_.erase(id);
        }
        // A stop asked for while it ran ends it cancelled, however the work ended: one that
        // returned early with what it had done is not a finished job. Its result stays on the job.
        const bool cancelled_job = cancel.stop_requested();
        json partial;
        if (cancelled_job) {
          if (result) partial = *result;
          result = std::unexpected(Error{"cancelled", "Cancelled", "", {}});
        }
        json event = identity;
        if (result) {
          event["result"] = *result;
          Update(id, [&](json& job) {
            job["state"] = "finished";
            job["result"] = *result;
          });
          events_.Publish("job.finished", std::move(event));
        } else {
          log::Warn("{} {} failed: {}", identity.value("kind", ""), identity.value("target", ""),
                    result.error().message);
          event["error"] = ErrorJson(result.error());
          Update(id, [&](json& job) {
            job["state"] = cancelled_job ? "cancelled" : "failed";
            job["error"] = ErrorJson(result.error());
            if (!partial.is_null()) job["result"] = partial;
          });
          events_.Publish("job.failed", std::move(event));
        }
      });
  return id;
}

Result<void> JobRegistry::Cancel(const std::string& id) {
  std::lock_guard lock(mutex_);
  if (const auto found = cancels_.find(id); found != cancels_.end()) {
    const auto job =
        std::ranges::find_if(jobs_, [&](const json& entry) { return entry.value("id", "") == id; });
    if (job != jobs_.end() && !job->value("cancellable", true))
      return Err("not_cancellable", "it can't be stopped part way", "Wait for it to finish.");
    found->second.request_stop();
    return {};
  }
  const bool known =
      std::ranges::any_of(jobs_, [&](const json& job) { return job.value("id", "") == id; });
  return known ? Err(codes::kNotRunning, "the job has already ended")
               : Err(codes::kJobNotFound, "no such job");
}

int JobRegistry::RunningCount() const {
  std::lock_guard lock(mutex_);
  return static_cast<int>(std::ranges::count_if(
      jobs_, [](const json& job) { return job.value("state", "") == "running"; }));
}

json JobRegistry::Running() const {
  std::lock_guard lock(mutex_);
  json running = json::array();
  for (const json& job : jobs_) {
    if (job.value("state", "") == "running") running.push_back(job);
  }
  return running;
}

std::optional<std::string> JobRegistry::RunningFor(
    const std::string& target, std::initializer_list<std::string_view> kinds) const {
  std::lock_guard lock(mutex_);
  for (const json& job : jobs_) {
    if (job.value("target", "") == target && job.value("state", "") == "running" &&
        (kinds.size() == 0 || std::ranges::contains(kinds, job.value("kind", ""))))
      return job.value("id", "");
  }
  return std::nullopt;
}

std::optional<json> JobRegistry::Find(const std::string& id) const {
  std::lock_guard lock(mutex_);
  const auto found =
      std::ranges::find_if(jobs_, [&](const json& job) { return job.value("id", "") == id; });
  if (found == jobs_.end()) return std::nullopt;
  return *found;
}

void JobRegistry::Update(const std::string& id, const std::function<void(json&)>& change) {
  std::lock_guard lock(mutex_);
  const auto found =
      std::ranges::find_if(jobs_, [&](const json& job) { return job.value("id", "") == id; });
  if (found != jobs_.end()) change(*found);
}

}  // namespace mira::api
