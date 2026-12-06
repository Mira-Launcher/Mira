#include "itch/Itch.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <json.hpp>
#include <map>
#include <mutex>
#include <ranges>
#include <regex>
#include <utility>

#include "core/AtomicFile.h"
#include "core/Log.h"
#include "core/StoreErrors.h"
#include "core/Strings.h"
#include "itch/Butlerd.h"
#include "itch/ItchKeyless.h"
#include "runner/Exec.h"

namespace mira::itch {
namespace {
namespace fs = std::filesystem;
}  // namespace

std::filesystem::path ManagedButlerPath(const config::Config& config) {
  // InstallButlerBinary extracts butler's own zip as-is (it ships nested
  // under "linux-amd64/", alongside .so files it needs there) rather than
  // flattening it -- so this has to search for the binary, not assume a
  // flat "tools/itch/butler" layout.
  const fs::path tools_dir = config.File().parent_path() / "tools" / "itch";
  // Status checks and every butlerd start ask, so the search is remembered until the binary is
  // gone.
  static std::mutex mutex;
  static std::map<fs::path, fs::path> found;
  std::error_code ec;
  {
    const std::lock_guard lock(mutex);
    if (const auto it = found.find(tools_dir); it != found.end() && fs::exists(it->second, ec))
      return it->second;
  }
  for (const auto& entry : fs::recursive_directory_iterator(tools_dir, ec)) {
    if (entry.is_regular_file(ec) && entry.path().filename() == "butler") {
      const std::lock_guard lock(mutex);
      found[tools_dir] = entry.path();
      return entry.path();
    }
  }
  return tools_dir / "butler";  // sensible default even if not installed yet
}

const runner::StoreTool kTool = {"itch", "itch.io", "butler", "itch.butler_bin", ManagedButlerPath};

runner::ToolStatus DetectButler(const config::Config& config) {
  return runner::DetectTool(config, kTool);
}

Result<void> InstallButlerBinary(const config::Config& config, const runner::ReleaseAsset& asset) {
  auto installed = runner::InstallToolBinary(config, "itch", asset, "butler");
  if (!installed) return std::unexpected(installed.error());
  return {};
}

std::filesystem::path ApiKeyFile(const config::Config& config) {
  return config.File().parent_path() / "itch-api-key";
}

runner::AuthStatus Status(const config::Config& config) {
  runner::AuthStatus status;
  status.tool = DetectButler(config);
  if (!status.tool.installed) return status;

  std::error_code ec;
  status.authenticated =
      fs::exists(ApiKeyFile(config), ec) && fs::file_size(ApiKeyFile(config), ec) > 0;
  return status;
}

Result<void> CheckReady(const config::Config& config) {
  return runner::CheckStoreReady(kTool, Status(config));
}

std::optional<std::string> FindKey(std::string_view text) {
  static const std::regex key(R"(^\s*([A-Za-z0-9]{32,64})\s*$)");
  std::match_results<std::string_view::const_iterator> match;
  if (!std::regex_match(text.begin(), text.end(), match, key)) return std::nullopt;
  return match[1].str();
}

Result<void> Login(const config::Config& config, const std::string& pasted_key) {
  const std::string api_key = strings::Trim(pasted_key);
  // Checked before anything is written, so a bad key can't log out a working one.
  if (const Result<nlohmann::json> result =
          Call(config, "Profile.LoginWithAPIKey", {{"apiKey", api_key}});
      !result) {
    return std::unexpected(result.error());
  }
  const fs::path key_file = ApiKeyFile(config);
  // Owner-only from the start, and the old key stays if the write fails.
  return WriteFileAtomic(key_file, api_key, "write_failed", true, 0600);
}

Result<void> Logout(const config::Config& config) {
  // butler keeps the key in its own profiles too.
  if (const Result<nlohmann::json> profiles =
          Call(config, "Profile.List", nlohmann::json::object())) {
    for (const nlohmann::json& profile : profiles->value("profiles", nlohmann::json::array())) {
      if (!profile.contains("id")) continue;
      if (auto forgot = Call(config, "Profile.Forget", {{"profileId", profile["id"]}}); !forgot)
        log::Warn("butler couldn't forget an itch profile: {}", forgot.error().message);
    }
  } else {
    log::Warn("butler couldn't list its itch profiles: {}", profiles.error().message);
  }
  std::error_code ec;
  fs::remove(ApiKeyFile(config), ec);
  if (ec)
    return Err("logout_failed",
               std::format("couldn't remove {}: {}", ApiKeyFile(config).string(), ec.message()));
  return {};
}

Result<std::string> ApiKey(const config::Config& config) {
  std::ifstream file(ApiKeyFile(config));
  if (!file) {
    std::error_code ec;
    if (fs::exists(ApiKeyFile(config), ec)) {
      return Err("store_auth_unreadable",
                 std::format("couldn't read {}", ApiKeyFile(config).string()));
    }
    return StoreNotSignedIn("itch", "itch.io");
  }
  return strings::Trim(
      std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>()));
}

