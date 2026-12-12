#include "library/Catalog.h"

#include <chrono>
#include <filesystem>
#include <thread>
#include <unordered_map>

#include "core/Files.h"
#include "core/Log.h"
#include "core/Strings.h"
#include "library/ILibrarySource.h"
#include "library/SourceRegistry.h"
#include "model/Types.h"

namespace mira::library {
namespace {

using nlohmann::json;

// How old a stored list gets before listing every store asks them again; one store's own list is
// asked each time.
constexpr std::int64_t kRecheckSeconds = 12 * 60 * 60;

// How long a source that couldn't be asked is left alone before listing asks it again.
constexpr std::int64_t kRetrySeconds = 60;

// `game` is the library's game for the entry, if it has one.
void MarkTrackedBy(CatalogEntry& entry, const model::Game* game) {
  if (game == nullptr) return;
  entry.installed = true;
  entry.game_id = game->id;
  // A game whose folder can't be read right now (an unmounted drive) isn't out of date.
  std::error_code ec;
  if (!entry.version.empty() && std::filesystem::is_directory(game->install_path, ec))
    entry.update = InstalledVersion(game->install_path) != entry.version;
}

}  // namespace

std::string SteamStorePage(const std::string& appid) {
  return "https://store.steampowered.com/app/" + appid;
}

std::string StorePage(store::GameStore& games, const model::Game& game) {
  if (game.source == "steam") {
    // A Steam game's appid is in its runner, "steam:<appid>".
    constexpr std::string_view kPrefix = "steam:";
    if (!game.runner_ref.starts_with(kPrefix) || game.runner_ref.size() == kPrefix.size())
      return {};
    return SteamStorePage(game.runner_ref.substr(kPrefix.size()));
  }
  if (game.source.empty() || game.source_ref.empty()) return {};
  return games.Metadata().CatalogUrl(game.source, game.source_ref);
}

std::string InstalledVersion(const std::string& install_path) {
  if (install_path.empty()) return {};
  const auto text = files::ReadFile(std::filesystem::path(install_path) / ".mira-version");
  return text ? strings::Trim(*text) : std::string();
}

std::optional<bool> CatalogCache::Check(const config::Config& config, store::GameStore& games,
                                        ILibrarySource& source, Error* error) {
  std::uint64_t generation = 0;
  {
    std::lock_guard lock(mutex_);
    generation = generations_[source.Name()];
  }
  Result<std::vector<CatalogEntry>> listed = source.Catalog(config, games);
  if (!listed) {
    // Unconfigured or signed out is the normal case for most sources, and leaves the others listed.
    log::Debug("{} catalog unavailable: {}", source.Name(), listed.error().message);
    std::lock_guard lock(mutex_);
    failed_[source.Name()] = {model::NowSeconds(), listed.error()};
    if (error != nullptr) *error = listed.error();
    // Signed out elsewhere: the stored owned list no longer applies.
    if (listed.error().code == "not_authenticated" && generations_[source.Name()] == generation) {
      games.Metadata().DropCatalog(source.Name());
      return true;
    }
    return std::nullopt;
  }
  std::vector<store::MetadataStore::CatalogRow> rows;
  rows.reserve(listed->size());
  for (const CatalogEntry& entry : *listed)
    rows.push_back({entry.ref, entry.title, entry.play_seconds, entry.owned, entry.url, entry.host,
                    entry.category, entry.version});
  // Held through the write so a sign-out can't land between the check and it.
  std::lock_guard lock(mutex_);
  if (generations_[source.Name()] != generation) return std::nullopt;
  failed_.erase(source.Name());
  const Result<bool> changed = games.Metadata().WriteCatalog(source.Name(), rows);
  if (!changed) {
    log::Warn("could not store the {} catalog: {}", source.Name(), changed.error().message);
    return true;
  }
  return *changed;
}

void CatalogCache::SignedOut(const std::string& source) {
  std::lock_guard lock(mutex_);
  ++generations_[source];
  failed_.erase(source);
}

void CatalogCache::SettingsChanged() {
  std::lock_guard lock(mutex_);
  failed_.clear();
}

Result<std::vector<CatalogEntry>> CatalogCache::List(const config::Config& config,
                                                     store::GameStore& games, api::EventBus& events,
                                                     Lane& lane, const std::string& source,
                                                     bool fresh) {
  if (!source.empty() && FindSource(source) == nullptr) {
    return Err("unknown_source", "no catalog source named \"" + source + "\"");
  }

  // One lookup table for the whole list rather than a scan of the library per entry.
  const auto library = games.Snapshot();
  std::unordered_map<std::string, const model::Game*> tracked;
  tracked.reserve(library->size());
  for (const model::Game& game : *library) tracked.emplace(game.id, &game);

  // Takes `name` for a check; false while another is under way.
  const auto claim = [this](const std::string& name) {
    std::lock_guard lock(mutex_);
    return checking_.insert(name).second;
  };
  // A source that just failed isn't asked again at once, unless the caller wants it fresh.
  const auto may_ask = [this, fresh](const std::string& name) {
    std::lock_guard lock(mutex_);
    const auto failed = failed_.find(name);
    return fresh || failed == failed_.end() ||
           model::NowSeconds() - failed->second.at >= kRetrySeconds;
  };

  std::vector<CatalogEntry> entries;
  for (const auto& src : AllSources()) {
    const std::string name = src->Name();
    if (!source.empty() && name != source) continue;
    if (!games.SourceEnabled(name)) continue;  // removed: its titles go with it
    if (fresh) src->DropCachedCatalog();
    auto rows = fresh ? std::nullopt : games.Metadata().ReadCatalog(name);
    if (!rows) {
      if (may_ask(name)) {
        if (!claim(name)) {
          // Another list is checking it: waited for, a while at most, then its rows are read.
          for (int i = 0; i < 300; ++i) {
            {
              std::lock_guard lock(mutex_);
              if (!checking_.contains(name)) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
          }
        } else {
          const auto changed = Check(config, games, *src);
          {
            std::lock_guard lock(mutex_);
            checking_.erase(name);
          }
          if (changed && *changed) {
            events.Publish("library.catalog_checked", {{"source", name}, {"changed", true}});
          }
          if (changed) {
            lane.Post([&config, &games, &events, src = src.get()] {
              src->CheckUpdates(config, games, events);
            });
          }
        }
      }
      rows = games.Metadata().ReadCatalog(name);
      if (!rows) {
        // An empty list would read as owning nothing; one source asked for says why instead.
        std::lock_guard lock(mutex_);
        const auto failed = failed_.find(name);
        if (!source.empty() && failed != failed_.end())
          return std::unexpected(failed->second.error);
        continue;
      }
    } else if ((!source.empty() ||
                model::NowSeconds() - games.Metadata().CatalogCheckedAt(name) >= kRecheckSeconds) &&
               may_ask(name)) {
      if (claim(name)) {
        events.Publish("library.catalog_checking", {{"source", name}});
        lane.Post([this, &config, &games, &events, src = src.get(), name] {
          Error error;
          const auto changed = Check(config, games, *src, &error);
          if (changed) src->CheckUpdates(config, games, events);
          {
            std::lock_guard lock(mutex_);
            checking_.erase(name);
          }
          // The stored list stays; the error says it may be out of date (a revoked key, say).
          json done = {{"source", name}, {"changed", changed.value_or(false)}};
          events.Publish("library.catalog_checked",
                         error.code.empty() ? done : api::FailedEvent(std::move(done), error));
        });
      }
    }
    for (const store::MetadataStore::CatalogRow& row : *rows) {
      CatalogEntry entry;
      entry.source = name;
      entry.ref = row.ref;
      entry.title = row.title;
      entry.play_seconds = row.play_seconds;
      entry.owned = row.owned;
      entry.url = row.url;
      entry.host = row.host;
      entry.category = row.category;
      entry.version = row.version;
      const auto known = tracked.find(name + "-" + row.ref);
      MarkTrackedBy(entry, known == tracked.end() ? nullptr : known->second);
      entries.push_back(std::move(entry));
    }
  }
  return entries;
}

}  // namespace mira::library
