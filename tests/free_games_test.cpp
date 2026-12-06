#include <doctest.h>

#include <json.hpp>
#include <string>

#include "freegames/FreeGames.h"
#include "itch/ItchKeyless.h"

using namespace mira;

TEST_CASE("the built-in free games list keeps every game it names") {
  const auto manifest = freegames::Current();
  REQUIRE(manifest != nullptr);
  CHECK(manifest->games.size() > 50);
  for (const freegames::Game& game : manifest->games) {
    INFO(game.id);
    CHECK(std::ranges::contains(manifest->categories, game.category));
    CHECK(game.cover.starts_with("https://"));
    for (const freegames::File& file : game.files)
      CHECK((file.sha256.size() == 64 || !file.itch.empty() || file.url.contains("etmain")));
  }
}

TEST_CASE("a free game that could write outside its folder is skipped") {
  const auto parsed = freegames::Parse(R"({"schema": 1, "games": [
    {"id": "ok", "title": "Ok", "exe": "ok", "files": [{"url": "https://x/a.zip"}]},
    {"id": "out", "title": "Out", "exe": "../../bin/sh"},
    {"id": "into", "title": "Into", "exe": "a", "files": [{"url": "https://x/a", "into": "../a"}]},
    {"id": "file", "title": "File", "exe": "a", "files": [{"url": "file:///etc/passwd"}]},
    {"id": "art", "title": "Art", "exe": "a", "cover": "file:///etc/passwd"},
    {"id": "pkg", "title": "Pkg", "exe": "a", "packages": [{"package": "--config=/tmp/x"}]},
    {"id": "web", "title": "Web", "platform": "web", "exe": "index.html"},
    {"id": "typed", "title": "Typed", "exe": "a", "files": [{"itch": "a/b", "upload": "12"}]},
    {"id": "Bad Id", "title": "Bad", "exe": "a"}]})");
  REQUIRE(parsed);
  REQUIRE(parsed->games.size() == 1);
  CHECK(parsed->games[0].id == "ok");
  CHECK_FALSE(freegames::Parse(R"({"schema": 99, "games": []})"));
  CHECK_FALSE(freegames::Parse(R"({"schema": "1", "games": []})"));
}

TEST_CASE("itch.io game links") {
  const auto page = itch::ParsePageRef("https://ZenoRogue.itch.io/hyperrogue?x=1");
  REQUIRE(page);
  CHECK(page->Url() == "https://zenorogue.itch.io/hyperrogue");
  CHECK(itch::ParsePageRef("noelcody/moss-moss")->game == "moss-moss");
  CHECK_FALSE(itch::ParsePageRef("https://itch.io/c/123/name"));
  CHECK_FALSE(itch::ParsePageRef("https://evil.itch.io/../x"));
}
