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
// starts it again as it was, and takes an install's manifest back, when it starts.
fs::path RestartNote() {
  return paths::RuntimeDir() / "mira-steam-restart.json";
}

void WriteRestartNote(const SteamSession& session, const nlohmann::json& extra) {
  nlohmann::json note = {{"args", session.args},
                         {"main", static_cast<int>(session.main)},
                         {"big_picture", session.big_picture},
                         {"friends", session.friends}};
  if (extra.is_object()) note.update(extra);
  if (auto saved = WriteFileAtomic(RestartNote(), core::Dump(note), "note_write_failed"); !saved)
    log::Warn("couldn't keep a note of Steam's restart: {}", saved.error().message);
}

void DropRestartNote() {
  std::error_code ec;
  fs::remove(RestartNote(), ec);
}

void ShutDown(const config::Config& config) {
  Command shutdown;
  shutdown.argv = SteamCommand(config);
  shutdown.argv.push_back("-shutdown");
  (void)runner::SpawnReaped(shutdown);
}

// Closes the Steam Mira started just to download, once nothing shows it's needed: no window of
// its own open and no game.
void CloseIfOurs(const config::Config& config, const fs::path& pid_file) {
  if (following > 0 || !Ours(pid_file) || SteamWindowOpen() != false || SteamGameRunning(pid_file))
    return;
  log::Info("closing the Steam Mira started to download in");
  SetOurs("");
  ShutDown(config);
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

// Restarts one at a time: a second would cut the first's short. `cancellable`: given up when the
// task is stopped while waiting (not for one already cancelled, which is undoing something).
std::optional<std::unique_lock<std::timed_mutex>> LockRestarts(bool cancellable) {
  static std::timed_mutex restarts;
  std::unique_lock lock(restarts, std::defer_lock);
  while (!lock.try_lock_for(1s)) {
    if (cancellable && ThisTaskStop().stop_requested()) return std::nullopt;
  }
  return lock;
}

// Why closing and starting the running Steam again isn't safe now ("" when it is), with `session`
// read as Steam is, right before. Waits first while someone is using Steam. "cancelled" when
// `cancellable` and the task was stopped meanwhile.
std::string RestartBlocker(const fs::path& root, const fs::path& pid_file, SteamSession& session,
                           bool cancellable) {
  for (const auto until = std::chrono::steady_clock::now() + kInUseWait; SteamFocused();
       std::this_thread::sleep_for(2s)) {
    if (cancellable && ThisTaskStop().stop_requested()) return "cancelled";
    if (std::chrono::steady_clock::now() >= until) return "Steam stayed in use";
  }
  if (!SteamRunning(pid_file)) {
    session = {};
    // Another install's (Snap, Flatpak, a second one): its pid file isn't the one here.
    return AnySteamProcess() ? "a Steam Mira can't follow is running" : "";
  }
  session = ReadSession(pid_file);
  if (SteamGameRunning(pid_file)) return "a Steam game is running, and Steam would restart";
  if (session.console) return "Steam is running as the session";
  // Its pid and windows are the sandbox's own: what it's doing can't be told for sure.
  if (IsFlatpak(root)) return "Flatpak's Steam is running";
  if (FlatpakSteamRunning()) return "a second Steam is running";
  if (!SignsInByItself(root)) return "Steam wouldn't sign in again by itself after a restart";
  return "";
}

enum class Restart { kDone, kDidntClose, kCancelled };

// Closes the running Steam in `session`, runs `while_closed`, and starts Steam again as it was
// (unless the user started it meanwhile: `user_started`). `note` goes into the restart note.
Restart RestartAround(const config::Config& config, const fs::path& root, const fs::path& pid_file,
                      SteamSession& session, const std::function<void()>& while_closed,
                      bool cancellable, const nlohmann::json& note, bool& user_started) {
  std::string options;
  for (const std::string& arg : session.args) options += " " + arg;
  log::Info("restarting Steam (options:{}{})", options.empty() ? " none" : options,
            session.big_picture ? ", in Big Picture" : "");
  WriteRestartNote(session, note);
  Command shutdown;
  shutdown.argv = SteamCommand(config);
  shutdown.argv.push_back("-shutdown");
  if (auto spawned = runner::SpawnReaped(shutdown); !spawned) {
    DropRestartNote();
    return Restart::kDidntClose;
  }
  // Waited out even when cancelled: started again while closing, Steam would hand the start to
  // the closing instance and stay closed.
  bool cancelled = false;
  const auto until = std::chrono::steady_clock::now() + kShutdownWait;
  while (SteamRunning(pid_file) && std::chrono::steady_clock::now() < until) {
    cancelled = cancelled || (cancellable && ThisTaskStop().stop_requested());
    std::this_thread::sleep_for(1s);
  }
  if (SteamRunning(pid_file)) {
    // Still open, as it was. Should it close after all, it's started again as it was.
    DropRestartNote();
    std::thread([steam = SteamCommand(config), pid_file, session] {
      for (const auto until = std::chrono::steady_clock::now() + 10min;
           std::chrono::steady_clock::now() < until; std::this_thread::sleep_for(2s)) {
        if (SteamRunning(pid_file)) continue;
        std::this_thread::sleep_for(5s);  // nor started by the user since
        if (!SteamRunning(pid_file)) StartAgain(steam, pid_file, session);
        return;
      }
    }).detach();
    return Restart::kDidntClose;
  }
  // Its browser's history is complete once it has closed.
  session.page = LastPage(root, session.started);
  if (!cancelled) while_closed();
  // Started by the user meanwhile: it's as they have it now.
  user_started = SteamRunning(pid_file);
  if (!user_started) StartAgain(config, session);
  DropRestartNote();
  return cancelled ? Restart::kCancelled : Restart::kDone;
}

void RemoveAll(const fs::path& path) {
  std::error_code ec;
  if (fs::remove_all(path, ec) == static_cast<std::uintmax_t>(-1) || ec)
    log::Warn("couldn't remove {}: {}", path.string(), ec.message());
}

// What Steam keeps of a game in a library, to remove: its manifest, files, a download under way,
// shader cache and Workshop items; its prefix (compatdata) too when `prefix`.
void RemoveGame(const fs::path& library, const std::string& appid, const std::string& installdir,
                bool prefix) {
  const fs::path steamapps = library / "steamapps";
  RemoveAll(steamapps / std::format("appmanifest_{}.acf", appid));
  if (!installdir.empty()) RemoveAll(steamapps / "common" / installdir);
  RemoveAll(steamapps / "downloading" / appid);
  RemoveAll(steamapps / "temp" / appid);
  RemoveAll(steamapps / "shadercache" / appid);
  RemoveAll(steamapps / "workshop" / "content" / appid);
  RemoveAll(steamapps / "workshop" / std::format("appworkshop_{}.acf", appid));
  if (prefix) RemoveAll(steamapps / "compatdata" / appid);
}

// A manifest's install folder, when it's a plain folder name.
std::string InstallDirOf(const fs::path& manifest) {
  const auto text = files::ReadFile(manifest);
  const auto parsed = text ? ParseVdf(*text) : Result<VdfValue>(std::unexpected(Error{}));
  const VdfValue* dir = parsed ? parsed->Get({"appstate", "installdir"}) : nullptr;
  if (dir == nullptr || !dir->scalar) return "";
  const std::string& name = *dir->scalar;
  if (name.empty() || name == "." || name == ".." ||
      name.find_first_of("/\\") != std::string::npos ||
      std::ranges::any_of(name, [](unsigned char c) { return c < 0x20; }))
    return "";
  return name;
}

void OpenUninstall(const config::Config& config, const std::string& appid, std::string_view why) {
  log::Info("uninstalling Steam app {} through Steam's prompt: {}", appid, why);
  Command command;
  command.argv = SteamCommand(config);
  command.argv.push_back(std::format("steam://uninstall/{}", appid));
  (void)runner::SpawnReaped(command);
}

struct Removal {
  fs::path library;
  std::string appid;
  std::string installdir;
  bool prefix = false;
};

// Removes games from Steam with Steam closed meanwhile, in one restart (Steam started again as it
// was, or left closed when it was Mira's own, needed for nothing else). Steam's own uninstall
// prompt asks for each when closing it isn't safe now. "quiet" or "prompt".
std::string RemoveWithSteamClosed(const config::Config& config, const std::vector<Removal>& games) {
  const auto lock = LockRestarts(false);
  const auto remove = [&games] {
    for (const Removal& game : games)
      RemoveGame(game.library, game.appid, game.installdir, game.prefix);
  };
  const auto prompt = [&](std::string_view why) {
    for (const Removal& game : games) OpenUninstall(config, game.appid, why);
    return std::string("prompt");
  };
  const auto root = FindSteamRoot(config);
  if (!root) {
    remove();
    return "quiet";
  }
  const fs::path pid_file = SteamPidFile(config);
  // Mira's own tray Steam, downloading nothing else Mira follows: closed for good.
  if (Ours(pid_file) && following == 0 && SteamWindowOpen() == false) {
    SetOurs("");
    ShutDown(config);
    for (const auto until = std::chrono::steady_clock::now() + kShutdownWait;
         SteamRunning(pid_file) && std::chrono::steady_clock::now() < until;)
      std::this_thread::sleep_for(1s);
  }
  SteamSession session;
  if (const std::string blocker = RestartBlocker(*root, pid_file, session, false); !blocker.empty())
    return prompt(blocker);
  if (!session.running) {
    remove();
    return "quiet";
  }
  const bool was_ours = Ours(pid_file);
  bool user_started = false;
  if (RestartAround(config, *root, pid_file, session, remove, false, {}, user_started) ==
      Restart::kDidntClose)
    return prompt("Steam didn't close");
  if (was_ours && !user_started) {
    // Its tray Steam again, still Mira's once it's up.
    for (const auto until = std::chrono::steady_clock::now() + 30s;
         !SteamRunning(pid_file) && std::chrono::steady_clock::now() < until;)
      std::this_thread::sleep_for(1s);
    if (SteamRunning(pid_file)) SetOurs(PidOf(pid_file));
  }
  return "quiet";
}

std::uintmax_t TreeSize(const fs::path& root) {
  std::uintmax_t total = 0;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code size_ec;
    if (it->is_regular_file(size_ec)) total += it->file_size(size_ec);
  }
  return total;
}

