#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/Result.h"
#include "model/Types.h"
#include "store/Database.h"
#include "store/MetadataStore.h"

namespace mira::store {

// The library, in an SQLite database (mira.db). One in-memory copy of every
// game, guarded by one mutex, answers reads; every mutation is written to the
// database in a transaction first and reaches the copy only once it has.
// One finished play session, kept as the game's history.
struct PlaySession {
  std::string game_id;
  std::int64_t started_at = 0;
  std::int64_t ended_at = 0;
  std::int64_t duration_seconds = 0;
  int exit_code = -1;
  int signal = 0;
  bool incomplete = false;  // mirad restarted during it, so how it ended is unknown
};

// A store's playtime total for a game as Mira last took it (`seen`, seconds), and the end of the
// last session Mira sent the store (`sent_through`, unix seconds), for the account it was of.
struct StorePlaytime {
  std::int64_t seen = 0;
  std::int64_t sent_through = 0;
  std::string account{};  // empty: kept before accounts were
};

// One cloud save location's state, as saves::Cloud last checked and synced it.
struct CloudSync {
  std::string location;
  std::string state{};            // the last check's classification (saves::kSynced, ...)
  std::int64_t synced_at = 0;     // the cloud's newest time once last in sync (unix ns); 0 never
  std::int64_t cloud_newest = 0;  // the cloud's newest time at the last check (unix ns)
  std::string local_marker{};     // the local files when last in sync (saves::LocalMarker)
  std::int64_t checked_at = 0;    // unix seconds
};

// One game's state with the user's own remote, per slot.
struct RemoteSync {
  std::string slot;  // "primary", "mirror" or "cloud" (the store's own)
  std::string remote_id{};
  std::string key{};
  std::string base{};             // the revision last in sync with; "" for none
  std::string base_files = "[]";  // that revision's files as JSON
  std::string local_marker{};
  std::string state{};
  bool pending = false;         // an upload is waiting
  std::int64_t checked_at = 0;  // unix seconds
  std::int64_t synced_at = 0;   // unix seconds
  std::string error{};          // the last failure's code
  std::string other_device{};   // whose the remote's newest saves were at the last check
  std::int64_t other_at = 0;    // and when they were taken, unix seconds
};

// A source's place in Mira: whether it's set up, on, in the sidebar and where.
struct SourceState {
  std::string id;
  bool added = false;   // set up: shown on the Sources page and in the sidebar, not in the catalog
  bool enabled = true;  // off once removed, so imports don't bring its games back
  bool in_library = true;  // off keeps its games off the library page; they're still imported
  bool in_sidebar = true;
  // In hidden mode's sidebar; unset while hidden mode mirrors in_sidebar.
  std::optional<bool> in_hidden_sidebar = std::nullopt;
  int position = 0;              // sidebar order, ascending
  std::int64_t imported_at = 0;  // unix seconds of the last successful import, 0 if none
};

// The source id a game's `source` counts toward, or "" for none.
std::string SourceIdOf(const std::string& game_source);

// Whether a game carries the "hidden" tag.
bool IsHidden(const model::Game& game);

// A removed game whose record is kept (removed_games), with what it left on disk.
struct RemovedGame {
  std::string id;
  std::string name;
  std::string install_path;  // "" for a store title
  std::string exe_path;
  std::string data_dir;
  std::int64_t removed_at = 0;
  std::string source;  // as a game's: "scan", "manual", "epic"
  std::vector<std::string> tags;
  std::int64_t play_seconds = 0;            // from its play history
  std::int64_t last_played_at = 0;          // 0 if never
  std::vector<std::string> download_links;  // where it was downloaded from, if it was
};
bool IsHidden(const RemovedGame& game);

class GameStore {
 public:
  explicit GameStore(std::filesystem::path file);

  // The directory the database lives in, the natural base for sibling
  // state (logs/) so it follows wherever a caller
  // (including a test) points the store, rather than hardcoding paths::UserDir().
  std::filesystem::path Dir() const { return file_.parent_path(); }
  const std::filesystem::path& File() const { return file_; }

  // Never fails, like Config::Load. Opens (or creates) the database, checks it
  // and backs it up to <file>.bak; a damaged file is set aside and the backup
  // used.
  void Load();

  // The text of the last settings.toml that loaded cleanly, empty if none:
  // what Config::Load falls back to when the file is broken.
  // Fetched info and art pointers, in cache.db beside the library; Load opens it too.
  MetadataStore& Metadata() { return metadata_; }
  const MetadataStore& Metadata() const { return metadata_; }

  // The GUI's window state (sizes, sort, last filter): what it sets as it's used, kept out of
  // frontend.toml.
  nlohmann::json UiState();
  Result<void> KeepUiState(const nlohmann::json& state);

