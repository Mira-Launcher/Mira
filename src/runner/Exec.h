#pragma once

#include <sys/types.h>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Command.h"
#include "core/Result.h"

namespace mira::runner {

struct ExecResult {
  int exit_code = -1;
  std::string output;  // combined stdout+stderr
};

// Blocking: runs `command`, waits for it to exit. Provisioning only: an
// actual game launch is supervised, not blocked on (see
// proc::ProcessSupervisor).
// Sees a command's output as it arrives, in chunks that needn't end on a line.
using OutputFn = std::function<void(std::string_view chunk)>;

Result<ExecResult> RunAndWait(const Command& command, const OutputFn& on_output = {});

// While alive, what this thread starts runs with umask `mask`, leaving mirad's own as it is.
class ChildUmask {
 public:
  explicit ChildUmask(int mask);
  ~ChildUmask();
  ChildUmask(const ChildUmask&) = delete;
  ChildUmask& operator=(const ChildUmask&) = delete;

 private:
  int before_;
};

// An environment variable from mirad's environment or else the desktop session's.
std::optional<std::string> SessionVar(const std::string& name);

// The Wayland display of the desktop session, from mirad's environment or the session's; nullopt
// off Wayland.
std::optional<std::string> WaylandDisplay();

// Starts `command` and returns its pid immediately, without waiting. For
// launching a game: unlike provisioning, the caller must not block, and the
// child's output is left on the daemon's own stdout/stderr rather than
// captured, so it lands in journalctl next to everything else.
// `path --version`, trimmed; "" when it fails. Cached by resolved path and
// mtime, since tool status and every store call ask for it.
std::string ToolVersion(const std::string& path);

// One `name = "value"` line of a curl config file (curl -K).
std::string CurlConfigLine(std::string_view name, std::string_view value);

// Runs curl with `args`, passing `secret_config` (curl -K lines) through a
// private temp file so keys and tokens stay off the process list.
Result<ExecResult> RunCurlWithSecrets(const std::vector<std::string>& args,
                                      std::string_view secret_config);

// `output_fd` (if not -1) becomes the child's stdout and stderr.
Result<pid_t> SpawnDetached(const Command& command, int output_fd = -1);
// SpawnDetached for a child nobody tracks: a thread reaps it, so it never stays a zombie.
Result<void> SpawnReaped(const Command& command, int output_fd = -1);

// Like SpawnDetached, but the child's file descriptor 3 is connected to a
// pipe whose read end is returned via `status_read_fd`, for spawning
// mira-run with a --status-fd 3 it can report "ready" or "pre_launch
// failed" on, without mirad blocking on the whole process the way
// RunAndWait does. The caller owns the returned fd and must close it.
Result<pid_t> SpawnDetachedWithStatus(const Command& command, int& status_read_fd);

// Whether tar rather than 7-Zip opens `archive`, by its name.
bool IsTarball(const std::filesystem::path& archive);

// Extracts `archive` into `out_dir`: tarballs with tar, which keeps symlinks
// and permissions, and everything else (zip, rar, 7z, split volumes) with
// 7-Zip.
// `password` opens an encrypted archive; a tarball has none.
Result<void> Extract(const std::filesystem::path& archive, const std::filesystem::path& out_dir,
                     const std::string& password = {},
                     const std::function<void(int percent)>& on_progress = {});
// The 7-Zip on PATH, if any.
std::optional<std::string> SevenZip();

// Absolute path to `name` if it's on $PATH, else nullopt. Used to check a
// runner's actual dependency (umu-run, wine) is installed, rather than
// discovering it "available" and only finding out it isn't when exec fails.
std::optional<std::string> FindOnPath(std::string_view name);

// Resolves `name` next to `own_binary_dir` first (an install where every
// Mira binary sits in one directory -- an AppImage, a dev build), else falls
// back to $PATH. A pure function so it's testable without touching
// /proc/self/exe -- the caller resolves its own directory and passes it in,
// same split as frontend/app/DaemonSupervisor.cpp's ResolveMiradPath.
std::optional<std::string> ResolveSiblingBinary(const std::filesystem::path& own_binary_dir,
                                                std::string_view name);

// The running binary's directory, from /proc/self/exe; empty on failure, which
// ResolveSiblingBinary takes as "look on PATH".
std::filesystem::path OwnBinaryDir();

}  // namespace mira::runner
