#include "migrate/Metadata.h"

#include <doctest.h>
#include <httplib.h>
#include <stb_image.h>
#include <stb_image_write.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <json.hpp>
#include <set>
#include <string>
#include <vector>

#include "api/EventBus.h"
#include "config/Config.h"
#include "metadata/FetchQueue.h"
#include "metadata/ImageFit.h"
#include "metadata/MetadataFetcher.h"
#include "model/Types.h"
#include "store/MetadataStore.h"
#include "support/LiveServer.h"
#include "support/TestEnv.h"

using namespace mira;
using test::TempDir;
namespace fs = std::filesystem;

namespace {

// A settings file and metadata store in a fresh folder, offline under test::Isolate's settings
// (no lookups by name), so Fetch fails fast without mocking curl.
struct MetadataEnv {
  fs::path dir;
  config::Config config;
  store::MetadataStore cache;

  explicit MetadataEnv(const std::string& name)
      : dir(TempDir(name)), config(dir / "settings.toml"), cache(dir) {
    config.Load();
    cache.Load();
    test::Isolate(config);
  }
};

// Gives `id` a candidate for `slot` per entry of `files` ({candidate id, file}), fetched by
// file://.
void AddCandidates(store::MetadataStore& cache, const std::string& id, const std::string& slot,
                   const std::vector<std::pair<int, fs::path>>& files) {
  nlohmann::json list = nlohmann::json::array();
  for (const auto& [candidate, file] : files)
    list.push_back({{"id", candidate}, {"url", "file://" + file.string()}});
  REQUIRE(cache.Write(id, nlohmann::json{{"art_candidates", {{slot, list}}}}).has_value());
}

model::Game GameNamed(const std::string& id) {
  model::Game game;
  game.id = id;
  game.name = id;
  return game;
}

std::string ReadBytes(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_CASE("Artwork is picked, uploaded, fitted, refreshed, previewed and removed per slot") {
  MetadataEnv env("metadata-art");
  const fs::path& dir = env.dir;
  config::Config& config = env.config;
  store::MetadataStore& cache = env.cache;
  const fs::path picked = dir / "picked.png";
  std::ofstream(picked, std::ios::binary) << "\x89PNG picked";

  // Fetch on a non-Steam game with no SteamGridDB key fails and caches nothing: it's the only
  // free cover source for one, so there was nothing to try. Reporting success left a cache file
  // and a game.metadata_ready event behind, which reads as "looked and found nothing".
  const model::Game plain = GameNamed("some-game");  // no runner_ref: not Steam-owned
  const Result<void> fetched = metadata::Fetch(config, cache, plain);
  REQUIRE_FALSE(fetched.has_value());
  CHECK(fetched.error().code == "no_steamgriddb_key");
  // Points clients at the setting, because it is the whole remedy.
  CHECK(fetched.error().fix.kind == "setting");
  CHECK(fetched.error().fix.target == "steamgriddb.api_key");
  CHECK_FALSE(cache.Has(plain.id));
  CHECK_FALSE(fs::exists(metadata::ArtworkDir(config, plain.id)));

  // Art rows point at files, and Remove drops the info, rows and files.
  fs::create_directories(dir / "artwork" / "rows");
  std::ofstream(dir / "artwork" / "rows" / "cover.png") << "png";
  std::ofstream(dir / "artwork" / "rows" / "header.jpg") << "jpg";
  REQUIRE(cache
              .Write("rows", nlohmann::json::parse(
                                 R"({"artwork": {"file": "cover.png", "content_type": "image/png"},
      "header": {"file": "header.jpg"}, "hero": {"file": "missing.jpg"}})"))
              .has_value());
  REQUIRE(cache.ArtFor("rows", "cover").has_value());
  CHECK(cache.ArtFor("rows", "cover")->content_type == "image/png");
  CHECK(cache.ArtFor("rows", "header").has_value());
  CHECK_FALSE(cache.ArtFor("rows", "hero").has_value());
  CHECK(cache.ArtVersions("rows").contains("cover"));
  cache.Remove("rows");
  CHECK_FALSE(cache.Has("rows"));
  CHECK_FALSE(fs::exists(dir / "artwork" / "rows"));

  // SelectArtwork fails closed: no metadata, no candidate list, unknown id.
  CHECK_FALSE(metadata::SelectArtwork(config, cache, "no-such-game", "hero", 1).has_value());
  // Has a metadata file, but no art_candidates for "hero" -- e.g. a Steam-owned game, which
  // never populates that key at all.
  REQUIRE(cache.Write("closed", nlohmann::json{{"source", "steam"}}).has_value());
  CHECK_FALSE(metadata::SelectArtwork(config, cache, "closed", "hero", 1).has_value());
  REQUIRE(
      cache
          .Write("closed",
                 nlohmann::json{
                     {"art_candidates",
                      {{"hero", nlohmann::json::array(
                                    {{{"id", 42}, {"url", "https://example.invalid/a.jpg"}}})}}},
                 })
          .has_value());
  // Right slot, wrong id.
  CHECK_FALSE(metadata::SelectArtwork(config, cache, "closed", "hero", 999).has_value());

  // SelectArtwork records the pick and points the slot at its file. Stores hand out URLs with raw
  // spaces (Epic's art names), which curl refuses as written.
  const fs::path spaced = dir / "EGS art (1).png";
  std::ofstream(spaced, std::ios::binary) << "\x89PNG spaced";
  AddCandidates(cache, "pick", "cover", {{5, picked}, {6, spaced}});
  REQUIRE(metadata::SelectArtwork(config, cache, "pick", "cover", 5).has_value());
  CHECK(cache.Read("pick")["artwork"].value("candidate_id", 0) == 5);
  CHECK(cache.ArtFor("pick", "cover").has_value());
  REQUIRE(metadata::SelectArtwork(config, cache, "pick", "cover", 6).has_value());
  CHECK(cache.Read("pick")["artwork"].value("candidate_id", 0) == 6);

  // An uploaded image becomes the slot's kept pick; anything but a readable PNG or JPEG of a sane
  // size is refused.
  std::vector<unsigned char> pixels(16 * 16 * 4, 200);
  std::string png;
  stbi_write_png_to_func(
      [](void* out, void* data, int size) {
        static_cast<std::string*>(out)->append(static_cast<char*>(data), size);
      },
      &png, 16, 16, 4, pixels.data(), 0);
  CHECK(metadata::UploadArtwork(config, cache, "upload", "hero", "").error().code ==
        "missing_image");
  CHECK(metadata::UploadArtwork(config, cache, "upload", "hero", "GIF89a").error().code ==
        "unsupported_image");
  CHECK(metadata::UploadArtwork(config, cache, "upload", "hero", "\x89PNG broken").error().code ==
        "unsupported_image");
  std::string bomb = png;  // its header claims 20000x20000
  for (const int offset : {16, 20}) bomb.replace(offset, 4, std::string("\x00\x00\x4e\x20", 4));
  CHECK(metadata::UploadArtwork(config, cache, "upload", "hero", bomb).error().code ==
        "unsupported_image");
  REQUIRE(metadata::UploadArtwork(config, cache, "upload", "hero", png).has_value());
  const nlohmann::json uploaded = cache.Read("upload");
  CHECK(uploaded["hero"].value("chosen", false));
  CHECK(uploaded["hero"].value("source", "") == "upload");
  CHECK(cache.ArtFor("upload", "hero").has_value());

  // Downloaded art is fitted to its slot: an opaque PNG cover shrinks to JPEG, a small
  // transparent logo stays.
  const auto write_png = [](const fs::path& file, int width, int height, int channels) {
    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) * height * channels, 128);
    if (channels == 4) {
      for (std::size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 0;
    }
    REQUIRE(stbi_write_png(file.c_str(), width, height, channels, pixels.data(), 0) != 0);
  };
  write_png(dir / "big.png", 930, 1395, 3);
  write_png(dir / "logo.png", 400, 100, 4);
  // Steam's icons are .ico, which stb can't read: kept as is, and typed as what it is.
  std::ofstream(dir / "icon.ico", std::ios::binary) << std::string("\0\0\1\0\1\0icon", 10);
  const auto url = [&](const char* name) { return "file://" + (dir / name).string(); };
  REQUIRE(
      cache
          .Write("fit",
                 nlohmann::json{
                     {"art_candidates",
                      {{"cover", nlohmann::json::array({{{"id", 1}, {"url", url("big.png")}}})},
                       {"logo", nlohmann::json::array({{{"id", 2}, {"url", url("logo.png")}}})},
                       {"icon", nlohmann::json::array({{{"id", 3}, {"url", url("icon.ico")}}})}}},
                 })
          .has_value());
  REQUIRE(metadata::SelectArtwork(config, cache, "fit", "cover", 1).has_value());
  REQUIRE(metadata::SelectArtwork(config, cache, "fit", "logo", 2).has_value());
  REQUIRE(metadata::SelectArtwork(config, cache, "fit", "icon", 3).has_value());
  CHECK(cache.ArtFor("fit", "icon")->content_type == "image/vnd.microsoft.icon");
  const auto cover = cache.ArtFor("fit", "cover");
  REQUIRE(cover.has_value());
  CHECK(cover->content_type == "image/jpeg");
  int width = 0, height = 0, channels = 0;
  REQUIRE(stbi_info(cover->file.c_str(), &width, &height, &channels) != 0);
  CHECK(width == metadata::SlotBox("cover").width);
  CHECK(height == metadata::SlotBox("cover").height);
  const auto logo = cache.ArtFor("fit", "logo");
  REQUIRE(logo.has_value());
  CHECK(logo->content_type == "image/png");
  CHECK(fs::file_size(logo->file) == fs::file_size(dir / "logo.png"));
  // Original art is never smaller than high.
  const metadata::Box high = metadata::SlotBox("cover", false, metadata::ArtSize::kHigh);
  const metadata::Box original = metadata::SlotBox("cover", false, metadata::ArtSize::kOriginal);
  CHECK(original.width >= high.width);
  CHECK(original.height >= high.height);

  // A refresh keeps art the user picked by hand.
  AddCandidates(cache, "refresh", "cover", {{5, picked}});
  REQUIRE(metadata::SelectArtwork(config, cache, "refresh", "cover", 5).has_value());
  REQUIRE(metadata::Fetch(config, cache, GameNamed("refresh")).has_value());
  const nlohmann::json info = cache.Read("refresh");
  CHECK(info["artwork"].value("candidate_id", 0) == 5);
  CHECK(ReadBytes(metadata::ArtworkDir(config, "refresh") /
                  info["artwork"].value("file", std::string())) == "\x89PNG picked");

  // Art whose file was deleted is missing, and a refresh downloads the same pick again.
  AddCandidates(cache, "restore", "cover", {{5, picked}});
  REQUIRE(metadata::SelectArtwork(config, cache, "restore", "cover", 5).has_value());
  CHECK_FALSE(metadata::ArtFilesMissing(config, "restore", cache.Read("restore")));
  fs::remove_all(metadata::ArtworkDir(config, "restore"));
  CHECK(metadata::ArtFilesMissing(config, "restore", cache.Read("restore")));
  REQUIRE(metadata::Fetch(config, cache, GameNamed("restore")).has_value());
  const nlohmann::json restored = cache.Read("restore");
  CHECK(restored["artwork"].value("chosen", false));
  CHECK(restored["artwork"].value("candidate_id", 0) == 5);
  CHECK_FALSE(metadata::ArtFilesMissing(config, "restore", restored));

  // A SelectArtwork that fails to download, or gets a page instead of an image, keeps the slot's
  // current image.
  const fs::path kept_art = metadata::ArtworkDir(config, "keep");
  fs::create_directories(kept_art);
  std::ofstream(kept_art / "cover.png") << "current";
  std::ofstream(dir / "page.png") << "<html>not found</html>";
  REQUIRE(
      cache
          .Write("keep",
                 nlohmann::json{
                     {"artwork", {{"file", "cover.png"}, {"content_type", "image/png"}}},
                     {"art_candidates",
                      {{"cover", nlohmann::json::array({{{"id", 5}, {"url", url("missing.png")}},
                                                        {{"id", 6}, {"url", url("page.png")}}})}}},
                 })
          .has_value());
  CHECK_FALSE(metadata::SelectArtwork(config, cache, "keep", "cover", 5).has_value());
  CHECK_FALSE(metadata::SelectArtwork(config, cache, "keep", "cover", 6).has_value());
  CHECK(ReadBytes(kept_art / "cover.png") == "current");

  // FetchCandidateThumbs caches each listed preview and reports which failed. file:// candidates
  // keep this offline: curl fetches them the same way.
  const fs::path thumb = dir / "thumb.png";
  std::ofstream(thumb, std::ios::binary) << "\x89PNG fake";
  REQUIRE(cache
              .Write("thumbs",
                     nlohmann::json{
                         {"art_candidates",
                          {{"cover", nlohmann::json::array({
                                         {{"id", 1}, {"url", "file://" + thumb.string()}},
                                         {{"id", 2},
                                          {"url", "https://example.invalid/big.jpg"},
                                          {"thumb", "file://" + thumb.string()}},
                                         {{"id", 3}, {"url", url("missing.png")}},
                                     })}}},
                     })
              .has_value());
  CHECK(metadata::CandidateThumbFile(config, "thumbs", "cover", 1).empty());
  const Result<metadata::ThumbBatch> batch =
      metadata::FetchCandidateThumbs(config, cache, "thumbs", "cover", {1, 2, 3, 4});
  REQUIRE(batch.has_value());
  CHECK(std::set<std::int64_t>(batch->ready.begin(), batch->ready.end()) ==
        std::set<std::int64_t>{1, 2});
  // 3's file doesn't exist; 4 isn't a candidate at all.
  CHECK(std::set<std::int64_t>(batch->failed.begin(), batch->failed.end()) ==
        std::set<std::int64_t>{3, 4});
  CHECK_FALSE(metadata::CandidateThumbFile(config, "thumbs", "cover", 2).empty());
  CHECK(metadata::CandidateThumbFile(config, "thumbs", "cover", 3).empty());
  // Cached now: a second batch doesn't fetch it again.
  fs::remove(thumb);
  const Result<metadata::ThumbBatch> again =
      metadata::FetchCandidateThumbs(config, cache, "thumbs", "cover", {1});
  REQUIRE(again.has_value());
  CHECK(again->ready == std::vector<std::int64_t>{1});
  // The slot names a file, so anything but a plain word is refused.
  CHECK_FALSE(metadata::FetchCandidateThumbs(config, cache, "thumbs", "../cover", {1}).has_value());
  CHECK(metadata::CandidateThumbFile(config, "thumbs", "../cover", 1).empty());
  // Kept apart from the game's art, which a clear leaves alone.
  const fs::path art = metadata::ArtworkDir(config, "thumbs") / "cover.png";
  test::Touch(art, "art");
  metadata::ClearCandidateThumbs(config);
  CHECK(metadata::CandidateThumbFile(config, "thumbs", "cover", 1).empty());
  CHECK(fs::exists(art));

  // A removed cover leaves the placeholder and stays removed through a refresh.
  AddCandidates(cache, "remove", "cover", {{5, picked}});
  REQUIRE(metadata::SelectArtwork(config, cache, "remove", "cover", 5).has_value());
  REQUIRE(cache.ArtFor("remove", "cover").has_value());
  CHECK_FALSE(metadata::RemoveArtwork(config, cache, "remove", "banner").has_value());
  REQUIRE(metadata::RemoveArtwork(config, cache, "remove", "cover").has_value());
  CHECK_FALSE(cache.ArtFor("remove", "cover").has_value());
  CHECK_FALSE(cache.ArtVersions("remove").contains("cover"));
  // A store title without a cover would be fetched again; one removed by hand isn't.
  REQUIRE(config.Set("metadata.title_details", false).has_value());
  CHECK_FALSE(metadata::TitleNeedsFetch(config, cache, "remove"));
  REQUIRE(metadata::Fetch(config, cache, GameNamed("remove")).has_value());
  CHECK_FALSE(cache.ArtFor("remove", "cover").has_value());
  REQUIRE(config.Set("metadata.title_details", true).has_value());

  // FetchCandidatePage fails before asking SteamGridDB when it can't.
  CHECK(metadata::FetchCandidatePage(config, cache, "page", "banner", 0).error().code ==
        "invalid_type");
  CHECK(metadata::FetchCandidatePage(config, cache, "page", "cover", 0).error().code ==
        "no_steamgriddb_key");
  // A logo style isn't a cover's, and adult art only comes with steamgriddb.nsfw.
  CHECK(metadata::FetchCandidatePage(config, cache, "page", "cover", 0, {}, {.style = "official"})
            .error()
            .code == "invalid_style");
  CHECK(metadata::FetchCandidatePage(config, cache, "page", "cover", 0, {},
                                     {.style = {}, .adult = true})
            .error()
            .code == "adult_art_off");
  // A key, but no SteamGridDB match recorded for the game.
  REQUIRE(config.Set("steamgriddb.api_key", std::string("test-key")).has_value());
  CHECK(metadata::FetchCandidatePage(config, cache, "page", "cover", 0).error().code ==
        "no_steamgriddb_match");
}

TEST_CASE("The fetch queue runs each game once and reports failures, and titles go stale on time") {
  // With no key every fetch fails offline, so the published events show which fetches ran.
  // metadata_ready has to mean there is something to show, or a frontend refreshing its art on it
  // refreshes into the same placeholder.
  MetadataEnv env("metadata-queue");
  config::Config& config = env.config;
  store::MetadataStore& cache = env.cache;
  REQUIRE(config.Set("metadata.fetch", false).has_value());

  const auto run = [&config, &cache](bool force) {
    api::EventBus events;
    model::Game game;
    game.id = "celeste";
    game.name = "Celeste";
    {
      metadata::FetchQueue queue(cache);
      queue.Enqueue(config, events, game, force);
      queue.WaitIdle();
    }
    return events.Since(0);
  };

  // Enqueue skips when metadata is off unless forced; a failure is only metadata_failed.
  CHECK(run(/*force=*/false).empty());
  const std::vector<model::Event> forced = run(/*force=*/true);
  REQUIRE(forced.size() == 1);
  CHECK(forced[0].type == "game.metadata_failed");
  CHECK(forced[0].payload.value("id", std::string()) == "celeste");
  CHECK(forced[0].payload.value("code", std::string()) == "no_steamgriddb_key");
  REQUIRE(config.Set("metadata.fetch", true).has_value());
  const std::vector<model::Event> enabled = run(/*force=*/false);
  REQUIRE(enabled.size() == 1);
  CHECK(enabled[0].type == "game.metadata_failed");

  // Every queued game runs once, through a bounded set of workers.
  api::EventBus events;
  {
    metadata::FetchQueue queue(cache);
    for (int i = 0; i < 40; ++i) {
      model::Game game;
      game.id = "bulk-" + std::to_string(i);
      game.name = game.id;
      queue.Enqueue(config, events, game, /*force=*/true);
    }
    queue.WaitIdle();
  }
  std::set<std::string> fetched;
  for (const model::Event& event : events.Since(0)) {
    if (event.type == "game.metadata_failed")
      fetched.insert(event.payload.value("id", std::string()));
  }
  CHECK(fetched.size() == 40);

  // A store title needs fetching until it has a cover and details newer than
  // metadata.refresh_days.
  const fs::path title_art = metadata::ArtworkDir(config, "gog-1");
  fs::create_directories(title_art);
  std::ofstream(title_art / "cover.jpg") << "cover";
  const auto write = [&](std::int64_t fetched_at, int version = 2) {
    REQUIRE(cache
                .Write("gog-1", {{"artwork", {{"file", "cover.jpg"}}},
                                 {"details_fetched", fetched_at},
                                 {"details_version", version}})
                .has_value());
  };
  CHECK(metadata::TitleNeedsFetch(config, cache, "gog-1"));  // nothing cached
  REQUIRE(config.Set("metadata.refresh_days", 30).has_value());
  write(model::NowSeconds());
  CHECK_FALSE(metadata::TitleNeedsFetch(config, cache, "gog-1"));
  write(model::NowSeconds(), 1);  // fetched before Steam's trailer streams
  CHECK(metadata::TitleNeedsFetch(config, cache, "gog-1"));
  write(model::NowSeconds() - 37 * 86400);  // past 30 days and a game's 20% spread
  CHECK(metadata::TitleNeedsFetch(config, cache, "gog-1"));
  REQUIRE(config.Set("metadata.refresh_days", 0).has_value());
  CHECK_FALSE(metadata::TitleNeedsFetch(config, cache, "gog-1"));
  REQUIRE(config.Set("metadata.title_details", false).has_value());
  write(0);
  CHECK_FALSE(metadata::TitleNeedsFetch(config, cache, "gog-1"));

  // PruneOrphanArt removes old art folders with no cached record and keeps the rest.
  const auto folder = [&](const std::string& id, bool old) {
    const fs::path path = metadata::ArtworkDir(config, id);
    fs::create_directories(path);
    std::ofstream(path / "cover.jpg") << "cover";
    if (old) fs::last_write_time(path, fs::file_time_type::clock::now() - std::chrono::days(2));
    return path;
  };
  const fs::path orphan = folder("gone", true);
  const fs::path fresh = folder("fetching", false);
  const fs::path kept = folder("celeste", true);
  REQUIRE(cache.Write("celeste", {{"artwork", {{"file", "cover.jpg"}}}}).has_value());
  metadata::PruneOrphanArt(config, cache);
  CHECK_FALSE(fs::exists(orphan));
  CHECK(fs::exists(fresh));
  CHECK(fs::exists(kept));
}

TEST_CASE(
    "A store title that isn't installed has its art chosen like a game's, and links to its page") {
  test::LiveServer server(TempDir("metadata-title-art"));
  store::MetadataStore& cache = server.games().Metadata();
  REQUIRE(cache.WriteCatalog("gog", {{.ref = "7", .title = "Hollow Knight"}}).has_value());
  const fs::path image = TempDir("metadata-title-art-files") / "pick.png";
  std::ofstream(image, std::ios::binary) << "\x89PNG pick";
  REQUIRE(cache
              .Write("gog-7",
                     nlohmann::json{
                         {"art_candidates",
                          {{"cover", nlohmann::json::array({{{"id", 3},
                                                             {"url", "file://" + image.string()},
                                                             {"source", "steamgriddb"}},
                                                            {{"id", -1},
                                                             {"url", "https://example.invalid/c"},
                                                             {"source", "gog_gamesdb"}}})}}}})
              .has_value());
  httplib::Client client = server.Client();

  const auto metadata = client.Get("/v1/games/gog-7/metadata");
  REQUIRE(metadata != nullptr);
  CHECK(metadata->status == 200);
  // Not in the store's list: no such title.
  const auto unknown = client.Get("/v1/games/gog-8/metadata");
  REQUIRE(unknown != nullptr);
  CHECK(unknown->status == 404);

  const nlohmann::json picked = test::AwaitJob(
      client, client.Post("/v1/games/gog-7/artwork?type=cover",
                          nlohmann::json{{"candidate_id", 3}}.dump(), "application/json"));
  CHECK(picked.value("state", std::string()) == "finished");
  CHECK(cache.ArtFor("gog-7", "cover").has_value());
  CHECK(test::WaitForEvent(server.events(), "game.artwork_selected").has_value());

  const nlohmann::json removed =
      test::AwaitJob(client, client.Delete("/v1/games/gog-7/artwork?type=cover"));
  CHECK(removed.value("state", std::string()) == "finished");
  CHECK_FALSE(cache.ArtFor("gog-7", "cover").has_value());
  const auto served = client.Get("/v1/library/artwork?source=gog&ref=7");
  REQUIRE(served != nullptr);
  CHECK(served->status == 404);

  // Another SteamGridDB match keeps the store's own art to pick from, and drops SteamGridDB's.
  const auto matched =
      client.Post("/v1/games/gog-7/metadata/match", nlohmann::json{{"steamgriddb_id", 42}}.dump(),
                  "application/json");
  REQUIRE(matched != nullptr);
  CHECK(matched->status == 200);
  const nlohmann::json info = cache.Read("gog-7");
  CHECK(info.value("steamgriddb_id", 0) == 42);
  REQUIRE(info["art_candidates"]["cover"].size() == 1);
  CHECK(info["art_candidates"]["cover"][0].value("id", 0) == -1);

  // A store's titles and its installed games link to their store pages.
  REQUIRE(server.games()
              .Metadata()
              .WriteCatalog("gog", {{.ref = "7",
                                     .title = "Hollow Knight",
                                     .url = "https://www.gog.com/game/hollow_knight"},
                                    {.ref = "8", .title = "No Page"}})
              .has_value());
  model::Game gog;
  gog.id = "gog-7";
  gog.name = "Hollow Knight";
  gog.source = "gog";
  gog.source_ref = "7";
  REQUIRE(server.games().Upsert(gog).has_value());
  model::Game steam;
  steam.id = "steam-620";
  steam.name = "Portal 2";
  steam.source = "steam";
  steam.runner_ref = "steam:620";
  REQUIRE(server.games().Upsert(steam).has_value());
  model::Game own;
  own.id = "own";
  own.name = "Own";
  REQUIRE(server.games().Upsert(own).has_value());
  const auto listing = client.Get("/v1/library?source=gog");
  REQUIRE(listing != nullptr);
  REQUIRE(listing->status == 200);
  const nlohmann::json titles = nlohmann::json::parse(listing->body);
  REQUIRE(titles.size() == 2);
  CHECK(titles[0].value("store_url", std::string()) == "https://www.gog.com/game/hollow_knight");
  CHECK_FALSE(titles[1].contains("store_url"));

  const auto page = [&](const std::string& id) {
    const auto got = client.Get("/v1/games/" + id);
    REQUIRE(got != nullptr);
    REQUIRE(got->status == 200);
    return nlohmann::json::parse(got->body).value("store_url", std::string());
  };
  CHECK(page("gog-7") == "https://www.gog.com/game/hollow_knight");
  CHECK(page("steam-620") == "https://store.steampowered.com/app/620");
  CHECK(page("own").empty());
}

TEST_CASE("Fetching turned off under the old setting's name stays off") {
  test::TestEnv env("metadata-off-carried");
  test::Touch(env.dir / "settings.toml", "[metadata]\nenabled = false\n");
  env.config.Load();
  REQUIRE(env.config.GetBool("metadata.fetch"));
  migrate::TurnMetadataOff(env.config);
  CHECK_FALSE(env.config.GetBool("metadata.fetch"));

  test::TestEnv on("metadata-on-carried");
  test::Touch(on.dir / "settings.toml", "[metadata]\nenabled = true\n");
  on.config.Load();
  migrate::TurnMetadataOff(on.config);
  CHECK(on.config.GetBool("metadata.fetch"));
}

namespace {

// Steam's answers for apps 411 and 412: their store items, and pages with a full screenshot and
// its thumbnail, or a full one alone.
std::optional<std::string> SteamAnswer(const std::string& url, std::atomic<int>* item_requests) {
  if (url.contains("GetItems")) {
    if (item_requests != nullptr) ++*item_requests;
    return R"({"response": {"store_items": [{"appid": 411, "success": 1}, {"appid": 412, "success": 1}]}})";
  }
  if (url.contains("appdetails")) {
    const std::string appid = url.contains("appids=411") ? "411" : "412";
    return "{\"" + appid +
           R"(": {"success": true, "data": {"screenshots": [{"path_full": "https://s/full.jpg", "path_thumbnail": "https://s/thumb.jpg"}, {"path_full": "https://s/old.jpg"}]}}})";
  }
  return "{}";
}

}  // namespace