  // Stored source rows, by position. A source without a row has SourceState's defaults.
  std::vector<SourceState> Sources() const;
  SourceState Source(const std::string& id) const;
  bool SourceEnabled(const std::string& id) const { return Source(id).enabled; }
  void SaveSource(const SourceState& state);
  // Reads, changes and saves a source's row under one lock, so a removal can't land in between.
  SourceState UpdateSource(const std::string& id, const std::function<void(SourceState&)>& change);
  // Positions follow `ids`' order; sources not named keep theirs.
  void SetSourceOrder(const std::vector<std::string>& ids);
  // Hidden mode's sidebar mirrors in_sidebar until it's given a list of its own.
  bool HiddenSidebarMirrors() const;
  // Hidden mode's whole list, source id -> shown; empty goes back to mirroring.
  void SetHiddenSidebar(const std::map<std::string, bool>& shown);
  // Marks it set up; `imported` also stamps imported_at with now.
  void MarkSourceAdded(const std::string& id, bool imported);

  std::string SettingsSnapshot();
  void KeepSettingsSnapshot(const std::string& toml);

  // Changes whenever the library does, so a caller can keep what it derived from it until then.
  std::uint64_t Revision() const { return revision_.load(); }

  // A copy of every game, for a caller that edits it.
  std::vector<model::Game> All() const;
  // Every game as the library stood when called, without copying: a later change builds a new
  // list and leaves this one as it was. Games carry no steam_match (Find and All add it).
  std::shared_ptr<const std::vector<model::Game>> Snapshot() const;
  std::optional<model::Game> Find(const std::string& id) const;
  bool Contains(const std::string& id) const;
  // Games per SourceIdOf, leaving out hidden ones when `skip_hidden`.
  std::map<std::string, int> CountBySource(bool skip_hidden = false) const;
  std::optional<model::Game> FindByInstallPath(const std::string& install_path) const;
  // Whether a game's install_path is inside `dir` (a game whose program sits in a subfolder).
  bool HasInstallUnder(const std::string& dir) const;

  // Derives an id from the game's name, disambiguating against existing ids and removed games'
  // history ("celeste", "celeste-2", ...) so ids stay readable. A game removed from
  // `install_path` gives back its own id, so it's added again as what it was; `exe_path` also has
  // to match where a folder can hold several games (an AppImage's, a desktop entry's /usr/bin).
  std::string NextId(const std::string& name, const std::string& install_path = {},
                     const std::string& exe_path = {}) const;

  // The prefix a removed game with this id kept, while it's still there and no game uses it; ""
  // otherwise. A store game added again picks its saves back up from it.
  std::string KeptDataDir(const std::string& id) const;

  // Inserts or replaces a game wholesale, then saves.
  Result<void> Upsert(model::Game game);

  // Upsert for an importer that read `base`, edited `game`, then spent a while
  // provisioning: only the fields it changed are applied to the stored record,
  // so a rename, tag, playtime or status change made meanwhile survives. On
  // success `game` holds the stored result.
  Result<void> Merge(const std::optional<model::Game>& base, model::Game& game);

  // Gives the game `from` the id `to`, with its tags, settings, sessions and sync state, unless
  // `to` is taken or `from` is gone.
  Result<void> Rekey(const std::string& from, const std::string& to);

  // Applies `mutator` to the stored game under lock, saves, and returns the
  // updated copy. The common path for partial updates (PATCH, status
  // transitions) so read-modify-write is never split across two lock
  // acquisitions.
  Result<model::Game> Update(const std::string& id, std::function<void(model::Game&)> mutator);

  // Update for many games with one save. `mutator` returns false to leave a
  // game untouched. Returns the changed games; unknown ids are skipped.
  Result<std::vector<model::Game>> UpdateMany(const std::vector<std::string>& ids,
                                              std::function<bool(model::Game&)> mutator);

  // Held while scanning a library root and while moving or deleting a game's
  // folders, so a scan never sees a folder mid-move and adds it as a new game.
  [[nodiscard]] std::unique_lock<std::mutex> LockFolders() {
    return std::unique_lock(folders_mutex_);
  }

  // Update that also adds `session` to the game's history, in one transaction. A
  // session already recorded (same game and start) is not added again.
  Result<model::Game> FinishSession(const PlaySession& session,
                                    std::function<void(model::Game&)> mutator);
  // Hands `from`'s sessions to `to`, which takes its place.
  Result<void> MoveSessions(const std::string& from, const std::string& to);
  // A game's sessions, newest first, at most `limit` (-1: all).
  std::vector<PlaySession> Sessions(const std::string& id, int limit) const;

  // A removed game keeps what the user set on it (tags, runner, exe, launch options, overrides,
  // prefix), which a game added again under its id takes back; `forget` drops that too. A removed
  // hidden store game leaves its title hidden (HiddenTitles).
  Result<void> Remove(const std::string& id, bool forget = false);
  // Removes every known id with one save and returns those removed.
  Result<std::vector<std::string>> RemoveMany(const std::vector<std::string>& ids,
                                              bool forget = false);

  // Kept records of removed games no game has taken back, newest first.
  std::vector<RemovedGame> Removed() const;
  // Drops a removed game's kept record and save sync state, and with `history` its play history.
  Result<void> ForgetRemoved(const std::string& id, bool history = false);

