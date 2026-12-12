#include "steam/SteamWebApi.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <json.hpp>

#include "achievements/Achievements.h"
#include "core/Json.h"
#include "net/Http.h"
#include "steam/SteamDetector.h"

namespace mira::steam {
namespace {
using nlohmann::json;

// Same ceiling every other outbound call here uses: this runs off a user
// request, and an unreachable endpoint must not park a thread indefinitely.
constexpr auto kMaxTime = std::chrono::seconds(10);

bool AllDigits(std::string_view text) {
  return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

// The path part after `marker` up to the next slash, query or fragment.
std::string_view After(std::string_view text, std::string_view marker) {
  const size_t at = text.find(marker);
  if (at == std::string_view::npos) return {};
  text.remove_prefix(at + marker.size());
  return text.substr(0, text.find_first_of("/?#"));
}

}  // namespace

Result<json> CallWebApi(std::string_view method, net::Params params, const std::string& key) {
  params.emplace_back("key", key);
  net::Request request;
  request.url = net::WithQuery(
      std::format("{}/{}", achievements::Endpoint("STEAM_API", "https://api.steampowered.com"),
                  method),
      params);
  request.timeout = kMaxTime;
  const auto result = net::Fetch(request);
  if (!result)
    return Err("steam_web_api_unreachable", "Mira couldn't reach Steam's Web API", kConnectionHint);
  // A revoked or mistyped key: Steam answers with an HTML error page.
  if (result->status == 401 || result->status == 403) {
    return Err("steam_web_api_key_rejected", "Steam refused the Web API key",
               "It may have been revoked. Get a new one from steamcommunity.com/dev/apikey.",
               Fix::Setting("steam.web_api_key"));
  }
  json parsed = json::parse(result->body, nullptr, false);
  if (result->status >= 400 || parsed.is_discarded())
    return Err("steam_web_api_error", "Steam's Web API didn't return a usable response",
               kConnectionHint);
  return parsed;
}

std::string FindWebApiKey(std::string_view text) {
  constexpr std::size_t kLength = 32;
  const auto hex = [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; };
  const auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
  for (std::size_t at = 0; at + kLength <= text.size();) {
    if (!hex(text[at]) || (at > 0 && word(text[at - 1]))) {
      ++at;
      continue;
    }
    std::size_t end = at;
    while (end < text.size() && hex(text[end])) ++end;
    // Exactly 32, not part of a longer word: a hash or a GOG code isn't a key.
    if (end - at == kLength && (end == text.size() || !word(text[end])))
      return std::string(text.substr(at, kLength));
    at = end;
  }
  return {};
}

SteamIdText ParseSteamIdText(std::string_view text) {
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
    text.remove_prefix(1);
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
    text.remove_suffix(1);
  if (text.size() == 17 && AllDigits(text)) return {std::string(text), {}};
  if (const std::string_view profile = After(text, "/profiles/");
      profile.size() == 17 && AllDigits(profile))
    return {std::string(profile), {}};
  std::string_view vanity = After(text, "/id/");
  if (vanity.empty() && text.find_first_of("/?#:") == std::string_view::npos) vanity = text;
  return {{}, std::string(vanity)};
}

std::string LocalSteamId(const config::Config& config) {
  const SteamIdText parsed = ParseSteamIdText(config.GetString("steam.steamid64"));
  if (!parsed.id.empty() || parsed.vanity.empty()) return parsed.id;
  // A profile name: one of the accounts signed in here by that name, else none.
  if (const auto root = FindSteamRoot(config)) {
    for (const SteamAccount& account : Accounts(*root)) {
      const auto same = [&](const std::string& name) {
        return std::ranges::equal(name, parsed.vanity, [](char a, char b) {
          return std::tolower(static_cast<unsigned char>(a)) ==
                 std::tolower(static_cast<unsigned char>(b));
        });
      };
      if (same(account.account_name) || same(account.persona_name)) return account.steamid64;
    }
  }
  return {};
}

Result<std::string> ResolveSteamId(const config::Config& config) {
  const std::string text = config.GetString("steam.steamid64");
  if (text.empty()) {
    if (const auto root = FindSteamRoot(config)) {
      const std::vector<SteamAccount> accounts = Accounts(*root);
      if (!accounts.empty()) return accounts.front().steamid64;
    }
    return Err("no_steamid64", "listing the games a Steam account owns needs its Steam ID",
               "Add the account's 64-bit Steam ID.", Fix::Setting("steam.steamid64"));
  }
  const SteamIdText parsed = ParseSteamIdText(text);
  if (!parsed.id.empty()) return parsed.id;
  if (parsed.vanity.empty()) {
    return Err("invalid_steamid64", "that isn't a Steam ID, profile link or profile name",
               "Use the 17-digit ID, or your profile's link.", Fix::Setting("steam.steamid64"));
  }
  const std::string key = config.GetString("steam.web_api_key");
  if (key.empty()) {
    return Err("no_steam_web_api_key",
               "finding your Steam ID from a profile name needs a Web API key",
               "Add a free key from steamcommunity.com/dev/apikey, or use the 17-digit ID.",
               Fix::Setting("steam.web_api_key"));
  }
  const auto response =
      CallWebApi("ISteamUser/ResolveVanityURL/v1/", {{"vanityurl", parsed.vanity}}, key);
  if (!response) return std::unexpected(response.error());
  const json& body =
      response->is_object() && response->contains("response") ? (*response)["response"] : *response;
  if (!body.is_object() || core::JsonInt(body, "success") != 1 ||
      core::JsonString(body, "steamid").empty()) {
    return Err("steam_vanity_not_found",
               std::format("Steam has no profile named \"{}\"", parsed.vanity),
               "Check the name, or use the 17-digit ID.", Fix::Setting("steam.steamid64"));
  }
  return core::JsonString(body, "steamid");
}

Result<std::vector<OwnedGame>> ListOwnedGames(const config::Config& config) {
  const std::string key = config.GetString("steam.web_api_key");
  if (key.empty()) {
    return Err(
        "no_steam_web_api_key", "listing the games a Steam account owns needs a Steam Web API key",
        "Add a free key from steamcommunity.com/dev/apikey.", Fix::Setting("steam.web_api_key"));
  }
  const Result<std::string> resolved = ResolveSteamId(config);
  if (!resolved) return std::unexpected(resolved.error());
  const std::string& steamid = *resolved;

  const auto answer = CallWebApi("IPlayerService/GetOwnedGames/v1/",
                                 {{"steamid", steamid},
                                  {"include_appinfo", "1"},
                                  {"include_played_free_games", "1"},
                                  {"format", "json"}},
                                 key);
  if (!answer) return std::unexpected(answer.error());
  const json& parsed = *answer;
  if (!parsed.is_object() || !parsed.contains("response") || !parsed["response"].is_object()) {
    return Err("steam_web_api_error", "Steam's Web API didn't return a usable response");
  }
  // A wrong Steam ID or a profile whose game details are private answers {"response":{}}; an
  // account with no games still says game_count 0. Read as an empty library, it would drop them.
  const json& response = parsed["response"];
  if (!response.contains("game_count"))
    return Err("steam_owned_hidden", "Steam didn't say which games this account owns",
               "Check the Steam ID, and that the profile's game details are public.");

  std::vector<OwnedGame> owned;
  if (!response.contains("games") || !response["games"].is_array()) return owned;
  for (const json& entry : response["games"]) {
    OwnedGame game;
    if (!entry.is_object() || !entry.contains("appid") || !entry["appid"].is_number_integer())
      continue;
    game.appid = std::to_string(entry["appid"].get<std::int64_t>());
    game.name = core::JsonString(entry, "name");
    // Steam reports this in minutes; model::Game::play_seconds is seconds.
    game.play_seconds = core::JsonInt(entry, "playtime_forever") * 60;
    owned.push_back(std::move(game));
  }
  return owned;
}

}  // namespace mira::steam
