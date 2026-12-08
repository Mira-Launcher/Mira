#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "config/Config.h"
#include "core/Result.h"
#include "runner/Downloader.h"
#include "runner/StoreTool.h"

namespace mira::itch {

std::filesystem::path ManagedButlerPath(const config::Config& config);

runner::ToolStatus DetectButler(const config::Config& config);

Result<void> InstallButlerBinary(const config::Config& config, const runner::ReleaseAsset& asset);

// Mira-managed storage for the itch.io API key butlerd's Profile.
// LoginWithAPIKey needs -- butlerd itself is handed this key fresh at
// connect time (Butlerd.cpp), it isn't asked to remember it the way
// Legendary/gogdl persist their own tokens on disk, so Mira keeps it
// instead.
std::filesystem::path ApiKeyFile(const config::Config& config);

// The stored key, or the error that says to sign in.
Result<std::string> ApiKey(const config::Config& config);

// Where an itch.io API key is made. Keys don't expire.
inline constexpr std::string_view kApiKeysUrl = "https://itch.io/user/settings/api-keys";

// installed-only if butler itself isn't present; otherwise just whether a
// key is stored -- never connects to butlerd just to check this, matching
// gog::Status's "no cheap status call" posture (here doubly true: starting
// butlerd is a real subprocess spawn, not a quick one-shot command).
runner::AuthStatus Status(const config::Config& config);

// Ok when the tool is installed and the account signed in, else the error that says what to set up.
Result<void> CheckReady(const config::Config& config);

// Stores `api_key` and verifies it immediately via Profile.LoginWithAPIKey
// (so a bad key is caught right here, not on the first real catalog
// call).
Result<void> Login(const config::Config& config, const std::string& api_key);

// The text itself when it is shaped like an API key (one run of letters and digits), else nullopt.
std::optional<std::string> FindKey(std::string_view text);

Result<void> Logout(const config::Config& config);

// Every Fetch.ProfileOwnedKeys/Install.Queue call needs a numeric
// profileId (confirmed against butlerd's own spec) -- there's no
// separate persisted profile id, so this re-runs Profile.LoginWithAPIKey
// with the stored key each time and reads .profile.id back.
Result<std::int64_t> CurrentProfileId(const config::Config& config);

// Registers the install location a new install of `game_id` goes into and returns its id:
// itch.install_root, or a folder of its own named by the ID when install.folder_naming is "id".
// butler names the game's folder inside it and takes no folder of its own. Safe before every
// install: butler saves a location over the one with the same id.
Result<std::string> EnsureInstallLocation(const config::Config& config, std::string_view game_id);

// A collection link's id: "https://itch.io/c/<id>/<slug>", the same
// without the slug or scheme, or a bare id.
std::optional<std::int64_t> ParseCollectionLink(std::string_view link);

// How added collections and games (itch.collections, itch.games) are saved per account: entries
// are "<profile id>:<id>", and an old bare id belongs to every account.
std::string AccountEntry(std::int64_t profile_id, std::int64_t id);
// The ids saved under `key` for the account, without the profile prefix.
std::vector<std::string> AccountEntries(const config::Config& config, const std::string& key,
                                        std::int64_t profile_id);
// Removes the account's entry for `id`; not_found when it has none.
Result<void> DropEntry(config::Config& config, const std::string& key, std::int64_t profile_id,
                       std::int64_t id);

struct ItchCollection {
  std::int64_t id = 0;
  std::string title;
  std::int64_t games_count = 0;
  bool own = false;  // the account's own, not added by link
};

// The account's own collections, then the ones added by link
// (itch.collections). An added one that can't be read is left out.
Result<std::vector<ItchCollection>> ListCollections(const config::Config& config);
// The same, and an added one itch.io says is deleted or private is dropped from itch.collections.
Result<std::vector<ItchCollection>> ListCollections(config::Config& config);

// Checks the collection can be read, then adds it to itch.collections.
Result<ItchCollection> AddCollection(config::Config& config, std::string_view link);

Result<void> RemoveCollection(config::Config& config, std::int64_t id);

// A free game's page link (https://author.itch.io/game) added to the games listed under itch.io,
// for a game the account doesn't own. Fails for a paid game or one only free in a sale.
struct AddedGame {
  std::int64_t id = 0;
  std::string title;
};
Result<AddedGame> AddGameByLink(config::Config& config, std::string_view link);

}  // namespace mira::itch