TEST_CASE("A game's screenshots are kept with their thumbnails") {
  MetadataEnv env("metadata-thumbs");
  const test::FakeNet net([](const std::string& url) { return SteamAnswer(url, nullptr); });
  REQUIRE(env.cache.Write("g411", nlohmann::json{{"source", "steam"}}).has_value());
  model::Game game = GameNamed("g411");
  game.runner_ref = "steam:411";
  REQUIRE(metadata::RefreshDetails(env.config, env.cache, game).has_value());
  // The thumbnail, or the full image where Steam gave none.
  const nlohmann::json steam = env.cache.Read("g411")["steam"];
  CHECK(steam["screenshots"] == nlohmann::json::array({"https://s/full.jpg", "https://s/old.jpg"}));
  CHECK(steam["screenshot_thumbs"] ==
        nlohmann::json::array({"https://s/thumb.jpg", "https://s/old.jpg"}));
}

TEST_CASE("Steam games queued together ask for their store items in one request") {
  MetadataEnv env("metadata-steam-batch");
  std::atomic<int> item_requests = 0;
  const test::FakeNet net(
      [&item_requests](const std::string& url) { return SteamAnswer(url, &item_requests); });
  std::vector<model::Game> games;
  for (const char* app : {"411", "412"}) {
    model::Game game = GameNamed(std::string("g") + app);
    game.runner_ref = std::string("steam:") + app;
    REQUIRE(env.cache.Write(game.id, nlohmann::json{{"source", "steam"}}).has_value());
    games.push_back(game);
  }
  api::EventBus events;
  {
    metadata::FetchQueue queue(env.cache);
    queue.EnqueueStale(env.config, events, games);
    queue.WaitIdle();
  }
  CHECK(item_requests == 1);
  for (const char* id : {"g411", "g412"})
    CHECK(env.cache.Read(id)["steam"].contains("screenshot_thumbs"));
}
