#include <doctest.h>

#include <QApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QStandardItemModel>

#include "NavWindow.h"
#include "components/TileView.h"

using namespace mira_gui;

namespace {

void MoveTo(TileView& view, const QPoint& pos) {
  QWidget* viewport = view.viewport();
  QMouseEvent move(QEvent::MouseMove, pos, viewport->mapToGlobal(pos), Qt::NoButton, Qt::NoButton,
                   Qt::NoModifier);
  QApplication::sendEvent(viewport, &move);
}

}  // namespace

TEST_CASE(
    "The pointer moves the keyboard's tile, a still pointer never takes it back, and a moving one "
    "drops the keyboard's selection") {
  nav_test::App();
  QStandardItemModel model;
  for (int i = 0; i < 4; ++i) model.appendRow(new QStandardItem(QString::number(i)));
  TileView view;
  view.setViewMode(QListView::IconMode);
  view.setGridSize(QSize(100, 150));
  view.setModel(&model);
  view.resize(500, 200);
  view.show();
  view.activateWindow();
  QApplication::processEvents();  // the platform's activation
  view.setFocus();
  view.setCurrentIndex(model.index(0, 0));

  const QPoint second = view.visualRect(model.index(1, 0)).center();
  MoveTo(view, second);
  CHECK(view.currentIndex().row() == 1);
  REQUIRE(view.selectionModel()->selectedIndexes().size() == 1);
  CHECK(view.selectionModel()->selectedIndexes().front().row() == 0);  // hovering selects nothing

  REQUIRE(view.hasFocus());
  QKeyEvent right(QEvent::KeyPress, Qt::Key_Right, Qt::NoModifier);
  QApplication::sendEvent(&view, &right);
  REQUIRE(view.currentIndex().row() == 2);
  REQUIRE(view.selectionModel()->isSelected(model.index(2, 0)));
  MoveTo(view, second);  // Qt repeats a move under a pointer that hasn't moved
  CHECK(view.currentIndex().row() == 2);

  MoveTo(view, second + QPoint(3, 0));
  CHECK(view.currentIndex().row() == 1);
  CHECK(view.selectionModel()->selectedIndexes().empty());
}
