#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ApiError.h"

// The plain data mirad's REST API speaks, as C++ structs.
//
// Deliberately free of Qt and of httplib: these are what the endpoints in
// client/api/ return and what every widget in the frontend reads, so they
// are the one part of the client layer the UI is allowed to depend on
// directly. See docs/api.md for the JSON each one mirrors.
namespace mira_gui {

// The runner tools mirad sets up on request (`POST /v1/runners/tools/{id}/setup`), each announced
// by its own `<id>.setup.*` events.
inline constexpr std::array<std::string_view, 4> kRunnerTools = {"umu", "winetricks", "rclone",
                                                                 "whisper"};

// A game's `art`: slot -> version of its cached image (docs/api.md).
using ArtVersions = std::map<std::string, std::string>;

// Matches mira::kApiVersion in src/core/Result.h.
inline constexpr int kExpectedApiVersion = 2;

struct HealthStatus {
  bool reachable = false;
  int api = 0;            // 0 when mirad predates the field
  std::string version{};  // the build: empty when mirad predates the fields
  std::string commit{};
  std::string detail{};
  std::vector<std::string> settings_problems{};  // what settings.toml held at start that isn't used
};

// One of a game's launch options (docs/api.md, Launch options).
struct LaunchOption {
  std::string id;
  std::string name;
  std::string mode = "play";  // "play", "alongside" or "tool"
  std::string exe;
  std::string args;
  bool native = false;
  std::optional<bool> sign_in{};  // gets the store's sign-in; unset: when it's in the game's folder

  bool operator==(const LaunchOption&) const = default;
};

// A game's `launch`: its options, the one Play starts, and whether that's the only choice offered.
struct GameLaunch {
  std::vector<LaunchOption> options;
  std::string default_id;
  bool only = false;

  bool operator==(const GameLaunch&) const = default;
};

// A game's `stream`: the computer it can be streamed from (stream.server).
struct GameStream {
  std::string server;     // empty when it can't be streamed
  bool only = false;      // it isn't installed here
  bool play = false;      // Play streams it
  bool reachable = true;  // it answered when last asked
  bool last = false;      // streamed last, so it may have been left running there

  bool operator==(const GameStream&) const = default;
};

// Mirrors the subset of the `Game` fields (docs/api.md, GET /v1/games) a
// library list needs, not the full record.
struct GameSummary {
  std::string id;
  std::string name;
  std::string status;
  std::string platform;
  std::string runner_ref;
  std::string last_error;
  std::string install_path;
  // What a "not_set_up" game waits on: "confirm", "install" or "failed" (see last_error).
  std::string setup;
  std::optional<std::int64_t> last_played_at;
  std::int64_t play_seconds = 0;
  // Free-form, user-assigned (docs/api.md). "hidden" is the one convention
  // the frontend treats specially: excluded from the library by default,
  // shown only by the Hidden filter (Ctrl+H).
  std::vector<std::string> tags;
  // Which importer owns it: "scan", "steam", "epic", "lutris", "battlenet",
  // ... ("launcher" for a store launcher's own install).
  std::string source;
  std::string source_ref;               // the launcher's id, for a launcher's own install
  std::string store_url;                // its page on the store it's from; empty when there's none
  bool owned_by_other_account = false;  // a Steam game another account here owns (family-shared)
  // The newer build its store has, by name; empty when it's up to date or its store isn't asked.
  std::string store_update;
  bool update_waiting = false;  // Steam has an update queued for it
  bool play_updates = false;    // and starting it through Steam installs that first
  bool running = false;
  std::vector<std::string> tools;  // names of its tool options open now
  // Slot ("cover", "hero", ...) -> version, only for slots with an image.
  // Unset when the record didn't say, which means nothing is known either way.
  std::optional<ArtVersions> art;
  // The library folder (as library_folders spells it) whose folders this game is sorted into by
  // tag; empty when its folder never moves. `folder_tags` are that folder's folder tags, unset
  // while it isn't sorted (docs/api.md, Folders by tag).
  std::string sort_root;
  std::optional<std::vector<std::string>> folder_tags;
  // The folder tag picked for this game over the folder tags' order; empty to follow that order.
  std::string folder_tag;
  GameLaunch launch;
  GameStream stream;

