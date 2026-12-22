#include <doctest.h>

#include <QAbstractItemModelTester>
#include <QCoreApplication>
#include <QPersistentModelIndex>
#include <set>
#include <string>
#include <vector>

#include "library/GameLibraryModel.h"
#include "library/GameTileDelegate.h"

using namespace mira_gui;

namespace {

GameSummary Game(const std::string& id, const std::string& name, std::vector<std::string> tags = {},
                 const std::string& source = "scan") {
  GameSummary game;
  game.id = id;
  game.name = name;
  game.status = "ready";
  game.tags = std::move(tags);
  game.source = source;
  return game;
}

std::vector<std::string> Shown(const GameFilterProxy& proxy) {
  std::vector<std::string> ids;
  for (int row = 0; row < proxy.rowCount(); ++row) {
    ids.push_back(proxy.index(row, 0).data(GameTileDelegate::IdRole).toString().toStdString());
  }
  return ids;
}

}  // namespace

TEST_CASE("A relist keeps the rows it still lists, so a view's selection survives it") {
  GameLibraryModel library;
  library.Replace({Game("a", "Alpha"), Game("b", "Beta"), Game("c", "Gamma")});
  const QPersistentModelIndex beta = library.IndexOf("b");

  GameSummary renamed = Game("b", "Beta Remastered");
  library.Replace({Game("a", "Alpha"), renamed});

  REQUIRE(beta.isValid());
  CHECK(beta.data(GameTileDelegate::NameRole).toString() == "Beta Remastered");
  CHECK(library.Find("c") == nullptr);
  CHECK(library.Games().size() == 2);
}

TEST_CASE("The library says it changed only when a game did, and once it's first listed") {
  GameLibraryModel library;
  int changes = 0;
  QObject::connect(&library, &GameLibraryModel::Changed, [&changes] { ++changes; });
  const auto settle = [] { QCoreApplication::sendPostedEvents(); };

  library.Replace({});  // an empty library is known too
  settle();
  CHECK(changes == 1);
  library.Upsert({Game("a", "Celeste"), Game("b", "Balatro")});
  settle();
  CHECK(changes == 2);
  // The same records again (an echo of the GUI's own edit, a replay) change nothing shown.
  library.Upsert({Game("a", "Celeste")});
  library.Replace({Game("a", "Celeste"), Game("b", "Balatro")});
  settle();
  CHECK(changes == 2);
  library.Upsert({Game("b", "Balatro", {"Roguelike"})});
  settle();
  CHECK(changes == 3);
}

TEST_CASE("Removing scattered games, a source, or everything keeps each row where views expect") {
  GameLibraryModel library;
  // Aborts the test run on any row signal that disagrees with the model's contents.
  QAbstractItemModelTester tester(&library, QAbstractItemModelTester::FailureReportingMode::Fatal);
  library.Replace({Game("a", "A"), Game("b", "B", {}, "epic"), Game("c", "C"),
                   Game("d", "D", {}, "epic"), Game("e", "E"), Game("f", "F")});
  const auto ids = [&] {
    std::vector<std::string> out;
    for (const GameSummary& game : library.Games()) out.push_back(game.id);
    return out;
  };
  const auto findable = [&] {
    for (const GameSummary& game : library.Games()) {
      const QVariant id = library.IndexOf(game.id).data(GameTileDelegate::IdRole);
      if (id.toString().toStdString() != game.id) return false;
    }
    return true;
  };

  library.Remove({"a", "e", "c", "nope"});  // not adjacent, out of order, one unknown
  CHECK(ids() == std::vector<std::string>{"b", "d", "f"});
  CHECK(findable());

  library.RemoveSource("epic");
  CHECK(ids() == std::vector<std::string>{"f"});
  CHECK(findable());

  // A batch naming one new game twice adds it once, as its last copy says.
  library.Upsert({Game("g", "First"), Game("g", "Second")});
  CHECK(ids() == std::vector<std::string>{"f", "g"});
  CHECK(library.Find("g")->name == "Second");

  library.Remove({"f", "g"});
  CHECK(library.Games().empty());
  CHECK(library.Find("f") == nullptr);
}

