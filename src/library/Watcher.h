#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>

#include "api/EventBus.h"
#include "config/Config.h"
#include "library/Drops.h"
#include "library/FoundArchives.h"
#include "library/UnclearMoves.h"
#include "metadata/FetchQueue.h"
#include "store/GameStore.h"

namespace mira::library {

class Scanner;

// Creates each missing library root that is inside $HOME, so the defaults
// under ~/Mira work on a fresh install. A root elsewhere may be an unmounted
// drive, so it's left missing.
void CreateMissingRoots(const config::Config& config);

// Watches every enabled library root and rescans automatically: "drop a
// folder in and it's picked up" without running `mira scan` by hand.
//
// One inotify watch per root and per sorting folder in it (.hidden, a folder
// tag's folder), non-recursive. A new directory is debounced
// (rescanned once its size is unchanged for `scan.delay_s`) rather than
// scanned mid-copy. epoll_wait blocks with no timeout except while a
// directory is being watched for size stability.
//
// Runs on its own thread (Run() blocks); Stop() unblocks it via an eventfd,
// safe to call from any other thread.
class Watcher {
 public:
  Watcher(config::Config& config, store::GameStore& games, api::EventBus& events);
  ~Watcher();
  Watcher(const Watcher&) = delete;
  Watcher& operator=(const Watcher&) = delete;

  // Watches the library folders as they are when Run() starts; ReloadRoots()
  // re-reads them. Both Stop() and ReloadRoots() are safe from any thread.
  void Run();
  void Stop();
  void ReloadRoots();
  // How many times Run() has put watches on the library folders: 1 once it first is, one more after
  // each ReloadRoots(). A change made after it rises is seen.
  int RootsWatched() const { return roots_watched_; }

  // Fetch through `queue` instead of a queue of its own, so one set of workers and one dedupe serve
  // everything. Before Run().
  void UseMetadataQueue(metadata::FetchQueue& queue) { metadata_fetches_ = &queue; }
  // Runs on the watcher's thread when settings.toml is saved, by hand or by Mira. Before Run().
  void OnSettingsSaved(std::function<void()> callback) { on_settings_saved_ = std::move(callback); }
  // Runs on the watcher's thread once Steam has stopped writing its app manifests for a few
  // seconds: an install, update or uninstall in Steam is done. Without it Steam isn't watched.
  // Before Run().
  void OnSteamChanged(std::function<void()> callback) { on_steam_changed_ = std::move(callback); }
  // Runs on the watcher's thread with a Steam app id once Steam has written that game's
  // achievement progress (appcache/stats/UserGameStats_<account>_<appid>.bin), which it does as
  // one unlocks. Without it the stats folder isn't watched. Before Run().
  void OnSteamStats(std::function<void(const std::string&)> callback) {
    on_steam_stats_ = std::move(callback);
  }
  // Where a scan runs an installer it starts on its own. Before Run().
  void UseInstallLane(Lane& lane) { installs_ = &lane; }
  // Where its scans keep the unclear moves they find. Before Run().
  void UseUnclearMoves(UnclearMoves& moves) { unclear_moves_ = &moves; }
  // What sorts things dropped into a Mira folder. Before Run(); without it they're left be.
  void UseDrops(Drops& drops) { drops_ = &drops; }
  // Games its scans must not remove because they're running. Before Run().
  void UseRunningCheck(std::function<bool(const std::string&)> is_running) {
    is_running_ = std::move(is_running);
  }
  // Where it offers the archives it finds. Before Run(); without it they're left be.
  void UseFoundArchives(FoundArchives& archives) { archives_ = &archives; }

 private:
  struct Pending {
    std::filesystem::path root;
    std::uintmax_t last_size = 0;
    std::int64_t stable_since_ms = 0;
    bool is_archive = false;  // offered to the user on settle, instead of scanned as a folder
    std::string emulator;     // in this emulator's games folder: imported into it on settle
    bool drop = false;        // dropped into a Mira folder: sorted on settle
    // An archive's: what it may unpack to (once it settled), the ones
    // of those already there when it was found, and how far that app is.
    std::vector<std::filesystem::path> outputs;
    std::set<std::filesystem::path> beside;
    std::uint64_t position = 0;
    std::int64_t moved_ms = 0;
  };

