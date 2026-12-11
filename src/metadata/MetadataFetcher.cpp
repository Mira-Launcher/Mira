#include "metadata/MetadataFetcher.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <json.hpp>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <semaphore>
#include <set>
#include <span>
#include <sstream>
#include <string_view>
#include <thread>

#include "amazon/Nile.h"
#include "config/Resolver.h"
#include "core/AtomicFile.h"
#include "core/Command.h"
#include "core/Json.h"
#include "core/Lane.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Strings.h"
#include "emulators/Emulators.h"
#include "epic/Legendary.h"
#include "freegames/FreeGames.h"
#include "library/GameIdentity.h"
#include "lutris/LutrisImporter.h"
#include "metadata/ImageFit.h"
#include "net/Http.h"
#include "runner/Exec.h"

namespace mira::metadata {
namespace {

// Raised when details gain a field worth fetching again for: 2 has Steam's trailer streams, 3 gives
// a game matched to Steam by name its store details. Store titles still take 2, so a large store
// library isn't fetched again for a change that leaves titles as they were.
constexpr int kDetailsVersion = 3;
constexpr int kTitleDetailsVersion = 2;
namespace fs = std::filesystem;
using nlohmann::json;

std::unexpected<Error> NoGriddbKey(std::string message) {
  return Err("no_steamgriddb_key", std::move(message),
             "Add a free SteamGridDB API key. Steam games don't need one.",
             Fix::Setting("steamgriddb.api_key"));
}

// Every network call gets a hard ceiling: this runs unattended off a scan,
// not a user-triggered download, so an unreachable or hanging endpoint must
// never pile up a stuck background thread.
constexpr auto kMaxTime = std::chrono::seconds(10);
// Art downloads stop past this; the pixel cap only applies once the file is in.
constexpr std::uintmax_t kMaxArtBytes = 64 << 20;
constexpr std::uintmax_t kMaxJsonBytes = 16 << 20;

// Reads one optional field, treating "absent" and "present but null" the
// same way.
//
// This is not defensive decoration. nlohmann's value() throws
// type_error.302 when the key exists holding a different type, and JSON
// null is a different type, so `data.value("website", std::string())`
// throws on every Steam store page that has no website. Neon White,
// HoloCure and Armored Core VI are all such pages, and all three threw out
// of Fetch and ended up with no metadata and no cover at all. Every field
// read from a source we do not control goes through here.
template <typename T>
T Value(const json& object, const char* key, T fallback) {
  if (!object.is_object()) return fallback;
  const auto entry = object.find(key);
  if (entry == object.end() || entry->is_null()) return fallback;
  try {
    return entry->get<T>();
  } catch (const json::exception&) {
    // A field of an unexpected type is the source's problem, not a reason
    // to lose the rest of the record.
    return fallback;
  }
}

// Percent-encodes a path for a file:// URL; '/' stays as is.
std::string FileUrlPath(const fs::path& path) {
  std::string out;
  for (unsigned char c : path.string()) {
    if (c == '/' || std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += static_cast<char>(c);
    } else {
      out += std::format("%{:02X}", c);
    }
  }
  return out;
}

std::string UrlEncode(std::string_view input) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(input.size());
  for (unsigned char c : input) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 0x0F];
    }
  }
  return out;
}

// Fetches JSON. No answer or a malformed one (offline, rate-limited, endpoint down) comes back
// as a discarded json rather than an error: every call site treats "couldn't get this source" as
// "skip it", not "fail the whole fetch".
json FetchJson(const std::string& url, std::chrono::seconds timeout = kMaxTime,
               std::vector<std::string> headers = {}, int retries = 2,
               std::chrono::seconds retry_for = std::chrono::seconds(30)) {
  net::Request request;
  request.url = url;
  request.headers = std::move(headers);
  request.timeout = timeout;
  request.max_bytes = kMaxJsonBytes;
  request.retries = retries;
  request.retry_for = retry_for;
  const auto got = net::Fetch(request);
  if (!got) return json(json::value_t::discarded);
  return json::parse(got->body, nullptr, false);
}

// A few at once: opening the art picker asks for every slot's pages and counts together, and
// SteamGridDB slows down or refuses such a burst, which came back as "nothing found".
json GriddbJson(const std::string& auth_header, const std::string& url) {
  static std::counting_semaphore<4> slots(4);
  slots.acquire();
  struct Release {
    ~Release() { slots.release(); }
  } release;
  // Longer than other sources: its first answer for a game is often slow while it builds it.
  return FetchJson(url, std::chrono::seconds(25), {auth_header}, 3, std::chrono::seconds(60));
}

// The tallest connected monitor's physical height, 0 when none is found.
int LargestScreenHeight() {
  int height = 0;
  std::error_code ec;
  for (auto it = fs::directory_iterator("/sys/class/drm", ec);
       !ec && it != fs::directory_iterator(); it.increment(ec)) {
    std::string state;
    std::ifstream(it->path() / "status") >> state;
    if (state != "connected") continue;
    std::string mode;
    std::getline(std::ifstream(it->path() / "modes"), mode);
    const std::size_t x = mode.find('x');
    if (x != std::string::npos) height = std::max(height, std::atoi(mode.c_str() + x + 1));
  }
  return height;
}

Box ArtBox(const config::Config& config, std::string_view slot, bool title = false) {
  const std::string setting = config.GetString("metadata.art_size");
  ArtSize size = ArtSize::kHigh;
  if (setting == "compact") {
    size = ArtSize::kCompact;
  } else if (setting == "original" || (setting != "high" && LargestScreenHeight() >= 2160)) {
    size = ArtSize::kOriginal;
  }
  return SlotBox(slot, title, size);
}

// Fits the finished `part` into `box` and moves it to `dest`, whose extension follows the fitted
// image's, then drops the slot's files of another type (.png to .jpg). False when `part` isn't a
// known image type.
bool CommitArt(const fs::path& part, fs::path& dest, Box box) {
  if (FileContentType(part) == "application/octet-stream" || IsTooLarge(part)) return false;
  if (const auto fitted = FitImage(part, box)) {
    if (!WriteFileAtomic(part, fitted->bytes, "artwork_write_failed")) return false;
    dest.replace_extension(fitted->ext);
  }
  std::error_code ec;
  fs::rename(part, dest, ec);
  if (ec) return false;
  const std::string stem = dest.stem().string();
  for (const auto& entry : fs::directory_iterator(dest.parent_path(), ec)) {
    const std::string name = entry.path().filename().string();
    if (entry.path() != dest && entry.path().stem() == stem && !name.ends_with(".part")) {
      std::error_code remove_ec;
      fs::remove(entry.path(), remove_ec);
    }
  }
  return true;
}

// Downloads `url` into this game's artwork dir under `slot` (a 404 never
// gets saved as art), recording it into
// `info[slot == "cover" ? "artwork" : slot]` on success; "artwork" is
// legacy naming for the cover slot, kept for API wire compatibility.
// Sends no credentials: both sources use a plain public CDN, and
// SteamGridDB's own API 401s if its key is passed to it here.
//
// `candidate_id`, when the image came from one of art_candidates[slot],
// records which one -- the one piece of state a caller needs to show which
// candidate is the one currently active for a slot.
bool FetchArtworkInto(const config::Config& config, const std::string& url,
                      const std::string& game_id, std::string_view source, std::string_view slot,
                      json& info, std::optional<std::int64_t> candidate_id = std::nullopt,
                      bool picked = false) {
  const std::string key = slot == "cover" ? "artwork" : std::string(slot);
  // A slot the user picked by hand (SelectArtwork) stays until they pick again.
  if (info.contains(key) && Value(info[key], "chosen", false)) return true;
  std::string ext =
      fs::path(url.substr(0, url.find_first_of("?#"))).extension().string();  // not a query's dot
  if (ext.empty() || ext.size() > 5) ext = ".jpg";

  const fs::path dir = ArtworkDir(config, game_id);
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    log::Warn("couldn't create artwork dir for {}: {}", game_id, ec.message());
    return false;
  }
  // A pick has a file of its own, so a refresh already downloading the automatic choice can't
  // overwrite it.
  const std::string stem = picked ? std::format("{}.chosen", slot) : std::string(slot);
  fs::path dest = dir / (stem + ext);
  // Beside it until complete: a failed download must not take the slot's
  // current image with it.
  static std::atomic<unsigned> next_part{0};
  const fs::path part = dir / std::format("{}{}.part{}", slot, ext, next_part++);

  // A URL from a store's JSON is http(s) only. Lutris's cached art is a file:// URL we built, and a
  // SteamGridDB candidate was checked as http(s) when it was recorded.
  const bool trusted = source == "lutris" || source == "steamgriddb";
  net::Request request;
  request.url = strings::EscapeUrl(url);
  request.timeout = kMaxTime;
  request.max_bytes = kMaxArtBytes;
  request.fail_on_error = true;
  request.compressed = false;
  request.allow_file = trusted;
  request.retries = 2;
  request.out = part;
  const auto result = net::Fetch(request);
  if (!result || !CommitArt(part, dest, ArtBox(config, slot))) {
    log::Warn("couldn't download artwork for {} from {}", game_id, url);
    fs::remove(part, ec);
    return false;
  }
  info[key] = {{"file", dest.filename().string()},
               {"content_type", FileContentType(dest)},
               {"source", source}};
  if (candidate_id) info[key]["candidate_id"] = *candidate_id;
  return true;
}

// A file name in the art folder itself: no path, and not "." or "..".
bool PlainFileName(const std::string& name) {
  return !name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos;
}

// Fits a slot's saved file into `box`, renaming it when its type changes.
void RefitSlot(const fs::path& dir, json& slot, Box box) {
  const std::string name = Value(slot, "file", std::string());
  if (!PlainFileName(name)) return;
  const fs::path file = dir / name;
  const auto fitted = FitImage(file, box);
  if (!fitted) return;
  fs::path dest = file;
  dest.replace_extension(fitted->ext);
  if (!WriteFileAtomic(dest, fitted->bytes, "artwork_write_failed")) return;
  std::error_code ec;
  if (dest != file) fs::remove(file, ec);
  slot["file"] = dest.filename().string();
  slot["content_type"] = FileContentType(dest);
}

// Fetches every SteamGridDB candidate for one art slot (grids/heroes/logos/
// icons -> cover/hero/logo/icon) and stores the full list in
// info["art_candidates"][slot] so a caller can offer a choice. Downloads the
// first that isn't adult art (SteamGridDB ranks them) as the slot's default only if
// the slot doesn't already have one -- a Steam-owned game already got its
// cover/hero from Steam's own CDN (FetchSteamOwned), and SteamGridDB here is
// an alternate to switch to, not a replacement to switch to automatically.
// One page (50 results, or `limit`) of a SteamGridDB game's art for one endpoint.
json FetchGriddbPage(const config::Config& config, const std::string& auth_header,
                     std::string_view endpoint, std::int64_t griddb_id, int page,
                     const CandidateFilter& filter = {}, int limit = 0) {
  // SteamGridDB leaves adult art out unless asked for it.
  const std::string_view nsfw = filter.adult                         ? "true"
                                : config.GetBool("steamgriddb.nsfw") ? "any"
                                                                     : "false";
  // "Grids" include Steam's wide 920x430 capsules; a cover is the tall kind.
  std::string extra = endpoint == "grids" ? "&dimensions=600x900,342x482,660x930" : "";
  if (!filter.style.empty()) extra += "&styles=" + filter.style;
  if (limit > 0) extra += std::format("&limit={}", limit);
  return GriddbJson(auth_header,
                    std::format("https://www.steamgriddb.com/api/v2/{}/game/{}?nsfw={}&page={}{}",
                                endpoint, griddb_id, nsfw, page, extra));
}

// The styles SteamGridDB sorts an endpoint's art into.
std::span<const std::string_view> GriddbStyles(std::string_view endpoint) {
  static constexpr std::array<std::string_view, 5> kGrids = {"alternate", "blurred", "white_logo",
                                                             "material", "no_logo"};
  static constexpr std::array<std::string_view, 3> kHeroes = {"alternate", "blurred", "material"};
  static constexpr std::array<std::string_view, 4> kLogos = {"official", "white", "black",
                                                             "custom"};
  static constexpr std::array<std::string_view, 2> kIcons = {"official", "custom"};
  if (endpoint == "grids") return kGrids;
  if (endpoint == "heroes") return kHeroes;
  if (endpoint == "logos") return kLogos;
  return kIcons;
}

