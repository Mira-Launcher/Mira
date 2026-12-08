#pragma once

#include <cstdint>
#include <json.hpp>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "config/Config.h"
#include "core/Result.h"
#include "model/Types.h"
#include "system/Packages.h"

// The free games list: data/free-games.json, fetched from the repo and cached, with the copy built
// into Mira for when it can't be.
namespace mira::freegames {

struct File {
  std::string url;     // a direct download, checked against sha256 when given
  std::string sha256;  // hex
  std::int64_t size = 0;
  std::string itch;  // "author/game": itch.io's no-account download of `upload` instead of url
  std::int64_t upload = 0;
  std::string into;     // folder in the install it unpacks or is saved to
  std::string name;     // saved as, else the url's last part or itch's file name
  bool extract = true;  // archives unpack; other files are saved as they are
};

struct Package {
  std::string binary;   // on PATH, alternatives separated by spaces
  std::string library;  // or a shared library it loads ("libSDL2_image-2.0.so.0")
  std::string arch, debian, fedora, suse;
};

struct Game {
  std::string id;
  std::string title;
  std::string category;
  std::string version;  // a new version offers an update
  std::string page;
  model::Platform platform = model::Platform::Native;
  std::vector<File> files;
  std::vector<Package> packages;
  std::string exe;                   // relative to the install folder
  std::string args;                  // for exe
  std::vector<std::string> command;  // run from PATH in the install folder, through play.sh
  std::string url;                   // played online
  std::string itch_web;              // "author/game": played online in itch.io's player
  std::string cover;                 // checked by hand; name lookups can find another game's art
};

struct Manifest {
  std::string version;  // a date (YYYY-MM-DD); the newer list wins
  std::vector<std::string> categories;
  std::vector<Game> games;
};

// Parses a manifest; games it can't use are skipped.
Result<Manifest> Parse(std::string_view text);

// The newest list: the downloaded copy when it parses, else the built-in one.
std::shared_ptr<const Manifest> Current();
const Game* Find(const Manifest& manifest, std::string_view id);

// Downloads free.manifest_url over the cached copy once a day.
void Refresh(const config::Config& config);

// "free:<id>": the packages that game needs, for system::ToolsFor.
std::vector<system::Tool> Tools(std::string_view feature);
// The packages a game's install saved, as the JSON kept in its runner_config["free_packages"].
nlohmann::json PackagesJson(const Game& game);
// Makes a delisted game's saved packages known to Tools, before its launch check.
void RememberPackages(const model::Game& game);
std::string Feature(const Game& game);

}  // namespace mira::freegames
