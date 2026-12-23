#include "store/GameStore.h"

#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <set>
#include <toml.hpp>

#include "api/ErrorCodes.h"
#include "core/AtomicFile.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "core/TomlJson.h"

namespace mira::store {
namespace {
using nlohmann::json;
namespace fs = std::filesystem;

// As library::kClaimedLutrisPrefix: a Lutris game moved into Mira.
constexpr std::string_view kLutrisRef = "lutris:";

// Each step runs once, in order; append, never edit one that has shipped.
constexpr std::array<std::string_view, 22> kMigrations = {
    R"sql(
CREATE TABLE games(
  id TEXT PRIMARY KEY,
  install_path TEXT NOT NULL,
  name TEXT NOT NULL,
  status TEXT NOT NULL CHECK(status IN ('setting_up', 'ready', 'broken', 'missing', 'needs_install')),
  confidence REAL NOT NULL,
  reviewed INTEGER NOT NULL,
  platform TEXT NOT NULL,
  source TEXT NOT NULL,
  exe_path TEXT NOT NULL,
  args TEXT NOT NULL,
  working_dir TEXT NOT NULL,
  runner_ref TEXT NOT NULL,
  source_ref TEXT NOT NULL,
  data_dir TEXT NOT NULL,
  installer_dir TEXT NOT NULL,
  last_error TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL,
  last_played_at INTEGER,
  play_seconds INTEGER NOT NULL,
  last_session_at INTEGER NOT NULL,
  runner_config TEXT NOT NULL CHECK(json_valid(runner_config)),
  overrides TEXT NOT NULL CHECK(json_valid(overrides)),
  env TEXT NOT NULL CHECK(json_valid(env)),
  candidates TEXT NOT NULL CHECK(json_valid(candidates)),
  library_link TEXT NOT NULL DEFAULT '',
  folder_tag TEXT NOT NULL DEFAULT ''
) STRICT;
CREATE INDEX games_install_path ON games(install_path);
CREATE INDEX games_data_dir ON games(data_dir);
CREATE TABLE game_tags(
  game_id TEXT NOT NULL REFERENCES games ON DELETE CASCADE,
  position INTEGER NOT NULL,
  tag TEXT NOT NULL,
  PRIMARY KEY(game_id, tag)
) STRICT;
-- mira-run writes a record as a session starts and ends; mirad counts it.
CREATE TABLE sessions(
  game_id TEXT NOT NULL REFERENCES games ON DELETE CASCADE,
  started_at INTEGER NOT NULL,
  wrapper_pid INTEGER NOT NULL DEFAULT 0,
  game_pid INTEGER NOT NULL DEFAULT 0,
  finished INTEGER NOT NULL DEFAULT 0,
  ended_at INTEGER NOT NULL DEFAULT 0,
  duration_seconds INTEGER NOT NULL DEFAULT 0,
  exit_code INTEGER NOT NULL DEFAULT -1,
  signal INTEGER NOT NULL DEFAULT 0,
  launch_error TEXT NOT NULL DEFAULT '',
  post_exit_code INTEGER,
  post_timed_out INTEGER NOT NULL DEFAULT 0,
  incomplete INTEGER NOT NULL DEFAULT 0,
  counted INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY(game_id, started_at)
) STRICT;
CREATE INDEX sessions_uncounted ON sessions(counted) WHERE counted = 0;
CREATE TABLE settings_snapshot(
  id INTEGER PRIMARY KEY CHECK(id = 1),
  saved_at INTEGER NOT NULL,
  toml TEXT NOT NULL
) STRICT;
CREATE TABLE ui_state(
  id INTEGER PRIMARY KEY CHECK(id = 1),
  state TEXT NOT NULL CHECK(json_valid(state))
) STRICT;
)sql",
    R"sql(
CREATE TABLE sources(
  id TEXT PRIMARY KEY,
  added INTEGER NOT NULL DEFAULT 0,
  enabled INTEGER NOT NULL DEFAULT 1,
  in_sidebar INTEGER NOT NULL DEFAULT 1,
  position INTEGER NOT NULL DEFAULT 0,
  imported_at INTEGER NOT NULL DEFAULT 0
) STRICT;
INSERT INTO sources(id, added)
  SELECT DISTINCT source, 1 FROM games
  WHERE source IN ('steam', 'epic', 'gog', 'itch', 'amazon', 'humble', 'battlenet', 'ubisoft', 'ea', 'office', 'lutris');
INSERT INTO sources(id, added) VALUES('local', 1);
)sql",
    R"sql(
-- Store titles hidden while not installed, as "<source>-<ref>"; an installed one's game carries the tag instead.
CREATE TABLE hidden_titles(id TEXT PRIMARY KEY) STRICT;
)sql",
    R"sql(
-- Values kept out of settings.toml, which clients can read: "hidden_password" is a crypt(3) hash.
CREATE TABLE secrets(key TEXT PRIMARY KEY, value TEXT NOT NULL) STRICT;
)sql",
    R"sql(
ALTER TABLE games ADD COLUMN launch TEXT NOT NULL DEFAULT '{}' CHECK(json_valid(launch));
)sql",
    R"sql(
-- Play history outlives its game, and comes back when a store game with its id is added again.
CREATE TABLE sessions_kept(
  game_id TEXT NOT NULL,
  started_at INTEGER NOT NULL,
  wrapper_pid INTEGER NOT NULL DEFAULT 0,
  game_pid INTEGER NOT NULL DEFAULT 0,
  finished INTEGER NOT NULL DEFAULT 0,
  ended_at INTEGER NOT NULL DEFAULT 0,
  duration_seconds INTEGER NOT NULL DEFAULT 0,
  exit_code INTEGER NOT NULL DEFAULT -1,
  signal INTEGER NOT NULL DEFAULT 0,
  launch_error TEXT NOT NULL DEFAULT '',
  post_exit_code INTEGER,
  post_timed_out INTEGER NOT NULL DEFAULT 0,
  incomplete INTEGER NOT NULL DEFAULT 0,
  counted INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY(game_id, started_at)
) STRICT;
INSERT INTO sessions_kept SELECT * FROM sessions;
DROP TABLE sessions;
ALTER TABLE sessions_kept RENAME TO sessions;
CREATE INDEX sessions_uncounted ON sessions(counted) WHERE counted = 0;
)sql",
    R"sql(
-- Tags cased as Steam names them, a tag that then matches one the game has merging into it. The
-- tags Mira gives a meaning to stay lowercase.
UPDATE OR IGNORE game_tags SET tag = title_case(tag) WHERE tag NOT IN ('favorite', 'hidden', 'app');
DELETE FROM game_tags WHERE tag NOT IN ('favorite', 'hidden', 'app') AND tag <> title_case(tag);
)sql",
    R"sql(
-- What the user set on a removed game, taken back when it's added again (GameStore::Reattach).
CREATE TABLE IF NOT EXISTS removed_games(
  id TEXT PRIMARY KEY,
  install_path TEXT NOT NULL,
  record TEXT NOT NULL CHECK(json_valid(record)),
  removed_at INTEGER NOT NULL
) STRICT;
CREATE INDEX IF NOT EXISTS removed_games_install_path ON removed_games(install_path);
)sql",
    R"sql(
-- Each cloud save location's state as of its last check and sync (saves::Cloud).
CREATE TABLE IF NOT EXISTS cloud_sync(
  game_id TEXT NOT NULL,
  location TEXT NOT NULL,
  state TEXT NOT NULL,
  synced_at INTEGER NOT NULL,
  cloud_newest INTEGER NOT NULL,
  local_marker TEXT NOT NULL,
  checked_at INTEGER NOT NULL,
  PRIMARY KEY(game_id, location)
) STRICT;
)sql",
    R"sql(
-- Whether hidden mode's sidebar lists a source, once chosen there; until then it follows in_sidebar.
CREATE TABLE IF NOT EXISTS hidden_sidebar(source TEXT PRIMARY KEY, shown INTEGER NOT NULL) STRICT;
)sql",
    R"sql(
-- A confirmed game's program is settled: the other programs detection weighed aren't kept.
UPDATE games SET candidates = (SELECT json_group_array(json(value)) FROM json_each(games.candidates)
                               WHERE json_extract(value, '$.rel_path') = games.exe_path)
WHERE reviewed <> 0;
)sql",
    R"sql(
-- One status for every game that waits for the user; `setup` says for what.
ALTER TABLE games ADD COLUMN setup TEXT NOT NULL DEFAULT '';
UPDATE games SET setup = CASE status WHEN 'needs_install' THEN 'install' WHEN 'broken' THEN 'failed' ELSE '' END;
ALTER TABLE games ADD COLUMN new_status TEXT NOT NULL DEFAULT 'not_set_up'
  CHECK(new_status IN ('setting_up', 'ready', 'not_set_up', 'missing'));
UPDATE games SET new_status = status WHERE status IN ('setting_up', 'ready', 'missing');
ALTER TABLE games DROP COLUMN status;
ALTER TABLE games RENAME COLUMN new_status TO status;
)sql", "ALTER TABLE games DROP COLUMN confidence;",
    R"sql(
