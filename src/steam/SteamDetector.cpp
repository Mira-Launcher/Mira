#include "steam/SteamDetector.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <climits>
#include <map>
#include <set>

#include "core/Files.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "runner/Exec.h"
#include "steam/AppCache.h"
#include "steam/Vdf.h"

namespace mira::steam {
namespace {
namespace fs = std::filesystem;

// Steamworks Common Redistributables: Valve's redistributable bundler, not a game.
constexpr std::string_view kRedistAppId = "228980";
// The anti-cheat runtimes Proton games pull in.
constexpr std::array<std::string_view, 2> kToolDirs = {"Proton EasyAntiCheat Runtime",
                                                       "Proton BattlEye Runtime"};

// A VDF leaf as a number; 0 when missing or not one.
std::int64_t ParseInt64(const VdfValue* value) {
  std::int64_t number = 0;
  if (value == nullptr || !value->scalar) return 0;
  const std::string& text = *value->scalar;
  if (std::from_chars(text.data(), text.data() + text.size(), number).ec != std::errc()) return 0;
  return number;
}

// The SteamID64 of the account Accounts() lists first; empty when there is none.
std::string LastSignedIn(const fs::path& steam_root) {
  const std::vector<SteamAccount> accounts = Accounts(steam_root);
  return accounts.empty() ? std::string() : accounts.front().steamid64;
}

// True if `install_dir` looks like a compatibility tool (Proton, Steam Linux
// Runtime) rather than a game: it ships its own "proton" launcher script or
// a runtime entry point at its top level. Structural, not name-matched, so
// it doesn't need updating as new Proton/runtime versions ship.
bool LooksLikeSteamTooling(const fs::path& install_dir) {
  std::error_code ec;
  if (fs::exists(install_dir / "proton", ec)) return true;
  if (fs::exists(install_dir / "_v2-entry-point", ec)) return true;
  return false;
}

// Flathub's Steam keeps its whole tree in its app data folder.
constexpr std::string_view kFlatpakApp = "com.valvesoftware.Steam";

fs::path FlatpakDir() {
  return paths::Home() / ".var/app" / kFlatpakApp;
}

}  // namespace

bool IsFlatpak(const fs::path& root) {
  const fs::path relative = root.lexically_normal().lexically_relative(FlatpakDir());
  return !relative.empty() && *relative.begin() != "..";
}

std::optional<fs::path> FindSteamRoot(const config::Config& config) {
  std::vector<fs::path> candidates;
  if (const fs::path configured = config.GetPath("steam.root"); !configured.empty()) {
    candidates.push_back(configured);
  }
  candidates.push_back(paths::Expand("~/.steam/steam"));
  candidates.push_back(paths::Expand("~/.local/share/Steam"));
  candidates.push_back(FlatpakDir() / ".local/share/Steam");
  candidates.push_back(paths::Expand("~/snap/steam/common/.local/share/Steam"));

  std::error_code ec;
  for (const fs::path& candidate : candidates) {
    if (fs::is_directory(candidate / "steamapps", ec)) return candidate;
  }
  return std::nullopt;
}

std::vector<std::string> SteamCommand(const config::Config& config) {
  const auto root = FindSteamRoot(config);
  if (root && IsFlatpak(*root) && runner::FindOnPath("flatpak"))
    return {"flatpak", "run", std::string(kFlatpakApp)};
  return {"steam"};
}

fs::path SteamPidFile(const config::Config& config) {
  const auto root = FindSteamRoot(config);
  return (root && IsFlatpak(*root) ? FlatpakDir() : paths::Home()) / ".steam" / "steam.pid";
}

std::vector<SteamAccount> Accounts(const fs::path& steam_root) {
  const auto text = files::ReadFile(steam_root / "config" / "loginusers.vdf");
  if (!text) return {};
  const auto parsed = ParseVdf(*text);
  const VdfValue* users = parsed ? parsed->Get({"users"}) : nullptr;
  if (users == nullptr) return {};
  std::vector<std::pair<std::int64_t, SteamAccount>> found;
  for (const auto& [id, user] : users->children) {
    const auto field = [&user](const char* key) {
      const VdfValue* value = user.Get({key});
      return value != nullptr && value->scalar ? *value->scalar : std::string();
    };
    SteamAccount account{id, field("AccountName"), field("PersonaName"),
                         field("MostRecent") == "1"};
    found.emplace_back(account.most_recent ? INT64_MAX : ParseInt64(user.Get({"Timestamp"})),
                       std::move(account));
  }
  std::ranges::stable_sort(found, std::greater<>(), &decltype(found)::value_type::first);
  std::vector<SteamAccount> accounts;
  for (auto& [stamp, account] : found) accounts.push_back(std::move(account));
  return accounts;
}

bool NeedsSignIn(const fs::path& steam_root) {
  const auto text = files::ReadFile(steam_root / "config" / "loginusers.vdf");
  if (!text) return true;
  const auto parsed = ParseVdf(*text);
  const VdfValue* users = parsed ? parsed->Get({"users"}) : nullptr;
  if (users == nullptr) return true;
  const auto flag = [](const VdfValue& user, const char* key) {
    const VdfValue* value = user.Get({key});
    return value != nullptr && value->scalar && *value->scalar == "1";
  };
  return std::ranges::none_of(users->children, [&](const auto& entry) {
    return flag(entry.second, "MostRecent") && flag(entry.second, "RememberPassword");
  });
}

std::vector<fs::path> LibraryFolders(const fs::path& steam_root) {
  // steam_root is very commonly a symlink to one of the paths
  // libraryfolders.vdf itself lists (~/.steam/steam -> ~/.local/share/Steam
  // is the standard layout), de-duplicated by what they resolve to on
  // disk, not by string equality, or every app in the default library gets
  // listed twice.
  std::error_code ec;
  std::vector<fs::path> folders = {steam_root};
  std::vector<fs::path> resolved = {fs::weakly_canonical(steam_root, ec)};

  const auto text = files::ReadFile(steam_root / "steamapps" / "libraryfolders.vdf");
  if (!text) return folders;
  const auto parsed = ParseVdf(*text);
  if (!parsed) return folders;

  const VdfValue* root = parsed->Get({"libraryfolders"});
  if (root == nullptr || !root->IsObject()) return folders;

  for (const auto& [key, entry] : root->children) {
    const VdfValue* path = entry.Get({"path"});
    if (path == nullptr || !path->scalar) continue;
    const fs::path candidate(*path->scalar);
    const fs::path canonical = fs::weakly_canonical(candidate, ec);
    if (!ec && std::ranges::find(resolved, canonical) != resolved.end()) continue;
    folders.push_back(candidate);
    resolved.push_back(canonical);
  }
  return folders;
}

std::optional<ProtonCompatInfo> ResolveProtonCompatInfo(const fs::path& compat_data_dir) {
  const auto text = files::ReadFile(compat_data_dir / "config_info");
  if (!text) return std::nullopt;

  // config_info is line-oriented, not VDF. Line 2 (0-indexed 1) is the
  // compat tool's own "files/share/fonts/" directory: three parent_path()
  // calls off of it (fonts -> share -> files -> the tool's own root, where
  // its "proton" script lives) is the same resolution Proton-adjacent tools
  // (protontricks and others) use, since Steam doesn't expose this any other
  // way short of parsing its own C++ source. Line 4 (0-indexed 3) is the
  // Steam client install path Steam itself passed as
  // STEAM_COMPAT_CLIENT_INSTALL_PATH, and reusing it verbatim means Proton
  // sees exactly the same environment Steam gave it.
  const std::vector<std::string> lines = strings::Split(*text, '\n');
  if (lines.size() < 4) return std::nullopt;

  // A trailing '/' makes std::filesystem::path treat the last component as
  // an empty pseudo-element, so parent_path() needs one extra call to get
  // past it, so it is stripped explicitly instead, so "fonts -> share -> files ->
  // tool root" is exactly three parent_path() calls, not a fragile four.
  std::string trimmed = strings::Trim(lines[1]);
  while (!trimmed.empty() && trimmed.back() == '/') trimmed.pop_back();
  fs::path fonts_dir(trimmed);
  if (fonts_dir.empty()) return std::nullopt;
  const fs::path tool_root = fonts_dir.parent_path().parent_path().parent_path();
  const fs::path proton = tool_root / "proton";

  std::error_code ec;
  if (!fs::exists(proton, ec)) return std::nullopt;

  const fs::path client_install_path(strings::Trim(lines[3]));
  if (client_install_path.empty()) return std::nullopt;

  return ProtonCompatInfo{.proton_path = proton, .client_install_path = client_install_path};
}

std::vector<SteamApp> ListApps(const fs::path& steam_root) {
  std::vector<SteamApp> apps;
  std::map<std::string, std::int64_t> updated_at;  // appid -> its kept manifest's LastUpdated
  // The Proton picked per game in Steam's settings, by appid.
  std::set<std::string> picked_proton;
  if (const auto text = files::ReadFile(steam_root / "config" / "config.vdf")) {
    const auto parsed = ParseVdf(*text);
    const VdfValue* mapping =
        parsed
            ? parsed->Get({"InstallConfigStore", "Software", "Valve", "Steam", "CompatToolMapping"})
            : nullptr;
    if (mapping != nullptr) {
      for (const auto& [appid, entry] : mapping->children) {
        const VdfValue* name = entry.Get({"name"});
        if (name != nullptr && name->scalar && !name->scalar->empty()) picked_proton.insert(appid);
      }
    }
  }

  for (const fs::path& library : LibraryFolders(steam_root)) {
    const fs::path steamapps = library / "steamapps";
    std::error_code ec;
    if (!fs::is_directory(steamapps, ec)) continue;

    // Listed without throwing, as a drive unplugged mid-scan would.
    for (const fs::path& entry : paths::ListDir(steamapps)) {
      const std::string filename = entry.filename().string();
      if (!filename.starts_with("appmanifest_") || !filename.ends_with(".acf")) continue;

      const auto text = files::ReadFile(entry);
      if (!text) continue;
      const auto parsed = ParseVdf(*text);
      if (!parsed) continue;

      const VdfValue* state = parsed->Get({"appstate"});
      if (state == nullptr) continue;
      const VdfValue* appid = state->Get({"appid"});
      const VdfValue* name = state->Get({"name"});
      const VdfValue* installdir = state->Get({"installdir"});
      if (appid == nullptr || !appid->scalar || installdir == nullptr || !installdir->scalar)
        continue;
      if (*appid->scalar == kRedistAppId || std::ranges::contains(kToolDirs, *installdir->scalar))
        continue;
      // Still downloading or never finished: Steam sets bit 4 (fully installed) once it's whole.
      const VdfValue* flags = state->Get({"StateFlags"});
      if (flags == nullptr || !flags->scalar) continue;
      int value = 0;
      std::from_chars(flags->scalar->data(), flags->scalar->data() + flags->scalar->size(), value);
      if ((value & 4) == 0) continue;
      if (name && name->scalar && name->scalar->starts_with("Steam Linux Runtime")) continue;
      const fs::path install_rel = fs::path(*installdir->scalar).lexically_normal();
      if (install_rel.is_absolute() || install_rel.empty() || install_rel == "." ||
          *install_rel.begin() == "..")
        continue;

      SteamApp app;
      app.appid = *appid->scalar;
      app.name = name && name->scalar ? *name->scalar : app.appid;
      app.install_dir = steamapps / "common" / *installdir->scalar;
      app.steam_root = steam_root;
      app.library_root = library;
      // Update required (2) is queued until Steam starts it (update started 1024, running 256).
      app.updating = (value & (256 | 1024)) != 0;
      app.update_waiting = (value & 2) != 0 && !app.updating;

      if (!fs::is_directory(app.install_dir, ec))
        continue;  // manifest with no actual content on disk
      if (LooksLikeSteamTooling(app.install_dir)) continue;

      app.compat_data_dir = steamapps / "compatdata" / app.appid;
      // Steam also leaves an empty compatdata folder for some native games; only a prefix in it
      // (pfx, or Proton's version file) means the game runs through Proton.
      app.is_native = !fs::is_directory(app.compat_data_dir / "pfx", ec) &&
                      !fs::exists(app.compat_data_dir / "version", ec);
      if (app.is_native) {
        // Never launched, so no prefix yet: a game Valve maps to a Proton still runs through it.
        if (picked_proton.contains(app.appid) || ValveProtonFor(steam_root, app.appid))
          app.is_native = false;
      } else if (auto info = ResolveProtonCompatInfo(app.compat_data_dir)) {
        app.proton_path = info->proton_path;
        app.client_install_path = info->client_install_path;
      }

      if (const VdfValue* launched = state->Get({"LastPlayed"}); launched != nullptr)
        app.launched_at = ParseInt64(launched);
      // The same game in two libraries: the manifest Steam wrote last is the live one.
      const std::int64_t stamp = ParseInt64(state->Get({"LastUpdated"}));
      app.updated_at = stamp;
      const auto kept = updated_at.find(app.appid);
      if (kept != updated_at.end()) {
        if (stamp <= kept->second) continue;
        std::erase_if(apps, [&app](const SteamApp& other) { return other.appid == app.appid; });
      }
      updated_at[app.appid] = stamp;
      apps.push_back(std::move(app));
    }
  }
  // Steam's helpers with manifests of their own (a publisher's launcher service, a runtime) aren't
  // games: its app cache says what each is.
  std::set<std::string> ids;
  for (const SteamApp& app : apps) ids.insert(app.appid);
  const std::set<std::string> others = NotPlayableInAppCache(steam_root, ids);
  std::erase_if(apps, [&others](const SteamApp& app) { return others.contains(app.appid); });
  // Never launched with Steam Play on for every game: no prefix yet, but no Linux build either.
  const std::set<std::string> windows_only = WindowsOnlyInAppCache(steam_root, ids);
  for (SteamApp& app : apps) {
    app.windows_only = windows_only.contains(app.appid);
    if (app.windows_only) app.is_native = false;
  }
  return apps;
}

std::set<std::string> OwnedByOthers(const fs::path& steam_root, std::string_view steamid64) {
  std::set<std::string> others;
  const std::string account = steamid64.empty() ? LastSignedIn(steam_root) : std::string(steamid64);
  if (account.empty()) return others;
  for (const fs::path& library : LibraryFolders(steam_root)) {
    for (const fs::path& entry : paths::ListDir(library / "steamapps")) {
      const std::string filename = entry.filename().string();
      if (!filename.starts_with("appmanifest_") || !filename.ends_with(".acf")) continue;
      const auto text = files::ReadFile(entry);
      const auto parsed = text ? ParseVdf(*text) : Result<VdfValue>(std::unexpected(Error{}));
      if (!parsed) continue;
      const VdfValue* appid = parsed->Get({"appstate", "appid"});
      const VdfValue* owner = parsed->Get({"appstate", "LastOwner"});
      // "0" while a download hasn't been tied to an account yet.
      if (appid != nullptr && appid->scalar && owner != nullptr && owner->scalar &&
          *owner->scalar != "0" && !owner->scalar->empty() && *owner->scalar != account)
        others.insert(*appid->scalar);
    }
  }
  return others;
}

std::map<std::string, AppActivity> ReadAppActivity(const fs::path& steam_root,
                                                   std::string_view steamid64) {
  std::map<std::string, AppActivity> activity;
  const std::string account = steamid64.empty() ? LastSignedIn(steam_root) : std::string(steamid64);
  // userdata/ is keyed by the 32-bit account id, the SteamID64 minus its fixed individual-account
  // base.
  constexpr std::uint64_t kSteamId64Base = 76561197960265728ULL;
  std::uint64_t id64 = 0;
  if (std::from_chars(account.data(), account.data() + account.size(), id64).ec != std::errc() ||
      id64 <= kSteamId64Base) {
    return activity;
  }
  const fs::path local_config = steam_root / "userdata" / std::to_string(id64 - kSteamId64Base) /
                                "config" / "localconfig.vdf";
  const auto text = files::ReadFile(local_config);
  if (!text) return activity;
  const auto parsed = ParseVdf(*text);
  if (!parsed) return activity;
  const VdfValue* apps =
      parsed->Get({"UserLocalConfigStore", "Software", "Valve", "Steam", "apps"});
  if (apps == nullptr) return activity;
  for (const auto& [appid, app] : apps->children) {
    const AppActivity entry{
        .last_played_at = ParseInt64(app.Get({"LastPlayed"})),
        .play_seconds = ParseInt64(app.Get({"Playtime"})) * 60};  // Steam stores minutes
    if (entry.last_played_at > 0 || entry.play_seconds > 0) activity[appid] = entry;
  }
  return activity;
}

std::int64_t PlayedAt(const SteamApp& app, const AppActivity& activity) {
  constexpr std::int64_t kDay = 24 * 60 * 60;
  if (app.launched_at && *app.launched_at > 0)
    return std::max(*app.launched_at, activity.last_played_at);
  if (app.launched_at && activity.last_played_at >= app.updated_at - kDay) return 0;
  return activity.last_played_at;
}

}  // namespace mira::steam
