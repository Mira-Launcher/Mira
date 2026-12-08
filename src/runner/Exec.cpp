#include "runner/Exec.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "core/Lane.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "system/Packages.h"

extern char** environ;

namespace mira::runner {

std::optional<std::string> FindOnPath(std::string_view name) {
  const char* path_env = std::getenv("PATH");
  if (path_env == nullptr) return std::nullopt;

  for (const std::string& dir : strings::Split(path_env, ':')) {
    if (dir.empty()) continue;
    const std::filesystem::path candidate = std::filesystem::path(dir) / name;
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec) && access(candidate.c_str(), X_OK) == 0) {
      return candidate.string();
    }
  }
  return std::nullopt;
}

std::optional<std::string> ResolveSiblingBinary(const std::filesystem::path& own_binary_dir,
                                                std::string_view name) {
  if (!own_binary_dir.empty()) {
    const std::filesystem::path candidate = own_binary_dir / name;
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec)) return candidate.string();
  }
  return FindOnPath(name);
}

std::filesystem::path OwnBinaryDir() {
  std::error_code ec;
  const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  return ec ? std::filesystem::path() : exe.parent_path();
}

namespace {

// mirad blocks SIGINT/SIGTERM on every thread (see mirad_main.cpp), and a
// child inherits the forking thread's mask across exec. Unblocked in the
// child so a game can be stopped with SIGTERM. Caught signals go back to
// their defaults first, as exec would: a child stopped before its exec
// otherwise runs the parent's handlers (a test binary's crash report).
// Async-signal-safe.
void UnblockSignals() {
  for (int sig = 1; sig < NSIG; ++sig) {
    struct sigaction current{};
    if (sigaction(sig, nullptr, &current) != 0) continue;
    if (current.sa_handler == SIG_DFL || current.sa_handler == SIG_IGN) continue;
    struct sigaction reset{};
    reset.sa_handler = SIG_DFL;
    sigaction(sig, &reset, nullptr);
  }
  sigset_t none;
  sigemptyset(&none);
  sigprocmask(SIG_SETMASK, &none, nullptr);
}

// The user manager's display variables, read at most once a minute: mirad can start before the
// desktop session gives systemd its display, and keeps the environment it started with.
std::vector<std::string> UserSessionEnv() {
  static std::mutex mutex;
  static std::vector<std::string> cached;
  static std::chrono::steady_clock::time_point read_at;
  const auto now = std::chrono::steady_clock::now();
  {
    const std::lock_guard lock(mutex);
    if (read_at != std::chrono::steady_clock::time_point() &&
        now - read_at < std::chrono::minutes(1))
      return cached;
  }
  // Running systemctl asks for the session's display again: this read is the answer there.
  static thread_local bool reading = false;
  if (reading) return {};
  reading = true;
  struct Done {
    ~Done() { reading = false; }
  } done;
  // Outside the lock: a hung user bus holds up this launch, not every other one.
  std::vector<std::string> found;
  Command command;
  command.argv = {"systemctl", "--user", "show-environment"};
  command.timeout_s = 10;
  const Result<ExecResult> shown = RunAndWait(command);
  if (!shown || shown->exit_code != 0) return found;  // not kept, so the next launch asks again
  for (const std::string& entry : strings::Split(shown->output, '\n')) {
    for (const char* key : {"DISPLAY=", "WAYLAND_DISPLAY=", "XAUTHORITY=", "XDG_SESSION_TYPE=",
                            "XDG_CURRENT_DESKTOP="}) {
      if (entry.starts_with(key)) found.push_back(entry);
    }
  }
  const std::lock_guard lock(mutex);
  cached = found;
  read_at = now;
  return found;
}

// The session's display for children when mirad started without one.
std::vector<std::string> SessionEnv() {
  if (std::getenv("DISPLAY") != nullptr || std::getenv("WAYLAND_DISPLAY") != nullptr) return {};
  std::vector<std::string> missing;
  for (std::string& entry : UserSessionEnv()) {
    const auto split = strings::SplitOnce(entry, '=');
    if (split && std::getenv(std::string(split->first).c_str()) == nullptr)
      missing.push_back(std::move(entry));
  }
  return missing;
}

// Inherited from whatever started Mira and not meant for what it starts: KWin's activation
// token would file a game's window under Mira, and the AppImage's own variables describe Mira.
constexpr std::array<std::string_view, 6> kNotPassedOn = {
    "XDG_ACTIVATION_TOKEN", "DESKTOP_STARTUP_ID", "APPIMAGE", "APPDIR", "ARGV0", "OWD"};

// Command.env is an overlay on the daemon's own environment, not a
// replacement, so merge them for the child process. Each key appears once:
// getenv() takes the first, which would let the daemon's value win.
std::vector<std::string> MergedEnv(const Command& command) {
  std::vector<std::string> merged;
  const auto inherited = [&](std::string entry) {
    const auto split = strings::SplitOnce(entry, '=');
    const std::string_view key = split ? split->first : std::string_view(entry);
    if (std::ranges::contains(kNotPassedOn, key) || command.env.contains(std::string(key))) return;
    if (std::ranges::any_of(command.unset_prefixes,
                            [&](const std::string& prefix) { return key.starts_with(prefix); }))
      return;
    merged.push_back(std::move(entry));
  };
  for (char** e = environ; *e != nullptr; ++e) inherited(*e);
  for (std::string& entry : SessionEnv()) inherited(std::move(entry));
  for (const auto& [key, value] : command.env) merged.push_back(key + "=" + value);
  return merged;
}

// Everything the child needs is built *before* fork(). mirad forks from
// threads (the scan thread, httplib workers) while others run, and only
// async-signal-safe calls are legal in the child: a malloc there deadlocks
// forever if another thread happened to hold the arena lock at fork time, and
// the parent then blocks too, waiting for an EOF the wedged child never sends.
thread_local int child_umask = -1;  // ChildUmask's, for what this thread starts

struct PreparedCommand {
  int child_umask = -1;
  std::vector<std::string> env_strings;
  std::vector<char*> argv;
  std::vector<char*> envp;
  std::string cwd;
  std::string exec_path;  // argv[0], or where the command's own PATH finds it
};

PreparedCommand Prepare(const Command& command) {
  PreparedCommand prepared;
  prepared.child_umask = child_umask;
  prepared.env_strings = MergedEnv(command);
  prepared.argv.reserve(command.argv.size() + 1);
  for (const std::string& arg : command.argv) {
    prepared.argv.push_back(const_cast<char*>(arg.c_str()));
  }
  prepared.argv.push_back(nullptr);
  prepared.envp.reserve(prepared.env_strings.size() + 1);
  for (const std::string& entry : prepared.env_strings) {
    prepared.envp.push_back(const_cast<char*>(entry.c_str()));
  }
  prepared.envp.push_back(nullptr);
  prepared.cwd = command.cwd.string();
  prepared.exec_path = command.argv[0];
  // execvpe searches the calling process's PATH, not the one in envp.
  if (!command.argv[0].empty() && command.argv[0].find('/') == std::string::npos) {
    for (const std::string& entry : prepared.env_strings) {
      if (!entry.starts_with("PATH=")) continue;
      for (const std::string& dir : strings::Split(entry.substr(5), ':')) {
        const std::filesystem::path candidate = std::filesystem::path(dir) / command.argv[0];
        std::error_code ec;
        if (!dir.empty() && std::filesystem::is_regular_file(candidate, ec) &&
            access(candidate.c_str(), X_OK) == 0) {
          prepared.exec_path = candidate.string();
          break;
        }
      }
    }
  }
  return prepared;
}

// O_CLOEXEC pipe, then fork. Overlapping spawns would otherwise leak each
// other's write ends and hold readers open until the other child exits.
Result<pid_t> ForkWithPipe(int pipe_fds[2]) {
  if (pipe2(pipe_fds, O_CLOEXEC) != 0) return Err("exec_pipe_failed", std::strerror(errno));
  // The child starts with every signal blocked until UnblockSignals has reset the handlers: the
  // parent puts it in its own group at once, so a group signal can arrive before that.
  sigset_t all;
  sigset_t previous;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &previous);
  const pid_t pid = fork();
  if (pid != 0) pthread_sigmask(SIG_SETMASK, &previous, nullptr);
  if (pid < 0) {
    const std::string message = std::strerror(errno);
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    return Err("exec_fork_failed", message);
  }
  return pid;
}

}  // namespace

