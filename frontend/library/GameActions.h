#pragma once

#include <QString>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "../client/Types.h"

class QWidget;

namespace mira_gui {
struct GameSummary;
}

// The things both library views do to a game, with the prompts and error
// reporting that go with them.
//
// The grid and the table used to carry byte-identical copies of launch,
// stop and delete, differing only in what they did afterwards. That
// "afterwards" is the `on_done` callback here; everything before it now
// exists once.
namespace mira_gui::actions {

// A window that asks which saves a game starts with when they changed both here and in its
// store's cloud. `chosen` gets "keep_local", "use_cloud" or "skip", or "" when the player
// cancelled.
class SavesChooser {
 public:
  virtual ~SavesChooser() = default;
  virtual void ChooseSaves(const std::string& id,
                           std::function<void(std::string choice)> chosen) = 0;
};

// POST /v1/games/{id}/launch. `on_launched(tracked)` runs only on success.
// `tracked` is false when mirad handed the game to Steam rather than
// spawning it: no game.state event is coming, so a caller must not record
// it as running.
// `option` names one of its launch options; empty for what Play starts.
// A cloud save conflict asks `parent`'s window when it's a SavesChooser and launches again with
// the answer; the launch counts as under way until then.
void Launch(QWidget* parent, const std::string& id, const std::string& option,
            std::function<void(bool tracked)> on_launched, std::function<void()> on_failed = {},
            const std::string& saves = {});

// Whether a launch of `id` from this app is waiting for mirad or for a saves choice, so a
// notification about it isn't shown on top.
bool LaunchUnderWay(const std::string& id);

// Starts what Play starts through `launch`, or with more than one choice or Ctrl held, asks with a
// menu at the cursor first. A tool picked there opens untracked.
void ChoosePlay(QWidget* parent, const GameSummary& game,
                const std::function<void(const std::string& option)>& launch);

// POST /v1/games/{id}/stop. Nothing to do on success: the `game.state` event
// that follows is what actually updates the view.
void Stop(QWidget* parent, const std::string& id);

// Updates a store's game ("<source>-<ref>") through its store. `failed` runs when it couldn't
// start, after the error is shown.
void UpdateFromStore(QWidget* parent, const GameSummary& game,
                     std::function<void()> failed = nullptr);

// Adds a removed game back from its files where they were, with the settings it kept; `done` runs
// either way, after a failure is reported.
void AddBackRemovedGame(QWidget* parent, const RemovedGame& game, std::function<void()> done);
// Queues the links a removed game was downloaded from; it comes back with its settings once the
// download is found. `done` runs with whether it was queued.
void DownloadRemovedGame(QWidget* parent, const RemovedGame& game,
                         std::function<void(bool queued)> done);
// After one confirm, deletes what each removed game kept (prefix, save backups) and its record, so
// they leave the removed games, with their play history when asked. `done` runs once they're gone.
void ForgetRemovedGames(QWidget* parent, const std::vector<RemovedGame>& games,
                        std::function<void()> done);

// Removes the games a RemoveGamesCard was confirmed for, as their plans say: files go wherever
// they're Mira's or a store's to delete, outside Mira's folders only with `delete_outside`, never
// otherwise; prefixes no other game uses only with `delete_prefix`, save backups only with
// `delete_saves`. A Steam game goes to Steam's own uninstall and leaves once Steam is done.
void RemoveGames(QWidget* parent, const std::vector<RemovalPlan>& plans, bool delete_prefix,
                 bool delete_saves, bool delete_outside);

// Runs an executable inside the game's own prefix, asking which one first.
// Takes install_path/name directly, since both are already on GameSummary, so no
// fetch is needed just to open the dialog.
void RunInPrefix(QWidget* parent, const std::string& id, const std::string& install_path,
                 const QString& name);

// Shows what moving each game into Mira's own layout does (MoveGamesCard), then moves them.
// `on_done` runs once every move has answered, whatever the outcome.
void Relocate(QWidget* parent, const std::vector<std::pair<std::string, QString>>& games,
              std::function<void()> on_done);

// Opens a folder in the desktop's file manager. Takes the path directly
// rather than an id: GameSummary already carries it, so no fetch is needed.
void OpenFolder(QWidget* parent, const std::string& folder);

// Opens the game's live log in a window of its own. Unlike RunInPrefix/Delete, no detail
// fetch is needed first: id/name are already known from the tile/row.
void ViewLog(QWidget* parent, const std::string& id, const QString& name);

// Asks before removing mod manager `manager` from the game (RemoveModManagerCard), then removes
// it, which undoes what it deployed and deletes its data for the game.
void RemoveModManager(QWidget* parent, const std::string& id, const QString& name,
                      const std::string& manager);

// Opens the Winetricks card. Fetches the full record first to check data_dir
// (not in the list summary) before opening; mirad only rejects "no
// prefix" asynchronously, so this catches it up front instead.
// `verb` starts in its field.
void RunWinetricks(QWidget* parent, const std::string& id, const QString& name,
                   const QString& verb = {});

// Flips this game's desktop_entries.enabled override to the opposite of
// `currently_enabled` (the caller already resolved it to label the menu
// item "Add"/"Remove", so this doesn't re-fetch).
void ToggleDesktopEntry(QWidget* parent, const std::string& id, bool currently_enabled);

// PATCHes desktop_entries.enabled = `enabled` for every id. Unlike
// ToggleDesktopEntry this doesn't flip each game's own current value: a
// batch is an explicit "set them all to X" from a submenu, not a toggle.
void BatchSetDesktopEntry(QWidget* parent, const std::vector<std::string>& ids, bool enabled);

}  // namespace mira_gui::actions
