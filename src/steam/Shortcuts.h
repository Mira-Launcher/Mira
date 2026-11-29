#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "core/Result.h"

namespace mira::steam {

// The name of the shortcut that lets Steam's Big Picture switch to Mira.
inline constexpr char kMiraShortcut[] = "Mira";

struct ShortcutChange {
  // Steam account folders under userdata/ whose shortcuts.vdf gained or changed the entry.
  std::vector<std::string> added;
  std::vector<std::string> updated;
  std::vector<std::string> removed;
  // Accounts whose shortcuts.vdf couldn't be read or written; the others still got their change.
  std::vector<std::string> failed;
};

// Makes sure every Steam account's shortcuts.vdf has a non-Steam shortcut
// named `name` running `exe` with `launch_options`, so Steam's Big Picture
// can switch to it. An entry by that name is updated, not duplicated; other
// entries are written back unchanged. Steam reads the file when it starts.
Result<ShortcutChange> EnsureShortcut(const std::filesystem::path& steam_root,
                                      const std::string& name, const std::string& exe,
                                      const std::string& launch_options);

// Takes the shortcut named `name` out of every Steam account's shortcuts.vdf, keeping the rest.
Result<ShortcutChange> RemoveShortcut(const std::filesystem::path& steam_root,
                                      const std::string& name);

}  // namespace mira::steam