std::optional<std::string> SessionVar(const std::string& name) {
  if (const char* value = std::getenv(name.c_str())) return value;
  const std::string prefix = name + "=";
  for (const std::string& entry : UserSessionEnv()) {
    if (entry.starts_with(prefix)) return entry.substr(prefix.size());
  }
  return std::nullopt;
}

std::optional<std::string> WaylandDisplay() {
  return SessionVar("WAYLAND_DISPLAY");
}

Result<pid_t> SpawnDetached(const Command& command, int output_fd) {
  if (command.argv.empty()) return Err("exec_empty_argv", "no command to run");
  PreparedCommand prepared = Prepare(command);

  // The child reports a failed chdir or exec here; a successful exec closes it (O_CLOEXEC)
  // unwritten.
  int report[2];
  const Result<pid_t> forked = ForkWithPipe(report);
  if (!forked) return forked;
  const pid_t pid = *forked;
  if (pid == 0) {
    // Child: async-signal-safe calls only.
    // Its own process group, so stopping the game can signal the whole tree:
    // a real launch is umu -> proton -> wine -> game.exe, and signalling just
    // the direct child leaves the actual game running.
    close(report[0]);
    setpgid(0, 0);
    UnblockSignals();
    // Never mirad's own stdin/stdout/stderr: the process that started mirad may be gone, leaving
    // pipes nobody reads, and a program that writes to one (umu-run's first log line) dies on the
    // spot.
    const int null_fd = open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
      dup2(null_fd, 0);
      if (output_fd < 0) {
        dup2(null_fd, 1);
        dup2(null_fd, 2);
      }
      if (null_fd > 2) close(null_fd);
    }
    if (output_fd >= 0) {
      dup2(output_fd, 1);
      dup2(output_fd, 2);
    }
    int failure[2] = {0, 0};  // {stage (1 chdir, 2 exec), errno}
    if (prepared.child_umask >= 0) ::umask(static_cast<mode_t>(prepared.child_umask));
    if (!prepared.cwd.empty() && chdir(prepared.cwd.c_str()) != 0) {
      failure[0] = 1;
    } else {
      execvpe(prepared.exec_path.c_str(), prepared.argv.data(), prepared.envp.data());
      failure[0] = 2;
    }
    failure[1] = errno;
    [[maybe_unused]] const ssize_t written = write(report[1], failure, sizeof(failure));
    _exit(127);
  }

  close(report[1]);
  int failure[2] = {0, 0};
  ssize_t got;
  do {
    got = read(report[0], failure, sizeof(failure));
  } while (got < 0 && errno == EINTR);
  close(report[0]);
  if (got != static_cast<ssize_t>(sizeof(failure))) return pid;

  ::waitpid(pid, nullptr, 0);
  if (failure[0] == 1) {
    return Err("exec_failed", std::format("couldn't open the folder \"{}\": {}", prepared.cwd,
                                          std::strerror(failure[1])));
  }
  return Err("exec_failed", std::format("couldn't start \"{}\": {}", command.argv.front(),
                                        std::strerror(failure[1])));
}