// Follows Steam's download of the game until it's installed ("quiet"), or until Steam is closed or
// the download stalls, when it's left to Steam to finish ("handed"). Steam writes its counts into
// the manifest only now and then, so the download folder's growth is followed between those.
Result<std::string> Follow(const config::Config& config, const fs::path& manifest,
                           const std::string& appid, const SteamProgress& progress) {
  constexpr auto kClosedFor = 60s;
  constexpr auto kStalledFor = 30min;  // paused, offline or out of space
  const fs::path pid_file = SteamPidFile(config);
  const fs::path downloading = manifest.parent_path() / "downloading" / appid;
  auto steam_seen = std::chrono::steady_clock::now();
  auto moved_at = steam_seen;
  std::int64_t shown = 0;  // never back: the folder empties as Steam moves its files in place
  std::int64_t last_flags = -1;
  for (;;) {
    if (ThisTaskStop().stop_requested())
      return ThisTaskCancelled()
                 ? Err("cancelled", "Cancelled")
                 : Err("shutting_down", "Mira closed while Steam was downloading it.",
                       "Steam goes on with it; the game shows up once Steam has installed it.");
    const auto text = files::ReadFile(manifest);
    if (!text)
      return Err("steam_install_stopped", "Steam stopped installing it.",
                 "It was cancelled or uninstalled in Steam.");
    if (const auto parsed = ParseVdf(*text); parsed) {
      const auto field = [&](std::string_view key) {
        return Number(parsed->Get({"appstate", key}));
      };
      const std::int64_t flags = field("stateflags");
      if (flags != last_flags) moved_at = std::chrono::steady_clock::now();
      last_flags = flags;
      // Fully installed (4) with nothing else going on (an update, validating, committing...);
      // running (64) aside.
      if (flags >= 0 && (flags & 4) != 0 && (flags & ~std::int64_t{4 | 64}) == 0)
        return std::string("quiet");
      // What's written to disk, of what will be: what the user waits on.
      std::int64_t total = field("bytestostage");
      std::int64_t done = field("bytesstaged");
      if (total <= 0) {
        total = field("bytestodownload");
        done = field("bytesdownloaded");
      } else {
        done = std::max(done, static_cast<std::int64_t>(TreeSize(downloading)));
      }
      if (total > 0) {
        const std::int64_t now = std::clamp(std::max(shown, done), std::int64_t{0}, total);
        if (now != shown) moved_at = std::chrono::steady_clock::now();
        shown = now;
        progress(shown, total);
      } else {
        progress(0, -1);
      }
    }
    // Closed meanwhile, Steam goes on when it starts again; Mira stops waiting.
    if (SteamRunning(pid_file)) {
      steam_seen = std::chrono::steady_clock::now();
    } else if (std::chrono::steady_clock::now() - steam_seen > kClosedFor) {
      log::Info("leaving Steam app {} to Steam: Steam was closed", appid);
      return std::string("handed");
    }
    if (std::chrono::steady_clock::now() - moved_at > kStalledFor) {
      log::Info("leaving Steam app {} to Steam: its download hasn't moved in 30 minutes", appid);
      return std::string("handed");
    }
    std::this_thread::sleep_for(2s);
  }
}

