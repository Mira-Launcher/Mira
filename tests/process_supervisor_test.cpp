#include <doctest.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <sstream>
#include <thread>

#include "api/EventBus.h"
#include "core/Command.h"
#include "core/Files.h"
#include "proc/Cgroup.h"
#include "proc/ProcessIndex.h"
#include "proc/ProcessSupervisor.h"
#include "proc/Session.h"
#include "runner/Exec.h"
#include "store/GameStore.h"
#include "support/TestEnv.h"

using namespace mira;
using test::TempDir;
namespace fs = std::filesystem;

namespace {
// Starts `program` the way the launch routes do: under mira-run in a systemd scope,
// handed to LaunchWrapped. Returns the wrapper pid, or -1.
pid_t LaunchUnderMiraRun(proc::ProcessSupervisor& supervisor, const model::Game& game,
                         const fs::path& db, const std::vector<std::string>& mira_run_args,
                         const std::vector<std::string>& program) {
  auto pid = runner::SpawnDetached(test::MiraRunCommand(game.id, db, mira_run_args, program));
  if (!pid) return -1;
  if (auto launched = supervisor.LaunchWrapped(game, *pid, model::NowSeconds()); !launched)
    return -1;
  return *pid;
}

// The game's cgroup once it has a process in it. systemd-run joins the scope before exec'ing
// mira-run, so reading the cgroup any earlier finds the test's own.
std::optional<fs::path> WaitForGameGroup(pid_t wrapper) {
  std::optional<fs::path> group;
  test::WaitUntil(
      [&] {
        const auto scope = proc::cgroup::Of(wrapper);
        if (scope && !proc::cgroup::Pids(proc::cgroup::GameGroup(*scope)).empty())
          group = proc::cgroup::GameGroup(*scope);
        return group.has_value();
      },
      std::chrono::seconds(5));
  return group;
}
}  // namespace

TEST_CASE("Games launched under mira-run or tracked from Steam run, stop and end cleanly") {
  if (!test::Has(test::SystemdUserSession(), "systemd user session")) return;
  test::TestEnv env("proc-launches");
  const fs::path db = env.games.File();
  const fs::path marker = env.dir / "post-ran";
  proc::ProcessSupervisor supervisor(env.games, env.events, /*stop_timeout_s=*/30);

  const auto add = [&](const std::string& id) {
    model::Game game;
    game.id = id;
    REQUIRE(env.games.Upsert(game).has_value());
    return game;
  };
  const auto quick = add("quick-exit");
  const auto long_running = add("long-running");
  const auto cgroup = add("cgroup-stop");
  const auto orphaned = add("wrapper-killed");

  // Stopping the cgroup game takes a while (a TERM-ignoring child that left the session), so it
  // goes first and the rest runs meanwhile.
  const pid_t cgroup_wrapper =
      LaunchUnderMiraRun(supervisor, cgroup, db, {},
                         {"sh", "-c", "(trap '' TERM; exec setsid sleep 300) & exec sleep 300"});
  REQUIRE(cgroup_wrapper > 0);
  const auto cgroup_dir = WaitForGameGroup(cgroup_wrapper);
  REQUIRE(cgroup_dir.has_value());
  REQUIRE(supervisor.Stop("cgroup-stop").has_value());

  // The post script records the signals it ignores: none of mira-run's own.
  REQUIRE(LaunchUnderMiraRun(supervisor, quick, db,
                             {"--post", "grep SigIgn /proc/self/status > " + marker.string()},
                             {"sh", "-c", "exit 0"}) > 0);
  const pid_t long_wrapper = LaunchUnderMiraRun(supervisor, long_running, db, {}, {"sleep", "5"});
  REQUIRE(long_wrapper > 0);
  REQUIRE(WaitForGameGroup(long_wrapper).has_value());

  const auto second =
      supervisor.LaunchWrapped(long_running, /*wrapper_pid=*/1, model::NowSeconds());
  REQUIRE_FALSE(second.has_value());
  CHECK(second.error().code == "already_running");
  REQUIRE(supervisor.Stop("long-running").has_value());

  CHECK(test::WaitUntil([&] { return !files::ReadFile(marker).value_or("").empty(); },
                        std::chrono::seconds(5)));
  {
    const std::string line = files::ReadFile(marker).value_or("");
    const auto ignored = std::stoull(line.substr(line.find_last_of('\t') + 1), nullptr, 16);
    CHECK((ignored & ((1ULL << (SIGTERM - 1)) | (1ULL << (SIGINT - 1)))) == 0);
  }
  CHECK(test::WaitUntil([&] { return !supervisor.IsRunning("quick-exit"); },
                        std::chrono::seconds(5)));
  auto stored = env.games.Find("quick-exit");
  REQUIRE(stored.has_value());
  CHECK(stored->last_error.empty());  // clean exit, not a crash

  CHECK(test::WaitUntil([&] { return !supervisor.IsRunning("long-running"); },
                        std::chrono::seconds(5)));

  CHECK(test::WaitUntil([&] { return !supervisor.IsRunning("cgroup-stop"); },
                        std::chrono::seconds(6)));
  CHECK(test::WaitUntil([&] { return proc::cgroup::Pids(*cgroup_dir).empty(); },
                        std::chrono::seconds(5)));

  // A mira-run killed outright takes its game with it, rather than leaving it running untracked.
  const pid_t killed_wrapper = LaunchUnderMiraRun(supervisor, orphaned, db, {}, {"sleep", "300"});
  REQUIRE(killed_wrapper > 0);
  const auto orphan_group = WaitForGameGroup(killed_wrapper);
  REQUIRE(orphan_group.has_value());
  ::kill(killed_wrapper, SIGKILL);
  CHECK(test::WaitUntil([&] { return !proc::cgroup::Populated(*orphan_group); },
                        std::chrono::seconds(5)));
  CHECK(test::WaitUntil([&] { return !supervisor.IsRunning("wrapper-killed"); },
                        std::chrono::seconds(5)));

  // Quitting mirad leaves a running game alone and doesn't wait for its whole 30 s.
  model::Game playing;
  playing.id = "still-playing";
  REQUIRE(env.games.Upsert(playing).has_value());
  auto quitting = std::make_unique<proc::ProcessSupervisor>(env.games, env.events);
  const pid_t wrapper = LaunchUnderMiraRun(*quitting, playing, db, {}, {"sleep", "30"});
  REQUIRE(wrapper > 0);
  const auto game_group = WaitForGameGroup(wrapper);
  REQUIRE(game_group.has_value());
  const auto started = std::chrono::steady_clock::now();
  quitting.reset();
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(10));
  CHECK_FALSE(proc::cgroup::Pids(*game_group).empty());
  proc::cgroup::Kill(*game_group);
  ::waitpid(wrapper, nullptr, 0);
}

