#include "library/StoreBrowse.h"

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <regex>

#include "api/ErrorCodes.h"
#include "core/Json.h"
#include "itch/Butlerd.h"
#include "itch/Itch.h"
#include "net/Http.h"
#include "runner/Curl.h"

namespace mira::library {

namespace {

using nlohmann::json;

// Store shelves change slowly; a page asking again (typing, going back) is answered from here.
constexpr auto kCacheFor = std::chrono::minutes(10);

std::string Encode(std::string_view text) {
  std::string out;
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    if (std::isalnum(byte) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else {
      out += std::format("%{:02X}", byte);
    }
  }
  return out;
}

// The store didn't answer as it should: blocked, rate limited or down.
Error Unavailable(std::string_view store, const std::string& why) {
  return Error{.code = codes::kStoreUnavailable,
               .message = std::format("{} didn't answer as expected: {}", store, why),
               .hint = "Try again later."};
}

// The key's value, or null when `j` isn't an object or lacks it.
json Field(const json& j, const char* key) {
  if (!j.is_object()) return nullptr;
  const auto it = j.find(key);
  return it == j.end() ? json() : *it;
}

std::string Money(std::int64_t cents, std::string_view currency) {
  const std::string amount = std::format("{}.{:02}", cents / 100, cents % 100);
  return currency.empty() || currency == "USD" ? "$" + amount
                                               : std::format("{} {}", amount, currency);
}

int Percent(double before, double now) {
  return before > 0 ? static_cast<int>(std::lround((before - now) * 100 / before)) : 0;
}

std::string Unescape(std::string text) {
  static const std::pair<std::string_view, std::string_view> kEntities[] = {
      {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&#39;", "'"}, {"&amp;", "&"}};
  for (const auto& [entity, plain] : kEntities) {
    for (std::size_t at = text.find(entity); at != std::string::npos;
         at = text.find(entity, at + plain.size()))
      text.replace(at, entity.size(), plain);
  }
  return text;
}

// --- Steam ---------------------------------------------------------------

// Steam's search answers nothing without a country: the locale's (en_GB.UTF-8 -> gb), else us.
std::string SteamCountry() {
  for (const char* name : {"LC_ALL", "LC_MONETARY", "LANG"}) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == 0) continue;
    const std::string_view locale(value);
    const std::size_t under = locale.find('_');
    if (under == std::string_view::npos || locale.size() < under + 3) continue;
    const std::string_view region = locale.substr(under + 1, 2);
    if (!std::isalpha(static_cast<unsigned char>(region[0])) ||
        !std::isalpha(static_cast<unsigned char>(region[1])))
      continue;
    return {static_cast<char>(std::tolower(region[0])), static_cast<char>(std::tolower(region[1]))};
  }
  return "us";
}

Result<std::vector<StoreItem>> SteamSearch(const std::string& query, bool free_only) {
  const auto found =
      runner::CurlJson("https://store.steampowered.com/api/storesearch/?l=en&cc=" + SteamCountry() +
                       "&term=" + Encode(query));
  if (!found || !found->is_object())
    return std::unexpected(
        Unavailable("Steam", found ? std::string("an unexpected answer") : found.error().message));
  std::vector<StoreItem> items;
  for (const json& app : core::JsonArray(*found, "items")) {
    if (core::JsonString(app, "type") != "app") continue;
    StoreItem item;
    item.id = std::to_string(core::JsonInt(app, "id"));
    item.title = core::JsonString(app, "name");
    item.image_url = core::JsonString(app, "tiny_image");
    item.store_url = "https://store.steampowered.com/app/" + item.id;
    // Free-to-play games list no price; so do unreleased ones, which count as free too.
    if (const json price = Field(app, "price"); price.is_object()) {
      const std::string currency = core::JsonString(price, "currency");
      const std::int64_t now = core::JsonInt(price, "final");
      const std::int64_t before = core::JsonInt(price, "initial", now);
      item.price = Money(now, currency);
      if (before > now) item.full_price = Money(before, currency);
      item.discount = Percent(static_cast<double>(before), static_cast<double>(now));
      item.free = now == 0;
    } else {
      item.free = true;
    }
    if (!free_only || item.free) items.push_back(std::move(item));
  }
  return items;
}

Result<std::vector<StoreItem>> SteamFreeNow() {
  // Games (category 998, not DLC) on sale down to nothing.
  const auto found = runner::CurlJson(
      "https://store.steampowered.com/search/results/"
      "?specials=1&maxprice=free&category1=998&json=1&count=100&l=english&cc=" +
      SteamCountry());
  if (!found || !found->is_object())
    return std::unexpected(
        Unavailable("Steam", found ? std::string("an unexpected answer") : found.error().message));
  static const std::regex kAppId(R"(/apps/(\d+)/)");
  std::vector<StoreItem> items;
  for (const json& app : core::JsonArray(*found, "items")) {
    const std::string logo = core::JsonString(app, "logo");
    std::smatch match;
    if (!std::regex_search(logo, match, kAppId)) continue;
    StoreItem item;
    item.id = match[1].str();
    item.title = core::JsonString(app, "name");
    item.image_url = logo;
    item.store_url = "https://store.steampowered.com/app/" + item.id;
    item.free = true;
    item.discount = 100;
    items.push_back(std::move(item));
  }
  return items;
}

// --- GOG -----------------------------------------------------------------

Result<std::vector<StoreItem>> GogCatalog(const std::string& filters) {
  const auto found = runner::CurlJson(
      "https://catalog.gog.com/v1/catalog?limit=48&productType=in:game,pack&order=desc:score" +
      filters);
  if (!found || !found->is_object() || !found->contains("products"))
    return std::unexpected(
        Unavailable("GOG", found ? std::string("no products listed") : found.error().message));
  std::vector<StoreItem> items;
  for (const json& product : core::JsonArray(*found, "products")) {
    if (!product.is_object()) continue;
    StoreItem item;
    item.id = core::JsonString(product, "id");
    item.title = core::JsonString(product, "title");
    item.image_url = core::JsonString(product, "coverVertical");
    item.store_url = core::JsonString(product, "storeLink");
    const json price = Field(product, "price");
    if (price.is_object()) {
      item.price = core::JsonString(price, "final");
      const std::string base = core::JsonString(price, "base");
      if (base != item.price) item.full_price = base;
      const json money = Field(price, "finalMoney");
      const json base_money = Field(price, "baseMoney");
      const double now = std::atof(core::JsonString(money, "amount").c_str());
      const double before = std::atof(core::JsonString(base_money, "amount").c_str());
      item.free = money.is_object() && now == 0;
      item.discount = Percent(before, now);
    }
    items.push_back(std::move(item));
  }
  return items;
}

// --- itch.io -------------------------------------------------------------

Result<std::vector<StoreItem>> ItchSearch(const config::Config& config, const std::string& query,
                                          bool free_only) {
  const Result<std::int64_t> profile = itch::CurrentProfileId(config);
  if (!profile) return std::unexpected(profile.error());
  const Result<json> found =
      itch::Call(config, "Search.Games", {{"profileId", *profile}, {"query", query}});
  if (!found) return std::unexpected(Unavailable("itch.io", found.error().message));
  std::vector<StoreItem> items;
  for (const json& game : core::JsonArray(*found, "games")) {
    if (!game.is_object()) continue;
    if (const std::string kind = core::JsonString(game, "classification");
        !kind.empty() && kind != "game")
      continue;
    StoreItem item;
    item.id = std::to_string(core::JsonInt(game, "id"));
    item.title = core::JsonString(game, "title");
    item.image_url = core::JsonString(game, "coverUrl");
    item.store_url = core::JsonString(game, "url");
    const std::int64_t min_price = core::JsonInt(game, "minPrice");
    const json sale = Field(game, "sale");
    const int rate = static_cast<int>(core::JsonInt(sale, "rate"));
    if (min_price > 0) {
      const auto now = static_cast<std::int64_t>(std::lround(min_price * (100 - rate) / 100.0));
      item.price = Money(now, "USD");
      if (rate > 0) item.full_price = Money(min_price, "USD");
    }
    item.discount = rate;
    // A 100%-off sale is claimed on the game's page first; a free game installs as it is.
    item.free = min_price == 0 || rate >= 100;
    if (!free_only || item.free) items.push_back(std::move(item));
  }
  return items;
}

std::string Tag(const std::string& item, std::string_view name) {
  const std::string open = std::format("<{}>", name);
  const std::string close = std::format("</{}>", name);
  const std::size_t start = item.find(open);
  if (start == std::string::npos) return {};
  const std::size_t from = start + open.size();
  const std::size_t end = item.find(close, from);
  return end == std::string::npos ? std::string() : Unescape(item.substr(from, end - from));
}

Result<std::vector<StoreItem>> ItchFreeNow() {
  std::vector<StoreItem> items;
  // The feed is ordered by popularity, not discount: a few pages find the 100%-off ones.
  std::vector<net::Request> pages;
  for (int page = 1; page <= 3; ++page)
    pages.push_back({.url = std::format("https://itch.io/games/on-sale.xml?page={}", page)});
  const std::vector<Result<net::Response>> answers = net::FetchAll(pages);
  for (int page = 1; page <= 3; ++page) {
    const auto& answer = answers[page - 1];
    const Result<std::string> feed =
        answer ? Result<std::string>(answer->body) : std::unexpected(answer.error());
    if (!feed || !feed->contains("<rss")) {
      if (page > 1) break;  // later pages are a bonus
      return std::unexpected(Unavailable(
          "itch.io", feed ? std::string("the sales feed wasn't RSS") : feed.error().message));
    }
    for (std::size_t at = feed->find("<item>"); at != std::string::npos;
         at = feed->find("<item>", at + 6)) {
      const std::size_t end = feed->find("</item>", at);
      if (end == std::string::npos) break;
      const std::string entry = feed->substr(at, end - at);
      if (Tag(entry, "discountpercent") != "100") continue;
      StoreItem item;
      item.store_url = Tag(entry, "link");
      item.id = item.store_url;  // the feed names no game id
      item.title = Tag(entry, "plainTitle");
      item.image_url = Tag(entry, "imageurl");
      item.price = Tag(entry, "price");
      item.full_price = Tag(entry, "fullPrice");
      item.ends = Tag(entry, "saleends");
      item.free = true;
      item.discount = 100;
      items.push_back(std::move(item));
    }
  }
  return items;
}

// --- Epic ----------------------------------------------------------------

Result<std::vector<StoreItem>> EpicFreeNow() {
  const auto found = runner::CurlJson(
      "https://store-site-backend-static-ipv4.ak.epicgames.com/freeGamesPromotions?locale=en-US");
  const json elements =
      found && found->is_object()
          ? found->value(json::json_pointer("/data/Catalog/searchStore/elements"), json())
          : json();
  if (!elements.is_array())
    return std::unexpected(
        Unavailable("Epic Games", found ? std::string("no games listed") : found.error().message));
  std::vector<StoreItem> items;
  for (const json& offer : elements) {
    if (!offer.is_object()) continue;
    const json now = offer.value(json::json_pointer("/promotions/promotionalOffers/0"), json());
    const json window = Field(now, "promotionalOffers");
    const json total = offer.value(json::json_pointer("/price/totalPrice"), json());
    // A giveaway is a current promotion that brings the price to nothing.
    if (!window.is_array() || window.empty() || !total.is_object() ||
        core::JsonInt(total, "discountPrice", -1) != 0)
      continue;
    StoreItem item;
    item.id = core::JsonString(offer, "id");
    item.title = core::JsonString(offer, "title");
    for (const json& image : core::JsonArray(offer, "keyImages")) {
      if (core::JsonString(image, "type") == "OfferImageTall")
        item.image_url = core::JsonString(image, "url");
    }
    std::string slug;
    for (const json& mapping :
         offer.value(json::json_pointer("/catalogNs/mappings"), json::array())) {
      if (slug.empty()) slug = core::JsonString(mapping, "pageSlug");
    }
    if (slug.empty()) slug = core::JsonString(offer, "productSlug");
    if (!slug.empty()) item.store_url = "https://store.epicgames.com/p/" + slug;
    item.claim_url = std::format("https://store.epicgames.com/purchase?offers=1-{}-{}",
                                 core::JsonString(offer, "namespace"), item.id);
    item.full_price = core::JsonString(Field(total, "fmtPrice"), "originalPrice");
    item.ends = core::JsonString(window[0], "endDate");
    item.free = true;
    item.discount = 100;
    items.push_back(std::move(item));
  }
  return items;
}

// Results by store, kind and query, for kCacheFor.
struct Cached {
  std::chrono::steady_clock::time_point at;
  std::vector<StoreItem> items;
};

Result<std::vector<StoreItem>> Remembered(
    const std::string& key, const std::function<Result<std::vector<StoreItem>>()>& fetch) {
  static std::mutex mutex;
  static std::map<std::string, Cached> cache;
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard lock(mutex);
    std::erase_if(cache, [&](const auto& entry) { return now - entry.second.at > kCacheFor; });
    if (const auto found = cache.find(key); found != cache.end()) return found->second.items;
  }
  Result<std::vector<StoreItem>> fetched = fetch();
  if (fetched) {
    std::lock_guard lock(mutex);
    cache[key] = {now, *fetched};
  }
  return fetched;
}

}  // namespace

