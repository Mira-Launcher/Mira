#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "api/EventBus.h"
#include "config/Config.h"
#include "core/Lane.h"
#include "metadata/MetadataFetcher.h"
#include "model/Types.h"
#include "store/MetadataStore.h"

namespace mira::metadata {

// Every metadata and cover fetch, run by a few workers rather than a thread
// each: a scan or a bulk refresh queues hundreds at once, and that many
// parallel requests get Steam and SteamGridDB to rate-limit all of them.
// Tracked games go ahead of store titles, which a store page queues by the
// hundred. A game already waiting isn't queued twice.
class FetchQueue {
 public:
  explicit FetchQueue(store::MetadataStore& cache) : cache_(cache) {}
  ~FetchQueue();

  // A tracked game's full Fetch. `force` fetches even with metadata.fetch off, used
  // by the explicit refresh endpoint, where a user asking for a re-fetch
  // should work even with automatic fetching turned off. `announce`
  // publishes a "notification" event on failure. Set for a user-initiated
  // fetch, left off for a background/bulk one so a fresh scan's fetches
  // don't each pop one. Success needs none: the cover changes. `done` runs on
  // a worker once this game's fetch ends, with whether it worked; a fetch
  // dropped at shutdown never calls it.
  using Done = std::function<void(bool ok)>;
  void Enqueue(const config::Config& config, api::EventBus& events, model::Game game,
               bool force = false, bool announce = false, Done done = nullptr);
  // Enqueue for a game just added to the library: once its fetch works, the hook set with
  // OnNewGameFetched runs with its id (on a worker).
  void EnqueueNew(const config::Config& config, api::EventBus& events, model::Game game);
  // A game's fetch that ends after it was removed and forgotten leaves nothing behind.
  void KeepFor(std::function<bool(const std::string& id)> wanted) { wanted_ = std::move(wanted); }
  void OnNewGameFetched(std::function<void(const std::string& id)> hook) {
    new_game_hook_ = std::move(hook);
  }

  // Store titles not installed yet: details and a small cover (FetchTitle), Steam's in batches
  // (FetchSteamTitles). Each game is
  // synthetic: id "<source>-<ref>", the id it gets once installed. Publishes
  // library.artwork_ready/_failed ({source, ref}). Returns how many were
  // queued.
  int EnqueueTitles(const config::Config& config, api::EventBus& events,
                    std::vector<model::Game> titles);

  // Tracked games whose details are older than metadata.refresh_days: details only
  // (RefreshDetails), queued behind everything else. Publishes game.metadata_ready on success.
  int EnqueueStale(const config::Config& config, api::EventBus& events,
                   std::vector<model::Game> games);

  // Blocks until nothing is queued or running. For tests.
  void WaitIdle();

 private:
  enum class Kind { Full, Title, Details, SteamTitles };
  struct Job {
    model::Game game;
    Kind kind = Kind::Full;
    std::vector<model::Game> batch;  // SteamTitles: fetched together, `game` is the first
    bool announce = false;
    std::vector<Done> done;  // one per Enqueue merged into this job
    // Steam's store items for this and the Steam games queued with it, asked for in one request.
    // Lives until the last of those jobs is done.
    std::shared_ptr<const SteamItems> items = nullptr;
    bool claimed = false;  // waiting for a worker to share the items it's asking for
  };

  // Requests share connections, and a host that answers 429 is waited out, so six run at once.
  static constexpr int kWorkers = 6;
  static constexpr std::size_t kSteamBatch = 50;

  // The games a job writes: its batch's, else its own.
  static std::vector<std::string> Ids(const Job& job);
  // Whether a low-priority job has `id`. Needs mutex_.
  bool Queued(const std::string& id) const;
  int EnqueueLow(const config::Config& config, api::EventBus& events,
                 std::vector<model::Game> games, Kind kind);
  // The appid of a Steam game's Full or Details job, else empty.
  static std::string SteamAppid(const Job& job);
  // Marks the waiting Steam jobs (up to a request's worth with `job`) to wait for `job`'s
  // worker's batched request: {game id, appid} of each. Needs mutex_.
  std::vector<std::pair<std::string, std::string>> ClaimSteamPeers(const Job& job);
  // Asks Steam for `job`'s and its `peers`' items at once and hands them to each.
  void ShareSteamItems(const config::Config& config, api::EventBus& events, Job& job,
                       const std::vector<std::pair<std::string, std::string>>& peers);
  // Starts workers up to kWorkers while there's work for them. Needs mutex_.
  void StartWorkers(const config::Config& config, api::EventBus& events);
  void Work(const config::Config& config, api::EventBus& events);
  // Whether the fetch worked.
  bool Run(const config::Config& config, api::EventBus& events, const Job& job);

  store::MetadataStore& cache_;
  std::function<bool(const std::string& id)> wanted_;
  std::function<void(const std::string& id)> new_game_hook_;  // set before any fetch
  std::mutex mutex_;
  std::condition_variable idle_;
  std::deque<Job> games_;   // tracked games, first
  std::deque<Job> titles_;  // store titles and detail refreshes
  int workers_ = 0;
  int running_ = 0;
  std::set<std::string> running_ids_;
  std::atomic<bool> stopping_{false};
  Lane threads_{"metadata", kWorkers};  // last: joined before the rest is torn down
};

}  // namespace mira::metadata
