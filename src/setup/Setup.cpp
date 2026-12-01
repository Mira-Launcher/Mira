#include "setup/Setup.h"

#include <cstdlib>
#include <format>
#include <string>

#include "core/AtomicFile.h"
#include "core/Files.h"
#include "core/Paths.h"
#include "core/Strings.h"

namespace mira::setup {
namespace {
namespace fs = std::filesystem;

constexpr std::string_view kMarker = "# Written by `mira setup`";
constexpr const char* kLinks[] = {"mira-run"};

bool IsOurs(const fs::path& path) {
  const std::string content = files::ReadFile(path).value_or("");
  return content.find(kMarker) != std::string::npos;
}

Result<void> WriteFile(const fs::path& path, const std::string& content) {
  return WriteFileAtomic(path, content, "setup_write_failed");
}

// Runs the bundled binary named like $0, re-extracting the AppImage only when
// it changed. APPIMAGE is exported so a later `mira setup` still finds it.
std::string Wrapper(const fs::path& appimage) {
  return std::format(R"sh(#!/bin/sh
{}: runs the binaries bundled in the Mira AppImage.
set -e
APPIMAGE={}
CACHE_DIR="${{XDG_CACHE_HOME:-$HOME/.cache}}/mira-appimage"
BIN_NAME=$(basename "$0")

if [ ! -f "$APPIMAGE" ]; then
  echo "mira: $APPIMAGE not found -- run \`mira setup\` from the AppImage again" >&2
  exit 1
fi

STAMP="$CACHE_DIR/.extracted-mtime"
CURRENT_MTIME=$(stat -c %Y "$APPIMAGE")
mkdir -p "$CACHE_DIR"
# One process extracts at a time, and into a folder of its own that then replaces squashfs-root, so none
# runs from a half-extracted tree.
exec 9>"$CACHE_DIR/.lock"
if command -v flock >/dev/null 2>&1; then flock 9; fi
if [ ! -f "$STAMP" ] || [ "$(cat "$STAMP" 2>/dev/null)" != "$CURRENT_MTIME" ]; then
  WORK_DIR=$(mktemp -d "$CACHE_DIR/extract.XXXXXX")
  trap 'rm -rf "$WORK_DIR"' EXIT  # a failed extract leaves nothing behind
  ( cd "$WORK_DIR" && "$APPIMAGE" --appimage-extract >/dev/null )
  rm -rf "$CACHE_DIR/squashfs-root"
  mv "$WORK_DIR/squashfs-root" "$CACHE_DIR/squashfs-root"
  rm -rf "$WORK_DIR"
  trap - EXIT
  echo "$CURRENT_MTIME" > "$STAMP"
fi
exec 9>&-

export APPIMAGE
exec "$CACHE_DIR/squashfs-root/usr/bin/$BIN_NAME" "$@"
)sh",
                     kMarker, strings::ShellQuote(appimage.string()));
}

std::string DesktopEntry(const fs::path& appimage) {
  return std::format(R"([Desktop Entry]
{1}
Type=Application
Name=Mira
Comment=Launch and manage native and Windows games
Exec={0}
Icon=mira
Categories=Game;
Terminal=false
Actions=uninstall;

[Desktop Action uninstall]
Name=Uninstall Mira
Icon=edit-delete
Exec={0} setup --uninstall
)",
                     strings::DesktopExecArg(appimage.string()), kMarker);
}

fs::path IconPath(const SetupPaths& paths) {
  return paths.icons_dir / "hicolor/256x256/apps/mira.png";
}
fs::path DesktopPath(const SetupPaths& paths) {
  return paths.applications_dir / "mira.desktop";
}

}  // namespace

SetupPaths DefaultPaths() {
  const fs::path home = paths::Home();
  const fs::path data = paths::EnvOr("XDG_DATA_HOME", home / ".local/share");
  return {
      .bin_dir = home / ".local/bin",
      .applications_dir = data / "applications",
      .icons_dir = data / "icons",
  };
}

