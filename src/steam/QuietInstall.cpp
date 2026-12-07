#include "steam/QuietInstall.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <format>
#include <map>
#include <mutex>
#include <thread>

#include "core/AtomicFile.h"
#include "core/Command.h"
#include "core/Files.h"
#include "core/Lane.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "runner/Exec.h"
#include "steam/AppCache.h"
#include "steam/FriendsStatus.h"
#include "steam/SteamDetector.h"
#include "steam/Vdf.h"

namespace mira::steam {
namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;

// Steam starts slowly, signs in, then reads its libraries: a download has this long to begin.
constexpr auto kStartWait = 180s;
constexpr auto kShutdownWait = 60s;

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

// Whether a game Steam started is running: restarting Steam would end it.
bool SteamGameRunning() {
  std::error_code ec;
  for (fs::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
    const std::string pid = it->path().filename().string();
    if (pid.empty() || pid.find_first_not_of("0123456789") != std::string::npos) continue;
    const auto environ = files::ReadFile(it->path() / "environ");
    if (!environ) continue;
    const std::string all = std::string(1, '\0') + *environ;
    const auto at = all.find(std::string(1, '\0') + "SteamAppId=");
    if (at == std::string::npos) continue;
    const auto value = at + 12;
    const auto end_at = all.find('\0', value);
    const std::string appid = all.substr(value, end_at - value);
    if (!appid.empty() && appid != "0") return true;
  }
  return false;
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
                          const fs::path& library, fs::path& manifest_out) {
  static std::mutex one_at_a_time;
  const std::lock_guard lock(one_at_a_time);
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

  // Already known to Steam (installed, or a download of its own): its dialog says what's next.
  std::error_code ec;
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
  if (SteamGameRunning())
    return OpenDialog(config, appid, "a Steam game is running, and Steam would restart");

  const fs::path manifest = target / "steamapps" / std::format("appmanifest_{}.acf", appid);
  manifest_out = manifest;
  const std::string written = Manifest(appid, *info);
  // Taken back only while it's still Mira's: once Steam rewrote it, the download is Steam's.
  const auto take_back = [&] {
    if (files::ReadFile(manifest) == written && !fs::remove(manifest, ec) && ec)
      log::Warn("couldn't take back {}: {}", manifest.string(), ec.message());
  };
  if (auto saved = WriteFileAtomic(manifest, written, "manifest_write_failed"); !saved)
    return std::unexpected(saved.error());

  // Steam reads new manifests when it starts.
  const fs::path pid_file = SteamPidFile(config);
  if (SteamRunning(pid_file)) {
    Command shutdown;
    shutdown.argv = SteamCommand(config);
    shutdown.argv.push_back("-shutdown");
    if (auto spawned = runner::SpawnReaped(shutdown); !spawned) {
      take_back();
      return OpenDialog(config, appid, "Steam couldn't be asked to close");
    }
    const auto until = std::chrono::steady_clock::now() + kShutdownWait;
    while (SteamRunning(pid_file) && std::chrono::steady_clock::now() < until) {
      if (ThisTaskStop().stop_requested()) {
        take_back();
        // It may be closing already: started again, as it was.
        Command again;
        again.argv = SteamCommand(config);
        again.argv.push_back("-silent");
        (void)runner::SpawnReaped(again);
        return Err("cancelled", "Cancelled");
      }
      std::this_thread::sleep_for(1s);
    }
    if (SteamRunning(pid_file)) {
      take_back();
      return OpenDialog(config, appid, "Steam didn't close");
    }
  }
  Command start;
  start.argv = SteamCommand(config);
  start.argv.push_back("-silent");
  if (auto spawned = runner::SpawnReaped(start); !spawned) {
    take_back();
    return std::unexpected(spawned.error());
  }

  // Started once Steam downloads it or takes the manifest over.
  const auto until = std::chrono::steady_clock::now() + kStartWait;
  while (std::chrono::steady_clock::now() < until) {
    const auto now = files::ReadFile(manifest);
    if (!now) return OpenDialog(config, appid, "Steam dropped the manifest");
    if (fs::exists(downloading, ec) || *now != written) {
      log::Info("Steam is downloading app {} into {}", appid, target.string());
      return std::string("quiet");
    }
    if (ThisTaskStop().stop_requested()) {
      take_back();
      return Err("cancelled", "Cancelled");
    }
    std::this_thread::sleep_for(2s);
  }
  take_back();
  return OpenDialog(config, appid, "no download started");
}

}  // namespace

Result<std::string> InstallWithoutDialog(const config::Config& config, const std::string& appid,
                                         const fs::path& library, const SteamProgress& progress) {
  fs::path manifest;
  auto started = Start(config, appid, library, manifest);
  if (!started || *started != "quiet" || !progress) return started;
  return Follow(config, manifest, progress);
}

}  // namespace mira::steam