Result<std::int64_t> CurrentProfileId(const config::Config& config) {
  const Result<std::string> key = ApiKey(config);
  if (!key) return std::unexpected(key.error());
  const std::string& api_key = *key;

  // No separate persisted profile id (see this function's header comment)
  // -- re-authenticating with the stored key is how butlerd hands it back.
  // Remembered per key, so one listing or install logs in once.
  static std::mutex cache_mutex;
  static std::pair<std::string, std::int64_t> cached;
  {
    const std::lock_guard lock(cache_mutex);
    if (cached.first == api_key) return cached.second;
  }
  const Result<nlohmann::json> result =
      Call(config, "Profile.LoginWithAPIKey", {{"apiKey", api_key}});
  if (!result) return std::unexpected(result.error());
  if (!result->contains("profile") || !(*result)["profile"].contains("id") ||
      !(*result)["profile"]["id"].is_number_integer()) {
    return Err("itch_profile_missing", "butlerd didn't return a profile id");
  }
  const std::int64_t id = (*result)["profile"]["id"].get<std::int64_t>();
  const std::lock_guard lock(cache_mutex);
  cached = {api_key, id};
  return id;
}

Result<std::string> EnsureInstallLocation(const config::Config& config, std::string_view game_id) {
  const fs::path root = config.GetPath("itch.install_root");
  const fs::path path = config::InstallParent(config, root, game_id);
  const std::string id = path == root ? "mira" : std::format("mira-{}", game_id);
  std::error_code ec;
  fs::create_directories(path, ec);  // butlerd expects it to already exist
  if (ec) return Err("install_dir_failed", ec.message());

  const Result<nlohmann::json> result =
      Call(config, "Install.Locations.Add", {{"id", id}, {"path", path.string()}});
  if (!result) return std::unexpected(result.error());
  return id;
}

namespace {

ItchCollection FromButler(const nlohmann::json& collection, bool own) {
  return {.id = collection.value("id", std::int64_t{0}),
          .title = collection.value("title", std::string()),
          .games_count = collection.value("gamesCount", std::int64_t{0}),
          .own = own};
}

Result<ItchCollection> FetchCollection(const config::Config& config, std::int64_t profile_id,
                                       std::int64_t id) {
  const Result<nlohmann::json> fetched =
      Call(config, "Fetch.Collection",
           {{"profileId", profile_id}, {"collectionId", id}, {"fresh", true}});
  if (!fetched || !fetched->contains("collection") || !(*fetched)["collection"].is_object()) {
    return Err("collection_unreadable",
               "couldn't read that collection. Check the link, or it may be another account's "
               "private collection");
  }
  return FromButler((*fetched)["collection"], false);
}

}  // namespace

