#include <doctest.h>

#include "client/Events.h"
#include "client/api/Config.h"

using namespace mira_gui;

// The SSE payload parsers. These decide what a live event does to the
// library on screen, and they run on data the frontend never requested, so
// a malformed or unexpected payload has to be a no-op, never a crash and
// never a half-applied update.

TEST_CASE("ParseGameSummary reads game.added's record, and nothing else") {
  GameSummary game;
  REQUIRE(events::ParseGameSummary(
      R"({"id": "blue-prince", "name": "Blue Prince", "status": "ready",
          "platform": "windows", "play_seconds": 0})",
      &game));
  CHECK(game.id == "blue-prince");

  CHECK_FALSE(events::ParseGameSummary("", &game));
  CHECK_FALSE(events::ParseGameSummary("not json", &game));
  CHECK_FALSE(events::ParseGameSummary("[]", &game));
  CHECK_FALSE(events::ParseGameSummary("null", &game));
  CHECK_FALSE(events::ParseGameSummary("42", &game));

  // runners.download.started shares the stream with game.added: without an id check its payload
  // would be a blank tile in the library.
  CHECK_FALSE(events::ParseGameSummary(R"({"kind": "proton", "tag": "GE-Proton11-7"})", &game));
  CHECK_FALSE(events::ParseGameSummary(R"({"id": ""})", &game));
  CHECK_FALSE(events::ParseGameSummary(R"({"id": 42})", &game));
}

TEST_CASE("ParseGameSummaries reads every game a batch changed, skipping entries without an id") {
  std::vector<GameSummary> games;
  REQUIRE(events::ParseGameSummaries(
      R"({"games": [{"id": "a", "tags": ["hidden"]}, {"name": "no id"}, {"id": "b", "tags": []}]})",
      &games));
  REQUIRE(games.size() == 2);
  CHECK(games[0].id == "a");
  CHECK(games[0].tags == std::vector<std::string>{"hidden"});
  CHECK(games[1].id == "b");

  CHECK_FALSE(events::ParseGameSummaries(R"({"id": "a"})", &games));
  CHECK_FALSE(events::ParseGameSummaries("not json", &games));
}

TEST_CASE("ParseArtThumbsEvent reads which previews are ready and which failed") {
  ArtThumbsEvent event;
  REQUIRE(events::ParseArtThumbsEvent(
      R"({"id": "hades", "type": "hero", "ready": [1, -1], "failed": [7, "x"]})", &event));
  CHECK(event.id == "hades");
  CHECK(event.slot == "hero");
  CHECK(event.ready == std::vector<std::int64_t>{1, -1});
  CHECK(event.failed == std::vector<std::int64_t>{7});
  CHECK(event.error.empty());

  CHECK_FALSE(events::ParseArtThumbsEvent(R"({"type": "hero"})", &event));
  CHECK_FALSE(events::ParseArtThumbsEvent("not json", &event));
}

TEST_CASE("ParseArtCandidatesEvent reads a page of candidates, or why there isn't one") {
  ArtCandidatesEvent event;
  REQUIRE(events::ParseArtCandidatesEvent(
      R"({"id": "ripples", "type": "cover", "page": 1, "total": 16, "request": "42",
          "candidates": [{"id": 9, "style": "alternate", "nsfw": true}]})",
      &event));
  CHECK(event.page == 1);
  CHECK(event.total == 16);
  CHECK(event.request == "42");
  REQUIRE(event.candidates.size() == 1);
  CHECK(event.candidates[0].nsfw);
  CHECK(event.candidates[0].source == "steamgriddb");
  CHECK_FALSE(event.styles.has_value());

  REQUIRE(events::ParseArtCandidatesEvent(
      R"({"id": "ripples", "type": "cover", "page": 0, "total": 16, "candidates": [],
          "styles": {"alternate": 12, "material": 4}, "adult": 3})",
      &event));
  REQUIRE(event.styles.has_value());
  CHECK(*event.styles ==
        std::vector<std::pair<std::string, int>>{{"alternate", 12}, {"material", 4}});
  CHECK(event.adult == 3);

  REQUIRE(events::ParseArtCandidatesEvent(
      R"({"id": "ripples", "type": "cover", "page": 0, "code": "no_steamgriddb_key", "error": "set it"})",
      &event));
  CHECK(event.code == "no_steamgriddb_key");
  CHECK(event.candidates.empty());
}

