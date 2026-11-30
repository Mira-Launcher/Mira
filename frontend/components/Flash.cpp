#include "Flash.h"

#include <QEvent>
#include <QPainter>
#include <QVariantAnimation>
#include <QWidget>

#include "../theme/Theme.h"

namespace mira_gui {
namespace {

constexpr char kName[] = "mira_flash";

// Drawn over the target, never taking a click or focus, and following its size.
class FlashOverlay : public QWidget {
 public:
  explicit FlashOverlay(QWidget* target)
      : QWidget(target), animation_(new QVariantAnimation(this)) {
    setObjectName(kName);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    setFocusPolicy(Qt::NoFocus);
    setGeometry(target->rect());
    target->installEventFilter(this);
    // In quickly, held long enough to be seen after the glide, then out.
    animation_->setDuration(1800);
    animation_->setKeyValueAt(0.0, 0.0);
    animation_->setKeyValueAt(0.08, 1.0);
    animation_->setKeyValueAt(0.5, 1.0);
    animation_->setKeyValueAt(1.0, 0.0);
    animation_->setEasingCurve(QEasingCurve::InOutQuad);
    connect(animation_, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
      strength_ = value.toReal();
      update();
    });
    connect(animation_, &QVariantAnimation::finished, this, &QObject::deleteLater);
  }

  void Start() {
    raise();
    show();
    animation_->stop();
    animation_->start();
  }

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override {
    if (watched == parent() && event->type() == QEvent::Resize) setGeometry(parentWidget()->rect());
    return false;
  }

  void paintEvent(QPaintEvent*) override {
    if (strength_ <= 0) return;
    const theme::Tokens& tokens = theme::Current();
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    QColor fill = tokens.accent;
    fill.setAlphaF(0.10 * strength_);
    QColor line = tokens.accent;
    line.setAlphaF(strength_);
    painter.setPen(QPen(line, 2));
    painter.setBrush(fill);
    // As round as a card (Theme's radius_card).
    const qreal radius = tokens.radius_panel + 4;
    painter.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), radius, radius);
  }

 private:
  QVariantAnimation* animation_;
  qreal strength_ = 0;
};

}  // namespace

void Flash(QWidget* target) {
  if (target == nullptr) return;
  auto* overlay =
      static_cast<FlashOverlay*>(target->findChild<QWidget*>(kName, Qt::FindDirectChildrenOnly));
  if (overlay == nullptr) overlay = new FlashOverlay(target);
  overlay->Start();
}

}  // namespace mira_gui
