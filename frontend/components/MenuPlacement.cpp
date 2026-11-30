#include "MenuPlacement.h"

#include <QMenu>
#include <QWidget>

#include "PopupCard.h"

namespace mira_gui {

QAction* ExecInWindow(QMenu& menu, QPoint global) {
  QWidget* parent = menu.parentWidget();
  if (parent == nullptr) return menu.exec(global);
  return menu.exec(popup::PlaceBelow(QRect(global, QSize()), menu.sizeHint(), popup::Align::Start,
                                     0, popup::WindowArea(parent)));
}

}  // namespace mira_gui