// A SteamGridDB result as an art_candidates entry; null without a url.
json GriddbCandidate(const json& item) {
  const std::string url = Value(item, "url", std::string());
  if (!url.starts_with("https://") && !url.starts_with("http://")) return nullptr;
  const std::string thumb = Value(item, "thumb", std::string());
  return {
      {"id", Value(item, "id", std::int64_t{0})},
      {"url", url},
      {"thumb", thumb.starts_with("http") ? thumb : std::string()},
      {"width", Value(item, "width", 0)},
      {"height", Value(item, "height", 0)},
      {"style", Value(item, "style", std::string())},
      {"nsfw", Value(item, "nsfw", false)},
      {"source", "steamgriddb"},
  };
}

// A thread for one of a fetch's requests. An exception is logged: thrown out of a thread, it
// would end mirad.
std::jthread Spawn(std::function<void()> body) {
  return std::jthread([body = std::move(body)] {
    try {
      body();
    } catch (const std::exception& error) {
      log::Warn("a metadata request threw: {}", error.what());
    }
  });
}

// Every read-modify-write of a game's metadata file after its fetch.
std::mutex& MetadataFileMutex() {
  static std::mutex mutex;
  return mutex;
}

void FetchGriddbSlot(const config::Config& config, const std::string& auth_header,
                     std::int64_t griddb_id, const std::string& game_id, std::string_view endpoint,
                     std::string_view slot, json& info) {
  // Only the first page: the art picker asks for more as it scrolls.
  const json response = FetchGriddbPage(config, auth_header, endpoint, griddb_id, 0);
  if (response.is_discarded() || !Value(response, "success", false)) return;
  const json data = Value(response, "data", json::array());
  if (data.empty()) return;

  // Appended, not assigned: a Steam-owned game seeds this slot with its own
  // CDN image first, and that entry must survive so the picker can switch
  // back to it, not just to a SteamGridDB alternate.
  json candidates =
      (info.contains("art_candidates") && info["art_candidates"].contains(std::string(slot)))
          ? info["art_candidates"][std::string(slot)]
          : json::array();
  bool found_any = false;
  for (const auto& item : data) {
    json candidate = GriddbCandidate(item);
    if (candidate.is_null()) continue;
    candidates.push_back(std::move(candidate));
    found_any = true;
  }
  if (!found_any) return;
  info["art_candidates"][std::string(slot)] = candidates;

  const std::string key = slot == "cover" ? "artwork" : std::string(slot);
  // Only missing here if the Steam CDN download failed -- no Steam entry
  // was seeded above either then, so candidates[0] is SteamGridDB's own.
  if (info.contains(key)) return;

  // The top result that isn't adult art: that is only ever picked by hand.
  const auto best = std::ranges::find_if(
      candidates, [](const json& candidate) { return !Value(candidate, "nsfw", false); });
  if (best == candidates.end()) return;
  // No credentials on the image download itself -- see FetchArtworkInto.
  const std::string best_url = Value(*best, "url", std::string());
  const std::int64_t best_id = Value(*best, "id", std::int64_t{0});
  FetchArtworkInto(config, best_url, game_id, "steamgriddb", slot, info, best_id);
}

// Resolves `name` to a SteamGridDB game id and fetches every candidate for
// every slot. Best-effort and silent about it: called for both a game that
// has nothing else (FetchNonSteam, where the caller turns a missing key into
// a hard error beforehand) and one that already has Steam's own art
// (FetchSteamOwned, where a missing key or no name match just means no
// alternates to offer).
// SteamGridDB's top match for `name`, 0 when it has none, nullopt when it couldn't be asked (not
// "no match": that's said only when SteamGridDB says so).
// `refused` says SteamGridDB answered but refused the search: a wrong key, not the network.
std::optional<std::int64_t> FindGriddbId(const std::string& auth_header, const std::string& name,
                                         bool* refused = nullptr) {
  const json search = GriddbJson(
      auth_header,
      std::format("https://www.steamgriddb.com/api/v2/search/autocomplete/{}", UrlEncode(name)));
  if (search.is_discarded() || !Value(search, "success", false)) {
    log::Warn("couldn't search SteamGridDB for {}", name);
    // Only its words about the key: a rate limit or outage answers in JSON too.
    if (refused != nullptr) {
      for (const std::string& error : core::JsonStrings(core::JsonArray(search, "errors"))) {
        const std::string said = strings::ToLower(error);
        if (said.contains("key") || said.contains("unauthori")) *refused = true;
      }
    }
    return std::nullopt;
  }
  const json data = Value(search, "data", json::array());
  return data.empty() ? 0 : Value(data[0], "id", std::int64_t{0});
}

// SteamGridDB's game for a Steam appid, 0 when it has none or couldn't be asked.
std::int64_t GriddbIdForSteamApp(const std::string& auth_header, const std::string& appid) {
  if (appid.empty()) return 0;
  const json found = GriddbJson(
      auth_header, std::format("https://www.steamgriddb.com/api/v2/games/steam/{}", appid));
  if (found.is_discarded() || !Value(found, "success", false)) return 0;
  return Value(Value(found, "data", json::object()), "id", std::int64_t{0});
}

// `steam_appid`: the Steam game library::Identify says it is, which finds its SteamGridDB entry
// before its name does.
void FetchGriddbCandidates(const config::Config& config, const std::string& api_key,
                           const std::string& name, const std::string& game_id,
                           std::int64_t chosen_id, json& info,
                           const std::string& steam_appid = "") {
  if (chosen_id < 0) return;  // not on SteamGridDB: a search would only find another game
  const std::string auth_header = std::format("Authorization: Bearer {}", api_key);
  // metadata.steamgriddb_id, when the top match was wrong
  std::int64_t griddb_id =
      chosen_id != 0 ? chosen_id : GriddbIdForSteamApp(auth_header, steam_appid);
  if (griddb_id == 0) griddb_id = FindGriddbId(auth_header, name).value_or(0);
  if (griddb_id == 0) return;
  info["steamgriddb_id"] = griddb_id;
  // SteamGridDB's top pick from an earlier fetch of the same match stays: its order changes as art
  // is added and voted on, and a refetch mustn't swap the art for that.
  if (const json old = info.value("previous", json::object());
      Value(old, "steamgriddb_id", std::int64_t{0}) == griddb_id) {
    for (const char* key : {"artwork", "hero", "logo", "icon"}) {
      if (info.contains(key) || !old.contains(key) || !old[key].is_object() ||
          Value(old[key], "source", std::string()) != "steamgriddb")
        continue;
      std::error_code ec;
      const std::string file = Value(old[key], "file", std::string());
      if (!file.empty() && fs::exists(ArtworkDir(config, game_id) / file, ec)) info[key] = old[key];
    }
  }

  // Every candidate for every slot goes into info["art_candidates"][slot]
  // (see FetchGriddbSlot) so a caller can offer a choice instead of only
  // ever getting SteamGridDB's top pick.
  // The four slots at once, each on a copy holding only its own keys.
  constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kEndpoints = {
      {{"grids", "cover"}, {"heroes", "hero"}, {"logos", "logo"}, {"icons", "icon"}}};
  std::array<json, 4> parts;
  {
    std::vector<std::jthread> threads;
    for (std::size_t i = 0; i < kEndpoints.size(); ++i) {
      const auto [endpoint, slot] = kEndpoints[i];
      const std::string key = slot == "cover" ? "artwork" : std::string(slot);
      parts[i] = json::object();
      if (info.contains(key)) parts[i][key] = info[key];
      if (info.contains("art_candidates") && info["art_candidates"].contains(std::string(slot))) {
        parts[i]["art_candidates"][std::string(slot)] = info["art_candidates"][std::string(slot)];
      }
      threads.push_back(Spawn([&, i, endpoint, slot] {
        FetchGriddbSlot(config, auth_header, griddb_id, game_id, endpoint, slot, parts[i]);
      }));
    }
  }
  for (const json& part : parts) {
    for (const auto& [key, value] : part.items()) {
      if (key == "art_candidates") {
        for (const auto& [slot, list] : value.items()) info["art_candidates"][slot] = list;
      } else {
        info[key] = value;
      }
    }
  }
}

// GET protondb's own reports summary for a Steam AppID. Best-effort and
// silent about it -- see FetchGriddbCandidates's own comment for why "no
// data for this id" isn't treated as an error here either.
void FetchProtonDb(const std::string& appid, json& info) {
  const json proton =
      FetchJson(std::format("https://www.protondb.com/api/v1/reports/summaries/{}.json", appid));
  if (!proton.is_discarded() && proton.contains("tier")) {
    info["protondb"] = {{"tier", Value(proton, "tier", std::string())},
                        {"confidence", Value(proton, "confidence", std::string())},
                        {"total_reports", Value(proton, "total", 0)}};
  }
}

// Best-effort Steam AppID lookup by name, so a non-Steam game (Lutris,
// scanned, manually added) can still get a ProtonDB tier -- ProtonDB is
// keyed by AppID and this is the only source of one Mira has for a game
// that isn't runner_ref="steam:<appid>" already. Never touches runner_ref
// or how the game actually launches; it only feeds FetchProtonDb below.
}  // namespace

Result<json> SearchSteam(const std::string& name) {
  const json search = FetchJson(std::format(
      "https://store.steampowered.com/api/storesearch/?term={}&l=english&cc=us", UrlEncode(name)));
  if (search.is_discarded()) return Err("steam_error", "Steam's search didn't answer");
  json matches = json::array();
  for (const json& item : Value(search, "items", json::array())) {
    if (Value(item, "type", std::string()) != "app") continue;
    matches.push_back({{"appid", Value(item, "id", std::int64_t{0})},
                       {"name", Value(item, "name", std::string())}});
  }
  return matches;
}

namespace {

// Steam's own search ranks relevance server-side, same trust level this
// file already gives SteamGridDB's own top autocomplete result
// (FetchGriddbCandidates) -- a generic title can still match the wrong
// game, which is the accepted tradeoff of matching by name at all.
//
// The Steam game whose name matches `name` ignoring case, spaces and punctuation; empty when none
// does. Only an exact match: a near one would be another game's art, ratings and fixes.
std::string FindSteamAppId(const std::string& name) {
  if (strings::IsGenericName(name)) return {};  // "New folder" is a game on Steam too
  const auto normalize = [](std::string_view text) {
    std::string out;
    for (const unsigned char c : text) {
      if (std::isalnum(c)) out += static_cast<char>(std::tolower(c));
    }
    return out;
  };
  // A scanned game's name is its folder's: "CloneDroneintheDangerZone" or
  // "Hollow_Knight" finds nothing until split into words.
  std::string term;
  for (std::size_t i = 0; i < name.size(); ++i) {
    const unsigned char c = name[i];
    if (c == '_' || c == '.' || c == '-') {
      term += ' ';
      continue;
    }
    if (i > 0 && std::isupper(c) && std::islower(static_cast<unsigned char>(name[i - 1])))
      term += ' ';
    term += static_cast<char>(c);
  }
  const auto matches = SearchSteam(term);
  if (!matches) return {};
  for (const json& match : *matches) {
    const std::int64_t id = match.value("appid", std::int64_t{0});
    if (id != 0 && normalize(match.value("name", std::string())) == normalize(name))
      return std::to_string(id);
  }
  return {};
}

// The last few answers about Steam apps, kept a minute: one game's fetch asks for the same app's
// store page and store item from several places.
class RecentAnswers {
 public:
  json Get(const std::string& appid, const std::function<json()>& fetch,
           const std::function<bool(const json&)>& keep) {
    {
      const auto now = std::chrono::steady_clock::now();
      const std::lock_guard lock(mutex_);
      std::erase_if(answers_, [&](const Answer& answer) {
        return now - answer.at > std::chrono::minutes(1);
      });
      for (const Answer& answer : answers_)
        if (answer.appid == appid) return answer.data;
    }
    json data = fetch();
    if (keep(data)) {
      const std::lock_guard lock(mutex_);
      if (answers_.size() == 8) answers_.pop_front();
      answers_.push_back({appid, std::chrono::steady_clock::now(), data});
    }
    return data;
  }