Result<void> SpawnReaped(const Command& command, int output_fd) {
  auto pid = SpawnDetached(command, output_fd);
  if (!pid) return std::unexpected(pid.error());
  std::thread([pid = *pid] { ::waitpid(pid, nullptr, 0); }).detach();
  return {};
}

Result<pid_t> SpawnDetachedWithStatus(const Command& command, int& status_read_fd) {
  if (command.argv.empty()) return Err("exec_empty_argv", "no command to run");
  PreparedCommand prepared = Prepare(command);

  int pipe_fds[2];
  const Result<pid_t> forked = ForkWithPipe(pipe_fds);
  if (!forked) return forked;
  const pid_t pid = *forked;
  if (pid == 0) {
    // Child: async-signal-safe calls only. The write end is moved onto a
    // fixed, known fd (3) so the spawned process can be told about it as a
    // plain CLI flag (--status-fd 3) rather than needing to inherit an
    // unpredictable fd number.
    setpgid(0, 0);
    UnblockSignals();
    // Either end can already be 3: then dup2 replaces the read end, or keeps CLOEXEC on the write
    // end.
    if (pipe_fds[1] == 3) {
      fcntl(3, F_SETFD, 0);
    } else {
      dup2(pipe_fds[1], 3);
      close(pipe_fds[1]);
    }
    if (pipe_fds[0] != 3) close(pipe_fds[0]);
    // Never mirad's own stdio, as in SpawnDetached.
    const int null_fd = open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
      dup2(null_fd, 0);
      dup2(null_fd, 1);
      dup2(null_fd, 2);
      if (null_fd > 3) close(null_fd);
    }
    if (prepared.child_umask >= 0) ::umask(static_cast<mode_t>(prepared.child_umask));
    if (!prepared.cwd.empty() && chdir(prepared.cwd.c_str()) != 0) _exit(127);
    execvpe(prepared.exec_path.c_str(), prepared.argv.data(), prepared.envp.data());
    _exit(127);
  }
  close(pipe_fds[1]);
  status_read_fd = pipe_fds[0];
  return pid;
}

