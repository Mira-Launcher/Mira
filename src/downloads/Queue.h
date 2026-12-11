#pragma once

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <json.hpp>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "api/EventBus.h"
#include "config/Config.h"
#include "core/Lane.h"
#include "core/Operation.h"
#include "core/Result.h"
#include "downloads/Aria2.h"
#include "downloads/Links.h"
#include "store/GameStore.h"

namespace mira::downloads {

struct QueuedFile {
  std::string url;
  std::string name;
  std::string source;
  std::string gid;  // while aria2 has it
  FileStatus status;
  std::vector<std::string> mirrors = {};  // more addresses of this same file
};

// The same file pasted from several hosts is one file with mirrors: same name, and sizes that don't
// disagree, from different hosts. A different file with the same name gets a name of its own.
std::vector<QueuedFile> MergeMirrors(std::vector<QueuedFile> files);

// One game's links. Downloaded into a hidden folder in the first Mira folder, extracted there, then
// moved into that Mira folder, where the normal sorting and install take over.
struct Download {
  std::string id;
  std::string name;
  bool name_guessed = false;  // none was given: guessed from the link, then from the files
  std::string folder;         // the Mira folder it's downloaded in, and goes into
  std::string destination;    // a library or Mira folder picked for it instead; empty for `folder`
  std::vector<std::string> links;
  std::string game_id;  // the removed game it brings back, or the store game it installs
  // A store's install: the links are mirrors of one game, the first that works is used, and the
  // game goes into this folder (over what's there, for an update) instead of the Mira folder.
  std::string target;
  // The game's page on its store, offered when none of the links work. Empty when there's none.
  std::string page;
  // queued, resolving, service, downloading, paused, retrying, extracting, password, failed, done
  std::string state;
  Error error;
  // Something that will slow it down, said before it does (Pixeldrain's daily limit). Empty when
  // nothing will.
  Error note;
  std::vector<QueuedFile> files;
  std::string password;           // tried first; from the confirm step or the prompt
  bool use_service = false;       // a direct download failed: get everything through the service
  std::vector<std::string> jobs;  // what the service is fetching for this one
  std::string service;            // that service's name
  double service_progress = 0;    // 0 to 1, over `jobs`
  bool polling = false;
  std::int64_t retry_at = 0;  // retrying: when it's queued again, in seconds since the epoch
  int retries = 0;            // network failures in a row
};

// Runs the download queue. Survives restarts: it's saved on every state change, and what was in
// flight starts again, continuing what aria2 already wrote.
class Queue {
 public:
  Queue(config::Config& config, store::GameStore& games, api::EventBus& events);
  ~Queue();

  void Start();

  nlohmann::json List() const;
  // Every download not yet finished, as shared progress records.
  std::vector<Operation> Running() const;
  // The files `links` stand for, for the confirm step: their names, sizes and sources.
  Result<nlohmann::json> Check(const std::vector<std::string>& links) const;
  // An empty name is guessed from what's downloaded, an empty folder is the default Mira folder.
  // With `game_id`, the game found in it comes back as that removed game.
  Result<nlohmann::json> Add(const std::string& name, const std::vector<std::string>& links,
                             const std::string& password, const std::string& folder = {},
                             const std::string& game_id = {});
  // A store install of `game_id` from `mirrors`, links to the same game tried in order, placed in
  // `target`. `page` is the game's page on its store.
  Result<nlohmann::json> AddInto(const std::string& name, const std::vector<std::string>& mirrors,
                                 const std::string& game_id, const std::filesystem::path& target,
                                 const std::string& page = {});
  // The unfinished download bringing back the removed game `game_id`, started again if it failed;
  // nullopt when there's none.
  std::optional<nlohmann::json> ForGame(const std::string& game_id);
  // One download as the API shows it, nullopt once it's gone from the list.
  std::optional<nlohmann::json> Get(const std::string& id) const;
  Result<void> Pause(const std::string& id);
  Result<void> Resume(const std::string& id);
  // Removes it and everything it downloaded. A finished one only leaves the list.
  Result<void> Remove(const std::string& id);
  // Removes the unfinished downloads of `game_id` that aren't extracting yet, for a removed game.
  void CancelForGame(const std::string& game_id);
  // Moves a queued one ahead of the others waiting.
  Result<void> MoveToFront(const std::string& id);
  // Tries `password` on one waiting for it, or keeps it for when it's downloaded; download.changed
  // says how it went.
  Result<void> SubmitPassword(const std::string& id, const std::string& password);
  // Renames one not yet extracted, or picks where it goes: a library or Mira folder ("" for the
  // usual). Not for a store's install, whose folder is the store's.
  Result<void> Edit(const std::string& id, const std::optional<std::string>& name,
                    const std::optional<std::string>& destination);
  // Starts a failed one again.
  Result<void> Retry(const std::string& id);
  // Starts it again through the download service, dropping what it downloaded directly.
  Result<void> UseService(const std::string& id);

