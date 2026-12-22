#include "saves/Backups.h"

#include <sys/stat.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <format>
#include <map>
#include <mutex>
#include <set>

#include "api/ErrorCodes.h"
#include "config/Resolver.h"
#include "core/AtomicFile.h"
#include "core/Files.h"
#include "core/Json.h"
#include "core/Lane.h"
#include "core/Log.h"
#include "core/Paths.h"

namespace mira::saves {
namespace {
using nlohmann::json;
namespace fs = std::filesystem;

constexpr const char* kSnapshotFile = "snapshot.json";
constexpr const char* kStateFile = "state.json";
constexpr const char* kPinnedFile = "pinned";  // beside snapshot.json, which never changes
constexpr std::string_view kPartial = ".partial";
// Left free beyond the copies, so a backup never fills the disk to the last byte.
constexpr std::uintmax_t kSpareBytes = 64ull << 20;

// Held while a game's backup folder is read and changed, since pinning and deleting don't claim the
// game: a prune can't take a backup pinned after it listed them, nor a delete one being restored.
std::unique_lock<std::mutex> LockBackups(const fs::path& dir) {
  static std::mutex guard;
  static std::map<std::string, std::mutex> folders;
  const std::lock_guard lock(guard);
  return std::unique_lock(folders[dir.string()]);
}

bool Counted(std::string_view reason) {
  return reason == kFirst || reason == kAfterPlay || reason == kManual;
}

// A relative '/'-separated path that stays inside the folder it's joined to.
bool SafeRelative(std::string_view path) {
  if (path.empty() || path.front() == '/') return false;
  for (const fs::path& part : fs::path(path))
    if (part == ".." || part == ".") return false;
  return true;
}

std::string Megabytes(std::uintmax_t bytes) {
  return std::format("{:.1f} MB", static_cast<double>(bytes) / (1 << 20));
}

std::optional<Snapshot> ReadSnapshot(const fs::path& folder) {
  const auto text = files::ReadFile(folder / kSnapshotFile);
  if (!text) return std::nullopt;
  const json doc = json::parse(*text, nullptr, false);
  if (!doc.is_object()) return std::nullopt;
  Snapshot snapshot{.id = folder.filename().string(),
                    .taken_at = core::JsonInt(doc, "taken_at"),
                    .reason = core::JsonString(doc, "reason"),
                    .entry = core::JsonString(doc, "entry")};
  for (const json& file : core::JsonArray(doc, "files")) {
    SnapshotFile item{.root = core::JsonString(file, "root"),
                      .path = core::JsonString(file, "path"),
                      .bytes = static_cast<std::uintmax_t>(core::JsonInt(file, "bytes")),
                      .mtime_ns = core::JsonInt(file, "mtime")};
    if (item.root.empty() || !SafeRelative(item.path)) continue;
    snapshot.bytes += item.bytes;
    snapshot.files.push_back(std::move(item));
  }
  std::error_code ec;
  snapshot.pinned = fs::exists(folder / kPinnedFile, ec);
  return snapshot;
}

// An id is its taking time, with -N for later ones in the same second: in order as (time, N).
std::pair<std::string, int> IdOrder(const std::string& id) {
  int n = 1;
  if (const auto dash = id.rfind('-');
      dash != std::string::npos &&
      std::from_chars(id.data() + dash + 1, id.data() + id.size(), n).ec == std::errc())
    return {id.substr(0, dash), n};
  return {id, 1};
}

// After the newest, even when the clock went back since it.
std::string NewId(const fs::path& dir, const std::vector<Snapshot>& newest_first) {
  const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
  std::string base = std::format("{:%Y%m%dT%H%M%SZ}", now);
  int n = 1;
  if (!newest_first.empty()) {
    const auto [last, last_n] = IdOrder(newest_first.front().id);
    if (last >= base) std::tie(base, n) = std::pair{last, last_n + 1};
  }
  const auto id = [&] { return n == 1 ? base : std::format("{}-{}", base, n); };
  std::error_code ec;
  while (fs::exists(dir / id(), ec) || fs::exists(dir / (id() + std::string(kPartial)), ec))
    n = std::max(n, 1) + 1;
  return id();
}

// What a partial snapshot left: a backup stopped by a crash or a cancel.
void ClearPartials(const fs::path& dir) {
  for (const fs::path& entry : paths::ListDir(dir)) {
    if (!entry.filename().string().ends_with(kPartial)) continue;
    std::error_code ec;
    fs::remove_all(entry, ec);
  }
}

// The newest saves.keep counted snapshots, plus the safety copies newer than the oldest of them.
// Pinned ones stay and aren't counted.
void Prune(const fs::path& dir, const std::vector<Snapshot>& newest_first, std::int64_t keep,
           std::string_view keep_id) {
  std::int64_t counted = 0;
  std::size_t oldest_kept = 0;
  std::vector<const Snapshot*> doomed;
  for (std::size_t i = 0; i < newest_first.size(); ++i) {
    if (newest_first[i].pinned || !Counted(newest_first[i].reason)) continue;
    if (++counted <= keep)
      oldest_kept = i;
    else
      doomed.push_back(&newest_first[i]);
  }
  if (doomed.empty()) return;
  for (std::size_t i = oldest_kept + 1; i < newest_first.size(); ++i) {
    if (!newest_first[i].pinned && !Counted(newest_first[i].reason))
      doomed.push_back(&newest_first[i]);
  }
  for (const Snapshot* snapshot : doomed) {
    if (snapshot->id == keep_id) continue;
    std::error_code ec;
    fs::remove_all(dir / snapshot->id, ec);
    if (ec) log::Warn("couldn't remove the old save snapshot {}: {}", snapshot->id, ec.message());
  }
}

using FileKey = std::pair<std::string, std::string>;

}  // namespace

fs::path BackupRoot(const config::Config& config) {
  if (fs::path root = config.GetPath("saves.backup_root"); !root.empty()) return root;
  return config::DefaultMiraFolder(config) / "saves";
}

fs::path GameBackups(const config::Config& config, std::string_view game_id) {
  if (game_id.empty() || game_id == "." || game_id == ".." ||
      game_id.find('/') != std::string_view::npos)
    return {};
  return BackupRoot(config) / game_id;
}

std::vector<fs::path> BackupRoots(const config::Config& config) {
  std::vector<fs::path> roots = {BackupRoot(config)};
  for (const fs::path& folder : config.GetPathArray("mira_folders")) {
    if (folder.empty()) continue;
    if (fs::path root = folder / "saves"; !std::ranges::contains(roots, root))
      roots.push_back(std::move(root));
  }
  return roots;
}

namespace {

// The game's backup folder in each root that has one; the current one first, even when absent.
std::vector<fs::path> GameBackupDirs(const config::Config& config, std::string_view game_id) {
  const fs::path current = GameBackups(config, game_id);
  if (current.empty()) return {};
  std::vector<fs::path> dirs = {current};
  std::error_code ec;
  for (const fs::path& root : BackupRoots(config)) {
    if (fs::path dir = root / game_id; dir != current && fs::is_directory(dir, ec))
      dirs.push_back(std::move(dir));
  }
  return dirs;
}

// The folder holding backup `id` of the game; empty when none does.
fs::path DirHolding(const config::Config& config, std::string_view game_id, std::string_view id) {
  for (const fs::path& dir : GameBackupDirs(config, game_id))
    if (FindSnapshot(dir, id)) return dir;
  return {};
}

}  // namespace

std::vector<Snapshot> ListGameSnapshots(const config::Config& config, std::string_view game_id) {
  std::vector<Snapshot> all;
  for (const fs::path& dir : GameBackupDirs(config, game_id)) {
    for (Snapshot& snapshot : ListSnapshots(dir))
      if (!std::ranges::contains(all, snapshot.id, &Snapshot::id))
        all.push_back(std::move(snapshot));
  }
  std::ranges::sort(
      all, [](const Snapshot& a, const Snapshot& b) { return IdOrder(a.id) > IdOrder(b.id); });
  return all;
}

std::optional<Snapshot> FindGameSnapshot(const config::Config& config, std::string_view game_id,
                                         std::string_view id) {
  const fs::path dir = DirHolding(config, game_id, id);
  return dir.empty() ? std::nullopt : FindSnapshot(dir, id);
}

std::uintmax_t GameBackupBytes(const config::Config& config, std::string_view game_id) {
  std::uintmax_t bytes = 0;
  for (const fs::path& dir : GameBackupDirs(config, game_id)) bytes += BackupBytes(dir);
  return bytes;
}

std::vector<Snapshot> ListSnapshots(const fs::path& dir) {
  std::vector<Snapshot> snapshots;
  if (dir.empty()) return snapshots;
  for (const fs::path& entry : paths::ListDir(dir)) {
    if (entry.filename().string().ends_with(kPartial)) continue;
    if (auto snapshot = ReadSnapshot(entry)) snapshots.push_back(std::move(*snapshot));
  }
  // By id, not taken_at: ids keep the order they were taken in across a clock change.
  std::ranges::sort(snapshots, [](const Snapshot& a, const Snapshot& b) {
    return IdOrder(a.id) > IdOrder(b.id);
  });
  return snapshots;
}

json SnapshotJson(const Snapshot& snapshot) {
  return {{"id", snapshot.id},         {"taken_at", snapshot.taken_at},
          {"reason", snapshot.reason}, {"files", snapshot.files.size()},
          {"bytes", snapshot.bytes},   {"pinned", snapshot.pinned}};
}

Result<json> TakeSnapshot(const config::Config& config, const model::Game& game,
                          const Survey& survey, std::string_view reason, std::string_view keep_id) {
  const fs::path dir = GameBackups(config, game.id);
  if (dir.empty()) return Err("saves_failed", "This game's id can't name a folder.");

  // One copy of each file, however many locations found it.
  std::map<FileKey, const SaveFile*> found;
  std::uintmax_t total = 0;
  const Location* biggest = nullptr;
  std::uintmax_t biggest_bytes = 0;
  for (const Location& location : survey.locations) {
    std::uintmax_t bytes = 0;
    for (const SaveFile& file : location.files) {
      if (!SafeRelative(file.path)) continue;
      if (found.emplace(FileKey{file.root, file.path}, &file).second) total += file.bytes;
      bytes += file.bytes;
    }
    if (bytes > biggest_bytes) biggest = &location, biggest_bytes = bytes;
  }
  if (found.empty())
    return Err(codes::kSavesNotFound,
               std::format("No saves of {} were found to back up.", game.name),
               "Mira finds saves through the save locations list. Add the game's own save "
               "folder under More save locations if it keeps them somewhere else.",
               Fix::Game(game.id, "saves"));
  const auto max_mb = config::Resolver(config, game.overrides).GetInt("saves.max_mb");
  if (total > static_cast<std::uintmax_t>(max_mb) << 20)
    return Err(codes::kSavesTooLarge,
               std::format("{}'s saves are {}, more than the {} MB a backup may take. Most of it "
                           "is in {}.",
                           game.name, Megabytes(total), max_mb, biggest->path),
               "Raise the size limit for this game's backups if all of it is saves.",
               Fix::Game(game.id, "saves"));

  const auto lock = LockBackups(dir);
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec)
    return Err("saves_failed", std::format("Couldn't make {}: {}", dir.string(), ec.message()),
               kDiskHint, Fix::Setting("saves.backup_root"));
  ClearPartials(dir);

