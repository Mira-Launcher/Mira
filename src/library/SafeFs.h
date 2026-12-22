#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "core/Result.h"

// The one way Mira deletes or moves a user's files (games, prefixes, saves, ROMs). Both check the
// path first and give a short message to show the user when they refuse.
namespace mira::library::safefs {

using Roots = std::vector<std::filesystem::path>;

// Something at `path` that belongs to someone else, named for messages.
struct Holder {
  std::filesystem::path path;
  std::string name;  // "\"Other Game\"", "a library folder"
};
using Shared = std::vector<Holder>;

// Whether `path` is, or holds, home, an XDG folder, Mira's own folders or one of home's user
// folders (Documents, Downloads...): never deleted or moved, only what's inside.
bool IsProtected(const std::filesystem::path& path);

// Who of `shared` is at `path` or inside it, else "". Paths compare resolved.
std::string HeldBy(const std::filesystem::path& path, const Shared& shared);

// Deletes `path`, which must be absolute, strictly inside one of `roots`, not protected and not
// holding anything in `shared`. A link goes with what it points at.
Result<void> Delete(const std::filesystem::path& path, const Roots& roots,
                    const Shared& shared = {});

// A cross-disk move's copy until it's whole, and its source once it is. Neither is a game.
inline constexpr std::string_view kMovingSuffix = ".mira-moving";
inline constexpr std::string_view kMovedSuffix = ".mira-moved";
bool IsLeftover(const std::filesystem::path& path);

// Moves `from` to `to`, which must be absolute, strictly inside one of `roots`, not protected and
// not exist yet (unless it's `from` under another case). `from` must not be protected or hold
// anything in `shared`. Across filesystems it's copied beside `to` and checked (entries and bytes)
// before `from` is deleted, or with `copy_across` off refused as "cross_device".
Result<void> Move(const std::filesystem::path& from, const std::filesystem::path& to,
                  const Roots& roots, const Shared& shared = {}, bool copy_across = true);

}  // namespace mira::library::safefs
