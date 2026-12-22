#include <QLabel>
#include <QLineEdit>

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
