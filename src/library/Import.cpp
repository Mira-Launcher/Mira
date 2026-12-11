#include "library/Import.h"

#include <stdlib.h>

#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <system_error>
#include <vector>

#include "core/Command.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "library/Detector.h"
#include "library/PeVersion.h"
#include "library/Relocate.h"
#include "metadata/MetadataFetcher.h"
#include "runner/Exec.h"

namespace mira::library {
namespace fs = std::filesystem;
namespace {

// The name a dropped path goes by: a file's stem (two for .tar.gz), a folder's own name.
std::string NameOf(const fs::path& path) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) return path.filename().string();
  fs::path stem = path.stem();
  if (path.extension() == ".gz" && stem.extension() == ".tar") stem = stem.stem();
  return stem.string();
}

// The Categories line of the AppImage's own desktop entry; nullopt when it can't be extracted or
// has none.
std::optional<std::string> AppImageCategories(const fs::path& path) {
  std::string templ = (fs::temp_directory_path() / "mira-import-XXXXXX").string();
  if (!::mkdtemp(templ.data())) return std::nullopt;
  const fs::path dir = templ;

  Command command;
  command.argv = {path.string(), "--appimage-extract", "*.desktop"};
  command.cwd = dir;
  command.timeout_s = 5;  // runs on an HTTP worker
  const Result<runner::ExecResult> run = runner::RunAndWait(command);
  std::optional<std::string> categories;
  if (run && run->exit_code == 0) {
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(dir / "squashfs-root", ec)) {
      if (entry.path().extension() != ".desktop") continue;
      std::ifstream file(entry.path());
      for (std::string line; std::getline(file, line);) {
        if (line.starts_with("Categories=")) {
          categories = line.substr(std::string_view("Categories=").size());
          break;
        }
      }
      break;
    }
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  return categories;
}

// Whether `root` is the Applications folder.
bool IsApplicationsRoot(const fs::path& root) {
  return strings::ToLower(root.filename().string()) == "applications";
}

}  // namespace

ImportGuess ClassifyImport(const fs::path& dropped) {
  const fs::path path = dropped.has_filename() ? dropped : dropped.parent_path();
  ImportGuess guess;
  guess.name = strings::CleanGameName(NameOf(path));
  // "setup.exe" in Downloads says nothing; the program's own version info usually names the game.
  if (std::error_code ec; strings::IsGenericName(guess.name) && fs::is_regular_file(path, ec)) {
    const std::string product = strings::CleanGameName(PeProductName(path));
    if (!strings::IsGenericName(product)) guess.name = product;
  }

  std::error_code ec;
  if (fs::is_regular_file(path, ec) && strings::ToLower(path.extension().string()) == ".appimage") {
    if (const std::optional<std::string> categories = AppImageCategories(path)) {
      if (categories->find("Game") != std::string::npos) {
        guess.kind = ImportKind::kGame;
        guess.reason = "AppImage category Game";
      } else {
        guess.kind = ImportKind::kApp;
        guess.reason = "AppImage categories: " + *categories;
      }
      return guess;
    }
  }

  if (fs::is_regular_file(path, ec) && IsWebPage(path)) {
    guess.kind = ImportKind::kGame;
    guess.reason = "An HTML game";
    return guess;
  }

  if (const std::optional<bool> software = metadata::SteamSaysSoftware(guess.name)) {
    guess.kind = *software ? ImportKind::kApp : ImportKind::kGame;
    guess.reason = *software ? "Steam lists it as software" : "Steam lists it as a game";
  } else {
    guess.reason = "Not found on Steam";
  }
  return guess;
}

