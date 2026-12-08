#include <httplib.h>

#include <algorithm>
#include <charconv>
#include <format>
#include <map>
#include <mutex>

#include "api/Http.h"
#include "api/Routes.h"
#include "api/Services.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/LogHub.h"
#include "core/Strings.h"
#include "humble/Humble.h"
#include "itch/Itch.h"
#include "itch/ItchInstaller.h"
#include "library/StoreBrowse.h"
#include "library/Stores.h"
#include "runner/Downloader.h"

namespace mira::api {
namespace {
using httplib::Request;
using httplib::Response;
using nlohmann::json;

json CollectionJson(const itch::ItchCollection& collection) {
  return {{"id", collection.id},
          {"title", collection.title},
          {"games_count", collection.games_count},
          {"own", collection.own},
          {"url", std::format("https://itch.io/c/{}", collection.id)}};
}

json StatusJson(const library::Store& store, const runner::AuthStatus& status,
                const config::Config& config) {
  json reply = {{"id", store.id},
                {"name", store.name},
                {"installed", status.tool.installed},
                {"signed_in", status.authenticated},
                {"account", status.account}};
  reply["tool"] = runner::ToJson(status.tool);
  reply["tool"].erase("installed");
  if (store.helper_status) {
    reply["helper"] = runner::ToJson(store.helper_status(config));
    reply["helper"]["name"] = store.helper;
  }
  return reply;
}

// The store a route's {id} names, or nullptr after a 404.
const library::Store* FindStoreOr404(const Request& req, Response& res) {
  const library::Store* store = library::FindStore(req.matches[1].str());
  if (store == nullptr) SendError(res, 404, "store_not_found", "no such store");
  return store;
}

// The owned list is asked for again, in the background: its collections changed.
void ForgetItchList(Services& s) {
  s.catalogs.SignedOut("itch");
  s.games.Metadata().StaleCatalog("itch");
}

// Store items, each marked when the library already has it.
json StoreItemsJson(const Services& s, const std::string& store,
                    const std::vector<library::StoreItem>& items) {
  json out = json::array();
  for (const library::StoreItem& item : items) {
    json entry = {{"id", item.id},
                  {"title", item.title},
                  {"store_url", item.store_url},
                  {"free", item.free},
                  {"discount", item.discount}};
    // Epic offers and itch sale pages aren't keyed like library games.
    if (store != "epic" && !item.id.starts_with("http"))
      entry["in_library"] = s.games.Find(store + "-" + item.id).has_value();
    const auto add = [&](const char* key, const std::string& value) {
      if (!value.empty()) entry[key] = value;
    };
    add("image_url", item.image_url);
    add("claim_url", item.claim_url);
    add("price", item.price);
    add("full_price", item.full_price);
    add("ends", item.ends);
    out.push_back(std::move(entry));
  }
  return out;
}

int StoreBrowseStatus(const Error& error) {
  if (error.code == "not_searchable" || error.code == "no_free_list") return 404;
  return error.code == "store_unavailable" ? 502 : 400;
}

std::mutex& SetupMutex(const std::string& store) {
  static std::mutex guard;
  static std::map<std::string, std::mutex> setups;
  const std::lock_guard lock(guard);
  return setups[store];
}

}  // namespace

void RegisterStoreRoutes(Router& http, Services& s) {
  http.Get("/v1/stores", [](const Request&, Response& res) {
    json out = json::array();
    for (const library::Store& store : library::AllStores()) {
      out.push_back({{"id", store.id},
                     {"name", store.name},
                     {"tool", store.tool},
                     {"can_import", store.import != nullptr},
                     {"can_logout", store.logout != nullptr}});
    }
    SendJson(res, std::move(out));
  });

  http.Get(R"(/v1/stores/([a-z0-9-]+)/status)", [&s](const Request& req, Response& res) {
    const library::Store* store = FindStoreOr404(req, res);
    if (store) SendJson(res, StatusJson(*store, store->status(s.config), s.config));
  });

  // Downloads the newest release of the store's command-line tool. Running it again is how it
  // updates.
  http.Post(R"(/v1/stores/([a-z0-9-]+)/setup)", [&s](const Request& req, Response& res) {
    const library::Store* store = FindStoreOr404(req, res);
    if (!store) return;
    s.StartJob(
        req, res, "setup", store->id,
        store->helper ? std::format("Setting up {} and {}", store->tool, store->helper)
                      : std::format("Setting up {}", store->tool),
        [&s, store](JobRegistry::Progress&) -> Result<json> {
          // One setup per store at a time. One asked for while another ran (set up early, then
          // again from its sign-in page) finds the tool there and stops.
          std::unique_lock turn(SetupMutex(store->id), std::try_to_lock);
          if (!turn.owns_lock()) {
            turn.lock();
            const runner::ToolStatus tool = store->status(s.config).tool;
            if (tool.installed &&
                (!store->helper_status || store->helper_status(s.config).installed))
              return json{{"tag", tool.version}};
          }
          const std::string channel = std::string("setup:") + store->id;
          loghub::Begin(channel);
          const auto say = [&channel](const std::string& line) {
            loghub::Append(channel, line + "\n");
          };
          const auto fail = [&](const Error& error) -> Result<json> {
            say("Failed: " + error.message);
            loghub::End(channel);
            return std::unexpected(error);
          };
          say(std::format("Looking up the newest {} release", store->tool));
          const auto releases = runner::ListReleases(s.config, store->release_kind);
          if (!releases) return fail(releases.error());
          if (releases->empty()) {
            return fail(Error{.code = "no_release_found",
                              .message = std::format("no matching {} release found", store->tool),
                              .hint = {}});
          }
          const runner::ReleaseAsset& asset = releases->front();  // newest first
          say(std::format("Downloading {} {}", store->tool, asset.tag));
          if (auto installed = store->install_tool(s.config, asset); !installed)
            return fail(installed.error());
          log::Info("installed {} {}", store->tool, asset.tag);
          say(std::format("Installed {} {}", store->tool, asset.tag));
          if (store->fetch_helper) {
            // The store works without its helper, so a failure here doesn't fail the setup.
            say(std::format("Downloading {}", store->helper));
            if (auto fetched = store->fetch_helper(s.config)) {
              const std::string version = store->helper_status(s.config).version;
              say(version.empty() ? std::format("Installed {}", store->helper)
                                  : std::format("Installed {} {}", store->helper, version));
            } else {
              log::Warn("couldn't install {}: {}", store->helper, fetched.error().message);
              say(std::format("Couldn't install {}: {}", store->helper, fetched.error().message));
            }
          } else if (store->helper) {
            // The store works without its helper, so a failure here doesn't fail the setup.
            say(std::format("Looking up the newest {} release", store->helper));
            const auto helper = runner::ListReleases(s.config, store->helper_release_kind);
            if (helper && !helper->empty())
              say(std::format("Downloading {} {}", store->helper, helper->front().tag));
            Result<void> installed = helper && !helper->empty()
                                         ? store->install_helper(s.config, helper->front())
                                         : Err("no_release_found", "no matching release found");
            if (!helper) installed = std::unexpected(helper.error());
            if (installed) {
              say(std::format("Installed {} {}", store->helper, helper->front().tag));
            } else {
              log::Warn("couldn't install {}: {}", store->helper, installed.error().message);
              say(std::format("Couldn't install {}: {}", store->helper, installed.error().message));
            }
          }
          loghub::End(channel);
          return json{{"tag", asset.tag}};
        });
  });

  // The page to sign in at. Amazon makes a fresh one each time.
  http.Post(R"(/v1/stores/([a-z0-9-]+)/login/begin)", [&s](const Request& req, Response& res) {
    const library::Store* store = FindStoreOr404(req, res);
    if (!store) return;
    const auto url = store->begin_login(s.config);
    if (!url) return SendError(res, 409, url.error());
    SendJson(res, {{"url", *url}});
  });

  // Completes sign-in with what the user pasted: a code, an API key, a session key or a redirect
  // URL.
  http.Post(R"(/v1/stores/([a-z0-9-]+)/login)", [&s](const Request& req, Response& res) {
    const library::Store* store = FindStoreOr404(req, res);
    if (!store) return;
    const auto body = BodyObject(req, res, R"({"credential": "..."})");
    if (!body) return;
    if (!body->contains("credential") || !(*body)["credential"].is_string()) {
      return SendError(res, 400, "invalid_body", R"(expected {"credential": "..."})");
    }
    if (auto logged_in = store->login(s.config, (*body)["credential"].get<std::string>());
        !logged_in) {
      return SendError(res, 400, logged_in.error());
    }
    // A different account may have been signed in before; its titles go, and a list of them still
    // being fetched isn't kept.
    s.catalogs.SignedOut(store->id);
    s.games.Metadata().DropCatalog(store->id);
    s.games.MarkSourceAdded(store->id, false);
    s.events.Publish("sources.changed", json::object());
    // Not only at start: games that sign in through it need it now.
    if (std::string_view(store->id) == "epic") s.operations.Post([&s] { s.EnsureEosOverlay(); });
    SendJson(res, StatusJson(*store, store->status(s.config), s.config));
  });

  // The credential in text the user copied, so a client can sign in once the right thing is on the
  // clipboard. `null` when the text holds none.
  http.Post(R"(/v1/stores/([a-z0-9-]+)/login/find)", [](const Request& req, Response& res) {
    const library::Store* store = FindStoreOr404(req, res);
    if (!store) return;
    const auto body = BodyObject(req, res, R"({"text": "..."})");
    if (!body) return;
    if (!body->contains("text") || !(*body)["text"].is_string()) {
      return SendError(res, 400, "invalid_body", R"(expected {"text": "..."})");
    }
    const auto found = store->find_credential((*body)["text"].get<std::string>());
    SendJson(res, {{"credential", found ? json(*found) : json(nullptr)}});
  });

  http.Post(R"(/v1/stores/([a-z0-9-]+)/logout)", [&s](const Request& req, Response& res) {
    const library::Store* store = FindStoreOr404(req, res);
    if (!store) return;
    if (store->logout == nullptr) {
      return SendError(res, 400, "logout_unsupported",
                       std::format("{} keeps its own sign-in", store->tool));
    }
    const Result<void> done = store->logout(s.config);
    // Another account may sign in next.
    if (done) {
      s.catalogs.SignedOut(req.matches[1].str());
      s.games.Metadata().DropCatalog(req.matches[1].str());
      s.events.Publish("sources.changed", json::object());
    }
    SendResult(res, done);
  });

  // Imports what the store's own tool reports as installed. gog only looks under gog.install_root,
  // since gogdl can't list installed games.
  http.Post(R"(/v1/stores/([a-z0-9-]+)/import)", [&s](const Request& req, Response& res) {
    const library::Store* store = FindStoreOr404(req, res);
    if (!store) return;
    if (store->import == nullptr) {
      return SendError(res, 400, "import_unsupported",
                       std::format("{} has no installed games to import", store->name));
    }
    s.StartJob(req, res, "import", store->id, std::format("Importing from {}", store->name),
               [&s, store](JobRegistry::Progress&) -> Result<json> {
                 auto summary = store->import(s.config, s.games, s.events);
                 if (!summary) return std::unexpected(summary.error());
                 return s.FinishImport(store->id, *summary);
               });
  });

  // --- store shelves ------------------------------------------------------

  http.Get(R"(/v1/stores/([a-z0-9-]+)/search)", [&s](const Request& req, Response& res) {
    const std::string store = req.matches[1].str();
    const std::string query = strings::Trim(Param(req, "q"));
    if (query.empty()) return SendError(res, 400, "invalid_query", "expected ?q=<words>");
    auto found = library::SearchStore(s.config, store, query, BoolParam(req, "free"));
    if (!found) return SendError(res, StoreBrowseStatus(found.error()), found.error());
    SendJson(res, {{"items", StoreItemsJson(s, store, *found)}});
  });

  http.Get(R"(/v1/stores/([a-z0-9-]+)/free-now)", [&s](const Request& req, Response& res) {
    const std::string store = req.matches[1].str();
    auto found = library::FreeNow(s.config, store);
    if (!found) return SendError(res, StoreBrowseStatus(found.error()), found.error());
    SendJson(res, {{"items", StoreItemsJson(s, store, *found)}});
  });

  // --- itch collections ---------------------------------------------------

  http.Get("/v1/stores/itch/collections", [&s](const Request&, Response& res) {
    auto collections = itch::ListCollections(s.config);
    if (!collections) return SendError(res, 400, collections.error());
    json out = json::array();
    for (const itch::ItchCollection& collection : *collections)
      out.push_back(CollectionJson(collection));
    SendJson(res, std::move(out));
  });

  http.Post("/v1/stores/itch/collections", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"link": "https://itch.io/c/<id>/..."})");
    if (!body) return;
    if (!body->contains("link") || !(*body)["link"].is_string()) {
      return SendError(res, 400, "invalid_body",
                       R"(expected {"link": "https://itch.io/c/<id>/..."})");
    }
    auto added = itch::AddCollection(s.config, (*body)["link"].get<std::string>());
    if (!added) return SendError(res, 400, added.error());
    ForgetItchList(s);
    SendJson(res, CollectionJson(*added), 201);
  });

  http.Delete(R"(/v1/stores/itch/collections/(\d+))", [&s](const Request& req, Response& res) {
    std::int64_t id = 0;
    const std::string digits = req.matches[1].str();
    if (std::from_chars(digits.data(), digits.data() + digits.size(), id).ec != std::errc()) {
      return SendError(res, 400, "invalid_id", "that collection id is out of range");
    }
    auto removed = itch::RemoveCollection(s.config, id);
    if (removed) ForgetItchList(s);
    SendResult(res, removed);
  });

  http.Get(R"(/v1/stores/itch/games/(\d+)/install)", [&s](const Request& req, Response& res) {
    auto described = itch::DescribeInstall(s.config, req.matches[1].str());
    if (!described) return SendError(res, 400, described.error());
    SendJson(res, std::move(*described));
  });

  // --- humble bundles -----------------------------------------------------

  http.Get("/v1/stores/humble/bundles", [&s](const Request&, Response& res) {
    auto bundles = humble::ListBundles(s.config);
    if (!bundles) return SendError(res, 400, bundles.error());
    json out = json::array();
    for (const humble::BundleSummary& bundle : *bundles) {
      out.push_back({{"key", bundle.key}, {"name", bundle.name}, {"claimed", bundle.claimed}});
    }
    SendJson(res, std::move(out));
  });

  http.Post("/v1/stores/humble/download", [&s](const Request& req, Response& res) {
    const auto body = BodyObject(req, res, R"({"bundle_key": "...", "item_numbers": "..."})");
    if (!body) return;
    if (!body->contains("bundle_key") || !(*body)["bundle_key"].is_string()) {
      return SendError(res, 400, "invalid_body",
                       R"(expected {"bundle_key": "...", "item_numbers": "..."})");
    }
    // A malformed item list mustn't fall back to the whole bundle.
    if (body->contains("item_numbers") && !(*body)["item_numbers"].is_string()) {
      return SendError(res, 400, "invalid_body",
                       R"(expected {"bundle_key": "...", "item_numbers": "..."})");
    }
    const std::string bundle_key = (*body)["bundle_key"];
    const std::string item_numbers = core::JsonString(*body, "item_numbers");
    // The key becomes a folder name and a humble-cli argument.
    if (bundle_key.empty() ||
        !std::ranges::all_of(bundle_key, [](unsigned char c) { return std::isalnum(c); }) ||
        !std::ranges::all_of(item_numbers, [](unsigned char c) {
          return std::isdigit(c) || c == ',' || c == ' ' || c == '-';
        })) {
      return SendError(
          res, 400, "invalid_body",
          "bundle_key must be letters and digits, and item_numbers digits, commas and dashes");
    }
    s.StartJob(
        req, res, "download", bundle_key, "Downloading a Humble bundle",
        [&s, bundle_key, item_numbers](JobRegistry::Progress&) -> Result<json> {
          const Result<bool> downloaded = humble::Download(s.config, bundle_key, item_numbers);
          if (!downloaded) return std::unexpected(downloaded.error());
          if (!*downloaded) {
            // A redeemed key with no Humble-hosted files, most likely.
            return Err("nothing_to_download", "this bundle has nothing to download from Humble",
                       "It may be a key to redeem in another store.");
          }
          log::Info("humble download finished: {}", bundle_key);
          return json{{"bundle_key", bundle_key},
                      {"path", humble::DownloadDir(s.config, bundle_key).string()}};
        });
  });
}

}  // namespace mira::api
