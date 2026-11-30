#pragma once

#include <QPoint>

class QAction;
class QMenu;

namespace mira_gui {

// Opens `menu` at `global`, kept inside its parent's window (see popup::WindowArea): below the
// point when it fits there, else above. Returns what was picked.
QAction* ExecInWindow(QMenu& menu, QPoint global);

}  // namespace mira_gui
