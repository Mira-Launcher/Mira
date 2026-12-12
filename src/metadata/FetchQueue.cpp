#include "metadata/FetchQueue.h"

#include <algorithm>
#include <format>
#include <memory>

#include "api/ErrorCodes.h"
#include "core/Log.h"
#include "metadata/MetadataFetcher.h"

namespace mira::metadata {

FetchQueue::~FetchQueue() {
  // Finishes what's running, drops the rest: a shutdown mid bulk refresh
  // shouldn't wait out hundreds of fetches.
  std::lock_guard lock(mutex_);
  stopping_ = true;
}

void FetchQueue::Enqueue(const config::Config& config, api::EventBus& events, model::Game game,
                         bool force, bool announce, Done done) {
  if (!force && !config.GetBool("metadata.fetch")) return;
  std::lock_guard lock(mutex_);
  const auto waiting = std::find_if(games_.begin(), games_.end(),
                                    [&game](const Job& job) { return job.game.id == game.id; });
  if (waiting != games_.end()) {
    // The newer record (a rename, a new SteamGridDB match) wins.
    waiting->game = std::move(game);
    waiting->announce = waiting->announce || announce;
    if (done) waiting->done.push_back(std::move(done));
    return;
  }
  Job job{std::move(game), Kind::Full, {}, announce, {}};
  if (done) job.done.push_back(std::move(done));
  games_.push_back(std::move(job));
  StartWorkers(config, events);
}

void FetchQueue::EnqueueNew(const config::Config& config, api::EventBus& events, model::Game game) {
  Done done;
  if (new_game_hook_) {
    done = [this, id = game.id](bool ok) {
      if (ok) new_game_hook_(id);
    };
  }
  Enqueue(config, events, std::move(game), /*force=*/false, /*announce=*/false, std::move(done));
}

int FetchQueue::EnqueueTitles(const config::Config& config, api::EventBus& events,
                              std::vector<model::Game> titles) {
  std::vector<model::Game> others;
  std::vector<model::Game> steam;
  {
    std::lock_guard lock(mutex_);
    for (model::Game& title : titles) {
      if (Queued(title.id)) continue;
      (title.runner_ref.starts_with("steam:") ? steam : others).push_back(std::move(title));
    }
    for (std::size_t at = 0; at < steam.size(); at += kSteamBatch) {
      Job job{steam[at], Kind::SteamTitles, {}, /*announce=*/false, {}};
      job.batch.assign(
          steam.begin() + static_cast<std::ptrdiff_t>(at),
          steam.begin() + static_cast<std::ptrdiff_t>(std::min(steam.size(), at + kSteamBatch)));
      titles_.push_back(std::move(job));
    }
  }
  return static_cast<int>(steam.size()) +
         EnqueueLow(config, events, std::move(others), Kind::Title);
}

std::vector<std::string> FetchQueue::Ids(const Job& job) {
  if (job.batch.empty()) return {job.game.id};
  std::vector<std::string> ids;
  for (const model::Game& game : job.batch) ids.push_back(game.id);
  return ids;
}

bool FetchQueue::Queued(const std::string& id) const {
  return std::any_of(titles_.begin(), titles_.end(), [&id](const Job& job) {
    return job.game.id == id ||
           std::any_of(job.batch.begin(), job.batch.end(),
                       [&id](const model::Game& game) { return game.id == id; });
  });
}

int FetchQueue::EnqueueStale(const config::Config& config, api::EventBus& events,
                             std::vector<model::Game> games) {
  return EnqueueLow(config, events, std::move(games), Kind::Details);
}

int FetchQueue::EnqueueLow(const config::Config& config, api::EventBus& events,
                           std::vector<model::Game> games, Kind kind) {
  std::lock_guard lock(mutex_);
  int queued = 0;
  for (model::Game& game : games) {
    if (Queued(game.id)) continue;
    titles_.push_back({std::move(game), kind, {}, /*announce=*/false, {}});
    ++queued;
  }
  StartWorkers(config, events);
  return queued;
}

void FetchQueue::WaitIdle() {
  std::unique_lock lock(mutex_);
  idle_.wait(lock, [this] { return games_.empty() && titles_.empty() && running_ == 0; });
}

void FetchQueue::StartWorkers(const config::Config& config, api::EventBus& events) {
  const int wanted =
      std::min<int>(kWorkers, static_cast<int>(games_.size() + titles_.size()) + running_);
  for (; workers_ < wanted; ++workers_) {
    threads_.Post([this, &config, &events] { Work(config, events); });
  }
}

std::string FetchQueue::SteamAppid(const Job& job) {
  if (job.kind != Kind::Full && job.kind != Kind::Details) return {};
  constexpr std::string_view kPrefix = "steam:";
  if (!job.game.runner_ref.starts_with(kPrefix)) return {};
  std::string appid = job.game.runner_ref.substr(kPrefix.size());
  const bool numeric = !appid.empty() && appid.size() < 18 &&
                       std::ranges::all_of(appid, [](char c) { return c >= '0' && c <= '9'; });
  return numeric ? appid : std::string();
}

std::vector<std::pair<std::string, std::string>> FetchQueue::ClaimSteamPeers(const Job& job) {
  std::vector<std::pair<std::string, std::string>> peers;
  if (SteamAppid(job).empty()) return peers;
  for (std::deque<Job>* queue : {&games_, &titles_}) {
    for (Job& waiting : *queue) {
      if (peers.size() + 1 == kSteamBatch) return peers;
      if (waiting.items || waiting.claimed) continue;
      const std::string appid = SteamAppid(waiting);
      if (appid.empty()) continue;
      waiting.claimed = true;
      peers.emplace_back(waiting.game.id, appid);
    }
  }
  return peers;
}

void FetchQueue::ShareSteamItems(const config::Config& config, api::EventBus& events, Job& job,
                                 const std::vector<std::pair<std::string, std::string>>& peers) {
  std::vector<std::string> appids = {SteamAppid(job)};
  for (const auto& [id, appid] : peers) appids.push_back(appid);
  const auto items = std::make_shared<const SteamItems>(FetchSteamItems(appids));
  job.items = items;
  std::lock_guard lock(mutex_);
  for (std::deque<Job>* queue : {&games_, &titles_}) {
    for (Job& waiting : *queue) {
      // Only this request's games: another worker may be asking for others meanwhile.
      if (!waiting.claimed || std::ranges::none_of(peers, [&](const auto& peer) {
            return peer.first == waiting.game.id;
          }))
        continue;
      waiting.claimed = false;
      waiting.items = items;
    }
  }
  StartWorkers(config, events);  // the claimed games can run now
}

void FetchQueue::Work(const config::Config& config, api::EventBus& events) {
  for (;;) {
    Job job;
    std::vector<std::pair<std::string, std::string>> peers;  // {game id, appid} waiting with it
    {
      std::lock_guard lock(mutex_);
      // A game already running waits its turn, so two workers never write one game's files.
      std::deque<Job>* from = nullptr;
      std::deque<Job>::iterator next;
      if (!stopping_) {
        for (std::deque<Job>* queue : {&games_, &titles_}) {
          next = std::find_if(queue->begin(), queue->end(), [this](const Job& waiting) {
            return !waiting.claimed &&
                   std::ranges::none_of(Ids(waiting), [this](const std::string& id) {
                     return running_ids_.contains(id);
                   });
          });
          if (next != queue->end()) {
            from = queue;
            break;
          }
        }
      }
      if (!from) {
        --workers_;
        idle_.notify_all();
        return;
      }
      job = std::move(*next);
      from->erase(next);
      for (const std::string& id : Ids(job)) running_ids_.insert(id);
      ++running_;
      if (!job.items) peers = ClaimSteamPeers(job);
    }
    if (!peers.empty()) ShareSteamItems(config, events, job, peers);
    bool ok = false;
    try {
      // A catalog title isn't in the library; one that was and is gone by the end was removed.
      const bool was_wanted = job.kind != Kind::SteamTitles && wanted_ && wanted_(job.game.id);
      ok = Run(config, events, job);
      const bool library_job = job.kind == Kind::Full || job.kind == Kind::Details ||
                               (job.kind == Kind::Title && was_wanted);
      if (library_job && wanted_ && !wanted_(job.game.id)) cache_.Remove(job.game.id);
    } catch (const std::exception& error) {
      log::Warn("metadata fetch threw for {}: {}", job.game.id, error.what());
    }
    for (const Done& done : job.done) {
      try {
        done(ok);
      } catch (const std::exception& error) {
        log::Warn("metadata fetch callback threw for {}: {}", job.game.id, error.what());
      }
    }
    std::lock_guard lock(mutex_);
    for (const std::string& id : Ids(job)) running_ids_.erase(id);
    --running_;
    idle_.notify_all();
  }
}

bool FetchQueue::Run(const config::Config& config, api::EventBus& events, const Job& job) {
  const model::Game& game = job.game;
  if (job.kind == Kind::SteamTitles) {
    const std::vector<Result<void>> results = FetchSteamTitles(config, cache_, job.batch);
    for (std::size_t i = 0; i < job.batch.size(); ++i) {
      const model::Game& title = job.batch[i];
      if (results[i]) {
        events.Publish("library.artwork_ready",
                       {{"source", title.source}, {"ref", title.source_ref}});
      } else {
        events.Publish("library.artwork_failed",
                       api::FailedEvent({{"source", title.source}, {"ref", title.source_ref}},
                                        results[i].error()));
      }
    }
    return true;
  }
  if (job.kind == Kind::Details) {
    if (const Result<void> refreshed = RefreshDetails(config, cache_, game, job.items.get());
        !refreshed) {
      log::Debug("couldn't refresh {}'s details: {}", game.id, refreshed.error().message);
      return false;
    }
    events.Publish("game.metadata_ready", {{"id", game.id}});
    return true;
  }
  if (job.kind == Kind::Title) {
    if (const Result<void> fetched = FetchTitle(config, cache_, game); !fetched) {
      log::Debug("no cover for {} {}: {}", game.source, game.source_ref, fetched.error().message);
      events.Publish(
          "library.artwork_failed",
          api::FailedEvent({{"source", game.source}, {"ref", game.source_ref}}, fetched.error()));
      return false;
    }
    events.Publish("library.artwork_ready", {{"source", game.source}, {"ref", game.source_ref}});
    return true;
  }

  if (auto fetched = Fetch(config, cache_, game, job.items.get()); !fetched) {
    const Error& error = fetched.error();
    // Expected on every start without a SteamGridDB key, so not a warning then.
    if (error.code == codes::kNoSteamgriddbKey)
      log::Debug("metadata fetch failed for {}: {}", game.id, error.message);
    else
      log::Warn("metadata fetch failed for {}: {}", game.id, error.message);
    events.Publish("game.metadata_failed", api::FailedEvent({{"id", game.id}}, error));
    if (job.announce && fetched.error().code != codes::kNoSteamgriddbKey) {
      events.PublishNotification(
          model::NotifyLevel::Warning,
          std::format("No metadata found for \"{}\": {}", game.name,
                      fetched.error().message.empty() ? "nothing matched this game"
                                                      : fetched.error().message),
          {{"game_id", game.id}});
    }
    return false;
  }
  events.Publish("game.metadata_ready", {{"id", game.id}});
  return true;
}

}  // namespace mira::metadata
