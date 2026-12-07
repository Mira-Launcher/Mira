#include "steam/QuietInstall.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

#include "core/AtomicFile.h"
#include "core/Command.h"
#include "core/Files.h"
#include "core/Json.h"
#include "core/Lane.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "runner/Exec.h"
#include "steam/AppCache.h"
#include "steam/FriendsStatus.h"
#include "steam/SteamDetector.h"
#include "steam/SteamSession.h"
#include "steam/Vdf.h"

namespace mira::steam {
namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;

// Steam starts slowly, signs in, then reads its libraries: a download has this long to begin.
constexpr auto kStartWait = 180s;
// Steam syncs and saves as it closes, which can take a while.
constexpr auto kShutdownWait = 3min;
// Someone in Steam's window isn't cut off: the restart waits for them to leave it this long.
constexpr auto kInUseWait = 5min;

std::string Quoted(std::string_view text) {
  std::string out;
  for (const char c : text) {
    if (c == '"' || c == '\\') out += '\\';
    out += c;
  }
  return out;
}

// What Steam writes for a game it has started installing but not downloaded (StateFlags 1026:
// update required, update started).
std::string Manifest(const std::string& appid, const AppInstallInfo& info) {
  return std::format(
      "\"AppState\"\n{{\n\t\"appid\"\t\t\"{}\"\n\t\"Universe\"\t\t\"1\"\n\t\"name\"\t\t\"{}\"\n"
      "\t\"StateFlags\"\t\t\"1026\"\n\t\"installdir\"\t\t\"{}\"\n\t\"LastUpdated\"\t\t\"0\"\n"
      "\t\"SizeOnDisk\"\t\t\"0\"\n\t\"buildid\"\t\t\"0\"\n\t\"AutoUpdateBehavior\"\t\t\"0\"\n"
      "\t\"AllowOtherDownloadsWhileRunning\"\t\t\"0\"\n\t\"ScheduledAutoUpdate\"\t\t\"0\"\n}}\n",
      appid, Quoted(info.name), Quoted(info.installdir));
}

bool SameLibrary(const fs::path& a, const fs::path& b) {
  std::error_code ec;
  return fs::weakly_canonical(a, ec).lexically_normal() ==
         fs::weakly_canonical(b, ec).lexically_normal();
}

Result<std::string> OpenDialog(const config::Config& config, const std::string& appid,
                               std::string_view why) {
  log::Info("installing Steam app {} through Steam's dialog: {}", appid, why);
  Command command;
  command.argv = SteamCommand(config);
  command.argv.push_back(std::format("steam://install/{}", appid));
  if (auto spawned = runner::SpawnReaped(command); !spawned)
    return std::unexpected(spawned.error());
  return std::string("dialog");
}

}  // namespace

namespace {
std::mutex picked_mutex;
std::map<std::string, fs::path> picked;
}  // namespace

void PickLibrary(const std::string& appid, const fs::path& library) {
  const std::lock_guard lock(picked_mutex);
  picked[appid] = library;
}

fs::path TakePickedLibrary(const std::string& appid) {
  const std::lock_guard lock(picked_mutex);
  const auto it = picked.find(appid);
  if (it == picked.end()) return {};
  fs::path library = std::move(it->second);
  picked.erase(it);
  return library;
}

std::vector<InstallLibrary> InstallLibraries(const config::Config& config) {
  std::vector<InstallLibrary> out;
  const auto root = FindSteamRoot(config);
  if (!root) return out;
  for (const fs::path& library : LibraryFolders(*root)) {
    std::error_code ec;
    if (!fs::is_directory(library / "steamapps", ec)) continue;  // a drive not mounted
    const fs::space_info space = fs::space(library, ec);
    out.push_back({library, ec ? -1 : static_cast<std::int64_t>(space.available)});
  }
  return out;
}

