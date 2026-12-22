#include <QCoreApplication>
#include <QEvent>

#include "NavWindow.h"
#include "components/SettingRow.h"
#include "components/SheetCard.h"
#include "components/SubWindow.h"

using namespace mira_gui;

TEST_CASE("An expander's rows rebuilt while its window is open show in the window, then go back") {
  nav_test::App();
  QWidget host;
  host.resize(1000, 800);
  auto* expander = new ExpanderRow("Removed games", &host);
  expander->SetOpensWindow(true);
  expander->AddRow(new SettingRow("Celeste", {}));
  expander->AddRow(new SettingRow("Balatro", {}));
  host.show();

  expander->OpenWindow();
  auto* window = host.findChild<SubWindow*>();
  REQUIRE(window != nullptr);
  CHECK(window->Card()->Rows().size() == 2);

  expander->ClearRows();
  auto* fresh = new SettingRow("Hades", {});
  expander->AddRow(fresh);
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  host.grab();  // paints the window's rows: none may be a deleted one
  CHECK(window->Card()->Rows() == QList<QWidget*>{fresh});
  CHECK(fresh->isVisible());

  expander->CloseWindow();
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  CHECK(host.findChild<SubWindow*>() == nullptr);
  CHECK(expander->Rows() == QList<QWidget*>{fresh});
  CHECK(expander->isAncestorOf(fresh));
  expander->SetExpanded(true);
  CHECK(fresh->isVisible());
}

TEST_CASE("An expander's window goes with the page it's on") {
  nav_test::App();
  QWidget host;
  host.resize(1000, 800);
  auto* page = new QWidget(&host);
  auto* expander = new ExpanderRow("Steam", page);
  expander->SetOpensWindow(true);
  expander->AddRow(new SettingRow("Web API key", {}));
  host.show();
  expander->OpenWindow();
  REQUIRE(host.findChild<SubWindow*>() != nullptr);
  delete page;
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  CHECK(host.findChild<SubWindow*>() == nullptr);
}
