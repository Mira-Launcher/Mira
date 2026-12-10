#include <doctest.h>

#include <QApplication>
#include <QLineEdit>
#include <QTest>

#include "NavWindow.h"
#include "components/PathField.h"

using namespace mira_gui;

TEST_CASE("A read-only path too long for its field shows both ends, and whole once focused") {
  nav_test::App();
  const QString path =
      "/home/player/Games/Hollow Knight/drive_c/Program Files/Team Cherry/"
      "Hollow Knight/hollow_knight_Data/Managed/Assembly-CSharp.dll";
  QWidget window;
  QLineEdit other(&window);  // holds focus, as the card's other fields do
  PathView view(&window);
  view.setFixedWidth(220);
  view.move(0, 40);
  view.SetPath(path);
  window.show();
  window.activateWindow();
  REQUIRE(QTest::qWaitForWindowActive(&window));
  other.setFocus();
  QApplication::processEvents();

  CHECK(view.Path() == path);
  CHECK(view.toolTip() == path);
  CHECK(view.isReadOnly());
  const QString shown = view.text();
  CHECK(shown.contains(QChar(0x2026)));
  CHECK(shown.startsWith("/home"));
  CHECK(shown.endsWith(".dll"));
  CHECK(view.fontMetrics().horizontalAdvance(shown) < view.width());

  view.setFocus();
  QApplication::processEvents();
  CHECK(view.text() == path);
  other.setFocus();
  QApplication::processEvents();
  CHECK(view.text() == shown);

  // One that fits is shown as it is.
  view.SetPath("/home/player/Games/Celeste");
  CHECK(view.text() == "/home/player/Games/Celeste");
}