namespace {

std::int64_t Number(const VdfValue* value) {
  std::int64_t number = -1;
  if (value != nullptr && value->scalar)
    std::from_chars(value->scalar->data(), value->scalar->data() + value->scalar->size(), number);
  return number;
}

// The Steam Mira started just to download in the tray, by pid; "" once the user has it (opened its
// window, started a game, or started Steam themselves), when it stays as they have it.
std::mutex ours_mutex;
std::string ours;
std::atomic<int> following = 0;  // downloads Mira follows

std::string PidOf(const fs::path& pid_file) {
  std::string pid = files::ReadFile(pid_file).value_or("");
  std::erase_if(pid, [](char c) { return c < '0' || c > '9'; });
  return pid;
}

bool Ours(const fs::path& pid_file) {
  const std::lock_guard lock(ours_mutex);
  return !ours.empty() && PidOf(pid_file) == ours;
}

void SetOurs(std::string pid) {
  const std::lock_guard lock(ours_mutex);
  ours = std::move(pid);
}

// Kept while Steam is closed for a restart, so a mirad that stopped meanwhile (a crash, an update)
// starts it again as it was, and takes its manifest back, when it starts.
fs::path RestartNote() {
  return paths::RuntimeDir() / "mira-steam-restart.json";
}

void WriteRestartNote(const SteamSession& session, const fs::path& manifest,
                      const std::string& written) {
  const nlohmann::json note = {{"args", session.args},
                               {"main", static_cast<int>(session.main)},
                               {"big_picture", session.big_picture},
                               {"friends", session.friends},
                               {"manifest", manifest.string()},
                               {"written", written}};
  if (auto saved = WriteFileAtomic(RestartNote(), core::Dump(note), "note_write_failed"); !saved)
    log::Warn("couldn't keep a note of Steam's restart: {}", saved.error().message);
}

void DropRestartNote() {
  std::error_code ec;
  fs::remove(RestartNote(), ec);
}

// Closes the Steam Mira started just to download, once nothing shows it's needed: no window of
// its own open and no game.
void CloseIfOurs(const config::Config& config, const fs::path& pid_file) {
  if (following > 0 || !Ours(pid_file) || SteamWindowOpen() != false || SteamGameRunning(pid_file))
    return;
  log::Info("closing the Steam Mira started to download in");
  SetOurs("");
  Command shutdown;
  shutdown.argv = SteamCommand(config);
  shutdown.argv.push_back("-shutdown");
  (void)runner::SpawnReaped(shutdown);
}

class ScopeExit {
 public:
  explicit ScopeExit(std::function<void()> run) : run_(std::move(run)) {}
  ~ScopeExit() { run_(); }
  ScopeExit(const ScopeExit&) = delete;
  ScopeExit& operator=(const ScopeExit&) = delete;

