#include "library/SafeFs.h"

#include <algorithm>
#include <format>
#include <fstream>

#include "api/ErrorCodes.h"
#include "core/Files.h"
#include "core/Log.h"
#include "core/Paths.h"

namespace mira::library::safefs {
namespace {
namespace fs = std::filesystem;

// Home and its user folders: the usual names, and where ~/.config/user-dirs.dirs puts them.
std::vector<fs::path> UserFolders(const fs::path& home) {
  std::vector<fs::path> folders = {home};
  for (const char* name : {"Desktop", "Documents", "Downloads", "Music", "Pictures", "Videos",
                           "Public", "Templates", "Games"})
    folders.push_back(home / name);
  std::ifstream file(home / ".config" / "user-dirs.dirs");
  for (std::string line; std::getline(file, line);) {
    const size_t open = line.find("=\"");
    if (!line.starts_with("XDG_") || open == std::string::npos || line.back() != '"') continue;
    std::string value = line.substr(open + 2, line.size() - open - 3);
    if (value.starts_with("$HOME")) value.replace(0, 5, home.string());
    if (fs::path(value).is_absolute()) folders.push_back(value);
  }
  return folders;
}

struct TreeSize {
  std::uintmax_t entries = 0;
  std::uintmax_t bytes = 0;
  bool operator==(const TreeSize&) const = default;
};

TreeSize SizeOf(const fs::path& root) {
  TreeSize size;
  std::error_code ec;
  const auto count = [&](const fs::path& path) {
    ++size.entries;
    if (fs::is_regular_file(fs::symlink_status(path, ec))) size.bytes += fs::file_size(path, ec);
  };
  count(root);
  for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec),
       end;
       !ec && it != end; it.increment(ec))
    count(it->path());
  return size;
}

std::string NotFullPath(const fs::path& path, std::string_view verb) {
  if (path.is_absolute()) return {};
  return std::format("Mira won't {} \"{}\" because it isn't a full path", verb, path.string());
}

}  // namespace

bool IsProtected(const fs::path& path) {
  std::error_code ec;
  const fs::path target = fs::weakly_canonical(path, ec);
  if (ec) return true;
  const fs::path home = fs::weakly_canonical(paths::Home(), ec);
  std::vector<fs::path> kept = UserFolders(home);
  for (const auto& [name, fallback] : {std::pair{"XDG_CONFIG_HOME", ".config"},
                                       {"XDG_DATA_HOME", ".local/share"},
                                       {"XDG_CACHE_HOME", ".cache"},
                                       {"XDG_STATE_HOME", ".local/state"}})
    kept.push_back(paths::EnvOr(name, home / fallback));
  kept.push_back(home / ".local");
  kept.push_back(paths::UserDir());
  kept.push_back(paths::RuntimeDir());
  kept.push_back("/");
  return std::ranges::any_of(kept, [&](const fs::path& folder) {
    return !folder.empty() && paths::IsWithin(folder, {target}, /*allow_equal=*/true);
  });
}

std::string HeldBy(const fs::path& path, const Shared& shared) {
  for (const Holder& holder : shared) {
    if (!holder.path.empty() && paths::IsWithin(holder.path, {path}, /*allow_equal=*/true))
      return holder.name;
  }
  return {};
}

Result<void> Delete(const fs::path& path, const Roots& roots, const Shared& shared) {
  if (path.empty()) return Err("nothing_to_delete", "no path recorded");
  if (const std::string bad = NotFullPath(path, "delete"); !bad.empty())
    return Err(codes::kPathOutsideRoot, bad);
  std::error_code ec;
  const fs::path resolved = fs::weakly_canonical(path, ec);
  if (ec) return Err("path_error", ec.message());
  if (!paths::IsWithin(resolved, roots))
    return Err(codes::kPathOutsideRoot,
               std::format("Mira won't delete \"{}\" because it's outside your "
                           "library folders",
                           path.string()));
  if (IsProtected(resolved))
    return Err(
        codes::kPathOutsideRoot,
        std::format("Mira won't delete \"{}\" because it's a folder Mira keeps", path.string()));
  // A Wine prefix's whole C: drive is never one game's files (its prefix goes as a whole).
  if (resolved.filename() == "drive_c" && fs::exists(resolved.parent_path() / "system.reg", ec))
    return Err(
        codes::kPathOutsideRoot,
        std::format("Mira won't delete \"{}\" because it's a whole Wine C: drive", path.string()));
  if (const std::string holder = HeldBy(resolved, shared); !holder.empty())
    return Err(
        codes::kSharedFolder,
        std::format("\"{}\" also holds {}, so its files weren't deleted", path.string(), holder),
        "Delete the files by hand, or move the game to a folder of its own first.");
  fs::remove_all(resolved, ec);
  if (ec) return Err("delete_failed", ec.message());
  // A linked game folder: the link goes with its files.
  if (fs::is_symlink(path, ec)) fs::remove(path, ec);
  return {};
}