  // Store titles hidden while not installed, as "<source>-<ref>". A game added under one of
  // these ids gets the "hidden" tag and the title leaves the set, so its tag says it once
  // installed.
  std::set<std::string> HiddenTitles() const;
  // HiddenTitles plus the ids of games tagged "hidden", which is how a store game's id and its
  // title's key line up.
  std::set<std::string> HiddenKeys() const;
  // Whether `key` is one of HiddenKeys(), without copying any.
  bool IsHiddenKey(const std::string& key) const;
  Result<void> SetTitlesHidden(const std::vector<std::string>& keys, bool hidden);

  // Cloud save state per location (saves::Cloud), kept on a plain removal and dropped with
  // `forget`.
  std::vector<CloudSync> CloudSyncs(const std::string& id) const;
  Result<void> SetCloudSync(const std::string& id, const CloudSync& state);

  // What a store's playtime sync last saw and sent for a game; none before its first sync.
  std::optional<StorePlaytime> StorePlaytimeOf(const std::string& id) const;
  Result<void> SetStorePlaytime(const std::string& id, const StorePlaytime& state);

  // Remote save state per slot, kept on a plain removal and dropped with `forget`.
  // What Mira keeps on a store game it downloaded itself rather than through the store's tool:
  // itch::ExternalInstall's fields. Dropped with the game.
  std::optional<nlohmann::json> StoreInstallOf(const std::string& id) const;
  std::vector<std::string> StoreInstalls() const;
  Result<void> SetStoreInstall(const std::string& id, const nlohmann::json& info);

  std::optional<RemoteSync> RemoteSyncOf(const std::string& id, const std::string& slot) const;
  Result<void> SetRemoteSync(const std::string& id, const RemoteSync& state);
  // Game ids with an upload pending in `slot`, ordered by id.
  std::vector<std::string> PendingRemoteSyncs(const std::string& slot) const;
  Result<void> ForgetRemoteSyncs(const std::string& slot);

  // Lutris games (by slug) moved into Mira and then removed; a Lutris import leaves them out.
  bool LutrisDropped(const std::string& slug) const;
  Result<void> ForgetLutrisDropped(const std::string& slug);

  // A value stored outside settings.toml, which clients can read; "" when unset. Setting "" removes
  // it.
  std::string Secret(const std::string& key) const;
  Result<void> SetSecret(const std::string& key, const std::string& value);

  // A download placed at `path`: the game a scan finds there (or in a folder inside it) takes
  // `links`, and comes back as the removed game `id` when that's not empty. A game already found
  // there takes `links` now.
  Result<void> NoteDownload(const std::string& path, const std::vector<std::string>& links,
                            const std::string& id);

 private:
  std::set<std::string> RemovedHiddenLocked(const std::string& only) const;
  struct DownloadOrigin {
    std::string path;
    std::vector<std::string> links;
    std::string id;
  };
  // The download placed at `install_path` or a folder around it, if one is waiting for its game.
  std::optional<DownloadOrigin> OriginOf(const std::string& install_path) const;
  // Drops the downloads whose folder is gone, moved or deleted before a scan found a game there.
  void PruneDownloadOrigins();
  Result<void> Open();
  Result<void> Write(model::Game& game);
  // One spelling per tag (see Write), merging copies in other cases.
  void CanonicalTags(model::Game& game) const;
  Result<void> Delete(const std::string& id);
  // A new game with a removed game's id (a store game added again) takes its play totals and what
  // the user set on it back.
  Result<void> Reattach(model::Game& game);
  // Keeps what the user set on a game being removed, for Reattach.
  Result<void> KeepRecord(const model::Game& game);
  // Runs `write` in a transaction of its own.
  Result<void> Transact(const std::function<Result<void>()>& write);
  Result<void> ReadAll();
  Result<void> WriteTitleHidden(const std::string& key, bool hidden);
  // A new game for a hidden title: tags it hidden and returns true, so its row can go.
  bool AdoptHiddenTitle(model::Game& game) const;

  SourceState SourceLocked(const std::string& id) const;
  void SaveSourceLocked(const SourceState& state);
  mutable std::mutex mutex_;
  std::mutex folders_mutex_;
  std::filesystem::path file_;
  mutable Database db_;  // mutable for reads; guarded by mutex_
  MetadataStore metadata_;
  // Swapped for a copy when a change finds a Snapshot still holding it. Guarded by mutex_.
  std::shared_ptr<std::vector<model::Game>> games_ = std::make_shared<std::vector<model::Game>>();
  const std::vector<model::Game>& Games() const { return *games_; }
  // The list to change: a private copy first if a Snapshot still holds the current one.
  std::vector<model::Game>& Mutable();
  // A copy of `game` to hand out, with what cache.db knows that the game record doesn't.
  model::Game HandOut(model::Game game) const;
  std::set<std::string> hidden_titles_;
  // The database couldn't be opened: refuse changes rather than lose the library. Guarded by
  // mutex_.
  bool read_only_ = false;
  std::atomic<std::uint64_t> revision_{0};
};

}  // namespace mira::store
