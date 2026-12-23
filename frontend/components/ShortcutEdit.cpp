#include "ShortcutEdit.h"

#include <QKeyEvent>
#include <QPainter>

#include "../theme/Theme.h"

namespace mira_gui {
namespace {

constexpr int kCapHeight = 22;
constexpr int kCapPadding = 7;
constexpr int kCapGap = 4;
constexpr char kHelp[] = "Click, then press the new shortcut";

}  // namespace

ShortcutEdit::ShortcutEdit(const QKeySequence& keys, QWidget* parent)
    : QWidget(parent), keys_(keys) {
  setFocusPolicy(Qt::StrongFocus);
  setCursor(Qt::PointingHandCursor);
  setToolTip(kHelp);
  setAttribute(Qt::WA_Hover);
  setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

void ShortcutEdit::SetKeys(const QKeySequence& keys) {
  keys_ = keys;
  updateGeometry();
  update();
}

QString ShortcutEdit::Prompt() const {
  return refused_.isEmpty() ? QString("Press a shortcut") : refused_ + " is taken";
}

QStringList ShortcutEdit::Caps() const {
  if (keys_.isEmpty()) return {};
  // Built from the combination, not by splitting the text, which "Ctrl++" would break.
  const QKeyCombination combination = keys_[0];
  const Qt::KeyboardModifiers modifiers = combination.keyboardModifiers();
  QStringList caps;
  if (modifiers & Qt::ControlModifier) caps << "Ctrl";
  if (modifiers & Qt::AltModifier) caps << "Alt";
  if (modifiers & Qt::ShiftModifier) caps << "Shift";
  if (modifiers & Qt::MetaModifier) caps << "Meta";
  caps << QKeySequence(combination.key()).toString(QKeySequence::NativeText);
  return caps;
}

QSize ShortcutEdit::sizeHint() const {
  const QFontMetrics metrics(font());
  if (recording_) return {metrics.horizontalAdvance(Prompt()) + 20, kCapHeight + 8};
  const QStringList caps = Caps();
  if (caps.isEmpty()) return {metrics.horizontalAdvance("None") + 20, kCapHeight + 8};
  int width = 8;
  for (const QString& cap : caps)
    width += metrics.horizontalAdvance(cap) + 2 * kCapPadding + kCapGap;
  return {width + 4, kCapHeight + 8};
}

void ShortcutEdit::paintEvent(QPaintEvent*) {
  const theme::Tokens& tokens = theme::Current();
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  const QRectF frame = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
  if (recording_ || underMouse()) {
    painter.setPen(QPen(recording_ ? tokens.accent : tokens.border, 1));
    painter.setBrush(Qt::NoBrush);
    painter.drawRoundedRect(frame, tokens.radius_control, tokens.radius_control);
  }
  // Right-aligned, like every other control in a row, at the caps' own inset.
  const QRect text_area = rect().adjusted(4, 0, -4, 0);
  if (recording_) {
    painter.setPen(refused_.isEmpty() ? tokens.accent : tokens.error);
    painter.drawText(text_area, Qt::AlignRight | Qt::AlignVCenter, Prompt());
    return;
  }
  const QStringList caps = Caps();
  if (caps.isEmpty()) {
    painter.setPen(tokens.text_muted);
    painter.drawText(text_area, Qt::AlignRight | Qt::AlignVCenter, "None");
    return;
  }
  const QFontMetrics metrics(font());
  int width = -kCapGap;
  for (const QString& cap : caps)
    width += metrics.horizontalAdvance(cap) + 2 * kCapPadding + kCapGap;
  qreal x = this->width() - 4 - width;
  const qreal top = (height() - kCapHeight) / 2.0;
  for (const QString& cap : caps) {
    const qreal cap_width = metrics.horizontalAdvance(cap) + 2 * kCapPadding;
    const QRectF key(x, top, cap_width, kCapHeight);
    painter.setPen(QPen(tokens.border, 1));
    painter.setBrush(tokens.surface_alt);
    painter.drawRoundedRect(key.adjusted(0.5, 0.5, -0.5, -0.5), 4, 4);
    // The thicker lower edge that makes it read as a key.
    painter.drawLine(QPointF(key.left() + 3, key.bottom() - 0.5),
                     QPointF(key.right() - 3, key.bottom() - 0.5));
    painter.setPen(tokens.text);
    painter.drawText(key, Qt::AlignCenter, cap);
    x += cap_width + kCapGap;
  }
}

void ShortcutEdit::mousePressEvent(QMouseEvent* event) {
  if (event->button() == Qt::LeftButton) SetRecording(!recording_);
}

bool ShortcutEdit::event(QEvent* event) {
  // While recording, a key that is someone's shortcut (Ctrl+F, Tab) comes here instead.
  if (recording_ && event->type() == QEvent::ShortcutOverride) {
    event->accept();
    return true;
  }
  if (recording_ && event->type() == QEvent::KeyPress) {
    keyPressEvent(static_cast<QKeyEvent*>(event));
    return true;
  }
  return QWidget::event(event);
}

void ShortcutEdit::keyPressEvent(QKeyEvent* event) {
  if (!recording_) {
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter ||
        event->key() == Qt::Key_Space) {
      SetRecording(true);
      return;
    }
    QWidget::keyPressEvent(event);
    return;
  }
  const int key = event->key();
  if (key == Qt::Key_Control || key == Qt::Key_Shift || key == Qt::Key_Alt || key == Qt::Key_Meta ||
      key == Qt::Key_unknown) {
    return;  // still waiting for the key itself
  }
  if (key == Qt::Key_Escape && event->modifiers() == Qt::NoModifier) {
    SetRecording(false);
    return;
  }
  const QKeySequence keys = key == Qt::Key_Backspace && event->modifiers() == Qt::NoModifier
                                ? QKeySequence()
                                : QKeySequence(QKeyCombination(event->modifiers(), Qt::Key(key)));
  if (keys != keys_ && !keys.isEmpty() && taken_by) {
    if (const QString other = taken_by(keys); !other.isEmpty()) {
      refused_ = keys.toString(QKeySequence::NativeText);
      setToolTip(other);
      updateGeometry();
      update();
      return;
    }
  }
  SetRecording(false);
  if (keys != keys_) {
    SetKeys(keys);
    emit Changed(keys_);
  }
}

void ShortcutEdit::focusOutEvent(QFocusEvent* event) {
  SetRecording(false);
  QWidget::focusOutEvent(event);
}

void ShortcutEdit::SetRecording(bool recording) {
  recording_ = recording;
  refused_.clear();
  setToolTip(kHelp);
  if (recording) setFocus(Qt::MouseFocusReason);
  updateGeometry();
  update();
}

}  // namespace mira_gui