// Writes the manifest and has Steam read it (restarted as it was, or started in the tray), until
// its download starts. `manifest` gets the file written.
Result<std::string> Start(const config::Config& config, const std::string& appid,
                          const fs::path& library, bool follow, fs::path& manifest_out) {
  const auto lock = LockRestarts(true);
  if (!lock) return Err("cancelled", "Cancelled");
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
  // Steam as it is now, right before anything changes.
  SteamSession session;
  if (const std::string blocker = RestartBlocker(*root, pid_file, session, true);
      blocker == "cancelled") {
    return Err("cancelled", "Cancelled");
  } else if (!blocker.empty()) {
    return OpenDialog(config, appid, blocker);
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
  bool saved = true;
  const auto write = [&] {
    if (auto done = WriteFileAtomic(manifest, written, "manifest_write_failed"); !done) {
      log::Warn("couldn't write {}: {}", manifest.string(), done.error().message);
      saved = false;
    }
  };

  // Steam reads new manifests when it starts: written while it's closed, and it starts again as
  // close to how it was as Steam allows. One that wasn't running starts in the tray.
  log::Info("installing Steam app {} without Steam's dialog", appid);
  if (session.running) {
    bool user_started = false;
    const Restart restart =
        RestartAround(config, *root, pid_file, session, write, true,
                      {{"manifest", manifest.string()}, {"written", written}}, user_started);
    if (user_started) adopt = false;
    if (restart == Restart::kDidntClose) {
      needed = true;
      return OpenDialog(config, appid, "Steam didn't close");
    }
    if (restart == Restart::kCancelled) return Err("cancelled", "Cancelled");
  } else {
    write();
    if (saved) StartAgain(config, session);
  }
  if (!saved) {
    needed = true;  // for its dialog
    return OpenDialog(config, appid, "the library can't be written to");
  }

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
  auto followed = Follow(config, manifest, appid, watched);
  --following;
  if (!followed && followed.error().code == "cancelled") {
    // Undone: what Steam has downloaded goes with the manifest, which Mira's install started (its
    // folder wasn't there before).
    const std::string installdir = InstallDirOf(manifest);
    if (RemoveWithSteamClosed(
            config, {{manifest.parent_path().parent_path(), appid, installdir, false}}) == "prompt")
      return Err("cancelled", "Cancelled", "Steam asks to remove what it downloaded.");
    return followed;
  }
  // Closed again once nothing else needs it: no other download Mira follows, and still Mira's.
  // Not when mirad is stopping or the download is left to Steam, which shouldn't cut it short.
  if (followed ? *followed != "handed" : followed.error().code != "shutting_down")
    CloseIfOurs(config, pid_file);
  return followed;
}

Result<std::string> UninstallWithoutDialog(const config::Config& config,
                                           const std::vector<std::string>& appids) {
  for (const std::string& appid : appids) {
    if (appid.empty() || appid.find_first_not_of("0123456789") != std::string::npos)
      return Err("invalid_appid", std::format("\"{}\" isn't a Steam app id", appid));
  }
  const auto root = FindSteamRoot(config);
  if (!root) return Err("steam_not_found", "Steam isn't installed.");
  std::vector<Removal> games;
  bool prompted = false;
  for (const std::string& appid : appids) {
    bool found = false;
    for (const fs::path& library : LibraryFolders(*root)) {
      const fs::path manifest = library / "steamapps" / std::format("appmanifest_{}.acf", appid);
      std::error_code ec;
      if (!fs::exists(manifest, ec)) continue;
      found = true;
      if (const std::string installdir = InstallDirOf(manifest); !installdir.empty()) {
        games.push_back({library, appid, installdir, true});
      } else {
        OpenUninstall(config, appid, "its manifest doesn't name a plain folder");
        prompted = true;
      }
      break;
    }
    if (!found) {
      OpenUninstall(config, appid, "no manifest found for it");
      prompted = true;
    }
  }
  if (!games.empty() && RemoveWithSteamClosed(config, games) == "prompt") prompted = true;
  return std::string(prompted ? "prompt" : "quiet");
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
  log::Info("starting Steam again, closed for a restart when Mira stopped");
  StartAgain(config, session);
}

}  // namespace mira::steam