std::optional<std::int64_t> ParseCollectionLink(std::string_view link) {
  static const std::regex kLink(
      R"(^\s*(?:(?:https?://)?(?:www\.)?itch\.io/c/)?(\d{1,18})(?:[/?#].*)?\s*$)");
  std::cmatch match;
  if (!std::regex_match(link.data(), link.data() + link.size(), match, kLink)) return std::nullopt;
  const std::int64_t id = std::stoll(match[1].str());
  return id > 0 ? std::optional(id) : std::nullopt;
}

Result<std::vector<ItchCollection>> ListCollections(const config::Config& config) {
  const Result<std::int64_t> profile_id = CurrentProfileId(config);
  if (!profile_id) return std::unexpected(profile_id.error());

  std::vector<ItchCollection> collections;
  const Result<nlohmann::json> own =
      Call(config, "Fetch.ProfileCollections", {{"profileId", *profile_id}, {"fresh", true}});
  if (!own) return std::unexpected(own.error());
  for (const nlohmann::json& item : own->value("items", nlohmann::json::array())) {
    collections.push_back(FromButler(item, true));
  }
  for (const std::string& added : config.GetStringArray("itch.collections")) {
    const std::optional<std::int64_t> id = ParseCollectionLink(added);
    if (!id || std::ranges::contains(collections, *id, &ItchCollection::id)) continue;
    if (const Result<ItchCollection> collection = FetchCollection(config, *profile_id, *id)) {
      collections.push_back(*collection);
    } else {
      log::Warn("couldn't fetch itch collection {}: {}", *id, collection.error().message);
    }
  }
  return collections;
}

Result<ItchCollection> AddCollection(config::Config& config, std::string_view link) {
  const std::optional<std::int64_t> id = ParseCollectionLink(link);
  if (!id) return Err("invalid_link", "expected a collection link like https://itch.io/c/123/name");
  const Result<std::int64_t> profile_id = CurrentProfileId(config);
  if (!profile_id) return std::unexpected(profile_id.error());
  // Already listed as one of your own: nothing to save.
  if (const Result<nlohmann::json> own =
          Call(config, "Fetch.ProfileCollections", {{"profileId", *profile_id}, {"fresh", true}})) {
    for (const nlohmann::json& item : own->value("items", nlohmann::json::array())) {
      if (item.value("id", std::int64_t{0}) == *id) return FromButler(item, true);
    }
  }
  const Result<ItchCollection> collection = FetchCollection(config, *profile_id, *id);
  if (!collection) return collection;

  std::vector<std::string> added = config.GetStringArray("itch.collections");
  const std::string key = std::to_string(*id);
  if (!std::ranges::contains(added, key)) {
    added.push_back(key);
    if (auto saved = config.Set("itch.collections", added); !saved)
      return std::unexpected(saved.error());
  }
  return collection;
}

Result<void> RemoveCollection(config::Config& config, std::int64_t id) {
  std::vector<std::string> added = config.GetStringArray("itch.collections");
  const auto removed = std::ranges::remove_if(added, [id](const std::string& entry) {
    return ParseCollectionLink(entry) == std::optional(id);
  });
  if (removed.begin() == added.end()) {
    return Err("not_found",
               "that collection wasn't added by link (your own collections can't be removed)");
  }
  added.erase(removed.begin(), removed.end());
  return config.Set("itch.collections", added);
}

Result<AddedGame> AddGameByLink(config::Config& config, std::string_view link) {
  const std::optional<PageRef> page = ParsePageRef(link);
  if (!page)
    return Err("invalid_link", "expected an itch.io game link like https://author.itch.io/game");
  const Result<FreePage> free = ReadFreePage(*page);
  if (!free) return std::unexpected(free.error());
  std::vector<std::string> added = config.GetStringArray("itch.games");
  if (const std::string key = std::to_string(free->game_id); !std::ranges::contains(added, key)) {
    added.push_back(key);
    if (auto saved = config.Set("itch.games", added); !saved) return std::unexpected(saved.error());
  }
  return AddedGame{free->game_id, free->title};
}

}  // namespace mira::itch
