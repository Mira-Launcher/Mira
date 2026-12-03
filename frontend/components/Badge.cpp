#include "Badge.h"

#include <QEvent>
#include <QPainter>

#include "../theme/Theme.h"
#include "paint/Pill.h"

namespace mira_gui {
namespace {

constexpr int kPaddingX = 6;  // at the tuned text size, scaled with it

QFont SmallFont(const QFont& base, bool filled) {
  QFont small = base;
  small.setPixelSize(theme::Current().font_size_small);
  if (filled) small.setWeight(QFont::DemiBold);  // reads over cover art too
  return small;
}

QSize BadgeSize(const QFont& font, const QString& text) {
  const QFontMetrics metrics(font);
  return {metrics.horizontalAdvance(text) + 2 * (theme::TextPx(kPaddingX) + 1),
          metrics.height() + 2};
}

}  // namespace

QSize FilledBadgeSize(const QFont& base, const QString& text) {
  return BadgeSize(SmallFont(base, /*filled=*/true), text);
}

void PaintFilledBadge(QPainter& painter, const QRectF& rect, const QFont& base, const QString& text,
                      const QColor& fill) {
  paint::Pill(painter, rect, paint::PillRadius(rect.height(), theme::Current().radius_control),
              fill);
  painter.setFont(SmallFont(base, /*filled=*/true));
  painter.setPen(InkOn(fill));
  painter.drawText(rect, Qt::AlignCenter, text);
}

Badge::Badge(const QString& text, Tone tone, QWidget* parent)
    : QWidget(parent), text_(text), tone_(tone) {
  setFocusPolicy(Qt::NoFocus);
  setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
  setAccessibleName(text);
  // A new theme can change the small text size and every color.
  connect(theme::Notifier::Instance(), &theme::Notifier::Changed, this, [this] {
    updateGeometry();
    update();
  });
}

void Badge::SetText(const QString& text) {
  if (text == text_) return;
  text_ = text;
  setAccessibleName(text);
  updateGeometry();
  update();
}

void Badge::SetTone(Tone tone) {
  tone_ = tone;
  update();
}

void Badge::SetColor(const QColor& color) {
  color_ = color;
  update();
}

void Badge::SetFilled(bool filled) {
  filled_ = filled;
  updateGeometry();
  update();
}

QFont Badge::TextFont() const {
  return SmallFont(font(), filled_);
}

QSize Badge::sizeHint() const {
  return BadgeSize(TextFont(), text_);
}

void Badge::paintEvent(QPaintEvent*) {
  QPainter painter(this);
  const QRectF box(QPointF(0, 0), QSizeF(sizeHint()).boundedTo(size()));
  if (filled_ && color_.isValid()) {
    return PaintFilledBadge(painter, box.translated(0, (height() - box.height()) / 2), font(),
                            text_, color_);
  }
  const QColor color = color_.isValid() ? InkFor(color_) : ToneColor(tone_);
  const QRectF at(box.translated(0, (height() - box.height()) / 2));
  paint::Pill(painter, at, paint::PillRadius(at.height(), theme::Current().radius_control),
              QColor(), color);
  painter.setFont(TextFont());
  painter.setPen(color);
  painter.drawText(at, Qt::AlignCenter, text_);
}

void Badge::changeEvent(QEvent* event) {
  QWidget::changeEvent(event);
  if (event->type() == QEvent::FontChange) updateGeometry();
}

}  // namespace mira_gui
