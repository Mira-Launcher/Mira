#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <string_view>

#include "config/Config.h"
#include "core/Result.h"
#include "library/SafeFs.h"
#include "model/Types.h"

namespace mira::library {

struct RelocateRequest {
  std::optional<std::filesystem::path> install_path;  // explicit target, else canonical
  std::optional<std::filesystem::path> data_dir;      // explicit target, else canonical
  bool only_given = false;  // leave a half without a target where it is, instead of canonical
};

// Moves game.install_path/data_dir to new locations -- explicit targets if
// given in `request`, else Mira's own canonical layout (a name-or-id leaf,
// per prefix_naming/NamedDir, under the first library folder / under
// prefix_root). Either half no-ops if the game has no such path, or it's
// already at the target -- safe to run across a whole library without
// redundant moves. Every destination, explicit or canonical, must resolve
// inside a configured root (a library folder / prefix_root), or the move is
// refused by safefs::Move. A plain rename() where possible, falling back to copy-then-
// remove across filesystems (EXDEV). Never called automatically -- only
// from an explicit relocate request; changing prefix_root/prefix_naming
// itself moves nothing until this runs.
//
// A Lutris game moved out of Lutris's folders becomes a "manual" game whose
// source_ref is this plus its Lutris slug, so LutrisImporter skips that row.
inline constexpr std::string_view kClaimedLutrisPrefix = "lutris:";

// The library folder games move into by default: relocate.install_root when it is a library
// folder, else the first one. Empty when there are none.
std::filesystem::path MoveRoot(const config::Config& config);

// What `game`'s install folder can't be moved or deleted over: the library folders and where the
// other games in `library` are.
safefs::Shared InstallHolders(const config::Config& config, const model::Game& game,
                              std::span<const model::Game> library);

// Why `game`'s install folder isn't the game's alone: it is or holds a
// library root, or holds another game in `library` (e.g. an AppImage sitting
// loose in a games folder). Empty when it's the game's alone.
std::string SharedFolder(const config::Config& config, const model::Game& game,
                         std::span<const model::Game> library);

// The game is one AppImage file, which carries everything it needs: it moves
// and is deleted as that file alone, never with the folder it sits in.
bool RunsFromAppImage(const model::Game& game);

// Why Mira leaves where `game`'s files are to its store or launcher ("Steam keeps track of them"),
// or empty when they're Mira's to move or point elsewhere.
std::string TrackedByStore(const model::Game& game);

// The game runs a program that isn't its own files: an executable outside the
// game's folder, or an AppImage handed the game's file in its arguments (an
// emulator). Moving and deleting the game leave that program where it is.
bool RunsExternalProgram(const model::Game& game);

// What a relocate does to one half of a game (its files or its prefix).
struct RelocatePart {
  // "move": `from` goes to `to`. "follow": it's inside the other half and moves with it.
  // "stay": `reason` says why it stays. "in_place": already where it would go. "none": the game
  // has no such path.
  std::string action = "none";
  std::string from;
  std::string to;
  std::string reason;
  bool copies = false;  // to another disk: copied, then removed
};

struct RelocatePlan {
  RelocatePart files;
  RelocatePart prefix;
  std::string install_target;  // the install folder after the move, when files move
  bool single_file = false;    // only the AppImage moves, out of a shared folder
  bool install_in_prefix = false;
  bool prefix_in_install = false;
};

// What Relocate would do, checking every refusal it would hit, without moving anything.
Result<RelocatePlan> PlanRelocate(const config::Config& config, const model::Game& game,
                                  const RelocateRequest& request = {},
                                  std::span<const model::Game> library = {});

// When one folder is inside the other (a Lutris prefix that holds the
// game), the outer one moves and the inner follows, unless the inner has
// its own target. An install folder that also holds another game in
// `library`, or a library root, is refused rather than moved.
Result<model::Game> Relocate(const config::Config& config, model::Game game,
                             const RelocateRequest& request = {},
                             std::span<const model::Game> library = {});

// Moves a relocated game's folders back where `before` has them, when its record couldn't be saved.
void UndoRelocate(const model::Game& before, const model::Game& after);

// safefs::Move, then with `repoint`, absolute links inside that pointed into `from` point at the
// same place in `to` (a walk of the whole tree); a caller moving it twice passes false and calls
// RepointLinks once at the end.
Result<void> MovePath(const std::filesystem::path& from, const std::filesystem::path& to,
                      const safefs::Roots& roots, const safefs::Shared& shared = {},
                      bool repoint = true);

// Links inside `to` that pointed into `from` by an absolute path (a prefix's users/<name> as Lutris
// makes it) would dangle once it moved, so each is pointed at the same place in `to`.
void RepointLinks(const std::filesystem::path& from, const std::filesystem::path& to);

}  // namespace mira::library