  std::vector<Snapshot> snapshots = ListSnapshots(dir);
  std::map<FileKey, const SnapshotFile*> previous;
  if (!snapshots.empty())
    for (const SnapshotFile& file : snapshots.front().files)
      previous.emplace(FileKey{file.root, file.path}, &file);
  const auto same = [&](const SaveFile& file) {
    const auto it = previous.find({file.root, file.path});
    return it != previous.end() && it->second->bytes == file.bytes &&
           it->second->mtime_ns == file.mtime_ns;
  };

  std::uintmax_t changed_bytes = 0;
  bool changed = previous.size() != found.size();
  for (const auto& [key, file] : found) {
    if (same(*file)) continue;
    changed = true;
    changed_bytes += file->bytes;
  }
  if (!changed) return json{{"snapshot", SnapshotJson(snapshots.front())}, {"taken", false}};
  // Files gone since the newest backup (a save folder on a drive that's unplugged): that one is
  // pinned, so backups without them can't prune the last copy that has them.
  if (!snapshots.empty() && !snapshots.front().pinned &&
      std::ranges::any_of(previous,
                          [&](const auto& entry) { return !found.contains(entry.first); })) {
    snapshots.front().pinned = true;  // also for the prune below, which uses this listing
    if (auto pinned = WriteFileAtomic(dir / snapshots.front().id / kPinnedFile, "", "saves_failed");
        !pinned) {
      snapshots.front().pinned = false;
      log::Warn("couldn't pin {}'s last full backup: {}", game.name, pinned.error().message);
    }
  }

