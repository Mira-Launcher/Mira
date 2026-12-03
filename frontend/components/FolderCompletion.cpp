#include "FolderCompletion.h"

#include <QCompleter>
#include <QDir>
#include <QFileInfo>
#include <QLineEdit>
#include <QStringListModel>
#include <memory>

namespace mira_gui {

QStringList FolderEntries(const QString& root, const QString& typed) {
  if (root.isEmpty() || typed.startsWith('/')) return {};
  const QString folder = typed.left(typed.lastIndexOf('/') + 1);
  const QDir base(root);
  const QString path = QDir::cleanPath(base.filePath(folder));
  const QString inside = QDir::cleanPath(base.absolutePath());
  if (path != inside && !path.startsWith(inside + '/')) return {};
  QStringList entries;
  const QFileInfoList found =
      QDir(path).entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot,
                               QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);
  for (const QFileInfo& entry : found) {
    entries << folder + entry.fileName() + (entry.isDir() ? "/" : "");
  }
  return entries;
}

void CompleteInside(QLineEdit* field, const QString& root) {
  auto* model = new QStringListModel(field);
  auto* completer = new QCompleter(model, field);
  completer->setCaseSensitivity(Qt::CaseInsensitive);
  completer->setCompletionMode(QCompleter::PopupCompletion);
  field->setCompleter(completer);
  // Listed again only when the folder typed into changes, so typing within a name stays cheap.
  auto listed = std::make_shared<QString>();
  const auto refill = [model, root, listed](const QString& text) {
    const QString folder = text.left(text.lastIndexOf('/') + 1);
    if (folder == *listed && !model->stringList().isEmpty()) return;
    *listed = folder;
    model->setStringList(FolderEntries(root, text));
  };
  QObject::connect(field, &QLineEdit::textEdited, completer, refill);
  // Picking a folder goes on into it.
  QObject::connect(completer, qOverload<const QString&>(&QCompleter::activated), completer,
                   [completer, refill](const QString& picked) {
                     if (!picked.endsWith('/')) return;
                     refill(picked);
                     completer->setCompletionPrefix(picked);
                     completer->complete();
                   });
  refill(field->text());
}

}  // namespace mira_gui
