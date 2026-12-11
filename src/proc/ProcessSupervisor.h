#pragma once

#include <sys/types.h>

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "api/EventBus.h"
#include "core/Command.h"
#include "core/GameClaims.h"
#include "core/Result.h"
#include "proc/Session.h"
#include "store/GameStore.h"

namespace mira::proc {

// Every pid whose WINEPREFIX/STEAM_COMPAT_DATA_PATH points at data_dir.
// Exposed for testing the prefix-collision rule (see the .cpp).
std::set<pid_t> FindPrefixProcesses(const std::string& data_dir);

// Every pid in data_dir's prefix whose command line starts under win_dir
// (lowercase with forward slashes, e.g. "c:/program files (x86)/hearthstone").
std::set<pid_t> FindDirProcesses(const std::string& data_dir, const std::string& win_dir);

// How a game Mira didn't spawn itself is found in /proc: by Steam appid, or
// by folder inside a store launcher's prefix.
struct ExternalMatch {
  std::string appid;
  std::string data_dir;
  std::string win_dir;
  std::int64_t detect_timeout_s = 60;
  std::int64_t post_timeout_s = 0;      // the post script's; 0 waits for it
  std::function<void()> on_undetected;  // called when the detect timeout passes with no game
};

// Tracks the games currently running. One watcher thread per running game,
// fine at launcher scale, and unlike a blanket waitpid(-1) reaper it can't
// steal the exit status of runner::RunAndWait's own provisioning children.
//
// Polls with WNOHANG (not a blocking waitpid()) so shutdown doesn't wait on
// the player quitting; only ticks while a game is actually running.
class ProcessSupervisor {
 public:
  ProcessSupervisor(store::GameStore& games, api::EventBus& events,
                    std::int64_t stop_timeout_s = 10);
  ~ProcessSupervisor();
  // Stops and joins every watcher, leaving games running; the destructor's work, for an owner
  // whose other members the watchers' callbacks use to call before those go.
  void Stop();
  ProcessSupervisor(const ProcessSupervisor&) = delete;
  ProcessSupervisor& operator=(const ProcessSupervisor&) = delete;

  // The normal path: `wrapper_pid` is an already-running mira-run, spawned
  // by the caller after a successful "ok" on its status pipe (see
  // api::Server); `started_at` keys the session record it writes to mira.db
  // (proc::Session.h). pre/post_script aren't passed here -- mira-run owns
  // them, which is what makes them survive mirad dying mid-session.
  Result<void> LaunchWrapped(const model::Game& game, pid_t wrapper_pid, std::int64_t started_at);

  // Called once at mirad startup, before serving: closes out whatever a
  // previous mirad didn't get to see finish. A finished record is archived
  // immediately; a still-running mira-run is re-adopted (WatchReconciledLive)
  // so a relaunch can't duplicate it; anything else is closed out
  // `incomplete`. Works from the records not counted yet. Never fails outright.
  void Reconcile();

  // For a game Steam's own client launched (steam.launch_mode "steam"), which
  // Mira can't waitpid() on. Polls /proc for SteamAppId=<appid> or
  // SteamGameId=<appid> in a process's environment, since the actual game
  // sits under a steam -> reaper -> pressure-vessel -> proton chain with no
  // fixed pid. Reports running/exited like LaunchWrapped(), minus a real exit
  // code/signal. Gives up quietly if nothing matches within a startup
  // window: Steam may still be launching, or the player cancelled.
  Result<void> TrackSteamLaunch(const model::Game& game, const std::string& appid,
                                std::string post_script = "", std::int64_t post_timeout_s = 0,
                                std::function<void()> on_undetected = {});

  // Same, for a game a store launcher (Battle.net, Ubisoft, EA) starts.
  Result<void> TrackLauncherLaunch(const model::Game& game, const std::string& win_dir,
                                   std::int64_t detect_timeout_s, std::string post_script = "",
                                   std::int64_t post_timeout_s = 0);

  // SIGTERM to the running game's whole process group, if any. Returns as
  // soon as the signal is sent; if the game ignores it, the watcher escalates
  // to SIGKILL after `timeout_s` (0: stop_timeout_s) rather than blocking the caller.
  Result<void> Stop(const std::string& game_id, std::int64_t timeout_s = 0);

  bool IsRunning(const std::string& game_id) const;
  void SetStopTimeout(std::int64_t seconds) { stop_timeout_s_ = seconds; }
  bool AnyRunning() const;
  std::vector<std::string> RunningIds() const;

  // A program several games share (GOG's comet), in one systemd scope per name, named after this
  // mirad's data folder so another Mira's never clashes. StartShared does nothing while it runs.
  Result<void> StartShared(const std::string& name, Command command, int output_fd);
  void StopShared(const std::string& name);

  // A systemd scope name for a program started beside the game, empty if the game isn't tracked.
  // Forget stops every such scope, including ones started before mirad restarted.
  std::string CompanionUnit(const std::string& game_id, const std::string& option_id) const;

