#include "proc/ProcessSupervisor.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#endif

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>

#include "api/ErrorCodes.h"
#include "core/Lane.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "core/Timing.h"
#include "proc/Cgroup.h"
#include "proc/ExitReason.h"
#include "proc/ProcessIndex.h"
#include "proc/Session.h"
#include "runner/Exec.h"

namespace mira::proc {
namespace {

// The file name a process runs as, lowercase: a Wine process's is its Windows program's.
std::string ProgramName(pid_t pid) {
  std::ifstream in(std::format("/proc/{}/cmdline", pid), std::ios::binary);
  std::string argv0;
  std::getline(in, argv0, '\0');
  std::ranges::replace(argv0, '\\', '/');
  return strings::ToLower(argv0.substr(argv0.find_last_of('/') + 1));
}

using nlohmann::json;

constexpr auto kPollInterval = std::chrono::milliseconds(1000);

// Playtime is written back as it accrues, not only at exit: if mirad is
// killed or crashes while a game is running, its watcher dies with it, and
// anything not yet checkpointed is lost. This bounds that loss to a minute
// instead of the whole session.
constexpr std::int64_t kCheckpointSeconds = 60;

// A game.state's exit fields, and for a crash its code, hint and a fix that opens the log.
void AddExit(json& event, const ExitOutcome& outcome, const ExitInfo& info,
             const std::string& game_id, bool windows) {
  event["state"] = outcome.crashed ? "crashed" : "exited";
  event["exit_code"] = info.exit_code;
  event["signal"] = info.signal;
  event["played_seconds"] = info.played_seconds;
  event["error"] = outcome.error;
  if (!outcome.crashed) return;
  event["code"] = outcome.code;
  if (outcome.code == codes::kKilled) {
    event["hint"] = "Closing other programs before playing leaves the game more memory.";
  } else if (outcome.code == codes::kStartFailed) {
    event["hint"] = "The game's log says what couldn't be found.";
  } else {
    event["hint"] =
        windows
            ? "The game's log usually says why. Another runner in the game's settings often helps."
            : "The game's log usually says why.";
  }
  event["fix"] = {{"kind", "game"}, {"target", game_id}, {"step", "log"}};
  // What its log says to try, and a winetricks verb that installs what's missing.
  if (!outcome.hint.empty()) event["hint"] = outcome.hint;
  if (!outcome.verb.empty()) event["fix"]["step"] = "winetricks:" + outcome.verb;
}

void RunScript(const std::string& script, const std::string& game_id, std::int64_t timeout_s) {
  if (script.empty()) return;
  Command command;
  command.argv = {"sh", "-c", script};
  command.timeout_s = static_cast<int>(timeout_s);
  if (auto result = runner::RunAndWait(command); !result || result->exit_code != 0) {
    log::Warn("launch.post_script for {} failed: {}", game_id,
              !result ? result.error().message : std::format("exited {}", result->exit_code));
  }
}

// Every pid under this UID whose /proc/<pid>/environ carries
// SteamAppId=<appid> or SteamGameId=<appid> -- the whole subtree Steam's
// launch produces (reaper, pressure-vessel, proton, the game itself), not
// one specific process, since which of those is "the" game process varies
// by title and none of them is a child of this daemon either way.
std::set<pid_t> FindSteamProcesses(const std::string& appid) {
  std::set<pid_t> found;
  // Whole NUL-separated entries, so appid 10 doesn't match SteamAppId=100.
  const std::string marker_app = std::string(1, '\0') + "SteamAppId=" + appid + '\0';
  const std::string marker_game = std::string(1, '\0') + "SteamGameId=" + appid + '\0';

  DIR* proc_dir = ::opendir("/proc");
  if (!proc_dir) return found;
  while (const dirent* entry = ::readdir(proc_dir)) {
    const std::string name = entry->d_name;
    if (name.empty() || !std::isdigit(static_cast<unsigned char>(name[0]))) continue;
    const pid_t pid = std::atoi(name.c_str());

    std::ifstream environ_file("/proc/" + name + "/environ", std::ios::binary);
    if (!environ_file) continue;  // gone, or not our own process (permission denied)
    // NUL-separated, each entry ending in one; a NUL in front lets the first entry match too.
    const std::string environ = '\0' + std::string((std::istreambuf_iterator<char>(environ_file)),
                                                   std::istreambuf_iterator<char>());
    if (environ.find(marker_app) != std::string::npos ||
        environ.find(marker_game) != std::string::npos) {
      found.insert(pid);
    }
  }
  ::closedir(proc_dir);
  return found;
}

// The cgroup mira-run put the game in (its scope's "game" child); nullopt once mira-run is gone.
std::optional<std::filesystem::path> WrappedGroup(pid_t wrapper_pid) {
  const auto scope = cgroup::Of(wrapper_pid);
  if (!scope) return std::nullopt;
  std::filesystem::path group = cgroup::GameGroup(*scope);
  std::error_code ec;
  if (!std::filesystem::is_directory(group, ec))
    return std::nullopt;  // not a mira-run scope (gone, or a reused pid)
  return group;
}

// The parent of every process, from /proc/<pid>/stat.
std::map<pid_t, pid_t> Parents() {
  std::map<pid_t, pid_t> parents;
  for (const std::filesystem::path& entry : paths::ListDir("/proc")) {
    const std::string name = entry.filename().string();
    if (name.empty() || !std::ranges::all_of(name, ::isdigit)) continue;
    if (const pid_t parent = ParentOf(std::stoi(name)); parent > 0)
      parents[std::stoi(name)] = parent;
  }
  return parents;
}

// The scopes processes under `root` moved themselves into: `flatpak run` puts its app in
// app-flatpak-<id>-<instance>.scope, out of mira-run's group, where Stop must reach it too. Only
// the instances this game started: the user's own copy of the app runs in a scope of its own.
std::set<std::filesystem::path> FlatpakScopesUnder(pid_t root) {
  const std::map<pid_t, pid_t> parents = Parents();
  std::set<pid_t> tree = {root};
  for (bool grew = true; grew;) {
    grew = false;
    for (const auto& [pid, parent] : parents) {
      if (tree.contains(parent) && tree.insert(pid).second) grew = true;
    }
  }
  std::set<std::filesystem::path> scopes;
  for (const pid_t pid : tree) {
    const auto group = cgroup::Of(pid);
    if (group && group->filename().string().starts_with("app-flatpak-")) scopes.insert(*group);
  }
  return scopes;
}

// `pid` is still a mira-run: after a reboot an old session's pid can belong to anything.
bool IsMiraRun(pid_t pid) {
  if (pid <= 0 || ::kill(pid, 0) != 0) return false;
  std::ifstream comm(std::format("/proc/{}/comm", pid));
  std::string name;
  std::getline(comm, name);
  return name == "mira-run";
}

// When `pid` started, in seconds since the epoch; 0 when /proc doesn't say.
std::int64_t StartedAt(pid_t pid) {
  std::ifstream stat(std::format("/proc/{}/stat", pid));
  std::string line;
  std::getline(stat, line);
  const auto close = line.rfind(')');
  if (close == std::string::npos) return 0;
  std::istringstream fields(line.substr(close + 2));
  std::string field;
  // starttime is field 22; state, the first after the name, is field 3.
  for (int i = 3; i < 22 && fields >> field;) ++i;
  long long ticks = 0;
  if (!(fields >> ticks)) return 0;
  std::ifstream proc_stat("/proc/stat");
  for (std::string key; proc_stat >> key;) {
    if (long long btime = 0; key == "btime" && proc_stat >> btime)
      return btime + ticks / ::sysconf(_SC_CLK_TCK);
  }
  return 0;
}

// Alive and not a zombie its parent hasn't reaped yet.
bool Alive(pid_t pid) {
  if (::kill(pid, 0) != 0) return false;
  std::ifstream stat(std::format("/proc/{}/stat", pid));
  std::string line;
  std::getline(stat, line);
  const auto close = line.rfind(')');
  return close == std::string::npos || close + 2 >= line.size() || line[close + 2] != 'Z';
}

bool AnyAlive(const std::set<pid_t>& pids) {
  return std::ranges::any_of(pids, Alive);
}

// Every process of the game, for signalling it.
std::set<pid_t> FindExternal(const ExternalMatch& match) {
  return match.appid.empty() ? FindDirProcesses(match.data_dir, match.win_dir)
                             : FindSteamProcesses(match.appid);
}

// Whether the game is running, from a cached index: a Steam game by the
// reaper Steam wraps it in, a launcher game by its folder in the prefix.
std::set<pid_t> MatchExternal(const ProcessIndex& index, const ExternalMatch& match) {
  std::set<pid_t> found;
  for (const auto& [pid, info] : index.Processes()) {
    const bool hit = match.appid.empty() ? InPrefix(info.prefix, match.data_dir) &&
                                               UnderWindowsPath(info.argv0, match.win_dir)
                                         : info.steam_launch == match.appid;
    if (hit) found.insert(pid);
  }
  return found;
}

}  // namespace

// Every pid whose WINEPREFIX/STEAM_COMPAT_DATA_PATH points at data_dir.
//
// Finds a launcher's processes in a prefix Mira didn't start them in, where no cgroup
// of Mira's holds them.

std::set<pid_t> FindPrefixProcesses(const std::string& data_dir) {
  std::set<pid_t> found;
  if (data_dir.empty()) return found;
  ProcessIndex index;
  index.Refresh();
  for (const auto& [pid, info] : index.Processes()) {
    if (InPrefix(info.prefix, data_dir)) found.insert(pid);
  }
  return found;
}

std::set<pid_t> FindDirProcesses(const std::string& data_dir, const std::string& win_dir) {
  std::set<pid_t> found;
  if (data_dir.empty() || win_dir.empty()) return found;
  ProcessIndex index;
  index.Refresh();
  for (const auto& [pid, info] : index.Processes()) {
    if (InPrefix(info.prefix, data_dir) && UnderWindowsPath(info.argv0, win_dir)) found.insert(pid);
  }
  return found;
}

ProcessSupervisor::ProcessSupervisor(store::GameStore& games, api::EventBus& events,
                                     std::int64_t stop_timeout_s)
    : games_(games), events_(events), stop_timeout_s_(stop_timeout_s) {
#ifdef __linux__
  stop_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
#endif
}

ProcessSupervisor::~ProcessSupervisor() {
  Stop();
  if (stop_fd_ >= 0) ::close(stop_fd_);
}

// What a watcher of one process waits on: the process's pidfd, and an eventfd Stop() signals when
// it sets a kill deadline. Without a pidfd (an old kernel, or not Linux) it polls each second.
class ProcessSupervisor::ExitWait {
 public:
  ExitWait(ProcessSupervisor& supervisor, std::string game_id, pid_t pid)
      : supervisor_(supervisor), game_id_(std::move(game_id)) {
#ifdef __linux__
    if (pid > 0) pidfd_ = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
    wake_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_ >= 0) {
      std::lock_guard lock(supervisor_.mutex_);
      supervisor_.wake_fds_[game_id_] = wake_;
    }
#else
    (void)pid;
#endif
  }
  ExitWait(const ExitWait&) = delete;
  ExitWait& operator=(const ExitWait&) = delete;
  ~ExitWait() {
    if (wake_ >= 0) {
      {
        std::lock_guard lock(supervisor_.mutex_);
        // A newer watcher of the same game may have registered its own since.
        if (const auto found = supervisor_.wake_fds_.find(game_id_);
            found != supervisor_.wake_fds_.end() && found->second == wake_)
          supervisor_.wake_fds_.erase(found);
      }
      ::close(wake_);
    }
    if (pidfd_ >= 0) ::close(pidfd_);
  }