  bool operator==(const GameSummary&) const = default;
};

// The tags the frontend gives a meaning to.
namespace tags {
// Pinned to the sidebar. "favorite" because Lutris imports its favorites under it.
inline constexpr const char* kPinned = "favorite";
inline constexpr const char* kHidden = "hidden";
// A program rather than a game: kept out of Continue, with no playtime shown.
inline constexpr const char* kApp = "app";
}  // namespace tags

inline bool HasTag(const GameSummary& game, std::string_view tag) {
  return std::ranges::find(game.tags, tag) != game.tags.end();
}
inline bool IsApp(const GameSummary& game) {
  return HasTag(game, tags::kApp);
}
inline bool IsHidden(const GameSummary& game) {
  return HasTag(game, tags::kHidden);
}
inline bool IsMeaningTag(std::string_view tag) {
  return tag == tags::kPinned || tag == tags::kHidden || tag == tags::kApp;
}

// Tags compared as mirad compares folder tags with them: ignoring ASCII case.
inline bool SameTag(std::string_view a, std::string_view b) {
  return std::ranges::equal(a, b, [](char x, char y) {
    const auto lower = [](char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    };
    return lower(x) == lower(y);
  });
}

// Which of `tags` is the game's folder tag, or -1, as mirad picks it: `pick` while the game has it
// and it's one of `folder_tags`, else the first of `folder_tags` (in their order) the game has.
// The tags Mira gives a meaning to never are.
inline int FolderTagIndex(const std::vector<std::string>& tags,
                          const std::optional<std::vector<std::string>>& folder_tags,
                          std::string_view pick = {}) {
  if (!folder_tags) return -1;
  const auto index_of = [&](std::string_view tag) {
    for (size_t i = 0; i < tags.size(); ++i) {
      if (!IsMeaningTag(tags[i]) && SameTag(tags[i], tag)) return static_cast<int>(i);
    }
    return -1;
  };
  if (!pick.empty() &&
      std::ranges::any_of(*folder_tags, [&](const std::string& f) { return SameTag(f, pick); })) {
    if (const int at = index_of(pick); at >= 0) return at;
  }
  for (const std::string& folder : *folder_tags) {
    if (const int at = index_of(folder); at >= 0) return at;
  }
  return -1;
}

// A game's `tags` as `order` (the library's TagOrder) lists them; tags it doesn't list keep their
// own order after those, and the tags Mira gives a meaning to come last.
inline std::vector<std::string> InTagOrder(std::vector<std::string> tags,
                                           const std::vector<std::string>& order) {
  const auto rank = [&](const std::string& tag) {
    if (IsMeaningTag(tag)) return order.size() + 1;
    const auto at =
        std::ranges::find_if(order, [&](const std::string& o) { return SameTag(o, tag); });
    return static_cast<std::size_t>(at - order.begin());
  };
  std::ranges::stable_sort(tags, {}, rank);
  return tags;
}
// An app is opened and runs; a game is played.
inline const char* RunVerb(const GameSummary& game) {
  return IsApp(game) ? "Open" : "Play";
}
// The menu's Play, which says when Steam updates the game before it starts.
inline const char* MenuRunVerb(const GameSummary& game) {
  return game.play_updates ? (IsApp(game) ? "Update and Open" : "Update and Play") : RunVerb(game);
}
// What the Play button does: Stream when the game would run on the server.
inline const char* PlayVerb(const GameSummary& game) {
  return game.stream.play || game.stream.only ? "Stream" : RunVerb(game);
}
inline const char* RunningLabel(const GameSummary& game) {
  return IsApp(game) ? "Running" : "Playing";
}
// The tools the game opened, "Vortex and Tweaker"; empty when none is open.
inline std::string ToolNames(const GameSummary& game) {
  std::string names;
  for (size_t i = 0; i < game.tools.size(); ++i) {
    if (i > 0) names += i + 1 == game.tools.size() ? " and " : ", ";
    names += game.tools[i];
  }
  return names;
}
// "Vortex open" while the game isn't running but tools it opened are; empty otherwise.
inline std::string OpenToolsLabel(const GameSummary& game) {
  if (game.running || game.tools.empty()) return {};
  return ToolNames(game) + " open";
}
inline const char* Noun(const GameSummary& game) {
  return IsApp(game) ? "app" : "game";
}
inline bool IsPinned(const GameSummary& game) {
  return HasTag(game, tags::kPinned);
}

// Play or Stop does something: it runs, or it's ready to launch. Anything else would only get a
// 409.
inline bool CanPlayOrStop(const GameSummary& game) {
  return game.running || game.status == "ready" || game.status == "updating" ||
         game.status == "not_set_up" || game.stream.play;
}

struct GamesResult {
  bool ok = false;
  ApiError error;
  std::vector<GameSummary> games;
};

// docs/api.md's `game.state` event, trimmed to what a row's Launch/Stop
// button needs; see ParseGameState.
struct GameStateEvent {
  std::string id;
  std::string state;  // "running" | "exited" | "crashed"
  // After an exit: how long it ran, and for a crash what went wrong and what to do.
  std::int64_t played_seconds = 0;
  ApiError error;
};

// POST /v1/games/{id}/launch. The actual outcome (running, exited,
// crashed) arrives later as a `game.state` SSE event (docs/api.md), since
// launch returns as soon as the process exists, not when it finishes.
//
// `tracked` is mirad's own answer to "are game.state events coming for this
// launch" (docs/api.md), not something inferred here. It is false only for
// a Steam-sourced game under `steam.launch_mode: "steam"` *with*
// `steam.track_process` off: mirad handed it to
// `steam -applaunch <appid>` and is watching nothing. With track_process
// on (the default) mirad polls /proc for it and real game.state events do
// arrive, a few seconds later than a normal launch.
//
// A caller that assumes tracking when there is none marks the game as
// playing forever, because nothing will ever say it stopped; a caller that
// assumes none when there is marks it stopped while it runs.
struct LaunchResult {
  bool ok = false;
  ApiError error;
  bool tracked = true;
  std::string warning;  // something to tell the player, e.g. anti-cheat that won't run
};

// `game.launched`, the event mirad publishes for a Steam launch, carrying
// the same `tracked` the launch reply does. Needed as an event and not just
// a reply because the launch may have come from somewhere else entirely
// (the CLI, the other window), and then this is all a client ever sees.
struct GameLaunchedEvent {
  std::string id;
  bool tracked = false;
};

// game.installer_leftover: an install left the game away from its installer's folder.
struct InstallerLeftoverEvent {
  std::string id;
  std::string installer_dir;
  std::int64_t bytes = 0;
};

// game.programs_found: a program run in a game's prefix installed these, to offer as launch
// options.
struct ProgramsFoundEvent {
  struct Program {
    std::string name;
    std::string exe;  // as a launch option's
  };
  std::string id;
  std::string by;  // the program that was run
  std::vector<Program> programs;
};

// GET /v1/games/{id}/artwork: the cached cover image itself, as bytes.
//
// `missing` is the 404 case and is not an error: most games have no cached
// artwork, and the placeholder cover is the intended answer for them. Only
// a reachability or server failure sets `error`.
struct ArtworkResult {
  bool ok = false;
  bool missing = false;
  ApiError error;
  std::string bytes;
  std::string content_type;
};

// GET /v1/games/{id}/metadata: the store info mirad cached alongside the
// art. Only what a details panel shows; the cached JSON carries more
// (screenshots, requirements, DLC ids) than anything here reads.
// One entry from art_candidates (docs/api.md, GET .../metadata), a
// SteamGridDB result not necessarily the one currently applied. `url`/
// `thumb` are left out: they're addresses on SteamGridDB's own CDN, and the
// frontend has no HTTP client for the open internet, only mirad's socket.
// A candidate is chosen by `id` and mirad fetches it, never the frontend.
struct ArtCandidate {
  std::int64_t id = 0;
  int width = 0;
  int height = 0;
  std::string style;
  std::string source;  // "steamgriddb", "steam_cdn", "epic", "lutris"
  bool nsfw = false;   // SteamGridDB marks it adult
};

// game.artwork_thumbs_ready: which previews one POST .../artwork/thumbs batch
// left on disk. `error` only when the whole batch failed.
struct ArtThumbsEvent {
  std::string id;
  std::string slot;
  std::vector<std::int64_t> ready;
  std::vector<std::int64_t> failed;
  ApiError error;
};

// game.artwork_candidates_ready: one page of SteamGridDB's art for a slot
// (POST .../artwork/candidates). `code`/`error` when it couldn't be fetched.
struct ArtCandidatesEvent {
  std::string id;
  std::string slot;
  int page = 0;
  int total = 0;
  std::string request;  // as passed to FetchArtCandidatesAsync
  std::vector<ArtCandidate> candidates;
  // The whole list's counts, on unfiltered page 0 only: per SteamGridDB style, and adult art.
  std::optional<std::vector<std::pair<std::string, int>>> styles;
  int adult = 0;
  std::string code;
  ApiError error;
};

// GET .../artwork/thumb for each id of a batch; an id without a cached
// preview is left out.
struct ArtThumbsResult {
  std::vector<std::pair<std::int64_t, std::string>> images;  // id, bytes
};

struct GameMetadata {
  std::string source;  // "steam" | "steamgriddb"
  std::string description;
  std::string release_date;
  std::vector<std::string> developers;
  std::vector<std::string> genres;
  std::string price;
  int metacritic_score = 0;
  std::string review_summary;  // "Very Positive", from Steam's own wording
  int review_total = 0;
  int review_percent = -1;  // share of positive reviews, -1 without any
  std::string protondb_tier;
  // AreWeAntiCheatYet's "Supported".."Denied" and the anti-cheat named, when it lists the game.
  std::string anticheat_status;
  std::string anticheat_names;
  std::vector<std::string> steam_tags;  // most voted first
  std::string website;
  // Which art slots are actually cached, so a panel knows whether asking for
  // one is worth a round trip. See GET /v1/games/{id}/artwork?type=.
  std::vector<std::string> art_slots;
  // Where each recorded slot's art came from: a store, "steamgriddb", "upload" for the user's
  // own image, "none" once removed.
  std::map<std::string, std::string> art_sources;
  // Each slot's ("cover", "hero", "logo", "icon") cached candidates: the
  // store's own art and what SteamGridDB returned. A slot without any is left out.
  std::map<std::string, std::vector<ArtCandidate>> candidates;
  // The candidate each slot uses, when it came from its list; left out for
  // art that isn't a candidate, such as an uploaded image.
  std::map<std::string, std::int64_t> active_candidate_ids;

  // The wider store info that doesn't fit the sidebar; see
  // StoreInfoPage. requirements_min/rec are HTML, not plain text.
  std::string requirements_min;
  std::string requirements_rec;
  std::vector<std::int64_t> dlc_ids;
  std::vector<std::string> content_descriptors;
  int achievements_total = 0;
  std::string controller_support;        // "full", "partial" or empty (Steam store)
  std::vector<std::string> screenshots;  // full-size image URLs
  // 600x338 thumbnails in step with `screenshots`; empty in metadata cached before they were kept.
  std::vector<std::string> screenshot_thumbs;
  std::vector<std::string> trailers;  // Steam trailer streams (HLS)