  const fs::space_info space = fs::space(dir, ec);
  if (!ec && space.available < changed_bytes + kSpareBytes)
    return Err("saves_disk_full",
               std::format("There isn't room for {}'s saves ({}) in {}.", game.name,
                           Megabytes(changed_bytes), dir.parent_path().string()),
               "Free some space on that disk, or keep backups on another one.",
               Fix::Setting("saves.backup_root"));

  // After the newest in any backup folder, so ids stay unique across them.
  const std::string id = NewId(dir, ListGameSnapshots(config, game.id));
  const fs::path partial = dir / (id + std::string(kPartial));
  const fs::path previous_files =
      snapshots.empty() ? fs::path() : dir / snapshots.front().id / "files";
  const auto fail = [&](std::unexpected<Error> error) {
    std::error_code ignored;
    fs::remove_all(partial, ignored);
    return error;
  };

  Snapshot snapshot{.id = id,
                    .taken_at = model::NowSeconds(),
                    .reason = std::string(reason),
                    .entry = survey.match ? survey.match->entry.name : std::string()};
  for (const auto& [key, file] : found) {
    if (ThisTaskStop().stop_requested()) return fail(Err(codes::kCancelled, "Cancelled"));
    const fs::path target = partial / "files" / file->root / file->path;
    fs::create_directories(target.parent_path(), ec);
    if (ec)
      return fail(
          Err("saves_failed",
              std::format("Couldn't write {}: {}", target.parent_path().string(), ec.message()),
              kDiskHint));

    SnapshotFile copied{.root = file->root, .path = file->path};
    if (same(*file)) {
      fs::create_hard_link(previous_files / file->root / file->path, target, ec);
      if (!ec) {
        copied.bytes = file->bytes;
        copied.mtime_ns = file->mtime_ns;
      }
    }
    if (!same(*file) || ec) {
      // Read the size and time as copied: the survey's may be a moment old.
      const auto bytes = fs::file_size(file->absolute, ec);
      const auto written = ec ? fs::file_time_type() : fs::last_write_time(file->absolute, ec);
      if (ec) {
        log::Info("{}'s save {} went away before its backup", game.id, file->path);
        continue;
      }
      fs::copy_file(file->absolute, target, ec);
      if (!ec) fs::last_write_time(target, written, ec);
      if (ec)
        return fail(Err("saves_failed",
                        std::format("Couldn't copy {}: {}", file->absolute.string(), ec.message()),
                        kDiskHint));
      copied.bytes = bytes;
      copied.mtime_ns = ToUnixNs(written);
    }
    snapshot.bytes += copied.bytes;
    snapshot.files.push_back(std::move(copied));
  }