 private:
  struct Answer {
    std::string appid;
    std::chrono::steady_clock::time_point at;
    json data;
  };
  std::mutex mutex_;
  std::deque<Answer> answers_;
};

// Steam's store page data for an app.
json SteamAppDetails(const std::string& appid) {
  static RecentAnswers recent;
  return recent.Get(
      appid,
      [&] {
        return FetchJson(std::format(
            "https://store.steampowered.com/api/appdetails?appids={}&l=english", appid));
      },
      [&](const json& store) { return !store.is_discarded() && store.contains(appid); });
}

// The disk space Steam's minimum requirements ask for, in bytes; 0 when they don't say.
std::uintmax_t SteamStorageBytes(const std::string& appid) {
  const json store = SteamAppDetails(appid);
  if (store.is_discarded() || !store.contains(appid)) return 0;
  const json requirements =
      Value(Value(store[appid], "data", json::object()), "pc_requirements", json::object());
  const std::string text =
      requirements.is_object() ? Value(requirements, "minimum", std::string()) : std::string();
  // "<strong>Storage:</strong> 50 GB available space"
  static const std::regex kStorage(
      R"((storage|hard drive|hard disk|disk space|hdd)[^0-9]{0,40}(\d+(?:[.,]\d+)?)\s*(tb|gb|mb))",
      std::regex::icase);
  std::smatch match;
  if (!std::regex_search(text, match, kStorage)) return 0;
  std::string number = match[2];
  std::ranges::replace(number, ',', '.');
  const std::string unit = strings::ToLower(match[3].str());
  const double scale = unit == "tb" ? 1e12 : unit == "gb" ? 1e9 : 1e6;
  return static_cast<std::uintmax_t>(std::strtod(number.c_str(), nullptr) * scale);
}

// Whether an installed game is far too small to be the Steam game `appid` (a demo or another
// game of the same name): under a quarter of the space Steam asks for, and at least 2 GB short.
bool TooSmallFor(const model::Game& game, const std::string& appid) {
  if (game.install_path.empty() || model::WaitsFor(game, model::SetupStep::Install) ||
      game.status == model::GameStatus::Missing)
    return false;
  const std::uintmax_t needed = SteamStorageBytes(appid);
  if (needed < 2'000'000'000) return false;
  const std::uintmax_t has = paths::TreeBytes(game.install_path);
  return has > 0 && has < needed / 4 && needed - has >= 2'000'000'000;
}

// A game's Steam game: library::Identify's, or else the one of its exact name (or GOG's or its
// exe's name for it), searched at most once, unless it's far too small to be that game. What a
// search finds is kept as the metadata's "steam_match", where Identify finds it next.
class SteamMatcher {
 public:
  SteamMatcher(const config::Config& config, const model::Game& game) : game_(game) {
    const library::GameIdentity identity = library::Identify(config, game);
    // Known from something surer than its name: no search.
    if (identity.steam_from != "name") known_ = identity.steam_appid;
    if (identity.steam_from == "none") {
      found_ = std::string();  // the user said so: never searched
      return;
    }
    for (const std::string& name : {game.name, identity.title, identity.exe_title}) {
      if (!name.empty() && !std::ranges::contains(names_, name)) names_.push_back(name);
    }
  }
  const std::string& operator()() {
    if (found_) return *found_;
    found_ = known_;
    for (auto name = names_.begin(); found_->empty() && name != names_.end(); ++name)
      found_ = FindSteamAppId(*name);
    if (known_.empty() && !found_->empty() && TooSmallFor(game_, *found_)) {
      log::Info("{} is too small to be Steam app {}; not matching it", game_.name, *found_);
      found_->clear();
    }
    return *found_;
  }
  bool Known() const { return !known_.empty(); }
  // The Steam game, without searching for it: empty when it isn't known and wasn't searched.
  std::string Found() const { return found_ ? *found_ : known_; }
  // Keeps what a search found, or that it found nothing.
  void Record(json& info) const {
    if (found_ && known_.empty()) info["steam_match"] = *found_;
  }

 private:
  const model::Game& game_;
  std::vector<std::string> names_;
  std::string known_;
  std::optional<std::string> found_;
};

// One of Epic's keyImages from Legendary's cached metadata. Epic names the
// same art differently per title: most use DieselGameBox*, some
// DieselStoreFront* or OfferImage*. Tried in order.
constexpr std::string_view kEpicCoverTypes[] = {"DieselGameBoxTall", "DieselStoreFrontTall",
                                                "OfferImageTall", "Thumbnail"};
constexpr std::string_view kEpicHeroTypes[] = {"DieselGameBox", "DieselStoreFrontWide",
                                               "OfferImageWide"};

std::string FindKeyImage(const json& key_images, std::span<const std::string_view> types) {
  for (std::string_view type : types) {
    for (const auto& image : key_images) {
      if (Value(image, "type", std::string()) == type) return Value(image, "url", std::string());
    }
  }
  return {};
}

// One GetItems call for many Steam apps: assets, and with `details` the store info, review summary
// and the 20 tags Steam shows too. store_items in the order asked, or an empty array. No key
// needed.
json SteamStoreItems(const std::vector<std::string>& appids, bool details) {
  json ids = json::array();
  for (const std::string& appid : appids) ids.push_back({{"appid", std::stoll(appid)}});
  json request = {{"include_assets", true}};
  if (details) {
    request.update({{"include_basic_info", true},
                    {"include_reviews", true},
                    {"include_release", true},
                    {"include_tag_count", 20}});
  }
  const json input = {{"ids", ids},
                      {"context", {{"language", "english"}, {"country_code", "US"}}},
                      {"data_request", request}};
  const json items =
      FetchJson("https://api.steampowered.com/IStoreBrowseService/GetItems/v1?input_json=" +
                UrlEncode(input.dump()));
  return Value(Value(items, "response", json::object()), "store_items", json::array());
}

// Steam's vertical library cover from a store item's assets. Newer apps keep their art under a
// hashed path, so the fixed library_600x900.jpg 404s for them.
std::string SteamCoverUrl(const std::string& appid, const json& item) {
  const json assets = Value(item, "assets", json::object());
  const std::string format = Value(assets, "asset_url_format", std::string());
  // library_capsule is 300x450 despite its 600x900 name; the 2x one is 600x900.
  std::string file = Value(assets, "library_capsule_2x", std::string());
  if (file.empty()) file = Value(assets, "library_capsule", std::string());
  if (format.empty() || file.empty()) {
    return std::format("https://cdn.akamai.steamstatic.com/steam/apps/{}/library_600x900_2x.jpg",
                       appid);
  }
  std::string path = format;
  if (const std::size_t at = path.find("${FILENAME}"); at != std::string::npos) {
    path.replace(at, std::string_view("${FILENAME}").size(), file);
  }
  return "https://shared.akamai.steamstatic.com/store_item_assets/" + path;
}

// One app's GetItems item with details, an empty object when Steam didn't answer for it.
json SteamStoreItem(const std::string& appid) {
  static RecentAnswers recent;
  return recent.Get(
      appid,
      [&] {
        const json items = SteamStoreItems({appid}, true);
        return !items.empty() && Value(items[0], "success", 0) == 1 ? items[0] : json::object();
      },
      [](const json& item) { return !item.empty(); });
}

// `appid`'s item from a batch's answer, else asked for alone (a game the batch didn't answer for).
json SteamStoreItemFrom(const SteamItems* items, const std::string& appid) {
  if (items != nullptr) {
    if (const auto found = items->find(appid); found != items->end()) return found->second;
  }
  return SteamStoreItem(appid);
}

std::string SteamCoverUrl(const std::string& appid) {
  return SteamCoverUrl(appid, SteamStoreItem(appid));
}

void AddStoreItemReviews(const json& item, json& info);

// A GetItems store item's info and review summary, shaped like FetchSteamDetails' so a reader
// can't tell them apart.
void AddStoreItemDetails(const std::string& appid, const json& item, json& info) {
  const json basic = Value(item, "basic_info", json::object());
  const auto names = [&basic](const char* key) {
    json out = json::array();
    for (const json& entry : Value(basic, key, json::array())) {
      if (std::string name = Value(entry, "name", std::string()); !name.empty())
        out.push_back(std::move(name));
    }
    return out;
  };
  json steam = {{"appid", appid},
                {"short_description", Value(basic, "short_description", std::string())},
                {"developers", names("developers")},
                {"publishers", names("publishers")}};
  if (const std::int64_t released =
          Value(Value(item, "release", json::object()), "steam_release_date", std::int64_t{0});
      released > 0) {
    const std::time_t time = released;
    std::tm tm{};
    char text[32];
    if (gmtime_r(&time, &tm) && std::strftime(text, sizeof text, "%e %b, %Y", &tm) > 0) {
      steam["release_date"] = strings::Trim(text);
    }
  }
  info["steam"] = steam;
  AddStoreItemReviews(item, info);
}

// A GetItems store item's review summary, when it has one.
void AddStoreItemReviews(const json& item, json& info) {
  const json summary =
      Value(Value(item, "reviews", json::object()), "summary_filtered", json::object());
  if (const int total = Value(summary, "review_count", 0); total > 0) {
    const int positive =
        static_cast<int>(std::int64_t{total} * Value(summary, "percent_positive", 0) / 100);
    info["steam_reviews"] = {
        {"score_description", Value(summary, "review_score_label", std::string())},
        {"total_positive", positive},
        {"total_negative", total - positive},
        {"total_reviews", total}};
  }
}

// Steam's tag ids to their English names. Kept beside the metadata, since the list barely changes,
// and asked for again when Steam names a tag id it doesn't hold.
std::map<std::int64_t, std::string> SteamTagNames(store::MetadataStore& cache,
                                                  const std::set<std::int64_t>& needed) {
  static std::mutex mutex;
  static std::optional<std::chrono::steady_clock::time_point> asked_at;
  const std::lock_guard lock(mutex);
  constexpr const char* kList = "steam_tag_names";
  std::map<std::int64_t, std::string> names;
  const auto read = [&](const json& list) {
    for (const auto& tag : Value(Value(list, "response", json::object()), "tags", json::array())) {
      const std::int64_t id = Value(tag, "tagid", std::int64_t{0});
      const std::string name = Value(tag, "name", std::string());
      if (id != 0 && !name.empty()) names[id] = name;
    }
  };
  read(cache.ReadList(kList));
  if (std::ranges::all_of(needed, [&](std::int64_t id) { return names.contains(id); }))
    return names;
  // An id Steam no longer lists would otherwise refetch the list for every game.
  const auto now = std::chrono::steady_clock::now();
  if (asked_at && now - *asked_at < std::chrono::hours(1)) return names;
  asked_at = now;
  const json list =
      FetchJson("https://api.steampowered.com/IStoreService/GetTagList/v1/?language=english");
  if (list.is_discarded()) return names;
  names.clear();
  read(list);
  if (auto written = cache.WriteList(kList, list); !written) {
    log::Warn("could not keep Steam's tag names: {}", written.error().message);
  }
  return names;
}

// info["steam_tags"] from `appid`'s GetItems item, most voted first: the app they came from (null
// when no Steam game matched) and its tags. Left out when Steam didn't answer, so it's asked again.
void AddStoreItemTags(store::MetadataStore& cache, const std::string& appid, const json& item,
                      json& info) {
  if (!appid.empty() && Value(item, "success", 0) != 1) return;
  std::vector<std::int64_t> ids;
  for (const json& tag : Value(item, "tags", json::array()))
    ids.push_back(Value(tag, "tagid", std::int64_t{0}));
  const std::map<std::int64_t, std::string> names =
      ids.empty() ? std::map<std::int64_t, std::string>{}
                  : SteamTagNames(cache, {ids.begin(), ids.end()});
  std::vector<std::string> tags;
  for (const std::int64_t id : ids) {
    if (const auto name = names.find(id); name != names.end()) tags.push_back(name->second);
  }
  info["steam_tags"] = {{"appid", appid.empty() ? json(nullptr) : json(appid)},
                        {"tags", tags},
                        {"fetched_at", model::NowSeconds()}};
}

// GOG Galaxy's games database: art for a release on any store it
// integrates with ("gog", "steam", "itch", "amazon", ...), keyed by that
// store's own id. Public, no key. Returns the image URL for `field`
// ("vertical_cover", "horizontal_artwork", "logo"), or empty.
std::string GamesDbImageUrl(std::string_view platform, const std::string& external_id,
                            std::string_view field) {
  const std::string address =
      std::format("https://gamesdb.gog.com/platforms/{}/external_releases/{}", platform,
                  UrlEncode(external_id));
  // A game's cover and hero come from the same release, asked for one after the other.
  thread_local std::string last_address;
  thread_local json last_release;
  thread_local std::chrono::steady_clock::time_point last_at;
  const auto now = std::chrono::steady_clock::now();
  if (address != last_address || now - last_at > std::chrono::minutes(1)) {
    last_release = FetchJson(address);
    // A failed fetch isn't kept, so the next field asks again.
    last_address = last_release.is_object() ? address : std::string();
    last_at = now;
  }
  const json& release = last_release;
  std::string url = Value(
      Value(Value(release, "game", json::object()), std::string(field).c_str(), json::object()),
      "url_format", std::string());
  if (url.empty()) return {};
  for (const auto& [token, value] : {std::pair{"{formatter}", ""}, std::pair{"{ext}", "jpg"}}) {
    if (const std::size_t at = url.find(token); at != std::string::npos)
      url.replace(at, std::strlen(token), value);
  }
  return url;
}

// gamesdb's name for a Mira source, where it has one.
std::string_view GamesDbPlatform(const std::string& source) {
  if (source == "gog" || source == "itch" || source == "steam" || source == "amazon") return source;
  return {};
}

// The gamesdb platform and id for a game's store art: its store's, or for a game installed some
// other way the GOG id library::Identify found (an offline installer's). Empty when it has none.
std::pair<std::string, std::string> GamesDbRef(const config::Config& config,
                                               const model::Game& game) {
  if (const std::string_view platform = GamesDbPlatform(game.source); !platform.empty())
    return {std::string(platform), game.source_ref};
  if (const library::GameIdentity identity = library::Identify(config, game);
      identity.store == "gog")
    return {"gog", identity.store_id};
  return {};
}

// nile's cached library entry art for an Amazon product: square-ish, but
// better than nothing when gamesdb doesn't know the game.
std::string AmazonImageUrl(const std::string& product_id) {
  const json library = amazon::ReadNileFile("library.json");
  if (!library.is_array()) return {};
  for (const json& item : library) {
    const json product = Value(item, "product", json::object());
    if (Value(product, "id", std::string()) != product_id) continue;
    const json detail = Value(product, "productDetail", json::object());
    const json details = Value(detail, "details", json::object());
    for (const char* key : {"iconUrl", "logoUrl"}) {
      if (std::string url = Value(details, key, std::string()); !url.empty()) return url;
      if (std::string url = Value(detail, key, std::string()); !url.empty()) return url;
    }
  }
  return {};
}

// Legendary's cached catalog entry for a title, or null.
json LegendaryMeta(const std::string& app_name) {
  std::ifstream in(epic::LegendaryMetadataFile(app_name));
  const json parsed = in ? json::parse(in, nullptr, false) : json();
  if (parsed.is_discarded() || !parsed.is_object()) return nullptr;
  return Value(parsed, "metadata", json::object());
}

void AddEpicDetails(const std::string& app_name, const json& meta, json& info) {
  info["epic"] = {
      {"app_name", app_name},
      {"description", Value(meta, "description", std::string())},
      {"developer", Value(meta, "developer", std::string())},
  };
}

// A store's own cover for one of its games, from wherever it has one, into
// info's cover slot. Returns whether one landed.
// `steam_item`, when a batch already has the game's GetItems entry.
bool FetchStoreCover(const config::Config& config, const model::Game& game, json& info,
                     const json* steam_item = nullptr) {
  if (game.runner_ref.starts_with("steam:")) {
    const std::string appid = game.runner_ref.substr(std::string_view("steam:").size());
    const std::string url = steam_item ? SteamCoverUrl(appid, *steam_item) : SteamCoverUrl(appid);
    if (FetchArtworkInto(config, url, game.id, "steam_cdn", "cover", info)) return true;
  }
  if (game.source == "epic") {
    const json key_images = Value(LegendaryMeta(game.source_ref), "keyImages", json::array());
    if (const std::string url = FindKeyImage(key_images, kEpicCoverTypes);
        !url.empty() && FetchArtworkInto(config, url, game.id, "epic", "cover", info)) {
      return true;
    }
  }
  if (const auto [platform, ref] = GamesDbRef(config, game); !platform.empty() && !ref.empty()) {
    if (const std::string url = GamesDbImageUrl(platform, ref, "vertical_cover");
        !url.empty() && FetchArtworkInto(config, url, game.id, "gog_gamesdb", "cover", info)) {
      return true;
    }
  }
  if (game.source == "amazon") {
    if (const std::string url = AmazonImageUrl(game.source_ref);
        !url.empty() && FetchArtworkInto(config, url, game.id, "amazon", "cover", info)) {
      return true;
    }
  }
  return false;
}

// The itch.io page of an itch game or a free game from itch, from its store listing; empty if none.
std::string ItchPage(const store::MetadataStore& cache, const model::Game& game) {
  if (game.source != "itch" && game.source != "free") return {};
  std::string url = cache.CatalogUrl(game.source, game.source_ref);
  return url.contains(".itch.io/") ? url : std::string();
}

// A free game's cover from its list; empty for other games.
std::string ListedCover(const model::Game& game) {
  if (game.source != "free") return {};
  const auto manifest = freegames::Current();
  const freegames::Game* entry = freegames::Find(*manifest, game.source_ref);
  return entry != nullptr ? entry->cover : std::string();
}

// itch.io's own cover (landscape, sometimes animated), from its page's data.json.
bool FetchItchCover(const config::Config& config, const std::string& page, const model::Game& game,
                    json& info) {
  if (page.empty()) return false;
  std::string base = page.substr(0, page.find_first_of("?#"));
  while (base.ends_with('/')) base.pop_back();
  const json data = FetchJson(base + "/data.json", std::chrono::seconds(20));
  const std::string url = Value(data, "cover_image", std::string());
  return !url.empty() && FetchArtworkInto(config, url, game.id, "itch", "cover", info);
}

// Steam's store page, review summary, tags and ProtonDB tier for `appid`, whose GetItems item is
// `item` (asked for alongside when not given). Returns whether the store answered, so a
// rate-limited try can be made again.
bool FetchSteamDetails(const config::Config& config, store::MetadataStore& cache,
                       const std::string& appid, std::optional<json> item, json& info) {
  // Objects, since update() throws on the null left when ProtonDB has no report.
  json proton_info = json::object();
  std::jthread proton = Spawn([&] { FetchProtonDb(appid, proton_info); });
  std::jthread lookup;  // the GetItems item, when not given, asked for alongside
  if (!item) lookup = Spawn([&] { item = SteamStoreItem(appid); });
  const json store = SteamAppDetails(appid);
  if (!store.is_discarded() && store.contains(appid) && Value(store[appid], "success", false)) {
    const json data = Value(store[appid], "data", json::object());
    json steam_info = {
        {"appid", appid},
        {"short_description", Value(data, "short_description", std::string())},
        {"release_date", Value(Value(data, "release_date", json::object()), "date", std::string())},
        {"developers", Value(data, "developers", json::array())},
        {"publishers", Value(data, "publishers", json::array())},
        {"website", Value(data, "website", std::string())},
    };
    // Written only when the store actually gave a value, so a free game
    // reads as "no price" rather than as a price of "".
    if (const int score = Value(Value(data, "metacritic", json::object()), "score", 0); score > 0) {
      steam_info["metacritic_score"] = score;
    }
    if (const std::string price =
            Value(Value(data, "price_overview", json::object()), "final_formatted", std::string());
        !price.empty()) {
      steam_info["price"] = price;
    }
    json genres = json::array();
    for (const auto& genre : Value(data, "genres", json::array())) {
      const std::string description = Value(genre, "description", std::string());
      if (!description.empty()) genres.push_back(description);
    }
    steam_info["genres"] = genres;

    if (data.contains("pc_requirements") && data["pc_requirements"].is_object()) {
      steam_info["pc_requirements"] = {
          {"minimum", Value(data["pc_requirements"], "minimum", std::string())},
          {"recommended", Value(data["pc_requirements"], "recommended", std::string())},
      };
    }
    json dlc = json::array();
    for (const auto& id : Value(data, "dlc", json::array())) dlc.push_back(id);
    steam_info["dlc"] = dlc;
    json descriptors = json::array();
    if (data.contains("content_descriptors") && data["content_descriptors"].is_object()) {
      for (const auto& note : Value(data["content_descriptors"], "notes", json::array()))
        descriptors.push_back(note);
    }
    steam_info["content_descriptors"] = descriptors;
    if (data.contains("achievements")) {
      steam_info["achievements_total"] = Value(data["achievements"], "total", 0);
    }
    steam_info["controller_support"] = Value(data, "controller_support", std::string());
    // Full images and their 600x338 thumbnails, in step: a tile loads the thumbnail, a click the
    // full one.
    json screenshots = json::array();
    json thumbs = json::array();
    for (const auto& shot : Value(data, "screenshots", json::array())) {
      const std::string url = Value(shot, "path_full", std::string());
      if (url.empty()) continue;
      screenshots.push_back(url);
      const std::string thumb = Value(shot, "path_thumbnail", std::string());
      thumbs.push_back(thumb.empty() ? url : thumb);
    }
    steam_info["screenshots"] = screenshots;
    steam_info["screenshot_thumbs"] = thumbs;
    json movies = json::array();
    for (const auto& movie : Value(data, "movies", json::array())) {
      if (!movie.is_object()) continue;
      // Steam lists streams now; an mp4 only on older answers.
      std::string url = Value(movie, "hls_h264", std::string());
      if (url.empty() && movie.contains("mp4")) url = Value(movie["mp4"], "max", std::string());
      if (!url.empty()) movies.push_back(url);
    }
    steam_info["movies"] = movies;

    info["steam"] = steam_info;
  }
  if (lookup.joinable()) lookup.join();
  const json got = item.value_or(json::object());  // empty when the lookup threw
  AddStoreItemReviews(got, info);
  if (config.GetBool("tags.steam")) AddStoreItemTags(cache, appid, got, info);
  proton.join();
  info.update(proton_info);
  return !store.is_discarded();
}

void FetchSteamOwned(const config::Config& config, store::MetadataStore& cache,
                     const std::string& appid, const std::string& name, const std::string& game_id,
                     std::int64_t griddb_id, json& info, const SteamItems* items) {
  // One store request names the cover and carries the reviews and tags. The details don't touch
  // the art's keys, so they're fetched alongside it.
  const json item = SteamStoreItemFrom(items, appid);
  json details = json::object();
  bool answered = false;
  std::jthread details_thread =
      Spawn([&] { answered = FetchSteamDetails(config, cache, appid, item, details); });

  // Steam's own cover/hero go into art_candidates too, as the first entry --
  // otherwise there was no way back to it once you picked a SteamGridDB
  // alternate. Negative id: a real SteamGridDB id is always positive.
  constexpr std::int64_t kSteamCdnCandidateId = -1;

  const std::string cover_url = SteamCoverUrl(appid, item);
  if (FetchArtworkInto(config, cover_url, game_id, "steam_cdn", "cover", info,
                       kSteamCdnCandidateId)) {
    info["art_candidates"]["cover"] = json::array({{{"id", kSteamCdnCandidateId},
                                                    {"url", cover_url},
                                                    {"width", 600},
                                                    {"height", 900},
                                                    {"style", "steam"},
                                                    {"source", "steam_cdn"}}});
  }
  // Steam's own CDN serves this too, same appid, no key -- the wide banner
  // shown at the top of a game's store/library page, distinct from the
  // vertical library_600x900 cover above.
  const std::string hero_url =
      std::format("https://cdn.akamai.steamstatic.com/steam/apps/{}/library_hero.jpg", appid);
  if (FetchArtworkInto(config, hero_url, game_id, "steam_cdn", "hero", info,
                       kSteamCdnCandidateId)) {
    info["art_candidates"]["hero"] = json::array({{{"id", kSteamCdnCandidateId},
                                                   {"url", hero_url},
                                                   {"width", 3840},
                                                   {"height", 1240},
                                                   {"style", "steam"},
                                                   {"source", "steam_cdn"}}});
  }
  // Steam's own art above is already the default; this only adds
  // SteamGridDB's candidates as alternates, appended after the Steam entry
  // already seeded above, so Steam's own image stays first. Never fails the
  // fetch -- a Steam-owned game already has its cover either way.
  if (const std::string api_key = config.GetString("steamgriddb.api_key"); !api_key.empty()) {
    FetchGriddbCandidates(config, api_key, name, game_id, griddb_id, info, appid);
  }
  details_thread.join();
  info.update(details);
  if (!answered) info.erase("details_fetched");  // asked again next time, not after refresh_days
}

// Legendary's own catalog cache already has title metadata and store art
// URLs for every title it knows about, populated by `legendary list`, read
// here directly rather than hitting Epic's API again (Legendary already did
// that work). Never fails: a cold/missing cache entry (a title added before
// any `legendary list` refresh) falls back to SteamGridDB by name, same as
// any other non-Steam game.
void FetchEpicOwned(const config::Config& config, const std::string& app_name,
                    const std::string& name, const std::string& game_id, std::int64_t griddb_id,
                    json& info, const std::string& steam_appid) {
  if (const json meta = LegendaryMeta(app_name); !meta.is_null()) {
    AddEpicDetails(app_name, meta, info);

    // A tall cover and a wide hero, the same two slots Steam's CDN fills in
    // FetchSteamOwned above.
    const json key_images = Value(meta, "keyImages", json::array());

    // Steam CDN candidates use id -1 above; a real SteamGridDB id is always
    // positive, so any small negative id is safe as a fixed marker.
    constexpr std::int64_t kEpicCandidateId = -2;
    if (const std::string cover_url = FindKeyImage(key_images, kEpicCoverTypes);
        !cover_url.empty()) {
      if (FetchArtworkInto(config, cover_url, game_id, "epic", "cover", info, kEpicCandidateId)) {
        info["art_candidates"]["cover"] =
            json::array({{{"id", kEpicCandidateId}, {"url", cover_url}, {"source", "epic"}}});
      }
    }
    if (const std::string hero_url = FindKeyImage(key_images, kEpicHeroTypes); !hero_url.empty()) {
      if (FetchArtworkInto(config, hero_url, game_id, "epic", "hero", info, kEpicCandidateId)) {
        info["art_candidates"]["hero"] =
            json::array({{{"id", kEpicCandidateId}, {"url", hero_url}, {"source", "epic"}}});
      }
    }
  } else {
    info.erase("details_fetched");  // asked again next time, not after refresh_days
  }

  // Epic's own art above is already the default; SteamGridDB only adds
  // alternates, same trailing call FetchSteamOwned makes. Never fails the
  // fetch either way: Epic-owned art is there regardless of a key.
  if (const std::string api_key = config.GetString("steamgriddb.api_key"); !api_key.empty()) {
    FetchGriddbCandidates(config, api_key, name, game_id, griddb_id, info, steam_appid);
  }
}

// Lutris caches its own per-game art on disk, keyed by slug: <lutris_data_dir>/coverart/<slug>.jpg,
// <lutris_data_dir>/banners/<slug>.jpg, and (under XDG_DATA_HOME directly,
// not the lutris subdir) icons/hicolor/128x128/apps/lutris_<slug>.png.
// Lutris's has_custom_* pga.db columns mean "user overrode Lutris's own
// art", not "art exists" -- so the files are probed directly rather than
// trusting those columns. `url` is a file:// URI, which FetchArtworkInto allows for Lutris.
// Returns whether any Lutris art was found.
bool FetchLutrisOwned(const config::Config& config, const std::string& slug,
                      const std::string& game_id, json& info) {
  if (slug.empty() || slug.find('/') != std::string::npos) return false;
  bool found = false;

  // Steam CDN candidates use id -1, Epic -2 -- any small negative id is
  // safe as a fixed marker since a real SteamGridDB id is always positive.
  constexpr std::int64_t kLutrisCandidateId = -3;
  auto try_slot = [&](const fs::path& file, std::string_view slot) {
    std::error_code ec;
    if (!fs::exists(file, ec)) return;
    const std::string url = "file://" + FileUrlPath(file);
    if (FetchArtworkInto(config, url, game_id, "lutris", slot, info, kLutrisCandidateId)) {
      info["art_candidates"][std::string(slot)] =
          json::array({{{"id", kLutrisCandidateId}, {"url", url}, {"source", "lutris"}}});
      found = true;
    }
  };

  if (const auto data_dir = lutris::FindLutrisDataDir(config)) {
    try_slot(*data_dir / "coverart" / (slug + ".jpg"), "cover");
    try_slot(*data_dir / "banners" / (slug + ".jpg"), "hero");
  }
  const char* xdg_data_home = std::getenv("XDG_DATA_HOME");
  const fs::path data_home = (xdg_data_home && *xdg_data_home) ? fs::path(xdg_data_home)
                                                               : paths::Home() / ".local" / "share";
  try_slot(data_home / "icons" / "hicolor" / "128x128" / "apps" / ("lutris_" + slug + ".png"),
           "icon");

  return found;
}

// A non-Steam game's ProtonDB tier, reviews and tags from the Steam game it is: the one
// library::Identify knows, or with metadata.steam_by_name the one of exactly its name. A store's
// launcher isn't a game, nor is an emulator's game a Steam one, so neither gets any. Returns
// whether there was one.
bool AddSteamByName(const config::Config& config, store::MetadataStore& cache,
                    const model::Game& game, SteamMatcher& steam_match, json& info,
                    bool store_details) {
  if (game.source == "launcher" || emulators::ForGame(game) ||
      (!steam_match.Known() && !config.GetBool("metadata.steam_by_name")))
    return false;
  const std::string& exact = steam_match();
  steam_match.Record(info);
  // A library game sold on Steam under its exact name gets the store page too: description,
  // screenshots and trailers. Not store titles, which would be one appdetails call each.
  if (store_details && !exact.empty()) {
    if (!FetchSteamDetails(config, cache, exact, std::nullopt, info))
      info.erase("details_fetched");  // asked again next time, not after refresh_days
    return true;
  }
  json item;
  std::jthread lookup;
  if (!exact.empty()) lookup = Spawn([&] { item = SteamStoreItem(exact); });
  if (!exact.empty()) FetchProtonDb(exact, info);
  if (lookup.joinable()) lookup.join();
  AddStoreItemReviews(item, info);
  if (config.GetBool("tags.steam")) AddStoreItemTags(cache, exact, item, info);
  return !exact.empty();
}

// The store info, reviews, tags and ProtonDB tier, without art. Sets details_fetched unless
// Steam's store didn't answer, so a rate-limited try is made again.
void FetchDetails(const config::Config& config, store::MetadataStore& cache,
                  const model::Game& game, SteamMatcher& steam_match, json& info,
                  bool store_details, const SteamItems* items = nullptr) {
  bool answered = true;
  if (game.runner_ref.starts_with("steam:")) {
    const std::string appid = game.runner_ref.substr(std::string_view("steam:").size());
    std::optional<json> item;
    if (items != nullptr) {
      if (const auto found = items->find(appid); found != items->end()) item = found->second;
    }
    answered = FetchSteamDetails(config, cache, appid, item, info);
  } else {
    if (game.source == "epic") {
      if (const json meta = LegendaryMeta(game.source_ref); !meta.is_null())
        AddEpicDetails(game.source_ref, meta, info);
    }
    AddSteamByName(config, cache, game, steam_match, info, store_details);
  }
  if (answered) {
    info["details_fetched"] = model::NowSeconds();
    info["details_version"] = kDetailsVersion;
  }
}

Result<void> FetchNonSteam(const config::Config& config, store::MetadataStore& cache,
                           const model::Game& game, std::int64_t griddb_id, json& info) {
  const std::string& name = game.name;
  const std::string& game_id = game.id;
  // Independent of the SteamGridDB key below -- ProtonDB's own by-AppID
  // lookup needs no key, only a best-matched AppID, so this runs first and
  // can still leave something cached even when there's no key for cover art.
  SteamMatcher steam_match(config, game);
  const bool found_protondb =
      AddSteamByName(config, cache, game, steam_match, info, /*store_details=*/true);

  const std::string api_key = config.GetString("steamgriddb.api_key");
  if (!api_key.empty())
    FetchGriddbCandidates(config, api_key, name, game_id, griddb_id, info, steam_match.Found());

  // No key, or SteamGridDB had nothing: Steam's own art, for the Steam game it is.
  if (!info.contains("artwork") &&
      (steam_match.Known() || config.GetBool("metadata.steam_by_name"))) {
    if (const std::string appid = steam_match(); !appid.empty()) {
      FetchArtworkInto(config, SteamCoverUrl(appid), game_id, "steam_cdn", "cover", info);
      if (!info.contains("hero")) {
        FetchArtworkInto(
            config,
            std::format("https://cdn.akamai.steamstatic.com/steam/apps/{}/library_hero.jpg", appid),
            game_id, "steam_cdn", "hero", info);
      }
    }
    steam_match.Record(info);
  }

  // An error rather than a silent skip when there's nothing to show and no
  // key: reporting success left the caller with a cache entry, a
  // game.metadata_ready event and no picture, which reads as "Mira looked
  // and there was nothing" rather than "Mira was never given the one thing
  // it needed". A found ProtonDB tier is still something, though.
  if (api_key.empty() && !info.contains("artwork") && !found_protondb) {
    return NoGriddbKey("no cover found for this game without a SteamGridDB API key");
  }
  return {};
}

// Adobe's and Microsoft's apps and Creative Cloud itself, by source and ref: their SteamGridDB
// entries, since a search for "Word" finds games. 0: an app with no entry there, left without art.
struct KnownApp {
  std::string_view source;
  std::string_view ref;
  std::int64_t griddb_id;
};
constexpr KnownApp kKnownApps[] = {
    {"launcher", "adobe", 5274606},      {"adobe", "photoshop", 5260300},
    {"adobe", "illustrator", 5264673},   {"adobe", "premiere-pro", 5260302},
    {"adobe", "after-effects", 5261148}, {"adobe", "audition", 5260301},
    {"adobe", "media-encoder", 5261149}, {"adobe", "lightroom-classic", 5354035},
    {"adobe", "animate", 5358622},       {"adobe", "bridge", 5264672},
    {"office", "word", 5280911},         {"office", "excel", 5280913},
    {"office", "powerpoint", 5280912},   {"office", "outlook", 5433991},
    {"office", "onenote", 5433990},      {"office", "access", 5433989},
    {"office", "publisher", 5433992},
};

// Whether `game` is one of those apps, and its entry.
std::optional<std::int64_t> KnownAppGriddbId(const model::Game& game) {
  const auto app = std::ranges::find_if(kKnownApps, [&](const KnownApp& a) {
    return a.source == game.source && a.ref == game.source_ref;
  });
  if (app != std::end(kKnownApps)) return app->griddb_id;
  if (game.source == "adobe" || game.source == "office") return 0;
  return std::nullopt;
}

}  // namespace

std::optional<bool> SteamSaysSoftware(const std::string& name) {
  const std::string appid = FindSteamAppId(name);
  if (appid.empty()) return std::nullopt;
  const json items = SteamStoreItems({appid}, false);
  if (items.empty()) return std::nullopt;
  switch (Value(items[0], "type", -1)) {
    case 0:
      return false;  // game
    case 6:
      return true;  // software
    default:
      return std::nullopt;
  }
}

Result<json> SearchSteamGridDb(const config::Config& config, const std::string& name) {
  const std::string api_key = config.GetString("steamgriddb.api_key");
  if (api_key.empty()) return NoGriddbKey("searching SteamGridDB needs an API key");
  const json search = GriddbJson(
      std::format("Authorization: Bearer {}", api_key),
      std::format("https://www.steamgriddb.com/api/v2/search/autocomplete/{}", UrlEncode(name)));
  if (search.is_discarded() || !Value(search, "success", false)) {
    return Err("steamgriddb_error", "SteamGridDB search failed");
  }
  json matches = json::array();
  for (const json& item : Value(search, "data", json::array())) {
    json match = {{"id", Value(item, "id", std::int64_t{0})},
                  {"name", Value(item, "name", std::string())}};
    if (item.contains("release_date") && item["release_date"].is_number())
      match["release_date"] = item["release_date"];
    matches.push_back(std::move(match));
  }
  return matches;
}

std::filesystem::path ArtworkDir(const config::Config& config, const std::string& game_id) {
  return config.File().parent_path() / "artwork" / game_id;
}

// A cover the user picked, uploaded or removed (RemoveArtwork leaves no file).
bool CoverPicked(const json& info) {
  return info.contains("artwork") && info["artwork"].is_object() &&
         Value(info["artwork"], "chosen", false);
}

constexpr std::array<std::pair<const char*, const char*>, 4> kArtSlots = {
    {{"cover", "artwork"}, {"hero", "hero"}, {"logo", "logo"}, {"icon", "icon"}}};

// Whether a slot's record names a file of ours that's gone.
bool SlotFileMissing(const fs::path& dir, const json& slot) {
  const std::string name = Value(slot, "file", std::string());
  std::error_code ec;
  return PlainFileName(name) && !fs::exists(dir / name, ec);
}

// Slots the user picked by hand carry over; FetchArtworkInto then leaves them be. One whose file
// is gone doesn't, so the fetch fills it again.
void CarryChosenSlots(const fs::path& dir, const json& old, json& info) {
  for (const auto& [key, value] : old.items()) {
    if (value.is_object() && Value(value, "chosen", false) && !SlotFileMissing(dir, value))
      info[key] = value;
  }
}

// A hand pick in `old` whose file is gone is downloaded again from the candidate it was, looked up
// in `listing`'s candidates; an upload can't be, so its slot gets the fetch's own choice.
void RestoreLostPicks(const config::Config& config, const std::string& game_id, const json& old,
                      const json& listing, json& info) {
  const fs::path dir = ArtworkDir(config, game_id);
  for (const auto& [slot, key] : kArtSlots) {
    const json picked = Value(old, key, json::object());
    if (!Value(picked, "chosen", false) || !SlotFileMissing(dir, picked) ||
        !picked.contains("candidate_id"))
      continue;
    if (const json now = Value(info, key, json::object());
        Value(now, "chosen", false) && !SlotFileMissing(dir, now))
      continue;  // already restored
    const std::int64_t id = Value(picked, "candidate_id", std::int64_t{0});
    for (const json& candidate :
         Value(Value(listing, "art_candidates", json::object()), slot, json::array())) {
      if (Value(candidate, "id", std::int64_t{-1}) != id) continue;
      if (FetchArtworkInto(config, Value(candidate, "url", std::string()), game_id,
                           Value(candidate, "source", std::string("steamgriddb")), slot, info, id,
                           /*picked=*/true))
        info[key]["chosen"] = true;
      break;
    }
  }
}

Result<void> Fetch(const config::Config& config, store::MetadataStore& cache,
                   const model::Game& game, const SteamItems* items) {
  json info = {{"fetched_at", model::NowSeconds()},
               {"details_fetched", model::NowSeconds()},
               {"details_version", kDetailsVersion}};
  const json old = cache.Read(game.id);
  const fs::path dir = ArtworkDir(config, game.id);
  CarryChosenSlots(dir, old, info);
  RestoreLostPicks(config, game.id, old, old, info);
  // For FetchGriddbCandidates only; never written.
  info["previous"] = {{"steamgriddb_id", old.value("steamgriddb_id", json())}};
  for (const char* key : {"artwork", "hero", "logo", "icon"}) {
    if (old.contains(key)) info["previous"][key] = old[key];
  }
  const std::int64_t griddb_id =
      config::Resolver(config, game.overrides).GetInt("metadata.steamgriddb_id");

  // Checked before the steam: prefix below: an Epic game's runner_ref is
  // "proton:..."/"wine:..." (it's launched through Mira's own Wine/Proton
  // runners, not Legendary; see epic/Legendary.h), indistinguishable from
  // a Lutris or scanned Windows game by runner_ref alone.
  if (game.source == "epic") {
    info["source"] = "epic";
    FetchEpicOwned(config, game.source_ref, game.name, game.id, griddb_id, info,
                   library::Identify(config, game).steam_appid);
  } else if (game.source == "lutris") {
    // Lutris's cached art first; the generic fetch still adds ProtonDB and
    // SteamGridDB alternates, and covers games with no Lutris art.
    info["source"] = "lutris";
    const bool found = config.GetBool("lutris.import_art") &&
                       FetchLutrisOwned(config, game.source_ref, game.id, info);
    if (Result<void> fetched = FetchNonSteam(config, cache, game, griddb_id, info);
        !fetched && !found) {
      return std::unexpected(fetched.error());
    }
  } else if (const std::optional<std::int64_t> app_id = KnownAppGriddbId(game)) {
    info["source"] = "steamgriddb";
    const std::string api_key = config.GetString("steamgriddb.api_key");
    if (api_key.empty()) return NoGriddbKey("no cover for this app without a SteamGridDB API key");
    if (const std::int64_t id = griddb_id != 0 ? griddb_id : *app_id; id > 0) {
      FetchGriddbCandidates(config, api_key, game.name, game.id, id, info);
    }
  } else if (game.runner_ref.starts_with("steam:")) {
    info["source"] = "steam";
    FetchSteamOwned(config, cache, game.runner_ref.substr(std::string_view("steam:").size()),
                    game.name, game.id, griddb_id, info, items);
  } else if (const std::string cover = ListedCover(game);
             !cover.empty() && FetchArtworkInto(config, cover, game.id, "free", "cover", info)) {
    info["source"] = "free";  // else, if it went missing, found like any other game's
  } else if (const std::string itch = ItchPage(cache, game); !itch.empty()) {
    // Portrait art first: Steam's or SteamGridDB's. itch.io's own landscape cover is the fallback.
    info["source"] = "steamgriddb";
    Result<void> fetched = FetchNonSteam(config, cache, game, griddb_id, info);
    if (!info.contains("artwork") &&
        (FetchStoreCover(config, game, info) || FetchItchCover(config, itch, game, info))) {
      info["source"] = "itch";
      fetched = {};
    }
    if (!fetched) return std::unexpected(fetched.error());
  } else {
    // GOG, itch and Amazon games have their store's own art in gamesdb;
    // SteamGridDB then only adds alternates, so it may fail.
    const bool found = FetchStoreCover(config, game, info);
    const auto [platform, ref] = GamesDbRef(config, game);
    info["source"] = !found ? "steamgriddb" : platform.empty() ? game.source : platform;
    if (found) {
      if (!platform.empty() && !ref.empty()) {
        if (const std::string hero = GamesDbImageUrl(platform, ref, "horizontal_artwork");
            !hero.empty()) {
          FetchArtworkInto(config, hero, game.id, "gog_gamesdb", "hero", info);
        }
      }
    }
    // Returned before anything is written: a failure here means nothing was
    // fetched, and a cache file would make the next attempt look answered.
    if (Result<void> fetched = FetchNonSteam(config, cache, game, griddb_id, info);
        !fetched && !found) {
      return std::unexpected(fetched.error());
    }
  }

  info.erase("previous");
  RestoreLostPicks(config, game.id, old, info, info);  // from the candidates just listed
  // A pick made while this fetch ran stays.
  const std::lock_guard lock(MetadataFileMutex());
  CarryChosenSlots(dir, cache.Read(game.id), info);
  return cache.Write(game.id, info);
}

bool ArtFilesMissing(const config::Config& config, const std::string& game_id, const json& info) {
  const fs::path dir = ArtworkDir(config, game_id);
  return std::ranges::any_of(kArtSlots, [&](const auto& slot) {
    return SlotFileMissing(dir, Value(info, slot.second, json::object()));
  });
}

namespace {

Result<void> FetchTitleWith(const config::Config& config, store::MetadataStore& cache,
                            const model::Game& game, const json* steam_item) {
  const json cached = cache.Read(game.id);
  json info = {{"fetched_at", model::NowSeconds()}, {"source", game.source}};
  SteamMatcher steam_match(config, game);

  if (config.GetBool("metadata.title_details") && !DetailsFresh(config, cached, /*title=*/true)) {
    if (steam_item && Value(*steam_item, "success", 0) == 1) {
      const std::string appid = game.runner_ref.substr(std::string_view("steam:").size());
      AddStoreItemDetails(appid, *steam_item, info);
      if (config.GetBool("tags.steam")) AddStoreItemTags(cache, appid, *steam_item, info);
      FetchProtonDb(appid, info);
      info["details_fetched"] = model::NowSeconds();
      info["details_version"] = kDetailsVersion;
    } else {
      FetchDetails(config, cache, game, steam_match, info, /*store_details=*/false);
    }
  }

  const std::string api_key = config.GetString("steamgriddb.api_key");
  const bool picked = CoverPicked(cached);
  if (!picked && !cache.ArtFor(game.id, "cover")) {
    // An itch game's own cover is landscape: portrait art from Steam or SteamGridDB goes first.
    const std::string itch = ItchPage(cache, game);
    const std::string listed = ListedCover(game);
    const bool by_name =
        listed.empty() || !FetchArtworkInto(config, listed, game.id, "free", "cover", info);
    if (by_name && !itch.empty() && game.source != "steam" &&
        (steam_match.Known() || config.GetBool("metadata.steam_by_name"))) {
      if (const std::string& appid = steam_match(); !appid.empty())
        FetchArtworkInto(config, SteamCoverUrl(appid), game.id, "steam_cdn", "cover", info);
    }
    if (by_name && !info.contains("artwork") &&
        (!itch.empty() || !FetchStoreCover(config, game, info, steam_item)) && !api_key.empty()) {
      const std::string auth_header = std::format("Authorization: Bearer {}", api_key);
      // The match the user picked, else the name's top match.
      const std::int64_t matched = Value(cached, "steamgriddb_id", std::int64_t{0});
      if (const std::int64_t griddb_id =
              matched != 0 ? matched : FindGriddbId(auth_header, game.name).value_or(0);
          griddb_id != 0) {
        FetchGriddbSlot(config, auth_header, griddb_id, game.id, "grids", "cover", info);
      }
    }
    // Same last resort as a tracked game's: Steam's art for the same name.
    if (by_name && !info.contains("artwork") && game.source != "steam" &&
        (steam_match.Known() || config.GetBool("metadata.steam_by_name"))) {
      if (const std::string& appid = steam_match(); !appid.empty()) {
        FetchArtworkInto(config, SteamCoverUrl(appid), game.id, "steam_cdn", "cover", info);
      }
      steam_match.Record(info);
    }
    if (!info.contains("artwork") && !itch.empty() &&
        !FetchStoreCover(config, game, info, steam_item))
      FetchItchCover(config, itch, game, info);
    if (info.contains("artwork"))
      RefitSlot(ArtworkDir(config, game.id), info["artwork"], ArtBox(config, "cover", true));
  }

  // Merged into any fuller record rather than replacing it.
  {
    const std::lock_guard lock(MetadataFileMutex());
    json merged = cache.Read(game.id);
    for (const auto& [key, value] : info.items()) {
      if (!(merged.contains(key) && merged[key].is_object() && Value(merged[key], "chosen", false)))
        merged[key] = value;
    }
    if (auto written = cache.Write(game.id, merged); !written) return written;
  }
  if (!picked && !cache.ArtFor(game.id, "cover")) {
    if (api_key.empty())
      return NoGriddbKey("no cover found for this game without a SteamGridDB API key");
    return Err("no_artwork", "no cover found for \"" + game.name + "\"");
  }
  return {};
}

}  // namespace

Result<void> FetchTitle(const config::Config& config, store::MetadataStore& cache,
                        const model::Game& game) {
  return FetchTitleWith(config, cache, game, nullptr);
}

std::vector<Result<void>> FetchSteamTitles(const config::Config& config,
                                           store::MetadataStore& cache,
                                           const std::vector<model::Game>& titles) {
  std::vector<std::string> appids;
  for (const model::Game& title : titles)
    appids.push_back(title.runner_ref.substr(std::string_view("steam:").size()));
  std::map<std::string, json> items;
  for (const json& item : SteamStoreItems(appids, config.GetBool("metadata.title_details"))) {
    items[std::to_string(Value(item, "appid", std::int64_t{0}))] = item;
  }

  std::vector<Result<void>> results(titles.size(),
                                    Err("fetch_failed", "the fetch stopped unexpectedly"));
  std::atomic<std::size_t> next{0};
  const auto work = [&] {
    for (std::size_t i; (i = next++) < titles.size();) {
      const auto item = items.find(appids[i]);
      results[i] =
          FetchTitleWith(config, cache, titles[i], item == items.end() ? nullptr : &item->second);
    }
  };
  {
    // A few at a time: each is a ProtonDB lookup and a cover download.
    std::vector<std::jthread> workers;
    for (int i = 0; i < 4; ++i) workers.push_back(Spawn(work));
  }
  return results;
}

Result<void> RefreshDetails(const config::Config& config, store::MetadataStore& cache,
                            const model::Game& game, const SteamItems* items) {
  json info = json::object();
  SteamMatcher steam_match(config, game);
  FetchDetails(config, cache, game, steam_match, info, /*store_details=*/true, items);
  if (!info.contains("details_fetched"))
    return Err("details_unavailable", "the store didn't answer");
  const std::lock_guard lock(MetadataFileMutex());
  json merged = cache.Read(game.id);
  if (merged.empty()) return Err("metadata_not_found", "no metadata cached for this game yet");
  merged.update(info);
  return cache.Write(game.id, merged);
}

bool TitleNeedsFetch(const config::Config& config, const store::MetadataStore& cache,
                     const std::string& id) {
  // None yet, or its file is gone; a cover removed on purpose stays removed.
  if (!cache.ArtFor(id, "cover") && !CoverPicked(cache.Read(id))) return true;
  return config.GetBool("metadata.title_details") &&
         !DetailsFresh(config, cache.Read(id), /*title=*/true, id);
}

bool DetailsFresh(const config::Config& config, const json& info, bool title, std::string_view id) {
  const std::int64_t fetched = Value(info, "details_fetched", std::int64_t{0});
  if (fetched == 0 ||
      Value(info, "details_version", 1) < (title ? kTitleDetailsVersion : kDetailsVersion))
    return false;
  const std::int64_t days = config.GetInt("metadata.refresh_days");
  if (days == 0) return true;
  // Each game's limit is up to 20% shorter or longer, by a hash of its id, so a whole library
  // fetched on one day doesn't go stale on one day.
  std::uint32_t hash = 2166136261u;
  for (const char c : id) hash = (hash ^ static_cast<unsigned char>(c)) * 16777619u;
  const std::int64_t spread = static_cast<std::int64_t>(hash % 401) - 200;  // -20.0% .. +20.0%
  const std::int64_t limit = days * 86400 * (1000 + spread) / 1000;
  return model::NowSeconds() - fetched < limit;
}

SteamItems FetchSteamItems(std::span<const std::string> appids) {
  SteamItems items;
  constexpr std::size_t kBatch = 50;
  for (std::size_t start = 0; start < appids.size(); start += kBatch) {
    const std::vector<std::string> batch(appids.begin() + start,
                                         appids.begin() + std::min(appids.size(), start + kBatch));
    for (const json& item : SteamStoreItems(batch, true)) {
      if (Value(item, "success", 0) != 1) continue;
      items[std::to_string(Value(item, "appid", std::int64_t{0}))] = item;
    }
  }
  return items;
}

void FitCachedArt(const config::Config& config, store::MetadataStore& cache,
                  const std::function<bool(const std::string&)>& is_title) {
  const std::vector<std::string> ids = cache.PendingFits();
  if (ids.empty()) return;
  log::Info("shrinking the art of {} cached games", ids.size());
  constexpr std::array<std::pair<const char*, const char*>, 4> kFitted = {
      {{"cover", "artwork"}, {"hero", "hero"}, {"logo", "logo"}, {"icon", "icon"}}};
  for (const std::string& id : ids) {
    if (ThisTaskStop().stop_requested()) return;  // the rest resume next start
    const fs::path dir = ArtworkDir(config, id);
    const json before = cache.Read(id);
    const bool title = is_title(id);

    // Fitted beside the originals without the lock: decoding takes a while.
    struct Fit {
      const char* key;
      std::string old_name;
      fs::path temp, dest;
    };
    std::vector<Fit> fits;
    for (const auto& [slot, key] : kFitted) {
      const std::string name = Value(Value(before, key, json::object()), "file", std::string());
      if (!PlainFileName(name)) continue;
      const auto fitted = FitImage(dir / name, ArtBox(config, slot, title));
      if (!fitted) continue;
      fs::path dest = dir / name;
      dest.replace_extension(fitted->ext);
      const fs::path temp = dest.string() + ".fitting";
      if (WriteFileAtomic(temp, fitted->bytes, "artwork_write_failed"))
        fits.push_back({key, name, temp, dest});
    }

    std::vector<fs::path> stale;  // removed once the record no longer names them
    bool saved = true;
    {
      const std::lock_guard lock(MetadataFileMutex());
      json info = cache.Read(id);
      std::error_code ec;
      for (const Fit& fit : fits) {
        // A fetch that replaced the slot meanwhile wins.
        if (Value(Value(info, fit.key, json::object()), "file", std::string()) != fit.old_name) {
          fs::remove(fit.temp, ec);
          continue;
        }
        fs::rename(fit.temp, fit.dest, ec);
        if (ec) {
          fs::remove(fit.temp, ec);
          continue;
        }
        info[fit.key]["file"] = fit.dest.filename().string();
        info[fit.key]["content_type"] = FileContentType(fit.dest);
        if (fit.dest != dir / fit.old_name) stale.push_back(dir / fit.old_name);
      }
      for (const char* key : {"capsule", "header"}) {
        if (const std::string name = Value(Value(info, key, json::object()), "file", std::string());
            PlainFileName(name)) {
          stale.push_back(dir / name);
        }
        info.erase(key);
      }
      if (!info.empty()) {
        if (auto written = cache.Write(id, info); !written) {
          log::Warn("couldn't save {}'s fitted art: {}", id, written.error().message);
          saved = false;
        }
      }
    }
    if (!saved) continue;  // tried again next start; the originals are still there
    std::error_code ec;
    for (const fs::path& file : stale) fs::remove(file, ec);
    cache.FitDone(id);
  }
}

void PruneOrphanArt(const config::Config& config, const store::MetadataStore& cache) {
  const fs::path root = config.File().parent_path() / "artwork";
  const auto cutoff = fs::file_time_type::clock::now() - std::chrono::days(1);
  std::error_code ec;
  int pruned = 0;
  for (const auto& entry : fs::directory_iterator(root, ec)) {
    const std::string id = entry.path().filename().string();
    std::error_code entry_ec;
    if (!entry.is_directory(entry_ec)) continue;
    if (cache.Has(id)) {
      // Downloads and fits a killed mirad left half done; an hour old, so none still running.
      for (const auto& file : fs::directory_iterator(entry.path(), entry_ec)) {
        const std::string name = file.path().filename().string();
        std::error_code file_ec;
        if ((name.contains(".part") || name.ends_with(".fitting")) &&
            (fs::last_write_time(file.path(), file_ec) <
             fs::file_time_type::clock::now() - std::chrono::hours(1)) &&
            !file_ec)
          fs::remove(file.path(), file_ec);
      }
      continue;
    }
    if (fs::last_write_time(entry.path(), entry_ec) > cutoff) continue;
    fs::remove_all(entry.path(), entry_ec);
    ++pruned;
  }
  if (pruned > 0) log::Info("removed the art of {} games no longer cached", pruned);
}

// One pick or upload at a time, so two for one slot can't land their files and records in a
// different order.
std::mutex& PickMutex() {
  static std::mutex picking;
  return picking;
}

Result<void> SelectArtwork(const config::Config& config, store::MetadataStore& cache,
                           const std::string& game_id, const std::string& slot,
                           std::int64_t candidate_id) {
  // The download itself runs without MetadataFileMutex, which every other game's fetch also needs.
  const std::lock_guard pick_lock(PickMutex());
  const auto read_info = [&]() -> Result<json> {
    if (!cache.Has(game_id))
      return Err("metadata_not_found", "no metadata cached for this game yet");
    return cache.Read(game_id);
  };
  std::unique_lock lock(MetadataFileMutex());
  Result<json> read = read_info();
  if (!read) return std::unexpected(read.error());
  const json info = std::move(*read);

  if (!info.contains("art_candidates") || !info["art_candidates"].contains(slot)) {
    return Err("no_candidates", "no candidate list cached for this slot");
  }
  std::string url;
  // Cache entries written before candidates carried their own source (either
  // this field, pre-dating it entirely) default to "steamgriddb" -- every
  // candidate was one before the Steam CDN entry existed.
  std::string source = "steamgriddb";
  for (const auto& candidate : info["art_candidates"][slot]) {
    if (Value(candidate, "id", std::int64_t{-1}) == candidate_id) {
      url = Value(candidate, "url", std::string());
      source = Value(candidate, "source", std::string("steamgriddb"));
      break;
    }
  }
  if (url.empty()) return Err("candidate_not_found", "no such candidate id for this slot");

  // Looked up by id against the list this same code already fetched and
  // cached, rather than accepting a caller-supplied URL directly -- so the
  // daemon never ends up fetching an arbitrary URL on the API's behalf. No
  // credentials on the download itself -- see FetchArtworkInto.
  lock.unlock();
  const std::string key = slot == "cover" ? "artwork" : slot;
  json downloaded = json::object();  // without the slot's "chosen", which would skip the download
  if (!FetchArtworkInto(config, url, game_id, source, slot, downloaded, candidate_id,
                        /*picked=*/true)) {
    return Err("download_failed", "couldn't download the selected image", kConnectionHint);
  }

  // Read again: a fetch may have rewritten the file during the download.
  lock.lock();
  Result<json> current = read_info();
  if (!current) return std::unexpected(current.error());
  (*current)[key] = std::move(downloaded[key]);
  (*current)[key]["chosen"] = true;  // a refresh (Fetch) keeps it
  return cache.Write(game_id, *current);
}

Result<void> UploadArtwork(const config::Config& config, store::MetadataStore& cache,
                           const std::string& game_id, const std::string& slot,
                           std::string_view bytes) {
  if (slot != "cover" && slot != "hero" && slot != "logo" && slot != "icon") {
    return Err("invalid_type", "unknown art slot");
  }
  if (bytes.empty()) return Err("missing_image", "no image was sent");
  const bool png = bytes.starts_with("\x89PNG");
  if (!png && !bytes.starts_with("\xFF\xD8\xFF"))
    return Err("unsupported_image", "only PNG and JPEG images can be used");
  const std::lock_guard pick_lock(PickMutex());

  const fs::path dir = ArtworkDir(config, game_id);
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec)
    return Err("artwork_write_failed",
               "couldn't create the game's artwork folder: " + ec.message());
  const std::string ext = png ? ".png" : ".jpg";
  const fs::path part = dir / std::format("{}.upload{}.part", slot, ext);
  if (auto written = WriteFileAtomic(part, bytes, "artwork_write_failed"); !written)
    return std::unexpected(written.error());
  fs::path dest = dir / std::format("{}.chosen{}", slot, ext);
  if (!IsImage(part) || !CommitArt(part, dest, ArtBox(config, slot))) {
    fs::remove(part, ec);
    return Err("unsupported_image", "couldn't read that image");
  }