  // A tool option opened on its own (a mod manager, a settings program), in a systemd scope of its
  // own. Not a play session: no playtime and no game.state, but Tools() lists it while anything
  // in the scope runs, and game.updated follows when it opens and closes.
  struct Tool {
    std::string id;  // the launch option's
    std::string name;
  };
  // Called on another thread once the program a tool started exits, even if what it started runs
  // on: the process whose own file is named `program` (Wine runs a Windows program as one, under
  // launchers that wait for everything it started), else the one spawned.
  struct ToolExit {
    std::string program;
    std::function<void()> call;
  };
  Result<void> StartTool(const std::string& game_id, Tool tool, Command command, int output_fd,
                         ToolExit exited = {});
  std::vector<Tool> Tools(const std::string& game_id) const;
  // Closes the game's open tools; false when none is open.
  bool StopTools(const std::string& game_id);

  // Claims a game before anything is spawned or any of its files change, so two quick
  // launches can't both start it and a game can't launch mid-move. Empty if it is
  // running or already claimed.
  using Reservation = GameClaims::Hold;
  // `purpose` says what holds it ("launched", "moved", "deleted"), for ReservedFor.
  std::optional<Reservation> Reserve(const std::string& game_id, std::string purpose = "launched");
  // True from a game leaving the running list until its exit hook has run, so a launch in
  // between can wait for the after-play work that hook starts.
  bool Exiting(const std::string& game_id) const;
  // What holds a game's claim, or "" if nothing does.
  std::string ReservedFor(const std::string& game_id) const;

  // Called with the game's id on its watcher thread after a LaunchWrapped()
  // game exits. Set once, before any launch.
  void SetExitHook(std::function<void(const std::string& game_id)> hook) {
    exit_hook_ = std::move(hook);
  }

 private:
  std::string SharedUnit(const std::string& name) const;
  // A watcher thread, and whether it has finished, so a replaced one can be joined as soon as it
  // ends.
  struct Watcher {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };
  class ExitWait;  // waits for a watched process to exit or a kill deadline
  // Starts `body` on a thread watching `game_id`; mutex_ must be held.
  void AdoptWatcher(const std::string& game_id, std::function<void()> body);
  // SIGKILLs the game's cgroup once a Stop() deadline has passed.
  void KillIfOverdue(const std::string& game_id, pid_t wrapper_pid);
  void WatchWrapped(std::string game_id, pid_t wrapper_pid, std::int64_t started_at);
  void WatchReconciledLive(std::string game_id, pid_t wrapper_pid, std::int64_t started_at);
  void FinalizeWrappedSession(const std::string& game_id, const proc::SessionRecord& record,
                              bool requested_stop);
  // Takes a finished game off every running list; true if Stop() had asked it to quit.
  bool Forget(const std::string& game_id);
  // Runs exit_hook_ and ends Exiting().
  void RunExitHook(const std::string& game_id);
  // `group` is the tool's scope once systemd-run has joined it.
  void WatchTool(std::string game_id, std::string unit, pid_t pid,
                 std::optional<std::filesystem::path> group, ToolExit exited);
  // game.updated for the game, so clients see its tools change.
  void PublishTools(const std::string& game_id);
  Result<void> TrackExternal(const model::Game& game, ExternalMatch match, std::string post_script);
  void WatchExternal(std::string game_id, ExternalMatch match, std::int64_t requested_at,
                     std::string post_script);

  store::GameStore& games_;
  api::EventBus& events_;
  std::atomic<std::int64_t> stop_timeout_s_;
  std::function<void(const std::string&)> exit_hook_;
  void EndUnrecorded(const std::string& game_id, const std::string& error);

  mutable std::mutex mutex_;
  std::map<std::string, pid_t> running_;
  std::map<std::string, std::int64_t>
      launch_tag_;  // game id -> its launch's start, in companion names
  std::map<std::string, ExternalMatch> external_;  // game id -> match, for Stop()/WatchExternal()
  std::map<std::string, std::int64_t> kill_deadlines_;  // game id -> when to SIGKILL
  std::map<std::string, std::int64_t> exiting_;  // game id -> when to stop counting it as exiting
  std::set<std::string> stop_pending_;           // Stop() came before the game's process was found
  std::set<std::string> stop_requested_;         // Stop() was called; the exit isn't a crash
  std::map<std::string, Watcher> watchers_;
  std::map<std::string, std::pair<std::string, Tool>> tools_;  // scope unit -> game id, tool
  std::vector<Watcher> tool_watchers_;
  // Watchers replaced by a relaunch of the same game; each is joined once it has finished.
  std::vector<Watcher> retired_;
  std::atomic<bool> stopping_{false};
  std::mutex stop_mutex_;
  int stop_fd_ = -1;  // eventfd Stop() signals, for the watchers waiting on a pidfd
  std::map<std::string, int> wake_fds_;  // game id -> its watcher's eventfd; under mutex_
  std::condition_variable stop_wake_;    // ends a watcher's poll wait as soon as stopping_ is set

  // Waits one poll interval; true once the supervisor is shutting down.
  bool PollWaitStopping();
};

}  // namespace mira::proc