Result<ExecResult> RunAndWait(const Command& command, const OutputFn& on_output) {
  if (command.argv.empty()) return Err("exec_empty_argv", "no command to run");
  if (command.input.size() > 4096)
    return Err("exec_input_too_long", "the command's input is too long");

  // Filled before fork so the child only dup2s it.
  int input_fds[2] = {-1, -1};
  if (!command.input.empty()) {
    if (pipe2(input_fds, O_CLOEXEC) != 0) return Err("exec_pipe_failed", std::strerror(errno));
    size_t written = 0;
    while (written < command.input.size()) {
      const ssize_t n =
          write(input_fds[1], command.input.data() + written, command.input.size() - written);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) {
        const std::string message = std::strerror(errno);
        close(input_fds[0]);
        close(input_fds[1]);
        return Err("exec_pipe_failed", message);
      }
      written += static_cast<size_t>(n);
    }
    close(input_fds[1]);
  }

  const PreparedCommand prepared = Prepare(command);
  int pipe_fds[2];
  const Result<pid_t> forked = ForkWithPipe(pipe_fds);
  if (!forked) {
    if (input_fds[0] >= 0) close(input_fds[0]);
    return std::unexpected(forked.error());
  }
  const pid_t pid = *forked;

  if (pid == 0) {
    // Child: async-signal-safe calls only from here down. dup2 clears
    // O_CLOEXEC on the copies, so stdout/stderr survive exec while the
    // originals close themselves.
    UnblockSignals();
    // Its own group, so a timeout or shutdown also kills whatever it spawned.
    setpgid(0, 0);
    dup2(pipe_fds[1], STDOUT_FILENO);
    dup2(pipe_fds[1], STDERR_FILENO);
    if (input_fds[0] >= 0) {
      dup2(input_fds[0], STDIN_FILENO);
    } else if (const int null_fd = open("/dev/null", O_RDONLY); null_fd >= 0) {
      // Not mirad's terminal: a background group reading it would be stopped by SIGTTIN.
      dup2(null_fd, STDIN_FILENO);
      close(null_fd);
    }
    if (prepared.child_umask >= 0) ::umask(static_cast<mode_t>(prepared.child_umask));
    if (!prepared.cwd.empty() && chdir(prepared.cwd.c_str()) != 0) _exit(127);
    execvpe(prepared.exec_path.c_str(), prepared.argv.data(), prepared.envp.data());
    _exit(127);  // only reached if exec failed
  }

  // Parent.
  close(pipe_fds[1]);
  if (input_fds[0] >= 0) close(input_fds[0]);
  setpgid(pid, pid);
  // Readable once the child exits, so a child whose output closed first is reaped at once.
  const int exited_fd = static_cast<int>(syscall(SYS_pidfd_open, pid, 0));
  const std::stop_token stop = ThisTaskStop();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(command.timeout_s);
  bool timed_out = false;
  bool stopped = false;
  ExecResult result;
  char buffer[4096];
  int status = 0;
  bool reaped = false;
  for (;;) {
    if (stop.stop_requested()) {
      stopped = true;
      break;
    }
    long long wait_ms = 250;
    if (command.timeout_s > 0) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - std::chrono::steady_clock::now())
                            .count();
      if (left <= 0) {
        timed_out = true;
        break;
      }
      wait_ms = std::min<long long>(wait_ms, left);
    }
    pollfd ready{.fd = pipe_fds[0], .events = POLLIN, .revents = 0};
    const int polled = poll(&ready, 1, static_cast<int>(wait_ms));
    if (polled < 0 && errno != EINTR) break;
    if (polled <= 0) {
      // A quiet pipe after the child exited: whatever still holds it open (a wineserver) isn't
      // waited for.
      if (reaped) break;
      reaped = waitpid(pid, &status, WNOHANG) == pid;
      continue;
    }
    const ssize_t n = read(pipe_fds[0], buffer, sizeof(buffer));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      // Output closed but the child may live on: it's still waited for under the deadline and stop.
      if (reaped || (reaped = waitpid(pid, &status, WNOHANG) == pid)) break;
      if (exited_fd >= 0) {
        pollfd exited{.fd = exited_fd, .events = POLLIN, .revents = 0};
        poll(&exited, 1, 50);
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      continue;
    }
    result.output.append(buffer, static_cast<size_t>(n));
    if (on_output) on_output(std::string_view(buffer, static_cast<size_t>(n)));
  }
  close(pipe_fds[0]);
  if (exited_fd >= 0) close(exited_fd);
  if (timed_out || stopped) {  // the group too, even with the child itself gone
    // SIGTERM first so a store tool can save where it got to, then SIGKILL.
    kill(-pid, SIGTERM);
    for (int i = 0; i < 30 && !reaped; ++i) {
      reaped = waitpid(pid, &status, WNOHANG) == pid;
      if (!reaped) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    kill(-pid, SIGKILL);
    if (!reaped) kill(pid, SIGKILL);
  }

  if (!reaped && waitpid(pid, &status, 0) < 0) return Err("exec_wait_failed", std::strerror(errno));
  if (stopped && ThisTaskCancelled())
    return Err("cancelled", std::format("{} was cancelled", command.argv[0]));
  if (stopped)
    return Err("shutting_down",
               std::format("{} was stopped because mirad is shutting down", command.argv[0]));
  if (timed_out) {
    return Err("exec_timeout",
               std::format("{} gave no result within {}s", command.argv[0], command.timeout_s));
  }
  result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return result;
}

