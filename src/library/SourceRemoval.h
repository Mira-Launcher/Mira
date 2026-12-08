#pragma once

#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "api/EventBus.h"
#include "config/Config.h"
#include "core/Result.h"
#include "store/GameStore.h"

// Removing a source: uninstalls its games and the source itself (signs out
// of a store, deletes a launcher's program), then turns it off. Prefixes
// are always kept, since that's where Windows games keep their saves.
// Steam and Lutris games are only dropped from Mira; those apps own them.
namespace mira::library {

struct RemovalGame {
  std::string id;
  std::string name;
  std::string deletes;  // what gets deleted, e.g. a folder or "legendary uninstall"; empty: nothing
};

struct RemovalPlan {
  std::string source;
  std::vector<RemovalGame> games;
  std::string
      program_dir;  // a launcher's program folder or Mira's download of an emulator, deleted
  std::vector<std::string> in_program_dir;  // names of the games installed inside a launcher's
  std::vector<std::string> packages;        // a package emulator's installed packages
  std::vector<std::string>
      uninstall;  // the command removing them; empty where Mira can't (an unknown distro)
  std::vector<std::string>
      data;  // an emulator's settings, saves and caches, deleted only when asked
  std::vector<std::string> kept;  // prefixes and save folders left alone
  // An emulator's games in Mira's folders, whose files the user picks to keep, delete or move to
  // one of `move_to` (installed emulators that take every one of them).
  int roms = 0;
  std::vector<std::string> move_to;
  // Its folder in Mira's ROMs folder, which `delete_rom_folder` below deletes whole.
  std::string rom_folder;
  // The games a mod manager was added to: what it deployed is undone and its data deleted there.
  std::vector<RemovalGame> purged;
  bool signs_out = false;
  struct Tool {
    std::string name;  // "gogdl"
    std::string path;  // its folder under Mira's tools folder, deleted
  };
  std::vector<Tool> tools;  // a store's tools Mira downloaded; copies on PATH or set by hand stay
};

Result<RemovalPlan> PlanRemoval(const config::Config& config, const store::GameStore& games,
                                std::string_view source);

struct RemovalResult {
  int removed = 0;
  std::vector<std::string> problems;  // steps that failed; the rest still ran
};

// What happens to an emulator's games in Mira's folders.
struct RomChoice {
  bool delete_files = false;
  std::string move_to{};  // an emulator id: its games move there and stay in the library
  bool delete_rom_folder =
      false;  // its whole folder in Mira's ROMs folder, with delete_files when it holds games
};

// `delete_data` also deletes the plan's `data`. With `claimed`, a game not in it (added since its
// games were claimed) is left alone and reported.
Result<RemovalResult> RemoveSource(config::Config& config, store::GameStore& games,
                                   api::EventBus& events, std::string_view source,
                                   bool delete_data = false, const RomChoice& roms = {},
                                   const std::optional<std::set<std::string>>& claimed = {});

// Deletes `target` if it is strictly inside one of `roots` (never a root
// itself).
Result<void> DeleteInside(const std::string& target,
                          const std::vector<std::filesystem::path>& roots);

// Deletes one game's installed files the way its source does: through
// legendary, nile or butler for Epic, Amazon and itch.io (an itch.io game butler has no copy of
// is Mira's own), else the install
// folder when it's inside a Mira folder (a library root, a store's install
// root, or the game's own prefix). A game run from an AppImage in a shared
// folder loses just the AppImage, and a program the game only runs (see
// RunsExternalProgram) is left alone.
// With `outside`, also the game's own folder outside them, when PlanGameRemoval would call it
// "outside" or "store": only ever when the user asked.
Result<void> DeleteGameFiles(const config::Config& config, const model::Game& game,
                             std::span<const model::Game> library, bool outside = false);

// What removing one game can delete, for a client to show before asking.
struct GameRemoval {
  std::string id;
  std::string name;
  // "steam": Steam's own uninstall takes it. "store": its store's tool or Mira deletes its files.
  // "folder": in Mira's folders, so Mira deletes its files. "outside": its own files outside them,
  // deleted only when asked. "external": another app's, so they stay.
  std::string kind;
  std::string tool;   // who deletes a store game's files ("Legendary"), "" for Mira
  std::string files;  // the folder or file delete_files removes; "" for "external"
  // `files` as the game sees them inside its prefix ("C:\Games\X"), when they're there.
  std::string files_in_prefix;
  bool folder_is_prefix = false;   // `files` is the prefix itself, so both go together
  std::string prefix;              // the prefix Mira made that delete_prefix removes, or ""
  std::string prefix_shared_with;  // another game using that prefix, which keeps it
};
// `library` is every game, `game` included.
GameRemoval PlanGameRemoval(const config::Config& config, const model::Game& game,
                            std::span<const model::Game> library);

}  // namespace mira::library
