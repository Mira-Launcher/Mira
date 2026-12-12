#include "gog/GogSource.h"

#include <algorithm>
#include <cstdint>
#include <format>
#include <json.hpp>
#include <unordered_map>
#include <unordered_set>

#include "config/Resolver.h"
#include "core/Files.h"
#include "core/Json.h"
#include "core/Log.h"
#include "gog/Comet.h"
#include "gog/Gog.h"
#include "gog/GogInstaller.h"
#include "net/Http.h"
#include "runner/Exec.h"

namespace mira::gog {
namespace {
using nlohmann::json;

Result<json> GetJson(const std::string& url, const std::string& bearer_token) {
  // -f: a refused request is an error, not an empty library.
  const Result<std::string> result = GetWithToken(bearer_token, url, std::chrono::seconds(10));
  if (!result) return Err("gog_api_error", "GOG's API didn't answer");
  const json parsed = json::parse(*result, nullptr, false);
  if (parsed.is_discarded()) return Err("gog_api_error", "GOG's API didn't return valid JSON");
  return parsed;
}

}  // namespace

Result<std::vector<library::CatalogEntry>> GogSource::Catalog(const config::Config& config,
                                                              const store::GameStore& games) const {
  std::vector<library::CatalogEntry> entries;
  if (!games.SourceEnabled("gog")) return entries;

  const Result<std::string> token = AccessToken(config);
  if (!token) return std::unexpected(token.error());

  // Confirmed against heroic-gogdl's own source (gogdl/api.py): GET
  // embed.gog.com/user/data/games -> {"owned": [id, id, ...]}. gogdl has
  // no catalog subcommand of its own to ask instead (see Gog.h).
  const Result<json> owned = GetJson("https://embed.gog.com/user/data/games", *token);
  if (!owned) return std::unexpected(owned.error());
  if (!owned->contains("owned") || !(*owned)["owned"].is_array()) return entries;

  std::vector<std::string> ids;
  for (const json& id : (*owned)["owned"]) {
    if (id.is_number_integer()) ids.push_back(std::to_string(id.get<std::int64_t>()));
  }

  // Titles and types by batch. A batch that fails twice fails the listing: without types its DLC
  // would list as games.
  // GOG's products API rejects more than 50 ids per request (HTTP 400).
  constexpr std::size_t kIdsPerRequest = 50;
  std::unordered_map<std::string, std::string> titles;
  std::unordered_map<std::string, std::string> pages;  // links.product_card
  // Owned packs (a bundle's own entry), DLC and promo items aren't games to install.
  std::unordered_set<std::string> not_games;
  // The batches asked together; the ones that fail are asked once more.
  std::vector<net::Request> pending;
  for (std::size_t start = 0; start < ids.size(); start += kIdsPerRequest) {
    std::string joined;
    for (std::size_t i = start; i < std::min(ids.size(), start + kIdsPerRequest); ++i) {
      joined += (joined.empty() ? "" : ",") + ids[i];
    }
    pending.push_back({.url = std::format("https://api.gog.com/products?ids={}", joined),
                       .headers = {"Authorization: Bearer " + *token},
                       .timeout = std::chrono::seconds(10),
                       .fail_on_error = true});
  }
  for (int attempt = 0; attempt < 2 && !pending.empty(); ++attempt) {
    const std::vector<Result<net::Response>> answers = net::FetchAll(pending);
    std::vector<net::Request> failed;
    for (std::size_t i = 0; i < answers.size(); ++i) {
      const json products = answers[i] ? json::parse(answers[i]->body, nullptr, false) : json();
      if (!products.is_array()) {
        failed.push_back(std::move(pending[i]));
        continue;
      }
      for (const json& product : products) {
        const std::string id = std::to_string(core::JsonInt(product, "id"));
        titles[id] = core::JsonString(product, "title");
        if (const auto links = product.find("links"); links != product.end()) {
          if (std::string page = core::JsonString(*links, "product_card");
              page.starts_with("https://"))
            pages[id] = std::move(page);
        }
        const std::string type = core::JsonString(product, "game_type");
        if ((!type.empty() && type != "game") || !core::JsonBool(product, "is_installable", true))
          not_games.insert(id);
      }
    }
    pending = std::move(failed);
  }
  if (!pending.empty())
    return Err("gog_api_error", "GOG's API didn't answer",
               "Check the internet connection and try again.");

  for (const std::string& id : ids) {
    if (not_games.contains(id)) continue;
    library::CatalogEntry entry;
    entry.source = "gog";
    entry.ref = id;
    const auto title = titles.find(id);
    entry.title = (title != titles.end() && !title->second.empty()) ? title->second : id;
    if (const auto page = pages.find(id); page != pages.end()) entry.url = page->second;
    entries.push_back(std::move(entry));
  }
  return entries;
}

Result<void> GogSource::Install(config::Config& config, store::GameStore& games,
                                api::EventBus& events, downloads::Queue&, const std::string& ref) {
  return InstallTitle(config, games, events, ref);
}

Result<void> GogSource::Update(config::Config& config, store::GameStore& games,
                               api::EventBus& events, downloads::Queue&, const std::string& ref) {
  return InstallTitle(config, games, events, ref);
}

Result<library::LaunchExtras> GogSource::BeforeLaunch(const config::Config& config,
                                                      const model::Game& game,
                                                      bool /*sign_in*/) const {
  library::LaunchExtras extras;
  if (!config::Resolver(config, game.overrides).GetBool("gog.comet")) return extras;
  auto comet = CometCommand(config);
  if (!comet) return std::unexpected(comet.error());
  extras.shared = std::move(*comet);
  return extras;
}

std::string NewerBuild(const json& builds, const std::string& installed, const std::string& name) {
  const json items = core::JsonArray(builds, "items");
  const auto main_branch = [](const json& item) {
    return !item.contains("branch") || item["branch"].is_null();
  };
  const auto at = std::ranges::find_if(
      items, [&](const json& item) { return core::JsonString(item, "build_id") == installed; });
  if (at == items.end() || !main_branch(*at)) return "";
  const auto newest = std::ranges::find_if(items, main_branch);
  if (newest == at) return "";
  const std::string version = core::JsonString(*newest, "version_name");
  return version.empty() ? "New version" : std::format("{} {}", name, version);
}

void GogSource::CheckUpdates(const config::Config&, store::GameStore& games,
                             api::EventBus& events) {
  if (!games.SourceEnabled("gog")) return;
  for (const model::Game& game : games.All()) {
    if (game.source != "gog" || game.source_ref.empty() || game.install_path.empty()) continue;
    const auto text = files::ReadFile(std::filesystem::path(game.install_path) /
                                      std::format("goggame-{}.info", game.source_ref));
    const json info = text ? json::parse(*text, nullptr, /*allow_exceptions=*/false) : json();
    const std::string build = core::JsonString(info, "buildId");
    if (build.empty()) continue;
    const char* os = game.platform == model::Platform::Native ? "linux" : "windows";
    const auto listed =
        net::Fetch({.url = std::format("https://content-system.gog.com/products/{}/os/{}/"
                                       "builds?generation=2",
                                       game.source_ref, os)});
    const json builds = listed && listed->status == 200
                            ? json::parse(listed->body, nullptr, /*allow_exceptions=*/false)
                            : json();
    if (!builds.is_object()) {
      log::Warn("couldn't check GOG for an update of {}", game.name);
      continue;
    }
    const std::string update = NewerBuild(builds, build, game.name);
    if (game.store_update == update) continue;
    if (const auto changed =
            games.Update(game.id, [&](model::Game& g) { g.store_update = update; }))
      events.Publish("game.updated", model::ToJson(*changed));
  }
}

}  // namespace mira::gog