  // Waits for the process to exit, a kill deadline to come due or be set, or the supervisor to
  // stop; true once it is stopping. `exited` is set when the pidfd says the process is gone.
  // `short_wait` keeps the poll at a second, for a watcher still looking for something.
  bool Wait(bool short_wait, bool& exited) {
#ifdef __linux__
    if (pidfd_ < 0 || wake_ < 0 || supervisor_.stop_fd_ < 0) return supervisor_.PollWaitStopping();
    int timeout_ms = -1;
    if (short_wait) {
      timeout_ms = static_cast<int>(core::Waited(kPollInterval).count());
    } else {
      std::lock_guard lock(supervisor_.mutex_);
      if (const auto it = supervisor_.kill_deadlines_.find(game_id_);
          it != supervisor_.kill_deadlines_.end()) {
        timeout_ms = static_cast<int>(
            std::clamp<std::int64_t>(it->second - model::NowSeconds(), 0, 86400) * 1000);
      }
    }
    pollfd fds[] = {{pidfd_, POLLIN, 0}, {supervisor_.stop_fd_, POLLIN, 0}, {wake_, POLLIN, 0}};
    ::poll(fds, 3, timeout_ms);  // EINTR just comes round again
    if (fds[0].revents != 0) exited = true;
    if (fds[2].revents != 0) {
      std::uint64_t count = 0;
      [[maybe_unused]] const auto drained = ::read(wake_, &count, sizeof(count));
    }
    return supervisor_.stopping_.load(std::memory_order_relaxed);
#else
    (void)short_wait;
    (void)exited;
    return supervisor_.PollWaitStopping();
#endif
  }