TEST_CASE("Hidden mode shows only hidden games under every filter, and launchers never show") {
  GameLibraryModel library;
  GameSummary unplayed_hidden = Game("u", "Unplayed", {"hidden"});
  GameSummary played_hidden = Game("h", "Hushed", {"hidden"});
  played_hidden.last_played_at = 100;
  library.Replace(
      {Game("a", "Alpha"), played_hidden, unplayed_hidden, Game("l", "Launcher", {}, "launcher")});
  GameFilterProxy proxy(&library);

  CHECK(Shown(proxy) == std::vector<std::string>{"a"});
  library.SetShowingHidden(true);
  CHECK(Shown(proxy) == std::vector<std::string>{"h", "u"});
  proxy.SetFilterKey("never");
  CHECK(Shown(proxy) == std::vector<std::string>{"u"});
  library.SetShowingHidden(false);
  CHECK(Shown(proxy) == std::vector<std::string>{"a"});
}

TEST_CASE("A search lists its matches outside the page's filters apart, within the same page") {
  GameLibraryModel library;
  library.Replace({Game("c", "Celeste", {"Platformer"}), Game("h", "Hollow Knight"),
                   Game("cs", "Celeste Classic", {}, "itch"), Game("b", "Balatro")});
  GameFilterProxy page(&library);
  GameFilterProxy outside(&library);
  outside.SetOutsideOf(&page);
  page.SetTags({"Platformer"});

  // No search, nothing outside.
  CHECK(Shown(outside).empty());
  page.SetSearch("celeste");
  outside.SetSearch("celeste");
  CHECK(Shown(page) == std::vector<std::string>{"c"});
  CHECK(Shown(outside) == std::vector<std::string>{"cs"});
  // A filter dropped puts the game back in the page and takes it out of the other list.
  page.SetTags({});
  CHECK(Shown(outside).empty());

  // A source page's other list stays within its source.
  GameFilterProxy itch(&library);
  GameFilterProxy itch_outside(&library);
  itch.SetSource("itch");
  itch_outside.SetSource("itch");
  itch_outside.SetOutsideOf(&itch);
  itch.SetOnly(std::set<std::string>{});  // a category with nothing in it
  itch.SetSearch("celeste");
  itch_outside.SetSearch("celeste");
  CHECK(Shown(itch_outside) == std::vector<std::string>{"cs"});
}

TEST_CASE("The matches outside the filters survive the library emptying at once") {
  GameLibraryModel library;
  GameFilterProxy page(&library);
  GameFilterProxy outside(&library);
  outside.SetOutsideOf(&page);
  library.Replace({Game("a", "Alpha"), Game("b", "Beta")});
  CHECK(Shown(page).size() == 2);
  CHECK(Shown(outside).empty());
  library.Remove({"a", "b"});
  CHECK(Shown(page).empty());
  CHECK(Shown(outside).empty());
}

TEST_CASE("A source kept off the library page still shows its games on its own page") {
  GameLibraryModel library;
  library.Replace({Game("a", "Alpha"), Game("steam-1", "Celeste", {}, "steam")});
  GameFilterProxy library_page(&library);
  GameFilterProxy steam_page(&library);
  steam_page.SetSource("steam");

  library.SetSourcesOffLibrary({"steam"});
  CHECK(Shown(library_page) == std::vector<std::string>{"a"});
  CHECK(Shown(steam_page) == std::vector<std::string>{"steam-1"});
  library.SetSourcesOffLibrary({});
  CHECK(Shown(library_page) == std::vector<std::string>{"a", "steam-1"});
}

TEST_CASE(
    "Apps and games get their own filters, apps can leave All or the library, and apps never count "
    "as unplayed") {
  GameLibraryModel library;
  library.Replace({Game("g", "Game"), Game("w", "Writer", {"app"})});
  GameFilterProxy proxy(&library);

  CHECK(Shown(proxy) == std::vector<std::string>{"g", "w"});
  proxy.SetAppsIn(AppsIn::AppsTab);
  CHECK(Shown(proxy) == std::vector<std::string>{"g"});
  proxy.SetFilterKey("apps");
  CHECK(Shown(proxy) == std::vector<std::string>{"w"});
  proxy.SetFilterKey("games");
  CHECK(Shown(proxy) == std::vector<std::string>{"g"});
  proxy.SetFilterKey("never");
  CHECK(Shown(proxy) == std::vector<std::string>{"g"});
  proxy.SetAppsIn(AppsIn::Search);
  proxy.SetFilterKey("apps");
  CHECK(Shown(proxy).empty());
  proxy.SetSearch("writer");
  CHECK(Shown(proxy) == std::vector<std::string>{"w"});
}

