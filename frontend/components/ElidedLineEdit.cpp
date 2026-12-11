#include "ElidedLineEdit.h"

#include <QPainter>
#include <QStyleOptionFrame>

namespace mira_gui {

ElidedLineEdit::ElidedLineEdit(QWidget* parent) : QLineEdit(parent) {
  connect(this, &QLineEdit::textChanged, this, [this](const QString& text) { setToolTip(text); });
}

void ElidedLineEdit::paintEvent(QPaintEvent* event) {
  const QString text = this->text();
  if (hasFocus() || text.isEmpty() || echoMode() != QLineEdit::Normal)
    return QLineEdit::paintEvent(event);
  QStyleOptionFrame option;
  initStyleOption(&option);
  // QLineEdit's own inset: 2px beside the contents, plus any text margins.
  const QRect area = style()
                         ->subElementRect(QStyle::SE_LineEditContents, &option, this)
                         .marginsRemoved(textMargins())
                         .adjusted(2, 0, -2, 0);
  if (fontMetrics().horizontalAdvance(text) <= area.width()) return QLineEdit::paintEvent(event);
  QPainter painter(this);
  style()->drawPrimitive(QStyle::PE_PanelLineEdit, &option, &painter, this);
  painter.setPen(
      palette().color(isEnabled() ? QPalette::Active : QPalette::Disabled, QPalette::Text));
  painter.drawText(area, Qt::AlignVCenter | Qt::AlignLeft,
                   fontMetrics().elidedText(text, Qt::ElideMiddle, area.width()));
}

}  // namespace mira_gui
