#include "support/TestEnv.h"

#include <doctest.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <json.hpp>
#include <ranges>
#include <thread>
#include <utility>
#include <vector>

#include "core/Command.h"
#include "runner/Exec.h"

namespace mira::test {
namespace fs = std::filesystem;

namespace {
// Removed when the test binary exits, by the process that made them: a forked child's exit
// mustn't take them from under the run.
const pid_t kTestProcess = ::getpid();
}  // namespace

// Removes `dir` when the test binary exits, but not when a forked child does.
void RemoveAtExit(const fs::path& dir) {
  static std::vector<fs::path> dirs;
  // Registered after dirs exists, so it runs before dirs' destructor.
  static const bool registered = (std::atexit([] {
                                    if (::getpid() != kTestProcess) return;
                                    std::error_code ec;
                                    for (const fs::path& each : dirs) fs::remove_all(each, ec);
                                  }),
                                  true);
  (void)registered;
  dirs.push_back(dir);
}

const fs::path& TestsRoot() {
  static const fs::path root = [] {
    // Sockets made under here must fit sun_path's 108 bytes, so a long TMPDIR is passed over.
    fs::path base = fs::temp_directory_path();
    if (base.native().size() > 24) base = "/tmp";
    fs::path made = base / std::format("mira-tests-{}", ::getpid());
    RemoveAtExit(made);
    return made;
  }();
  return root;
}

// A server still closing its database can remove files from under remove_all; try again.
static void Clear(const fs::path& dir) {
  std::error_code ec;
  for (int attempt = 0; attempt < 20; ++attempt) {
    fs::remove_all(dir, ec);
    if (!ec) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  fs::remove_all(dir);  // throws with the cause
}

fs::path TempDir(std::string_view name) {
  const fs::path dir = TestsRoot() / name;
  Clear(dir);
  fs::create_directories(dir);
  return dir;
}

namespace {
const fs::path& OtherDiskRoot() {
  static const fs::path root = [] {
    fs::path made = std::format("/dev/shm/mira-tests-{}", ::getpid());
    RemoveAtExit(made);
    return made;
  }();
  return root;
}
}  // namespace

std::optional<fs::path> OtherDiskDir(std::string_view name) {
  fs::create_directories(TestsRoot());
  struct stat here{}, there{};
  const bool other = ::stat(TestsRoot().c_str(), &here) == 0 &&
                     ::stat(OtherDiskRoot().parent_path().c_str(), &there) == 0 &&
                     here.st_dev != there.st_dev;
  if (!Has(other, "second disk (/dev/shm on its own device)")) return std::nullopt;
  const fs::path dir = OtherDiskRoot() / name;
  Clear(dir);
  fs::create_directories(dir);
  return dir;
}

std::vector<fs::path> TestsRoots() {
  return {TestsRoot(), OtherDiskRoot()};
}

bool Has(bool available, std::string_view what) {
  if (available) return true;
  if (std::getenv("MIRA_TESTS_REQUIRE_ALL") != nullptr) {
    FAIL_CHECK("this machine has no " << what << ", and MIRA_TESTS_REQUIRE_ALL is set");
  } else {
    WARN_MESSAGE(false, "skipped: this machine has no " << what);
  }
  return false;
}

bool SystemdUserSession() {
  static const bool available = [] {
    Command probe;
    probe.argv = {"systemd-run", "--user", "--scope", "--quiet", "--collect", "--", "true"};
    const auto ran = runner::RunAndWait(probe);
    return ran.has_value() && ran->exit_code == 0;
  }();
  return available;
}

Command MiraRunCommand(const std::string& game_id, const std::filesystem::path& db,
                       const std::vector<std::string>& mira_run_args,
                       const std::vector<std::string>& program) {
  const auto mira_run = std::filesystem::read_symlink("/proc/self/exe").parent_path() / "mira-run";
  Command cmd;
  cmd.argv = {"systemd-run",  "--user",     "--scope",
              "--quiet",      "--collect",  "-p",
              "Delegate=yes", "--",         mira_run.string(),
              "--game-id",    game_id,      "--database",
              db.string(),    "--log-file", (db.parent_path() / "game.log").string()};
  cmd.argv.insert(cmd.argv.end(), mira_run_args.begin(), mira_run_args.end());
  cmd.argv.push_back("--");
  cmd.argv.insert(cmd.argv.end(), program.begin(), program.end());
  return cmd;
}

bool WaitUntil(const std::function<bool()>& done, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!done()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return true;
}

void Touch(const fs::path& path, std::string_view content, bool executable) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << (executable && content.empty() ? "\x7f"
                                                                            "ELF"
                                                                          : content);
  if (executable) fs::permissions(path, fs::perms::owner_exec, fs::perm_options::add);
}

PathPrepend::PathPrepend(const fs::path& dir)
    : old_(std::getenv("PATH") != nullptr ? std::getenv("PATH") : "") {
  setenv("PATH", (dir.string() + ":" + old_).c_str(), 1);
}

PathPrepend::~PathPrepend() {
  setenv("PATH", old_.c_str(), 1);
}

FakeNet::FakeNet(std::function<std::optional<std::string>(const std::string& url)> answer) {
  net::SetFake([answer = std::move(answer)](
                   const net::Request& request) -> std::optional<Result<net::Response>> {
    std::optional<std::string> body = answer(request.url);
    if (!body) return Err("fetch_failed", "couldn't fetch " + request.url);
    return net::Response{.status = 200, .body = std::move(*body), .url = request.url};
  });
}

FakeNet::~FakeNet() {
  net::SetFake({});
}

EnvVar::EnvVar(const char* name, const char* value) : name_(name) {
  if (const char* old = std::getenv(name)) old_ = old;
  if (value != nullptr)
    setenv(name, value, 1);
  else
    unsetenv(name);
}

EnvVar::~EnvVar() {
  if (old_)
    setenv(name_, old_->c_str(), 1);
  else
    unsetenv(name_);
}

void Isolate(config::Config& config) {
  // One save for all of it: each Set rewrites and syncs the file.
  nlohmann::json patch = nlohmann::json::object();
  const auto set = [&patch](std::string_view key, nlohmann::json value) {
    nlohmann::json* at = &patch;
    for (const auto part : std::views::split(key, '.'))
      at = &(*at)[std::string(std::string_view(part))];
    *at = std::move(value);
  };
  for (const char* key :
       {"metadata.steam_by_name", "umu.match", "anticheat.check", "anticheat.runtimes",
        "steam.import_playtime", "epic.sync_playtime", "runner_scan_common_dirs", "tags.steam",
        "achievements.enabled", "saves.cloud"}) {
    set(key, false);
  }
  set("metadata.fetch", false);
  // Every folder Mira reads or writes, moved next to the settings file.
  const fs::path dir = config.File().parent_path();
  const std::pair<const char*, nlohmann::json> folders[] = {
      {"other_folders", nlohmann::json::array()},
      // Each Mira folder's Games and Applications are watched, and the default is in the real home.
      {"mira_folders", nlohmann::json::array()},
      {"prefix_root", (dir / "prefixes").string()},
      {"emulators.roms_root", (dir / "Roms").string()},
      {"epic.install_root", (dir / "epic").string()},
      {"gog.install_root", (dir / "gog").string()},
      {"itch.install_root", (dir / "itch").string()},
      {"amazon.install_root", (dir / "amazon").string()},
      {"humble.download_root", (dir / "humble").string()},
      {"runner_search_paths", nlohmann::json::array({(dir / "runners" / "proton").string()})},
      {"wine_search_paths", nlohmann::json::array({(dir / "runners" / "wine").string()})},
      {"desktop_entries.directory", (dir / "applications").string()},
      {"steam.root", (dir / "steam").string()},
      {"lutris.data_dir", (dir / "lutris").string()},
      {"heroic.config_dir", (dir / "heroic").string()},
      {"saves.manifest_url", "file://" + (dir / "endpoints" / "save-locations.yaml").string()},
      {"saves.backup_root", (dir / "saves").string()},
      // Where no socket is: mirad uses the one it serves on, and the default is the user's live
      // Mira's folder, which CI doesn't have.
      {"socket_path", (dir / "no-socket-here" / "mirad.sock").string()},
  };
  for (const auto& [key, value] : folders) {
    set(key, value);
  }
  // Legendary's own sign-in and caches, which Mira reads without a setting.
  setenv("LEGENDARY_CONFIG_PATH", (dir / "legendary-config").c_str(), 1);
  // Games' shader caches.
  setenv("XDG_CACHE_HOME", (dir / "cache").c_str(), 1);
  // Store endpoints achievements are read from; a test that turns them on serves files here.
  for (const char* name : {"STEAM_API", "STEAM_ICONS", "GOG_GAMEPLAY", "GOG_EMBED", "GOG_CONTENT",
                           "GOG_REMOTE_CONFIG", "GOG_CLOUD"}) {
    setenv(std::format("MIRA_{}_URL", name).c_str(),
           ("file://" + (dir / "endpoints" / name).string()).c_str(), 1);
  }
  // Windows games run natively: provisioning through the machine's Wine builds a real prefix.
  set("default_runner.windows", "native:native");
  if (auto patched = config.Patch(patch); !patched) FAIL("Isolate: " << patched.error().message);
}

TestEnv::TestEnv(std::string_view name)
    : dir(TempDir(name)), config(dir / "settings.toml"), games(dir / "mira.db") {
  config.Load();
  games.Load();
  Isolate(config);
}

SteamStandIn::SteamStandIn(const std::filesystem::path& dir) {
  const std::filesystem::path steam = dir / "steam-stand-in" / "steam";
  std::filesystem::create_directories(steam.parent_path());
  // Named by the file it runs.
  std::filesystem::remove(steam);
  std::filesystem::create_symlink(MIRA_TEST_SLEEPER, steam);
  // Started twice removed, so init reaps it whoever kills it: a zombie would still look like Steam.
  int pipe_fds[2];
  REQUIRE(::pipe(pipe_fds) == 0);
  const pid_t child = ::fork();
  if (child == 0) {
    const pid_t grandchild = ::fork();
    if (grandchild == 0) {
      ::close(pipe_fds[0]);
      ::close(pipe_fds[1]);
      ::execl(steam.c_str(), "steam", "600", static_cast<char*>(nullptr));  // 600: an option
      ::_exit(127);
    }
    (void)!::write(pipe_fds[1], &grandchild, sizeof grandchild);
    ::_exit(0);
  }
  ::close(pipe_fds[1]);
  ::waitpid(child, nullptr, 0);
  REQUIRE(::read(pipe_fds[0], &pid_, sizeof pid_) == static_cast<ssize_t>(sizeof pid_));
  ::close(pipe_fds[0]);
  // Named "steam" once it has exec'd.
  REQUIRE(WaitUntil([this] {
    std::ifstream comm(std::format("/proc/{}/comm", pid_));
    std::string name;
    return comm >> name && name == "steam";
  }));
}

SteamStandIn::~SteamStandIn() {
  if (pid_ <= 0) return;
  ::kill(pid_, SIGKILL);
}

}  // namespace mira::test
