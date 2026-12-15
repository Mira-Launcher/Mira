#include "Labels.h"

#include <QLabel>
#include <QPainter>
#include <QTextLayout>

namespace mira_gui {

QLabel* MakeLabel(QWidget* parent, const QString& text, TextStyle style, bool wrap) {
  auto* label = new QLabel(text, parent);
  label->setWordWrap(wrap);
  SetTextStyle(label, style);
  return label;
}

QLabel* MakeGroupHeading(QWidget* parent, const QString& text) {
  return MakeLabel(parent, text, text::kGroup, /*wrap=*/false);
}

void KeepSpaceWhenHidden(QWidget* widget, bool keep) {
  QSizePolicy policy = widget->sizePolicy();
  policy.setRetainSizeWhenHidden(keep);
  widget->setSizePolicy(policy);
}

QString NoMatchText(const QString& items, const QString& search) {
  return QString("No %1 match “%2”").arg(items, search);
}

QWidget* MakeDivider(QWidget* parent, Qt::Orientation orientation, int length) {
  auto* divider = new QWidget(parent);
  // Painted from base.qss, so a theme change recolors it with everything else.
  divider->setObjectName("divider");
  divider->setAttribute(Qt::WA_StyledBackground);
  if (orientation == Qt::Horizontal) {
    divider->setFixedHeight(1);
    if (length > 0) divider->setFixedWidth(length);
  } else {
    divider->setFixedWidth(1);
    if (length > 0) divider->setFixedHeight(length);
  }
  return divider;
}

ClampedLabel::ClampedLabel(int max_lines, QWidget* parent) : QLabel(parent), max_lines_(max_lines) {
  setWordWrap(true);
}

void ClampedLabel::SetFullText(const QString& text) {
  full_ = text;
  Fit();
}

void ClampedLabel::resizeEvent(QResizeEvent* event) {
  QLabel::resizeEvent(event);
  Fit();
}

void ClampedLabel::Fit() {
  const int width = contentsRect().width();
  QTextLayout layout(full_, font());
  layout.beginLayout();
  int last_start = 0;
  int lines = 0;
  for (QTextLine line = layout.createLine(); line.isValid() && lines <= max_lines_;
       line = layout.createLine()) {
    line.setLineWidth(width);
    if (++lines == max_lines_) last_start = line.textStart();
  }
  layout.endLayout();
  const bool cut = width > 0 && lines > max_lines_;
  const QString shown =
      cut ? full_.left(last_start) +
                fontMetrics().elidedText(full_.mid(last_start), Qt::ElideRight, width)
          : full_;
  if (text() != shown) setText(shown);
  setToolTip(cut ? full_ : QString());
}

ElidedLabel::ElidedLabel(const QString& text, QWidget* parent) : QLabel(text, parent) {}

QSize ElidedLabel::minimumSizeHint() const {
  return QSize(20, QLabel::minimumSizeHint().height());
}

void ElidedLabel::paintEvent(QPaintEvent*) {
  const QString shown = fontMetrics().elidedText(text(), Qt::ElideRight, width());
  // Here rather than on resize, since setText isn't virtual.
  setToolTip(shown == text() ? QString() : text());
  QPainter painter(this);
  painter.setPen(palette().color(QPalette::WindowText));
  painter.drawText(rect(), alignment(), shown);
}

WrapWhenNarrowLabel::WrapWhenNarrowLabel(const QString& text, QWidget* parent)
    : QLabel(text, parent) {
  setWordWrap(true);
}

QSize WrapWhenNarrowLabel::sizeHint() const {
  const QMargins margins = contentsMargins();
  // Measured as QLabel lays out wrapped text: horizontalAdvance can come out a pixel short of
  // that, and the label then wraps its last word at its own width.
  const int text_width =
      fontMetrics().boundingRect(QRect(0, 0, 100000, 1000), Qt::TextWordWrap, text()).width();
  const int width = text_width + 2 * margin() + margins.left() + margins.right() + 1;
  return {width, heightForWidth(width)};
}

}  // namespace mira_gui