-- Each game's state with the user's own remote (saves::remote).
CREATE TABLE IF NOT EXISTS remote_sync(
  game_id TEXT NOT NULL,
  slot TEXT NOT NULL,
  remote_id TEXT NOT NULL,
  key TEXT NOT NULL,
  base TEXT NOT NULL,
  base_files TEXT NOT NULL CHECK(json_valid(base_files)),
  local_marker TEXT NOT NULL,
  state TEXT NOT NULL,
  pending INTEGER NOT NULL,
  checked_at INTEGER NOT NULL,
  synced_at INTEGER NOT NULL,
  error TEXT NOT NULL,
  other_device TEXT NOT NULL,
  other_at INTEGER NOT NULL,
  PRIMARY KEY(game_id, slot)
) STRICT;
)sql",
    R"sql(
-- A store game's playtime as Mira last took it from the store, and up to when it sent its own.
CREATE TABLE IF NOT EXISTS store_playtime(
  game_id TEXT PRIMARY KEY,
  seen INTEGER NOT NULL,
  sent_through INTEGER NOT NULL
) STRICT;
)sql",
    R"sql(
-- A source's games can stay off the library page while it keeps importing; one switched off did both.
ALTER TABLE sources ADD COLUMN in_library INTEGER NOT NULL DEFAULT 1;
UPDATE sources SET in_library = 0, enabled = 1 WHERE added = 1 AND enabled = 0;
)sql",
    R"sql(
-- The links a game was downloaded from, and where a download was placed until a scan adds the game
-- found there (GameStore::NoteDownload).
ALTER TABLE games ADD COLUMN download_links TEXT NOT NULL DEFAULT '[]' CHECK(json_valid(download_links));
CREATE TABLE IF NOT EXISTS download_origins(
  path TEXT PRIMARY KEY,
  links TEXT NOT NULL CHECK(json_valid(links)),
  game_id TEXT NOT NULL
) STRICT;
)sql", R"sql(
-- A store game Mira downloaded itself, not through the store's tool (an itch.io game hosted on
-- another site): which build it is and what was downloaded, for its update checks.
CREATE TABLE IF NOT EXISTS store_installs(
  game_id TEXT PRIMARY KEY,
  info TEXT NOT NULL CHECK(json_valid(info))
) STRICT;
)sql",
    R"sql(
-- A newer build on the game's store, by its name.
ALTER TABLE games ADD COLUMN store_update TEXT NOT NULL DEFAULT '';
)sql",
    R"sql(
-- The store account the playtime is of.
ALTER TABLE store_playtime ADD COLUMN account TEXT NOT NULL DEFAULT '';
)sql",
    R"sql(
-- Lutris games moved into Mira and then removed, so a later Lutris import doesn't add them back.
CREATE TABLE IF NOT EXISTS lutris_dropped(slug TEXT PRIMARY KEY) STRICT;
)sql",
    R"sql(
-- One spelling per tag, as GameStore::Write keeps it from now on: the tags Mira gives a meaning
-- lowercase, any other as most games spell it. A game's copies in other cases merge.
CREATE TEMP TABLE tag_spelling AS
  SELECT key, tag FROM (
    SELECT lower(tag) AS key, tag,
           row_number() OVER (PARTITION BY lower(tag) ORDER BY count(*) DESC, tag) AS pick
    FROM game_tags GROUP BY tag)
  WHERE pick = 1;
UPDATE tag_spelling SET tag = key WHERE key IN ('favorite', 'hidden', 'app');
UPDATE OR IGNORE game_tags SET tag = (SELECT s.tag FROM tag_spelling s WHERE s.key = lower(game_tags.tag));
DELETE FROM game_tags WHERE tag <> (SELECT s.tag FROM tag_spelling s WHERE s.key = lower(game_tags.tag));
DROP TABLE tag_spelling;
)sql",
};

constexpr std::array<std::string_view, 3> kMeaningTags = {"favorite", "hidden", "app"};

// The fields a removed game keeps: what the user chose, not what a store or scan finds again.
// `source` only lists it under its source.
constexpr std::array<std::string_view, 14> kKeptFields = {
    "name",          "exe_path", "args",       "working_dir",   "runner_ref",
    "runner_config", "data_dir", "folder_tag", "overrides",     "env",
    "launch",        "tags",     "source",     "download_links"};

// An id names folders (its artwork's, among others), so it must be one plain path segment.
Result<void> CheckId(const std::string& id) {
  if (id.empty() || id == "." || id == ".." ||
      id.find_first_of(std::string_view("/\\\0", 3)) != std::string::npos) {
    return Err("invalid_id", std::format("\"{}\" can't be a game id", id));
  }
  return {};
}

// The title a store game was installed from, as hidden_titles keys it, or "" for a game from no
// store list.
std::string TitleKey(const model::Game& game) {
  if (game.source_ref.empty() || game.id != game.source + "-" + game.source_ref) return {};
  return game.id;
}

// Puts back what the user set on a removed game, where it still fits the game as found now.
void Restore(model::Game& game, const json& kept, const std::vector<model::Game>& others) {
  const model::Game old = model::GameFromJson(kept);
  std::error_code ec;
  if (!old.name.empty()) game.name = old.name;
  if (!old.exe_path.empty() && !game.install_path.empty() &&
      fs::exists(fs::path(game.install_path) / old.exe_path, ec)) {
    game.exe_path = old.exe_path;
    game.args = old.args;
    game.working_dir = old.working_dir;
  }
  // Steam runs its own games in its own prefix.
  if (game.source != "steam") {
    if (!old.runner_ref.empty()) {
      game.runner_ref = old.runner_ref;
      game.runner_config = old.runner_config;
    }
    if (!old.data_dir.empty() && old.data_dir != game.data_dir &&
        fs::is_directory(old.data_dir, ec) &&
        !std::ranges::contains(others, old.data_dir, &model::Game::data_dir) &&
        (game.data_dir.empty() || !fs::is_directory(game.data_dir, ec))) {
      game.data_dir = old.data_dir;
    }
  }
  if (game.folder_tag.empty()) game.folder_tag = old.folder_tag;
  if (game.overrides.empty()) game.overrides = old.overrides;
  if (game.launch.empty()) game.launch = old.launch;
  if (game.env.empty()) game.env = old.env;
  if (game.download_links.empty()) game.download_links = old.download_links;
  for (const std::string& tag : old.tags) {
    if (!std::ranges::contains(game.tags, tag)) game.tags.push_back(tag);
  }
}

constexpr std::array<std::string_view, 18> kTextColumns = {
    "id",         "install_path", "name",          "status",      "platform",
    "source",     "exe_path",     "args",          "working_dir", "runner_ref",
    "source_ref", "data_dir",     "installer_dir", "last_error",  "library_link",
    "folder_tag", "setup",        "store_update"};
constexpr std::array<std::string_view, 4> kIntColumns = {"created_at", "updated_at", "play_seconds",
                                                         "last_session_at"};
constexpr std::array<std::string_view, 6> kJsonColumns = {
    "runner_config", "overrides", "env", "candidates", "launch", "download_links"};

// Every column, in the order Write binds and ReadAll reads them.
std::vector<std::string_view> Columns() {
  std::vector<std::string_view> columns(kTextColumns.begin(), kTextColumns.end());
  columns.insert(columns.end(), kIntColumns.begin(), kIntColumns.end());
  columns.insert(columns.end(), kJsonColumns.begin(), kJsonColumns.end());
  columns.insert(columns.end(), {"reviewed", "last_played_at"});
  return columns;
}

std::string Joined(const std::vector<std::string_view>& parts, std::string_view format) {
  std::string out;
  for (const std::string_view part : parts) {
    if (!out.empty()) out += ", ";
    out += std::vformat(format, std::make_format_args(part));
  }
  return out;
}

// Moves a damaged database and its WAL aside together. Not all of it moved: an error, and the
// caller restores nothing over it.
Result<void> SetDatabaseAside(const fs::path& file) {
  const auto kept = SetAside(file);
  if (!kept)
    return Err("database_damaged",
               std::format("the library database {} is damaged and couldn't be set aside: {}",
                           file.string(), kept.error().message),
               "Make room on the disk or fix the folder's permissions, then start Mira again.");
  std::error_code ec;
  for (const char* suffix : {"-wal", "-shm"}) {
    fs::path from = file, to = *kept;
    from += suffix;
    to += suffix;
    if (!fs::exists(from, ec)) continue;
    // Left beside the file, SQLite would replay it onto the backup restored there.
    if (fs::rename(from, to, ec); ec) {
      // All back as it was, so no new database is made beside this log.
      std::error_code ignored;
      fs::rename(*kept, file, ignored);
      for (const char* moved : {"-wal", "-shm"}) {
        fs::path back = file, there = *kept;
        back += moved;
        there += moved;
        if (fs::exists(there, ignored)) fs::rename(there, back, ignored);
      }
      return Err("database_damaged",
                 std::format("couldn't set {} aside: {}", from.string(), ec.message()),
                 "Make room on the disk or fix the folder's permissions, then start Mira again.");
    }
  }
  log::Error("the library database {} is damaged; kept it as {}", file.string(), kept->string());
  return {};
}
}  // namespace

