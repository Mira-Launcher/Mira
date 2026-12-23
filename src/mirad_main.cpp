// mirad: the Mira backend daemon.
//
// Owns settings.toml and the library database (mira.db), serves the REST API described in
// docs/api.md over a Unix domain socket, and watches every enabled library
// root so a dropped-in game folder is picked up automatically (see
// library/Watcher.h). Started and stopped by mira-gui (or briefly by `mira`
// without a desktop); it never daemonizes itself. See docs/backend.md.

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <format>
#include <thread>

#include "api/EventBus.h"
#include "api/Routes.h"
#include "api/Server.h"
#include "api/Services.h"
#include "config/Config.h"
#include "core/Lane.h"
#include "core/Log.h"
#include "core/LogHub.h"
#include "core/Paths.h"
#include "launchers/Launchers.h"
#include "library/Drives.h"
#include "library/Scanner.h"
#include "library/Watcher.h"
#include "metadata/MetadataFetcher.h"
#include "migrate/Metadata.h"
#include "runner/AntiCheat.h"
#include "runner/UmuDatabase.h"
#include "steam/QuietInstall.h"
#include "steam/SteamDetector.h"
#include "store/GameStore.h"
#include "updates/Updates.h"

namespace {

void PrintUsage() {
  std::puts(
      "usage: mirad [--socket PATH] [--version] [--help]\n"
      "\n"
      "Runs in the foreground. Stop with SIGINT/SIGTERM (Ctrl-C, or the\n"
      "service manager's normal stop).");
}

// Blocks the calling thread until SIGINT or SIGTERM arrives, with no polling,
// just a single blocking syscall, which is what lets the main thread cost
// nothing while the server thread does the real work.
void WaitForShutdownSignal() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGINT);
  sigaddset(&set, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &set, nullptr);
  int signal = 0;
  sigwait(&set, &signal);
}

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path socket_override;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      PrintUsage();
      return 0;
    }
    if (arg == "--version") {
      std::puts("mirad " MIRA_VERSION);
      return 0;
    }
    if (arg == "--socket" && i + 1 < argc) {
      socket_override = argv[++i];
      continue;
    }
    std::fprintf(stderr, "mirad: unrecognised argument \"%.*s\"\n", static_cast<int>(arg.size()),
                 arg.data());
    PrintUsage();
    return 2;
  }

  // Block SIGINT/SIGTERM on every thread before any is created, so only the
  // dedicated WaitForShutdownSignal() call at the end ever receives them.
  sigset_t block_set;
  sigemptyset(&block_set);
  sigaddset(&block_set, SIGINT);
  sigaddset(&block_set, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &block_set, nullptr);

  // Settings with API keys, the library and logs: only their owner may look in.
  std::error_code ec;
  std::filesystem::create_directories(mira::paths::UserDir(), ec);
  std::filesystem::permissions(mira::paths::UserDir(), std::filesystem::perms::owner_all, ec);

  // One mirad per library: a second would scan, reconcile sessions and clear caches under the
  // first, then take its socket. The lock goes with the process. One that is stopping (an update
  // restarting Mira) has closed its socket but may still be finishing its work: wait for it.
  const std::filesystem::path lock_file = mira::paths::UserDir() / "mirad.lock";
  const int lock = ::open(lock_file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  bool locked = lock >= 0 && ::flock(lock, LOCK_EX | LOCK_NB) == 0;
  for (int waited = 0; lock >= 0 && !locked && waited < 100; ++waited) {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    locked = ::flock(lock, LOCK_EX | LOCK_NB) == 0;
  }
  if (!locked) {
    std::fprintf(stderr, "mirad: another mirad is already running for %s\n",
                 mira::paths::UserDir().c_str());
    return 1;
  }

  // The library opens first: it keeps the last settings.toml that loaded, for Config to fall back
  // to.
  mira::store::GameStore games(mira::paths::DatabaseFile());
  games.Load();

  mira::config::Config config(mira::paths::SettingsFile());
  config.UseUiStateStore([&games] { return games.UiState(); },
                         [&games](const nlohmann::json& state) { (void)games.KeepUiState(state); });
  config.Load(games.SettingsSnapshot());
  if (const std::string text = config.LoadedText(); !text.empty()) games.KeepSettingsSnapshot(text);
  mira::migrate::TurnMetadataOff(config);  // temporary; see migrate/Metadata.h
  config.OnValidText([&games](const std::string& text) { games.KeepSettingsSnapshot(text); });
  mira::log::SetLevel(config.GetString("log.level"));

  mira::api::EventBus events;
  mira::loghub::SetJournalDirectory(mira::paths::UserDir() / "logs");
  mira::log::SetFile(mira::paths::UserDir() / "logs" / "mirad.log");
  // Before `services`, whose last jobs may still ask it to reload the folders.
  mira::library::Watcher watcher(config, games, events);
  mira::api::Services services(config, games, events);
  mira::api::Server server(services);

  // Before anything else: close out any session a previous mirad (crashed,
  // killed, or just restarted) left behind; see
  // proc::ProcessSupervisor::Reconcile and docs/backend.md. Must run
  // before Serve() so a re-adopted still-running game is already tracked by
  // the time the very first client request arrives.
  services.ReconcileSessions();
  // Their setup was cut short by the last mirad's end. A launcher's needs the user, so it says so
  // rather than reading as still installing.
  for (const mira::model::Game& game : games.All()) {
    if (game.status != mira::model::GameStatus::SettingUp) continue;
    if (mira::launchers::ForGame(game)) {
      (void)games.Update(game.id, [](mira::model::Game& launcher) {
        launcher.status = mira::model::GameStatus::NotSetUp;
        launcher.last_error = "Mira closed before it finished installing.";
      });
    } else if (game.platform == mira::model::Platform::Windows) {
      services.ProvisionLater(game);
    }
  }
  services.ResumeInstalls();
  // Left over if the last GUI never got to clear them (killed, or crashed).
  mira::metadata::ClearCandidateThumbs(config);
  services.artwork_selects.Post([&config, &games, &services, &events] {
    mira::metadata::PruneOrphanArt(config, games.Metadata());
    if (!config.GetBool("metadata.fetch")) return;
    std::vector<mira::model::Game> stale;
    for (mira::model::Game& game : games.All()) {
      if (!games.Metadata().Has(game.id)) continue;
      const nlohmann::json info = games.Metadata().Read(game.id);
      // Art whose files are gone (deleted by hand, or by an older mirad's cleanup) is fetched
      // again whole; anything else only refreshes its details.
      if (mira::metadata::ArtFilesMissing(config, game.id, info)) {
        services.fetches.Enqueue(config, events, std::move(game));
      } else if (!mira::metadata::DetailsFresh(config, info, false, game.id)) {
        stale.push_back(std::move(game));
      }
    }
    services.fetches.EnqueueStale(config, events, std::move(stale));
  });

  const std::filesystem::path socket_path =
      socket_override.empty() ? mira::paths::Expand(config.GetString("socket_path"))
                              : socket_override;

  // A game folder that already existed before mirad started produces no
  // inotify event: inotify only reports changes from here on, not existing
  // state, so a full reconcile has to run once. Also catches a folder that
  // appeared while the daemon was down. It runs beside the server, not before
  // it: provisioning a new Windows game takes seconds each, and clients must
  // not wait on that to connect. Scans and the watcher serialize on
  // GameStore::LockFolders.
  mira::library::SetUpDrives(config, games);
  services.display.RestoreLeftover();
  mira::library::CreateMissingRoots(config);
  std::thread startup_scan_thread([&] {
    // A client's scan asked for meanwhile waits for this one rather than scanning again.
    mira::Guarded("the startup scan", [&] {
      const mira::library::ScanSummary summary = services.Scan();
      mira::log::Info("startup scan: added {}, missing {}, restored {}, moved {}", summary.added,
                      summary.missing, summary.restored, summary.moved);
      services.SortAllByTags();  // in case the folder tags changed while mirad was off
    });
    // On a lane, so shutdown stops a download instead of waiting for it.
    services.operations.Post([&services] { services.EnsureWindowsRunner(); });
    services.operations.Post([&services] { services.EnsureEosOverlay(); });
    services.RefreshServerGamesLater(true);
    services.operations.Post([&config] {
      mira::runner::RefreshUmuDatabase(config);
      mira::runner::RefreshAntiCheatDatabase(config);
    });
  });

  services.downloads.Start();
  mira::api::ResumeStoreInstalls(services);
  watcher.UseMetadataQueue(services.fetches);
  watcher.UseInstallLane(services.installs);
  watcher.OnSettingsSaved([&services] { services.ReloadSettings(); });
  // Not for a Steam source the user removed: importing would add it back.
  watcher.OnSteamChanged([&services] {
    if (services.games.Source("steam").enabled) services.ScanSteamLater();
  });
  watcher.OnSteamStats(
      [&services](const std::string& appid) { services.RefreshSteamAchievements(appid); });
  watcher.UseUnclearMoves(services.unclear_moves);
  watcher.UseDrops(services.drops);
  watcher.UseFoundArchives(services.found_archives);
  watcher.UseRunningCheck(
      [&services](const std::string& id) { return services.supervisor.IsRunning(id); });
  services.on_roots_changed = [&watcher] { watcher.ReloadRoots(); };
  std::thread watcher_thread([&] { mira::Guarded("the folder watcher", [&] { watcher.Run(); }); });
  // Games Steam installed or removed while Mira wasn't running. A Steam found and never removed
  // as a source is added by the import.
  mira::steam::RecoverSteamRestart(config);
  if (games.Source("steam").enabled && mira::steam::FindSteamRoot(config))
    services.ScanSteamLater();

  std::atomic<bool> serve_failed{false};
  std::thread server_thread([&] {
    // The package a finished or abandoned update left, kept until this build serves.
    if (auto result = server.Serve(socket_path, mira::updates::RemoveDownloadedMira); !result) {
      mira::log::Error("server exited: {}", result.error().message);
      serve_failed = true;
      kill(getpid(),
           SIGTERM);  // wakes WaitForShutdownSignal so the daemon doesn't linger with no socket
    }
  });

  WaitForShutdownSignal();
  mira::log::Info("shutting down");
  server.Stop();
  watcher.Stop();
  server_thread.join();
  watcher_thread.join();
  startup_scan_thread.join();
  mira::metadata::ClearCandidateThumbs(config);
  return serve_failed ? 1 : 0;
}