  json files = json::array();
  for (const SnapshotFile& file : snapshot.files)
    files.push_back({{"root", file.root},
                     {"path", file.path},
                     {"bytes", file.bytes},
                     {"mtime", file.mtime_ns}});
  const json doc = {
      {"taken_at", snapshot.taken_at}, {"reason", snapshot.reason}, {"game_id", game.id},
      {"game_name", game.name},        {"entry", snapshot.entry},   {"files", std::move(files)}};
  if (auto written = WriteFileAtomic(partial / kSnapshotFile, doc.dump(2), "saves_failed", true);
      !written)
    return fail(std::unexpected(written.error()));
  fs::rename(partial, dir / id, ec);
  if (ec)
    return fail(Err("saves_failed",
                    std::format("Couldn't finish the backup in {}: {}", dir.string(), ec.message()),
                    kDiskHint));

  snapshots.insert(snapshots.begin(), snapshot);
  Prune(dir, snapshots, config::Resolver(config, game.overrides).GetInt("saves.keep"), keep_id);
  return json{{"snapshot", SnapshotJson(snapshot)}, {"taken", true}};
}

std::optional<Snapshot> FindSnapshot(const fs::path& dir, std::string_view id) {
  if (dir.empty() || id.empty() || id == "." || id == ".." ||
      id.find('/') != std::string_view::npos || id.ends_with(kPartial))
    return std::nullopt;
  return ReadSnapshot(dir / id);
}