TEST_CASE("Needs attention lists games not set up beside missing ones") {
  GameSummary unsure = Game("u", "Unsure");
  unsure.status = "not_set_up";
  GameSummary broken = Game("b", "Gone");
  broken.status = "missing";
  GameLibraryModel library;
  library.Replace({Game("f", "Fine"), unsure, broken});
  GameFilterProxy proxy(&library);

  proxy.SetFilterKey("attention");
  CHECK(Shown(proxy) == std::vector<std::string>{"b", "u"});
}

TEST_CASE("A source's view lists only that source's games, hidden ones only in hidden mode") {
  GameLibraryModel library;
  library.Replace({Game("a", "Alpha"), Game("e1", "Epic One", {}, "epic"),
                   Game("e2", "Epic Two", {"hidden"}, "epic")});
  GameFilterProxy proxy(&library);
  proxy.SetSource("epic");
  CHECK(Shown(proxy) == std::vector<std::string>{"e1"});
  library.SetShowingHidden(true);
  CHECK(Shown(proxy) == std::vector<std::string>{"e2"});
  library.SetShowingHidden(false);

  // Local is every game from no source, never a store's game or its launcher.
  library.Replace({Game("a", "Alpha"), Game("m", "Manual", {}, "manual"),
                   Game("d", "Desktop", {}, "desktop-entry"), Game("s", "Steam One", {}, "steam"),
                   Game("l", "Launcher", {}, "launcher")});
  proxy.SetSource("local");
  CHECK(Shown(proxy) == std::vector<std::string>{"a", "d", "m"});
}

TEST_CASE("Search matches names and the user's tags, and #word only tags") {
  GameLibraryModel library;
  library.Replace({Game("q", "Quest of Ages", {"RPG", "Indie"}), Game("r", "Rapid", {"Strategy"}),
                   Game("p", "Pinned Thing", {"favorite", "app"}), Game("i", "Indigo")});
  GameFilterProxy proxy(&library);

  proxy.SetSearch("rpg");
  CHECK(Shown(proxy) == std::vector<std::string>{"q"});
  proxy.SetSearch("ind");  // Indigo by name, Quest by its Indie tag
  CHECK(Shown(proxy) == std::vector<std::string>{"i", "q"});
  proxy.SetSearch("#ind");
  CHECK(Shown(proxy) == std::vector<std::string>{"q"});
  proxy.SetSearch("quest #indie");
  CHECK(Shown(proxy) == std::vector<std::string>{"q"});
  proxy.SetSearch("rapid #indie");
  CHECK(Shown(proxy).empty());
  // Accents and case are left out, in any script.
  library.Replace({Game("p", "Pokémon Café"), Game("w", "Ведьмак 3"), Game("j", "ポケモン")});
  proxy.SetSearch("pokemon cafe");
  CHECK(Shown(proxy) == std::vector<std::string>{"p"});
  proxy.SetSearch("ВЕДЬМАК");
  CHECK(Shown(proxy) == std::vector<std::string>{"w"});
  proxy.SetSearch("ポケ");
  CHECK(Shown(proxy) == std::vector<std::string>{"j"});
  library.Replace({Game("q", "Quest of Ages", {"RPG", "Indie"}), Game("r", "Rapid", {"Strategy"}),
                   Game("p", "Pinned Thing", {"favorite", "app"}), Game("i", "Indigo")});
  // Tags Mira gives a meaning to have their own filters, so search ignores them.
  proxy.SetSearch("#fav");
  CHECK(Shown(proxy).empty());
  proxy.SetSearch("app");
  CHECK(Shown(proxy).empty());
}

TEST_CASE("Picked tags all have to match, and never bring hidden games outside hidden mode") {
  GameLibraryModel library;
  library.Replace({Game("a", "Alpha", {"RPG", "Indie"}), Game("b", "Beta", {"rpg"}),
                   Game("h", "Hushed", {"RPG", "Indie", "hidden"})});
  GameFilterProxy proxy(&library);

  proxy.SetTags({"RPG"});
  CHECK(Shown(proxy) == std::vector<std::string>{"a", "b"});
  proxy.SetTags({"RPG", "indie"});
  CHECK(Shown(proxy) == std::vector<std::string>{"a"});
  library.SetShowingHidden(true);
  CHECK(Shown(proxy) == std::vector<std::string>{"h"});
  library.SetShowingHidden(false);
  proxy.SetTags({});
  CHECK(Shown(proxy) == std::vector<std::string>{"a", "b"});
}