std::string ToolVersion(const std::string& path) {
  static std::mutex mutex;
  static std::map<std::filesystem::path, std::pair<std::filesystem::file_time_type, std::string>>
      cache;
  std::error_code ec;
  const std::filesystem::path resolved = std::filesystem::canonical(path, ec);
  const std::filesystem::file_time_type mtime =
      ec ? std::filesystem::file_time_type() : std::filesystem::last_write_time(resolved, ec);
  if (!ec) {
    const std::lock_guard lock(mutex);
    if (const auto found = cache.find(resolved);
        found != cache.end() && found->second.first == mtime) {
      return found->second.second;
    }
  }
  Command command;
  command.argv = {path, "--version"};
  command.timeout_s = 15;  // a hung tool must not block its status
  const auto result = RunAndWait(command);
  std::string version =
      result && result->exit_code == 0 ? strings::Trim(result->output) : std::string();
  // A tool that answered without a version too, so it isn't run again until it changes; a timeout
  // is asked again.
  if (!ec && result) {
    const std::lock_guard lock(mutex);
    cache[resolved] = {mtime, version};
  }
  return version;
}

std::string CurlConfigLine(std::string_view name, std::string_view value) {
  std::string line = std::string(name) + " = \"";
  for (const char c : value) {
    // A raw newline would end the line: curl reads \n and \r inside quotes as escapes.
    if (c == '\n') {
      line += "\\n";
      continue;
    }
    if (c == '\r') {
      line += "\\r";
      continue;
    }
    if (c == '\\' || c == '"') line += '\\';
    line += c;
  }
  return line + "\"\n";
}

