#include <QLabel>
#include <QLineEdit>
#include <QScrollArea>
#include <QScrollBar>

#include "NavWindow.h"
#include "components/Card.h"
#include "components/NavRow.h"
#include "components/SettingRow.h"
#include "components/SettingsPage.h"
#include "settings/SettingsNav.h"

using namespace mira_gui;

TEST_CASE("Settings' nav is a rail of icons in a narrow window, but never over a search") {
  nav_test::App();
  SettingsNavWidget nav;
  nav.SetNavWidth(236);
  nav.resize(500, 600);
  nav.show();
  // Added once it's a rail already, as the schema's pages are.
  SettingsPage* page = nav.AddCategory("Library", icons::Glyph::Settings, "Games");
  auto* row = new SettingRow("Hidden games", {});
  page->AddCard("Games")->AddRow(row);
  nav.RegisterRow(row, "hidden games");
  auto* button = nav.findChild<NavRow*>();
  CHECK(button->text().isEmpty());
  CHECK(button->toolTip() == "Library");

  nav.resize(1400, 600);
  CHECK(button->text() == "Library");
  auto* search = nav.findChild<QLineEdit*>();
  search->setText("hidden");
  CHECK(button->Note()->isVisible());
  CHECK(button->Note()->text() == "1");

  nav.resize(500, 600);
  CHECK(search->isVisible());
  search->clear();
  nav.resize(501, 600);
  CHECK_FALSE(search->isVisible());

  // A row kept out by its gate stays out when a search ends.
  nav.SetRowGateVisible(row, false);
  nav.resize(1400, 600);
  search->setText("hidden");
  search->clear();
  CHECK(row->isHidden());
}

TEST_CASE("A row revealed in Settings stays put while a card above it fills in") {
  nav_test::App();
  SettingsNavWidget nav;
  nav.resize(700, 400);  // one column, so the late card is above
  nav.show();
  SettingsPage* page = nav.AddCategory("Library", icons::Glyph::Settings, "Games");
  auto* late = new SettingRow("Removed games", {});
  page->AddCard("Kept")->AddRow(late);
  auto* wanted = new SettingRow("Hidden games", {});
  Card* card = page->AddCard("Games");
  card->AddRow(wanted);
  nav.RegisterRow(wanted, "hidden games");
  auto* below = new SettingRow("More", {});
  below->setFixedHeight(2000);
  card->AddRow(below);
  nav_test::App().processEvents();

  nav.RevealRow(wanted);
  nav_test::App().processEvents();
  const int top = wanted->mapTo(&nav, QPoint(0, 0)).y();
  const auto on_page = [&] { return wanted->mapTo(page, QPoint(0, 0)).y(); };
  const int before = on_page();
  // Each layout's new size reaches the one around it as another event.
  const auto settle = [] {
    for (int i = 0; i < 20; ++i) nav_test::App().processEvents();
  };
  late->setFixedHeight(late->height() + 130);
  settle();
  REQUIRE(on_page() > before);
  CHECK(wanted->mapTo(&nav, QPoint(0, 0)).y() == top);

  // Scrolled since, it's left where the user put it.
  QScrollBar* bar = nullptr;
  for (auto* area : nav.findChildren<QScrollArea*>())
    if (area->isAncestorOf(wanted)) bar = area->verticalScrollBar();
  REQUIRE(bar != nullptr);
  bar->setValue(bar->value() + 60);
  const int at = bar->value();
  late->setFixedHeight(late->height() + 130);
  settle();
  CHECK(bar->value() == at);
}

TEST_CASE("A search finds the rows of a card moved to another page") {
  nav_test::App();
  SettingsNavWidget nav;
  nav.resize(1400, 600);
  nav.show();
  SettingsPage* from = nav.AddCategory("Interface", icons::Glyph::Settings, "Mira");
  SettingsPage* to = nav.AddCategory("Sources", icons::Glyph::Settings, "Mira");
  auto* row = new SettingRow("Show game counts", {});
  Card* card = from->AddCard("In the sidebar");
  card->AddRow(row);
  nav.RegisterRow(row, "game counts");
  to->AddWidget(card);
  nav.RehomeRows(card);
  nav.findChild<QLineEdit*>()->setText("counts");
  CHECK(row->isVisible());
}
