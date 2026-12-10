#pragma once

#include <cstdint>
#include <json.hpp>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mira::model {

// Web: an HTML game, which a browser runs from Mira's local server (runner/BrowserRunner).
// Folder: no program; launching opens its install folder (a downloaded soundtrack or ebook).
enum class Platform { Unknown, Windows, Native, Web, Folder };

enum class GameStatus {
  SettingUp,  // detected and configured; its data directory is being provisioned
  Ready,
  NotSetUp,  // waits for the user; Game::setup says for what
  Missing,   // the folder disappeared, but the configuration is kept
};

// What a game that isn't set up waits for.
enum class SetupStep {
  None,
  Confirm,  // the user hasn't said its program, name and title are right
  Install,  // its program is an installer, not run yet
  Failed,   // no program was found, or setting up its runner failed; last_error says what to do
};

// Windows and web games get a data folder and a runner set up before they run (a prefix, a
// browser profile); native games run as they are.
inline bool NeedsRunnerSetup(Platform platform) {
  return platform == Platform::Windows || platform == Platform::Web;
}

std::string_view ToString(Platform platform);
std::string_view ToString(GameStatus status);
Platform PlatformFromString(std::string_view text);
std::string_view ToString(SetupStep step);
SetupStep SetupStepFromString(std::string_view text);
GameStatus GameStatusFromString(std::string_view text);

// Severity of a `notification` event (EventBus::PublishNotification), the
// frontend maps this straight onto its toast/system-notification styling.
enum class NotifyLevel { Info, Success, Warning, Error };
std::string_view ToString(NotifyLevel level);

// One executable the detector found, offered to the frontend as an
// alternative to the one it chose. Identified by rel_path, not a numeric id:
// there is no database assigning one.
struct Candidate {
  std::string rel_path;
  Platform kind = Platform::Unknown;
  double score = 0.0;
  bool chosen = false;
  bool is_installer = false;  // its name, or being an .msi, says it's a setup.exe, not the game

  bool operator==(const Candidate&) const = default;
};

// A game's id is a filesystem-safe slug derived from its name (e.g.
// "celeste"), not an opaque integer, so it reads naturally in the API, the
// CLI and log lines.
struct Game {
  std::string id;
  // Inside a library root, possibly in a folder sorting made (library::RootOf finds the root).
  std::string install_path;
  std::string name;
  GameStatus status = GameStatus::SettingUp;
  // Set while NotSetUp, and kept while Missing; GameStore clears it otherwise.
  SetupStep setup = SetupStep::None;
  bool reviewed = false;
  Platform platform = Platform::Unknown;
  // Who found this game: "scan", "steam", or "lutris". Lets a frontend warn
  // when exe_path isn't what actually launches it (true for "steam").
  std::string source = "scan";
  std::string exe_path;  // relative to install_path
  std::string args;
  std::string working_dir;  // relative to install_path; empty means the exe's directory

  // "kind:name", e.g. "proton:GE-Proton11-7"; empty until resolved.
  std::string runner_ref;

  // Opaque, owned by whatever `source` is, e.g. Legendary's app_name for
  // an "epic" game. Distinct from runner_config, which is owned by the
  // runner instead. Empty for sources that don't need one.
  std::string source_ref;

  // The game's private directory. A Wine/Proton prefix today, but core does
  // not know that: what lives inside belongs to the runner.
  std::string data_dir;

  // Where the game's installer was, once it installed the game somewhere else; a scan
  // treats that folder as this game's, not a new one. Empty otherwise.
  std::string installer_dir;

  // A link in a library folder to install_path, for a game installed inside its prefix, so tag
  // sorting shows it beside the others (library/FolderTags). Empty when it has none.
  std::string library_link;

  // The folder tag picked for this game's folder over tags.folders' order (library/FolderTags).
  // Empty to follow that order; ignored while the game doesn't have the tag.
  std::string folder_tag;

  // A newer build on its store than the one installed, by the store's name for it; empty when it's
  // up to date or the store wasn't asked (itch::FindUpdates).
  std::string store_update;

  // The links it was downloaded from (downloads::Queue), so a removed game can be downloaded again.
  // Empty for one that wasn't.
  std::vector<std::string> download_links;

  nlohmann::json runner_config = nlohmann::json::object();  // opaque, owned by the runner
  nlohmann::json overrides = nlohmann::json::object();      // dotted config keys
  nlohmann::json launch =
      nlohmann::json::object();  // other ways to start it (library/LaunchOptions)

  std::string last_error;
  std::int64_t created_at = 0;
  std::int64_t updated_at = 0;
  std::optional<std::int64_t> last_played_at;
  std::int64_t play_seconds = 0;
  std::int64_t last_session_at =
      0;  // started_at of the newest session counted in play_seconds, so none is counted twice

  std::map<std::string, std::string> env;
  std::vector<Candidate> candidates;

  // Free-form, user-assigned. No tag is special-cased in storage: "hidden"
  // is a convention the API/CLI treat specially (excluded from the default
  // GET /v1/games list; see docs/api.md), not a separate field.
  std::vector<std::string> tags;

  // The Steam appid metadata found for its exact name, from cache.db. GameStore fills it in as it
  // hands a game out and never saves it; library::Identify reads it.
  std::string steam_match;

  bool operator==(const Game&) const = default;
};

inline bool WaitsFor(const Game& game, SetupStep step) {
  return game.status == GameStatus::NotSetUp && game.setup == step;
}

// An installed runner build, e.g. GE-Proton11-7. Rediscovered at startup and
// on demand rather than persisted, so it has no stored id, so a game refers to
// one by its "kind:name" reference string.
struct RunnerBuild {
  std::string kind;  // "native", "wine", "proton", ...
  std::string name;
  std::string path{};
  std::string version{};
  // The release its own files name, e.g. "cachyos-11.0-20261005-slr". The
  // same as `name` except for a build updated in place (a distro package,
  // Steam's own Proton), which is named by its folder so references to it
  // survive updates.
  std::string release{};

  std::string Reference() const { return kind + ":" + name; }
};

struct Event {
  std::int64_t id = 0;
  std::int64_t ts = 0;
  std::string type;
  nlohmann::json payload;
};

std::int64_t NowSeconds();

nlohmann::json ToJson(const Candidate& candidate);
nlohmann::json ToJson(const Game& game);
nlohmann::json ToJson(const RunnerBuild& runner);
nlohmann::json ToJson(const Event& event);

// Inverse of ToJson(const Game&), used when loading the library. Missing or
// malformed fields fall back to their model defaults rather than failing the
// whole load, so one bad entry cannot take down the rest of the library.
Game GameFromJson(const nlohmann::json& document);

}  // namespace mira::model