 private:
  ProcessSupervisor& supervisor_;
  std::string game_id_;
  int pidfd_ = -1;
  int wake_ = -1;
};

void ProcessSupervisor::Stop() {
  {
    const std::lock_guard lock(stop_mutex_);
    stopping_.store(true, std::memory_order_relaxed);
  }
  stop_wake_.notify_all();
#ifdef __linux__
  if (stop_fd_ >= 0) {
    const std::uint64_t one = 1;  // never read: stays readable for every watcher
    [[maybe_unused]] const auto written = ::write(stop_fd_, &one, sizeof(one));
  }
#endif
  // Games are deliberately left running: quitting the daemon shouldn't kill
  // what the player is playing. The watchers just stop watching.
  std::map<std::string, Watcher> watchers;
  std::vector<Watcher> retired;
  {
    std::lock_guard lock(mutex_);
    watchers.swap(watchers_);
    retired.swap(retired_);
    retired.insert(retired.end(), std::make_move_iterator(tool_watchers_.begin()),
                   std::make_move_iterator(tool_watchers_.end()));
    tool_watchers_.clear();
  }
  for (auto& [id, watcher] : watchers) {
    if (watcher.thread.joinable()) watcher.thread.join();
  }
  for (Watcher& watcher : retired) {
    if (watcher.thread.joinable()) watcher.thread.join();
  }
}

bool ProcessSupervisor::PollWaitStopping() {
  std::unique_lock lock(stop_mutex_);
  const auto stopped = [this] { return stopping_.load(std::memory_order_relaxed); };
  return stop_wake_.wait_for(lock, core::Waited(kPollInterval), stopped);
}

// A record still unfinished once its mira-run is gone (killed with the game, or a reboot) is
// credited up to mira-run's last checkpoint, kept in ended_at and duration_seconds; none means it
// never made one.
static void CloseOutUnfinished(SessionRecord& record) {
  if (record.finished) return;
  record.finished = true;
  if (record.ended_at <= record.started_at) {
    record.ended_at = record.started_at;
    record.duration_seconds = 0;
  }
}

void ProcessSupervisor::AdoptWatcher(const std::string& game_id, std::function<void()> body) {
  // Ones replaced earlier that have ended cost a join that returns at once.
  std::erase_if(retired_, [](Watcher& watcher) {
    if (!watcher.done->load()) return false;
    if (watcher.thread.joinable()) watcher.thread.join();
    return true;
  });
  // The previous watcher for this id has erased itself from running_, but may
  // still be recording its exit, so it is kept to be joined, not detached.
  if (auto stale = watchers_.find(game_id); stale != watchers_.end()) {
    if (stale->second.thread.joinable()) retired_.push_back(std::move(stale->second));
    watchers_.erase(stale);
  }
  auto done = std::make_shared<std::atomic<bool>>(false);
  std::thread thread([this, game_id, body = std::move(body), done] {
    if (!Guarded("a game's watcher", body)) {
      // Unless it got as far as ending the session, the game would read as running for good.
      std::unique_lock lock(mutex_);
      const auto own = watchers_.find(game_id);
      const bool open =
          running_.contains(game_id) && own != watchers_.end() && own->second.done == done;
      lock.unlock();
      if (open) {
        Guarded("ending a session", [&] {
          Forget(game_id);
          EndUnrecorded(game_id, "Mira lost track of the game.");
        });
      }
    }
    done->store(true);
  });
  watchers_[game_id] = Watcher{std::move(thread), std::move(done)};
}

Result<void> ProcessSupervisor::LaunchWrapped(const model::Game& game, pid_t wrapper_pid,
                                              std::int64_t session_started_at) {
  {
    std::lock_guard lock(mutex_);
    if (running_.contains(game.id)) {
      return Err(codes::kAlreadyRunning, std::format("\"{}\" is already running", game.id));
    }
    running_[game.id] = wrapper_pid;
    launch_tag_[game.id] = session_started_at;
    AdoptWatcher(game.id, [this, id = game.id, wrapper_pid, session_started_at] {
      WatchWrapped(id, wrapper_pid, session_started_at);
    });
  }

  const std::int64_t started_at = model::NowSeconds();
  auto stamped =
      games_.Update(game.id, [&](model::Game& stored) { stored.last_played_at = started_at; });
  if (!stamped) {
    log::Error("failed to record launch time for {}: {}", game.id, stamped.error().message);
  }

  log::Info("launched {} (wrapper pid {})", game.id, wrapper_pid);
  json event = stamped ? model::ToJson(*stamped) : json{{"id", game.id}};
  event["state"] = "running";
  event["pid"] = wrapper_pid;
  events_.Publish("game.state", std::move(event));
  return {};
}

