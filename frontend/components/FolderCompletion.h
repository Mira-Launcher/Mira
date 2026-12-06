#pragma once

#include <QString>
#include <QStringList>

class QLineEdit;

namespace mira_gui {

// What a path typed relative to `root` could go on to: the entries of the folder it has reached
// (after its last '/'), as paths relative to `root`, folders ending in '/'. Nothing for an
// absolute path, or one that leaves `root`.
QStringList FolderEntries(const QString& root, const QString& typed);

// Suggests FolderEntries in a popup under `field` as the user types.
void CompleteInside(QLineEdit* field, const QString& root);

}  // namespace mira_gui