Result<std::vector<fs::path>> Install(const SetupPaths& paths, const fs::path& appimage,
                                      const fs::path& icon) {
  std::error_code ec;
  if (!fs::is_regular_file(appimage, ec)) {
    return Err("appimage_missing", std::format("no AppImage at {}", appimage.string()));
  }
  const fs::path wrapper = paths.bin_dir / "mira";
  if (fs::exists(fs::symlink_status(wrapper, ec)) && !IsOurs(wrapper)) {
    return Err("setup_conflict",
               std::format("{} exists and wasn't written by mira setup", wrapper.string()));
  }
  // Checked before writing anything, so a conflict leaves nothing half set up.
  for (const char* name : kLinks) {
    const fs::path link = paths.bin_dir / name;
    const fs::file_status status = fs::symlink_status(link, ec);
    if (fs::exists(status) && !fs::is_symlink(status)) {
      return Err("setup_conflict", std::format("{} exists and isn't a symlink", link.string()));
    }
  }

  std::vector<fs::path> written;
  if (auto ok = WriteFile(wrapper, Wrapper(fs::absolute(appimage))); !ok)
    return std::unexpected(ok.error());
  fs::permissions(wrapper,
                  fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                      fs::perms::others_read | fs::perms::others_exec,
                  ec);
  written.push_back(wrapper);

  for (const char* name : kLinks) {
    const fs::path link = paths.bin_dir / name;
    fs::remove(link, ec);
    fs::create_symlink("mira", link, ec);
    if (ec)
      return Err("setup_write_failed",
                 std::format("couldn't link {}: {}", link.string(), ec.message()));
    written.push_back(link);
  }

  if (auto ok = WriteFile(DesktopPath(paths), DesktopEntry(fs::absolute(appimage))); !ok) {
    return std::unexpected(ok.error());
  }
  written.push_back(DesktopPath(paths));

  if (fs::is_regular_file(icon, ec)) {
    fs::create_directories(IconPath(paths).parent_path(), ec);
    fs::copy_file(icon, IconPath(paths), fs::copy_options::overwrite_existing, ec);
    if (!ec) written.push_back(IconPath(paths));
  }

  return written;
}

Result<std::vector<fs::path>> Remove(const SetupPaths& paths) {
  std::error_code ec;
  std::vector<fs::path> removed;
  std::string failed;  // what couldn't be removed, for one error at the end
  const auto remove_if = [&](const fs::path& path, bool ours) {
    if (!ours) return;
    std::error_code removing;
    if (fs::remove(path, removing))
      removed.push_back(path);
    else if (removing)
      failed +=
          std::format("{}{}: {}", failed.empty() ? "" : "; ", path.string(), removing.message());
  };

  const fs::path wrapper = paths.bin_dir / "mira";
  const bool wrapper_ours = fs::exists(wrapper, ec) && IsOurs(wrapper);
  for (const char* name : kLinks) {
    const fs::path link = paths.bin_dir / name;
    remove_if(link, wrapper_ours && fs::is_symlink(fs::symlink_status(link, ec)) &&
                        fs::read_symlink(link, ec) == "mira");
  }
  remove_if(wrapper, wrapper_ours);
  remove_if(DesktopPath(paths), fs::exists(DesktopPath(paths), ec) && IsOurs(DesktopPath(paths)));
  if (!removed.empty()) remove_if(IconPath(paths), fs::exists(IconPath(paths), ec));
  // Each game's menu entry runs the wrapper just removed. mirad writes them again if it runs.
  if (wrapper_ours)
    for (const auto& entry : fs::directory_iterator(paths.applications_dir, ec)) {
      const std::string name = entry.path().filename().string();
      if (!name.starts_with("mira-") || !name.ends_with(".desktop")) continue;
      remove_if(entry.path(),
                files::ReadFile(entry.path()).value_or("").contains("\nX-Mira-Game-Id="));
    }
  if (!failed.empty()) return Err("remove_failed", "couldn't remove " + failed);
  return removed;
}

}  // namespace mira::setup
