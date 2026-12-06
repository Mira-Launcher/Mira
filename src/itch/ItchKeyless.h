#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"

// itch.io's free downloads without an account: what its game page's own Download button does.
namespace mira::itch {

struct PageRef {
  std::string author;
  std::string game;
  [[nodiscard]] std::string Url() const { return "https://" + author + ".itch.io/" + game; }
};

// "https://author.itch.io/game[/...]" or "author/game".
std::optional<PageRef> ParsePageRef(std::string_view text);

struct KeylessUpload {
  std::int64_t id = 0;
  std::string name;
  bool on_windows = false, on_linux = false, on_mac = false;
};

// A page whose game costs nothing now and isn't on sale. Lists its uploads (for name-your-own-price
// games, from the download page the Download button opens) and its itch game id.
struct FreePage {
  std::int64_t game_id = 0;
  std::string title;
  std::vector<KeylessUpload> uploads;
  std::string web_player;  // the hosted build a browser game plays in, if it is one
};
Result<FreePage> ReadFreePage(const PageRef& page);

// A short-lived link to `upload` of a free game.
Result<std::string> KeylessDownloadUrl(const PageRef& page, std::int64_t upload);

}  // namespace mira::itch