  const std::lock_guard lock(MetadataFileMutex());
  json info = cache.Read(game_id);
  info[slot == "cover" ? "artwork" : slot] = {{"file", dest.filename().string()},
                                              {"content_type", FileContentType(dest)},
                                              {"source", "upload"},
                                              {"chosen", true}};
  return cache.Write(game_id, info);
}

Result<void> RemoveArtwork(const config::Config& config, store::MetadataStore& cache,
                           const std::string& game_id, const std::string& slot) {
  if (slot != "cover" && slot != "hero" && slot != "logo" && slot != "icon") {
    return Err("invalid_type", "unknown art slot");
  }
  const std::lock_guard pick_lock(PickMutex());
  const std::lock_guard lock(MetadataFileMutex());
  json info = cache.Read(game_id);
  info[slot == "cover" ? "artwork" : slot] = {{"source", "none"}, {"chosen", true}};
  if (auto written = cache.Write(game_id, info); !written) return written;
  // The slot's own picks and uploads; the automatic image stays for SteamGridDB's candidates.
  std::error_code ec;
  for (const fs::path& file : paths::ListDir(ArtworkDir(config, game_id))) {
    if (file.filename().string().starts_with(slot + ".chosen")) fs::remove(file, ec);
  }
  return {};
}

Result<void> MatchTitle(store::MetadataStore& cache, const std::string& id,
                        std::int64_t griddb_id) {
  const std::lock_guard lock(MetadataFileMutex());
  json info = cache.Read(id);
  if (griddb_id == 0) {
    info.erase("steamgriddb_id");
  } else {
    info["steamgriddb_id"] = griddb_id;
  }
  if (info.contains("art_candidates") && info["art_candidates"].is_object()) {
    for (auto& [slot, list] : info["art_candidates"].items()) {
      if (!list.is_array()) continue;
      json kept = json::array();
      for (const json& candidate : list) {
        if (Value(candidate, "source", std::string("steamgriddb")) != "steamgriddb")
          kept.push_back(candidate);
      }
      list = std::move(kept);
    }
  }
  return cache.Write(id, info);
}