Result<void> ProcessSupervisor::Stop(const std::string& game_id, std::int64_t timeout_s) {
  pid_t pid = 0;
  std::optional<ExternalMatch> match;
  {
    std::lock_guard lock(mutex_);
    const auto it = running_.find(game_id);
    if (it == running_.end()) {
      return Err(codes::kNotRunning, std::format("\"{}\" is not running", game_id));
    }
    pid = it->second;
    // Reserved, process not found yet (TrackSteamLaunch's 0): stopped once it is, never kill(0).
    if (pid <= 0) {
      stop_pending_.insert(game_id);
      return {};
    }
    if (const auto external = external_.find(game_id); external != external_.end()) {
      match = external->second;
    }
  }
  if (match) {
    // Group (see runner::SpawnDetached's setpgid note) plus every pid FindSteamProcesses
    // finds under a Steam-launched game's appid: that tree is Steam's own
    // (reaper/pressure-vessel/proton/the game), not a child of mirad and not one shared
    // process group, so the group signal above only ever reaches whichever single pid
    // WatchExternal recorded.
    const std::set<pid_t> in_steam_tree = FindExternal(*match);
    bool signalled = ::kill(-pid, SIGTERM) == 0 || ::kill(pid, SIGTERM) == 0;
    for (pid_t found : in_steam_tree) {
      ::kill(found, SIGTERM);
      signalled = true;
    }
    if (!signalled) {
      // Gone already, before its watcher noticed.
      if (errno == ESRCH)
        return Err(codes::kNotRunning, std::format("\"{}\" has already stopped", game_id));
      return Err("stop_failed", std::format("could not signal pid {}", pid));
    }
  } else {
    // A mira-run game: everything it started is in its cgroup. No cgroup means mira-run is gone.
    const auto group = WrappedGroup(pid);
    if (!group) return Err(codes::kNotRunning, std::format("\"{}\" is not running", game_id));
    // Before the game's group: once its processes go, a Flatpak they started can't be found.
    for (const std::filesystem::path& scope : FlatpakScopesUnder(pid))
      cgroup::Signal(scope, SIGTERM);
    cgroup::Signal(*group, SIGTERM);
  }
  {
    std::lock_guard lock(mutex_);
    // Skipped if the game exited meanwhile: its watcher already cleaned up, and these would outlive
    // it.
    if (running_.contains(game_id)) {
      kill_deadlines_[game_id] =
          model::NowSeconds() + (timeout_s > 0 ? timeout_s : stop_timeout_s_.load());
      stop_requested_.insert(game_id);
#ifdef __linux__
      if (const auto wake = wake_fds_.find(game_id); wake != wake_fds_.end()) {
        const std::uint64_t one = 1;
        [[maybe_unused]] const auto written = ::write(wake->second, &one, sizeof(one));
      }
#endif
    }
  }
  return {};
}

std::optional<ProcessSupervisor::Reservation> ProcessSupervisor::Reserve(const std::string& game_id,
                                                                         std::string purpose) {
  // Under mutex_, so a launch registering as running can't slip between the check and the hold.
  std::lock_guard lock(mutex_);
  if (running_.contains(game_id)) return std::nullopt;
  return GameClaims::Shared().Take(game_id, std::move(purpose));
}

bool ProcessSupervisor::Exiting(const std::string& game_id) const {
  std::lock_guard lock(mutex_);
  const auto it = exiting_.find(game_id);
  return it != exiting_.end() && model::NowSeconds() < it->second;
}

void ProcessSupervisor::RunExitHook(const std::string& game_id) {
  if (exit_hook_) exit_hook_(game_id);
  std::lock_guard lock(mutex_);
  exiting_.erase(game_id);
}

std::string ProcessSupervisor::ReservedFor(const std::string& game_id) const {
  return GameClaims::Shared().HeldFor(game_id);
}

namespace {

// `tag` is the launch's start, so a relaunch's scopes never match the old launch's pattern.
std::string CompanionPrefix(const std::string& game_id, std::int64_t tag) {
  return std::format("mira-with-{}.{}-", strings::UnitSafe(game_id), tag);
}

// Ends a unit's name, so no two are alike: systemd refuses one already in use, by another mirad
// started in the same millisecond too.
std::string UniqueSuffix() {
  static std::atomic<unsigned> count = 0;
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::format("{}-{}-{}", std::chrono::duration_cast<std::chrono::milliseconds>(now).count(),
                     ::getpid(), count++);
}

void StopUnits(const std::string& pattern) {
  Command command;
  command.argv = {"systemctl", "--user", "stop", "--no-block", pattern};
  if (auto spawned = runner::SpawnReaped(command); !spawned) {
    log::Warn("couldn't stop {}: {}", pattern, spawned.error().message);
  }
}

}  // namespace

std::string ProcessSupervisor::CompanionUnit(const std::string& game_id,
                                             const std::string& option_id) const {
  std::int64_t tag = 0;
  {
    std::lock_guard lock(mutex_);
    if (!running_.contains(game_id) && !external_.contains(game_id)) return {};
    if (const auto it = launch_tag_.find(game_id); it != launch_tag_.end()) tag = it->second;
  }
  return std::format("{}{}-{}.scope", CompanionPrefix(game_id, tag), strings::Slugify(option_id),
                     UniqueSuffix());
}