bool IsHidden(const model::Game& game) {
  return std::ranges::contains(game.tags, std::string("hidden"));
}

bool IsHidden(const RemovedGame& game) {
  return std::ranges::contains(game.tags, std::string("hidden"));
}

GameStore::GameStore(std::filesystem::path file)
    : file_(std::move(file)), metadata_(file_.parent_path()) {}

Result<void> GameStore::Open() {
  fs::path backup = file_;
  backup += ".bak";
  std::error_code ec;
  bool existed = fs::exists(file_, ec);
  // Gone (deleted by hand, or a failed move) while its backup is there: started from the backup,
  // instead of an empty library that the next backup would put over it.
  if (!existed && fs::exists(backup, ec)) {
    fs::path temp = file_;
    temp += ".restoring";
    fs::copy_file(backup, temp, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::rename(temp, file_, ec);
    if (ec) {
      fs::remove(temp, ec);
      return Err("database_damaged",
                 std::format("{} is gone and its backup couldn't be put back", file_.string()),
                 "Make room on the disk or fix the folder's permissions, then start Mira again.");
    }
    log::Warn("{} was gone; restored it from {}", file_.string(), backup.string());
    existed = true;
  }
  bool restored = false;
  auto opened = db_.Open(file_);
  if (opened && existed) opened = db_.CheckSound();
  if (!opened && existed && opened.error().code == "database_damaged") {
    log::Error("could not open {}: {}", file_.string(), opened.error().message);
    db_.Close();
    if (auto aside = SetDatabaseAside(file_); !aside) return aside;
    if (fs::exists(backup, ec)) {
      fs::path temp = file_;
      temp += ".restoring";
      fs::copy_file(backup, temp, fs::copy_options::overwrite_existing, ec);
      if (!ec) fs::rename(temp, file_, ec);
      const bool copied = !ec;
      if (!copied) fs::remove(temp, ec);
      if (copied) {
        opened = db_.Open(file_);
        if (opened) opened = db_.CheckSound();
      }
      if (copied && opened) {
        log::Warn("restored the library from {}", backup.string());
        restored = true;
      } else {
        // Started empty; the backup is set aside, so later backups of the empty library can't
        // replace it.
        db_.Close();
        if (fs::exists(file_, ec))
          if (auto aside = SetDatabaseAside(file_); !aside) return aside;
        // Left in place, the next backup of the empty library would replace it.
        const auto kept = SetAside(backup);
        if (!kept)
          return Err("database_damaged",
                     std::format("couldn't restore the library from {}, or set it aside: {}",
                                 backup.string(), kept.error().message),
                     "Make room on the disk or fix the folder's permissions, then start Mira "
                     "again.");
        log::Error("could not restore the library; its backup is kept as {}", kept->string());
      }
    }
    if (!restored) opened = db_.Open(file_);
  }
  if (!opened) return opened;
  if (auto migrated = db_.Migrate(kMigrations); !migrated) return migrated;
  if (auto backed_up = db_.BackUp(backup); !backed_up) {
    log::Warn("could not back up the library: {}", backed_up.error().message);
  }
  return {};
}

Result<void> GameStore::ReadAll() {
  games_ = std::make_shared<std::vector<model::Game>>();
  const std::vector<std::string_view> columns = Columns();
  auto select =
      db_.Prepare(std::format("SELECT {} FROM games ORDER BY rowid", Joined(columns, "{}")));
  if (!select) return std::unexpected(select.error());
  auto row = select->Step();
  for (; row && *row; row = select->Step()) {
    json document = json::object();
    int column = 0;
    for (const std::string_view name : kTextColumns) document[name] = select->Text(column++);
    for (const std::string_view name : kIntColumns) document[name] = select->Int(column++);
    for (const std::string_view name : kJsonColumns) {
      document[name] = json::parse(select->Text(column++), nullptr, /*allow_exceptions=*/false);
    }
    document["reviewed"] = select->Int(column++) != 0;
    if (!select->IsNull(column)) document["last_played_at"] = select->Int(column);
    games_->push_back(model::GameFromJson(document));
  }
  if (!row) return std::unexpected(row.error());

  std::map<std::string, std::vector<std::string>> tags;
  auto tag_rows = db_.Prepare("SELECT game_id, tag FROM game_tags ORDER BY game_id, position");
  if (!tag_rows) return std::unexpected(tag_rows.error());
  for (row = tag_rows->Step(); row && *row; row = tag_rows->Step()) {
    tags[tag_rows->Text(0)].push_back(tag_rows->Text(1));
  }
  if (!row) return std::unexpected(row.error());
  for (model::Game& game : *games_) {
    if (auto it = tags.find(game.id); it != tags.end()) game.tags = std::move(it->second);
  }

  hidden_titles_.clear();
  auto hidden_rows = db_.Prepare("SELECT id FROM hidden_titles");
  if (!hidden_rows) return std::unexpected(hidden_rows.error());
  for (row = hidden_rows->Step(); row && *row; row = hidden_rows->Step())
    hidden_titles_.insert(hidden_rows->Text(0));
  if (!row) return std::unexpected(row.error());
  return {};
}

Result<void> GameStore::WriteTitleHidden(const std::string& key, bool hidden) {
  return db_.Run(hidden ? "INSERT OR IGNORE INTO hidden_titles(id) VALUES(?)"
                        : "DELETE FROM hidden_titles WHERE id = ?",
                 key);
}

std::vector<CloudSync> GameStore::CloudSyncs(const std::string& id) const {
  std::lock_guard lock(mutex_);
  std::vector<CloudSync> rows;
  auto select = db_.Prepare(
      "SELECT location, state, synced_at, cloud_newest, local_marker, checked_at FROM cloud_sync "
      "WHERE game_id = ? ORDER BY location");
  if (!select) return rows;
  select->Bind(1, id);
  while (true) {
    const auto row = select->Step();
    if (!row || !*row) break;
    rows.push_back({.location = select->Text(0),
                    .state = select->Text(1),
                    .synced_at = select->Int(2),
                    .cloud_newest = select->Int(3),
                    .local_marker = select->Text(4),
                    .checked_at = select->Int(5)});
  }
  return rows;
}

Result<void> GameStore::SetCloudSync(const std::string& id, const CloudSync& state) {
  std::lock_guard lock(mutex_);
  auto upsert = db_.Prepare(
      "INSERT OR REPLACE INTO cloud_sync(game_id, location, state, synced_at, cloud_newest, "
      "local_marker, checked_at) VALUES(?, ?, ?, ?, ?, ?, ?)");
  if (!upsert) return std::unexpected(upsert.error());
  return upsert->Bind(1, id)
      .Bind(2, state.location)
      .Bind(3, state.state)
      .Bind(4, state.synced_at)
      .Bind(5, state.cloud_newest)
      .Bind(6, state.local_marker)
      .Bind(7, state.checked_at)
      .Run();
}

std::optional<StorePlaytime> GameStore::StorePlaytimeOf(const std::string& id) const {
  std::lock_guard lock(mutex_);
  auto select =
      db_.Prepare("SELECT seen, sent_through, account FROM store_playtime WHERE game_id = ?");
  if (!select) return std::nullopt;
  select->Bind(1, id);
  auto row = select->Step();
  if (!row || !*row) return std::nullopt;
  return StorePlaytime{
      .seen = select->Int(0), .sent_through = select->Int(1), .account = select->Text(2)};
}

Result<void> GameStore::SetStorePlaytime(const std::string& id, const StorePlaytime& state) {
  std::lock_guard lock(mutex_);
  auto upsert = db_.Prepare(
      "INSERT OR REPLACE INTO store_playtime(game_id, seen, sent_through, account) "
      "VALUES(?, ?, ?, ?)");
  if (!upsert) return std::unexpected(upsert.error());
  return upsert->Bind(1, id)
      .Bind(2, state.seen)
      .Bind(3, state.sent_through)
      .Bind(4, state.account)
      .Run();
}

std::optional<nlohmann::json> GameStore::StoreInstallOf(const std::string& id) const {
  std::lock_guard lock(mutex_);
  auto select = db_.Prepare("SELECT info FROM store_installs WHERE game_id = ?");
  if (!select) return std::nullopt;
  select->Bind(1, id);
  auto row = select->Step();
  if (!row || !*row) return std::nullopt;
  nlohmann::json info = nlohmann::json::parse(select->Text(0), nullptr, false);
  return info.is_object() ? std::optional(std::move(info)) : std::nullopt;
}

std::vector<std::string> GameStore::StoreInstalls() const {
  std::lock_guard lock(mutex_);
  std::vector<std::string> ids;
  auto select = db_.Prepare("SELECT game_id FROM store_installs");
  if (!select) return ids;
  while (true) {
    auto row = select->Step();
    if (!row || !*row) break;
    ids.push_back(select->Text(0));
  }
  return ids;
}

Result<void> GameStore::SetStoreInstall(const std::string& id, const nlohmann::json& info) {
  std::lock_guard lock(mutex_);
  return db_.Run("INSERT OR REPLACE INTO store_installs(game_id, info) VALUES(?, ?)", id,
                 core::Dump(info));
}

std::optional<RemoteSync> GameStore::RemoteSyncOf(const std::string& id,
                                                  const std::string& slot) const {
  std::lock_guard lock(mutex_);
  auto select = db_.Prepare(
      "SELECT remote_id, key, base, base_files, local_marker, state, pending, checked_at, "
      "synced_at, error, other_device, other_at FROM remote_sync WHERE game_id = ? AND slot = ?");
  if (!select) return std::nullopt;
  select->Bind(1, id).Bind(2, slot);
  const auto row = select->Step();
  if (!row || !*row) return std::nullopt;
  return RemoteSync{.slot = slot,
                    .remote_id = select->Text(0),
                    .key = select->Text(1),
                    .base = select->Text(2),
                    .base_files = select->Text(3),
                    .local_marker = select->Text(4),
                    .state = select->Text(5),
                    .pending = select->Int(6) != 0,
                    .checked_at = select->Int(7),
                    .synced_at = select->Int(8),
                    .error = select->Text(9),
                    .other_device = select->Text(10),
                    .other_at = select->Int(11)};
}

Result<void> GameStore::SetRemoteSync(const std::string& id, const RemoteSync& state) {
  std::lock_guard lock(mutex_);
  auto upsert = db_.Prepare(
      "INSERT OR REPLACE INTO remote_sync(game_id, slot, remote_id, key, base, base_files, "
      "local_marker, state, pending, checked_at, synced_at, error, other_device, other_at) "
      "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
  if (!upsert) return std::unexpected(upsert.error());
  return upsert->Bind(1, id)
      .Bind(2, state.slot)
      .Bind(3, state.remote_id)
      .Bind(4, state.key)
      .Bind(5, state.base)
      .Bind(6, state.base_files)
      .Bind(7, state.local_marker)
      .Bind(8, state.state)
      .Bind(9, static_cast<std::int64_t>(state.pending))
      .Bind(10, state.checked_at)
      .Bind(11, state.synced_at)
      .Bind(12, state.error)
      .Bind(13, state.other_device)
      .Bind(14, state.other_at)
      .Run();
}

std::vector<std::string> GameStore::PendingRemoteSyncs(const std::string& slot) const {
  std::lock_guard lock(mutex_);
  std::vector<std::string> ids;
  auto select = db_.Prepare(
      "SELECT game_id FROM remote_sync WHERE slot = ? AND pending = 1 ORDER BY game_id");
  if (!select) return ids;
  select->Bind(1, slot);
  while (true) {
    const auto row = select->Step();
    if (!row) log::Error("couldn't read the pending save syncs: {}", row.error().message);
    if (!row || !*row) break;
    ids.push_back(select->Text(0));
  }
  return ids;
}

Result<void> GameStore::ForgetRemoteSyncs(const std::string& slot) {
  std::lock_guard lock(mutex_);
  auto drop = db_.Prepare("DELETE FROM remote_sync WHERE slot = ?");
  if (!drop) return std::unexpected(drop.error());
  return drop->Bind(1, slot).Run();
}

std::string GameStore::Secret(const std::string& key) const {
  std::lock_guard lock(mutex_);
  auto statement = db_.Prepare("SELECT value FROM secrets WHERE key = ?");
  if (!statement) return {};
  statement->Bind(1, key);
  const auto row = statement->Step();
  return row && *row ? statement->Text(0) : std::string();
}

Result<void> GameStore::SetSecret(const std::string& key, const std::string& value) {
  std::lock_guard lock(mutex_);
  return Transact([&]() -> Result<void> {
    auto statement =
        db_.Prepare(value.empty() ? "DELETE FROM secrets WHERE key = ?1"
                                  : "INSERT OR REPLACE INTO secrets(key, value) VALUES(?1, ?2)");
    if (!statement) return std::unexpected(statement.error());
    statement->Bind(1, key);
    if (!value.empty()) statement->Bind(2, value);
    return statement->Run();
  });
}

bool GameStore::LutrisDropped(const std::string& slug) const {
  std::lock_guard lock(mutex_);
  auto statement = db_.Prepare("SELECT 1 FROM lutris_dropped WHERE slug = ?");
  if (!statement) return false;
  statement->Bind(1, slug);
  const auto row = statement->Step();
  return row && *row;
}

Result<void> GameStore::ForgetLutrisDropped(const std::string& slug) {
  std::lock_guard lock(mutex_);
  return Transact([&] { return db_.Run("DELETE FROM lutris_dropped WHERE slug = ?", slug); });
}

bool GameStore::AdoptHiddenTitle(model::Game& game) const {
  if (std::ranges::contains(Games(), game.id, &model::Game::id) ||
      !hidden_titles_.contains(game.id))
    return false;
  if (!IsHidden(game)) game.tags.push_back("hidden");
  return true;
}

std::set<std::string> GameStore::HiddenTitles() const {
  std::lock_guard lock(mutex_);
  return hidden_titles_;
}

// A removed game keeps its tags, and the hidden tag with them (a re-download names its id).
std::set<std::string> GameStore::RemovedHiddenLocked(const std::string& only) const {
  std::set<std::string> ids;
  if (!db_.IsOpen()) return ids;
  auto select = db_.Prepare(
      "SELECT id FROM removed_games WHERE (?1 = '' OR id = ?1) AND EXISTS (SELECT 1 FROM "
      "json_each(COALESCE(json_extract(record, '$.tags'), '[]')) WHERE value = 'hidden')");
  if (!select) return ids;
  select->Bind(1, only);
  for (auto row = select->Step(); row && *row; row = select->Step()) ids.insert(select->Text(0));
  return ids;
}

std::set<std::string> GameStore::HiddenKeys() const {
  std::lock_guard lock(mutex_);
  std::set<std::string> keys = hidden_titles_;
  for (const model::Game& game : Games()) {
    if (IsHidden(game)) keys.insert(game.id);
  }
  keys.merge(RemovedHiddenLocked(""));
  return keys;
}

bool GameStore::IsHiddenKey(const std::string& key) const {
  std::lock_guard lock(mutex_);
  if (const auto it = std::ranges::find(Games(), key, &model::Game::id); it != Games().end()) {
    return IsHidden(*it);
  }
  if (key.empty()) return false;
  return hidden_titles_.contains(key) || !RemovedHiddenLocked(key).empty();
}

Result<void> GameStore::SetTitlesHidden(const std::vector<std::string>& keys, bool hidden) {
  std::lock_guard lock(mutex_);
  const auto written = Transact([&]() -> Result<void> {
    for (const std::string& key : keys) {
      if (auto done = WriteTitleHidden(key, hidden); !done) return done;
    }
    return {};
  });
  if (!written) return written;
  for (const std::string& key : keys) {
    if (hidden) {
      hidden_titles_.insert(key);
    } else {
      hidden_titles_.erase(key);
    }
  }
  return {};
}

void GameStore::Load() {
  metadata_.Load();
  std::lock_guard lock(mutex_);
  games_ = std::make_shared<std::vector<model::Game>>();
  read_only_ = false;
  ++revision_;

  // Writers outside Transact too: SQLite itself refuses them.
  const auto refuse_writes = [this] {
    read_only_ = true;
    if (db_.IsOpen()) (void)db_.Exec("PRAGMA query_only = ON");
  };
  if (auto opened = Open(); !opened) {
    refuse_writes();
    log::Error("could not open the library at {} ({}); not saving any changes", file_.string(),
               opened.error().message);
    return;
  }
  // Part of a library isn't saved over: an id a missing row holds could be handed out again.
  if (auto read = ReadAll(); !read) {
    refuse_writes();
    log::Error("could not read the library at {} ({}); not saving any changes", file_.string(),
               read.error().message);
    return;
  }
  PruneDownloadOrigins();
  log::Info("loaded {} game(s) from {}", Games().size(), file_.string());
}

void GameStore::CanonicalTags(model::Game& game) const {
  // A tag matches another in any case: the one spelling kept is lowercase for the tags Mira gives a
  // meaning, so every exact check finds them, and for any other the library's, else Title Case.
  const auto spelled = [&](const std::string& tag) -> std::string {
    for (const std::string_view meaning : kMeaningTags)
      if (strings::EqualsIgnoreCase(tag, meaning)) return std::string(meaning);
    for (const model::Game& other : *games_) {
      if (other.id == game.id) continue;
      for (const std::string& known : other.tags)
        if (strings::EqualsIgnoreCase(known, tag)) return known;
    }
    return strings::TitleCase(tag);
  };
  std::vector<std::string> tags;
  for (const std::string& tag : game.tags) {
    std::string kept = spelled(tag);
    if (std::ranges::none_of(
            tags, [&](const std::string& t) { return strings::EqualsIgnoreCase(t, kept); }))
      tags.push_back(std::move(kept));
  }
  game.tags = std::move(tags);
}

Result<void> GameStore::Write(model::Game& game) {
  CanonicalTags(game);
  if (game.status == model::GameStatus::Ready || game.status == model::GameStatus::SettingUp) {
    game.setup = model::SetupStep::None;
  } else if (game.status == model::GameStatus::NotSetUp && game.setup == model::SetupStep::None) {
    game.setup = model::SetupStep::Failed;
  }
  static const std::string sql = [] {
    const std::vector<std::string_view> columns = Columns();
    return std::format("INSERT INTO games({}) VALUES({}) ON CONFLICT(id) DO UPDATE SET {}",
                       Joined(columns, "{}"),
                       Joined(std::vector<std::string_view>(columns.size(), "?"), "{}"),
                       Joined(columns, "{0} = excluded.{0}"));
  }();
  auto insert = db_.Cached(sql);
  if (!insert) return std::unexpected(insert.error());

  const json document = model::ToJson(game);
  int index = 1;
  for (const std::string_view name : kTextColumns)
    insert->Bind(index++, document[name].get<std::string>());
  for (const std::string_view name : kIntColumns)
    insert->Bind(index++, document[name].get<std::int64_t>());
  for (const std::string_view name : kJsonColumns)
    insert->Bind(index++, core::Dump(document[name]));
  insert->Bind(index++, std::int64_t{game.reviewed});
  if (game.last_played_at) {
    insert->Bind(index, *game.last_played_at);
  } else {
    insert->BindNull(index);
  }
  if (auto done = insert->Run(); !done) return done;

  if (auto done = db_.RunCached("DELETE FROM game_tags WHERE game_id = ?", game.id); !done)
    return done;
  auto add = db_.Cached("INSERT OR IGNORE INTO game_tags(game_id, position, tag) VALUES(?, ?, ?)");
  if (!add) return std::unexpected(add.error());
  std::int64_t position = 0;
  for (const std::string& tag : game.tags) {
    if (auto done = add->Bind(1, game.id).Bind(2, position++).Bind(3, tag).Run(); !done)
      return done;
  }
  return {};
}

Result<void> GameStore::Delete(const std::string& id) {
  if (auto done = db_.Run("DELETE FROM games WHERE id = ?", id); !done) return done;
  // Found again, it's a new install.
  if (auto done = db_.Run("DELETE FROM store_installs WHERE game_id = ?", id); !done) return done;
  // Its sessions stay; one still open is never counted now.
  return db_.Run("UPDATE sessions SET counted = 1 WHERE game_id = ? AND counted = 0", id);
}

Result<void> GameStore::Transact(const std::function<Result<void>()>& write) {
  ++revision_;
  if (read_only_) {
    return Err("games_read_only",
               std::format("the library at {} couldn't be opened or imported", file_.string()),
               "See mirad's log for why, then restart mirad.");
  }
  Transaction transaction(db_);
  if (auto begun = transaction.Begin(); !begun) return begun;
  if (auto written = write(); !written) return written;
  return transaction.Commit();
}

std::string GameStore::SettingsSnapshot() {
  std::lock_guard lock(mutex_);
  if (!db_.IsOpen()) return {};
  auto select = db_.Prepare("SELECT toml FROM settings_snapshot WHERE id = 1");
  if (!select) return {};
  auto row = select->Step();
  return row && *row ? select->Text(0) : std::string();
}

void GameStore::KeepSettingsSnapshot(const std::string& toml) {
  std::lock_guard lock(mutex_);
  if (!db_.IsOpen()) return;
  auto keep =
      db_.Prepare("INSERT OR REPLACE INTO settings_snapshot(id, saved_at, toml) VALUES(1, ?, ?)");
  if (!keep) return;
  if (auto done = keep->Bind(1, model::NowSeconds()).Bind(2, toml).Run(); !done) {
    log::Warn("could not keep a copy of the settings: {}", done.error().message);
  }
}

json GameStore::UiState() {
  std::lock_guard lock(mutex_);
  if (!db_.IsOpen()) return json::object();
  auto select = db_.Prepare("SELECT state FROM ui_state WHERE id = 1");
  if (!select) return json::object();
  auto row = select->Step();
  if (!row || !*row) return json::object();
  json state = json::parse(select->Text(0), nullptr, false);
  return state.is_object() ? state : json::object();
}

Result<void> GameStore::KeepUiState(const json& state) {
  std::lock_guard lock(mutex_);
  if (!db_.IsOpen()) return Err("database_error", "the library isn't open");
  auto keep = db_.Prepare("INSERT OR REPLACE INTO ui_state(id, state) VALUES(1, ?)");
  if (!keep) return std::unexpected(keep.error());
  auto done = keep->Bind(1, core::Dump(state)).Run();
  if (!done) log::Warn("could not save the window state: {}", done.error().message);
  return done;
}

namespace {
// A source's row with hidden mode's choice beside it, NULL when there is none.
constexpr std::string_view kSourceSelect =
    "SELECT id, added, enabled, in_sidebar, position, imported_at, hidden_sidebar.shown, "
    "in_library "
    "FROM sources LEFT JOIN hidden_sidebar ON hidden_sidebar.source = sources.id";

// Columns: kSourceSelect's.
SourceState ReadSource(const Statement& row) {
  return SourceState{
      .id = row.Text(0),
      .added = row.Int(1) != 0,
      .enabled = row.Int(2) != 0,
      .in_library = row.Int(7) != 0,
      .in_sidebar = row.Int(3) != 0,
      .in_hidden_sidebar = row.IsNull(6) ? std::nullopt : std::optional<bool>(row.Int(6) != 0),
      .position = static_cast<int>(row.Int(4)),
      .imported_at = row.Int(5)};
}
}  // namespace

std::vector<SourceState> GameStore::Sources() const {
  std::lock_guard lock(mutex_);
  std::vector<SourceState> sources;
  if (!db_.IsOpen()) return sources;
  auto select = db_.Prepare(std::format("{} ORDER BY position, id", kSourceSelect));
  if (!select) return sources;
  auto row = select->Step();
  for (; row && *row; row = select->Step()) sources.push_back(ReadSource(*select));
  if (!row) log::Error("could not read the sources: {}", row.error().message);
  return sources;
}

SourceState GameStore::Source(const std::string& id) const {
  std::lock_guard lock(mutex_);
  return SourceLocked(id);
}

SourceState GameStore::UpdateSource(const std::string& id,
                                    const std::function<void(SourceState&)>& change) {
  std::lock_guard lock(mutex_);
  SourceState state = SourceLocked(id);
  change(state);
  SaveSourceLocked(state);
  return state;
}

SourceState GameStore::SourceLocked(const std::string& id) const {
  SourceState state{.id = id};
  if (!db_.IsOpen()) return state;
  auto select = db_.Prepare(std::format("{} WHERE id = ?", kSourceSelect));
  if (!select) return state;
  auto row = select->Bind(1, id).Step();
  if (row && *row) state = ReadSource(*select);
  if (!row) log::Error("could not read the source {}: {}", id, row.error().message);
  return state;
}

void GameStore::SaveSource(const SourceState& state) {
  std::lock_guard lock(mutex_);
  SaveSourceLocked(state);
}

void GameStore::SaveSourceLocked(const SourceState& state) {
  if (!db_.IsOpen()) return;
  const auto written = Transact([&]() -> Result<void> {
    auto keep = db_.Prepare(
        "INSERT OR REPLACE INTO sources(id, added, enabled, in_sidebar, position, imported_at, "
        "in_library) VALUES(?, ?, ?, ?, ?, ?, ?)");
    if (!keep) return std::unexpected(keep.error());
    if (auto done = keep->Bind(1, state.id)
                        .Bind(2, std::int64_t{state.added})
                        .Bind(3, std::int64_t{state.enabled})
                        .Bind(4, std::int64_t{state.in_sidebar})
                        .Bind(5, std::int64_t{state.position})
                        .Bind(6, state.imported_at)
                        .Bind(7, std::int64_t{state.in_library})
                        .Run();
        !done)
      return done;
    auto hidden =
        state.in_hidden_sidebar
            ? db_.Prepare("INSERT OR REPLACE INTO hidden_sidebar(source, shown) VALUES(?, ?)")
            : db_.Prepare("DELETE FROM hidden_sidebar WHERE source = ?");
    if (!hidden) return std::unexpected(hidden.error());
    hidden->Bind(1, state.id);
    if (state.in_hidden_sidebar) hidden->Bind(2, std::int64_t{*state.in_hidden_sidebar});
    return hidden->Run();
  });
  if (!written) log::Warn("could not save the source {}: {}", state.id, written.error().message);
}

bool GameStore::HiddenSidebarMirrors() const {
  std::lock_guard lock(mutex_);
  if (!db_.IsOpen()) return true;
  auto select = db_.Prepare("SELECT 1 FROM hidden_sidebar LIMIT 1");
  if (!select) return true;
  auto row = select->Step();
  return !(row && *row);
}

void GameStore::SetHiddenSidebar(const std::map<std::string, bool>& shown) {
  std::lock_guard lock(mutex_);
  if (!db_.IsOpen()) return;
  const auto written = Transact([&]() -> Result<void> {
    auto clear = db_.Prepare("DELETE FROM hidden_sidebar");
    if (!clear) return std::unexpected(clear.error());
    if (auto done = clear->Run(); !done) return done;
    for (const auto& [id, on] : shown) {
      // Read through the sources table, so each needs a row there too.
      auto source = db_.Prepare("INSERT OR IGNORE INTO sources(id) VALUES(?)");
      if (!source) return std::unexpected(source.error());
      if (auto done = source->Bind(1, id).Run(); !done) return done;
      if (auto done = db_.Run("INSERT INTO hidden_sidebar(source, shown) VALUES(?, ?)", id,
                              std::int64_t{on});
          !done)
        return done;
    }
    return {};
  });
  if (!written) log::Warn("could not save hidden mode's sidebar: {}", written.error().message);
}

void GameStore::SetSourceOrder(const std::vector<std::string>& ids) {
  std::lock_guard lock(mutex_);
  if (!db_.IsOpen()) return;
  const auto written = Transact([&]() -> Result<void> {
    std::int64_t position = 0;
    for (const std::string& id : ids) {
      ++position;
      if (auto done = db_.Run("INSERT OR IGNORE INTO sources(id) VALUES(?)", id); !done)
        return done;
      if (auto done = db_.Run("UPDATE sources SET position = ? WHERE id = ?", position, id); !done)
        return done;
    }
    return {};
  });
  if (!written) log::Warn("could not save the source order: {}", written.error().message);
}

void GameStore::MarkSourceAdded(const std::string& id, bool imported) {
  std::lock_guard lock(mutex_);
  if (!db_.IsOpen()) return;
  auto insert = db_.Prepare("INSERT OR IGNORE INTO sources(id) VALUES(?)");
  if (!insert) return;
  if (auto done = insert->Bind(1, id).Run(); !done) {
    log::Warn("could not mark the source {} added: {}", id, done.error().message);
    return;
  }
  // Newly added: on and in the sidebar too. SET reads the old row, so `added` here is before this
  // update.
  auto update =
      imported
          ? db_.Prepare(
                "UPDATE sources SET enabled = enabled OR NOT added, in_sidebar = in_sidebar OR "
                "NOT added, added = 1, imported_at = ? WHERE id = ?")
          : db_.Prepare(
                "UPDATE sources SET enabled = enabled OR NOT added, in_sidebar = in_sidebar OR "
                "NOT added, added = 1 WHERE id = ?");
  if (!update) return;
  auto& bound = imported ? update->Bind(1, model::NowSeconds()).Bind(2, id) : update->Bind(1, id);
  if (auto done = bound.Run(); !done) {
    log::Warn("could not mark the source {} added: {}", id, done.error().message);
  }
}

model::Game GameStore::HandOut(model::Game game) const {
  game.steam_match = metadata_.SteamMatch(game.id);
  return game;
}

std::vector<model::Game> GameStore::All() const {
  std::lock_guard lock(mutex_);
  std::vector<model::Game> all;
  all.reserve(Games().size());
  for (const model::Game& game : Games()) all.push_back(HandOut(game));
  return all;
}

std::shared_ptr<const std::vector<model::Game>> GameStore::Snapshot() const {
  std::lock_guard lock(mutex_);
  return games_;
}

std::vector<model::Game>& GameStore::Mutable() {
  if (games_.use_count() > 1) games_ = std::make_shared<std::vector<model::Game>>(*games_);
  return *games_;
}

std::optional<model::Game> GameStore::Find(const std::string& id) const {
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find(Games(), id, &model::Game::id);
  if (it == Games().end()) return std::nullopt;
  return HandOut(*it);
}

bool GameStore::Contains(const std::string& id) const {
  std::lock_guard lock(mutex_);
  return std::ranges::contains(Games(), id, &model::Game::id);
}

std::map<std::string, int> GameStore::CountBySource(bool skip_hidden) const {
  std::lock_guard lock(mutex_);
  std::map<std::string, int> counts;
  for (const model::Game& game : Games()) {
    if (skip_hidden && IsHidden(game)) continue;
    if (std::string id = SourceIdOf(game.source); !id.empty()) ++counts[std::move(id)];
  }
  return counts;
}

std::optional<model::Game> GameStore::FindByInstallPath(const std::string& install_path) const {
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find(Games(), install_path, &model::Game::install_path);
  if (it == Games().end()) return std::nullopt;
  return HandOut(*it);
}

bool GameStore::HasInstallUnder(const std::string& dir) const {
  std::lock_guard lock(mutex_);
  return std::ranges::any_of(Games(), [&dir](const model::Game& game) {
    return game.install_path.size() > dir.size() && game.install_path.starts_with(dir) &&
           game.install_path[dir.size()] == '/';
  });
}

std::string GameStore::NextId(const std::string& name, const std::string& install_path,
                              const std::string& exe_path) const {
  const std::string base = strings::IdSlug(name);
  std::lock_guard lock(mutex_);
  if (!install_path.empty() && db_.IsOpen()) {
    // Downloaded again from a removed game's links.
    if (const auto origin = OriginOf(install_path);
        origin && !origin->id.empty() &&
        !std::ranges::contains(Games(), origin->id, &model::Game::id)) {
      if (auto kept = db_.Prepare("SELECT 1 FROM removed_games WHERE id = ? LIMIT 1")) {
        const auto row = kept->Bind(1, origin->id).Step();
        if (row && *row) return origin->id;
      }
    }
    auto kept = db_.Prepare(
        "SELECT id FROM removed_games WHERE install_path = ?1 AND (?2 = '' OR "
        "json_extract(record, '$.exe_path') = ?2) ORDER BY removed_at DESC");
    if (kept) {
      kept->Bind(1, install_path).Bind(2, exe_path);
      for (auto row = kept->Step(); row && *row; row = kept->Step()) {
        if (!std::ranges::contains(Games(), kept->Text(0), &model::Game::id)) return kept->Text(0);
      }
    }
  }
  // A removed game's id keeps its play history and settings, which a new game of the same name
  // mustn't take.
  const auto used = [&](const std::string& id) {
    if (std::ranges::any_of(Games(), [&](const model::Game& g) { return g.id == id; })) return true;
    if (!db_.IsOpen()) return false;
    if (auto kept = db_.Prepare("SELECT 1 FROM removed_games WHERE id = ? LIMIT 1")) {
      const auto row = kept->Bind(1, id).Step();
      if (row && *row) return true;
    }
    auto select = db_.Prepare("SELECT 1 FROM sessions WHERE game_id = ? LIMIT 1");
    if (!select) return false;
    const auto row = select->Bind(1, id).Step();
    return row && *row;
  };
  if (!used(base)) return base;
  for (int suffix = 2;; ++suffix) {
    const std::string candidate = std::format("{}-{}", base, suffix);
    if (!used(candidate)) return candidate;
  }
}

Result<void> GameStore::Upsert(model::Game game) {
  if (auto valid = CheckId(game.id); !valid) return valid;
  std::lock_guard lock(mutex_);
  const bool adopted = AdoptHiddenTitle(game);
  const auto found = std::ranges::find(Games(), game.id, &model::Game::id);
  const bool known = found != Games().end();
  const auto at = found - Games().begin();
  const auto written = Transact([&]() -> Result<void> {
    if (!known) {
      if (auto done = Reattach(game); !done) return done;
    }
    if (auto done = Write(game); !done) return done;
    return adopted ? WriteTitleHidden(game.id, false) : Result<void>{};
  });
  if (!written) return written;
  if (adopted) hidden_titles_.erase(game.id);
  auto& games = Mutable();
  if (known) {
    games[at] = std::move(game);
  } else {
    games.push_back(std::move(game));
  }
  return {};
}

std::string GameStore::KeptDataDir(const std::string& id) const {
  std::lock_guard lock(mutex_);
  if (!db_.IsOpen()) return {};
  auto select = db_.Prepare(
      "SELECT COALESCE(json_extract(record, '$.data_dir'), '') FROM removed_games WHERE id = ?");
  if (!select) return {};
  const auto row = select->Bind(1, id).Step();
  if (!row || !*row) return {};
  const std::string dir = select->Text(0);
  if (dir.empty() || std::ranges::any_of(Games(), [&](const model::Game& game) {
        return paths::Same(game.data_dir, dir);
      }))
    return {};
  // Another removed game kept it too, and still has it to come back to.
  auto shared = db_.Prepare(
      "SELECT 1 FROM removed_games WHERE id != ?1 AND json_extract(record, '$.data_dir') = ?2 "
      "LIMIT 1");
  if (!shared) return {};
  if (const auto other = shared->Bind(1, id).Bind(2, dir).Step(); !other || *other) return {};
  std::error_code ec;
  return fs::is_directory(dir, ec) ? dir : std::string();
}

std::vector<RemovedGame> GameStore::Removed() const {
  std::lock_guard lock(mutex_);
  std::vector<RemovedGame> removed;
  if (!db_.IsOpen()) return removed;
  auto select = db_.Prepare(
      "SELECT id, install_path, COALESCE(json_extract(record, '$.name'), ''), "
      "COALESCE(json_extract(record, '$.exe_path'), ''), "
      "COALESCE(json_extract(record, '$.data_dir'), ''), removed_at, "
      "COALESCE(json_extract(record, '$.source'), ''), COALESCE(json_extract(record, '$.tags'), "
      "'[]'), COALESCE(json_extract(record, '$.download_links'), '[]'), (SELECT "
      "COALESCE(SUM(duration_seconds), 0) FROM sessions s WHERE s.game_id = r.id "
      "AND finished = 1), (SELECT COALESCE(MAX(ended_at), 0) FROM sessions s WHERE s.game_id = "
      "r.id AND finished = 1) FROM removed_games r ORDER BY removed_at DESC");
  if (!select) return removed;
  for (auto row = select->Step(); row && *row; row = select->Step()) {
    RemovedGame game{.id = select->Text(0),
                     .name = select->Text(2),
                     .install_path = select->Text(1),
                     .exe_path = select->Text(3),
                     .data_dir = select->Text(4),
                     .removed_at = select->Int(5),
                     .source = select->Text(6),
                     .tags = {},
                     .play_seconds = select->Int(9),
                     .last_played_at = select->Int(10),
                     .download_links = {}};
    // Records kept before sources were: a store title's id names its store.
    if (game.source.empty()) {
      const std::string prefix = game.id.substr(0, game.id.find('-'));
      game.source = game.install_path.empty() && prefix != game.id ? prefix : "local";
    }
    game.tags = core::JsonStrings(json::parse(select->Text(7), nullptr, false));
    game.download_links = core::JsonStrings(json::parse(select->Text(8), nullptr, false));
    if (!std::ranges::contains(Games(), game.id, &model::Game::id))
      removed.push_back(std::move(game));
  }
  return removed;
}

Result<void> GameStore::NoteDownload(const std::string& path, const std::vector<std::string>& links,
                                     const std::string& id) {
  std::lock_guard lock(mutex_);
  std::vector<model::Game> found;
  for (const model::Game& game : Games()) {
    if (game.install_path == path || game.install_path.starts_with(path + "/"))
      found.push_back(game);
  }
  if (found.empty()) {
    return db_.Run("INSERT OR REPLACE INTO download_origins(path, links, game_id) VALUES(?, ?, ?)",
                   path, core::Dump(json(links)), id);
  }
  for (model::Game& game : found) game.download_links = links;
  const auto written = Transact([&]() -> Result<void> {
    for (model::Game& game : found)
      if (auto done = Write(game); !done) return done;
    return {};
  });
  if (!written) return written;
  auto& games = Mutable();
  for (model::Game& game : found)
    *std::ranges::find(games, game.id, &model::Game::id) = std::move(game);
  return {};
}

std::optional<GameStore::DownloadOrigin> GameStore::OriginOf(
    const std::string& install_path) const {
  if (install_path.empty() || !db_.IsOpen()) return std::nullopt;
  auto select = db_.Prepare(
      "SELECT path, links, game_id FROM download_origins WHERE ?1 = path OR "
      "substr(?1, 1, length(path) + 1) = path || '/' ORDER BY length(path) DESC LIMIT 1");
  if (!select) return std::nullopt;
  const auto row = select->Bind(1, install_path).Step();
  if (!row || !*row) return std::nullopt;
  return DownloadOrigin{.path = select->Text(0),
                        .links = core::JsonStrings(json::parse(select->Text(1), nullptr, false)),
                        .id = select->Text(2)};
}

void GameStore::PruneDownloadOrigins() {
  auto select = db_.Prepare("SELECT path FROM download_origins");
  if (!select) return;
  std::vector<std::string> gone;
  std::error_code ec;
  for (auto row = select->Step(); row && *row; row = select->Step())
    if (!fs::exists(select->Text(0), ec)) gone.push_back(select->Text(0));
  for (const std::string& path : gone) {
    if (auto done = db_.Run("DELETE FROM download_origins WHERE path = ?", path); !done)
      log::Warn("could not forget the download at {}: {}", path, done.error().message);
  }
}

Result<void> GameStore::ForgetRemoved(const std::string& id, bool history) {
  std::lock_guard lock(mutex_);
  return Transact([&]() -> Result<void> {
    for (const char* sql :
         {"DELETE FROM removed_games WHERE id = ?", "DELETE FROM cloud_sync WHERE game_id = ?",
          "DELETE FROM remote_sync WHERE game_id = ?",
          "DELETE FROM store_playtime WHERE game_id = ?"}) {
      if (auto done = db_.Run(sql, id); !done) return done;
    }
    return history ? db_.Run("DELETE FROM sessions WHERE game_id = ?", id) : Result<void>{};
  });
}

Result<void> GameStore::KeepRecord(const model::Game& game) {
  const json document = model::ToJson(game);
  json record = json::object();
  for (const std::string_view field : kKeptFields) {
    if (document.contains(field)) record[field] = document[field];
  }
  // A store title's hidden mark is kept in hidden_titles, which unhiding it in the store list
  // clears; and it's found again by its id, not by its folder.
  const bool title = !TitleKey(game).empty();
  if (title) {
    std::vector<std::string> tags = game.tags;
    std::erase(tags, "hidden");
    record["tags"] = tags;
  }
  auto insert = db_.Prepare(
      "INSERT OR REPLACE INTO removed_games(id, install_path, record, removed_at) "
      "VALUES(?, ?, ?, ?)");
  if (!insert) return std::unexpected(insert.error());
  return insert->Bind(1, game.id)
      .Bind(2, title ? std::string() : game.install_path)
      .Bind(3, core::Dump(record))
      .Bind(4, model::NowSeconds())
      .Run();
}

Result<void> GameStore::Reattach(model::Game& game) {
  auto kept = db_.Prepare("SELECT record FROM removed_games WHERE id = ?");
  if (!kept) return std::unexpected(kept.error());
  auto row = kept->Bind(1, game.id).Step();
  if (!row) return std::unexpected(row.error());
  if (*row) {
    const json record = json::parse(kept->Text(0), nullptr, /*allow_exceptions=*/false);
    if (record.is_object()) Restore(game, record, Games());
    if (auto done = db_.Run("DELETE FROM removed_games WHERE id = ?", game.id); !done) return done;
  }
  if (const auto origin = OriginOf(game.install_path)) {
    game.download_links = origin->links;
    if (auto done = db_.Run("DELETE FROM download_origins WHERE path = ?", origin->path); !done)
      return done;
  }

  auto select = db_.Prepare(
      "SELECT SUM(duration_seconds), MAX(ended_at), MAX(started_at) FROM sessions WHERE game_id = "
      "? AND finished = 1");
  if (!select) return std::unexpected(select.error());
  row = select->Bind(1, game.id).Step();
  if (!row) return std::unexpected(row.error());
  if (!*row || select->IsNull(0)) return {};
  // The larger figure wins, as with a store's own play time.
  game.play_seconds = std::max(game.play_seconds, select->Int(0));
  game.last_played_at = std::max(game.last_played_at.value_or(0), select->Int(1));
  game.last_session_at = std::max(game.last_session_at, select->Int(2));
  return {};
}

Result<void> GameStore::Merge(const std::optional<model::Game>& base, model::Game& game) {
  if (auto valid = CheckId(game.id); !valid) return valid;
  std::lock_guard lock(mutex_);
  auto it = std::ranges::find(Games(), game.id, &model::Game::id);
  model::Game merged = game;
  if (it != Games().end() && base) {
    const nlohmann::json before = model::ToJson(*base);
    const nlohmann::json edited = model::ToJson(game);
    nlohmann::json live = model::ToJson(*it);
    for (const auto& [key, value] : edited.items()) {
      if (key != "tags" && before.value(key, nlohmann::json()) != value) live[key] = value;
    }
    merged = model::GameFromJson(live);
    for (const std::string& tag : game.tags) {
      if (std::ranges::find(base->tags, tag) == base->tags.end() &&
          std::ranges::find(merged.tags, tag) == merged.tags.end()) {
        merged.tags.push_back(tag);
      }
    }
    std::erase_if(merged.tags, [&](const std::string& tag) {
      return std::ranges::find(base->tags, tag) != base->tags.end() &&
             std::ranges::find(game.tags, tag) == game.tags.end();
    });
  }
  const bool adopted = AdoptHiddenTitle(merged);
  const auto written = Transact([&]() -> Result<void> {
    if (it == Games().end()) {
      if (auto done = Reattach(merged); !done) return done;
    }
    if (auto done = Write(merged); !done) return done;
    return adopted ? WriteTitleHidden(merged.id, false) : Result<void>{};
  });
  if (!written) return written;
  if (adopted) hidden_titles_.erase(merged.id);
  auto& games = Mutable();
  if (const auto at = std::ranges::find(games, merged.id, &model::Game::id); at == games.end()) {
    games.push_back(merged);
  } else {
    *at = merged;
  }
  game = std::move(merged);
  return {};
}

Result<void> GameStore::MoveSessions(const std::string& from, const std::string& to) {
  std::lock_guard lock(mutex_);
  return db_.Run("UPDATE OR IGNORE sessions SET game_id = ? WHERE game_id = ?", to, from);
}

Result<void> GameStore::Rekey(const std::string& from, const std::string& to) {
  if (auto valid = CheckId(to); !valid) return valid;
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find(Games(), from, &model::Game::id);
  if (it == Games().end() || std::ranges::contains(Games(), to, &model::Game::id)) return {};
  // A game that's playing writes its session under the old id when it ends.
  auto open = db_.Prepare("SELECT 1 FROM sessions WHERE game_id = ? AND finished = 0 LIMIT 1");
  if (!open) return std::unexpected(open.error());
  open->Bind(1, from);
  if (auto row = open->Step(); row && *row) return Err(codes::kGameRunning, "the game is running");
  model::Game moved = *it;
  moved.id = to;
  const auto written = Transact([&]() -> Result<void> {
    if (auto done = Write(moved); !done) return done;
    for (const char* sql : {"UPDATE OR IGNORE sessions SET game_id = ? WHERE game_id = ?",
                            "UPDATE OR IGNORE cloud_sync SET game_id = ? WHERE game_id = ?",
                            "UPDATE OR IGNORE remote_sync SET game_id = ? WHERE game_id = ?",
                            "UPDATE OR IGNORE store_playtime SET game_id = ? WHERE game_id = ?",
                            "UPDATE OR IGNORE store_installs SET game_id = ? WHERE game_id = ?"}) {
      if (auto done = db_.Run(sql, to, from); !done) return done;
    }
    // Settings kept from an earlier removal of `to` give way to the game's own now, rather than
    // coming back over it later.
    if (auto done = db_.Run("DELETE FROM removed_games WHERE id = ?", to); !done) return done;
    return Delete(from);
  });
  if (!written) return written;
  auto& games = Mutable();
  *std::ranges::find(games, from, &model::Game::id) = std::move(moved);
  return {};
}

Result<model::Game> GameStore::Update(const std::string& id,
                                      std::function<void(model::Game&)> mutator) {
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find(Games(), id, &model::Game::id);
  if (it == Games().end())
    return Err(codes::kGameNotFound, std::format("no game with id \"{}\"", id));
  model::Game updated = *it;
  mutator(updated);
  updated.updated_at = model::NowSeconds();
  if (auto written = Transact([&] { return Write(updated); }); !written)
    return std::unexpected(written.error());
  *std::ranges::find(Mutable(), id, &model::Game::id) = updated;
  return HandOut(std::move(updated));
}

Result<model::Game> GameStore::FinishSession(const PlaySession& session,
                                             std::function<void(model::Game&)> mutator) {
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find(Games(), session.game_id, &model::Game::id);
  if (it == Games().end())
    return Err(codes::kGameNotFound, std::format("no game with id \"{}\"", session.game_id));
  model::Game updated = *it;
  mutator(updated);
  updated.updated_at = model::NowSeconds();
  const auto written = Transact([&]() -> Result<void> {
    if (auto done = Write(updated); !done) return done;
    auto insert = db_.Prepare(
        "INSERT INTO sessions(game_id, started_at, ended_at, duration_seconds, exit_code, signal, "
        "incomplete, "
        "finished, counted) VALUES(?, ?, ?, ?, ?, ?, ?, 1, 1) "
        "ON CONFLICT(game_id, started_at) DO UPDATE SET ended_at = excluded.ended_at, "
        "duration_seconds = excluded.duration_seconds, exit_code = excluded.exit_code, signal = "
        "excluded.signal, "
        "incomplete = excluded.incomplete, finished = 1, counted = 1");
    if (!insert) return std::unexpected(insert.error());
    return insert->Bind(1, session.game_id)
        .Bind(2, session.started_at)
        .Bind(3, session.ended_at)
        .Bind(4, session.duration_seconds)
        .Bind(5, std::int64_t{session.exit_code})
        .Bind(6, std::int64_t{session.signal})
        .Bind(7, std::int64_t{session.incomplete})
        .Run();
  });
  if (!written) return std::unexpected(written.error());
  *std::ranges::find(Mutable(), session.game_id, &model::Game::id) = updated;
  return updated;
}

std::vector<PlaySession> GameStore::Sessions(const std::string& id, int limit) const {
  std::lock_guard lock(mutex_);
  std::vector<PlaySession> sessions;
  if (!db_.IsOpen()) return sessions;
  auto select = db_.Prepare(
      "SELECT started_at, ended_at, duration_seconds, exit_code, signal, incomplete FROM sessions "
      "WHERE game_id = ? AND finished = 1 ORDER BY started_at DESC LIMIT ?");
  if (!select) return sessions;
  select->Bind(1, id).Bind(2, std::int64_t{limit});
  auto row = select->Step();
  for (; row && *row; row = select->Step()) {
    sessions.push_back({.game_id = id,
                        .started_at = select->Int(0),
                        .ended_at = select->Int(1),
                        .duration_seconds = select->Int(2),
                        .exit_code = static_cast<int>(select->Int(3)),
                        .signal = static_cast<int>(select->Int(4)),
                        .incomplete = select->Int(5) != 0});
  }
  if (!row) log::Error("could not read the sessions of {}: {}", id, row.error().message);
  return sessions;
}

Result<std::vector<model::Game>> GameStore::UpdateMany(const std::vector<std::string>& ids,
                                                       std::function<bool(model::Game&)> mutator) {
  std::lock_guard lock(mutex_);
  std::vector<model::Game> updated;
  const std::set<std::string> wanted(ids.begin(), ids.end());
  for (const model::Game& game : Games()) {
    if (!wanted.contains(game.id)) continue;
    model::Game copy = game;
    if (!mutator(copy)) continue;
    copy.updated_at = model::NowSeconds();
    updated.push_back(std::move(copy));
  }
  if (updated.empty()) return updated;
  const auto written = Transact([&]() -> Result<void> {
    for (model::Game& game : updated) {
      if (auto done = Write(game); !done) return done;
    }
    return {};
  });
  if (!written) return std::unexpected(written.error());
  auto& games = Mutable();
  for (const model::Game& game : updated)
    *std::ranges::find(games, game.id, &model::Game::id) = game;
  for (model::Game& game : updated) game = HandOut(std::move(game));
  return updated;
}

Result<std::vector<std::string>> GameStore::RemoveMany(const std::vector<std::string>& ids,
                                                       bool forget) {
  std::lock_guard lock(mutex_);
  std::vector<std::string> removed;
  std::vector<std::string> still_hidden;  // store titles that stay hidden once their game is gone
  for (const model::Game& game : Games()) {
    if (std::ranges::find(ids, game.id) == ids.end()) continue;
    removed.push_back(game.id);
    if (IsHidden(game) && !TitleKey(game).empty()) still_hidden.push_back(game.id);
  }
  if (removed.empty()) return removed;
  const auto deleted = Transact([&]() -> Result<void> {
    for (const model::Game& game : Games()) {
      if (!std::ranges::contains(removed, game.id)) continue;
      if (!forget) {
        if (auto kept = KeepRecord(game); !kept) return kept;
        continue;
      }
      for (const char* sql :
           {"DELETE FROM removed_games WHERE id = ?", "DELETE FROM cloud_sync WHERE game_id = ?",
            "DELETE FROM remote_sync WHERE game_id = ?",
            "DELETE FROM store_playtime WHERE game_id = ?"}) {
        if (auto done = db_.Run(sql, game.id); !done) return done;
      }
    }
    for (const model::Game& game : Games()) {
      if (!std::ranges::contains(removed, game.id) || !game.source_ref.starts_with(kLutrisRef))
        continue;
      if (auto done = db_.Run("INSERT OR IGNORE INTO lutris_dropped(slug) VALUES(?)",
                              game.source_ref.substr(kLutrisRef.size()));
          !done)
        return done;
    }
    for (const std::string& id : removed) {
      if (auto done = Delete(id); !done) return done;
    }
    for (const std::string& key : still_hidden) {
      if (auto done = WriteTitleHidden(key, true); !done) return done;
    }
    return {};
  });
  if (!deleted) return std::unexpected(deleted.error());
  std::erase_if(Mutable(), [&](const model::Game& game) {
    return std::ranges::find(removed, game.id) != removed.end();
  });
  hidden_titles_.insert(still_hidden.begin(), still_hidden.end());
  return removed;
}

Result<void> GameStore::Remove(const std::string& id, bool forget) {
  auto removed = RemoveMany({id}, forget);
  if (!removed) return std::unexpected(removed.error());
  if (removed->empty()) return Err(codes::kGameNotFound, std::format("no game with id \"{}\"", id));
  return {};
}

std::string SourceIdOf(const std::string& game_source) {
  if (game_source == "scan" || game_source == "manual" || game_source == "desktop-entry" ||
      game_source == "local") {
    return "local";
  }
  // A launcher isn't one of its games, and a streamed game belongs to another computer.
  if (game_source == "launcher" || game_source == "stream") return "";
  return game_source;
}

}  // namespace mira::store
