#include "PathField.h"

#include <QEvent>
#include <QHBoxLayout>
#include <QPushButton>
#include <QStyle>
#include <QStyleOptionFrame>
#include <algorithm>
#include <system_error>

namespace mira_gui {

QString RelativeIfInside(const QString& selected, const std::filesystem::path& base) {
  std::error_code ec;
  const std::filesystem::path relative =
      std::filesystem::relative(selected.toStdString(), base, ec);
  const bool inside = !ec && !relative.empty() && *relative.begin() != "..";
  return inside ? QString::fromStdString(relative.string()) : selected;
}

void ShowPathStart(QLineEdit* edit) {
  edit->setCursorPosition(0);
  edit->setToolTip(edit->text());
}

void PathView::SetPath(const QString& path) {
  path_ = path;
  setReadOnly(true);
  setToolTip(path);
  Show();
}

void PathView::resizeEvent(QResizeEvent* event) {
  QLineEdit::resizeEvent(event);
  Show();
}

void PathView::focusInEvent(QFocusEvent* event) {
  QLineEdit::focusInEvent(event);
  Show();
}

void PathView::focusOutEvent(QFocusEvent* event) {
  QLineEdit::focusOutEvent(event);
  Show();
}

void PathView::changeEvent(QEvent* event) {
  QLineEdit::changeEvent(event);
  if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) Show();
}

void PathView::Show() {
  if (hasFocus()) {
    if (text() != path_) setText(path_);
    return;
  }
  QStyleOptionFrame option;
  initStyleOption(&option);
  const QRect inner = style()->subElementRect(QStyle::SE_LineEditContents, &option, this);
  const QMargins margins = textMargins();
  // QLineEdit keeps a couple of pixels either side of its text.
  const int room = inner.width() - margins.left() - margins.right() - 4;
  setText(fontMetrics().elidedText(path_, Qt::ElideMiddle, std::max(room, 0)));
  setCursorPosition(0);
}

QWidget* PathRow(QLineEdit* edit, std::function<QString()> pick) {
  auto* row = new QWidget(edit->parentWidget());
  auto* layout = new QHBoxLayout(row);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(8);
  layout->addWidget(edit, /*stretch=*/1);
  auto* browse = new QPushButton("Browse…", row);
  layout->addWidget(browse);
  QObject::connect(browse, &QPushButton::clicked, row, [edit, pick = std::move(pick)] {
    const QString chosen = pick();
    if (chosen.isEmpty()) return;
    edit->setText(chosen);
    ShowPathStart(edit);
  });
  return row;
}

}  // namespace mira_gui