  // Screenshot `i`'s thumbnail, or its full image when none was kept.
  const std::string& ScreenshotThumb(std::size_t i) const {
    return i < screenshot_thumbs.size() && !screenshot_thumbs[i].empty() ? screenshot_thumbs[i]
                                                                         : screenshots[i];
  }
};

struct GameMetadataResult {
  bool ok = false;
  bool missing = false;  // never fetched, or fetched and found nothing
  ApiError error;
  GameMetadata metadata;
};

struct GameSession {
  std::int64_t started_at = 0;
  std::int64_t ended_at = 0;
  std::int64_t duration_seconds = 0;
};

struct GameSessionsResult {
  bool ok = false;
  ApiError error;
  std::vector<GameSession> sessions;
};

// One of GET /v1/games/{id}/achievements' items, in the store's order.
struct Achievement {
  std::string key;
  std::string name;
  std::string description;
  bool hidden = false;  // its text is a spoiler until unlocked
  bool unlocked = false;
  std::int64_t unlocked_at = 0;  // unix seconds; 0 when locked or unknown
  double rarity = -1;            // percent of players; below 0 when unknown
  std::string icon;              // changes when its pictures do; empty for none
};

struct AchievementsResult {
  bool ok = false;
  ApiError error;
  bool missing = false;  // 404 no_achievements: nothing fetched for this game yet
  std::string source;
  std::int64_t fetched_at = 0;
  int total = 0;
  int unlocked = 0;
  std::vector<Achievement> items;
};

// POST /v1/games/{id}/achievements/refresh's job.
struct AchievementsRefreshResult {
  bool ok = false;
  ApiError error;
  int total = 0;
  int unlocked = 0;
};

// One of GET /v1/games/{id}/saves' locations: where the game keeps saves, filled in.
struct SaveLocation {
  std::string pattern;
  std::string path;
  std::string problem;  // "too_broad", "unknown_placeholder"; empty when it was read
  int files = 0;
  std::int64_t bytes = 0;
  bool extra = false;  // from the game's saves.extra_paths
};

// One backup of a game's saves, newest first in SavesResult.
struct SaveSnapshot {
  std::string id;
  std::int64_t taken_at = 0;  // unix seconds
  std::string reason;  // "first", "after_play", "manual", "before_restore", "before_cloud_download"
  int files = 0;
  std::int64_t bytes = 0;
  bool pinned = false;  // kept whatever saves.keep says
};

// GET /v1/games/{id}/saves' `cloud`, for a GOG or Epic game.
struct CloudSaves {
  std::string store;    // its name, "GOG", "Epic", or the user's own remote's
  bool remote = false;  // the user's own remote, not a store's cloud
  std::string device;   // whose saves the remote's newest are
  // "synced", "local_newer", "cloud_newer", "conflict", "unknown", "unsupported" or "off"
  std::string state;
  std::string reason;  // why it's unsupported
  std::string error;   // the remote's last failure's code, such as "saves_too_large"
  std::int64_t synced_at = 0;
  std::int64_t checked_at = 0;
  std::int64_t local_at = 0;  // this computer's newest save file
  std::int64_t cloud_at = 0;  // the cloud's newest upload at the last check
  int files = 0;
  std::int64_t bytes = 0;
};

// GET /v1/games/{id}/saves.
struct SavesResult {
  bool ok = false;
  ApiError error;
  bool enabled = false;
  // "kept", "ready", "no_files", "no_entry", "registry_only", "steam_cloud" or "off"
  std::string status;
  std::string entry;  // the save locations list's entry; empty when none matched
  std::string match;  // how it was found: "setting", "steam", "gog", "lutris" or "name"
  std::vector<SaveLocation> locations;
  std::vector<SaveSnapshot> snapshots;
  std::optional<ApiError> last_error;  // why the last backup after play failed
  std::optional<CloudSaves> cloud;
  std::string doing;  // "backing_up", "restoring" or "syncing" while it runs, else empty
  std::string install_folder;
  std::string prefix_folder;  // the folder holding drive_c; empty for a native game
};

// The saves jobs: a backup (`snapshot`, with `taken` false when nothing changed), a restore
// (`undo`, the backup holding what it replaced) and a cloud sync (`state`).
struct SavesJobResult {
  bool ok = false;
  ApiError error;
  std::string snapshot;
  bool taken = false;
  std::string undo;
  std::string state;
  // Each device's newest saves on the remote, when a check lists them: {id, device, at}.
  struct Leaf {
    std::string id;
    std::string device;
    std::int64_t at = 0;
  };
  std::vector<Leaf> leaves;
};

// A request whose reply says only whether it worked.
struct ActionResult {
  bool ok = false;
  ApiError error;
};

// POST /v1/games/{id}/metadata/refresh: 202, so this says only that the
// fetch was accepted. The outcome arrives as game.metadata_ready or
// game.metadata_failed on the event stream (docs/api.md).
using MetadataRefreshResult = ActionResult;

// POST /v1/games/metadata/refresh and .../refresh-missing, jobs that finish
// once every game's fetch has.
struct MetadataBatchResult {
  bool ok = false;
  ApiError error;
  int refreshed = 0;
  int failed = 0;
};

// A game.metadata_ready / game.metadata_failed payload, trimmed to what the
// UI acts on.
struct MetadataEvent {
  std::string id;
  // Both only on .metadata_failed. Branch on `code`, never on `error`:
  // `error` is a sentence written for a human to read.
  std::string code;
  ApiError error;
  std::optional<ArtVersions> art;  // the game's art after the fetch
};

// game.artwork_selected / .artwork_select_failed: the outcome of
// POST /v1/games/{id}/artwork?type=, which itself only returns 202.
struct ArtworkSelectEvent {
  std::string id;
  std::string slot;
  ApiError error;                  // .artwork_select_failed only
  std::optional<ArtVersions> art;  // .artwork_selected only
};

// POST /v1/games/{id}/artwork?type=: 202, so this is only "accepted", not
// "done". The outcome is ArtworkSelectEvent on the event stream.
using ArtworkSelectResult = ActionResult;

// A `notification` event: mirad's own decision that this is worth telling
// the user about; the UI just renders it (see events::ParseNotification
// and mira_gui::notify::Warn/Notice).
struct NotificationEvent {
  std::string level;  // "info" | "success" | "warning" | "error"
  std::string message;
  bool persistent = false;  // stays until dismissed, whatever its level
  bool quiet = false;       // listed in Activity, never popped up
  std::string id;           // the game it's about; empty for none
  ApiError error;           // the failure behind it, with its hint and fix; empty for none
};

using StopResult = ActionResult;

struct ScanResult {
  bool ok = false;
  ApiError error;
  int added = 0;
  int missing = 0;
  int restored = 0;
};

// The full record GET /v1/games/{id} returns (docs/api.md), everything a
// detail/edit view needs, beyond GameSummary's list-row subset.
struct GameDetail {
  struct Candidate {
    std::string rel_path;
    std::string kind;
    double score = 0.0;
    bool chosen = false;
    bool is_installer = false;  // its name says this is a setup.exe, not the game
  };

  std::string id;
  std::string name;
  std::string status;
  std::string platform;
  // "scan", "steam", "lutris", or "desktop-entry", which source owns this
  // game's own fields on a rescan/re-import. GameEditForm uses it to warn
  // when exe_path isn't actually what launches the game.
  std::string source;
  std::string install_path;
  std::string exe_path;
  std::string args;
  std::string working_dir;
  std::string runner_ref;
  std::string data_dir;
  std::string last_error;
  std::string setup;  // as GameSummary's
  std::optional<std::int64_t> last_played_at;
  std::int64_t play_seconds = 0;
  // `runner_config`/`env` as JSON object text; GameEditForm edits them as rows
  // and sends only the keys that changed.
  std::string runner_config_json;
  std::string env_json;
  // What an empty runner_ref runs with ("proton:auto"), from GET /v1/games/{id} only.
  std::string default_runner;
  // Who tracks its files when its store or launcher does, so they can't be pointed elsewhere.
  std::string files_kept_by;
  // Which game it is (library::Identify), from GET /v1/games/{id} only; see docs/api.md.
  struct Identity {
    std::string store;
    std::string store_id;
    std::string steam_appid;
    std::string steam_from;
    std::string umu_id;
    std::string title;
  } identity;
  // Whether its Proton build has its protonfix; when not, an installed one that does
  // ("proton:...").
  bool protonfix_known = false;
  bool protonfix_applies = false;
  std::string protonfix_fixed_in;
  std::string proton_log;  // the newest Proton log, with launch.proton_log on
  std::vector<Candidate> candidates;
  std::vector<std::string> tags;
  std::string sort_root;  // as GameSummary's
  std::optional<std::vector<std::string>> folder_tags;
  std::string folder_tag;
  GameLaunch launch;
};

struct GameDetailResult {
  bool ok = false;
  ApiError error;
  GameDetail game;
};

// A subset of PATCH /v1/games/{id}'s body (docs/api.md): only the fields
// present are sent, matching the endpoint's own "any subset" contract.
struct GamePatch {
  std::optional<std::string> name;
  std::optional<std::string> exe_path;
  std::optional<std::string> args;
  std::optional<std::string> working_dir;
  std::optional<std::string> runner_ref;
  std::optional<std::string> data_dir;
  // Points the game at where its files are now, moving nothing.
  std::optional<std::string> install_path;
  // Raw JSON text (must parse to an object); see GameDetail's comment.
  std::optional<std::string> runner_config_json;
  std::optional<std::string> env_json;
  // Replaces the whole set (docs/api.md); there's no per-entry merge for a
  // plain list the way env's null-removes-a-key convention gives it one.
  std::optional<std::vector<std::string>> tags;
  // Only the keys that differ from `launch_from` go, when it is set: options as a whole list.
  std::optional<GameLaunch> launch;
  std::optional<GameLaunch> launch_from;
  // With a Windows game turned native: its saves are backed up from its prefix, then it's deleted.
  bool drop_prefix = false;
};

using PatchGameResult = ActionResult;

// One GET /v1/config/schema entry (docs/api.md): every backend setting
// declared exactly once in src/config/Schema.cpp, which is what lets a
// settings screen exist with zero hardcoded knowledge of what settings
// there are. `type` is one of the human strings config::ToString(Type)
// produces: "a boolean" | "an integer" | "a number" | "a string" |
// "an array of strings" | "an object". Entries arrive in display order.
struct ConfigSchemaEntry {
  std::string key;
  std::string label;  // display name; the key is only what's stored
  std::string type;
  std::string doc;
  std::string game_doc;  // help for a game's own settings; empty means `doc`
  std::string default_display;

