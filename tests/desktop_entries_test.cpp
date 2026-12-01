#include <doctest.h>
#include <httplib.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>

#include "config/Config.h"
#include "desktop/DesktopEntries.h"
#include "metadata/MetadataFetcher.h"
#include "store/MetadataStore.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
using test::TempDir;
namespace fs = std::filesystem;

TEST_CASE(
    "Menu entries skip Steam and opted-out games, carry kind, MIME types and icons, and sync") {
  test::TestEnv env("desktop-entries");
  const fs::path applications = TempDir("desktop-entries-apps");
  REQUIRE(env.config.Set("desktop_entries.enabled", true).has_value());
  // A scratch dir rather than the real ~/.local/share/applications.
  REQUIRE(env.config.Set("desktop_entries.directory", applications.string()).has_value());
  const fs::path artwork_dir = metadata::ArtworkDir(env.config, "with-art");
  fs::create_directories(artwork_dir);
  std::ofstream(artwork_dir / "cover.png") << "not really a png";

  const auto make = [](const std::string& id, const std::string& exe) {
    model::Game game;
    game.id = id;
    game.name = id;
    game.status = model::GameStatus::Ready;
    game.exe_path = exe;
    return game;
  };
  // A Steam game in "steam" launch mode never has an exe_path, and still gets no entry.
  model::Game steam_game = make("some-steam-game", "");
  steam_game.runner_ref = "steam:504230";
  model::Game excluded = make("excluded-game", "game");
  excluded.overrides = {{"desktop_entries.enabled", false}};
  model::Game app = make("writer", "writer.exe");
  app.tags = {"app"};
  model::Game word = app;
  word.id = "office-word";
  word.source = "office";
  word.source_ref = "word";
  model::Game celeste = make("celeste", "Celeste");
  celeste.name = "Celeste";
  const model::Game with_art = make("with-art", "game");
  const model::Game without_art = make("without-art", "game");

  store::MetadataStore cache(env.dir);
  cache.Load();
  REQUIRE(cache.Write("with-art", nlohmann::json::parse(R"({"artwork": {"file": "cover.png"}})"))
              .has_value());
  desktop::DesktopEntries entries(env.config, cache);
  REQUIRE(
      entries.Sync({steam_game, excluded, app, word, celeste, with_art, without_art}).has_value());

  CHECK_FALSE(fs::exists(applications / "mira-some-steam-game.desktop"));
  CHECK_FALSE(fs::exists(applications / "mira-excluded-game.desktop"));
  const auto read = [&](const char* file) {
    std::ifstream in(applications / file);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  const auto has = [](const std::string& text, std::string_view part) {
    return text.find(part) != std::string::npos;
  };
  // An app-tagged entry is filed under Utility, and a Microsoft 365 app opens its files.
  const std::string text = read("mira-writer.desktop");
  CHECK(has(text, "Categories=Utility;"));
  CHECK_FALSE(has(text, "MimeType="));
  const std::string word_text = read("mira-office-word.desktop");
  CHECK(has(word_text, "mira\" launch office-word %F"));
  CHECK(has(word_text, "StartupWMClass=steam_app_mira_officeword\n"));
  CHECK(has(word_text, "MimeType="));
  // Cached artwork is the Icon=, a theme icon stands in without it.
  CHECK(has(read("mira-with-art.desktop"),
            std::format("Icon={}", (artwork_dir / "cover.png").string())));
  CHECK(has(read("mira-without-art.desktop"), "Icon="));

  // A sync leaves unchanged entries untouched but rewrites a changed one.
  const fs::path file = applications / "mira-celeste.desktop";
  const auto old_time = fs::file_time_type::clock::now() - std::chrono::hours(1);
  fs::last_write_time(file, old_time);
  REQUIRE(entries.Sync({celeste}).has_value());
  CHECK(fs::last_write_time(file) == old_time);
  celeste.name = "Celeste Classic";
  REQUIRE(entries.Sync({celeste}).has_value());
  CHECK(has(read("mira-celeste.desktop"), "Name=Celeste Classic\n"));
  // Another program's file with the same prefix stays.
  test::Touch(applications / "mira-notes.desktop", "[Desktop Entry]\nName=Notes\n");
  REQUIRE(entries.Sync({celeste}).has_value());
  CHECK(fs::exists(applications / "mira-notes.desktop"));
}

TEST_CASE("Hidden games get menu entries only when desktop_entries.hidden_games says so") {
  test::LiveServer server(TempDir("desktop-entries-hidden-state"));
  config::Config& config = server.MutableConfig();
  REQUIRE(config.Set("desktop_entries.enabled", true).has_value());
  const fs::path applications = config.GetPath("desktop_entries.directory");

  model::Game shown;
  shown.id = "celeste";
  shown.name = "Celeste";
  shown.source = "manual";
  shown.status = model::GameStatus::Ready;
  shown.exe_path = "Celeste";
  model::Game hidden = shown;
  hidden.id = "desert";
  hidden.name = "Desert";
  hidden.tags = {"hidden"};
  REQUIRE(server.games().Upsert(shown).has_value());
  REQUIRE(server.games().Upsert(hidden).has_value());
  const fs::path shown_entry = applications / "mira-celeste.desktop";
  const fs::path hidden_entry = applications / "mira-desert.desktop";

  REQUIRE(config.Set("desktop_entries.hidden_games", true).has_value());
  server.services().SyncDesktopEntries();
  CHECK(fs::exists(shown_entry));
  CHECK(fs::exists(hidden_entry));

  httplib::Client client = server.Client();
  const auto tag = [&](const char* id, const char* change) {
    const auto res =
        client.Patch("/v1/games", nlohmann::json{{"ids", {id}}, {change, {"hidden"}}}.dump(),
                     "application/json");
    REQUIRE(res != nullptr);
    REQUIRE(res->status == 200);
  };
  tag("celeste", "add_tags");
  CHECK(fs::exists(shown_entry));

  REQUIRE(config.Set("desktop_entries.hidden_games", false).has_value());
  server.services().SyncDesktopEntries();
  CHECK_FALSE(fs::exists(shown_entry));
  CHECK_FALSE(fs::exists(hidden_entry));

  // Off, showing a game adds its entry at once and hiding it removes it.
  tag("desert", "remove_tags");
  CHECK(fs::exists(hidden_entry));
  tag("desert", "add_tags");
  CHECK_FALSE(fs::exists(hidden_entry));
}
