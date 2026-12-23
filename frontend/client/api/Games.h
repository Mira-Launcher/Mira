#pragma once

#include <QImage>
#include <QObject>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "../Types.h"

// One game's endpoints: launching, editing, its settings, log, installer and folders.
// Each call runs on a worker thread and delivers its result on the main thread
// (client/Async.h), so the UI never blocks on the socket. See docs/api.md.
namespace mira_gui::api {

// POST /v1/games/{id}/launch. Returns once the process exists, not once
// it exits. 409 if the game isn't `ready` (message explains why, e.g.
// not_set_up) or 400 if the runner reference doesn't resolve.
// `option` names one of its launch options ("game" for its own program); empty for its default.
// `saves` settles a cloud save conflict ("keep_local", "use_cloud", "use_cloud:<leaf id>" or
// "skip"); empty syncs as usual, which is 409 saves_conflict when its saves changed both here and
// in the cloud.
// Asks for the stream server's games again; mirad does so at most once a minute.
void RefreshStreamGames(QObject* context);
void LaunchGameAsync(QObject* context, const std::string& id, const std::string& option,
                     const std::string& saves, std::function<void(LaunchResult)> callback);

// POST /v1/games/{id}/stop. SIGTERMs the game's process group; 409 if it
// isn't currently running.
void StopGameAsync(QObject* context, const std::string& id,
                   std::function<void(StopResult)> callback);

// Quits whatever Moonlight has running on the streaming computer.
void QuitStreamAsync(QObject* context, std::function<void(StopResult)> callback);

// GET /v1/games/{id}, for the detail/edit view.
void GetGameAsync(QObject* context, const std::string& id,
                  std::function<void(GameDetailResult)> callback);

// PATCH /v1/games/{id}.
void PatchGameAsync(QObject* context, const std::string& id, const GamePatch& patch,
                    std::function<void(PatchGameResult)> callback);

// POST /v1/games/{id}/launch/options: adds one launch option, leaving the others as mirad has them.
void AddLaunchOptionAsync(QObject* context, const std::string& id, const LaunchOption& option,
                          std::function<void(PatchGameResult)> callback);

// POST /v1/games/{id}/detect: finds the game's program again, dropping the old candidates.
void DetectGameAsync(QObject* context, const std::string& id,
                     std::function<void(PatchGameResult)> callback);

// POST /v1/games/{id}/run. Runs `exe_path` inside this game's prefix,
// provisioning one on demand.
void RunInPrefixAsync(QObject* context, const std::string& id, const std::string& exe_path,
                      const std::string& args, std::function<void(RunInPrefixResult)> callback);

// POST /v1/games/{id}/confirm: the user's answers for a game that isn't set up.
void ConfirmGameAsync(QObject* context, const std::string& id, const SetupChoices& choices,
                      std::function<void(GameDetailResult)> callback);

// GET /v1/games/{id}/config: this game's resolved settings, tagged by
// layer (see GameConfigEntry).
void GetGameConfigAsync(QObject* context, const std::string& id,
                        std::function<void(GameConfigResult)> callback);

// PATCH /v1/games/{id}/config. Same all-or-nothing validation as
// PATCH /v1/config (docs/api.md): only send edits that actually changed.
void PatchGameConfigAsync(QObject* context, const std::string& id,
                          const std::vector<GameConfigEdit>& edits,
                          std::function<void(PatchGameConfigResult)> callback);

// PATCH /v1/games: tags and overrides for many games in one request.
void PatchGamesAsync(QObject* context, const GamesPatch& patch,
                     std::function<void(PatchGamesResult)> callback);

// GET /v1/games/{id}/sessions?limit=. Newest first.
void GetGameSessionsAsync(QObject* context, const std::string& id, int limit,
                          std::function<void(GameSessionsResult)> callback);

// GET /v1/games/{id}/achievements: what's cached. `missing` when nothing is yet.
void GetAchievementsAsync(QObject* context, const std::string& id,
                          std::function<void(AchievementsResult)> callback);

// POST /v1/games/{id}/achievements/refresh, a job: fetches them from the game's store.
void RefreshAchievementsAsync(QObject* context, const std::string& id,
                              std::function<void(AchievementsRefreshResult)> callback);

// GET /v1/games/{id}/saves: where its saves are, its backups and its cloud state, from the disk.
void GetSavesAsync(QObject* context, const std::string& id,
                   std::function<void(SavesResult)> callback);

// POST /v1/games/{id}/saves/backup, a job: backs its saves up now.
void BackUpSavesAsync(QObject* context, const std::string& id,
                      std::function<void(SavesJobResult)> callback);

// POST /v1/games/{id}/saves/restore, a job: puts `snapshot` back, backing up what's there first.
void RestoreSavesAsync(QObject* context, const std::string& id, const std::string& snapshot,
                       std::function<void(SavesJobResult)> callback);

// DELETE /v1/games/{id}/saves/{snapshot}.
void DeleteSaveBackupAsync(QObject* context, const std::string& id, const std::string& snapshot,
                           std::function<void(GameActionResult)> callback);

// PATCH /v1/games/{id}/saves/{snapshot}: pins or unpins a backup.
void PinSaveBackupAsync(QObject* context, const std::string& id, const std::string& snapshot,
                        bool pinned, std::function<void(GameActionResult)> callback);

// POST /v1/games/{id}/saves/folders: adds a picked file or folder (`add`), only its files whose
// names match `matching` when given, or takes one out by its pattern.
void ChangeSaveFolderAsync(QObject* context, const std::string& id, bool add,
                           const std::string& folder,
                           std::function<void(GameActionResult)> callback,
                           const std::string& matching = {});

// POST /v1/games/{id}/saves/cloud, a job: `action` is "check", "sync", "download" or "upload".
void SyncCloudSavesAsync(QObject* context, const std::string& id, const std::string& action,
                         std::function<void(SavesJobResult)> callback);

// POST /v1/games/{id}/tricks. Returns 202; watch for
// tricks.started/.finished/.failed via ParseTricksEvent.
void RunWinetricksAsync(QObject* context, const std::string& id, const std::string& verb,
                        std::function<void(TricksResult)> callback);

// GET /v1/games/{id}/tricks: what winetricks already put in its prefix.
void GetInstalledTricksAsync(QObject* context, const std::string& id,
                             std::function<void(InstalledTricksResult)> callback);

// GET /v1/removed-games: the removed games that left something on disk, or every one with `all`.
void GetRemovedGamesAsync(QObject* context, bool all,
                          std::function<void(RemovedGamesResult)> callback);
// POST /v1/removed-games/{id}/download: queues a removed game's download links again.
void DownloadRemovedGameAsync(QObject* context, const std::string& id,
                              std::function<void(StoreActionResult)> callback);
// POST /v1/removed-games/forget, a job: deletes each removed game's kept prefix, save backups and
// record, and with `history` its play history.
void ForgetRemovedGamesAsync(QObject* context, const std::vector<std::string>& ids, bool history,
                             std::function<void(ForgetRemovedGamesResult)> callback);

// POST /v1/games/manual: adds a game record directly, for an installer or
// a folder outside every library root, tagged `app` when `app`. Response mirrors GetGameAsync.
void AddManualGameAsync(QObject* context, const std::string& install_path,
                        const std::string& exe_path, const std::string& name,
                        const std::string& platform, bool is_installer, bool app,
                        std::function<void(GameDetailResult)> callback);

// The game's own installer, or `path` (absolute, or relative to its
// install folder) when choosing a different one.
void GetInstallerInfoAsync(QObject* context, const std::string& id, const std::string& path,
                           std::function<void(InstallerInfoResult)> callback);

// Detached; an InstallEvent follows. Empty `installer` uses the game's own; empty `target` lets
// mirad pick the library root for an installer outside them.
void InstallGameAsync(QObject* context, const std::string& id, bool interactive,
                      const std::string& installer, const std::string& target,
                      std::function<void(GameActionResult)> callback);

void GetInstallProgressAsync(QObject* context, const std::string& id,
                             std::function<void(InstallProgressResult)> callback);

// POST /v1/games/delete, a job: removes games, keeping what the user set on them, and with
// `delete_files` their files (a Steam game through Steam), with `delete_prefix` their prefixes,
// with `delete_saves` their save backups.
void DeleteGamesAsync(QObject* context, const std::vector<std::string>& ids, bool delete_files,
                      bool delete_prefix, bool delete_saves,
                      std::function<void(DeleteGamesResult)> callback);

// POST /v1/games/removal: what removing each game can delete.
void GetRemovalPlansAsync(QObject* context, const std::vector<std::string>& ids,
                          std::function<void(RemovalPlansResult)> callback);

// POST /v1/games/relocation: what moving each game into Mira's folders does, before anything moves.
void GetRelocationPlansAsync(QObject* context, const std::vector<std::string>& ids,
                             std::function<void(RelocationPlansResult)> callback);

// POST /v1/games/removal/sizes, a job: the sizes behind those plans.
void GetRemovalSizesAsync(QObject* context, const std::vector<std::string>& ids,
                          std::function<void(RemovalSizesResult)> callback);

// DELETE /v1/games/{id}/installer: the folder an install left its installer in.
void DeleteInstallerAsync(QObject* context, const std::string& id,
                          std::function<void(GameActionResult)> callback);

}  // namespace mira_gui::api