  std::vector<std::string> Passwords() const;
  Result<void> SetPasswords(const std::vector<std::string>& passwords);
  void RememberPassword(const std::string& password);

 private:
  void Run(std::stop_token stop);
  void Tick();
  void StartNext();
  void PollFiles(Download& download, const std::vector<Result<FileStatus>>& statuses);
  void Fetch(const std::string& id);
  // A store install's mirrors: the files of the first one that works, or the job a service took.
  // The download's note about how fast its files will come (Download::note).
  Error NoteFor(const std::string& id, const std::vector<QueuedFile>& files) const;
  void FetchFirstMirror(const std::vector<std::string>& links, bool use_service,
                        std::vector<QueuedFile>& files, std::vector<std::string>& jobs,
                        Error& failure) const;
  void PollService(const std::string& id);
  void StartFiles(Download& download);
  void Finish(const std::string& id);
  // Extracts and places the game, then keeps the archives when asked to.
  Result<void> Extract(const Download& download, const std::filesystem::path& dir);
  // Extracts each of `archives` into `into` with the first password that opens it.
  Result<void> ExtractInto(const Download& download,
                           const std::vector<std::filesystem::path>& archives,
                           const std::filesystem::path& into);
  void NoteOrigin(const Download& download, const std::filesystem::path& placed);
  Result<void> ExtractAndPlace(const Download& download, const std::filesystem::path& dir);
  Result<void> Place(const Download& download, const std::filesystem::path& dir,
                     const std::filesystem::path& content);
  Result<void> PlaceInTarget(const Download& download, const std::filesystem::path& content);
  void SetState(Download& download, std::string state, Error error = {});
  // Fails it, or on a network error waits and tries again by itself, continuing what's on disk.
  void Fail(Download& download, Error error);
  // Stops and forgets its aria2 downloads; their files stay.
  void DropFiles(Download& download);
  bool HasRoom() const;
  Download* FindLocked(const std::string& id);
  void Announce(const Download& download);
  void Save();
  // The Mira folder it goes into, and its work folder there.
  std::filesystem::path HomeOf(const Download& download) const;
  std::filesystem::path WorkDir(const Download& download) const;

  config::Config& config_;
  store::GameStore& games_;
  api::EventBus& events_;
  mutable std::mutex mutex_;
  std::condition_variable_any changed_;  // every Announce: Run waits on it while idle
  std::vector<Download> downloads_;
  Aria2 aria2_;
  std::int64_t applied_limit_ = -1;
  int ticks_ = 0;
  Lane work_{"downloads", 4};
  std::jthread thread_;
};

// For the API; `state` is the download's own (queued, resolving, ..., password, done).
nlohmann::json ToJson(const Download& download);
// The same as the shared progress record, with state queued, running, paused, finished or failed.
Operation ToOperation(const Download& download);

}  // namespace mira::downloads
