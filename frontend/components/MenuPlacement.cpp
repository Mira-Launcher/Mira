#include "MenuPlacement.h"

#include <QMenu>
#include <QWidget>

#include "PopupCard.h"

namespace mira_gui {

void PopupInWindow(QMenu* menu, QPoint global) {
  menu->setAttribute(Qt::WA_DeleteOnClose);
  QWidget* parent = menu->parentWidget();
  if (parent == nullptr) return menu->popup(global);
  menu->popup(popup::PlaceBelow(QRect(global, QSize()), menu->sizeHint(), popup::Align::Start, 0,
                                popup::WindowArea(parent)));
}

}  // namespace mira_gui