 private:
  std::function<void()> run_;
};

// Follows Steam's download of the game through its manifest until it's installed.
Result<std::string> Follow(const config::Config& config, const fs::path& manifest,
                           const SteamProgress& progress) {
  constexpr auto kClosedFor = 60s;
  const fs::path pid_file = SteamPidFile(config);
  auto steam_seen = std::chrono::steady_clock::now();
  for (;;) {
    if (ThisTaskStop().stop_requested()) {
      if (!ThisTaskCancelled())
        return Err("shutting_down", "Mira closed while Steam was downloading it.",
                   "Steam goes on with it; the game shows up once Steam has installed it.");
      // Steam has no way to be told: its Downloads page can cancel it.
      Command downloads;
      downloads.argv = SteamCommand(config);
      downloads.argv.push_back("steam://open/downloads");
      (void)runner::SpawnReaped(downloads);
      return Err("cancelled", "Cancelled",
                 "Steam keeps downloading it; cancel it in Steam's Downloads, now open.");
    }
    const auto text = files::ReadFile(manifest);
    if (!text)
      return Err("steam_install_stopped", "Steam stopped installing it.",
                 "It was cancelled or uninstalled in Steam.");
    if (const auto parsed = ParseVdf(*text); parsed) {
      const std::int64_t flags = Number(parsed->Get({"appstate", "stateflags"}));
      // Fully installed (4) with nothing else going on (an update, validating, committing...);
      // running (64) aside.
      if (flags >= 0 && (flags & 4) != 0 && (flags & ~std::int64_t{4 | 64}) == 0)
        return std::string("quiet");
      progress(Number(parsed->Get({"appstate", "bytesdownloaded"})),
               Number(parsed->Get({"appstate", "bytestodownload"})));
    }
    // Closed meanwhile, Steam goes on when it starts again; Mira stops waiting.
    if (SteamRunning(pid_file)) {
      steam_seen = std::chrono::steady_clock::now();
    } else if (std::chrono::steady_clock::now() - steam_seen > kClosedFor) {
      return Err("steam_closed", "Steam was closed before it finished downloading the game.",
                 "Start Steam to finish it; the game shows up once Steam has installed it.");
    }
    std::this_thread::sleep_for(2s);
  }
}

// Writes the manifest and restarts Steam until its download starts; one at a time, as a second
// install's restart would cut the first's download short. `manifest` gets the file written.
Result<std::string> Start(const config::Config& config, const std::string& appid,
                          const fs::path& library, bool follow, fs::path& manifest_out) {
  // Waited for as long as cancelling it is still heard.
  static std::timed_mutex one_at_a_time;
  std::unique_lock lock(one_at_a_time, std::defer_lock);
  while (!lock.try_lock_for(1s)) {
    if (ThisTaskStop().stop_requested()) return Err("cancelled", "Cancelled");
  }
  if (appid.empty() || appid.find_first_not_of("0123456789") != std::string::npos)
    return Err("invalid_appid", std::format("\"{}\" isn't a Steam app id", appid));
  const auto root = FindSteamRoot(config);
  if (!root && !runner::FindOnPath("steam"))
    return Err("steam_not_found", "Steam isn't installed.", "Set up Steam from its source page.");
  if (!root) return OpenDialog(config, appid, "Steam's folder wasn't found");

  const std::vector<InstallLibrary> libraries = InstallLibraries(config);
  fs::path target;
  if (!library.empty()) {
    const auto it = std::ranges::find_if(
        libraries, [&](const InstallLibrary& known) { return SameLibrary(known.path, library); });
    if (it == libraries.end())
      return Err("unknown_library",
                 std::format("{} isn't one of Steam's libraries", library.string()),
                 "Pick one of the libraries Steam lists.");
    target = it->path;
  } else if (libraries.size() == 1) {
    target = libraries.front().path;
  } else {
    return OpenDialog(config, appid, "several libraries and none picked");
  }

  std::error_code ec;
  // A library on a drive that isn't there: writing into it would make folders where it mounts.
  if (!fs::is_directory(target / "steamapps", ec))
    return OpenDialog(config, appid, "the library's folder isn't there");
  // Already known to Steam (installed, or a download of its own): its dialog says what's next.
  for (const fs::path& known : LibraryFolders(*root)) {
    if (fs::exists(known / "steamapps" / std::format("appmanifest_{}.acf", appid), ec))
      return OpenDialog(config, appid, "Steam already has a manifest for it");
  }
  // The app cache also lists other accounts' packages: a game it lists that the signed-in account
  // doesn't own never starts downloading, and the dialog opens then.
  if (!OwnedInAppCache(*root, appid))
    return OpenDialog(config, appid, "not owned by the signed-in account");
  const auto info = InstallInfoFromAppCache(*root, appid);
  if (!info) return OpenDialog(config, appid, "the app cache doesn't name its folder");
  const auto plain = [](const std::string& text) {
    return std::ranges::none_of(text, [](unsigned char c) { return c < 0x20; });
  };
  if (info->installdir.find_first_of("/\\") != std::string::npos || info->installdir == "." ||
      info->installdir == ".." || !plain(info->installdir) || !plain(info->name))
    return OpenDialog(config, appid, "an unusual name or install folder");
  if (fs::exists(target / "steamapps" / "common" / info->installdir, ec))
    return OpenDialog(config, appid, "its folder is already there");
  if (const auto size = AppSizeFromAppCache(*root, appid); size && size->install_bytes > 0) {
    const auto chosen = std::ranges::find(libraries, target, &InstallLibrary::path);
    if (chosen != libraries.end() && chosen->free_bytes >= 0 &&
        chosen->free_bytes < size->install_bytes)
      return Err("not_enough_space",
                 std::format("{} needs {} MB free in {}", info->name,
                             size->install_bytes / (1024 * 1024), target.string()),
                 "Free up space, or pick another Steam library.");
  }
  // An earlier download's leftovers would look like this one starting.
  const fs::path downloading = target / "steamapps" / "downloading" / appid;
  if (fs::exists(downloading, ec))
    return OpenDialog(config, appid, "an earlier download of it is there");
  const fs::path pid_file = SteamPidFile(config);
  // Not while someone is using Steam: the restart waits for its windows to lose focus, before
  // anything is written. Still in use by then, its dialog asks instead of cutting them off.
  for (const auto until = std::chrono::steady_clock::now() + kInUseWait; SteamFocused();
       std::this_thread::sleep_for(2s)) {
    if (ThisTaskStop().stop_requested()) return Err("cancelled", "Cancelled");
    if (std::chrono::steady_clock::now() >= until)
      return OpenDialog(config, appid, "Steam stayed in use");
  }
  // Steam as it is now, right before anything changes.
  SteamSession session;
  if (SteamRunning(pid_file)) {
    session = ReadSession(pid_file);
    if (SteamGameRunning(pid_file))
      return OpenDialog(config, appid, "a Steam game is running, and Steam would restart");
    if (session.console) return OpenDialog(config, appid, "Steam is running as the session");
    // Its pid and windows are the sandbox's own: what it's doing can't be told for sure.
    if (IsFlatpak(*root)) return OpenDialog(config, appid, "Flatpak's Steam is running");
    if (FlatpakSteamRunning()) return OpenDialog(config, appid, "a second Steam is running");
    if (!SignsInByItself(*root))
      return OpenDialog(config, appid, "Steam wouldn't sign in again by itself after a restart");
  } else if (AnySteamProcess()) {
    // Another install's (Snap, Flatpak, a second one): its pid file isn't the one here.
    return OpenDialog(config, appid, "a Steam Mira can't follow is running");
  } else {
    session.args = {"-silent"};  // started just to download it, in the tray
    session.main = SteamWindow::Tray;
  }
  // A Steam Mira started just to download stays Mira's to close through the restart; the user's
  // stays theirs.
  bool adopt = (!session.running || Ours(pid_file)) && !IsFlatpak(*root);

  const fs::path manifest = target / "steamapps" / std::format("appmanifest_{}.acf", appid);
  manifest_out = manifest;
  const std::string written = Manifest(appid, *info);
  // Taken back only while it's still Mira's: once Steam rewrote it, the download is Steam's.
  const auto take_back = [&] {
    if (files::ReadFile(manifest) == written && !fs::remove(manifest, ec) && ec)
      log::Warn("couldn't take back {}: {}", manifest.string(), ec.message());
  };
  // However this ends, a tray Steam Mira started is closed again when it's no longer needed, and
  // remembered as Mira's while it is.
  bool needed = false;
  const ScopeExit settle([&] {
    if (!adopt || !SteamRunning(pid_file) || SteamWindowOpen() != false) {
      SetOurs("");
    } else if (needed) {
      SetOurs(PidOf(pid_file));
    } else {
      SetOurs(PidOf(pid_file));
      CloseIfOurs(config, pid_file);
    }
  });
  if (auto saved = WriteFileAtomic(manifest, written, "manifest_write_failed"); !saved) {
    log::Warn("couldn't write {}: {}", manifest.string(), saved.error().message);
    needed = true;  // for its dialog
    return OpenDialog(config, appid, "the library can't be written to");
  }

  // Steam reads new manifests when it starts. One that was running starts again as close to how
  // it was as Steam allows; one that wasn't starts in the tray.
  if (session.running) {
    std::string options;
    for (const std::string& arg : session.args) options += " " + arg;
    log::Info("restarting Steam to install app {} (options:{}{})", appid,
              options.empty() ? " none" : options, session.big_picture ? ", in Big Picture" : "");
    WriteRestartNote(session, manifest, written);
    Command shutdown;
    shutdown.argv = SteamCommand(config);
    shutdown.argv.push_back("-shutdown");
    if (auto spawned = runner::SpawnReaped(shutdown); !spawned) {
      DropRestartNote();
      take_back();
      needed = true;
      return OpenDialog(config, appid, "Steam couldn't be asked to close");
    }
    // Waited out even when cancelled: started again while closing, Steam would hand the start to
    // the closing instance and stay closed.
    bool cancelled = false;
    const auto until = std::chrono::steady_clock::now() + kShutdownWait;
    while (SteamRunning(pid_file) && std::chrono::steady_clock::now() < until) {
      cancelled = cancelled || ThisTaskStop().stop_requested();
      std::this_thread::sleep_for(1s);
    }
    if (SteamRunning(pid_file)) {
      // Still open, as it was. Should it close after all, it's started again as it was.
      DropRestartNote();
      take_back();
      needed = true;
      std::thread([config_steam = SteamCommand(config), pid_file, session] {
        for (const auto until = std::chrono::steady_clock::now() + 10min;
             std::chrono::steady_clock::now() < until; std::this_thread::sleep_for(2s)) {
          if (SteamRunning(pid_file)) continue;
          std::this_thread::sleep_for(5s);  // nor started by the user since
          if (!SteamRunning(pid_file)) StartAgain(config_steam, pid_file, session);
          return;
        }
      }).detach();
      return OpenDialog(config, appid, "Steam didn't close");
    }
    // Its browser's history is complete once it has closed.
    session.page = LastPage(*root, session.started);
    if (cancelled) {
      take_back();
      StartAgain(config, session);
      DropRestartNote();
      return Err("cancelled", "Cancelled");
    }
  }
  // Started by the user meanwhile: it's as they have it now, and theirs.
  if (SteamRunning(pid_file)) {
    adopt = false;
  } else {
    StartAgain(config, session);
  }
  DropRestartNote();

  // Started once Steam downloads it or takes the manifest over.
  const auto until = std::chrono::steady_clock::now() + kStartWait;
  while (std::chrono::steady_clock::now() < until) {
    const auto now = files::ReadFile(manifest);
    if (!now) {
      needed = true;  // for its dialog
      return OpenDialog(config, appid, "Steam dropped the manifest");
    }
    if (fs::exists(downloading, ec) || *now != written) {
      log::Info("Steam is downloading app {} into {}", appid, target.string());
      needed = true;
      if (follow) ++following;  // before anything else may close Steam
      return std::string("quiet");
    }
    if (ThisTaskStop().stop_requested()) {
      take_back();
      return Err("cancelled", "Cancelled");
    }
    std::this_thread::sleep_for(2s);
  }
  take_back();
  needed = true;  // for its dialog
  return OpenDialog(config, appid, "no download started");
}

}  // namespace