TEST_CASE("Search, the sidebar sort, and running all follow the model's changes") {
  GameLibraryModel library;
  library.Replace({Game("b", "Beta"), Game("a", "Alpha"), Game("c", "Gamma")});
  GameFilterProxy proxy(&library);
  QAbstractItemModelTester tester(&proxy, QAbstractItemModelTester::FailureReportingMode::Fatal);

  CHECK(Shown(proxy) == std::vector<std::string>{"a", "b", "c"});
  proxy.SetSort("name", /*descending=*/true);
  CHECK(Shown(proxy) == std::vector<std::string>{"c", "b", "a"});

  proxy.SetSearch("  ga ");
  CHECK(Shown(proxy) == std::vector<std::string>{"c"});
  proxy.SetSearch("");

  proxy.SetFilterKey("running");
  CHECK(Shown(proxy).empty());
  library.SetRunning("a", true);
  CHECK(Shown(proxy) == std::vector<std::string>{"a"});
  library.Remove({"a"});
  CHECK(Shown(proxy).empty());
}

TEST_CASE(
    "Recently played lists running games first and keeps to its count; apps only while they run") {
  const auto played = [](const std::string& id, std::int64_t at,
                         std::vector<std::string> tags = {}) {
    GameSummary game = Game(id, id, std::move(tags));
    game.last_played_at = at;
    return game;
  };
  GameLibraryModel library;
  library.Replace({played("old", 100), played("mid", 200), played("new", 300), played("older", 50),
                   played("writer", 400, {"app"}), played("secret", 500, {"hidden"}),
                   Game("never", "never")});
  const auto ids = [&](int count) {
    std::vector<std::string> out;
    for (const GameSummary* game : library.RecentlyPlayed(count)) out.push_back(game->id);
    return out;
  };

  CHECK(ids(3) == std::vector<std::string>{"new", "mid", "old"});
  // Launching one of the three moves it to the top; nothing older takes a fourth place.
  library.SetRunning("mid", true);
  CHECK(ids(3) == std::vector<std::string>{"mid", "new", "old"});
  library.SetRunning("older", true);
  CHECK(ids(3) == std::vector<std::string>{"mid", "older", "new"});
  // A running game always shows, past the count; an app only while it runs:
  // closed, "writer" took no place above, though it was played last.
  library.SetRunning("writer", true);
  CHECK(ids(2) == std::vector<std::string>{"mid", "older", "writer"});
  CHECK(ids(0).size() == 3);
  // Hidden ones never, even running; hidden mode lists only them.
  library.SetRunning("secret", true);
  CHECK(ids(0).size() == 3);
  // A game with a tool open shows like a running one, even never played.
  GameSummary modded = Game("never", "never");
  modded.tools = {"Vortex"};
  library.Upsert({modded});
  CHECK(ids(0) == std::vector<std::string>{"mid", "older", "writer", "never"});
  library.SetRunning("secret", false);
  const std::vector<const GameSummary*> hidden = library.RecentlyPlayed(3, /*hidden=*/true);
  REQUIRE(hidden.size() == 1);
  CHECK(hidden[0]->id == "secret");
}

TEST_CASE("Sort and search follow a game's name through a rename and a removal") {
  GameLibraryModel library;
  library.Replace(
      {Game("a", "The Zebra"), Game("b", "Éclair"), Game("c", "apple"), Game("d", "Dune")});
  GameFilterProxy proxy(&library);
  proxy.SetSort("name", false);
  proxy.sort(0);
  CHECK(Shown(proxy) == std::vector<std::string>{"c", "d", "b", "a"});
  proxy.SetSearch("eclair");
  CHECK(Shown(proxy) == std::vector<std::string>{"b"});

  library.Upsert({Game("b", "Zéro")});  // renamed: sorts and searches under its new name
  proxy.SetSearch("");
  CHECK(Shown(proxy) == std::vector<std::string>{"c", "d", "a", "b"});
  proxy.SetSearch("eclair");
  CHECK(Shown(proxy).empty());
  proxy.SetSearch("zero");
  CHECK(Shown(proxy) == std::vector<std::string>{"b"});

  library.Remove({"c"});  // the rows after it keep their own keys
  proxy.SetSearch("");
  CHECK(Shown(proxy) == std::vector<std::string>{"d", "a", "b"});
  proxy.SetSearch("the zeb");
  CHECK(Shown(proxy) == std::vector<std::string>{"a"});
}
