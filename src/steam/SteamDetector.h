#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "config/Config.h"

namespace mira::steam {

// One installed Steam app, found by reading Steam's own files directly,
// never by asking the Steam client, which may not even be running.
struct SteamApp {
  std::string appid;
  std::string name;
  std::filesystem::path install_dir;      // absolute
  bool updating = false;                  // Steam is downloading or applying an update
  bool update_waiting = false;            // an update is queued, not started yet
  bool is_native = false;                 // no Proton prefix in compatdata: a native Linux game
  bool windows_only = false;              // Steam's app cache lists no Linux build
  std::filesystem::path compat_data_dir;  // <library>/steamapps/compatdata/<appid>; empty if native
  std::filesystem::path proton_path;      // the "proton" script Steam actually used for this app;
                                      // empty if it couldn't be resolved (e.g. never launched yet)
  std::filesystem::path client_install_path;  // STEAM_COMPAT_CLIENT_INSTALL_PATH Steam itself used
  std::filesystem::path steam_root;
  std::filesystem::path library_root;
  // The manifest's LastPlayed, set only by a launch since the files were installed: 0 until then,
  // absent from manifests older Steams wrote.
  std::optional<std::int64_t> launched_at;
  std::int64_t updated_at = 0;  // the manifest's LastUpdated: when an install or update finished
};

// What's needed to run something through the same Proton build Steam
// already set up a prefix with: the "proton" script itself, and the Steam
// client install path Proton needs as STEAM_COMPAT_CLIENT_INSTALL_PATH.
// Both come from the same compat_data_dir/config_info file, which is why
// they're resolved together rather than separately.
struct ProtonCompatInfo {
  std::filesystem::path proton_path;
  std::filesystem::path client_install_path;
};

// Finds the Steam installation: config's steam.root override if set,
// otherwise the two real locations in use across distros, then Flathub's Steam.
std::optional<std::filesystem::path> FindSteamRoot(const config::Config& config);

// What starts the Steam client FindSteamRoot found: `steam`, or `flatpak run
// com.valvesoftware.Steam` for Flathub's.
std::vector<std::string> SteamCommand(const config::Config& config);

// Whether `root` is Flathub's Steam, which runs in a sandbox of its own.
bool IsFlatpak(const std::filesystem::path& root);

// Where that client writes its pid while it runs.
std::filesystem::path SteamPidFile(const config::Config& config);

// An account that has signed in to Steam on this computer, from config/loginusers.vdf.
struct SteamAccount {
  std::string steamid64;
  std::string account_name;  // the sign-in name
  std::string persona_name;  // the name friends see
  bool most_recent = false;
};

// Every account in loginusers.vdf, the one flagged MostRecent first, then the newest sign-ins.
std::vector<SteamAccount> Accounts(const std::filesystem::path& steam_root);

// Whether the client has no account it signs in by itself (the last one to sign in didn't keep its
// password), so it waits at its sign-in window.
bool NeedsSignIn(const std::filesystem::path& steam_root);

// Every library folder Steam knows about, including steam_root's own. Read
// from libraryfolders.vdf, falling back to just steam_root if that file is
// missing or unparseable rather than finding nothing at all.
std::vector<std::filesystem::path> LibraryFolders(const std::filesystem::path& steam_root);

// Every installed app across every library folder, minus Valve's own
// tooling: compat tools (detected structurally: install_dir/proton
// exists), the fixed-appid Steamworks Common Redistributables, and Steam
// Linux Runtime containers. Never game data, so nothing here needs pruning
// by the caller.
std::vector<SteamApp> ListApps(const std::filesystem::path& steam_root);

// The appids of installed games another account on this computer owns (their manifest's LastOwner
// isn't `steamid64`, or the last signed-in account when that's empty): family-shared ones.
std::set<std::string> OwnedByOthers(const std::filesystem::path& steam_root,
                                    std::string_view steamid64);

// Resolves what a Windows app's compat_data_dir was actually set up with,
// by reading its config_info file, the same mechanism Steam itself uses,
// so it's exactly the build (and client path) that already provisioned the
// prefix. Returns nullopt if compat_data_dir has no config_info yet (the
// app has never actually been launched through Steam).
std::optional<ProtonCompatInfo> ResolveProtonCompatInfo(
    const std::filesystem::path& compat_data_dir);

// What Steam recorded for one app on the account, however it was launched. Steam also stamps
// LastPlayed while it installs a game, so see PlayedAt for an installed one.
struct AppActivity {
  std::int64_t last_played_at = 0;  // unix seconds; 0 if never played
  std::int64_t play_seconds = 0;
};

// appid -> activity, from userdata/<account>/config/localconfig.vdf. The
// account is `steamid64` when set, else the one Steam signed in last
// (config/loginusers.vdf). Empty when neither file can be read.
std::map<std::string, AppActivity> ReadAppActivity(const std::filesystem::path& steam_root,
                                                   std::string_view steamid64);

// When `app` was last played by `activity`'s record, or 0 when it wasn't: the install stamps a
// LastPlayed too, so with no launch since the install, a date less than a day before it finished
// is that stamp. One from long before is a play before a reinstall, and counts.
std::int64_t PlayedAt(const SteamApp& app, const AppActivity& activity);

}  // namespace mira::steam
