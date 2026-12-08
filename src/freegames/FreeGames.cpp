#include "freegames/FreeGames.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <json.hpp>
#include <map>
#include <mutex>
#include <regex>
#include <set>

#include "core/AtomicFile.h"
#include "core/Files.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "runner/Curl.h"

namespace mira::freegames {

extern const std::string_view kBundledManifest;  // generated from data/free-games.json

namespace {

namespace fs = std::filesystem;
using nlohmann::json;

constexpr int kSchema = 1;

fs::path CacheFile() {
  return paths::EnvOr("XDG_CACHE_HOME", paths::Home() / ".cache") / "mira" / "free-games.json";
}

std::string Str(const json& object, const char* key) {
  const auto it = object.find(key);
  return it != object.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::vector<std::string> Strings(const json& object, const char* key) {
  std::vector<std::string> out;
  const auto it = object.find(key);
  if (it == object.end() || !it->is_array()) return out;
  for (const json& item : *it)
    if (item.is_string()) out.push_back(item.get<std::string>());
  return out;
}

std::optional<File> ParseFile(const json& item) {
  if (!item.is_object()) return std::nullopt;
  File file;
  file.url = Str(item, "url");
  file.sha256 = Str(item, "sha256");
  file.size = item.value("size", std::int64_t{0});
  file.itch = Str(item, "itch");
  file.upload = item.value("upload", std::int64_t{0});
  file.into = Str(item, "into");
  file.name = Str(item, "name");
  file.extract = item.value("extract", true);
  // A download link, or an itch upload, never both.
  if (file.url.empty() == (file.itch.empty() || file.upload == 0)) return std::nullopt;
  if (!file.url.empty() && !file.itch.empty()) return std::nullopt;
  if (!file.url.empty() && !file.url.starts_with("https://")) return std::nullopt;
  return file;
}

// Space-separated package names, each starting with a letter or digit.
bool PackageNames(std::string_view names) {
  static const std::regex kName(
      R"(([A-Za-z0-9][A-Za-z0-9.+_@:-]*)?( [A-Za-z0-9][A-Za-z0-9.+_@:-]*)*)");
  return std::regex_match(names.begin(), names.end(), kName);
}

std::optional<Game> ParseGame(const json& item) {
  if (!item.is_object()) return std::nullopt;
  Game game;
  game.id = Str(item, "id");
  game.title = Str(item, "title");
  game.category = Str(item, "category");
  game.version = Str(item, "version");
  game.page = Str(item, "page");
  game.exe = Str(item, "exe");
  game.args = Str(item, "args");
  game.command = Strings(item, "command");
  game.url = Str(item, "url");
  game.itch_web = Str(item, "itch_web");
  game.cover = Str(item, "cover");
  if (!game.cover.empty() && !game.cover.starts_with("https://")) return std::nullopt;
  if (const auto it = item.find("files"); it != item.end() && it->is_array()) {
    for (const json& entry : *it) {
      auto file = ParseFile(entry);
      if (!file) return std::nullopt;
      game.files.push_back(std::move(*file));
    }
  }
  if (const auto it = item.find("packages"); it != item.end() && it->is_array()) {
    for (const json& entry : *it) {
      if (!entry.is_object()) return std::nullopt;
      const std::string package = Str(entry, "package");
      const auto or_default = [&](const char* key) {
        const std::string named = Str(entry, key);
        return named.empty() ? package : named;
      };
      Package parsed{Str(entry, "binary"), Str(entry, "library"), or_default("arch"),
                     or_default("debian"), or_default("fedora"),  or_default("suse")};
      // Passed to a root package manager: a name like "--config=x" would be an option.
      for (const std::string* names : {&parsed.arch, &parsed.debian, &parsed.fedora, &parsed.suse})
        if (!PackageNames(*names)) return std::nullopt;
      game.packages.push_back(std::move(parsed));
    }
  }
  if (!game.url.empty() && !game.url.starts_with("https://")) return std::nullopt;
  const std::string platform = Str(item, "platform");
  if (!game.url.empty() || !game.itch_web.empty() || platform == "web")
    game.platform = model::Platform::Web;
  else if (platform == "windows")
    game.platform = model::Platform::Windows;
  // An id is a folder and URL part; something to run is required.
  const bool safe_id = !game.id.empty() && std::ranges::all_of(game.id, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
  });
  // A web game is a page online, or files with the page among them.
  const bool online = !game.url.empty() || !game.itch_web.empty();
  const bool runs = game.platform == model::Platform::Web
                        ? (game.files.empty() ? online : !online && !game.exe.empty())
                        : !game.exe.empty() || !game.command.empty();
  const bool inside = !game.exe.starts_with('/') && game.exe.find("..") == std::string::npos;
  if (!safe_id || game.title.empty() || !runs || !inside) return std::nullopt;
  for (const File& file : game.files) {
    if (file.into.starts_with('/') || file.into.find("..") != std::string::npos ||
        file.name.find('/') != std::string::npos || file.name == "..")
      return std::nullopt;
  }
  return game;
}

struct Loaded {
  std::mutex mutex;
  fs::file_time_type cached_at{};
  std::shared_ptr<const Manifest> manifest;
};

Loaded& State() {
  static Loaded loaded;
  return loaded;
}

std::shared_ptr<const Manifest> Bundled() {
  static const std::shared_ptr<const Manifest> bundled = [] {
    auto parsed = Parse(kBundledManifest);
    if (!parsed)
      log::Error("the built-in free games list doesn't parse: {}", parsed.error().message);
    return std::make_shared<const Manifest>(parsed ? std::move(*parsed) : Manifest{});
  }();
  return bundled;
}

// Views stay valid for the life of the process.
std::string_view Intern(const std::string& text) {
  static std::mutex mutex;
  static std::set<std::string, std::less<>> pool;
  const std::lock_guard lock(mutex);
  return *pool.insert(text).first;
}

}  // namespace

Result<Manifest> Parse(std::string_view text) {
  const json parsed = json::parse(text, nullptr, false);
  if (!parsed.is_object() || !parsed.contains("games") || !parsed["games"].is_array())
    return Err("bad_manifest", "the free games list isn't valid");
  if (!parsed.value("schema", json(0)).is_number_integer() || parsed["schema"].get<int>() > kSchema)
    return Err("bad_manifest", "the free games list needs a newer Mira");
  Manifest manifest;
  manifest.version = Str(parsed, "version");
  manifest.categories = Strings(parsed, "categories");
  for (const json& item : parsed["games"]) {
    std::optional<Game> game;
    try {
      game = ParseGame(item);
    } catch (const json::exception&) {  // a field of the wrong type
    }
    if (!game) {
      log::Warn("skipping a free game the list doesn't describe fully: {}",
                item.is_object() ? Str(item, "id") : std::string("?"));
      continue;
    }
    if (Find(manifest, game->id) == nullptr) manifest.games.push_back(std::move(*game));
  }
  return manifest;
}

std::shared_ptr<const Manifest> Current() {
  Loaded& state = State();
  const std::lock_guard lock(state.mutex);
  std::error_code ec;
  const fs::path file = CacheFile();
  const auto modified = fs::last_write_time(file, ec);
  if (ec) return Bundled();
  if (state.manifest && modified == state.cached_at) return state.manifest;
  state.cached_at = modified;
  const auto text = files::ReadFile(file);
  auto parsed = text ? Parse(*text) : Result<Manifest>(Err("bad_manifest", "unreadable"));
  if (!parsed || parsed->games.empty() || parsed->version < Bundled()->version) {
    state.manifest = Bundled();
  } else {
    state.manifest = std::make_shared<const Manifest>(std::move(*parsed));
  }
  return state.manifest;
}

const Game* Find(const Manifest& manifest, std::string_view id) {
  const auto it = std::ranges::find(manifest.games, id, &Game::id);
  return it == manifest.games.end() ? nullptr : &*it;
}

void Refresh(const config::Config& config) {
  const std::string url = config.GetString("free.manifest_url");
  if (url.empty()) return;
  const fs::path file = CacheFile();
  std::error_code ec;
  if (const auto modified = fs::last_write_time(file, ec);
      !ec && fs::file_time_type::clock::now() - modified < std::chrono::hours(24))
    return;
  // Not tried again for an hour, saved list or not: each catalog check would wait on it.
  static std::atomic<std::int64_t> last_try{0};
  const std::int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
  if (const std::int64_t before = last_try.load(); before != 0 && now - before < 3600) return;
  last_try = now;
  // One quick try, not a download that waits out the network: a catalog check waits on it, and
  // the built-in list stands in.
  const Result<json> got = runner::CurlJson(url, 15);
  if (!got) {
    log::Warn("could not download the free games list: {}", got.error().message);
    return;
  }
  // A 404 page or a list this build can't read keeps the saved one (asked again in a day).
  const std::string text = got->dump();
  if (auto parsed = Parse(text); !parsed) {
    log::Warn("the downloaded free games list isn't one: {}", parsed.error().message);
    fs::last_write_time(file, fs::file_time_type::clock::now(), ec);
    return;
  }
  if (auto saved = WriteFileAtomic(file, text, "save_failed"); !saved)
    log::Warn("could not save the free games list: {}", saved.error().message);
}

std::string Feature(const Game& game) {
  return "free:" + game.id;
}

namespace {
struct Remembered {
  std::string title;
  std::vector<Package> packages;
};
std::mutex remembered_mutex;
std::map<std::string, Remembered, std::less<>> remembered;

std::vector<system::Tool> ToolsOf(const std::string& title, const std::vector<Package>& packages) {
  std::vector<system::Tool> tools;
  for (const Package& package : packages) {
    const std::string_view id = Intern(package.arch.empty() ? package.binary : package.arch);
    tools.push_back({id, Intern(package.binary), Intern(package.library), Intern("Runs " + title),
                     Intern(package.arch), Intern(package.debian), Intern(package.fedora),
                     Intern(package.suse)});
  }
  return tools;
}
}  // namespace

json PackagesJson(const Game& game) {
  json list = json::array();
  for (const Package& p : game.packages) {
    list.push_back({{"binary", p.binary},
                    {"library", p.library},
                    {"arch", p.arch},
                    {"debian", p.debian},
                    {"fedora", p.fedora},
                    {"suse", p.suse}});
  }
  return list;
}

void RememberPackages(const model::Game& game) {
  const auto saved = game.runner_config.find("free_packages");
  if (saved == game.runner_config.end() || !saved->is_array()) return;
  Remembered entry{game.name, {}};
  for (const json& item : *saved) {
    entry.packages.push_back({core::JsonString(item, "binary"), core::JsonString(item, "library"),
                              core::JsonString(item, "arch"), core::JsonString(item, "debian"),
                              core::JsonString(item, "fedora"), core::JsonString(item, "suse")});
  }
  const std::lock_guard lock(remembered_mutex);
  remembered[game.source_ref] = std::move(entry);
}

std::vector<system::Tool> Tools(std::string_view feature) {
  if (!feature.starts_with("free:")) return {};
  const auto manifest = Current();
  if (const Game* game = Find(*manifest, feature.substr(5)))
    return ToolsOf(game->title, game->packages);
  // Left the list since its install: the packages saved on the game still apply.
  const std::lock_guard lock(remembered_mutex);
  const auto it = remembered.find(feature.substr(5));
  return it == remembered.end() ? std::vector<system::Tool>{}
                                : ToolsOf(it->second.title, it->second.packages);
}

}  // namespace mira::freegames