Result<void> Move(const fs::path& from, const fs::path& to, const Roots& roots,
                  const Shared& shared, bool copy_across) {
  if (const std::string bad = NotFullPath(from, "move"); !bad.empty())
    return Err(codes::kPathOutsideRoot, bad);
  if (const std::string bad = NotFullPath(to, "move to"); !bad.empty())
    return Err(codes::kPathOutsideRoot, bad);
  std::error_code ec;
  if (!fs::exists(fs::symlink_status(from, ec))) {
    if (ec)
      return Err("io_error", std::format("couldn't check {}: {}", from.string(), ec.message()));
    return Err("source_missing", std::format("{} doesn't exist", from.string()));
  }
  if (IsProtected(from))
    return Err(
        codes::kPathOutsideRoot,
        std::format("Mira won't move \"{}\" because it's a folder Mira keeps", from.string()));
  if (const std::string holder = HeldBy(fs::weakly_canonical(from, ec), shared); !holder.empty())
    return Err(
        codes::kSharedFolder,
        std::format("\"{}\" also holds {}, so it can't move with this game", from.string(), holder),
        "Put the game in a folder of its own, then point the game at it.");
  if (!paths::IsWithin(to, roots))
    return Err(codes::kPathOutsideRoot,
               std::format("Mira won't move anything to \"{}\" because it's "
                           "outside your library folders",
                           to.string()));
  if (IsProtected(to))
    return Err(codes::kPathOutsideRoot,
               std::format("Mira won't move anything to \"{}\" because it's a folder Mira keeps",
                           to.string()));
  // The same entry under another case (a case-insensitive drive) is a rename, not a clash.
  if (fs::exists(fs::symlink_status(to, ec)) && !fs::equivalent(from, to, ec))
    return Err("move_failed", std::format("{} already exists", to.string()));

  fs::create_directories(to.parent_path(), ec);
  fs::rename(from, to, ec);
  if (!ec) return {};
  if (ec != std::errc::cross_device_link) return Err("move_failed", ec.message());
  if (!copy_across) return Err("cross_device", "the folders are on different drives");

  // Copied beside `to` first, so a copy cut short (mirad killed) never sits at `to` and blocks a
  // retry; one left by an earlier try is cleared.
  const fs::path partial = to.string() + std::string(kMovingSuffix);
  fs::remove_all(partial, ec);
  ec = files::CopyTree(from, partial);
  if (!ec && SizeOf(from) != SizeOf(partial)) ec = std::make_error_code(std::errc::io_error);
  if (!ec) fs::rename(partial, to, ec);
  if (ec) {
    const std::string message = ec.message();
    fs::remove_all(partial, ec);
    return Err("move_failed", message);
  }
  // The copy is whole, so the move succeeded; what's left of the source is only clutter. Named so
  // first: cut short, a half-removed folder never still reads as the game.
  fs::path old = from.string() + std::string(kMovedSuffix);
  fs::remove_all(old, ec);
  fs::rename(from, old, ec);
  if (ec) old = from;
  fs::remove_all(old, ec);
  if (ec)
    log::Warn("moved {} to {}, but couldn't remove all of the old copy: {}", from.string(),
              to.string(), ec.message());
  return {};
}

bool IsLeftover(const fs::path& path) {
  const std::string name = path.filename().string();
  return name.ends_with(kMovingSuffix) || name.ends_with(kMovedSuffix);
}

}  // namespace mira::library::safefs