Result<fs::path> ImportInto(const config::Config& config, const fs::path& dropped,
                            ImportKind kind) {
  const fs::path path = dropped.has_filename() ? dropped : dropped.parent_path();
  std::error_code ec;
  if (!fs::exists(path, ec)) {
    if (ec)
      return Err("io_error", std::format("couldn't check {}: {}", path.string(), ec.message()));
    return Err("source_missing", std::format("{} doesn't exist", path.string()));
  }
  if (kind != ImportKind::kGame && kind != ImportKind::kApp) {
    return Err("invalid_kind", "kind must be \"game\" or \"app\"");
  }

  const std::vector<fs::path> roots = config::LibraryRoots(config);
  const bool apps = kind == ImportKind::kApp;
  const auto fits = [&](const fs::path& r) { return IsApplicationsRoot(r) == apps; };
  // Inside a Mira folder (dropped in it, or staged under its .mira-downloads): that folder's own
  // Games or Applications.
  auto root = std::ranges::find_if(roots, [&](const fs::path& r) {
    const fs::path mira_folder = (r.has_filename() ? r : r.parent_path()).parent_path();
    return fits(r) &&
           (mira_folder == path.parent_path() ||
            (config::IsMiraFolder(config, mira_folder) && paths::IsWithin(path, {mira_folder})));
  });
  if (root == roots.end()) root = std::ranges::find_if(roots, fits);
  if (root == roots.end()) {
    return Err("no_library_root", apps ? "No Applications folder among the library folders"
                                       : "No games folder among the library folders");
  }
  if (paths::IsWithin(path, roots)) {
    return Err("already_in_library", std::format("{} is already in the library", path.string()));
  }

  // A file goes in a folder of its own, named for it, since a scan finds games as folders; an
  // AppImage is a game by itself.
  const bool wrap =
      fs::is_regular_file(path, ec) && strings::ToLower(path.extension().string()) != ".appimage";
  fs::path entry = wrap ? path.stem() : path.filename();
  // A folder named "New folder" or "Downloads", or a lone setup.exe, is named for its program.
  if (strings::IsGenericName(strings::CleanGameName(entry.string()))) {
    fs::path program;
    if (wrap) {
      program = path;
    } else if (fs::is_directory(path, ec)) {
      const Detector::Result found = Detector(SettingsFromConfig(config)).Detect(path);
      if (!found.candidates.empty()) program = path / found.candidates.front().rel_path;
    }
    if (!program.empty()) {
      std::string product = strings::CleanGameName(PeProductName(program));
      std::ranges::replace(product, '/', ' ');
      if (!product.empty() && !strings::IsGenericName(product)) entry = product;
    }
  }
  const fs::path target = *root / entry;
  if (fs::exists(target, ec))
    return Err("target_exists", std::format("{} already exists", target.string()));
  // From another drive it's copied beside the root first, so the watcher never sees half of it.
  // Under a name of its own: one left by an import that couldn't finish may be the user's only
  // copy.
  fs::path staging = root->parent_path() / ".mira-import" / entry;
  for (int n = 2; fs::exists(staging, ec); ++n)
    staging =
        root->parent_path() / ".mira-import" / std::format("{} ({})", fs::path(entry).string(), n);
  if (auto moved = MovePath(path, wrap ? staging / path.filename() : staging,
                            {root->parent_path() / ".mira-import"}, {}, /*repoint=*/false);
      !moved)
    return std::unexpected(moved.error());
  fs::create_directories(*root, ec);
  // Copied when the library folder is a drive of its own.
  if (auto placed = MovePath(staging, target, {*root}, {}, /*repoint=*/false); !placed)
    return Err("move_failed", std::format("{} is in {}, but couldn't go into the library: {}",
                                          path.filename().string(), staging.parent_path().string(),
                                          placed.error().message));
  fs::remove(staging.parent_path(), ec);
  // Links inside that pointed into the dropped folder are pointed at `target`, in one walk.
  if (!wrap) RepointLinks(path, target);
  return target;
}

Result<fs::path> ImportUnderFreeName(const config::Config& config, fs::path path, ImportKind kind) {
  const fs::path original = path;
  const std::string name = path.filename().string();
  for (int copy = 2;; ++copy) {
    auto imported = ImportInto(config, path, kind);
    if (imported || imported.error().code != "target_exists") return imported;
    if (copy > 20) {  // given up: the drop keeps its own name
      std::error_code undo;
      fs::rename(path, original, undo);
      return imported;
    }
    const fs::path next = path.parent_path() / std::format("{} ({})", name, copy);
    std::error_code ec;
    fs::rename(path, next, ec);
    if (ec) return Err("move_failed", ec.message());
    path = next;
  }
}

std::string_view ImportKindName(ImportKind kind) {
  switch (kind) {
    case ImportKind::kGame:
      return "game";
    case ImportKind::kApp:
      return "app";
    case ImportKind::kUnknown:
      return "unknown";
  }
  return "unknown";
}

std::optional<ImportKind> ParseImportKind(std::string_view text) {
  if (text == "game") return ImportKind::kGame;
  if (text == "app") return ImportKind::kApp;
  return std::nullopt;
}

}  // namespace mira::library