Result<void> ProcessSupervisor::StartTool(const std::string& game_id, Tool tool, Command command,
                                          int output_fd, ToolExit exited) {
  const std::string unit = std::format("mira-tool-{}.{}-{}.scope", strings::UnitSafe(game_id),
                                       strings::Slugify(tool.id), UniqueSuffix());
  // The scope writes its own cgroup here just before the tool starts, so a tool that is over at
  // once, or a launcher whose program runs on without it, is still known to have started.
  std::string started = (std::filesystem::temp_directory_path() / "mira-tool-XXXXXX").string();
  const int started_fd = ::mkostemp(started.data(), O_CLOEXEC);
  if (started_fd < 0) return Err("tool_failed", "couldn't make a temporary file");
  ::close(started_fd);
  const struct Cleanup {
    const std::string& file;
    ~Cleanup() { ::unlink(file.c_str()); }
  } cleanup{started};
  command.argv.insert(command.argv.begin(),
                      {"systemd-run", "--user", "--scope", "--quiet", "--collect", "--unit", unit,
                       "--description", "Mira: " + tool.name, "--", "/bin/sh", "-c",
                       "cat /proc/self/cgroup >\"$0\"; exec \"$@\"", started});
  auto pid = runner::SpawnDetached(command, output_fd);
  if (!pid) return std::unexpected(pid.error());
  // Over without having started the tool, systemd-run couldn't make the scope (no systemd user
  // session).
  std::optional<std::filesystem::path> group;
  bool reaped = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!group && std::chrono::steady_clock::now() < deadline) {
    if (const auto of = cgroup::Listed(started); of && of->filename() == unit) group = of;
    if (group || reaped) break;  // read once more after its end
    const pid_t waited = ::waitpid(*pid, nullptr, WNOHANG);
    reaped = waited == *pid || (waited < 0 && errno != EINTR);
    if (!reaped) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!group && reaped) {
    return Err("cgroup_unavailable",
               "systemd-run couldn't start " + tool.name + " in its own scope",
               "Mira needs a systemd user session to run programs for games.");
  }
  {
    std::lock_guard lock(mutex_);
    std::erase_if(tool_watchers_, [](Watcher& watcher) {
      if (!watcher.done->load()) return false;
      if (watcher.thread.joinable()) watcher.thread.join();
      return true;
    });
    tools_[unit] = {game_id, std::move(tool)};
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread thread(
        [this, game_id, unit, pid = *pid, group, done, exited = std::move(exited)]() mutable {
          if (!Guarded("a tool's watcher",
                       [&] { WatchTool(game_id, unit, pid, group, std::move(exited)); })) {
            std::lock_guard lock(mutex_);
            tools_.erase(unit);
          }
          done->store(true);
        });
    tool_watchers_.push_back(Watcher{std::move(thread), std::move(done)});
  }
  PublishTools(game_id);
  return {};
}

void ProcessSupervisor::WatchTool(std::string game_id, std::string unit, pid_t pid,
                                  std::optional<std::filesystem::path> group, ToolExit exited) {
  // The tool is open while its scope has processes: a launcher that starts the real program and
  // exits leaves it running there. Until systemd-run has joined the scope, the pid says.
  bool reaped = false;
  bool program_seen = false;
  const std::string program = strings::ToLower(exited.program);
  const auto call_exited = [&] {
    if (exited.call && !stopping_.load(std::memory_order_relaxed))
      std::exchange(exited.call, nullptr)();
  };
  while (!stopping_.load(std::memory_order_relaxed)) {
    if (!group) {
      if (const auto of = cgroup::Of(pid); of && of->filename() == unit) group = of;
    }
    if (!reaped) {
      int status = 0;
      const pid_t waited = ::waitpid(pid, &status, WNOHANG);
      reaped = waited == pid || (waited < 0 && errno != EINTR);
      if (reaped) call_exited();
    }
    if (exited.call && !program.empty() && group) {
      const bool running = std::ranges::any_of(
          cgroup::Pids(*group), [&](pid_t member) { return ProgramName(member) == program; });
      if (running) program_seen = true;
      if (program_seen && !running) call_exited();
    }
    // Reaped too when the scope empties: the tool's own pid can outlast it as a zombie.
    if (reaped && (!group || !cgroup::Populated(*group))) break;
    if (PollWaitStopping()) break;
  }
  if (stopping_.load(std::memory_order_relaxed)) return;
  {
    std::lock_guard lock(mutex_);
    tools_.erase(unit);
  }
  PublishTools(game_id);
}

void ProcessSupervisor::PublishTools(const std::string& game_id) {
  if (const auto game = games_.Find(game_id)) events_.Publish("game.updated", model::ToJson(*game));
}

std::vector<ProcessSupervisor::Tool> ProcessSupervisor::Tools(const std::string& game_id) const {
  std::lock_guard lock(mutex_);
  std::vector<Tool> tools;
  for (const auto& [unit, entry] : tools_) {
    if (entry.first == game_id) tools.push_back(entry.second);
  }
  return tools;
}

bool ProcessSupervisor::StopTools(const std::string& game_id) {
  // Each by its own name: another mirad may have tools of a game with this id.
  std::vector<std::string> units;
  {
    std::lock_guard lock(mutex_);
    for (const auto& [unit, entry] : tools_)
      if (entry.first == game_id) units.push_back(unit);
  }
  for (const std::string& unit : units) StopUnits(unit);
  return !units.empty();
}

bool ProcessSupervisor::IsRunning(const std::string& game_id) const {
  std::lock_guard lock(mutex_);
  return running_.contains(game_id);
}

bool ProcessSupervisor::AnyRunning() const {
  std::lock_guard lock(mutex_);
  return !running_.empty();
}

std::vector<std::string> ProcessSupervisor::RunningIds() const {
  std::lock_guard lock(mutex_);
  std::vector<std::string> ids;
  for (const auto& [id, pid] : running_) ids.push_back(id);
  return ids;
}

std::string ProcessSupervisor::SharedUnit(const std::string& name) const {
  return std::format("mira-{}-{}.scope", strings::Slugify(name),
                     strings::StableHash(games_.File().parent_path().string()).substr(0, 12));
}