Result<json> FetchCandidatePage(const config::Config& config, store::MetadataStore& cache,
                                const std::string& game_id, const std::string& slot, int page,
                                const std::string& name, const CandidateFilter& filter) {
  const std::string_view endpoint = slot == "cover"  ? "grids"
                                    : slot == "hero" ? "heroes"
                                    : slot == "logo" ? "logos"
                                    : slot == "icon" ? "icons"
                                                     : "";
  if (endpoint.empty()) return Err("invalid_type", "unknown art slot");
  const auto styles = GriddbStyles(endpoint);
  if (!filter.style.empty() && std::ranges::find(styles, filter.style) == styles.end())
    return Err("invalid_style", "SteamGridDB has no such style for this slot");
  const bool nsfw = config.GetBool("steamgriddb.nsfw");
  if (filter.adult && !nsfw) return Err("adult_art_off", "steamgriddb.nsfw is off");
  const std::string api_key = config.GetString("steamgriddb.api_key");
  if (api_key.empty()) return NoGriddbKey("browsing SteamGridDB's art needs an API key");

  const std::string auth_header = std::format("Authorization: Bearer {}", api_key);
  std::int64_t griddb_id = Value(cache.Read(game_id), "steamgriddb_id", std::int64_t{0});
  if (griddb_id == 0 && !name.empty()) {
    bool refused = false;
    const std::optional<std::int64_t> found = FindGriddbId(auth_header, name, &refused);
    if (!found && refused) {
      return Err("steamgriddb_key_rejected", "SteamGridDB refused the API key",
                 "Check the SteamGridDB API key in settings.", Fix::Setting("steamgriddb.api_key"));
    }
    if (!found) {
      return Err("steamgriddb_unreachable", "couldn't reach SteamGridDB",
                 "Check the internet connection. SteamGridDB also limits requests, so waiting a "
                 "minute can help.");
    }
    griddb_id = *found;
    if (griddb_id != 0) {
      const std::lock_guard lock(MetadataFileMutex());
      if (cache.Has(game_id)) {
        json info = cache.Read(game_id);
        info["steamgriddb_id"] = griddb_id;
        [[maybe_unused]] auto written = cache.Write(game_id, info);
      }
    }
  }
  if (griddb_id == 0) return Err("no_steamgriddb_match", "this game has no SteamGridDB match yet");

  // The whole list's counts, one single-result request each (SteamGridDB answers with the total),
  // alongside the page itself.
  const bool counts = page == 0 && filter.style.empty() && !filter.adult;
  std::vector<int> totals(counts ? styles.size() + 1 : 0, 0);
  json response;
  {
    std::vector<std::jthread> threads;
    for (std::size_t i = 0; i < totals.size(); ++i) {
      if (i == styles.size() && !nsfw) continue;
      const CandidateFilter only = i < styles.size()
                                       ? CandidateFilter{.style = std::string(styles[i])}
                                       : CandidateFilter{.style = {}, .adult = true};
      threads.push_back(Spawn([&, i, only] {
        totals[i] = Value(FetchGriddbPage(config, auth_header, endpoint, griddb_id, 0, only, 1),
                          "total", 0);
      }));
    }
    response = FetchGriddbPage(config, auth_header, endpoint, griddb_id, page, filter);
  }  // the counts' threads joined
  if (response.is_discarded() || !Value(response, "success", false)) {
    return Err("steamgriddb_unreachable", "couldn't reach SteamGridDB",
               "Check the internet connection. SteamGridDB also limits requests, so waiting a "
               "minute can help.");
  }
  json candidates = json::array();
  for (const auto& item : Value(response, "data", json::array())) {
    json candidate = GriddbCandidate(item);
    if (!candidate.is_null()) candidates.push_back(std::move(candidate));
  }

  // Added to the cached list, so selecting one and fetching its preview can
  // look it up by id like any other.
  {
    const std::lock_guard lock(MetadataFileMutex());
    if (cache.Has(game_id)) {
      json info = cache.Read(game_id);
      json& cached = info["art_candidates"][slot];
      if (!cached.is_array()) cached = json::array();
      for (const json& candidate : candidates) {
        const std::int64_t id = candidate["id"].get<std::int64_t>();
        const bool known = std::ranges::any_of(
            cached, [id](const json& entry) { return Value(entry, "id", std::int64_t{0}) == id; });
        if (!known) cached.push_back(candidate);
      }
      [[maybe_unused]] auto written = cache.Write(game_id, info);
    }
  }
  json result = {
      {"page", page}, {"total", Value(response, "total", 0)}, {"candidates", candidates}};
  if (counts) {
    json& by_style = result["styles"] = json::object();
    for (std::size_t i = 0; i < styles.size(); ++i) {
      if (totals[i] > 0) by_style[std::string(styles[i])] = totals[i];
    }
    result["adult"] = totals.back();
  }
  return result;
}