Result<ExecResult> RunCurlWithSecrets(const std::vector<std::string>& args,
                                      std::string_view secret_config) {
  std::string path = (std::filesystem::temp_directory_path() / "mira-curl-XXXXXX").string();
  const int fd = mkostemp(path.data(), O_CLOEXEC);  // created 0600
  if (fd < 0) return Err("exec_temp_failed", std::strerror(errno));
  const bool written = write(fd, secret_config.data(), secret_config.size()) ==
                       static_cast<ssize_t>(secret_config.size());
  close(fd);
  Result<ExecResult> result = Err("exec_temp_failed", "couldn't write curl's config");
  if (written) {
    Command command;
    command.argv = {"curl", "-K", path};
    command.argv.insert(command.argv.end(), args.begin(), args.end());
    result = RunAndWait(command);
  }
  unlink(path.c_str());
  return result;
}

std::optional<std::string> SevenZip() {
  std::optional<std::string> found = FindOnPath("7z");
  return found ? found : FindOnPath("7zz");
}

bool IsTarball(const std::filesystem::path& archive) {
  const std::string name = strings::ToLower(archive.filename().string());
  return name.ends_with(".tar") || name.ends_with(".tgz") ||
         name.find(".tar.") != std::string::npos || name.find(".tar_.") != std::string::npos;
}

// innoextract, for an Inno Setup installer 7-Zip can't open, when it's installed and knows it.
std::optional<std::string> InnoExtract(const std::filesystem::path& archive) {
  if (strings::ToLower(archive.extension().string()) != ".exe") return std::nullopt;
  std::optional<std::string> tool = FindOnPath("innoextract");
  if (!tool) return std::nullopt;
  Command probe;
  probe.argv = {*tool, "--list", "--silent", archive.string()};
  const Result<ExecResult> listed = RunAndWait(probe);
  return listed && listed->exit_code == 0 ? tool : std::nullopt;
}

// An installer 7-Zip unwrapped into one Inno Setup installer (Name.exe, Name-1.bin...) that
// innoextract can open; nothing when out_dir holds anything else but hidden entries and `before`.
std::optional<std::filesystem::path> WrappedInno(const std::filesystem::path& out_dir,
                                                 const std::set<std::filesystem::path>& before) {
  std::optional<std::filesystem::path> exe;
  std::vector<std::filesystem::path> rest;
  for (const std::filesystem::path& entry : paths::ListDir(out_dir)) {
    if (entry.filename().string().starts_with(".") || before.contains(entry)) continue;
    if (strings::ToLower(entry.extension().string()) == ".exe") {
      if (exe) return std::nullopt;
      exe = entry;
    } else {
      rest.push_back(entry);
    }
  }
  if (!exe) return std::nullopt;
  const std::string stem = exe->stem().string() + "-";
  for (const std::filesystem::path& part : rest)
    if (!part.filename().string().starts_with(stem) || part.extension() != ".bin")
      return std::nullopt;
  return exe;
}