bool CanSearch(std::string_view store) {
  return store == "steam" || store == "gog" || store == "itch";
}

bool HasFreeNow(std::string_view store) {
  return store == "steam" || store == "gog" || store == "itch" || store == "epic";
}

Result<std::vector<StoreItem>> SearchStore(const config::Config& config, std::string_view store,
                                           const std::string& query, bool free_only) {
  if (!CanSearch(store))
    return Err(codes::kNotSearchable, std::format("{} can't be searched from Mira", store));
  const std::string key = std::format("search|{}|{}|{}", store, free_only, query);
  return Remembered(key, [&]() -> Result<std::vector<StoreItem>> {
    if (store == "steam") return SteamSearch(query, free_only);
    if (store == "itch") return ItchSearch(config, query, free_only);
    return GogCatalog("&query=like:" + Encode(query) +
                      (free_only ? "&price=between:0,0" : std::string()));
  });
}

Result<std::vector<StoreItem>> FreeNow(const config::Config&, std::string_view store) {
  if (!HasFreeNow(store))
    return Err(codes::kNoFreeList, std::format("{} lists no free games Mira can read", store));
  return Remembered(std::format("free|{}", store), [&]() -> Result<std::vector<StoreItem>> {
    if (store == "steam") return SteamFreeNow();
    if (store == "itch") return ItchFreeNow();
    if (store == "epic") return EpicFreeNow();
    return GogCatalog("&price=between:0,0&discounted=eq:true");
  });
}

}  // namespace mira::library