  // What the daemon will accept, when that has a shape worth rendering
  // (docs/api.md). Both are absent unless they apply, so a non-empty
  // `one_of` means "this is an enum, offer exactly these" and a set
  // `minimum` means "this is bounded, clamp the spin box to it". Without
  // them every setting is a free-text box and the rules only surface as a
  // rejection after saving.
  std::vector<std::string> one_of;
  // For an array whose items are each picked once from these.
  struct Choice {
    std::string value;
    std::string label;
    std::string doc;
    std::string pair;         // the choice in `paired_key` that undoes or goes with this one
    bool needs_pair = false;  // only offered while `pair` is picked in `paired_key`
  };
  std::vector<Choice> choices;
  std::vector<std::string> option_labels;  // what to call each of one_of; may be empty
  std::optional<double> minimum;
  std::optional<double> maximum;
  std::string unit;               // what a number counts ("s", "MB"), shown beside it
  std::string zero_text;          // shown for 0, when 0 means something other than none
  std::string warning;            // asked before a change away from the default takes
  std::string item;               // settings of a group that belong to one thing (an emulator)
  std::string item_label;         // that thing's name, the row they show under
  std::string category;           // UI grouping; always present
  int group = 0;                  // settings sharing this number within a category form one card
  std::string group_label;        // that card's title
  bool group_window = false;      // one row that opens the group in a window
  bool group_resettable = false;  // the card offers one reset to its defaults
  std::string source;             // e.g. "steam" when the setting belongs to one source; else empty
  std::string path;               // "folder" or "file" when the value is a path on this computer
  bool per_game = false;          // overridable per game (scope "per_game" or "game_only")
  bool game_only = false;         // only exists per game; not listed in the global settings
  bool is_secret = false;         // mask this value's field
  bool is_runner_ref = false;     // offer a runner picker (GET /v1/runners) instead of free text
  // What the picker lists, with "auto" only when it's the default; empty: all and "auto".
  std::vector<std::string> runner_kinds;
  std::string link;        // web page where the user gets the value; empty if none
  std::string keywords;    // extra search terms, space-separated
  std::string shown_in;    // shown inside that setting's row instead of a row of its own
  std::string paired_key;  // the setting whose choices pair with these
  // The setting this one only matters with: greyed out, or folded away with `fold`, while `key`
  // doesn't show `value` (unset: while it's off, empty or 0). An empty key depends on nothing.
  struct DependsOn {
    std::string key;
    std::optional<std::string> value;  // as an editor shows it
    bool fold = false;
  } depends_on;
};

struct ConfigSchemaResult {
  bool ok = false;
  ApiError error;
  std::vector<ConfigSchemaEntry> entries;
};

struct ConfigResult {
  bool ok = false;
  ApiError error;
  // Every leaf of GET /v1/config's document, flattened to dotted keys
  // matching Schema entries' own `key` (e.g. "scan.delay_s"), each
  // stringified for display/editing: a bool as "true"/"false", a number in
  // its natural text form, an array as JSON (mapping::ParseListText). The opaque
  // `frontend` table (docs/backend.md) is excluded because it isn't part of
  // the schema this screen renders. A secret that's set reads as kSecretSaved.
  std::map<std::string, std::string> values;
};

// A secret mirad holds but doesn't send (secrets_set). Never sent back: an editor showing it
// is unchanged, and typing replaces it.
inline constexpr char kSecretSaved[] = "\x1f(saved)";

// One edit to send in a PATCH /v1/config body. `type` is the schema type
// string (ConfigSchemaEntry::type), so the string typed into the UI can be
// converted back to the right JSON kind before sending.
struct ConfigEdit {
  std::string key;
  std::string type;
  std::string value;
};

using PatchConfigResult = ActionResult;

// One entry from GET /v1/runners (docs/api.md): an installed build of one
// runner kind, discovered fresh on every call. `reference` is what a game's
// `runner_ref` field and the `default_runner.*` settings both use, the
// only string that actually round-trips, `name`/`version` are just for
// display.
struct RunnerInfo {
  std::string kind;
  std::string name;
  std::string version;
  std::string reference;
  std::string path;
  std::string label;       // readable name
  std::string source;      // the download source it came from, if known
  bool removable = false;  // false for distro, Steam and system builds
};

// A runner as a picker lists it: its readable name, and its kind where that doesn't say it.
inline std::string RunnerChoiceLabel(const RunnerInfo& runner) {
  const std::string& name = runner.label.empty() ? runner.name : runner.label;
  const auto lower = [](std::string text) {
    std::ranges::transform(text, text.begin(), [](unsigned char c) { return std::tolower(c); });
    return text;
  };
  if (runner.kind.empty() || runner.kind == "native" || lower(name).contains(lower(runner.kind)))
    return name;
  return name + " (" + runner.kind + ")";
}

struct RunnersResult {
  bool ok = false;
  ApiError error;
  std::vector<RunnerInfo> runners;
};

// One key from GET /v1/games/{id}/config (docs/api.md): every schema key
// resolved through default -> settings.toml -> this game's overrides,
// tagged with which layer supplied it. Only entries with `overridable: true`
// (config::Resolver::IsOverridable) make sense to show as editable, since some
// settings describe the daemon rather than a game (e.g. `other_folders`)
// and are excluded there for exactly that reason.
struct GameConfigEntry {
  std::string key;
  std::string value_display;  // stringified like ConfigResult::values
  std::string layer;          // "default" | "config" | "game"
  bool overridable = false;
  bool applies = true;  // the game can use it at all (a Steam setting for a Steam game)
};

struct GameConfigResult {
  bool ok = false;
  ApiError error;
  std::vector<GameConfigEntry> entries;
};

// One edit to send in a PATCH /v1/games/{id}/config body. `clear` sends a
// JSON null for `key`, removing this game's override and falling back to
// the next layer down, the per-game equivalent of ConfigEdit, which has no
// such concept since a global setting has no further layer to fall back to.
struct GameConfigEdit {
  std::string key;
  std::string type;
  std::string value;
  bool clear = false;
};

using PatchGameConfigResult = ActionResult;

// PATCH /v1/games: one request for many games.
struct GamesPatch {
  std::vector<std::string> ids;
  std::vector<std::string> add_tags;
  std::vector<std::string> remove_tags;
  // Each game's folder from now on (added if missing), whatever the folder tags' order says; ""
  // goes back to that order.
  std::optional<std::string> folder_tag;
  std::vector<GameConfigEdit> config;
};

// One of the library's tags (GET /v1/tags): the games that have it, whether it's a folder tag, and
// the games Steam gives it.
struct TagSummary {
  std::string name;
  std::vector<std::string> ids;
  bool folder = false;
  std::vector<std::string> steam_ids;
};

// A Steam tag on the library's games that isn't one of its tags yet.
struct SteamTagSuggestion {
  std::string name;
  std::vector<std::string> ids;
};

struct TagsResult {
  bool ok = false;
  ApiError error;
  std::vector<TagSummary> tags;
  std::vector<SteamTagSuggestion> steam;
  int steam_missing = 0;  // games whose Steam tags were never fetched
};

struct SteamTagsFetchResult {
  bool ok = false;
  ApiError error;
  int fetched = 0;
};

// A game that would move if the folder tags or sorted folders changed (POST /v1/tags/preview).
struct FolderTagsMove {
  std::string id;
  std::string name;
  std::string to;
};

struct FolderTagsPreviewResult {
  bool ok = false;
  ApiError error;
  std::vector<FolderTagsMove> moving;
};

// A folder that could be any of several games moved by hand (GET /v1/library/unclear).
struct UnclearMove {
  std::string folder;
  std::vector<std::pair<std::string, std::string>> games;  // id, name
};

struct UnclearMovesResult {
  bool ok = false;
  ApiError error;
  std::vector<UnclearMove> moves;
};

// Something dropped into a Mira folder that Mira couldn't sort (GET /v1/library/drops).
struct UnclearDrop {
  std::string path;
  std::string name;
  std::string reason;
  std::vector<std::pair<std::string, std::string>> choices;  // id, label
};

struct UnclearDropsResult {
  bool ok = false;
  ApiError error;
  std::vector<UnclearDrop> drops;
};

struct SettleMoveResult {
  bool ok = false;
  ApiError error;
  GameSummary game;
};

struct PatchGamesResult {
  bool ok = false;
  ApiError error;
  std::vector<GameSummary> games;  // only the ones that changed
};

// One release from GET /v1/runners/catalog (docs/api.md): a runner build
// that is *available to install*, as opposed to RunnerInfo, which is one
// already installed. `tag` is what POST /v1/runners/download takes.
struct RunnerRelease {
  std::string tag;
  std::string name;    // what download events call it
  std::string label;   // readable name
  std::string source;  // GET /v1/runners/sources id
  bool installed = false;
  std::string asset_name;
  std::int64_t size_bytes = 0;
  std::string published_at;
  bool has_checksum = false;
};

struct RunnerCatalogResult {
  bool ok = false;
  ApiError error;
  std::vector<RunnerRelease> releases;
};

// GET /v1/runners/sources: where builds of a kind download from.
struct RunnerSourceInfo {
  std::string id;
  std::string label;
};

struct RunnerSourcesResult {
  bool ok = false;
  ApiError error;
  std::vector<RunnerSourceInfo> sources;
};

// GET /v1/runners/updates: an installed build with a newer release.
struct RunnerUpdate {
  std::string reference;
  std::string source;
  std::string tag;
  std::string name;  // the newer release's
  std::string label;
};

struct RunnerUpdatesResult {
  bool ok = false;
  ApiError error;
  std::vector<RunnerUpdate> updates;
};

// GET /v1/updates: something Mira downloaded that has a newer release.
struct UpdateInfo {
  std::string kind;     // "mira", "emulator", "mod_manager", "tool" or "runner"
  std::string id = {};  // the source's id for an emulator or a store's tool
  std::string name = {};
  std::string installed = {};
  std::string latest = {};
  std::string url = {};      // Mira's release page
  std::string newest = {};   // Mira's newest release, when `latest` is a step on the way to it
  std::string install = {};  // how Mira updates: "appimage", "deb", "rpm", "manual" or "none"
  std::string release = {};  // a runner's new release, as its download is named
  std::string error = {};    // its check failed
};

struct UpdatesResult {
  bool ok = false;
  ApiError error;
  std::vector<UpdateInfo> updates;
};

// POST /v1/updates/mira.
struct MiraUpdateResult {
  bool ok = false;
  ApiError error;
  std::vector<std::string> install;  // what installs the package as root; empty for an AppImage
};

// GET /v1/runners/tools: umu-launcher and winetricks.
struct RunnerTool {
  std::string id;
  std::string label;
  std::string doc;
  std::string path;
  bool installed = false;
};

// GET /v1/runners/{reference}/games: a game set to the build, and whether the user picked it.
struct RunnerGame {
  std::string id;
  std::string name;
  bool picked_by_user = false;
};

struct RunnerGamesResult {
  bool ok = false;
  ApiError error;
  std::vector<RunnerGame> games;
};

struct RunnerToolsResult {
  bool ok = false;
  ApiError error;
  std::vector<RunnerTool> tools;
};

// GET /v1/runners/{kind}/schema: one key a runner's runner_config takes.
struct RunnerOption {
  std::string key;
  std::string label;
  std::string doc;
};

struct RunnerSchemaResult {
  bool ok = false;
  ApiError error;
  std::vector<RunnerOption> options;
};

// POST /v1/runners/download returns 202 immediately and reports progress on
// the event stream, so "ok" here only means the download started.
using RunnerDownloadResult = ActionResult;

// A `runners.download.started` / `.finished` / `.failed` payload.
struct RunnerDownloadEvent {
  std::string kind;
  std::string tag;
  std::string name;
  std::string label;
  std::string source;
  std::string replaced;  // on "finished" after an update: the "kind:name" it replaced
  std::string state;     // "started" | "progress" | "finished" | "failed"
  double progress = -1;  // 0..1, only on "progress"
  ApiError error;        // only on "failed"
};

// POST /v1/steam/scan.
struct SteamScanResult {
  bool ok = false;
  ApiError error;
  int added = 0;
  int updated = 0;
};

// GET /v1/lutris or /v1/heroic: whether that launcher is on this computer.
struct ImporterStatusResult {
  bool ok = false;
  ApiError error;
  bool found = false;
};

// POST /v1/lutris/import.
struct LutrisImportResult {
  bool ok = false;
  ApiError error;
  int added = 0;
  int updated = 0;
  int other_runner = 0;  // left to a runner Mira doesn't drive (steam, dosbox, ...)
  int incomplete = 0;    // wine/linux games whose config can't be imported as-is
};

// POST /v1/heroic/import.
struct HeroicImportResult {
  bool ok = false;
  ApiError error;
  int added = 0;
  int updated = 0;
  int unsupported = 0;  // macOS and browser games
  int incomplete = 0;   // no program, or a Windows game without a prefix yet
};

// POST /v1/games/{id}/run: an arbitrary executable inside this game's own
// prefix, tracked like a normal launch.
using RunInPrefixResult = ActionResult;

// The user's answers on a setup card; what's unset keeps what mirad picked.
struct SetupChoices {
  std::optional<std::string> name{};
  std::optional<std::string> exe_path{};  // in the game's folder, or absolute
  std::optional<bool> installer{};        // exe_path installs the game rather than starting it
  std::optional<bool> app{};
  std::optional<std::int64_t> steam_appid{};  // 0: it isn't on Steam
};

// GET /v1/metadata/search: titles on Steam.
struct TitleMatch {
  std::int64_t appid = 0;
  std::string name;
};

struct TitleMatchesResult {
  bool ok = false;
  ApiError error;
  std::vector<TitleMatch> matches;
};

// An archive in a library or Mira folder, waiting to be extracted.
struct FoundArchive {
  std::string path;
  std::string name;
  std::int64_t bytes = 0;  // of all its volumes
  int volumes = 1;
  std::string taken_by;  // the app extracting it now; empty when it waits for the user
};

struct FoundArchivesResult {
  bool ok = false;
  ApiError error;
  std::vector<FoundArchive> archives;
};

// POST /v1/library/archives/inspect.
struct ArchiveContentsResult {
  struct Program {
    std::string path;
    std::int64_t bytes = 0;
    bool installer = false;
  };

