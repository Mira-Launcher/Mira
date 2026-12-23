#pragma once

#include <functional>
#include <json.hpp>
#include <map>
#include <string>
#include <vector>

#include "config/Config.h"
#include "model/Types.h"
#include "saves/Cloud.h"
#include "saves/Saves.h"
#include "store/GameStore.h"
#include "store/MetadataStore.h"

// Syncing one game's saves with the user's own remote.
namespace mira::saves::remote {

struct Device {
  std::string id;
  std::string name;
};

// The folder a game's saves have on every remote: its store's id, its save list entry's name, else
// its own name ("name-...", which may be another game's). Empty when it can't be told.
std::string KeyFor(const model::Game& game, const std::string& entry_name);

// Compares the game's saves with the primary remote's, then for Sync moves them the way they're
// behind, for Download and Upload the way asked. `before_download` runs once before anything local
// is replaced. `uploading` runs once the saves are copied aside, as their upload starts: from then
// on nothing here is read or written. The state is stored. {state, revision, moved?, other:
// {device, at, files, bytes}?, leaves: [{id, device, at}]}. `leaf`, for Download, names
// the device's revision to take instead of the newest. Errs remote_none, saves_conflict (Sync, with
// nothing moved), saves_too_large, saves_busy (they changed during the download), Apply's and
// rclone's errors. `offline` settles a conflict that ConflictKept without asking the remote: a
// Download takes the kept copy, and an Upload notes the choice, so the next sync sends the saves
// here instead of asking again.
Result<nlohmann::json> RunRemote(const config::Config& config, const store::MetadataStore& cache,
                                 store::GameStore& games, const model::Game& game,
                                 const Device& device, CloudAction action,
                                 const std::function<Result<void>()>& before_download,
                                 const std::function<void()>& uploading = {},
                                 std::string_view leaf = {}, bool offline = false);

// The game's revisions on the remote, `listed` by ListGames, that this computer hasn't read.
std::vector<std::string> Unread(const config::Config& config, const store::MetadataStore& cache,
                                const store::GameStore& games, const model::Game& game,
                                const std::map<std::string, std::vector<std::string>>& listed);

// Whether the game was in sync when last compared and neither side has changed since, asking the
// remote once. False too when it can't be asked. Nothing is stored.
bool StillSynced(const config::Config& config, const store::MetadataStore& cache,
                 const store::GameStore& games, const model::Game& game);

// Downloads the other side of the game's conflict and keeps it beside its backups, so it can be
// settled offline. The saves here aren't touched. Nothing without a conflict, or once it's kept.
Result<void> KeepConflict(const config::Config& config, const store::GameStore& games,
                          const model::Game& game);
// Whether the game is in a conflict whose other side KeepConflict has downloaded.
bool ConflictKept(const config::Config& config, const store::GameStore& games,
                  const model::Game& game);

// Copies the revision the game is in sync with to the mirror, which is only ever written to.
// Nothing when there's no mirror, it has the revision already, or the saves changed since.
Result<void> RunMirror(const config::Config& config, const store::MetadataStore& cache,
                       store::GameStore& games, const model::Game& game, const Device& device);

// The remote's part of CloudOverview: the same fields, with `kind` "remote", `device` (whose the
// remote's newest saves are), `key`, `pending` and `error`, from what's stored and the disk.
nlohmann::json RemoteOverview(const config::Config& config, const store::GameStore& games,
                              const model::Game& game, const Survey& survey);

}  // namespace mira::saves::remote