Result<void> Extract(const std::filesystem::path& archive, const std::filesystem::path& out_dir,
                     const std::string& password,
                     const std::function<void(int percent)>& on_progress) {
  const std::vector<std::filesystem::path> listed = paths::ListDir(out_dir);
  const std::set<std::filesystem::path> before(listed.begin(), listed.end());
  Command command;
  if (IsTarball(archive)) {
    command.argv = {"tar", "-xf", archive.string(), "-C", out_dir.string()};
#ifndef __APPLE__
    // GNU tar reads a colon in the name as a remote host; bsdtar doesn't, nor takes this.
    command.argv.insert(command.argv.begin() + 1, "--force-local");
#endif
  } else if (const std::optional<std::string> inno = InnoExtract(archive)) {
    // The program's own files land in out_dir/app, as the installer would put them.
    command.argv = {*inno, "--silent",       "--include",     "app",
                    "-d",  out_dir.string(), archive.string()};
  } else {
    const std::optional<std::string> seven_zip = SevenZip();
    if (!seven_zip) {
      // Its fix installs 7-Zip, as for any other tool Mira needs.
      if (auto ready = system::RequireFeature("archives", "Extracting archives"); !ready)
        return std::unexpected(ready.error());
      return Err("extractor_missing", "install 7zip to extract archives");
    }
    command.argv = {*seven_zip,
                    "x",
                    "-y",
                    "-bso0",
                    on_progress ? "-bsp1" : "-bsp0",
                    archive.string(),
                    "-o" + out_dir.string()};
    // Always given one: without it 7-Zip stops to ask, which nothing here can answer.
    command.argv.push_back("-p" + (password.empty() ? std::string("mira-no-password") : password));
  }
  // 7-Zip redraws one line: "\b\b 42% 7 - Data/level1".
  int last = -1;
  const auto watch = [&](std::string_view chunk) {
    // Its "NN%" comes before any file name, which may hold one too.
    const std::size_t sign = chunk.find('%');
    if (sign == std::string_view::npos) return;
    std::size_t start = sign;
    while (start > 0 && std::isdigit(static_cast<unsigned char>(chunk[start - 1]))) --start;
    int percent = -1;
    std::from_chars(chunk.data() + start, chunk.data() + sign, percent);
    if (percent > last && percent <= 100) on_progress(last = percent);
  };
  const Result<ExecResult> result = RunAndWait(command, on_progress ? OutputFn(watch) : OutputFn());
  if (!result) return std::unexpected(result.error());
  if (result->exit_code != 0) {
    return Err("extract_failed",
               std::format("{} exited {}: {}", command.argv[0], result->exit_code, result->output));
  }
  if (strings::ToLower(archive.extension().string()) != ".exe") return {};
  const std::optional<std::filesystem::path> inner = WrappedInno(out_dir, before);
  if (!inner || !InnoExtract(*inner)) return {};
  const std::filesystem::path wrapper = out_dir / ".wrapper";
  std::error_code ec;
  std::filesystem::create_directory(wrapper, ec);
  for (const std::filesystem::path& entry : paths::ListDir(out_dir))
    if (!entry.filename().string().starts_with(".") && !before.contains(entry))
      std::filesystem::rename(entry, wrapper / entry.filename(), ec);
  if (ec)
    return Err("io_error", std::format("couldn't unwrap {}: {}", archive.string(), ec.message()));
  Result<void> unwrapped = Extract(wrapper / inner->filename(), out_dir, password, on_progress);
  std::filesystem::remove_all(wrapper, ec);
  return unwrapped;
}

ChildUmask::ChildUmask(int mask) : before_(std::exchange(child_umask, mask)) {}

ChildUmask::~ChildUmask() {
  child_umask = before_;
}

}  // namespace mira::runner