  bool ok = false;
  ApiError error;
  FoundArchive archive;
  bool password_needed = false;
  std::string suggested_name;
  std::vector<Program> programs;  // best first
  std::int64_t unpacked_bytes = 0;
  std::int64_t free_bytes = -1;  // on its disk; -1 when unknown
};

// The frontend's own preferences, which live in frontend.toml, the sibling
// file the backend stores verbatim and never interprets
// (docs/backend.md), reachable as the opaque `frontend` key of
// GET/PATCH /v1/config.
//
// Deliberately not settings.toml: every key there has to be declared in
// src/config/Schema.cpp and means something to the daemon, whereas none of
// this does.
//
// Every field is optional because the file is allowed to be absent, partial
// or hand-edited: an unset field means "use the built-in default", not
// zero.
// Whether Mira keeps an autostart entry, and whether it opens its window when started at login,
// while FrontendPrefs::start_on_login and login_opens_window are unset.
inline constexpr bool kStartOnLogin = true;
inline constexpr bool kLoginOpensWindow = true;

struct FrontendPrefs {
  // The unmaximized size, so un-maximizing after a restart has a size to go back to.
  std::optional<int> window_width;
  std::optional<int> window_height;
  std::optional<bool> window_maximized;
  std::optional<int> tile_width;              // the library grid's
  std::optional<std::string> library_filter;  // a filter key
  std::optional<int> sidebar_width;
  std::optional<std::string> sort_by;  // "name" | "last_played" | "playtime" | "status"
  std::optional<bool> sort_descending;
  std::optional<std::string> not_installed_sort;  // "store" | "name" | "reviews" | "protondb"
  // The game card's Achievements page: "game" | "unlocked" | "rarest" | "common".
  std::optional<std::string> achievements_order;
  // A theme name (ui/Theme.h), or "auto" (the default) to follow the
  // desktop's own light/dark preference.
  std::optional<std::string> theme;
  // On (default): dragging across the grid rubber-band selects tiles.
  std::optional<bool> drag_select;
  // On (default): double-clicking a game in a grid plays it, or stops it while it runs.
  std::optional<bool> double_click_play;
  // Off (default): installing or removing a system package asks for the password; on shows the
  // command instead.
  std::optional<bool> copy_commands;
  // Off (default): tiles tuck between rows on zoom, scrolls glide, switches and fades move; on,
  // tiles jump and the rest lands at once.
  std::optional<bool> reduce_animations;
  // Shape adjustments layered over whatever the theme sets, in pixels; see
  // theme::Overrides. Unset means "leave it to the theme".
  std::optional<int> tile_spacing;
  std::optional<int> grid_margin;
  std::optional<int> tile_radius;
  std::optional<int> panel_radius;
  std::optional<int> control_radius;
  // Text size in points; unset or 0 follows the desktop's.
  std::optional<int> text_size;
  // Overridden keyboard shortcuts, id (ui/KeyBindings.h) -> a
  // QKeySequence::toString(PortableText) string. An id absent here just
  // means "whatever that action's own default is" -- see keybindings::All().
  std::optional<std::map<std::string, std::string>> shortcut_overrides;
  // Ids whose override went back to the default, deleted from the file on save: the map above is
  // merged into it, so leaving one out keeps it.
  std::vector<std::string> cleared_shortcuts;
  // What Ctrl+1 to Ctrl+9 open (app/PageShortcuts.h), one per digit: "" for the default.
  std::optional<std::vector<std::string>> page_shortcuts;
  // How many recently played games the sidebar lists besides running ones
  // (0, the default, hides them), and whether source rows show a game count.
  std::optional<int> sidebar_recent_count;
  std::optional<bool> sidebar_source_counts;
  // Source rows show a few of the source's covers, not a colored dot.
  std::optional<bool> sidebar_source_covers;
  // How PINNED and RECENTLY PLAYED draw their games: "covers" (the default),
  // "hero" or "shelf" (see ui/SidebarGames), and whether recent rows say
  // when each was played.
  std::optional<std::string> sidebar_pinned_style;
  std::optional<std::string> sidebar_recent_style;
  std::optional<bool> sidebar_recent_when;
  // The library's filter tabs, and the "Continue playing" cards above the
  // grid (running and recently played games) with how many it shows.
  std::optional<bool> library_filter_tabs;
  std::optional<bool> library_continue_row;
  std::optional<int> library_continue_count;
  std::optional<bool> library_continue_apps;  // apps in the Continue row; off by default
  // Where the library lists apps: "all" (under All and Apps, the default), "tab" (only under
  // Apps) or "search" (only on their source's page and in a search).
  std::optional<std::string> library_apps_shown;
  // What a tile draws over its cover besides the title.
  std::optional<bool> tile_status;
  std::optional<bool> tile_source_mark;  // the source's name on the status line
  // Big screen: button labels ("auto", "xbox", "ps", "nin"), text 15% larger, and whether Mira
  // opens in big screen. `start_on_login` keeps an autostart entry for Mira.
  std::optional<std::string> big_screen_buttons;
  std::optional<bool> big_screen_large_text;
  std::optional<bool> big_screen_at_start;
  std::optional<bool> start_on_login;      // kStartOnLogin when unset
  std::optional<bool> login_opens_window;  // kLoginOpensWindow when unset
  // Closing the main window hides it to the tray (default), or quits Mira when false.
  std::optional<bool> close_to_tray;
  // Big screen navigation sounds and controller vibration, both on by default.
  std::optional<bool> big_screen_sounds;
  // Vibration: "off", "light" (default) or "strong".
  std::optional<std::string> big_screen_rumble;
  // Controller: B selects and A goes back; stick sensitivity and how fast a held direction
  // repeats, each "low"/"slow", "medium"/"normal" (default) or "high"/"fast".
  std::optional<bool> big_screen_swap_confirm;
  std::optional<std::string> big_screen_stick;
  std::optional<std::string> big_screen_repeat;
  // Trailers behind the hero (default on), minutes idle on Home before suspending (0 never),
  // and the last few searches.
  std::optional<bool> big_screen_trailers;
  // Trailers: how long focus rests before one starts (ms, default 3000), how much of its opening is
  // skipped (ms, default 3000), only trailers 720p or better (default off), and sound (default off)
  // at a volume in percent (default 50).
  std::optional<int> big_screen_trailer_delay_ms;
  std::optional<int> big_screen_trailer_skip_ms;
  std::optional<bool> big_screen_trailer_hd_only;
  std::optional<bool> big_screen_trailer_sound;
  std::optional<int> big_screen_trailer_volume;
  std::optional<int> big_screen_idle_suspend;
  // Whether a game started from big screen in a window is made full screen; on by default.
  std::optional<bool> big_screen_fullscreen_games;
  std::optional<std::vector<std::string>> big_screen_recent_searches;
  // Whether big screen lists applications (games tagged app, Microsoft 365); off by default.
  std::optional<bool> big_screen_show_apps;
  // Set once first launch has opened Set up Mira, so it opens on its own only once.
  std::optional<bool> onboarded;
  // Each source page's tile width, by source id; tile_width is the library's.
  // Synced: every page uses tile_width.
  std::optional<std::map<std::string, int>> source_tile_widths;
  // The tag picker's ("tags") and hidden mode's ("hidden") tile widths; unset ones follow
  // tile_width.
  std::optional<std::map<std::string, int>> page_tile_widths;
  std::optional<bool> tile_size_synced;
  // The library's zoom snaps to sizes whose rows fill its height, not whose tiles fill a row.
  std::optional<bool> zoom_by_rows;
  // Keys to delete from frontend.toml on save (sent as null), so they read
  // as unset again, e.g. a shape override going back to the theme's.
  std::vector<std::string> clear;
};

struct FrontendPrefsResult {
  bool ok = false;
  ApiError error;
  FrontendPrefs prefs;
  // The table minus the window's layout keys, to tell a config.changed that changes a setting
  // from an echo of a layout save.
  std::string fingerprint;
};

// GET /v1/games/{id}/installer[?path=].
struct InstallerInfoResult {
  bool ok = false;
  ApiError error;
  std::string path;
  std::int64_t size_bytes = 0;
  std::int64_t estimated_install_bytes = -1;  // a guess from Steam's requirements; -1 without one
  std::string format;                         // "inno" | "nsis" | "msi" | "unknown"
  bool silent = false;                        // Mira knows how to run it without its window
  // Library roots whose disk can hold the prefix when the game's folder is outside them (a disc);
  // the first is mirad's default.
  struct Target {
    std::string path;
    std::int64_t free_bytes = 0;
  };
  std::vector<Target> targets;
};

// GET /v1/games/{id}/install/progress.
struct InstallProgressResult {
  bool ok = false;
  ApiError error;
  std::string state;       // "idle" | "queued" | "running" | "finished" | "failed"
  std::int64_t done = 0;   // bytes written
  std::int64_t total = 0;  // a guess at the installed size, from Steam's requirements; 0 without
};

// A `game.install.started` / `.finished` / `.failed` payload.
struct InstallEvent {
  std::string id;
  std::string state;
  ApiError error;  // only on "failed"
};

// POST /v1/games/{id}/relocate, /v1/games/{id}/install, and the like:
// success only means mirad accepted or finished it.
using GameActionResult = ActionResult;

// GET /v1/games/{id}/metadata/matches: SteamGridDB games whose art could
// be this one's, best first.
struct GriddbMatch {
  std::int64_t id = 0;
  std::string name;
  int year = 0;  // 0 when SteamGridDB has no release date
};

struct GriddbMatchesResult {
  bool ok = false;
  ApiError error;
  std::string query;
  std::int64_t chosen = 0;  // 0: the top match, nothing chosen
  std::vector<GriddbMatch> matches;
};

// POST /v1/library/relocate.
// One game's failure inside a batch reply.
struct GameFailure {
  std::string id;
  ApiError error;
};

struct RelocateLibraryResult {
  bool ok = false;
  ApiError error;
  int moved = 0;
  int failed = 0;
  int skipped = 0;
  std::vector<GameFailure> errors;
};

// POST /v1/library/import/classify: kind is "game", "app" or "unknown".
struct ImportGuessResult {
  bool ok = false;
  ApiError error;
  std::string kind;
  std::string name;
  std::string reason;
  // What could start it, best first: relative to a folder, or the file's own name.
  struct Program {
    std::string path;
    std::string platform;  // "windows" | "native" | "web"
    bool installer = false;
  };
  std::vector<Program> programs;
  bool installer = false;  // the first program is an installer
};

// POST /v1/library/import: path is where the dropped item now lives.
struct ImportPathResult {
  bool ok = false;
  ApiError error;
  std::string path;
};

// POST /v1/games/delete.
struct DeleteGamesResult {
  bool ok = false;
  ApiError error;
  std::vector<std::string> removed;
  std::vector<GameFailure> failed;
};

// One game's entry from POST /v1/games/removal: what removing it can delete.
struct RemovalPlan {
  std::string id;
  std::string name;
  std::string kind;  // "steam", "store", "folder", "outside" or "external"
  std::string tool;  // who deletes a store game's files ("Legendary"); "" for Mira
  std::string files;
  std::string files_in_prefix;  // "C:\Games\X" when it's installed inside its prefix
  bool folder_is_prefix = false;
  std::string prefix;  // "" when there's none Mira made
  std::string prefix_shared_with;
  std::string saves;  // its save backups' folder; "" when it has none
};

// Whether removing it deletes its files: in Mira's folders or a store's. Files "outside" them go
// only when asked; another app's never do.
inline bool DeletesFiles(const RemovalPlan& plan) {
  return plan.kind != "external" && plan.kind != "outside";
}

// Whether deleting its files deletes a prefix of its own too: one Mira made, used by no other
// game, and not the game's own folder.
inline bool HasPrefixToDelete(const RemovalPlan& plan) {
  return !plan.prefix.empty() && plan.prefix_shared_with.empty() && !plan.folder_is_prefix;
}

// A removed game whose record Mira keeps (GET /v1/removed-games).
struct RemovedGame {
  std::string id;
  std::string name;
  std::string source;  // as a game's: "scan", "manual", "epic"
  std::vector<std::string> tags;
  std::int64_t removed_at = 0;
  std::int64_t play_seconds = 0;
  std::optional<std::int64_t> last_played_at;
  std::string install_path;  // "" unless its files are still there to add back
  std::string exe_path;
  std::uint64_t prefix_bytes = 0;           // its kept prefix, 0 when none
  std::uint64_t saves_bytes = 0;            // its save backups
  std::vector<std::string> download_links;  // where it was downloaded from, to download again
};

// Its files are gone, but Mira can download it again from the links it came from.
inline bool CanDownloadAgain(const RemovedGame& game) {
  return game.install_path.empty() && !game.download_links.empty();
}

// It kept a prefix or save backups, which forgetting it deletes.
inline bool KeptData(const RemovedGame& game) {
  return game.prefix_bytes > 0 || game.saves_bytes > 0;
}

struct RemovedGamesResult {
  bool ok = false;
  ApiError error;
  std::vector<RemovedGame> games;
};

struct ForgetRemovedGamesResult {
  bool ok = false;
  ApiError error;
  std::vector<std::string> forgotten;
  std::vector<GameFailure> failed;
};

struct RemovalPlansResult {
  bool ok = false;
  ApiError error;
  std::vector<RemovalPlan> plans;
};

// POST /v1/games/removal/sizes, by id.
// One game's entry from POST /v1/games/relocation: what moving it into Mira's folders does.
struct RelocationPlan {
  struct Part {
    std::string action;  // "move" | "follow" | "stay" | "in_place" | "none"
    std::string from;
    std::string to;
    std::string reason;   // why it stays
    bool copies = false;  // moved to another disk: copied, then removed
  };
  std::string id;
  std::string name;
  bool ok = true;  // false: the move would be refused, for `error`
  ApiError error;
  Part files;
  Part prefix;
};

struct RelocationPlansResult {
  bool ok = false;
  ApiError error;
  std::vector<RelocationPlan> plans;
};

struct RemovalSize {
  std::uint64_t files = 0;
  std::uint64_t prefix = 0;
  std::uint64_t saves = 0;  // its save backups
};

struct RemovalSizesResult {
  bool ok = false;
  ApiError error;
  std::map<std::string, RemovalSize> sizes;
};

// GET /v1/logs/<channel>. `next` is the cursor for the following read; `active` is whether the task
// is still going.
struct LogResult {
  bool ok = false;
  ApiError error;
  std::vector<std::string> lines;
  std::uint64_t next = 0;
  bool active = false;
  std::string live;  // a line still being redrawn (a progress bar); not in `lines` until it ends
};

// GET /v1/gamemode/status: is Feral GameMode's daemon installed/reachable.
// Purely informational; `launch.gamemode` (a plain config key) is the toggle.
// GET /v1/system/packages: what a feature needs that isn't installed, and the command that installs
// it.
struct SystemPackagesResult {
  bool ok = false;
  ApiError error;
  std::string distro;
  std::string family;  // "arch", "debian", "fedora", "suse", "ostree", "steamos", "unknown"
  std::vector<std::string> missing;      // package names
  std::vector<std::string> purposes;     // what each of `missing` is for
  std::vector<std::string> unavailable;  // purposes of tools with no package on this distro
  std::vector<std::string>
      install;           // argv to run as root, ending with `missing`; empty when Mira can't
  bool restart = false;  // layered with rpm-ostree: only after a restart
};

struct GameModeStatusResult {
  bool ok = false;
  ApiError error;
  bool installed = false;
  bool daemon_running = false;
};

// GET /v1/display: the primary monitor, for a game's HDR and resolution settings.
struct DisplayResult {
  bool ok = false;
  ApiError error;
  bool supported = false;          // Plasma on Wayland with a monitor found
  std::string output;              // "DP-3"
  bool hdr = false;                // it can do HDR
  std::vector<std::string> modes;  // "2560x1440@165", largest and fastest first
};

// POST /v1/games/{id}/tricks: 202, so this only means "accepted". The
// outcome arrives as a tricks.started/.finished/.failed event.
using TricksResult = ActionResult;

// GET /v1/games/{id}/tricks: the verbs already in the game's prefix.
struct InstalledTricksResult {
  bool ok = false;
  ApiError error;
  std::vector<std::string> installed;
};

// A tricks.started / .finished / .failed payload.
struct TricksEvent {
  std::string id;
  std::string verb;
  std::string state;  // "started" | "finished" | "failed"
  ApiError error;     // only on "failed"
};

// DELETE /v1/runners/{kind}:{name}: synchronous, 200 on success.
using RunnerRemoveResult = ActionResult;

// GET /v1/desktop-entries/candidates: an already-installed .desktop entry
// (Flatpak or otherwise) that could become a game. `icon` is a theme icon
// name/path, not image bytes.
struct DesktopEntryCandidate {
  std::string id;
  std::string name;
  std::string icon;
  std::string command;
  bool flatpak = false;
  bool app = false;  // its Categories don't say Game
};

struct DesktopEntryCandidatesResult {
  bool ok = false;
  ApiError error;
  std::vector<DesktopEntryCandidate> candidates;
};

// POST /v1/desktop-entries/import.
struct DesktopEntryImportResult {
  bool ok = false;
  ApiError error;
  int added = 0;
  int updated = 0;
};

// POST /v1/desktop-entries/sync: regenerates Mira's own desktop entries.
using DesktopEntrySyncResult = ActionResult;

// GET /v1/stores/{id}/status. `tool` is
// the helper mirad drives for that store (Legendary, gogdl, butler,
// humble-cli).
// One entry from GET /v1/sources: a source's place in Mira, as mirad stores it.
struct SourceState {
  std::string id;
  bool added = false;      // set up; the rest are offered on the Sources page's catalog
  bool in_library = true;  // its games on the library page, not only on its own
  bool in_sidebar = true;
  bool in_hidden_sidebar = true;  // in hidden mode's sidebar
  int position = 0;
  std::int64_t imported_at = 0;  // unix seconds; 0 if never
  int games = 0;
};

struct SourcesResult {
  bool ok = false;
  ApiError error;
  std::vector<SourceState> sources;  // every source, in sidebar order
  // Hidden mode's sidebar lists what the normal one does, until it's changed in hidden mode.
  bool hidden_sidebar_mirrors = true;
};

struct StoreStatusResult {
  bool ok = false;
  ApiError error;
  bool tool_installed = false;
  std::string tool_version;
  // A program the store's setup also downloads (GOG's comet); empty name when it has none.
  std::string helper_name;
  bool helper_installed = false;
  std::string helper_version;
  bool authenticated = false;
  std::string account;  // Epic only
};

// Setup, sign-in, sign-out, and the detached install/download kick-offs:
// success only means mirad accepted it.
using StoreActionResult = ActionResult;

// One file of a link download (docs/api.md#downloads).
struct DownloadFile {
  std::string name;
  std::string source;  // "Direct", "Pixeldrain", ...
  std::int64_t total = 0;
  std::int64_t done = 0;
  std::string state;
};

// One game being fetched from links. `state`: queued, resolving, downloading, paused, extracting,
// password, failed or done.
struct DownloadInfo {
  std::string id;
  std::string name;
  std::string game_id;  // the removed game it brings back, else empty
  std::string state;
  ApiError error;
  ApiError note;  // what will slow it down, said up front; empty when nothing will
  std::vector<DownloadFile> files;
  std::int64_t total = 0;
  std::int64_t done = 0;
  std::int64_t speed = 0;
  std::string password;         // to try first, if one was given
  std::string destination;      // the folder picked for it; empty for its Mira folder
  std::string folder;           // its Mira folder
  bool store = false;           // a store's install, which goes where the store keeps it
  std::string service;          // while a download service is fetching it
  double service_progress = 0;  // 0 to 1
  std::int64_t retry_at = 0;    // retrying: when mirad tries again, seconds since the epoch
};

struct DownloadsResult {
  bool ok = false;
  ApiError error;
  std::vector<DownloadInfo> downloads;
};

struct DownloadPasswordsResult {
  bool ok = false;
  ApiError error;
  std::vector<std::string> passwords;
};

// What pasted links turned out to be, before anything downloads.
struct LinkCheckResult {
  bool ok = false;
  ApiError error;
  std::vector<DownloadFile> files;
};

// GET /v1/library/size: what installing a store title downloads and takes on disk.
struct InstallSizeResult {
  bool ok = false;
  ApiError error;
  std::int64_t download_bytes = -1;  // -1: the store doesn't say
  std::int64_t install_bytes = -1;
};

// GET /v1/library/install/paused.
struct PausedInstall {
  std::string source;
  std::string ref;
  bool update = false;
};
struct PausedInstallsResult {
  bool ok = false;
  ApiError error;
  std::vector<PausedInstall> installs;
};

// POST /v1/stores/humble/download, once its job has ended.
struct HumbleDownloadResult {
  bool ok = false;
  ApiError error;
  std::string path;
};

// POST /v1/stores/{id}/import.
// An added game whose start file Mira couldn't tell: a DOS game's folder with several programs.
struct StartChoice {
  std::string id;
  std::string name;
  std::vector<std::string> files;  // Mira's pick first
};

struct StoreImportResult {
  bool ok = false;
  ApiError error;
  int added = 0;
  int updated = 0;
  std::vector<StartChoice> choose;  // adding an emulator's files only
};

// One GET /v1/library entry: something the account owns.
struct StoreTitle {
  std::string ref;
  std::string title;
  bool installed = false;
  bool owned = true;          // false: listed from an itch collection, but paid and not bought
  bool hidden = false;        // its game's tag once installed, else POST /v1/library/hidden's
  std::string source;         // the store it's from
  std::string protondb_tier;  // empty when none is cached
  std::vector<std::string> steam_tags;  // most voted first, empty when none are cached
  std::string review_summary;  // Steam's label ("Very Positive"), empty when none is cached
  int review_percent = -1;     // share of positive Steam reviews, -1 when none is cached
  std::string store_url;       // its page on the store; empty when the store gives none
  std::string host;            // the site an itch.io title comes from when itch.io doesn't host it
  std::string category;        // the store's group for it, if it has groups
};

// GET /v1/sources/{id}/removal.
struct RemovalPlanResult {
  bool ok = false;
  ApiError error;
  struct Game {
    std::string id;
    std::string name;
    std::string deletes;  // empty: nothing on disk
  };
  std::vector<Game> games;
  std::string program_dir;
  std::vector<std::string> in_program_dir;  // names of the games installed inside it
  std::string rom_folder;  // an emulator's folder in Mira's ROMs folder; empty when it has none
  std::vector<std::string> packages;  // a package emulator's installed packages
  std::vector<std::string>
      uninstall;                  // the command removing them as root; empty on a distro Mira can't
  std::vector<std::string> data;  // an emulator's settings, saves and caches
  std::vector<std::string> kept;
  std::vector<std::string> purged;  // names of the games a mod manager is undone on
  bool signs_out = false;
  int roms = 0;                      // an emulator's games in Mira's folders
  std::vector<std::string> move_to;  // emulator ids that take all of them
  std::vector<std::string> tools;    // names of the store tools Mira downloaded, deleted
};

// POST /v1/sources/{id}/remove.
struct RemoveSourceResult {
  bool ok = false;
  ApiError error;
  int removed = 0;
  std::vector<std::string> problems;
};

// GET/POST /v1/sources/{id}/runner.
struct SourceRunnerResult {
  bool ok = false;
  ApiError error;
  std::string runner_ref;  // empty: the default runner
  int games = 0;           // the source's Windows games
  int differing = 0;       // of those, the ones on another runner
};

// GET /v1/itch/collections.
struct ItchCollection {
  std::int64_t id = 0;
  std::string title;
  std::int64_t games_count = 0;
  bool own = false;  // the account's own, not added by link
};

struct ItchCollectionsResult {
  bool ok = false;
  ApiError error;
  std::vector<ItchCollection> collections;
};

struct StoreLibraryResult {
  bool ok = false;
  ApiError error;
  std::vector<StoreTitle> titles;
};

struct HumbleBundle {
  std::string key;
  std::string name;
  bool claimed = false;
};

struct HumbleLibraryResult {
  bool ok = false;
  ApiError error;
  std::vector<HumbleBundle> bundles;
};

// GET /v1/launchers: Battle.net, Ubisoft Connect, the EA app.
// An application a launcher can add, such as Word for Microsoft 365.
struct LauncherApp {
  std::string ref;
  std::string name;
};

struct LauncherInfo {
  std::string id;  // also the `source` of the games imported through it
  std::string name;
  std::string kind;     // "games", or "apps" for one that brings applications
  std::string game_id;  // the launcher's own game record
  bool installed = false;
  std::string install_state;  // "idle" | "running" | "finished" | "failed"
  bool interactive_install = false;
  std::string packages;  // the feature whose system packages installing it needs; see
                         // GetSystemPackagesAsync
  std::string prefix;
  std::string runner_ref;
  ApiError error;
  std::vector<LauncherApp> apps;  // Microsoft 365's, listed before it's installed too
  bool app = false;               // an app of its own (Fusion, AutoCAD)
  std::string installer;  // non-empty: it installs from the user's installer, which this describes
};

// GET /v1/emulators: one emulator source's state.
struct EmulatorFirmware {
  std::string id;
  std::string label;
  bool required = true;
  bool present = false;
};

struct EmulatorInfo {
  std::string id;  // also its games' `source`
  std::string name;
  std::string maker;                    // who made the systems it runs: "Sony", "Computers"
  std::vector<std::string> consoles;    // short names: "ps1", "snes"
  std::vector<std::string> extensions;  // ".sfc", lower case
  bool folder_games = false;            // its games are folders (PS3, PS4), not files
  bool installed = false;
  std::string path;
  std::string version;  // the release Mira downloaded, empty for a package or a chosen program
  std::string
      package;  // the system packages feature that installs it, empty when Mira downloads it
  std::string rom_dir;
  std::vector<EmulatorFirmware> firmware;
};

// One of GET /v1/mod-managers (docs/api.md, Mod managers).
struct ModManagerInfo {
  std::string id;  // also its source and its launch option's id
  std::string name;
  bool installed = false;
  std::string version;
  std::vector<std::string> games;  // the games it's added to
};

struct ModManagersResult {
  bool ok = false;
  ApiError error;
  std::vector<ModManagerInfo> managers;
};

// GET /v1/games/{id}/mod-managers/{manager}: what removing it from the game does.
struct ModManagerPurgeResult {
  bool ok = false;
  ApiError error;
  int deployed = 0;                  // its files in the game's folders that come out
  int restored = 0;                  // game files it set aside that go back
  std::vector<std::string> deleted;  // its folders that go
  std::uint64_t bytes = 0;           // their size
  bool open = false;                 // it's open for the game now
};

struct EmulatorsResult {
  bool ok = false;
  ApiError error;
  std::vector<EmulatorInfo> emulators;
};

// GET /v1/games/{id}/emulators: the other emulators a game can move to.
struct EmulatorChoice {
  std::string id;
  std::string name;
};

// GET /v1/emulators/{id}/existing: games it had before Mira did.
struct ExistingEmulatorGamesResult {
  bool ok = false;
  ApiError error;
  std::vector<std::pair<std::string, int>>
      dirs;                            // folders its settings list, and how many games each holds
  std::vector<std::string> shortcuts;  // names of desktop entries in the library that run one
};

struct EmulatorChoicesResult {
  bool ok = false;
  ApiError error;
  std::vector<EmulatorChoice> emulators;
};

struct LaunchersResult {
  bool ok = false;
  ApiError error;
  std::vector<LauncherInfo> launchers;
};

// POST /v1/stores/{id}/login/begin: the login page to open.
struct LoginUrlResult {
  bool ok = false;
  ApiError error;
  std::string url;
};

// POST /v1/stores/{id}/login/find: the credential in copied text, empty when it holds none.
struct FoundCredentialResult {
  bool ok = false;
  ApiError error;
  std::string credential;
};

// GET /v1/steam/accounts.
struct SteamAccount {
  std::string steamid64;
  std::string account_name;
  std::string persona_name;
};
struct SteamAccountsResult {
  bool ok = false;
  ApiError error;
  bool installed = false;              // Steam is installed, maybe never started
  bool found = false;                  // Steam's folder is there
  std::vector<SteamAccount> accounts;  // most recent first
  std::string selected;                // the steamid64 owned games are read for
  bool key = false;                    // a Web API key is saved, listing the games owned
};

// GET /v1/steam/libraries: where a Steam game can be installed, Steam's own first.
struct SteamLibrary {
  std::string path;
  std::int64_t free_bytes = -1;  // -1: unknown
};
struct SteamLibrariesResult {
  bool ok = false;
  ApiError error;
  std::vector<SteamLibrary> libraries;
};

// GET /v1/steam/installed: what a Steam import would add, most recently played first.
struct SteamInstalledGame {
  std::string appid;
  std::string name;
};
struct SteamInstalledResult {
  bool ok = false;
  ApiError error;
  bool found = false;
  std::vector<SteamInstalledGame> games;
};

// GET /v1/system/detect: what Set up Mira shows it found, in one reply.
struct SystemDetectResult {
  bool ok = false;
  ApiError error;
  SteamAccountsResult steam;
  SteamInstalledResult steam_installed;
  bool lutris = false;  // one to import from
  bool heroic = false;
  GameModeStatusResult gamemode;
  SystemPackagesResult vulkan;  // what games need to draw with Vulkan, with its install command
};

// A store helper's setup, a library install/update, a Humble download or a
// launcher install moving along, from the event stream.
struct StoreEvent {
  std::string source;    // "epic" | "gog" | "itch" | "humble" | "amazon" | "steam" | a launcher id
  std::string kind;      // "setup" | "install" | "download"
  std::string state;     // "started" | "finished" | "failed"
  std::string ref;       // install: the title's ref; download: the bundle key
  ApiError error;        // only on "failed"
  bool update = false;   // install: an update rather than a first install
  double progress = -1;  // install "progress": 0..1
  std::int64_t eta_seconds = -1;  // install "progress", when reported
  double bytes_per_second = -1;
  std::int64_t downloaded_bytes = -1;  // install "progress": of `total_bytes`, when reported
  std::int64_t total_bytes = -1;
};

// library.catalog_checking / library.catalog_checked: mirad re-checking what a store's account
// owns.
struct CatalogCheckEvent {
  std::string source;
  bool checking = false;  // started, else finished
  bool changed = false;   // finished: list again
  ApiError error;         // finished: why the store couldn't be asked; the stored list stays
};

}  // namespace mira_gui