TEST_CASE("A Steam launch is tracked by its reaper process and ends with it, no systemd needed") {
  test::TestEnv env("proc-steam");
  const fs::path steam_marker = env.dir / "steam-post-ran";
  proc::ProcessSupervisor supervisor(env.games, env.events, /*stop_timeout_s=*/30);
  const auto add = [&](const std::string& id) {
    model::Game game;
    game.id = id;
    REQUIRE(env.games.Upsert(game).has_value());
    return game;
  };
  const auto steam = add("steam-game");
  const auto unconfirmed = add("never-shows-up");

  // Simulate Steam's own wrapper: a process named reaper with "SteamLaunch AppId=<id>" in its
  // command line. The test is its parent, so it reaps it (a zombie still passes kill(pid, 0)).
  // "; true" keeps sh from exec'ing sleep, which would replace that command line.
  const fs::path fake_reaper = env.dir / "reaper";
  fs::create_symlink("/bin/sh", fake_reaper);
  Command fake_steam_process;
  fake_steam_process.argv = {fake_reaper.string(), "-c", "sleep 1.1; true", "SteamLaunch",
                             "AppId=999999"};
  auto reaper_pid = runner::SpawnDetached(fake_steam_process);
  REQUIRE(reaper_pid.has_value());
  std::thread reaper([pid = *reaper_pid] { ::waitpid(pid, nullptr, 0); });
  reaper.detach();
  REQUIRE(
      supervisor.TrackSteamLaunch(steam, "999999", "touch " + steam_marker.string()).has_value());

  // No process has this appid. TrackSteamLaunch reserves the slot (pid 0 sentinel) until detection
  // succeeds, so a Stop in that window waits for it, never kill(-0, ...): every process in mirad's
  // group.
  REQUIRE(supervisor.TrackSteamLaunch(unconfirmed, "111111111").has_value());
  CHECK(supervisor.IsRunning("never-shows-up"));
  CHECK(supervisor.Stop("never-shows-up").has_value());
  CHECK(supervisor.IsRunning("never-shows-up"));

  CHECK(
      test::WaitUntil([&] { return supervisor.IsRunning("steam-game"); }, std::chrono::seconds(5)));
  CHECK(test::WaitUntil(
      [&] {
        return std::ranges::any_of(env.events.Since(0), [](const model::Event& e) {
          return e.type == "game.state" && e.payload.value("state", "") == "running";
        });
      },
      std::chrono::seconds(5)));
  CHECK(test::WaitUntil([&] { return fs::exists(steam_marker); }, std::chrono::seconds(10)));
  CHECK(test::WaitUntil([&] { return !supervisor.IsRunning("steam-game"); },
                        std::chrono::seconds(5)));
  CHECK(env.games.Find("steam-game")->play_seconds >= 1);
}

