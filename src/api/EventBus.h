#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <json.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core/Result.h"
#include "model/Types.h"

namespace mira::api {

// In-memory pub/sub for everything the frontend needs to react to: a game
// detected, provisioning progress, a launch starting. Kept in a capped ring
// buffer rather than persisted: SSE reconnect-and-replay only needs to
// survive the *frontend* restarting, not the daemon, so there is nothing to
// gain from writing every event to disk.
// An event as the ring keeps it, shared by every subscriber that reads it. Immutable once
// published; a refilter replaces it with a new one.
class StoredEvent : public model::Event {
 public:
  explicit StoredEvent(model::Event event) : model::Event(std::move(event)) {}
  // The event as one SSE frame, built on first use (so one with no stream reading it never pays
  // for the text) and then shared. The payload stays as json too, for the in-process readers
  // (Since, tests) and because the frame can't be turned back into it.
  const std::string& Frame() const;

 private:
  mutable std::once_flag framed_;
  mutable std::string frame_;
};

class EventBus {
 public:
  // Ids start from the clock, not 1, so a client resuming with an id from
  // before a mirad restart still receives the new daemon's events.
  explicit EventBus(size_t capacity = 500);

  // Assigns the next monotonic id and appends to the ring buffer, waking any
  // blocked subscriber. Thread-safe; called from any thread.
  model::Event Publish(std::string type, nlohmann::json payload);

  // Publishes a "notification" event: the frontend's cue to show a toast or
  // system notification, with the message already decided here rather than
  // reconstructed from other events client-side.
  model::Event PublishNotification(model::NotifyLevel level, std::string message,
                                   nlohmann::json extra = nlohmann::json::object());

  // Blocks until an event past `after_id` exists or `timeout` elapses,
  // whichever comes first. The SSE handler's entire read loop is one call to
  // this: real events are delivered with no added latency, and the bounded
  // timeout is only there so a connection whose client vanished without
  // closing cleanly gets periodically checked rather than parking its thread
  // forever. That check is not an idle-budget wakeup, and it only runs for the
  // lifetime of an actual open connection. Returns null on timeout or if
  // `stop` is set concurrently (shutdown); the caller distinguishes the two
  // via `stop`.
  std::shared_ptr<const StoredEvent> WaitNext(std::int64_t after_id, const std::atomic<bool>& stop,
                                              std::chrono::milliseconds timeout);

  // Wakes every WaitNext, so one whose `stop` was just set returns at once.
  void WakeWaiters();

  // Events strictly after `after_id`, for a client reconnecting with
  // Last-Event-ID. May be a partial replay if the id has aged out of the
  // buffer; the frontend is expected to re-fetch state wholesale in that case.
  std::vector<model::Event> Since(std::int64_t after_id) const;

  // The newest event's id, or 0 with none buffered: where a replay ends.
  std::int64_t LatestId() const;
  // The id before the next event's: where a client that has seen everything resumes.
  std::int64_t ResumeId() const;

  // Runs on every game record an event carries (game.added, game.updated,
  // each of games.updated's), whoever published it, so every record comes
  // out the same shape. Empty clears it.
  void SetGameRecordHook(std::function<void(nlohmann::json& game)> hook);
  // Gives game.metadata_ready, game.metadata_failed and game.artwork_selected
  // the game's `art`, as its record would show it now. Empty clears it.
  void SetArtHook(std::function<nlohmann::json(const std::string& id)> hook);

  // Runs on every event before it's kept, after the hooks above, and may rewrite it (its type too)
  // or drop it by returning false. `live` is false while Refilter replays buffered events, when it
  // must not publish. Empty clears it.
  using Filter = std::function<bool(std::string& type, nlohmann::json& payload, bool live)>;
  void SetFilter(Filter filter);
  // Runs the filter again over the buffered events, after what it drops changed. One it now drops
  // stays in place as a "concealed" event with no payload, so ids stay consecutive.
  void Refilter();

 private:
  // Applies the two hooks above to `payload`.
  void DecorateGames(const std::string& type, nlohmann::json& payload);

  std::mutex hook_mutex_;
  std::function<void(nlohmann::json& game)> game_hook_;
  std::function<nlohmann::json(const std::string& id)> art_hook_;
  Filter filter_;
  std::atomic<std::uint64_t> refilters_{0};  // Refilter runs so far
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::shared_ptr<const StoredEvent>> events_;
  std::int64_t next_id_;
  size_t capacity_;
};

// Adds an error's optional hint and fix to `out` (an error envelope or an event).
void AddHintAndFix(nlohmann::json& out, const Error& error);

// {code, message, hint?, fix?}: an error as every reply, event and job reports it. An empty
// message is filled from the code.
nlohmann::json ErrorJson(const Error& error);

// A *.failed event: `fields` plus the error's message (`error`), code, hint and
// fix; inside a cancelled job, just code "cancelled".
nlohmann::json FailedEvent(nlohmann::json fields, const Error& error);

}  // namespace mira::api