TEST_CASE("ParseMetadataEvent carries the code, not just the message") {
  // The UI branches on the code. It exists precisely so that deciding what
  // to do about a failure never means pattern-matching English prose.
  MetadataEvent event;
  REQUIRE(events::ParseMetadataEvent(
      R"({"id": "blue-prince", "code": "no_steamgriddb_key", "error": "set steamgriddb.api_key"})",
      &event));
  CHECK(event.id == "blue-prince");
  CHECK(event.code == "no_steamgriddb_key");
  CHECK(event.error == "set steamgriddb.api_key");

  // game.metadata_ready carries an id and nothing else.
  REQUIRE(events::ParseMetadataEvent(R"({"id": "x"})", &event));
  CHECK(event.code.empty());
  CHECK(event.error.empty());

  CHECK_FALSE(events::ParseMetadataEvent(R"({"code": "x"})", &event));
  CHECK_FALSE(events::ParseMetadataEvent("not json", &event));
}

TEST_CASE("ParseGameState reads the launch/exit signal, and needs an id to act on") {
  GameStateEvent state;
  REQUIRE(events::ParseGameState(R"({"id": "x", "state": "running", "pid": 1234})", &state));
  CHECK(state.id == "x");
  CHECK(state.state == "running");

  REQUIRE(events::ParseGameState(
      R"({"id": "x", "state": "crashed", "exit_code": 139, "played_seconds": 11})", &state));
  CHECK(state.state == "crashed");

  // Acting on the wrong row is worse than ignoring the event.
  CHECK_FALSE(events::ParseGameState(R"({"state": "running"})", &state));
  CHECK_FALSE(events::ParseGameState("not json", &state));
}

TEST_CASE("ParseCatalogCheck tells a store's re-check starting from one that changed its list") {
  CatalogCheckEvent check;
  REQUIRE(events::ParseCatalogCheck("library.catalog_checking", R"({"source": "gog"})", &check));
  CHECK(check.source == "gog");
  CHECK(check.checking);
  REQUIRE(events::ParseCatalogCheck("library.catalog_checked",
                                    R"({"source": "gog", "changed": true})", &check));
  CHECK_FALSE(check.checking);
  CHECK(check.changed);
  CHECK(check.error.code.empty());
  // A failed re-check carries its error, with the fix the page offers.
  REQUIRE(events::ParseCatalogCheck(
      "library.catalog_checked",
      R"({"source": "steam", "changed": false, "code": "steam_web_api_key_rejected",
          "error": "Steam refused the Web API key",
          "fix": {"kind": "setting", "target": "steam.web_api_key"}})",
      &check));
  CHECK(check.error.code == "steam_web_api_key_rejected");
  CHECK(check.error.fix.target == "steam.web_api_key");
  CHECK_FALSE(events::ParseCatalogCheck("library.install.started", R"({"source": "gog"})", &check));
  CHECK_FALSE(events::ParseCatalogCheck("library.catalog_checked", R"({"changed": true})", &check));
}

TEST_CASE("ParseRemovedIds reads games.removed and ignores anything malformed") {
  CHECK(events::ParseRemovedIds(R"({"ids": ["a", "b"]})") == std::vector<std::string>{"a", "b"});
  CHECK(events::ParseRemovedIds(R"({"ids": ["a", 3, ""]})") == std::vector<std::string>{"a"});
  CHECK(events::ParseRemovedIds(R"({"id": "a"})").empty());
  CHECK(events::ParseRemovedIds("not json").empty());
}

TEST_CASE("ParseGameId returns an empty id rather than throwing") {
  CHECK(events::ParseGameId(R"({"id": "wandering-sword"})") == "wandering-sword");
  CHECK(events::ParseGameId(R"({})").empty());
  CHECK(events::ParseGameId("[]").empty());
  CHECK(events::ParseGameId("").empty());
}

TEST_CASE("ParseRunnerDownload reads the state from the event type and ignores unrelated events") {
  // The payload doesn't repeat which of started/finished/failed it is, that
  // only exists in the SSE `event:` line. HandleEvent sees every event on the
  // stream, so the type check is what keeps a game.updated from being read
  // as a download.
  RunnerDownloadEvent event;
  REQUIRE(events::ParseRunnerDownload("runners.download.finished",
                                      R"({"kind": "proton", "tag": "GE-Proton11-7"})", &event));
  CHECK(event.state == "finished");
  CHECK(event.kind == "proton");
  CHECK(event.tag == "GE-Proton11-7");
  CHECK(event.error.empty());

  REQUIRE(events::ParseRunnerDownload(
      "runners.download.failed", R"({"kind": "wine", "tag": "x", "error": "checksum mismatch"})",
      &event));
  CHECK(event.state == "failed");
  CHECK(event.error == "checksum mismatch");

  CHECK(events::ParseRunnerDownload("runners.download.started", R"({})", &event));
  CHECK_FALSE(events::ParseRunnerDownload("game.updated", R"({"id": "x"})", &event));
  CHECK_FALSE(events::ParseRunnerDownload("runners.updated", R"({})", &event));
  CHECK_FALSE(events::ParseRunnerDownload("runners.download.finished", "not json", &event));
}

