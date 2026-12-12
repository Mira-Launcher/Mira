#pragma once

#include <cstdint>
#include <json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "config/Config.h"
#include "core/Result.h"
#include "net/Http.h"

namespace mira::steam {

// One title the Steam account owns, per Steam's own Web API, including
// ones that aren't installed, which is the part Steam's on-disk files
// (libraryfolders.vdf/appmanifest_*.acf, see SteamDetector) can't tell you.
struct OwnedGame {
  std::string appid;
  std::string name;
  std::int64_t play_seconds = 0;  // playtime_forever, which Steam reports in minutes
};

// What steam.steamid64 holds: a 17-digit ID, a profile URL or a vanity name. `id` is set when the
// text names the ID itself, `vanity` when it names a custom profile URL; both empty for other text.
struct SteamIdText {
  std::string id;
  std::string vanity;
};
SteamIdText ParseSteamIdText(std::string_view text);

// The Web API key in text copied from Steam's key page (32 hex digits, standing alone), or "".
std::string FindWebApiKey(std::string_view text);

// The Web API's JSON answer to `method` ("IPlayerService/GetOwnedGames/v1") with `key`. Errors
// never carry the request's URL, which holds the key: "steam_web_api_unreachable", or
// "steam_web_api_key_rejected" (fixed in steam.web_api_key) when Steam refuses the key.
Result<nlohmann::json> CallWebApi(std::string_view method, net::Params params,
                                  const std::string& key);

// steam.steamid64 as a 64-bit ID without going online: a profile name matches an account signed in
// here; "" when unset or unknown, which on-disk readers take as the last signed-in account.
std::string LocalSteamId(const config::Config& config);

// The 64-bit ID steam.steamid64 stands for: a vanity name or profile URL is looked up through the
// Web API (needs steam.web_api_key); unset, it's the account Steam here signed in last.
Result<std::string> ResolveSteamId(const config::Config& config);

// IPlayerService/GetOwnedGames. Needs steam.web_api_key + steam.steamid64,
// both unset by default: with either missing this returns
// Err("no_steam_web_api_key"/"no_steamid64", ...) rather than guessing, and
// callers treat that as "this source contributes nothing", not a failure.
Result<std::vector<OwnedGame>> ListOwnedGames(const config::Config& config);

}  // namespace mira::steam