Result<void> ProcessSupervisor::StartShared(const std::string& name, Command command,
                                            int output_fd) {
  const std::string unit = SharedUnit(name);
  Command active;
  active.argv = {"systemctl", "--user", "is-active", "--quiet", unit};
  if (const auto ran = runner::RunAndWait(active); ran && ran->exit_code == 0) return {};
  command.argv.insert(command.argv.begin(),
                      {"systemd-run", "--user", "--scope", "--quiet", "--collect", "--unit", unit,
                       "--description", "Mira: " + name, "--"});
  return runner::SpawnReaped(command, output_fd);
}

void ProcessSupervisor::StopShared(const std::string& name) {
  // Waits, so a game started right after doesn't find it still stopping.
  Command command;
  command.argv = {"systemctl", "--user", "stop", SharedUnit(name)};
  command.timeout_s = 15;
  if (const auto ran = runner::RunAndWait(command); !ran)
    log::Warn("couldn't stop {}: {}", name, ran.error().message);
}

// mira-run waits for its game's group to empty, so one left populated means mira-run was killed:
// the game goes with it rather than running on untracked.
static void EndOrphanedGame(const std::string& game_id,
                            const std::optional<std::filesystem::path>& group) {
  if (!group || !cgroup::Populated(*group)) return;
  log::Warn("mira-run for {} ended while its game ran; ending the game", game_id);
  cgroup::Kill(*group);
}

// Stop()'s SIGKILL escalation, for WatchWrapped and WatchReconciledLive: a game that
// ignored SIGTERM past its deadline gets SIGKILL to its whole cgroup.
void ProcessSupervisor::KillIfOverdue(const std::string& game_id, pid_t wrapper_pid) {
  {
    std::lock_guard lock(mutex_);
    const auto deadline = kill_deadlines_.find(game_id);
    if (deadline == kill_deadlines_.end() || model::NowSeconds() < deadline->second) return;
    kill_deadlines_.erase(deadline);
  }
  log::Warn("{} ignored SIGTERM; sending SIGKILL", game_id);
  for (const std::filesystem::path& scope : FlatpakScopesUnder(wrapper_pid)) cgroup::Kill(scope);
  if (const auto group = WrappedGroup(wrapper_pid)) cgroup::Kill(*group);
}

void ProcessSupervisor::WatchWrapped(std::string game_id, pid_t wrapper_pid,
                                     std::int64_t started_at) {
  // WNOHANG, not a blocking wait: no playtime checkpointing needed (the
  // session record already survives mirad dying), but Stop()'s SIGKILL
  // escalation via kill_deadlines_ still needs servicing, which a blocking
  // waitpid() would never notice. On shutdown this returns at once: mira-run
  // outlives mirad and its session record is picked up by Reconcile() on the
  // next start.
  // Found while mira-run is alive (it makes the group just after starting): once it's gone its
  // pid no longer leads to the group.
  std::optional<std::filesystem::path> group;
  int status = 0;
  ExitWait wait(*this, game_id, wrapper_pid);
  while (!stopping_.load(std::memory_order_relaxed)) {
    if (!group) group = WrappedGroup(wrapper_pid);
    const pid_t waited = ::waitpid(wrapper_pid, &status, WNOHANG);
    if (waited == wrapper_pid) break;
    if (waited < 0 && errno != EINTR) break;  // wrapper_pid vanished; treat as exited

    KillIfOverdue(game_id, wrapper_pid);
    bool exited = false;  // waitpid above says so
    if (wait.Wait(!group, exited)) break;
  }
  if (stopping_.load(std::memory_order_relaxed)) return;  // daemon going away
  EndOrphanedGame(game_id, group);

  auto record = ReadSessionRecord(games_.File(), game_id, started_at);
  const bool requested_stop = Forget(game_id);
  if (!record) {
    // mira-run vanished without writing a record (killed before it could
    // fork, or before its first write) -- writes are temp-file-then-rename,
    // so a reader never sees a partial file.
    log::Warn("mira-run for {} exited with no session record ({})", game_id,
              record.error().message);
    EndUnrecorded(game_id, "The game ended before Mira could record it.");
    return;
  }
  CloseOutUnfinished(*record);
  FinalizeWrappedSession(game_id, *record, requested_stop);
}

bool ProcessSupervisor::Forget(const std::string& game_id) {
  bool requested_stop = false;
  std::int64_t tag = 0;
  {
    std::lock_guard lock(mutex_);
    if (const auto it = launch_tag_.find(game_id); it != launch_tag_.end()) {
      tag = it->second;
      launch_tag_.erase(it);
    }
    running_.erase(game_id);
    exiting_[game_id] = model::NowSeconds() + 30;  // ended by RunExitHook; this is a backstop
    external_.erase(game_id);
    stop_pending_.erase(game_id);
    kill_deadlines_.erase(game_id);
    requested_stop = stop_requested_.erase(game_id) > 0;
  }
  StopUnits(CompanionPrefix(game_id, tag) + "*");
  return requested_stop;
}

// Shared by WatchWrapped and Reconcile/WatchReconciledLive: classify the
// record, update the store (which marks it counted), publish the event.
void ProcessSupervisor::FinalizeWrappedSession(const std::string& game_id,
                                               const proc::SessionRecord& record,
                                               bool requested_stop) {
  const ExitInfo info{.exit_code = record.exit_code,
                      .signal = record.signal,
                      .requested_stop = requested_stop,
                      .launch_error = record.launch_error,
                      .played_seconds = record.duration_seconds,
                      .log_tail = ReadLogTail(GameLogPath(games_.Dir(), game_id))};
  // A record with no exit info at all (mira-run itself SIGKILLed before
  // finishing) is left un-crashed rather than guessed at.
  const ExitOutcome outcome =
      record.incomplete
          ? ExitOutcome{.crashed = false,
                        .code = {},
                        .error = "Mira restarted during this session, so how it ended is unknown"}
          : ClassifyExit(info);

  const store::PlaySession session{.game_id = game_id,
                                   .started_at = record.started_at,
                                   .ended_at = record.ended_at,
                                   .duration_seconds = record.duration_seconds,
                                   .exit_code = record.exit_code,
                                   .signal = record.signal,
                                   .incomplete = record.incomplete};
  auto updated = games_.FinishSession(session, [&](model::Game& game) {
    // Counted once, even for a record that comes back uncounted after a crash.
    if (record.started_at > game.last_session_at) {
      game.play_seconds += record.duration_seconds;
      game.last_session_at = record.started_at;
    }
    game.last_error = outcome.error;
  });
  if (!updated) {
    log::Error("failed to record playtime for {}: {}", game_id, updated.error().message);
  }

  if (outcome.crashed) {
    log::Warn("{}: {}", game_id, outcome.error);
  } else {
    log::Info("{} exited (code {}, signal {}) after {}s", game_id, info.exit_code, info.signal,
              info.played_seconds);
  }

  json event = updated ? model::ToJson(*updated) : json{{"id", game_id}};
  AddExit(event, outcome, info, game_id, updated && updated->platform == model::Platform::Windows);
  events_.Publish("game.state", std::move(event));
  RunExitHook(game_id);
}

