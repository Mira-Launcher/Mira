#include <doctest.h>

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QImage>
#include <QMenu>
#include <QRect>

#include "NavWindow.h"
#include "components/Popover.h"
#include "components/PopupCard.h"
#include "theme/Theme.h"

using namespace mira_gui;

TEST_CASE("A popover drops from its anchor and stays on screen") {
  const QRect screen(0, 0, 1366, 768);
  const QSize size(380, 300);
  const int gap = 4;

  SUBCASE("End-aligned under a top bar button, its right edge on the button's") {
    const QRect button(1200, 8, 32, 32);
    const QRect at(popup::PlaceBelow(button, size, popup::Align::End, gap, screen), size);
    CHECK(at.right() == button.right());
    CHECK(at.top() == button.bottom() + 1 + gap);
  }

  SUBCASE("Start-aligned under a pill, its left edge on the pill's") {
    const QRect pill(400, 60, 160, 30);
    const QRect at(popup::PlaceBelow(pill, size, popup::Align::Start, gap, screen), size);
    CHECK(at.left() == pill.left());
    CHECK(at.top() == pill.bottom() + 1 + gap);
  }

  SUBCASE("With no room below it opens above its anchor") {
    const QRect pill(400, 700, 160, 30);
    const QRect at(popup::PlaceBelow(pill, size, popup::Align::Start, gap, screen), size);
    CHECK(at.bottom() < pill.top());
  }

  SUBCASE("One that just fits below stays below, beside or under its anchor alike") {
    const QRect pill(400, 768 - 300 - gap - 30, 160, 30);
    CHECK(popup::PlaceBelow(pill, size, popup::Align::Start, gap, screen).y() > pill.bottom());
    const QRect hovered(400, 768 - 300 - popup::kGap - 30, 160, 30);
    CHECK(popup::Place(hovered, size, /*beside=*/false, screen).y() > hovered.bottom());
    const QRect tile(1366 - 380 - popup::kGap - 160, 100, 160, 200);
    CHECK(popup::Place(tile, size, /*beside=*/true, screen).x() > tile.right());
  }

  SUBCASE("An anchor near the left edge doesn't push it off screen") {
    const QRect button(10, 8, 32, 32);
    const QRect at(popup::PlaceBelow(button, size, popup::Align::End, gap, screen), size);
    CHECK(screen.contains(at));
  }
}

// The alpha of `popup` drawn at its top-left corner and at its middle.
static std::pair<int, int> CornerAndMiddle(QWidget* popup) {
  popup->ensurePolished();
  QImage image(popup->size(), QImage::Format_ARGB32_Premultiplied);
  image.fill(Qt::transparent);
  popup->render(&image);
  return {qAlpha(image.pixel(0, 0)), qAlpha(image.pixel(image.width() / 2, image.height() / 2))};
}

TEST_CASE("Popups show what's under them past their rounded corners, and are filled inside") {
  QApplication& app = nav_test::App();
  theme::SetSeeThroughPopups(true);
  theme::Apply("mira-dark");  // the app's style, under the stylesheet
  // Rounded as base.qss draws them; the test binary leaves the full sheet out.
  app.setStyleSheet(
      "mira_gui--Popover { background: #222; border: 1px solid #555; border-radius: 8px; }"
      "QMenu { background: #222; border: 1px solid #555; border-radius: 8px; }"
      "QComboBox QAbstractItemView { background: #222; border: 1px solid #555; "
      "border-radius: 6px; }");

  Popover popover;
  popover.resize(200, 120);
  const auto [popover_corner, popover_middle] = CornerAndMiddle(&popover);
  CHECK(popover_corner == 0);
  CHECK(popover_middle == 255);

  QMenu menu;
  for (const char* item : {"Play", "Properties…", "Hide"}) menu.addAction(item);
  menu.resize(menu.sizeHint());
  const auto [menu_corner, menu_middle] = CornerAndMiddle(&menu);
  CHECK(menu_corner == 0);
  CHECK(menu_middle == 255);

  // A dropdown's list draws the rounded box; the window around it draws nothing.
  QComboBox combo;
  combo.addItems({"Celeste", "Hollow Knight", "Balatro", "Satisfactory"});
  QWidget* list_window = combo.view()->window();
  list_window->resize(200, 120);
  CHECK(CornerAndMiddle(list_window).first == 0);
  app.setStyleSheet(QString());
  theme::SetSeeThroughPopups(false);
}