  void HandleInotify();
  void HandleDebounceTick();
  void ScheduleCheck(const std::filesystem::path& root, const std::filesystem::path& path,
                     bool is_archive, const std::string& emulator = {}, bool drop = false);
  // A new entry at the top of a Mira folder: checked for sorting once it settles.
  void ScheduleDrop(const std::filesystem::path& folder, const std::filesystem::path& path);
  // Imports into each emulator and fetches art for what it added.
  void ImportRoms(const std::set<std::string>& emulators);
  // Whether another app is done with the archive, or never had it; what it takes care of is
  // settled.
  bool ArchiveIsFree(const std::filesystem::path& archive, Pending& entry, std::int64_t now);
  void PrepareScanner(Scanner& scanner);
  void RearmTimer();
  // Scans and watches any missing library root that is there now.
  void CheckMissingRoots();
  // Watches the nearest existing folder above each missing root for a new entry.
  void WatchMissingParents();
  // Drops every root watch and adds the library folders, each added emulator's games folder and
  // each Mira folder afresh. Run()'s thread only.
  void WatchRoots();
  void Rewatch();  // WatchRoots, keeping the copies still under way
  // Watches `dir` for changes in `root`, and the sorting folders inside it (FolderTags.h).
  void WatchFolder(const std::filesystem::path& root, const std::filesystem::path& dir,
                   bool via_link = false);
  // Drops the watches on `dir` and the sorting folders inside it, never a root's.
  void Unwatch(const std::filesystem::path& dir);
  // Whether `dir` is a sorting folder under `root` rather than a game of that name.
  bool IsSortingFolder(const std::filesystem::path& root, const std::filesystem::path& dir) const;

  config::Config& config_;
  store::GameStore& games_;
  api::EventBus& events_;
  metadata::FetchQueue own_fetches_{games_.Metadata()};
  metadata::FetchQueue* metadata_fetches_ = &own_fetches_;
  Lane* installs_ = nullptr;
  UnclearMoves* unclear_moves_ = nullptr;
  Drops* drops_ = nullptr;
  FoundArchives* archives_ = nullptr;
  std::function<bool(const std::string&)> is_running_;

  int inotify_fd_ = -1;
  int epoll_fd_ = -1;
  int timer_fd_ = -1;
  int stop_fd_ = -1;
  int reload_fd_ = -1;
  int mounts_fd_ = -1;        // /proc/self/mountinfo, readable-priority when a mount changes
  std::set<int> parent_wds_;  // inotify watches on folders above missing roots
  bool parent_watch_failed_ = false;
  int settings_wd_ = -1;  // settings.toml's folder
  std::function<void()> on_settings_saved_;
  std::function<void()> on_steam_changed_;
  std::function<void(const std::string&)> on_steam_stats_;
  std::map<std::string, std::int64_t> steam_stats_ms_;  // app id -> its stats file last written
  std::set<std::filesystem::path>
      missing_roots_;  // library roots not there, looked for on mount changes and new folders
  std::int64_t steam_changed_ms_ = 0;  // when Steam last wrote a manifest; 0 once scanned
  bool steam_missing_ = false;         // no Steam yet: looked for every kSteamLookMs
  std::vector<std::filesystem::path> steam_unwatched_;  // libraries' steamapps on disks not there
  std::int64_t steam_look_every_ms_ = 0;                // grows while what's looked for stays away
  bool steam_rewatch_ = false;                          // Steam's library list changed
  std::int64_t steam_looked_ms_ = 0;

  struct Watched {
    std::filesystem::path root;
    std::filesystem::path dir;  // the root, or a sorting folder in it
    std::string emulator = {};  // an emulator's games folder, not a library root
    bool mira_folder = false;   // a Mira folder's top, whose new entries are sorted
    bool steam = false;         // a Steam library's steamapps, for its app manifests
    bool steam_stats = false;   // Steam's appcache/stats, for achievement progress
  };
  std::map<int, Watched> watches_;  // inotify watch descriptor -> what it watches
  std::atomic<int> roots_watched_{0};
  std::map<std::string, Pending> pending_;  // absolute dir path -> debounce state
};

}  // namespace mira::library