void ProcessSupervisor::WatchReconciledLive(std::string game_id, pid_t wrapper_pid,
                                            std::int64_t started_at) {
  std::optional<std::filesystem::path> group;
  // Not this mirad's child, so waitpid() can't work: its pidfd says when it exits, and without
  // one liveness is polled.
  ExitWait wait(*this, game_id, wrapper_pid);
  bool exited = false;
  while (!stopping_.load(std::memory_order_relaxed) && !exited && IsMiraRun(wrapper_pid)) {
    if (!group) group = WrappedGroup(wrapper_pid);
    KillIfOverdue(game_id, wrapper_pid);
    if (wait.Wait(!group, exited)) break;
  }
  if (stopping_.load(std::memory_order_relaxed)) return;  // daemon going away
  EndOrphanedGame(game_id, group);

  auto record = ReadSessionRecord(games_.File(), game_id, started_at);
  const bool requested_stop = Forget(game_id);
  if (!record) {
    log::Warn("re-adopted mira-run for {} exited with no readable session record ({})", game_id,
              record.error().message);
    EndUnrecorded(game_id, "The game ended before Mira could record it.");
    return;
  }
  CloseOutUnfinished(*record);
  FinalizeWrappedSession(game_id, *record, requested_stop);
}

void ProcessSupervisor::Reconcile() {
  for (proc::SessionRecord& record : UncountedSessions(games_.File())) {
    if (record.finished) {
      // mira-run had already finished and written the final record, but
      // the mirad that was supposed to notice and count it died first.
      StopUnits(CompanionPrefix(record.game_id, record.started_at) + "*");
      FinalizeWrappedSession(record.game_id, record, /*requested_stop=*/false);
      continue;
    }

    // A mira-run starts before its session does, so one started later is another game's with a
    // reused pid.
    const bool wrapper_alive =
        IsMiraRun(record.wrapper_pid) && StartedAt(record.wrapper_pid) <= record.started_at + 1;
    if (wrapper_alive) {
      log::Info("re-adopting live session for {} (mira-run pid {})", record.game_id,
                record.wrapper_pid);
      std::lock_guard lock(mutex_);
      running_[record.game_id] = record.wrapper_pid;
      launch_tag_[record.game_id] = record.started_at;
      AdoptWatcher(record.game_id, [this, id = record.game_id, wrapper_pid = record.wrapper_pid,
                                    started_at = record.started_at] {
        WatchReconciledLive(id, wrapper_pid, started_at);
      });
    } else {
      log::Warn(
          "session for {} was left behind by a mira-run (pid {}) that's no longer running; closing "
          "it out "
          "as incomplete",
          record.game_id, record.wrapper_pid);
      record.incomplete = true;
      CloseOutUnfinished(record);
      StopUnits(CompanionPrefix(record.game_id, record.started_at) + "*");
      FinalizeWrappedSession(record.game_id, record, /*requested_stop=*/false);
    }
  }
}

Result<void> ProcessSupervisor::TrackSteamLaunch(const model::Game& game, const std::string& appid,
                                                 std::string post_script,
                                                 std::int64_t post_timeout_s,
                                                 std::function<void()> on_undetected) {
  // Steam has real startup latency (client wakeup, update checks, Proton's
  // own prefix work) before the game process exists at all.
  ExternalMatch match;
  match.appid = appid;
  match.detect_timeout_s = 600;  // a Steam update or sign-in can hold the game back for minutes
  match.post_timeout_s = post_timeout_s;
  match.on_undetected = std::move(on_undetected);
  return TrackExternal(game, std::move(match), std::move(post_script));
}

Result<void> ProcessSupervisor::TrackLauncherLaunch(const model::Game& game,
                                                    const std::string& win_dir,
                                                    std::int64_t detect_timeout_s,
                                                    std::string post_script,
                                                    std::int64_t post_timeout_s) {
  ExternalMatch match;
  match.data_dir = game.data_dir;
  match.win_dir = win_dir;
  match.detect_timeout_s = detect_timeout_s;
  match.post_timeout_s = post_timeout_s;
  return TrackExternal(game, std::move(match), std::move(post_script));
}

Result<void> ProcessSupervisor::TrackExternal(const model::Game& game, ExternalMatch match,
                                              std::string post_script) {
  {
    std::lock_guard lock(mutex_);
    if (running_.contains(game.id)) {
      return Err(codes::kAlreadyRunning, std::format("\"{}\" is already running", game.id));
    }
    // Reserved immediately, before detection even starts, for the same
    // reason LaunchWrapped() reserves it before its process even exists yet:
    // without this, firing /launch twice in quick succession for the same
    // game starts two independent detection watchers that could both
    // eventually find the same real process. 0 is never a real pid (see
    // Stop()'s guard below) so it's unambiguous as "not confirmed yet".
    running_[game.id] = 0;
    launch_tag_[game.id] = model::NowSeconds();
    external_[game.id] = match;  // for Stop()/WatchExternal()'s kill escalation
    AdoptWatcher(game.id,
                 [this, id = game.id, match = std::move(match), requested_at = model::NowSeconds(),
                  post_script = std::move(post_script)] {
                   WatchExternal(id, match, requested_at, post_script);
                 });
  }
  return {};
}