Result<std::string> InstallWithoutDialog(const config::Config& config, const std::string& appid,
                                         const fs::path& library, const SteamProgress& progress) {
  fs::path manifest;
  auto started = Start(config, appid, library, static_cast<bool>(progress), manifest);
  if (!started || *started != "quiet" || !progress) return started;
  const fs::path pid_file = SteamPidFile(config);
  const auto watched = [&](std::int64_t downloaded, std::int64_t total) {
    if (Ours(pid_file) && (SteamWindowOpen() != false || SteamGameRunning(pid_file))) SetOurs("");
    progress(downloaded, total);
  };
  auto followed = Follow(config, manifest, watched);
  // Closed again once nothing else needs it: no other download Mira follows, and still Mira's.
  // Not when mirad is stopping, which shouldn't cut Steam's download short.
  if (--following == 0 && (followed || followed.error().code != "shutting_down"))
    CloseIfOurs(config, pid_file);
  return followed;
}

void RecoverSteamRestart(const config::Config& config) {
  const auto text = files::ReadFile(RestartNote());
  if (!text) return;
  DropRestartNote();
  const nlohmann::json note = core::ParseJsonTail(*text);
  if (!note.is_object()) return;
  const fs::path manifest = core::JsonString(note, "manifest");
  if (!manifest.empty() && files::ReadFile(manifest) == core::JsonString(note, "written")) {
    std::error_code ec;
    fs::remove(manifest, ec);
  }
  if (SteamRunning(SteamPidFile(config))) return;
  SteamSession session;
  session.running = true;
  session.args = core::JsonStrings(core::JsonArray(note, "args"));
  const auto main = core::JsonInt(note, "main");
  if (main >= 0 && main <= static_cast<int>(SteamWindow::Minimized))
    session.main = static_cast<SteamWindow>(main);
  session.big_picture = core::JsonBool(note, "big_picture");
  session.friends = core::JsonBool(note, "friends");
  log::Info("starting Steam again, closed for an install when Mira stopped");
  StartAgain(config, session);
}

}  // namespace mira::steam
