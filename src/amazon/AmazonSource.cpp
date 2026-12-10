#include "amazon/AmazonSource.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <json.hpp>

#include "amazon/AmazonImporter.h"
#include "amazon/Nile.h"
#include "api/EventBus.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/StoreErrors.h"
#include "library/InstallSize.h"
#include "library/StoreProgress.h"
#include "store/GameStore.h"

namespace mira::amazon {
namespace {
using nlohmann::json;
namespace fs = std::filesystem;

Result<void> Download(config::Config& config, store::GameStore& games, api::EventBus& events,
                      const std::string& verb, const std::string& ref) {
  if (auto ready = CheckReady(config); !ready) return ready;
  library::StoreProgress progress(events, "amazon", ref);
  // By ID, a new install's folder goes inside one named by its product ID.
  fs::path base = config.GetPath("amazon.install_root");
  if (verb == "install") base = config::InstallParent(config, base, ref);
  if (verb == "install") {
    if (auto space = library::CheckFreeSpace(config, "amazon", ref, base); !space) return space;
  }
  if (auto output = RunNile(config, {verb, ref, "--base-path", base.string()},
                            [&progress](std::string_view chunk) { progress.Feed(chunk); });
      !output) {
    return std::unexpected(output.error());
  }
  AmazonImporter importer(config, games, events);
  if (auto imported = importer.Import(); !imported) return std::unexpected(imported.error());
  if (verb == "update") {
    if (const auto changed =
            games.Update("amazon-" + ref, [](model::Game& g) { g.store_update.clear(); }))
      events.Publish("game.updated", model::ToJson(*changed));
  }
  return {};
}

// Listing the catalog is cheap only if it doesn't sync with Amazon every time.
bool LibraryIsFresh() {
  std::error_code ec;
  const auto written = fs::last_write_time(NileConfigDir() / "library.json", ec);
  const auto now = fs::file_time_type::clock::now();
  // A clock set back leaves the file in the future.
  return !ec && written <= now && now - written < std::chrono::minutes(10);
}

}  // namespace

void AmazonSource::DropCachedCatalog() const {
  std::error_code ec;
  fs::last_write_time(NileConfigDir() / "library.json", fs::file_time_type::min(), ec);
}

Result<std::vector<library::CatalogEntry>> AmazonSource::Catalog(
    const config::Config& config, const store::GameStore& games) const {
  std::vector<library::CatalogEntry> entries;
  if (!games.SourceEnabled("amazon")) return entries;
  if (!LibraryIsFresh()) {
    if (auto ready = CheckReady(config); !ready) return std::unexpected(ready.error());
    if (auto synced = RunNile(config, {"library", "sync"}); !synced)
      return std::unexpected(synced.error());
  }

  const json library = ReadNileFile("library.json");
  if (!library.is_array()) return entries;
  for (const json& item : library) {
    const json product =
        item.is_object() && item.contains("product") ? item["product"] : json::object();
    library::CatalogEntry entry;
    entry.source = "amazon";
    entry.ref = core::JsonString(product, "id");
    if (entry.ref.empty()) continue;
    entry.title = product.contains("title") && product["title"].is_string()
                      ? product["title"].get<std::string>()
                      : entry.ref;
    library::MarkTracked(games, entry);
    entries.push_back(std::move(entry));
  }
  return entries;
}

void AmazonSource::CheckUpdates(const config::Config& config, store::GameStore& games,
                                api::EventBus& events) {
  if (!games.SourceEnabled("amazon") || !CheckReady(config)) return;
  const Result<std::string> output = RunNile(config, {"list-updates", "--json"});
  if (!output) {
    log::Warn("couldn't check Amazon for updates: {}", output.error().message);
    return;
  }
  const json updatable = core::ParseJsonTail(*output);
  if (!updatable.is_array()) return;
  for (const model::Game& game : games.All()) {
    if (game.source != "amazon" || !game.id.starts_with("amazon-")) continue;
    const std::string id = game.id.substr(std::string_view("amazon-").size());
    // nile names no version: the card's plain Update.
    const std::string update =
        std::ranges::contains(updatable, json(id)) ? std::string("New version") : std::string();
    if (game.store_update == update) continue;
    if (const auto changed =
            games.Update(game.id, [&](model::Game& g) { g.store_update = update; }))
      events.Publish("game.updated", model::ToJson(*changed));
  }
}

Result<void> AmazonSource::Install(config::Config& config, store::GameStore& games,
                                   api::EventBus& events, downloads::Queue&,
                                   const std::string& ref) {
  return Download(config, games, events, "install", ref);
}

Result<void> AmazonSource::Update(config::Config& config, store::GameStore& games,
                                  api::EventBus& events, downloads::Queue&,
                                  const std::string& ref) {
  return Download(config, games, events, "update", ref);
}

}  // namespace mira::amazon