void ProcessSupervisor::WatchExternal(std::string game_id, ExternalMatch match,
                                      std::int64_t requested_at, std::string post_script) {
  std::set<pid_t> matched;
  std::int64_t started_at = 0;
  ProcessIndex index;  // after the first refresh, each tick only lists /proc

  // Detection phase: wait for the launch to actually produce a process.
  while (!stopping_.load(std::memory_order_relaxed) && matched.empty()) {
    index.Refresh();
    matched = MatchExternal(index, match);
    if (!matched.empty()) break;
    if (model::NowSeconds() - requested_at >= match.detect_timeout_s) {
      log::Warn("never detected a process for {} after {}s -- giving up", game_id,
                match.detect_timeout_s);
      Forget(game_id);
      EndUnrecorded(game_id, "Mira never saw the game start, so its play time isn't counted.");
      if (match.on_undetected) match.on_undetected();
      RunScript(post_script, game_id, match.post_timeout_s);
      return;
    }
    if (PollWaitStopping()) break;
  }
  if (stopping_.load(std::memory_order_relaxed)) return;  // daemon going away

  // The game's real start: one already running when found (mirad restarted) counts from then.
  started_at = model::NowSeconds();
  for (pid_t pid : matched) {
    if (const std::int64_t began = StartedAt(pid); began > 0)
      started_at = std::min(started_at, began);
  }
  // Suspend isn't played time: measure from a monotonic start, as mira-run does.
  const auto monotonic_start =
      std::chrono::steady_clock::now() - std::chrono::seconds(model::NowSeconds() - started_at);
  const auto monotonic_elapsed = [&] {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() -
                                                            monotonic_start)
        .count();
  };
  {
    std::lock_guard lock(mutex_);
    running_[game_id] = *matched.begin();
  }
  auto stamped =
      games_.Update(game_id, [&](model::Game& stored) { stored.last_played_at = started_at; });
  if (!stamped)
    log::Error("failed to record launch time for {}: {}", game_id, stamped.error().message);
  log::Info("detected {} running ({} process(es))", game_id, matched.size());
  bool stop_now = false;
  {
    std::lock_guard lock(mutex_);
    stop_now = stop_pending_.erase(game_id) > 0;
  }
  json running_event = stamped ? model::ToJson(*stamped) : json{{"id", game_id}};
  running_event["state"] = "running";
  events_.Publish("game.state", std::move(running_event));
  if (stop_now) {
    log::Info("stopping {}, as asked before it was found", game_id);
    if (auto stopped = Stop(game_id); !stopped)
      log::Warn("couldn't stop {}: {}", game_id, stopped.error().message);
  }

  // Liveness phase: re-match every tick rather than just poll the pids
  // already found, since the process tree can reshape early on.
  std::int64_t credited = 0;
  while (!stopping_.load(std::memory_order_relaxed)) {
    index.Refresh();
    const std::set<pid_t> current = MatchExternal(index, match);
    if (current.empty() && !AnyAlive(matched)) break;
    if (!current.empty()) {
      matched = current;
      // Stop signals running_'s pid: keep it one that's still the game's, not a reused number.
      std::lock_guard lock(mutex_);
      if (const auto it = running_.find(game_id);
          it != running_.end() && !matched.contains(it->second))
        it->second = *matched.begin();
    }

    // SIGKILL escalation, as KillIfOverdue does for a mira-run game: without it a Steam
    // game that ignored Stop's SIGTERM kept running with mirad unable to tell.
    bool overdue = false;
    {
      std::lock_guard lock(mutex_);
      const auto deadline = kill_deadlines_.find(game_id);
      overdue = deadline != kill_deadlines_.end() && model::NowSeconds() >= deadline->second;
      if (overdue) kill_deadlines_.erase(deadline);
    }
    if (overdue) {
      log::Warn("{} (launched externally) ignored SIGTERM; sending SIGKILL", game_id);
      for (pid_t found : FindExternal(match)) ::kill(found, SIGKILL);
    }

    const std::int64_t elapsed = monotonic_elapsed();
    if (elapsed - credited >= kCheckpointSeconds) {
      const std::int64_t delta = elapsed - credited;
      auto checkpoint =
          games_.Update(game_id, [&](model::Game& game) { game.play_seconds += delta; });
      if (checkpoint) credited = elapsed;
    }
    if (PollWaitStopping()) break;
  }
  if (stopping_.load(std::memory_order_relaxed)) return;  // daemon going away

  const std::int64_t played = std::max<std::int64_t>(monotonic_elapsed(), 0);

  Forget(game_id);

  // No real exit code/signal available for a process Mira didn't spawn, so
  // no crash detection here -- Steam's own client already shows that;
  // last_error is left alone rather than guessed at.
  auto updated =
      games_.Update(game_id, [&](model::Game& game) { game.play_seconds += played - credited; });
  if (!updated)
    log::Error("failed to record playtime for {}: {}", game_id, updated.error().message);

  log::Info("{} (launched externally) exited after {}s", game_id, played);
  // The full updated record rides along so a listener can patch its one row instead of relisting.
  json event = updated ? model::ToJson(*updated) : json{{"id", game_id}};
  event["state"] = "exited";
  event["played_seconds"] = played;
  events_.Publish("game.state", std::move(event));

  RunScript(post_script, game_id, match.post_timeout_s);
  RunExitHook(game_id);
}

// Clients still show it running until told it ended.
void ProcessSupervisor::EndUnrecorded(const std::string& game_id, const std::string& error) {
  json event = {{"id", game_id}};
  if (const auto game = games_.Find(game_id)) event = model::ToJson(*game);
  event["state"] = "exited";
  event["error"] = error;
  events_.Publish("game.state", std::move(event));
  RunExitHook(game_id);
}

}  // namespace mira::proc
