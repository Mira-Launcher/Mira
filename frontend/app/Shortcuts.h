#pragma once

#include <QList>
#include <QString>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "PageShortcuts.h"

class QAction;
class QMainWindow;
class QWidget;

namespace mira_gui::shortcuts {

// One row of the keyboard reference.
struct Entry {
  QString keys;
  QString description;
  QString id = {};     // the keybindings id, so a rebound key shows as rebound
  QString group = {};  // the heading it's listed under ("Library", "View")
};

// What Ctrl+1 to Ctrl+9 can open, and what each opens by default (app/PageShortcuts.h).
using PageChoicesFn =
    std::function<std::pair<std::vector<page_shortcuts::Target>, std::vector<std::string>>()>;

// The actions every top-level window carries, whether or not it has a menu
// bar to put them in.
struct Common {
  QAction* quit = nullptr;
  QAction* close_window = nullptr;
  QAction* reference = nullptr;
};

// Creates the common actions and adds them to `window` itself.
//
// Adding them to the window is what makes the keys live: a QAction's
// shortcut only fires while it belongs to a widget in the focus chain. A
// window with a menu bar can still put these in a menu afterwards, and the
// same QAction in two places is the normal Qt arrangement.
//
// `window_specific` is the rest of this window's keys, listed in the
// reference ahead of the common ones. `page_choices` gives what Ctrl+1 to Ctrl+9 can open and
// their defaults, for the window's Jump to a page card (none without it).
Common Install(QMainWindow* window, const QList<Entry>& window_specific = {},
               PageChoicesFn page_choices = {});

// The object name of Common::reference, so a page can find and trigger it.
inline constexpr char kReferenceAction[] = "shortcuts_reference";

// Every key this window responds to, in a window inside it, where the keys that can change are
// changed (and saved) in place.
void ShowReference(QWidget* parent, const QList<Entry>& window_specific,
                   const PageChoicesFn& page_choices);

// "(Ctrl+H shows hidden games)", with whatever key that is bound to now.
QString HiddenGamesHint();

}  // namespace mira_gui::shortcuts
