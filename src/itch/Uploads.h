#pragma once

#include <cstdint>
#include <json.hpp>
#include <optional>
#include <string>
#include <vector>

#include "config/Config.h"
#include "core/Result.h"

namespace mira::itch {

// One of a game's builds as butlerd's Fetch.GameUploads lists it (go-itchio's Upload).
struct Upload {
  std::int64_t id = 0;
  std::string storage;  // "hosted" or "build" on itch.io, "external" on another site
  std::string host;     // the other site, for an external one
  std::string type;     // "default" for a game, "html", "soundtrack", "documentation", ...
  std::string display_name;
  std::string filename;
  std::string updated_at;
  bool for_linux = false;
  bool for_windows = false;
  bool demo = false;
  nlohmann::json raw;  // as butlerd sent it, for Install.Queue
};

std::vector<Upload> ParseUploads(const nlohmann::json& uploads);

// Which build installs: one butler downloads from itch.io, else the builds on other sites, each its
// own file, in itch.io's order.
struct InstallPlan {
  std::optional<Upload> hosted;
  std::vector<Upload> external;
  bool for_linux = false;  // the chosen build is a Linux one
};

// A Linux build, then a Windows one, then an HTML game, from itch.io first; a patch, translation,
// walkthrough or soundtrack is never the game. Builds on other sites only when itch.io has none.
InstallPlan PlanInstall(const std::vector<Upload>& uploads);

// An itch.io title's ref ("1234567") as the number butlerd takes.
Result<std::int64_t> GameNumber(const std::string& ref);

// The game's plan from its builds as butlerd lists them; `fresh` asks itch.io instead of butler's
// copy.
Result<InstallPlan> PlanFor(const config::Config& config, std::int64_t game, bool fresh);

// A site as people know it: "pixeldrain.com" is "Pixeldrain", one Mira has no name for loses
// "www.".
std::string SiteName(const std::string& host);

// The account's purchase of a paid game, which itch.io wants before it hands out a paid build's
// address; nullopt for a free one.
std::optional<std::int64_t> DownloadKeyId(const config::Config& config, std::int64_t profile_id,
                                          std::int64_t game);

// The site an external build is on, as SiteName names it. A forwarding host (a URL shortener or
// lengthener) is followed to the site it leads to, which takes its link from itch.io; "" when it
// can't be, rather than the forwarding host's name.
std::string ExternalSite(const config::Config& config, const Upload& upload);

// The address itch.io sends an external build's download to, read with the account's API key.
// `download_key_id` is the account's purchase of a paid game.
Result<std::string> ExternalLink(const config::Config& config, std::int64_t upload_id,
                                 std::optional<std::int64_t> download_key_id);

}  // namespace mira::itch
