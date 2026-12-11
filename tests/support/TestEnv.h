#pragma once

#include <sys/types.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "api/EventBus.h"
#include "config/Config.h"
#include "core/Command.h"
#include "net/Http.h"
#include "store/GameStore.h"

// Shared test setup. New tests should start from TestEnv rather than
// building their own config and store.
namespace mira::test {

// $TMPDIR/mira-tests-<pid>, where every test's files go, so two runs at once don't share them.
// main() points HOME and the XDG folders inside it, and removes it after a passing run.
const std::filesystem::path& TestsRoot();

// A fresh, empty directory under TestsRoot().
std::filesystem::path TempDir(std::string_view name);

// Whether this machine has `what` a test needs. Without it the test is reported as skipped, or
// fails where MIRA_TESTS_REQUIRE_ALL is set (CI, which is set up to run every test).
bool Has(bool available, std::string_view what);

// Whether `systemd-run --user --scope` works here, which game launches need.
bool SystemdUserSession();

// `program` under the mira-run next to the test binary, in its own systemd scope as the launch
// routes start it, with the game's log next to `db`.
Command MiraRunCommand(const std::string& game_id, const std::filesystem::path& db,
                       const std::vector<std::string>& mira_run_args,
                       const std::vector<std::string>& program);

// A fresh directory on another disk than TestsRoot() (/dev/shm/mira-tests-<pid>/<name>), for what
// Mira does differently per disk; nullopt, reported through Has, where /dev/shm isn't one.
std::optional<std::filesystem::path> OtherDiskDir(std::string_view name);

// The per-run roots on each disk, for main() to clear.
std::vector<std::filesystem::path> TestsRoots();

// Creates `path` (and its parents) with `content`. An `executable` with no content is an ELF stub,
// so the detector takes it for a program.
void Touch(const std::filesystem::path& path, std::string_view content = "",
           bool executable = false);

// Writes the folder `from` as an ISO 9660 disc image at `iso`, as a downloaded disc would be.
void WriteIso(const std::filesystem::path& iso, const std::filesystem::path& from);

// Polls `done` until it holds or `timeout` passes: what a test waits on instead of a fixed sleep.
bool WaitUntil(const std::function<bool()>& done,
               std::chrono::milliseconds timeout = std::chrono::seconds(10));

// Keeps `config` off the network and out of the user's own folders: no
// metadata, umu or Steam Web API lookups, every folder Mira uses (library,
// prefixes, store installs, runners, menu entries, Steam, Lutris, Heroic) next to the
// settings file, and Windows games run natively instead of through the
// machine's Wine. A test of metadata turns `metadata.fetch` back on itself.
void Isolate(config::Config& config);

// Puts `dir` first on PATH for its lifetime, so stand-ins there shadow real tools.
class PathPrepend {
 public:
  explicit PathPrepend(const std::filesystem::path& dir);
  ~PathPrepend();
  PathPrepend(const PathPrepend&) = delete;
  PathPrepend& operator=(const PathPrepend&) = delete;

 private:
  std::string old_;
};

// For its lifetime, mirad's HTTP requests are answered by `answer` from their URL and never reach
// the network: a body (status 200), or nullopt for a failed request.
class FakeNet {
 public:
  explicit FakeNet(std::function<std::optional<std::string>(const std::string& url)> answer);
  ~FakeNet();
  FakeNet(const FakeNet&) = delete;
  FakeNet& operator=(const FakeNet&) = delete;
};

// Sets an environment variable (unsets it for null) for its lifetime, restoring it afterwards.
class EnvVar {
 public:
  EnvVar(const char* name, const char* value);
  ~EnvVar();
  EnvVar(const EnvVar&) = delete;
  EnvVar& operator=(const EnvVar&) = delete;

 private:
  const char* name_;
  std::optional<std::string> old_;
};

// A temp state directory with a loaded, isolated Config, GameStore and EventBus.
struct TestEnv {
  explicit TestEnv(std::string_view name);

  std::filesystem::path dir;
  config::Config config;
  store::GameStore games;
  api::EventBus events;
};

// A process named "steam" (a sleeper, run through a link named so, as `steam 600`), standing in for
// a running Steam: its pid in a steam.pid makes Steam count as running. Killed with it.
class SteamStandIn {
 public:
  explicit SteamStandIn(const std::filesystem::path& dir);
  ~SteamStandIn();
  SteamStandIn(const SteamStandIn&) = delete;
  SteamStandIn& operator=(const SteamStandIn&) = delete;
  pid_t pid() const { return pid_; }

 private:
  pid_t pid_ = -1;
};

}  // namespace mira::test
