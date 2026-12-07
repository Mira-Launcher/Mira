#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "config/Config.h"
#include "core/Result.h"

namespace mira::library {

// A game on a store's shelf, owned or not.
struct StoreItem {
  std::string id;  // the store's own id: Steam appid, GOG product id, itch game id, Epic offer
  std::string title;
  std::string image_url;   // the store's art for it, any shape; empty when it gives none
  std::string store_url;   // its page, where it's bought or added to the account
  std::string claim_url;   // where a giveaway is claimed, when that isn't its page
  std::string price;       // now, as the store formats it ("$9.99"); empty when it lists none
  std::string full_price;  // before the sale; empty when there's none
  bool free = false;       // costs nothing right now
  int discount = 0;        // percent off
  std::string ends;        // when a sale or giveaway ends (ISO 8601 or the store's own form)
};

// The stores SearchStore and FreeNow know.
bool CanSearch(std::string_view store);
bool HasFreeNow(std::string_view store);

// Games matching `query` on Steam, GOG or itch.io (itch needs its sign-in). `free_only` keeps the
// ones that cost nothing.
Result<std::vector<StoreItem>> SearchStore(const config::Config& config, std::string_view store,
                                           const std::string& query, bool free_only);

// Paid games free to keep right now: Epic's giveaways and 100%-off sales on Steam, GOG and itch.io.
Result<std::vector<StoreItem>> FreeNow(const config::Config& config, std::string_view store);

}  // namespace mira::library
