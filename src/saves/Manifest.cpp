#include "saves/Manifest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fkYAML.hpp>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <thread>

#include "core/Log.h"
#include "core/Strings.h"
#include "model/Types.h"
#include "net/Http.h"

namespace mira::saves {
namespace {
using nlohmann::json;
namespace fs = std::filesystem;

// The lists row keeping where the index came from and when it was checked.
constexpr std::string_view kStateList = "saves_manifest";
// Raised whenever what ParseManifest keeps changes, so an existing index is built again.
constexpr int kIndexFormat = 2;
constexpr std::int64_t kCheckEvery = 24 * 60 * 60;
// After a failed check, how long before something needing the index tries again.
constexpr std::int64_t kRetryAfter = 60 * 60;

json NodeToJson(const fkyaml::node& node) {
  if (node.is_mapping()) {
    json object = json::object();
    for (const auto& [key, value] : node.map_items()) {
      if (key.is_string()) object[key.get_value<std::string>()] = NodeToJson(value);
    }
    return object;
  }
  if (node.is_sequence()) {
    json array = json::array();
    for (const fkyaml::node& item : node) array.push_back(NodeToJson(item));
    return array;
  }
  if (node.is_string()) return node.get_value<std::string>();
  if (node.is_boolean()) return node.get_value<bool>();
  if (node.is_integer()) return node.get_value<std::int64_t>();
  if (node.is_float_number()) return node.get_value<double>();
  return nullptr;
}

const fkyaml::node* Child(const fkyaml::node& node, const char* key) {
  if (!node.is_mapping() || !node.contains(key)) return nullptr;
  return &node[key];
}

// A store id as the manifest writes it: a number, or now and then a string.
std::string IdText(const fkyaml::node& node) {
  if (node.is_integer()) return std::to_string(node.get_value<std::int64_t>());
  if (node.is_string()) return node.get_value<std::string>();
  return {};
}

std::vector<std::pair<std::string, std::string>> Ids(const fkyaml::node& entry) {
  std::vector<std::pair<std::string, std::string>> ids;
  const auto add = [&](const char* kind, const fkyaml::node* node) {
    if (node == nullptr) return;
    if (node->is_sequence()) {
      for (const fkyaml::node& item : *node)
        if (std::string ref = IdText(item); !ref.empty()) ids.emplace_back(kind, std::move(ref));
    } else if (std::string ref = IdText(*node); !ref.empty()) {
      ids.emplace_back(kind, std::move(ref));
    }
  };
  if (const fkyaml::node* steam = Child(entry, "steam")) add("steam", Child(*steam, "id"));
  if (const fkyaml::node* gog = Child(entry, "gog")) add("gog", Child(*gog, "id"));
  if (const fkyaml::node* more = Child(entry, "id")) {
    add("steam", Child(*more, "steamExtra"));
    add("gog", Child(*more, "gogExtra"));
    add("lutris", Child(*more, "lutris"));
  }
  return ids;
}

// `launch`'s programs inside the game's folder, but not a Mac's.
std::vector<store::MetadataStore::GameProgram> Programs(const fkyaml::node& entry) {
  constexpr std::string_view kBase = "<base>/";
  std::vector<store::MetadataStore::GameProgram> programs;
  const fkyaml::node* launch = Child(entry, "launch");
  if (launch == nullptr || !launch->is_mapping()) return programs;
  for (const auto& [key, ways] : launch->map_items()) {
    if (!key.is_string()) continue;
    std::string path = strings::ToLower(key.get_value<std::string>());
    if (!path.starts_with(kBase)) continue;
    path = path.substr(kBase.size());
    std::set<std::string> systems;
    if (ways.is_sequence()) {
      for (const fkyaml::node& way : ways) {
        const fkyaml::node* when = Child(way, "when");
        if (when == nullptr || !when->is_sequence()) {
          systems.insert("");
          continue;
        }
        for (const fkyaml::node& condition : *when) {
          const fkyaml::node* os = Child(condition, "os");
          systems.insert(os && os->is_string() ? os->get_value<std::string>() : "");
        }
      }
    }
    if (systems.empty()) systems.insert("");
    systems.erase("mac");
    for (const std::string& os : systems) programs.push_back({path, os});
  }
  return programs;
}

std::string ReadFile(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  std::stringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

}  // namespace

std::string Normalize(std::string_view name) {
  std::string out;
  bool gap = false;
  for (std::size_t at = 0; at < name.size(); ++at) {
    const std::string_view rest = name.substr(at);
    if (rest.starts_with("™") || rest.starts_with("’")) {  // ™, ’
      at += 2;
      continue;
    }
    if (rest.starts_with("®") || rest.starts_with("©")) {  // ®, ©
      at += 1;
      continue;
    }
    const auto c = static_cast<unsigned char>(name[at]);
    if (c == '\'') continue;
    if (c < 0x80 && !std::isalnum(c)) {
      gap = true;
      continue;
    }
    if (gap && !out.empty()) out += ' ';
    gap = false;
    out += static_cast<char>(c < 0x80 ? std::tolower(c) : c);
  }
  return out;
}

Result<std::vector<store::MetadataStore::SaveEntry>> ParseManifest(const std::string& yaml) {
  using Entries = std::vector<store::MetadataStore::SaveEntry>;
  const auto add = [](const fkyaml::node& root, Entries& entries) {
    for (const auto& [key, value] : root.map_items()) {
      if (!key.is_string()) continue;
      store::MetadataStore::SaveEntry entry{.name = key.get_value<std::string>()};
      entry.norm = Normalize(entry.name);
      if (const fkyaml::node* alias = Child(value, "alias"); alias && alias->is_string()) {
        entry.alias_of = alias->get_value<std::string>();
        entries.push_back(std::move(entry));
        continue;
      }
      json kept = json::object();
      for (const char* part : {"files", "registry"}) {
        if (const fkyaml::node* node = Child(value, part);
            node && node->is_mapping() && node->size() > 0)
          kept[part] = NodeToJson(*node);
      }
      entry.programs = Programs(value);
      std::vector<std::pair<std::string, std::string>> folders;
      if (!entry.programs.empty()) {
        if (const fkyaml::node* dirs = Child(value, "installDir"); dirs && dirs->is_mapping())
          for (const auto& [dir, unused] : dirs->map_items())
            if (dir.is_string())
              if (std::string norm = Normalize(dir.get_value<std::string>()); !norm.empty())
                folders.emplace_back("folder", std::move(norm));
      }
      if (kept.empty()) {
        entry.ids = std::move(folders);
        if (!entry.programs.empty()) entries.push_back(std::move(entry));
        continue;
      }
      if (const fkyaml::node* cloud = Child(value, "cloud"); cloud && cloud->is_mapping())
        kept["cloud"] = NodeToJson(*cloud);
      entry.entry = kept.dump(-1, ' ', false, json::error_handler_t::replace);
      entry.ids = Ids(value);
      std::ranges::move(folders, std::back_inserter(entry.ids));
      entries.push_back(std::move(entry));
    }
  };
  // A few hundred top-level entries at a time: one tree for the whole list (18 MB of YAML) took
  // about 250 MB. An entry starts on a line that isn't indented, a comment or a document marker.
  constexpr int kPerChunk = 500;
  std::vector<std::size_t> starts = {0};
  int keys = 0;
  for (std::size_t at = 0; at < yaml.size();) {
    const char first = yaml[at];
    if (first != '\n' && first != ' ' && first != '\t' && first != '#' && first != '\r' &&
        yaml.compare(at, 3, "---") != 0 && yaml.compare(at, 3, "...") != 0) {
      if (keys == kPerChunk) {
        starts.push_back(at);
        keys = 0;
      }
      ++keys;
    }
    at = std::min(yaml.find('\n', at), yaml.size()) + 1;
  }

  // Most of an update's time goes here, and a first scan waits for it: a few threads share it.
  struct Chunk {
    Entries entries;
    std::string error;
  };
  std::vector<Chunk> chunks(starts.size());
  std::atomic<std::size_t> next = 0;
  std::atomic<bool> failed = false;
  const auto work = [&] {
    for (std::size_t i = next++; i < chunks.size() && !failed; i = next++) {
      const std::size_t end = i + 1 < starts.size() ? starts[i + 1] : yaml.size();
      try {
        const fkyaml::node root =
            fkyaml::node::deserialize(yaml.substr(starts[i], end - starts[i]));
        if (root.is_mapping()) {
          add(root, chunks[i].entries);
        } else if (!root.is_null()) {
          chunks[i].error = "the download isn't a list of save locations";
        }
      } catch (const std::exception& e) {
        chunks[i].error = std::format("the save-location list doesn't parse: {}", e.what());
      }
      if (!chunks[i].error.empty()) failed = true;
    }
  };
  {
    const std::size_t threads = std::min<std::size_t>(
        {4, std::max(1u, std::thread::hardware_concurrency()), chunks.size()});
    std::vector<std::jthread> helpers;
    for (std::size_t i = 1; i < threads; ++i) helpers.emplace_back(work);
    work();
  }
  Entries entries;
  for (Chunk& chunk : chunks) {
    if (!chunk.error.empty()) return Err("manifest_invalid", chunk.error);
    std::ranges::move(chunk.entries, std::back_inserter(entries));
  }

  // Aliases of entries that were left out lead nowhere.
  std::set<std::string> games;  // copies: erase_if moves the entries the names live in
  for (const auto& entry : entries)
    if (entry.alias_of.empty() && !entry.entry.empty()) games.insert(entry.name);
  if (games.empty()) return Err("manifest_invalid", "the save-location list names no games");
  std::erase_if(entries, [&](const auto& entry) {
    return !entry.alias_of.empty() && !games.contains(entry.alias_of);
  });
  return entries;
}

json ManifestState(const config::Config& config, const store::MetadataStore& cache) {
  const json state = cache.ReadList(std::string(kStateList));
  const bool same = state.is_object() &&
                    state.value("url", "") == config.GetString("saves.manifest_url") &&
                    state.value("format", 0) == kIndexFormat;
  return {{"url", config.GetString("saves.manifest_url")},
          {"games", same ? cache.SaveEntryCount() : 0},
          {"fetched_at", same ? state.value("fetched_at", std::int64_t{0}) : 0},
          {"checked_at", same ? state.value("checked_at", std::int64_t{0}) : 0}};
}

bool ManifestDue(const config::Config& config, const store::MetadataStore& cache) {
  const json state = cache.ReadList(std::string(kStateList));
  const std::int64_t now = model::NowSeconds();
  if (state.is_object() && now - state.value("tried_at", std::int64_t{0}) < kRetryAfter &&
      state.value("checked_at", std::int64_t{0}) < state.value("tried_at", std::int64_t{0}))
    return false;
  const json current = ManifestState(config, cache);
  return current["games"] == 0 || now - current["checked_at"].get<std::int64_t>() >= kCheckEvery;
}

Result<json> UpdateManifest(const config::Config& config, store::MetadataStore& cache,
                            const fs::path& work_dir, std::function<void()> on_start) {
  const std::string url = config.GetString("saves.manifest_url");
  json state = cache.ReadList(std::string(kStateList));
  if (!state.is_object()) state = json::object();
  const bool indexed = state.value("url", "") == url && state.value("format", 0) == kIndexFormat &&
                       cache.SaveEntryCount() > 0;
  state["tried_at"] = model::NowSeconds();
  [[maybe_unused]] auto tried = cache.WriteList(std::string(kStateList), state);

  std::error_code ec;
  fs::create_directories(work_dir, ec);
  const fs::path file = work_dir / "save-locations.yaml";
  const auto clean_up = [&] { fs::remove(file, ec); };

  net::Request request;
  request.url = strings::EscapeUrl(url);
  request.timeout = std::chrono::seconds(600);
  request.connect_timeout = std::chrono::seconds(20);
  request.stall_after = std::chrono::seconds(15);  // a first scan may be waiting
  request.fail_on_error = true;
  request.out = file;
  request.on_start = std::move(on_start);
  if (indexed && !state.value("etag", "").empty())
    request.headers.push_back("If-None-Match: " + state.value("etag", ""));
  const auto got = net::Fetch(request);
  if (!got) {
    clean_up();
    return Err("download_failed",
               std::format("couldn't download the save-location list from {}: {}", url,
                           got.error().message),
               kConnectionHint);
  }
  const long status = got->status;
  const std::string etag = got->Header("etag");
  const auto unchanged = [&](std::string why) -> Result<json> {
    clean_up();
    state["checked_at"] = model::NowSeconds();
    if (!etag.empty()) state["etag"] = etag;
    if (auto written = cache.WriteList(std::string(kStateList), state); !written)
      return std::unexpected(written.error());
    log::Info("the save-location list is unchanged ({})", why);
    return json{{"changed", false}, {"games", cache.SaveEntryCount()}};
  };
  if (indexed && status == 304) return unchanged("the server says so");

  std::string text = ReadFile(file);
  clean_up();
  const std::string hash = strings::StableHash(text);
  if (indexed && state.value("hash", "") == hash) return unchanged("same contents");

  const auto started = std::chrono::steady_clock::now();
  auto entries = ParseManifest(text);
  text = std::string();
  if (!entries) return std::unexpected(entries.error());
  // The list only ever grows, so one that lost most of its games was likely published broken. The
  // one here stays until tomorrow's check, which takes it if it's still the same.
  const auto games = std::ranges::count_if(
      *entries, [](const auto& entry) { return entry.alias_of.empty() && !entry.entry.empty(); });
  if (indexed && games < cache.SaveEntryCount() / 2 && state.value("held", "") != hash) {
    log::Warn("the save-location list went from {} games to {}; keeping the old one for a day",
              cache.SaveEntryCount(), games);
    state["held"] = hash;
    state["checked_at"] = model::NowSeconds();
    if (auto written = cache.WriteList(std::string(kStateList), state); !written)
      return std::unexpected(written.error());
    return json{{"changed", false}, {"games", cache.SaveEntryCount()}};
  }
  if (auto replaced = cache.ReplaceSaveEntries(*entries); !replaced)
    return std::unexpected(replaced.error());
  log::Info("indexed {} save-location entries in {} ms", entries->size(),
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                  started)
                .count());
  entries->clear();
  entries->shrink_to_fit();

  const std::int64_t now = model::NowSeconds();
  state = {{"url", url},        {"format", kIndexFormat}, {"etag", etag},   {"hash", hash},
           {"fetched_at", now}, {"checked_at", now},      {"tried_at", now}};
  if (auto written = cache.WriteList(std::string(kStateList), state); !written)
    return std::unexpected(written.error());
  return json{{"changed", true}, {"games", cache.SaveEntryCount()}};
}

}  // namespace mira::saves
