#pragma once

#include <QPoint>

class QMenu;

namespace mira_gui {

// Opens `menu` at `global` without waiting, kept inside its parent's window (see
// popup::WindowArea): below the point when it fits there, else above. The menu deletes itself once
// closed, and goes with its parent if that goes first, so build it on the heap with a parent, act
// through its actions' triggered signals, and capture ids, never pointers into changing lists.
void PopupInWindow(QMenu* menu, QPoint global);

}  // namespace mira_gui