Result<void> RestoreSnapshot(const config::Config& config, const model::Game& game,
                             const Snapshot& snapshot) {
  const fs::path dir = DirHolding(config, game.id, snapshot.id);
  if (dir.empty()) return Err(codes::kSnapshotNotFound, "no such backup");
  const fs::path source = dir / snapshot.id / "files";
  const auto lock = LockBackups(dir);
  if (!FindSnapshot(dir, snapshot.id)) return Err(codes::kSnapshotNotFound, "no such backup");
  const Roots roots = RootsFor(config, game);
  for (const SnapshotFile& file : snapshot.files) {
    if (RootPath(roots, file.root).empty())
      return Err("saves_unplaceable",
                 std::format("{} no longer has the folder this backup's {} came from.", game.name,
                             file.path),
                 "A backup from a Windows prefix can only go back into a prefix.");
  }
  // A link isn't in the backup taken before a restore, so replacing it would lose it.
  // In a prefix, over the file Wine would open, whatever case the game gave it.
  const auto target_of = [&](const SnapshotFile& file) {
    const fs::path target = (RootPath(roots, file.root) / file.path).lexically_normal();
    return roots.windows ? Folded(target) : target;
  };
  for (const SnapshotFile& file : snapshot.files) {
    const fs::path target = target_of(file);
    if (std::error_code ec; fs::is_symlink(target, ec))
      return Err(
          "saves_unplaceable",
          std::format("{} is a link, so restoring this backup would replace it.", target.string()),
          "Move the link away, then restore again.");
  }
  // Every copy is staged beside its target first, so a failed copy leaves the saves untouched.
  std::vector<std::pair<fs::path, fs::path>> staged;  // temp, target
  const auto discard = [&] {
    for (const auto& [temp, target] : staged) {
      std::error_code ignored;
      fs::remove(temp, ignored);
    }
  };
  for (const SnapshotFile& file : snapshot.files) {
    const fs::path target = target_of(file);
    const fs::path temp =
        target.parent_path() / ("." + target.filename().string() + ".mira-restore");
    staged.emplace_back(temp, target);
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    if (!ec)
      fs::copy_file(source / file.root / file.path, temp, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::last_write_time(temp, FromUnixNs(file.mtime_ns), ec);
    if (ec) {
      discard();
      return Err("saves_failed",
                 std::format("Couldn't put back {}: {}", target.string(), ec.message()), kDiskHint);
    }
  }
  // The current files are set aside, not overwritten, so a failed rename puts them all back.
  std::vector<std::pair<fs::path, fs::path>> placed;  // target, set-aside copy (empty: none)
  const auto roll_back = [&] {
    for (const auto& [target, aside] : placed) {
      std::error_code ignored;
      if (aside.empty())
        fs::remove(target, ignored);
      else
        fs::rename(aside, target, ignored);
    }
  };
  for (const auto& [temp, target] : staged) {
    std::error_code ec;
    fs::path aside;
    if (fs::exists(target, ec)) {
      aside = target.parent_path() / ("." + target.filename().string() + ".mira-before");
      fs::remove(aside, ec);  // one left by a crash
      // A second name for it, so the save is never missing, whenever this is cut short. Not every
      // filesystem has links.
      fs::create_hard_link(target, aside, ec);
      if (ec) fs::rename(target, aside, ec);
    }
    if (!ec) fs::rename(temp, target, ec);
    if (ec) {
      if (!aside.empty()) {
        std::error_code ignored;
        fs::rename(aside, target, ignored);
      }
      roll_back();
      discard();
      return Err("saves_failed",
                 std::format("Couldn't put back {}: {}", target.string(), ec.message()), kDiskHint);
    }
    placed.emplace_back(target, aside);
  }
  for (const auto& [target, aside] : placed) {
    std::error_code ignored;
    if (!aside.empty()) fs::remove(aside, ignored);
  }
  return {};
}

Result<void> PinSnapshot(const config::Config& config, std::string_view game_id,
                         std::string_view id, bool pinned) {
  const fs::path dir = DirHolding(config, game_id, id);
  if (dir.empty()) return Err(codes::kSnapshotNotFound, "no such backup");
  const auto lock = LockBackups(dir);
  if (!FindSnapshot(dir, id)) return Err(codes::kSnapshotNotFound, "no such backup");
  const fs::path marker = dir / id / kPinnedFile;
  std::error_code ec;
  if (!pinned) {
    fs::remove(marker, ec);
  } else if (auto written = WriteFileAtomic(marker, "", "saves_failed"); !written) {
    return std::unexpected(written.error());
  }
  if (ec)
    return Err("saves_failed", std::format("Couldn't unpin {}: {}", id, ec.message()), kDiskHint);
  return {};
}

Result<void> DeleteSnapshot(const config::Config& config, std::string_view game_id,
                            std::string_view id) {
  const fs::path dir = DirHolding(config, game_id, id);
  if (dir.empty()) return Err(codes::kSnapshotNotFound, "no such backup");
  const auto lock = LockBackups(dir);
  if (!FindSnapshot(dir, id)) return Err(codes::kSnapshotNotFound, "no such backup");
  std::error_code ec;
  fs::remove_all(dir / id, ec);
  if (ec)
    return Err("saves_failed",
               std::format("Couldn't delete {}: {}", (dir / id).string(), ec.message()), kDiskHint);
  return {};
}

std::uintmax_t BackupBytes(const fs::path& dir) {
  std::error_code ec;
  return dir.empty() || !fs::is_directory(dir, ec) ? 0 : paths::TreeBytes(dir);
}

Result<void> DeleteBackups(const config::Config& config, std::string_view game_id) {
  // Every folder is tried; the first failure is the one reported.
  Result<void> result;
  for (const fs::path& dir : GameBackupDirs(config, game_id)) {
    const auto lock = LockBackups(dir);
    std::error_code ec;
    if (!fs::exists(dir, ec)) {
      if (ec && result)
        result = Err("saves_failed",
                     std::format("Couldn't check {}: {}", dir.string(), ec.message()), kDiskHint);
      continue;
    }
    // Never anything outside the backup folders, however the id or a link points.
    if (!paths::IsWithin(dir, BackupRoots(config)) || fs::is_symlink(dir, ec)) {
      if (result)
        result = Err(
            codes::kPathOutsideRoot,
            std::format("{} isn't inside a backup folder, so it wasn't deleted.", dir.string()));
      continue;
    }
    fs::remove_all(dir, ec);
    if (ec && result)
      result = Err("saves_failed",
                   std::format("Couldn't delete the backups in {}: {}", dir.string(), ec.message()),
                   kDiskHint);
  }
  return result;
}

void RecordFailure(const fs::path& dir, const std::optional<Error>& error) {
  if (dir.empty()) return;
  std::error_code ec;
  if (!error) {
    fs::remove(dir / kStateFile, ec);
    return;
  }
  json failure = {{"code", error->code}, {"message", error->message}, {"at", model::NowSeconds()}};
  if (!error->hint.empty()) failure["hint"] = error->hint;
  fs::create_directories(dir, ec);
  if (auto written =
          WriteFileAtomic(dir / kStateFile, json{{"last_error", failure}}.dump(2), "saves_failed");
      !written)
    log::Warn("couldn't keep the failed backup's error: {}", written.error().message);
}

json LastFailure(const fs::path& dir) {
  if (dir.empty()) return nullptr;
  const auto text = files::ReadFile(dir / kStateFile);
  if (!text) return nullptr;
  const json doc = json::parse(*text, nullptr, false);
  const json failure = core::JsonObject(doc, "last_error");
  return failure.empty() ? json(nullptr) : failure;
}

}  // namespace mira::saves