TEST_CASE("ParseTricksEvent extracts id, verb, state and error, and ignores other events") {
  // Same shared-stream hazard as runner downloads: the Winetricks card must
  // not mistake a game.updated for its own.
  TricksEvent event;
  CHECK_FALSE(events::ParseTricksEvent("game.added", R"({"id": "x"})", &event));
  CHECK_FALSE(events::ParseTricksEvent("runners.download.started", R"({})", &event));
  CHECK(events::ParseTricksEvent("tricks.started", R"({})", &event));

  REQUIRE(events::ParseTricksEvent(
      "tricks.failed", R"({"id": "x", "verb": "corefonts", "error": "winetricks not found"})",
      &event));
  CHECK(event.id == "x");
  CHECK(event.verb == "corefonts");
  CHECK(event.state == "failed");
  CHECK(event.error == "winetricks not found");

  REQUIRE(
      events::ParseTricksEvent("tricks.finished", R"({"id": "x", "verb": "corefonts"})", &event));
  CHECK(event.state == "finished");
  CHECK(event.error.empty());
}

TEST_CASE("A config.changed that only moves the window's own state reads the same as before") {
  const auto before = api::ParseChangedPrefs(
      R"({"keys": [], "frontend": {"theme": "mira-dark", "tile_width": 180, "sidebar_width": 232,
          "details_width": 500, "source_imported_at": {"steam": 1}}})");
  // Resized, and a store imported again.
  const auto resized = api::ParseChangedPrefs(
      R"({"keys": [], "frontend": {"theme": "mira-dark", "tile_width": 240, "sidebar_width": 300,
          "details_width": 600, "source_imported_at": {"steam": 2}}})");
  const auto rethemed = api::ParseChangedPrefs(
      R"({"keys": [], "frontend": {"theme": "mira-light", "tile_width": 180, "sidebar_width": 232}})");
  REQUIRE(before);
  REQUIRE(resized);
  REQUIRE(rethemed);
  CHECK(before->fingerprint == resized->fingerprint);
  CHECK(before->fingerprint != rethemed->fingerprint);
  CHECK(rethemed->prefs.theme == "mira-light");

  CHECK_FALSE(api::ParseChangedPrefs("not json"));
  CHECK_FALSE(api::ParseChangedPrefs(R"({"keys": ["scan.delay_s"]})"));
}

TEST_CASE("A config.changed names the settings that changed") {
  CHECK(events::ParseChangedKeys(R"({"keys": ["achievements.enabled", "scan.delay_s"]})") ==
        std::vector<std::string>{"achievements.enabled", "scan.delay_s"});
  CHECK(events::ParseChangedKeys(R"({"keys": [], "frontend": {"theme": "mira-dark"}})").empty());
  CHECK(events::ParseChangedKeys("not json").empty());
}

TEST_CASE("A window's layout saved isn't a settings change, while an older mirad's may be any") {
  const std::string layout = R"({"keys": ["frontend"], "frontend": {"tile_width": 240}})";
  const std::string voice = R"({"keys": ["voice.mode", "frontend"]})";
  const auto is_voice = [](const std::string& key) { return key.starts_with("voice."); };
  CHECK_FALSE(events::SettingsChanged(layout));
  CHECK_FALSE(events::ChangedAmong(layout, is_voice));
  CHECK(events::SettingsChanged(voice));
  CHECK(events::ChangedAmong(voice, is_voice));
  CHECK(events::SettingsChanged(R"({"keys": []})"));  // names none: any may have changed
  CHECK(events::ChangedAmong(R"({})", is_voice));
}

TEST_CASE(
    "A notification carries whether it stays or only lists, the game it's about and its error") {
  NotificationEvent event;
  REQUIRE(events::ParseNotification(
      R"({"level": "warning", "message": "Fir's saves changed both here and in GOG's cloud.",
          "persistent": true, "id": "gog-1207", "code": "saves_conflict",
          "error": "changed on both sides", "hint": "Choose which to keep.",
          "fix": {"kind": "game", "target": "gog-1207", "step": "saves"}})",
      &event));
  CHECK(event.persistent);
  CHECK(event.id == "gog-1207");
  CHECK(event.error.code == "saves_conflict");
  CHECK(event.error.hint == "Choose which to keep.");
  CHECK(event.error.fix.step == "saves");
  CHECK_FALSE(event.quiet);

  REQUIRE(events::ParseNotification(
      R"({"level": "warning", "message": "Fir's saves are waiting to be uploaded.", "quiet": true})",
      &event));
  CHECK(event.quiet);

  // A plain one stays transient, about no game, with no error.
  REQUIRE(events::ParseNotification(R"({"level": "info", "message": "Done"})", &event));
  CHECK_FALSE(event.persistent);
  CHECK(event.id.empty());
  CHECK(event.error.code.empty());
}