namespace {

// The slot goes into a file name, so only a plain word is accepted.
bool IsSlotName(const std::string& slot) {
  return !slot.empty() &&
         std::ranges::all_of(slot, [](unsigned char c) { return std::islower(c) != 0; });
}

fs::path ThumbCacheDir(const config::Config& config) {
  return config.File().parent_path() / "cache" / "thumbs";
}

fs::path ThumbPath(const config::Config& config, const std::string& game_id,
                   const std::string& slot, std::int64_t candidate_id) {
  return ThumbCacheDir(config) / game_id / std::format("{}_{}", slot, candidate_id);
}

}  // namespace

void ClearCandidateThumbs(const config::Config& config) {
  std::error_code ec;
  fs::remove_all(ThumbCacheDir(config), ec);
}

void ClearCandidateThumbs(const config::Config& config, const std::string& game_id) {
  std::error_code ec;
  fs::remove_all(ThumbCacheDir(config) / game_id, ec);
}

std::filesystem::path CandidateThumbFile(const config::Config& config, const std::string& game_id,
                                         const std::string& slot, std::int64_t candidate_id) {
  if (!IsSlotName(slot)) return {};
  const fs::path file = ThumbPath(config, game_id, slot, candidate_id);
  std::error_code ec;
  return fs::file_size(file, ec) > 0 && !ec ? file : fs::path();
}