TEST_CASE("SpawnDetached reports a program that can't start instead of a pid") {
  const fs::path dir = TempDir("spawn-cannot-start");
  Command missing;
  missing.argv = {(dir / "not-there").string()};
  auto not_found = runner::SpawnDetached(missing);
  REQUIRE_FALSE(not_found.has_value());
  CHECK(not_found.error().code == "exec_failed");

  test::Touch(dir / "not-executable", "#!/bin/sh\n", /*executable=*/false);
  Command denied;
  denied.argv = {(dir / "not-executable").string()};
  CHECK_FALSE(runner::SpawnDetached(denied).has_value());

  Command gone_folder;
  gone_folder.argv = {"true"};
  gone_folder.cwd = dir / "gone";
  CHECK_FALSE(runner::SpawnDetached(gone_folder).has_value());

  Command fine;
  fine.argv = {"true"};
  auto pid = runner::SpawnDetached(fine);
  REQUIRE(pid.has_value());
  ::waitpid(*pid, nullptr, 0);
}

// FindPrefixProcesses exists because Stop()'s process-group signal reached 1 of 16 processes on a
// real Proton launch (umu-run, wineserver, etc. all setsid()).
TEST_CASE(
    "FindPrefixProcesses matches by WINEPREFIX entry, across process groups and umu's slash") {
  const fs::path base = TempDir("proc-prefix");
  const fs::path escaped = base / "escaped";
  const fs::path narrow = base / "animal";
  const fs::path wide = base / "animal-well";
  const fs::path data_dir = base / "umu";
  const fs::path pfx = data_dir / "pfx";
  for (const auto& dir : {escaped, narrow, wide, pfx}) fs::create_directories(dir);

  const auto spawn = [](const std::string& script, const std::string& prefix) {
    Command command;
    command.argv = {"sh", "-c", script};
    command.env["WINEPREFIX"] = prefix;
    auto pid = runner::SpawnDetached(command);
    REQUIRE(pid.has_value());
    return *pid;
  };
  // setsid(), like wineserver does: the env var is all that's left tying that process to the game.
  const pid_t leaver = spawn("setsid sleep 30 & sleep 30", escaped.string());
  const pid_t wide_pid = spawn("sleep 30", wide.string());
  // umu rewrites WINEPREFIX to "<data_dir>/pfx/" before the game runs, so the separator case is
  // the normal case.
  const pid_t umu_pid = spawn("sleep 30", pfx.string() + "/");

  CHECK(test::WaitUntil([&] { return proc::FindPrefixProcesses(escaped.string()).size() >= 2; },
                        std::chrono::seconds(5)));
  CHECK(test::WaitUntil([&] { return !proc::FindPrefixProcesses(wide.string()).empty(); },
                        std::chrono::seconds(5)));
  CHECK(test::WaitUntil([&] { return !proc::FindPrefixProcesses(data_dir.string()).empty(); },
                        std::chrono::seconds(5)));
  // "…/animal" must not stop "…/animal-well", which a substring search of environ would.
  CHECK(proc::FindPrefixProcesses(narrow.string()).empty());
  // A game with no prefix (a native one) must never sweep up every process on the machine.
  CHECK(proc::FindPrefixProcesses("").empty());

  for (pid_t found : proc::FindPrefixProcesses(escaped.string())) ::kill(found, SIGKILL);
  for (pid_t pid : {leaver, wide_pid, umu_pid}) {
    ::kill(-pid, SIGKILL);
    ::kill(pid, SIGKILL);
    ::waitpid(pid, nullptr, 0);
  }
  CHECK(test::WaitUntil([&] { return proc::FindPrefixProcesses(escaped.string()).empty(); },
                        std::chrono::seconds(5)));
}

