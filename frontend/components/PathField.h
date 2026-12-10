#pragma once

#include <QLineEdit>
#include <QString>
#include <filesystem>
#include <functional>

class QWidget;

namespace mira_gui {

// `selected` relative to `base` when it is inside `base`, else `selected` itself.
QString RelativeIfInside(const QString& selected, const std::filesystem::path& base);

// Scrolls `edit` back to the start of its path, which reads like the rest of the fields; the whole
// path is its tooltip.
void ShowPathStart(QLineEdit* edit);

// A read-only path that fits its field: elided in the middle while it doesn't have focus, whole
// once it has (to select and copy), and whole in its tooltip. Path() is the real path, never the
// shown text.
class PathView : public QLineEdit {
 public:
  using QLineEdit::QLineEdit;

  void SetPath(const QString& path);
  const QString& Path() const { return path_; }

 protected:
  void resizeEvent(QResizeEvent* event) override;
  void focusInEvent(QFocusEvent* event) override;
  void focusOutEvent(QFocusEvent* event) override;
  void changeEvent(QEvent* event) override;

 private:
  void Show();

  QString path_;
};

// A row of `edit` plus a "Browse…" button; `pick` opens the dialog and returns the chosen path or
// "" (cancelled).
QWidget* PathRow(QLineEdit* edit, std::function<QString()> pick);

}  // namespace mira_gui