Result<ThumbBatch> FetchCandidateThumbs(const config::Config& config,
                                        const store::MetadataStore& cache,
                                        const std::string& game_id, const std::string& slot,
                                        const std::vector<std::int64_t>& candidate_ids) {
  if (!IsSlotName(slot)) return Err("invalid_type", "unknown art slot");
  if (!cache.Has(game_id)) return Err("metadata_not_found", "no metadata cached for this game yet");
  const json info = cache.Read(game_id);
  const json candidates = info.contains("art_candidates") && info["art_candidates"].contains(slot)
                              ? info["art_candidates"][slot]
                              : json::array();

  const fs::path dir = ThumbCacheDir(config) / game_id;
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) return Err("artwork_dir_failed", ec.message());

  // Per batch, so two batches naming the same candidate never share a file.
  static std::atomic<unsigned> next_batch{0};
  const std::string suffix = std::format(".part{}", next_batch++);

  ThumbBatch batch;
  std::vector<net::Request> requests;
  std::vector<std::pair<std::string, std::int64_t>> pending;  // part file, candidate id
  std::set<std::int64_t> seen;
  for (const std::int64_t id : candidate_ids) {
    if (!seen.insert(id).second) continue;
    if (!CandidateThumbFile(config, game_id, slot, id).empty()) {
      batch.ready.push_back(id);
      continue;
    }
    std::string url;
    for (const auto& candidate : candidates) {
      if (Value(candidate, "id", std::int64_t{0}) != id) continue;
      url = Value(candidate, "thumb", std::string());
      if (url.empty()) url = Value(candidate, "url", std::string());
      break;
    }
    if (url.empty()) {
      batch.failed.push_back(id);
      continue;
    }
    const std::string part = ThumbPath(config, game_id, slot, id).string() + suffix;
    pending.emplace_back(part, id);
    net::Request& request = requests.emplace_back();
    request.url = strings::EscapeUrl(url);
    request.timeout = kMaxTime;
    request.max_bytes = kMaxArtBytes;
    request.fail_on_error = true;
    request.compressed = false;
    request.out = part;
  }
  if (pending.empty()) return batch;

  // All at once over the shared connections.
  const auto results = net::FetchAll(requests);
  for (size_t i = 0; i < pending.size(); ++i) {
    const auto& [part, id] = pending[i];
    const bool ok = results[i] && fs::file_size(part, ec) > 0 && !ec;
    if (ok) fs::rename(part, ThumbPath(config, game_id, slot, id), ec);
    if (!ok || ec) {
      fs::remove(part, ec);
      batch.failed.push_back(id);
    } else {
      batch.ready.push_back(id);
    }
  }
  return batch;
}