TEST_CASE("Reconcile archives, flags and re-adopts the sessions a previous mirad left behind") {
  test::TestEnv env("proc-reconcile");
  const auto add = [&](const std::string& id, model::Platform platform = model::Platform::Native) {
    model::Game game;
    game.id = id;
    game.platform = platform;
    game.play_seconds = id == "celeste" ? 100 : 0;
    REQUIRE(env.games.Upsert(game).has_value());
  };
  add("celeste");
  add("splodey", model::Platform::Windows);
  add("dead");
  add("live");
  proc::ProcessSupervisor supervisor(env.games, env.events);

  // A finished session a previous mirad never got to see is archived.
  proc::SessionRecord record;
  record.game_id = "celeste";
  record.wrapper_pid = 999999;  // irrelevant, the record is already finished
  record.started_at = 1700000000;
  record.finished = true;
  record.ended_at = 1700000042;
  record.duration_seconds = 42;
  record.exit_code = 0;
  REQUIRE(proc::WriteSessionRecord(env.games.File(), record).has_value());
  supervisor.Reconcile();
  CHECK(proc::UncountedSessions(env.games.File()).empty());
  CHECK(env.games.Find("celeste")->play_seconds == 142);  // 100 banked + 42 from the session

  // mira-run writing the same record again (a late final write) doesn't make it count twice.
  REQUIRE(proc::WriteSessionRecord(env.games.File(), record).has_value());
  supervisor.Reconcile();
  CHECK(env.games.Find("celeste")->play_seconds == 142);

  // A Windows game whose log has Wine's unhandled-exception report counts as crashed.
  test::Touch(
      proc::GameLogPath(env.dir, "splodey"),
      "Proton: Executable is a unix path, launching with 'umu.exe'.\n"
      "wine: Unhandled page fault on read access to 0000000000000000 at address 0000000140001000 "
      "(thread 0024), starting debugger...\n"
      "[mira-run] game exited: exit_code=5 signal=0 duration=250s\n");
  const auto finish = [&](int exit_code, std::int64_t started_at) {
    proc::SessionRecord crash;
    crash.game_id = "splodey";
    crash.started_at = started_at;
    crash.finished = true;
    crash.duration_seconds = 250;
    crash.exit_code = exit_code;
    REQUIRE(proc::WriteSessionRecord(env.games.File(), crash).has_value());
  };
  finish(5, 1700000000);
  supervisor.Reconcile();
  CHECK(env.games.Find("splodey")->last_error.find("page fault") != std::string::npos);
  // A helper process crashing while the game itself quits cleanly isn't the game crashing.
  finish(0, 1700000500);
  supervisor.Reconcile();
  CHECK(env.games.Find("splodey")->last_error.empty());

  // A session whose wrapper is gone too closes out as incomplete. The child is reaped, so its pid
  // is free, which a made-up number may not be.
  const pid_t gone = ::fork();
  if (gone == 0) ::_exit(0);
  REQUIRE(gone > 0);
  ::waitpid(gone, nullptr, 0);
  proc::SessionRecord dead;
  dead.game_id = "dead";
  dead.wrapper_pid = gone;
  dead.started_at = 1700000000;
  dead.finished = false;                 // still "in flight" as far as the file says
  dead.ended_at = dead.started_at + 90;  // mira-run's last checkpoint
  dead.duration_seconds = 90;
  REQUIRE(proc::WriteSessionRecord(env.games.File(), dead).has_value());
  supervisor.Reconcile();
  CHECK(proc::UncountedSessions(env.games.File()).empty());
  CHECK(env.games.Find("dead")->play_seconds == 90);  // not the years since started_at
  CHECK_FALSE(env.games.Find("dead")->last_error.empty());

  // A session whose wrapper is still alive is re-adopted as running. Reconcile can never waitpid()
  // it (not this process's child), which is the case it exists to handle. Named mira-run: only a
  // mira-run is re-adopted.
  const fs::path wrapper = env.dir / "mira-run";
  fs::copy_file("/usr/bin/sleep", wrapper);
  Command command;
  command.argv = {wrapper.string(), "30"};
  auto pid = runner::SpawnDetached(command);
  REQUIRE(pid.has_value());
  proc::SessionRecord live;
  live.game_id = "live";
  live.wrapper_pid = *pid;
  live.started_at = model::NowSeconds();
  live.finished = false;
  REQUIRE(proc::WriteSessionRecord(env.games.File(), live).has_value());
  supervisor.Reconcile();
  CHECK(supervisor.IsRunning("live"));

  ::kill(*pid, SIGKILL);
  ::waitpid(*pid, nullptr, 0);  // reap it ourselves; Reconcile's watcher only polls kill(pid, 0)
  CHECK(test::WaitUntil([&] { return !supervisor.IsRunning("live"); }, std::chrono::seconds(5)));
}

TEST_CASE("SteamLaunchAppId reads Steam's reaper wrapper and nothing else") {
  const auto parse = [](const std::string& argv0, const std::string& rest) {
    std::istringstream in(rest);
    return proc::SteamLaunchAppId(argv0, in);
  };
  const std::string args =
      std::string("SteamLaunch\0AppId=2225070\0--\0/x/_v2-entry-point\0AppId=1\0", 55);
  CHECK(parse("/home/u/.local/share/Steam/ubuntu12_32/reaper", args) == "2225070");
  CHECK(parse("/usr/bin/python3", args).empty());
  CHECK(parse("/home/u/.local/share/Steam/ubuntu12_32/reaper", std::string("--\0AppId=5\0", 11))
            .empty());
  // Installing or uninstalling runs Steam's script evaluator through the wrapper: not play.
  const std::string script =
      std::string("SteamLaunch\0AppId=2225070\0Install=1\0--\0/x/proton\0", 49);
  CHECK(parse("/home/u/.local/share/Steam/steamrt64/reaper", script).empty());
}
