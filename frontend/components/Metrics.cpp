#include "Metrics.h"

#include <QComboBox>
#include <QLayout>
#include <QToolButton>
#include <algorithm>

#include "../theme/Theme.h"
#include "Button.h"

namespace mira_gui {

int CardColumnWidth() {
  return std::max(kCardColumn, theme::TextPx(kCardColumn));
}

int CardColumnMaxWidth() {
  return std::max(kCardColumnMax, theme::TextPx(kCardColumnMax));
}

int CardColumnMinWidth() {
  return std::max(kCardColumnMin, theme::TextPx(kCardColumnMin));
}

int CardWidthPx(CardWidth width) {
  const int tuned = width == CardWidth::Narrow ? 440 : width == CardWidth::Medium ? 560 : 620;
  return std::max(tuned, theme::TextPx(tuned));
}

int ColumnsWidth(int columns, int column_width) {
  return columns * column_width + (columns - 1) * kColumnGap;
}

int EndPadding(const QWidget* control) {
  // A group (a field with buttons) ends with its last control.
  if (control->metaObject() == &QWidget::staticMetaObject && control->layout() != nullptr) {
    for (int i = control->layout()->count() - 1; i >= 0; --i) {
      const QWidget* last = control->layout()->itemAt(i)->widget();
      if (last != nullptr && !last->isHidden()) return EndPadding(last);
    }
  }
  bool frameless = false;
  if (const auto* tool = qobject_cast<const QToolButton*>(control)) {
    frameless = tool->autoRaise();
  } else if (const auto* button = qobject_cast<const Button*>(control)) {
    frameless = button->Kind() == ButtonKind::Link || button->Kind() == ButtonKind::Text;
  } else if (const auto* combo = qobject_cast<const QComboBox*>(control)) {
    frameless = !combo->isEditable();
  }
  return frameless ? kFramelessEndPadding : kRowPaddingX;
}

}  // namespace mira_gui
