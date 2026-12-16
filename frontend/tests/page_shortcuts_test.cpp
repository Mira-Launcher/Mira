#include <doctest.h>

#include "app/PageShortcuts.h"

using namespace mira_gui;
namespace pages = page_shortcuts;

namespace {

// The library's filters as it lists them for a jump: its tabs, then the filter menu's others.
const std::vector<std::pair<QString, QString>> kFilters = {{"all", "All"},
                                                           {"games", "Games"},
                                                           {"apps", "Apps"},
                                                           {"ready", "Installed"},
                                                           {"not_installed", "Not installed"},
                                                           {"running", "Playing now"}};

// What each Ctrl+digit opens with these sources and tags and the picks loaded now.
std::vector<std::string> Opens(const std::vector<std::pair<QString, QString>>& sources,
                               const std::vector<std::string>& tags) {
  const auto defaults = pages::Defaults(kFilters, sources, tags);
  std::vector<std::string> opens;
  for (int digit = 0; digit < pages::kCount; ++digit) opens.push_back(pages::For(digit, defaults));
  return opens;
}

}  // namespace

TEST_CASE("Ctrl+digits open the library's tabs, then the sidebar's sources, then tags") {
  pages::Load({});
  const std::vector<std::string> tabs = {"library:all", "library:games", "library:apps",
                                         "library:ready", "library:not_installed"};
  const std::vector<std::pair<QString, QString>> five = {{"local", "Local"},
                                                         {"steam", "Steam"},
                                                         {"epic", "Epic Games"},
                                                         {"gog", "GOG"},
                                                         {"itch", "itch.io"}};
  auto expected = tabs;
  expected.insert(expected.end(), {"source:local", "source:steam", "source:epic", "source:gog"});
  CHECK(Opens(five, {"Favorite"}) == expected);

  // Too few sources: tags fill in, then nothing.
  expected = tabs;
  expected.insert(expected.end(), {"source:steam", "tag:Favorite", "tag:Roguelike", ""});
  CHECK(Opens({{"steam", "Steam"}}, {"Favorite", "Roguelike"}) == expected);

  // Every default is one of the dropdown's choices.
  const auto targets = pages::Targets(kFilters, five, {"Favorite"});
  for (const std::string& id : pages::Defaults(kFilters, five, {"Favorite"}))
    CHECK(std::ranges::find(targets, id, &pages::Target::id) != targets.end());
}

TEST_CASE("A picked page stays while the other digits follow the sidebar") {
  std::vector<std::string> picks(pages::kCount);
  picks[0] = "runners";
  picks[8] = pages::kNothing;
  pages::Load(picks);
  CHECK(Opens({{"steam", "Steam"}}, {})[0] == "runners");
  CHECK(Opens({{"steam", "Steam"}, {"gog", "GOG"}, {"epic", "Epic"}, {"local", "Local"}}, {})[8] ==
        "");
  // Unpicked, Ctrl+6 is whichever source comes first now.
  CHECK(Opens({{"gog", "GOG"}}, {})[5] == "source:gog");
  CHECK(Opens({{"steam", "Steam"}}, {})[5] == "source:steam");
  pages::Load({});
}