std::unordered_map<std::string, std::optional<std::vector<std::string>>> StoredSteamTags(
    const store::MetadataStore& cache) {
  std::unordered_map<std::string, std::optional<std::vector<std::string>>> out;
  for (const auto& [id, record] : *cache.Field("steam_tags")) {
    std::optional<std::vector<std::string>>& tags = out[id];
    if (!record.is_object()) continue;
    tags.emplace();
    for (const auto& tag : Value(record, "tags", json::array())) {
      if (tag.is_string()) tags->push_back(tag.get<std::string>());
    }
  }
  return out;
}

bool WantsSteamTags(const config::Config& config, const model::Game& game) {
  if (!config.GetBool("tags.steam") || game.source == "launcher") return false;
  const library::GameIdentity identity = library::Identify(config, game);
  if (identity.steam_from == "none") return false;
  return game.runner_ref.starts_with("steam:") || config.GetBool("metadata.steam_by_name") ||
         !identity.steam_appid.empty();
}

int FetchSteamTags(const config::Config& config, store::MetadataStore& cache,
                   std::span<const model::Game> games) {
  // Each game's appid (empty when none), and the name matches searched for here, to keep.
  std::map<std::string, std::string> appid_of;
  std::map<std::string, json> matched;
  for (const model::Game& game : games) {
    if (!WantsSteamTags(config, game) || !cache.Has(game.id))
      continue;  // its own fetch brings them
    SteamMatcher steam_match(config, game);
    appid_of[game.id] = steam_match();
    steam_match.Record(matched[game.id]);
  }
  std::vector<std::string> appids;
  for (const auto& [id, appid] : appid_of) {
    if (!appid.empty() && !std::ranges::contains(appids, appid)) appids.push_back(appid);
  }
  std::map<std::string, json> items;
  constexpr std::size_t kBatch = 50;
  for (std::size_t start = 0; start < appids.size(); start += kBatch) {
    const std::vector<std::string> batch(appids.begin() + start,
                                         appids.begin() + std::min(appids.size(), start + kBatch));
    for (const json& item : SteamStoreItems(batch, true)) {
      items[std::to_string(Value(item, "appid", std::int64_t{0}))] = item;
    }
  }
  for (const auto& [id, appid] : appid_of) {
    // No match now doesn't replace the tags and appid an earlier fetch found.
    if (appid.empty() && cache.Read(id).contains("steam_tags")) continue;
    AddStoreItemTags(cache, appid, items[appid], matched[id]);
  }
  int fetched = 0;
  const std::lock_guard lock(MetadataFileMutex());
  for (auto& [id, update] : matched) {
    if (update.empty()) continue;
    json info = cache.Read(id);
    info.update(update);
    if (cache.Write(id, info) && update.contains("steam_tags")) ++fetched;
  }
  return fetched;
}

}  // namespace mira::metadata
